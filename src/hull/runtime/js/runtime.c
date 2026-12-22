/*
 * js_runtime.c - QuickJS runtime for Hull
 *
 * Initializes QuickJS with sandboxing: no eval, no std/os modules,
 * custom allocator, memory limits, instruction-count interrupt handler,
 * and custom module loader for hull:* built-in modules.
 *
 * This file holds VM lifecycle + sandbox + module loader + the
 * runtime-vtable wrappers. Request dispatch, middleware, route wiring,
 * timers, WebSockets, and SSE live in the sibling .c files split out
 * from this TU (see internal.h).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/shared/stdin_secret.h"   /* ctx.stdin.readSecret (gap 4) */
#include "hull/shared/main_signal.h"
#include "hull/utils/secure_zero.h"
#include "internal.h"
#ifdef HL_ENABLE_HEADERS
#include "headers_install.h"
#endif
#ifdef HL_ENABLE_URL_SEARCH_PARAMS
#include "web_install.h"
#endif
#ifdef HL_ENABLE_BLOB
#include "blob_install.h"
#endif
#ifdef HL_ENABLE_EVENT_TARGET
#include "event_target_install.h"
#endif
#ifdef HL_ENABLE_DOM_EXCEPTION
#include "dom_exception_install.h"
#endif
#ifdef HL_ENABLE_STRUCTURED_CLONE
#include "structured_clone_install.h"
#endif
#ifdef HL_ENABLE_ABORT_SIGNAL
#include "abort_signal_install.h"
#endif
#if defined(HL_ENABLE_READABLE_STREAM) || defined(HL_ENABLE_WRITABLE_STREAM) || defined(HL_ENABLE_STREAM_PIPE_TO) || defined(HL_ENABLE_TRANSFORM_STREAM)
#include "readable_stream_install.h"
#endif
#ifdef HL_ENABLE_QUEUING_STRATEGIES
#include "queuing_strategies_install.h"
#endif
#include "mod_buffer.h"   /* hl_js_blob_release */

#include "hull/runtime/js_bytecode_cache.h"
#include "hull/runtime/cache_common.h"   /* hl_runtime_cache_seal_prepare */
#include "hull/utils/alloc.h"
#include "hull/http_feature.h"  /* hl_http_ws_registry_free (HTTP-feature seam) */
#include "hull/shared/async_backend.h"
#include "hull/shared/app_entry.h"
#include "hull/limits/runtime.h"
#include "hull/manifest.h"
#include "hull/module_registry.h"
#include "hull/module_resolver.h"
#include "hull/utils/path_normalize.h"
#include "hull/cap/test.h"
#include "hull/cap/db_budget.h"
#include "hull/runtime/test.h"

#include <keel/keel.h>
#include <keel/http_body_reader_multipart.h>
#include <keel/websocket_server.h>

#include "hull/cap/ws.h"
#include "hull/cap/fs_resolve.h"  /* descriptor-relative virtual-root module read */
#include <unistd.h>               /* close */

#include <sh_arena.h>

#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* VFS: O(log n) lookups into sorted entry arrays */
#include "hull/vfs.h"
#include "hull/shared/term_escape.h"   /* hl_eprintf_line (audit 34) */
#include "hull/shared/main_signal.h"   /* app.main's interrupt (gap 7) */
#include "hull/cap/db_registry.h"      /* hl_db_registry_guard_stale_txns */
#include "hull/cap/vm_thread.h"           /* the interrupt run on the VM thread */
#include "hull/shared/work_charge.h"   /* hl_work_bulk_units (audit 39) */
#include "hull/shared/dispatch_meter.h" /* the binding dispatcher */
#include "hull/cap/crypto.h"           /* hl_cap_crypto_random (audit 40) */
#include "hull/utils/secure_zero.h"    /* hl_secure_zero */

/* ── Forward declarations ───────────────────────────────────────────── */

/* Defined in js/async.c - registers hull global (sleep, etc.) */
extern void hl_js_add_hull_global(JSContext *ctx);

/* ── Interrupt handler (gas metering) ───────────────────────────────── */

/* Sticky: once the run is over its budget every poll interrupts again, until
 * the next entry point re-arms it. With QuickJS HULL PATCH 0003 (the next
 * step polls at once after an interrupt) a tripped run cannot get further
 * than a straight line of code - not by catching the error in an async
 * function or a promise job (which turn it into a rejection), nor by a C
 * binding that reported it as an ordinary error. */
static int hl_js_interrupt_handler(JSRuntime *rt, void *opaque)
{
    (void)rt;
    HlJS *js = (HlJS *)opaque;
    if (js->budget_tripped)
        return 1;
    /* The run's wall-clock deadline (cap/run_watchdog.h): QuickJS HULL
     * PATCH 0006 polls here at the next step once the watchdog raised it. */
    if (hl_run_watch_stopped(&js->run_watch)) {
        js->budget_tripped = 1;
        js->budget_timed_out = 1;
        return 1;
    }
    js->instruction_count += HL_JS_INTERRUPT_WEIGHT;
    js->meter_charged += HL_JS_INTERRUPT_WEIGHT;
    if (js->max_instructions > 0 &&
        js->instruction_count > js->max_instructions) {
        js->budget_tripped = 1;
        return 1; /* interrupt - JS_Eval returns exception */
    }
    return 0;
}

/* Charge @p units to the run's budget; 1 once it is (stickily) over. Shared
 * by hl_js_budget_charge (C work a binding does) and the SQL charge below. */
static int js_budget_add(HlJS *js, uint64_t units)
{
    if (!js->budget_tripped && hl_run_watch_stopped(&js->run_watch)) {
        js->budget_tripped = 1;          /* the run's deadline (see above) */
        js->budget_timed_out = 1;
    }
    if (!js->budget_tripped) {
        js->meter_charged += units;
        uint64_t room = (uint64_t)(INT64_MAX - js->instruction_count);
        js->instruction_count = units > room
            ? INT64_MAX : js->instruction_count + (int64_t)units;
        if (js->max_instructions > 0 &&
            js->instruction_count > js->max_instructions)
            js->budget_tripped = 1;
    }
    return js->budget_tripped;
}

/* Work a builtin or the allocator does inside one step (QuickJS HULL PATCH
 * 0005): a String.prototype.indexOf over a large string, a typed-array
 * fill, every block allocated (1 unit per 64 bytes, as Lua patch 0004).
 * Called from inside QuickJS, so it only counts; once over, QuickJS makes
 * the next step poll hl_js_interrupt_handler, which raises (sticky) - and a
 * builtin looping over an unbounded length throws from inside its loop. */
static int hl_js_work_handler(JSRuntime *rt, void *opaque, uint64_t units)
{
    (void)rt;
    return js_budget_add((HlJS *)opaque, units);
}

#ifdef HL_ENABLE_DB
/* SQL work, charged by the SQLite progress handler (cap/db_budget.h) in the
 * interrupt handler's units: a statement runs inside one binding call, where
 * QuickJS never polls. It must not throw from inside SQLite: once over, the
 * statement is interrupted and the binding throws the trip (audit 9 H4). */
static int js_db_budget_charge(void *ud, int64_t units)
{
    return js_budget_add((HlJS *)ud, units > 0 ? (uint64_t)units : 0);
}
#endif

void hl_js_budget_arm(HlJS *js)
{
    hl_js_budget_arm_as(js, HL_RUN_ENTRY);
}

void hl_js_budget_arm_as(HlJS *js, HlRunKind kind)
{
    hl_js_budget_arm_kind(js, kind);
    hl_js_run_tag_new(js);   /* every entry arms: a run of its own (audit 30) */
}

void hl_js_run_tag_new(HlJS *js)
{
    if (!js) return;
    hl_js_run_tag_enter(js, ++js->run_tag_next);
}

void hl_js_run_tag_enter(HlJS *js, uint64_t tag)
{
    if (!js) return;
    js->entry_tag = tag;
    if (js->rt) JS_SetJobTag(js->rt, tag);
}

int hl_js_run_foreign(const HlJS *js)
{
    return js && js->rt && JS_GetJobTag(js->rt) != js->entry_tag;
}

const char *hl_js_trip_reason(const HlJS *js)
{
    if (js && js->budget_txn_failed)
        return "the run waited holding a database transaction";
    return js && js->budget_timed_out ? HL_RUN_TIME_LIMIT_MSG
                                      : "instruction limit exceeded";
}

void hl_js_budget_sink_fold(HlJS *js)
{
    if (!js || !js->budget_sink) return;
    int64_t u = js->instruction_count - js->budget_sink_base;
    if (u > 0)
        *js->budget_sink = u > INT64_MAX - *js->budget_sink
                           ? INT64_MAX : *js->budget_sink + u;
    js->budget_sink_base = js->instruction_count;
}

void hl_js_budget_arm_kind(HlJS *js, HlRunKind kind)
{
    if (!js) return;
    /* The run's wall-clock deadline, its flag cleared before any of the
     * run's code (cap/run_watchdog.h). */
    js->run_kind = (int)kind;
    hl_run_watch_arm(&js->run_watch, hl_run_watchdog_limit_ms(kind));
    if (js->budget_sink && js->budget_sink_deadline) {
        /* Never past the calling case's deadline (HlJS.budget_sink). */
        uint64_t d = 0, seq = 0;
        hl_run_watch_peek(&js->run_watch, &d, &seq);
        if (d == 0 || d > js->budget_sink_deadline)
            hl_run_watch_restore(&js->run_watch, js->budget_sink_deadline);
    }
#ifdef HL_ENABLE_DB
    (void)hl_db_budget_swap(js_db_budget_charge, js);
#endif
    /* A tripped run can leave its interrupt pending on the context (a
     * resolve call that failed at its first poll): never hand it to the
     * next, unrelated run as if a binding had just thrown it. */
    if (js->budget_tripped && js->ctx)
        JS_FreeValue(js->ctx, JS_GetException(js->ctx));
    /* QuickJS HULL PATCH 0010 (audit 41): the run's first poll and first
     * work flush come at the same point every time, not wherever the last
     * run left the step countdown and the deferred work bytes (a poll weighs
     * HL_JS_INTERRUPT_WEIGHT, a flush up to 1024 units). */
    if (js->rt)
        JS_ResetRunPhase(js->rt);
    if (js->budget_sink)
        hl_js_budget_sink_fold(js);   /* counts on from the case's total */
    else
        js->instruction_count = 0;
    js->budget_tripped = 0;
    js->budget_timed_out = 0;
    js->budget_txn_failed = 0;
    js->tui_idle_ms = 0;
    /* The binding meter's CPU reference (shared/dispatch_meter.h): only
     * when no binding call is in progress (a nested run arms inside one). */
    if (js->meter_depth == 0)
        hl_meter_arm(&js->meter);
}

JSValue hl_js_budget_throw(JSContext *ctx)
{
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    JS_ThrowInternalError(ctx, "interrupted (%s)", hl_js_trip_reason(js));
    JS_SetUncatchableException(ctx, 1);
    return JS_EXCEPTION;
}

/* ── The binding dispatcher (shared/dispatch_meter.h) ─────────────────
 *
 * QuickJS HULL PATCH 0011 calls these around every call of a C function
 * Hull made (JS_NewCFunction*, JS_NewCFunctionData; QuickJS's own builtins
 * never). enter refuses a call once the run is over - its budget or its
 * deadline - with the uncatchable trip, and reads the clock, the thread's
 * excluded time and the run's charge meter (every unit charged so far plus
 * the steps and deferred work not yet reported). leave charges the call's
 * wall time past what was charged meanwhile, and when that trips the run it
 * replaces the result with the trip: what the binding did stands, the run
 * ends. A JS binding never blocks across a wait: an op that waits returns a
 * promise at once, so the wait is never inside the call. */

static uint64_t js_meter_reading(HlJS *js, JSContext *ctx)
{
    return js->meter_charged + JS_GetPendingCharge(ctx);
}

static int js_call_enter(JSContext *ctx, void *opaque, JSEmbedderCall *call)
{
    HlJS *js = (HlJS *)opaque;
    if (!js->budget_tripped && hl_run_watch_stopped(&js->run_watch)) {
        js->budget_tripped = 1;
        js->budget_timed_out = 1;
    }
    if (js->budget_tripped) {
        hl_js_budget_throw(ctx);
        return -1;
    }
    js->meter_depth++;   /* also the exit's guard (shared/due.h) */
    call->w[3] = js->max_instructions > 0;
    if (call->w[3]) {
        HlMeterMark m;
        call->w[2] = js_meter_reading(js, ctx);
        hl_meter_begin(&m, js->meter.mode != 0);
        call->w[0] = m.t0;
        call->w[1] = m.x0;
        call->w[4] = m.c0;
        call->w[5] = (uint64_t)m.cpu;
    }
    return 0;
}

static JSValue js_call_leave(JSContext *ctx, void *opaque,
                             JSEmbedderCall *call, JSValue ret)
{
    HlJS *js = (HlJS *)opaque;
    js->meter_depth--;
    if (!call->w[3])
        return ret;
    if (js->budget_tripped)
        return ret;
    int64_t charged = (int64_t)(js_meter_reading(js, ctx) - call->w[2]);
    uint64_t owed = hl_meter_settle(&(HlMeterMark){ .t0 = call->w[0],
            .x0 = call->w[1], .c0 = call->w[4], .cpu = (int)call->w[5] },
        charged, &js->meter);
    if (owed == 0 || !js_budget_add(js, owed))
        return ret;
    if (JS_IsException(ret))
        JS_FreeValue(ctx, JS_GetException(ctx));
    else
        JS_FreeValue(ctx, ret);
    return hl_js_budget_throw(ctx);
}

int hl_js_set_function_list(JSContext *ctx, JSValueConst obj,
                            const JSCFunctionListEntry *tab, int len)
{
    for (int i = 0; i < len; i++) {
        const JSCFunctionListEntry *e = &tab[i];
        if (e->def_type != JS_DEF_CFUNC) {
            if (JS_SetPropertyFunctionList(ctx, obj, e, 1) < 0)
                return -1;
            continue;
        }
        JSValue fn = JS_NewCFunction2(ctx, e->u.func.cfunc.generic, e->name,
                                      e->u.func.length, e->u.func.cproto,
                                      e->magic);
        if (JS_IsException(fn))
            return -1;
        if (JS_DefinePropertyValueStr(ctx, obj, e->name, fn,
                                      e->prop_flags) < 0)
            return -1;
    }
    return 0;
}

int hl_js_budget_charge(JSContext *ctx, uint64_t units)
{
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js) return 0;   /* a worker.dispatch VM: no HlJS, its own budget */
    if (js_budget_add(js, units)) {
        hl_js_budget_throw(ctx);
        return -1;
    }
    return 0;
}

JSRuntime *hl_js_new_runtime_keyed(void)
{
    uint8_t key[JS_HASH_KEY_SIZE];
    JSRuntime *rt;

    if (hl_cap_crypto_random(key, sizeof(key)) != 0) {
        log_error("[js] no randomness for the runtime's hash key");
        return NULL;
    }
    rt = JS_NewRuntimeKeyed(NULL, NULL, key);
    hl_secure_zero(key, sizeof(key));
    /* The input ceilings start at their defaults (QuickJS patch 0012); the
     * app VM gets the manifest's values once it is applied
     * (vt_js_apply_input_limits), a worker.dispatch VM keeps these. */
    if (rt) {
        HlInputLimits l = hl_input_limits_default();
        JS_SetInputLimits(rt, l.json_max_depth, l.json_max_keys,
                          l.regexp_max_source, l.normalize_max_input);
    }
    return rt;
}

int hl_js_gc_for_retry(JSContext *ctx)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    /* A full collection walks every live object: charge it from the heap's
     * size, at the allocator's rate, before it runs (audit 39). */
    if (hl_js_budget_charge(ctx, hl_work_bulk_units(JS_GetMallocSize(rt))))
        return -1;
    JS_RunGC(rt);
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (js) js->offheap_gc_debt = 0;
    return 0;
}

/* ── Module loader ──────────────────────────────────────────────────── */

/*
 * Reject module names that are absolute or contain NULs. Path-traversal
 * (`..`) is NOT rejected here: the resolver builds the full joined
 * path and runs hl_path_normalize, which fails closed if `..` would
 * collapse past the caller's base directory. Letting safe `..` through
 * - e.g. `./../models/user.js` from `routes/users.js` resolves to
 * `models/user.js` - matches the Lua require-gate behaviour.
 *
 * Returns 0 if safe, -1 if absolute.
 */
static int hl_js_validate_module_name(const char *name)
{
    if (name[0] == '/')
        return -1;
    return 0;
}

/*
 * Module name normalizer. For hull: prefix, return as-is.
 * For relative paths, resolve against the application root.
 */
static char *hl_js_module_normalize(JSContext *ctx,
                                       const char *base_name,
                                       const char *name, void *opaque)
{
    (void)base_name;
    (void)opaque;

    /* Defensive NULL guard - QuickJS's module loader is documented to
     * pass non-NULL names, but a NULL slipping through would crash at
     * the strncmp below. Mirrors hl_path_normalize's NULL handling. */
    if (!name) return NULL;

    /* hull:* modules are already normalized */
    if (strncmp(name, "hull:", 5) == 0) {
        /* A segment starting with '_' (hull:_template, hull:kv:_native,
         * hull:db:_internal_conn, ...) is the stdlib's own plumbing: it
         * bypasses the module declaration gate, hull:_template compiles
         * strings into code, and hull:db:_internal_conn is the connection to
         * databases.internal. Only another hull: module may import one - from
         * the app's first import on, not only once the module set is wired:
         * these names are not in the registry, so the import tracker never
         * sees a static import of one, and every static import runs first. */
        HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
        if (js && strstr(name, ":_") && !hl_js_name_is_stdlib(base_name)) {
            JS_ThrowReferenceError(ctx,
                "module '%s' is internal to the Hull stdlib", name);
            return NULL;
        }
        /* A hull: name outside the registry (audit 10; the twin of the Lua
         * require gate in mod_fs.c): a sub-module of a registered one is
         * gated by that parent's declaration, and a name that is neither a
         * registry module nor part of one is not the app's to import - the
         * loader served any stdlib file the registry does not list
         * (hull:verify) with no declaration at all. */
        if (js && !hl_js_name_is_stdlib(base_name) &&
            !hl_module_registry_find_runtime(name, ':')) {
            const HlModuleSpec *pspec = NULL;
            char parent[256];
            size_t nl = strlen(name);
            if (nl < sizeof parent) {
                memcpy(parent, name, nl + 1);
                char *colon;
                while (!pspec && (colon = strrchr(parent, ':')) != NULL &&
                       colon > parent + 4) {
                    *colon = '\0';
                    pspec = hl_module_registry_find_runtime(parent, ':');
                }
            }
            if (!pspec) {
                /* A name the stdlib does not ship is left to the loader's
                 * "unknown hull module" (with its did-you-mean hint). */
                if (js->base.platform_vfs &&
                    hl_vfs_find(js->base.platform_vfs, name)) {
                    JS_ThrowReferenceError(ctx,
                        "module '%s' is not a Hull module an app can import "
                        "(see `hull modules available`)", name);
                    return NULL;
                }
            } else if (js->base.module_set) {
                if (!hl_module_set_contains_spec(js->base.module_set, pspec)) {
                    JS_ThrowReferenceError(ctx,
                        "module '%s' is part of '%s', which is not declared "
                        "in app.manifest (add \"%s@%d\" to modules)",
                        name, pspec->name, pspec->name, (int)pspec->api_major);
                    return NULL;
                }
            } else {
                hl_import_tracker_record(&js->base, pspec->name);
            }
        }
        return js_strdup(ctx, name);
    }

    /* Reject path traversal */
    if (hl_js_validate_module_name(name) != 0) {
        JS_ThrowReferenceError(ctx, "invalid module path: %s", name);
        return NULL;
    }

    /* Relative paths: resolve against app directory */
    if (name[0] == '.') {
        /* Find the directory of the base module */
        const char *last_slash = strrchr(base_name, '/');
        if (last_slash) {
            size_t dir_len = (size_t)(last_slash - base_name);
            size_t name_len = strlen(name);
            /* Overflow guard */
            if (dir_len > SIZE_MAX / 2 || name_len > SIZE_MAX / 2)
                return NULL;
            size_t total = dir_len + 1 + name_len + 1;
            char *resolved = js_malloc(ctx, total);
            if (!resolved)
                return NULL;
            memcpy(resolved, base_name, dir_len);
            resolved[dir_len] = '/';
            memcpy(resolved + dir_len + 1, name, name_len + 1);

            /* Collapse `.` and `..` segments. hl_path_normalize returns
             * -1 if the result would escape past the root (i.e. more
             * `..` than path depth), which is the only traversal case
             * we need to reject. Previously this code rejected any
             * `..` substring before normalizing, which broke valid
             * cross-directory imports like `./../models/user.js` from
             * routes/users.js - a regression vs the Lua-side require
             * gate which already normalized correctly. */
            if (hl_path_normalize(resolved) != 0) {
                js_free(ctx, resolved);
                JS_ThrowReferenceError(ctx, "invalid module path: %s", name);
                return NULL;
            }

            /* Normalizing drops `.` segments and the leading "./", so a
             * relative name can collapse to a bare "hull:..." -
             * "./hull:db:_internal_conn" from "./app.js" - which QuickJS
             * then finds among the native modules, and the loader serves
             * from the stdlib, under exactly that name: the ':_' rule above
             * (checked on the raw specifier) never saw it. A path is never
             * a hull: module; the stdlib is reached by its hull: name. */
            if (strncmp(resolved, "hull:", 5) == 0) {
                js_free(ctx, resolved);
                JS_ThrowReferenceError(ctx,
                    "invalid module path: %s (import a Hull module by its "
                    "hull: name)", name);
                return NULL;
            }
            return resolved;
        }
    }

    /* A bare name is used as given; one spelled "hull:" took the branch
     * above, so this one cannot name a stdlib module. */
    return js_strdup(ctx, name);
}

/*
 * Module-declaration gate for native modules. See internal.h for
 * the contract. Used by each mod_*.c init callback so QuickJS can
 * refuse imports of undeclared first-party modules at the same
 * boundary where the Lua require() gate fires (mod_fs.c).
 */
int hl_js_check_module_declared(JSContext *ctx,
                                 const char *canonical_name,
                                 const char *runtime_name)
{
    HlJS *js = JS_GetContextOpaque(ctx);
    if (!js) return 0;

    const HlModuleSpec *spec = hl_module_registry_find(canonical_name);
    if (!spec) return 0;  /* private / not registry-known - pass through */

    /* module_set wired (post-manifest): gate immediately. */
    if (js->base.module_set) {
        if (hl_module_set_contains_spec(js->base.module_set, spec)) return 0;

        char deps_buf[128];
        hl_module_registry_format_deps(spec, deps_buf, sizeof(deps_buf));
        char deps_part[160] = {0};
        if (deps_buf[0])
            snprintf(deps_part, sizeof(deps_part), " (also needs: %s)", deps_buf);

        JS_ThrowReferenceError(ctx,
            "module '%s' is not declared in app.manifest. "
            "Add \"%s@%d\" to the modules array%s. "
            "See `hull modules available` for the full list.",
            runtime_name, spec->name, (int)spec->api_major, deps_part);
        return -1;
    }

    /* Pre-manifest window: record the canonical name. serve.c validates
     * the tracker after the resolver runs, so undeclared imports that
     * slip through this window get caught synchronously at app-load
     * time. */
    hl_import_tracker_record(&js->base, spec->name);
    return 0;
}

/* Build-cap-optional module ("hull/gpu@1?") the build lacks: synthesize a stub
 * whose single conventional export - the last ':' segment, which matches the
 * native module's export name (hull:gpu -> `gpu`, hull:compute -> `compute`) -
 * is null. So `import { gpu } from "hull:gpu"` binds null on a base binary and
 * the real object on a GPU binary, letting the app branch on it. */
static const char *hl_js_module_last_seg(const char *module_name)
{
    const char *seg = strrchr(module_name, ':');
    return seg ? seg + 1 : module_name;
}

static int hl_js_optional_stub_init(JSContext *ctx, JSModuleDef *m)
{
    JSAtom nm = JS_GetModuleName(ctx, m);
    const char *mn = JS_AtomToCString(ctx, nm);
    JS_FreeAtom(ctx, nm);
    if (mn) {
        JS_SetModuleExport(ctx, m, hl_js_module_last_seg(mn), JS_NULL);
        JS_FreeCString(ctx, mn);
    }
    return 0;
}

static JSModuleDef *hl_js_optional_stub(JSContext *ctx, const char *module_name)
{
    JSModuleDef *m = JS_NewCModule(ctx, module_name, hl_js_optional_stub_init);
    if (!m) return NULL;
    JS_AddModuleExport(ctx, m, hl_js_module_last_seg(module_name));
    return m;
}

/* Manifest-extraction lenient stub (issue #114 / #426). Distinct from the
 * optional-module stub above: that one exports a null the app deliberately
 * branches on (`if (gpu) ...`), so it MUST stay null. This one stands in for a
 * feature-module stdlib file that isn't in the transient extractor's base VFS
 * (e.g. hull:db when SQLite rides a composed feature). Such a stdlib module may
 * do capability work at import time - hull:attachment.js does
 * `const db = dbModule.default();` at top level - which would throw against a
 * null export and abort extraction (now fatal since #426's rejected-eval check).
 * Export a PERMISSIVE self-returning callable proxy instead: every property read
 * and every call yields the proxy again and never throws, so the stdlib module's
 * top-level runs, app.manifest() is reached, and the authoritative manifest is
 * captured. Bound only to feature-module imports during extraction, never to the
 * manifest object itself, so it cannot corrupt the captured manifest. Symbol keys
 * and `then` resolve to undefined so the value is not mistaken for a thenable or
 * an iterable during extraction. Scoped to js->manifest_extract_lenient - never a
 * real app load. */
static int hl_js_lenient_stub_init(JSContext *ctx, JSModuleDef *m)
{
    static const char SRC[] =
        "(function(){var x;var e=function(){return '';};"
        "var h={get:function(t,p){"
        "if(p===Symbol.toPrimitive)return e;"
        "if(typeof p==='symbol')return undefined;"
        "if(p==='then')return undefined;"
        "if(p==='toString'||p==='valueOf')return e;"
        "return x;},"
        "apply:function(){return x;},"
        "construct:function(){return x;}};"
        "x=new Proxy(function(){},h);return x;})()";
    JSValue permissive = JS_Eval(ctx, SRC, sizeof(SRC) - 1,
                                 "<hull-lenient-stub>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(permissive)) {
        JS_FreeValue(ctx, permissive);
        permissive = JS_NULL;   /* degrade to the old null export, never abort */
    }

    JSAtom nm = JS_GetModuleName(ctx, m);
    const char *mn = JS_AtomToCString(ctx, nm);
    JS_FreeAtom(ctx, nm);
    if (!mn) {
        JS_FreeValue(ctx, permissive);
        return 0;
    }
    const char *seg = hl_js_module_last_seg(mn);
    /* Set both the conventional last-segment export and `default`, so a named
     * `import { db } from` and a `import db from` both bind the permissive value.
     * JS_SetModuleExport consumes one reference per call - dup for the second. */
    int seg_is_default = (strcmp(seg, "default") == 0);
    if (seg_is_default) {
        JS_SetModuleExport(ctx, m, "default", permissive);
    } else {
        JS_SetModuleExport(ctx, m, seg, JS_DupValue(ctx, permissive));
        JS_SetModuleExport(ctx, m, "default", permissive);
    }
    JS_FreeCString(ctx, mn);
    return 0;
}

static JSModuleDef *hl_js_lenient_stub(JSContext *ctx, const char *module_name)
{
    JSModuleDef *m = JS_NewCModule(ctx, module_name, hl_js_lenient_stub_init);
    if (!m) return NULL;
    const char *seg = hl_js_module_last_seg(module_name);
    JS_AddModuleExport(ctx, m, seg);
    if (strcmp(seg, "default") != 0)
        JS_AddModuleExport(ctx, m, "default");
    return m;
}

/*
 * Module loader. Handles:
 * 1. hull:* prefix → built-in modules (registered at init time)
 * 2. Relative paths → load from filesystem (dev mode)
 */
static JSModuleDef *hl_js_module_loader(JSContext *ctx,
                                           const char *module_name,
                                           void *opaque)
{
    HlJS *js = (HlJS *)opaque;

    /* hull:* modules are pre-registered as native C modules - QuickJS
     * resolves them automatically. If we get here, it wasn't found as
     * a native module, so check the embedded JS stdlib registry. */
    if (strncmp(module_name, "hull:", 5) == 0) {
        /* Capability-aware gate. If the runtime has a resolved module
         * set wired AND the name maps to a known first-party module
         * not in that set, refuse before doing the VFS lookup. Names
         * outside the registry fall through to the normal "unknown
         * hull module" error.
         *
         * If module_set isn't wired yet (top-of-file import running
         * before app.manifest()), record the canonical name in the
         * runtime's import tracker. serve.c validates the tracker
         * against the resolved set after manifest extraction. */
        const HlModuleSpec *spec =
            hl_module_registry_find_runtime(module_name, ':');
        if (spec) {
            if (js->base.module_set) {
                if (!hl_module_set_contains_spec(js->base.module_set, spec)) {
                    /* Optional module the build lacks ("hull/gpu@1?"): return a
                     * null-export stub so `import { gpu } from "hull:gpu"` binds
                     * null and the app can fall back, instead of throwing. */
                    if (hl_module_set_optional_absent_spec(js->base.module_set,
                                                           spec))
                        return hl_js_optional_stub(ctx, module_name);

                    char deps_buf[128];
                    hl_module_registry_format_deps(spec, deps_buf, sizeof(deps_buf));
                    char deps_part[160] = {0};
                    if (deps_buf[0])
                        snprintf(deps_part, sizeof(deps_part),
                                 " (also needs: %s)", deps_buf);
                    JS_ThrowReferenceError(ctx,
                        "module '%s' is not declared in app.manifest. "
                        "Add \"%s@%d\" to the modules array%s. "
                        "See `hull modules available` for the full list.",
                        module_name, spec->name, (int)spec->api_major, deps_part);
                    return NULL;
                }
            } else {
                hl_import_tracker_record(&js->base, spec->name);
            }
        }

        if (js->base.platform_vfs) {
            const HlEntry *e = hl_vfs_find(js->base.platform_vfs, module_name);
            if (e) {
                /* QuickJS lexer requires a '\0' sentinel after the
                 * source buffer; xxd arrays lack one, so copy. The copy also
                 * carries the export-freezing footer (audit 18). */
                size_t flen = 0;
                char *src = hl_js_stdlib_source_frozen(ctx, module_name,
                                                       (const char *)e->data,
                                                       (size_t)e->len, &flen);
                if (!src) return NULL;
                JSValue func = hl_js_compile_module_cached(
                    ctx, src, flen, module_name);
                js_free(ctx, src);
                if (JS_IsException(func))
                    return NULL;
                JSModuleDef *m = (JSModuleDef *)JS_VALUE_GET_PTR(func);
                JS_FreeValue(ctx, func);
                return m;
            }
        }
        /* A registry-KNOWN hull:* module that needs a build-time cap this
         * binary lacks (compiled out / not composed, e.g. hull:gpu on a
         * non-GPU binary) and that reached here with no native reg + no VFS
         * entry: at top-of-file import time the module_set isn't wired yet, so
         * we can't tell if it was declared optional. Return a null-export stub
         * and defer the decision - the resolver + import tracker run right after
         * manifest extraction and still REJECT a non-optional or undeclared
         * import, while an optional one ("hull/gpu@1?") resolves to null so the
         * app can fall back. Scoped to build-cap-absent modules so a module
         * missing for other reasons (unconfigured runtime) still throws here. */
        if (spec && !js->base.module_set &&
            hl_module_needs_absent_build_cap(spec))
            return hl_js_optional_stub(ctx, module_name);

        /* Manifest-extraction leniency (issue #114): a transient runtime reading
         * only app.manifest() can't resolve a feature-module stdlib file that
         * rides the composed feature (e.g. hull:tui, whose stdlib .js is not in
         * the base VFS). Stub it so the top-level runs and the manifest is
         * captured. Never set on a real app load, so undeclared imports there
         * still throw below. */
        if (js->manifest_extract_lenient)
            return hl_js_lenient_stub(ctx, module_name);

        /* "hull:something" that isn't a known native and isn't in the
         * VFS stdlib - almost always a typo. Probe the registry for a
         * near match and surface "did you mean?" if anything is close. */
        {
            char short_name[64];
            size_t i = 0;
            const char *src = module_name + 5;  /* skip "hull:" */
            while (*src && i + 1 < sizeof(short_name)) {
                short_name[i++] = (*src == ':') ? '/' : *src;
                src++;
            }
            short_name[i] = '\0';
            const HlModuleSpec *guess = hl_module_registry_suggest(short_name);
            if (guess) {
                char hint[128];
                const char *g = guess->name;
                size_t hpos = 0;
                while (*g && hpos + 1 < sizeof(hint)) {
                    hint[hpos++] = (*g == '/') ? ':' : *g;
                    g++;
                }
                hint[hpos] = '\0';
                JS_ThrowReferenceError(ctx,
                    "unknown hull module: %s - did you mean import \"%s\"?",
                    module_name, hint);
                return NULL;
            }
        }
        JS_ThrowReferenceError(ctx, "unknown hull module: %s", module_name);
        return NULL;
    }

    /* Check embedded app JS modules via VFS (hull build / make APP_DIR) */
    if (hl_vfs_embedded(js->base.app_vfs)) {
        /* The normalizer may prepend the app dir path to relative imports
         * (e.g. "examples/todo/./locales/en.json").  Embedded entries use
         * the canonical "./" form, so find that suffix. */
        const char *lookup = module_name;
        const char *dot_slash = strstr(module_name, "/./");
        if (dot_slash)
            lookup = dot_slash + 1; /* points to "./" */

        const HlEntry *e = hl_vfs_find(js->base.app_vfs, lookup);
        if (!e && lookup != module_name)
            e = hl_vfs_find(js->base.app_vfs, module_name);

        /* A nested relative import that needed `..` collapse normalizes to a
         * bare app-relative name ("lib/auth.js" imported via "./../lib/auth.js"
         * from "routes/users.js"), but embedded entries are keyed with the
         * canonical "./" prefix ("./lib/auth.js"). Try the "./"-prefixed form so
         * a BUILT modular app resolves nested imports the same way dev does.
         * Mirrors the Lua embedded-VFS key resolution in mod_fs.c. */
        char dot_key[HL_MODULE_PATH_MAX];
        if (!e && module_name[0] != '/' && module_name[0] != '.') {
            int dk = snprintf(dot_key, sizeof(dot_key), "./%s", module_name);
            if (dk > 0 && (size_t)dk < sizeof(dot_key))
                e = hl_vfs_find(js->base.app_vfs, dot_key);
        }

        if (e && e->name[0] == '.') {
            /* Check it's a JS/JSON entry (not Lua-only) */
            size_t elen = strlen(e->name);
            /* A TypeScript module is embedded as its erased JavaScript (hull
             * build embeds the pipeline's generated entry under its name). */
            int is_js = (elen >= 3 && strcmp(e->name + elen - 3, ".js") == 0) ||
                        hl_app_entry_is_ts(e->name);
            int is_json = (elen >= 5 && strcmp(e->name + elen - 5, ".json") == 0);

            if (is_js || is_json) {
                const char *src = (const char *)e->data;
                size_t src_len = e->len;
                char *buf = NULL;

                /* QuickJS lexer requires a '\0' sentinel after the
                 * source buffer; xxd arrays lack one, so copy for
                 * plain JS files. JSON wrapping below already
                 * null-terminates via the suffix copy. */
                if (is_js && !is_json) {
                    buf = js_malloc(ctx, src_len + 1);
                    if (!buf) return NULL;
                    memcpy(buf, src, src_len);
                    buf[src_len] = '\0';
                    src = buf;
                }

                /* JSON → wrap as export default JSON.parse(`...`)
                 * Escape \, ` and ${ so the template literal passes
                 * the original JSON bytes through to JSON.parse. */
                if (is_json) {
                    const char *pfx = "export default JSON.parse(`";
                    const char *sfx = "`);\n";
                    size_t plen = strlen(pfx), slen = strlen(sfx);

                    /* Count chars that need a backslash prefix */
                    size_t extra = 0;
                    for (size_t k = 0; k < src_len; k++) {
                        if (src[k] == '\\' || src[k] == '`')
                            extra++;
                        else if (src[k] == '$' && k + 1 < src_len &&
                                 src[k + 1] == '{')
                            extra++;
                    }

                    size_t wrap_len = plen + src_len + extra + slen;
                    buf = js_malloc(ctx, wrap_len + 1);
                    if (!buf) return NULL;
                    memcpy(buf, pfx, plen);

                    size_t pos = plen;
                    for (size_t k = 0; k < src_len; k++) {
                        if (src[k] == '\\' || src[k] == '`') {
                            buf[pos++] = '\\';
                            buf[pos++] = src[k];
                        } else if (src[k] == '$' && k + 1 < src_len &&
                                   src[k + 1] == '{') {
                            buf[pos++] = '\\';
                            buf[pos++] = '$';
                        } else {
                            buf[pos++] = src[k];
                        }
                    }

                    memcpy(buf + pos, sfx, slen + 1);
                    src = buf;
                    src_len = pos + slen;
                }

                JSValue func = hl_js_compile_module_cached(
                    ctx, src, src_len, module_name);
                if (buf) js_free(ctx, buf);
                if (JS_IsException(func))
                    return NULL;
                JSModuleDef *m = (JSModuleDef *)JS_VALUE_GET_PTR(func);
                JS_FreeValue(ctx, func);
                return m;
            }
        }
    }

    /* Load from filesystem (development mode). Development only: a built
     * binary runs the modules it was built with, not one planted beside it
     * in its working directory (audit 17). */
    if (hl_vfs_embedded(js->base.app_vfs)) {
        JS_ThrowReferenceError(ctx, "module not found: %s (not embedded in "
                               "this build)", module_name);
        return NULL;
    }
    if (!js->app_dir) {
        JS_ThrowReferenceError(ctx, "no app directory configured");
        return NULL;
    }

    /* Read the module through the descriptor-relative virtual-root resolver
     * rather than reopening a reconstructed host path (which follows a module
     * symlink out of the app root and reintroduces a resolve->check->open
     * TOCTOU). After the normalizer collapses `.`/`..`, module_name is either an
     * absolute host path (dev, base loaded from an absolute path) or a clean
     * app-relative path. Derive the app-relative tail: an absolute name MUST be
     * under the app root (else refuse); a relative name is used as-is. Then open
     * the app root fd and resolve beneath it with contained-follow semantics, so
     * an in-root symlink is followed but one escaping the root is clamped and can
     * never read a host object outside the app. Mirrors the Lua loader. */
    const char *relpath = module_name;
    if (module_name[0] == '/') {
        size_t adl = strlen(js->app_dir);
        while (adl > 0 && js->app_dir[adl - 1] == '/') adl--;
        if (strncmp(module_name, js->app_dir, adl) == 0 &&
            (module_name[adl] == '/' || module_name[adl] == '\0')) {
            relpath = module_name + adl;
            while (*relpath == '/') relpath++;
        } else {
            JS_ThrowReferenceError(ctx, "module not found: %s", module_name);
            return NULL;
        }
    }

    /* A pipeline generation entry shadows the file: its checked bytes load
     * under the file's name, and the file is not read (shared/
     * generation.h). */
    const HlEntry *ov = hl_vfs_overlay_find(relpath);
    char *buf;
    size_t nread;
    if (ov) {
        buf = js_malloc(ctx, (size_t)ov->len + 1);
        if (!buf) return NULL;
        memcpy(buf, ov->data, ov->len);
        nread = ov->len;
        buf[nread] = '\0';
    } else {
        FILE *f = NULL;
        const char *fserr = NULL;
        int root_fd = hl_fs_open_base(js->app_dir, &fserr);
        if (root_fd >= 0) {
            int mfd = hl_fs_open_at(root_fd, relpath, HL_FS_OPEN_READ, 0, &fserr);
            close(root_fd);
            if (mfd >= 0) {
                f = fdopen(mfd, "rb");
                if (!f) close(mfd);
            }
        }
        if (!f) {
            JS_ThrowReferenceError(ctx, "module not found: %s", module_name);
            return NULL;
        }
        if (hl_app_name_is_ts(relpath)) {
            /* TypeScript runs only as the pipeline's erased output: its
             * bytes on disk are not JavaScript (docs/typescript_design.md
             * §4.4). A name with no file is "module not found", as for
             * JavaScript (a dynamic import probing for one tells them
             * apart). */
            fclose(f);
            JS_ThrowReferenceError(ctx, "module %s is TypeScript and was not "
                                   "erased by the build pipeline (only an app "
                                   "with an app.ts / app.mts entry or a "
                                   "hull.build.json runs it)", module_name);
            return NULL;
        }

        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        if (size < 0 || size > HL_MODULE_MAX_SIZE) {
            fclose(f);
            JS_ThrowReferenceError(ctx, "module too large: %s", module_name);
            return NULL;
        }
        if (fseek(f, 0, SEEK_SET) != 0) {
            fclose(f);
            JS_ThrowInternalError(ctx, "seek failed: %s", module_name);
            return NULL;
        }

        buf = js_malloc(ctx, (size_t)size + 1);
        if (!buf) {
            fclose(f);
            return NULL;
        }
        nread = fread(buf, 1, (size_t)size, f);
        int read_err = ferror(f);
        fclose(f);
        if (read_err || nread != (size_t)size) {
            js_free(ctx, buf);
            return NULL;
        }
        buf[nread] = '\0';

        /* Under --verify-sig only a signed module, with the bytes that were
         * signed, may load (one planted beside the app, or swapped after the
         * startup check). */
        if (hl_vfs_disk_gate_check(relpath, buf, nread) != 0) {
            js_free(ctx, buf);
            JS_ThrowReferenceError(ctx, "module %s is not a signed file "
                                   "(--verify-sig)", relpath);
            return NULL;
        }
    }

    /* JSON file → wrap as: export default JSON.parse(`...`)
     * Escape \, ` and ${ so the template literal passes the original
     * JSON bytes through to JSON.parse (same logic as embedded path). */
    size_t mname_len = strlen(module_name);
    if (mname_len >= 5 &&
        strcmp(module_name + mname_len - 5, ".json") == 0) {
        const char *prefix = "export default JSON.parse(`";
        const char *suffix = "`);\n";
        size_t prefix_len = strlen(prefix);
        size_t suffix_len = strlen(suffix);

        /* Count chars that need a backslash prefix */
        size_t extra = 0;
        for (size_t k = 0; k < nread; k++) {
            if (buf[k] == '\\' || buf[k] == '`')
                extra++;
            else if (buf[k] == '$' && k + 1 < nread && buf[k + 1] == '{')
                extra++;
        }

        size_t wrap_len = prefix_len + nread + extra + suffix_len;
        char *wrap = js_malloc(ctx, wrap_len + 1);
        if (!wrap) { js_free(ctx, buf); return NULL; }
        memcpy(wrap, prefix, prefix_len);

        size_t pos = prefix_len;
        for (size_t k = 0; k < nread; k++) {
            if (buf[k] == '\\' || buf[k] == '`') {
                wrap[pos++] = '\\';
                wrap[pos++] = buf[k];
            } else if (buf[k] == '$' && k + 1 < nread &&
                       buf[k + 1] == '{') {
                wrap[pos++] = '\\';
                wrap[pos++] = '$';
            } else {
                wrap[pos++] = buf[k];
            }
        }

        memcpy(wrap + pos, suffix, suffix_len + 1);
        js_free(ctx, buf);
        buf = wrap;
        nread = pos + suffix_len;
    }

    /* Compile as module (with bytecode cache transparently in front) */
    JSValue func = hl_js_compile_module_cached(ctx, buf, nread, module_name);
    js_free(ctx, buf);

    if (JS_IsException(func))
        return NULL;

    /* js_module_loader convention: return the module def from the
     * compiled module function */
    JSModuleDef *m = (JSModuleDef *)JS_VALUE_GET_PTR(func);
    JS_FreeValue(ctx, func);
    return m;
}

/* ── Sandbox: remove dangerous globals ──────────────────────────────── */

int hl_js_poison_code_constructors(JSContext *ctx)
{
    /* Run as host code (JS_Eval), before any app code. The stub keeps the
     * original's name, so `fn.constructor.name === "AsyncFunction"` - the usual
     * way to tell an async function apart - still works. */
    static const char src[] =
        "(function () {\n"
        "  'use strict';\n"
        "  const kinds = [function () {}, async function () {},\n"
        "                 function* () {}, async function* () {}];\n"
        "  for (const f of kinds) {\n"
        "    const proto = Object.getPrototypeOf(f);\n"
        "    const name = proto.constructor.name;\n"
        "    const stub = { [name]: function () {\n"
        "      throw new TypeError('code generation from strings is disabled');\n"
        "    } }[name];\n"
        "    Object.defineProperty(proto, 'constructor', { value: stub,\n"
        "      writable: false, enumerable: false, configurable: false });\n"
        "  }\n"
        "})();\n";
    JSValue r = JS_Eval(ctx, src, sizeof src - 1, "<hull:sandbox>",
                        JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return -1;
    }
    JS_FreeValue(ctx, r);
    return 0;
}

static void hl_js_sandbox(JSContext *ctx)
{
    JSValue global = JS_GetGlobalObject(ctx);

    /* Remove eval() - dynamic code execution risk */
    JSAtom eval_atom = JS_NewAtom(ctx, "eval");
    JS_DeleteProperty(ctx, global, eval_atom, 0);
    JS_FreeAtom(ctx, eval_atom);

    /* Remove Function constructor - prevents new Function("...") code
     * execution.  Removing eval alone is insufficient because the
     * Function constructor can independently compile and execute
     * arbitrary code strings. */
    JSAtom fn_atom = JS_NewAtom(ctx, "Function");
    JS_DeleteProperty(ctx, global, fn_atom, 0);
    JS_FreeAtom(ctx, fn_atom);

    JS_FreeValue(ctx, global);
}

/* ── Console polyfill (routes through rxi/log.c) ────────────────────── */

static JSValue js_console_log_impl(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv, int magic)
{
    (void)this_val;
    static const int levels[] = { LOG_INFO, LOG_WARN, LOG_ERROR, LOG_INFO };
    int level = (magic >= 0 && magic < 4) ? levels[magic] : LOG_INFO;
    /* A throwing toString fails the call (audit 24). */
    if (hl_js_log_args(ctx, level, "js", "[app]", argc, argv) < 0)
        return JS_EXCEPTION;
    return JS_UNDEFINED;
}

static void hl_js_add_console(JSContext *ctx)
{
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue console = JS_NewObject(ctx);

    JS_SetPropertyStr(ctx, console, "log",
        JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_console_log_impl,
                             "log", 1, JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(ctx, console, "warn",
        JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_console_log_impl,
                             "warn", 1, JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(ctx, console, "error",
        JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_console_log_impl,
                             "error", 1, JS_CFUNC_generic_magic, 2));
    JS_SetPropertyStr(ctx, console, "info",
        JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_console_log_impl,
                             "info", 1, JS_CFUNC_generic_magic, 3));

    JS_SetPropertyStr(ctx, global, "console", console);
    JS_FreeValue(ctx, global);
}

/* ── Public API ─────────────────────────────────────────────────────── */

int hl_js_init(HlJS *js, const HlJSConfig *cfg)
{
    if (!js || !cfg)
        return -1;

    /* Zero everything after the caller-set base (base is the first member;
     * copying it out and back would put its 64 KiB policy span on the
     * stack). */
    memset((char *)js + sizeof(js->base), 0, sizeof(*js) - sizeof(js->base));
    /* Unlimited while init runs its own setup code; the app's limit applies
     * from the end of init (a small limit tripped in Hull's own setup). */
    js->max_instructions = 0;
    js->max_heap_bytes = cfg->max_heap_bytes;
    js->max_stack_bytes = cfg->max_stack_bytes;
#ifdef HL_ENABLE_DB
    hl_db_note_heap_limit(cfg->max_heap_bytes);   /* SQLITE_LIMIT_LENGTH */
#endif

    /* Create runtime (using default allocator for now;
     * custom KlAllocator routing added when Keel is linked) */
    /* QuickJS HULL PATCH 0009: the atom / Map hashes are keyed per
     * runtime (audit 40); no randomness fails init. */
    js->rt = hl_js_new_runtime_keyed();
    if (!js->rt)
        return -1;

    JS_SetMemoryLimit(js->rt, cfg->max_heap_bytes);
    JS_SetMaxStackSize(js->rt, cfg->max_stack_bytes);
    JS_SetGCThreshold(js->rt, cfg->gc_threshold);

    /*
     * Stack-top contract for JS_Eval call sites in Hull:
     *
     * QuickJS captures the C stack pointer at JS_NewRuntime time
     * (above, inside the constructor) and computes the stack-overflow
     * ceiling as `rt->stack_top - max_stack_bytes`. Every JS_Eval call
     * is then checked against that ceiling.
     *
     * For top-level JS_Eval entry points called from C at the SAME
     * stack depth as JS_NewRuntime (e.g. hl_js_load_app, called during
     * app_context init), this is a non-issue.
     *
     * For top-level JS_Eval entry points called from C at a DEEPER
     * stack depth than JS_NewRuntime (e.g. vt_js_run_test_file, called
     * through the shared test_runner), the available JS stack shrinks
     * by the C-frame difference - and small test scripts can spuriously
     * trip "stack overflow" because the runtime measures depth from
     * the wrong base.
     *
     * The rule: any C function that calls JS_Eval at a stack depth
     * not reached during JS_NewRuntime must call JS_UpdateStackTop(rt)
     * first to re-anchor the base. This is a no-op when the depth is
     * the same, and corrects the base when it's deeper. Module-loader
     * sites (js_module_loader, called BY JS_Eval) must NOT reset -
     * they're already inside JS execution.
     */

    /* Set interrupt handler for gas metering */
    JS_SetInterruptHandler(js->rt, hl_js_interrupt_handler, js);
    JS_SetWorkHandler(js->rt, hl_js_work_handler, js);
    /* QuickJS HULL PATCH 0006: the run watchdog's flag (cap/run_watchdog.h). */
    JS_SetStopFlag(js->rt, &js->run_watch.stop);
    /* QuickJS HULL PATCH 0011: every binding call is measured. */
    JS_SetEmbedderCallHooks(js->rt, js_call_enter, js_call_leave, js);

    /* The code-cache seal key, read now - before the kernel sandbox
     * narrows file access (see hl_runtime_cache_seal_prepare). */
    hl_runtime_cache_seal_prepare();

    /* Set module loader */
    JS_SetModuleLoaderFunc(js->rt, hl_js_module_normalize,
                           hl_js_module_loader, js);

    /* Create context with selected intrinsics (NO eval) */
    js->ctx = JS_NewContextRaw(js->rt);
    if (!js->ctx) {
        JS_FreeRuntime(js->rt);
        js->rt = NULL;
        return -1;
    }

    /* Add intrinsics - eval intrinsic is needed for JS_Eval() from C,
     * but we remove the JS-visible eval() global in sandbox step */
    JS_AddIntrinsicBaseObjects(js->ctx);
    JS_AddIntrinsicDate(js->ctx);
    JS_AddIntrinsicEval(js->ctx);
    JS_AddIntrinsicStringNormalize(js->ctx);
    JS_AddIntrinsicRegExpCompiler(js->ctx);
    JS_AddIntrinsicRegExp(js->ctx);
    JS_AddIntrinsicJSON(js->ctx);
    JS_AddIntrinsicProxy(js->ctx);
    JS_AddIntrinsicMapSet(js->ctx);
    JS_AddIntrinsicTypedArrays(js->ctx);
    JS_AddIntrinsicPromise(js->ctx);
    /* NOT JS_AddIntrinsicWeakRef: WeakRef / FinalizationRegistry let app
     * code observe the collector, and a cleanup callback runs whenever a
     * GC finds its target - inside whatever request, timer or callback is
     * running then, on that run's budget and connection (audit 10). Nothing
     * in the stdlib uses them; the worker.dispatch VM deletes them too. */

    /* Keep the original Function.prototype.toString for worker.dispatch -
     * before the sandbox removes the Function global, and before app code
     * can replace it. */
    {
        JSValue fts = JS_Eval(js->ctx, "Function.prototype.toString",
                              sizeof "Function.prototype.toString" - 1,
                              "<hull:init>", JS_EVAL_TYPE_GLOBAL);
        JSValue *slot = malloc(sizeof *slot);
        if (JS_IsException(fts) || !JS_IsFunction(js->ctx, fts) || !slot) {
            JS_FreeValue(js->ctx, JS_IsException(fts)
                                  ? JS_GetException(js->ctx) : fts);
            free(slot);
            log_error("[hull:c] could not keep Function.prototype.toString");
            return -1;
        }
        *slot = fts;
        js->fn_to_string = slot;
    }

    /* Apply sandbox (remove eval global, etc.) */
    hl_js_sandbox(js->ctx);
    if (hl_js_poison_code_constructors(js->ctx) != 0) {
        log_error("[hull:c] could not disable the Function constructors");
        return -1;
    }

    /* Add console polyfill */
    hl_js_add_console(js->ctx);

    /* Add hull global (sleep, etc.) */
    hl_js_add_hull_global(js->ctx);

    /* Store HlJS pointer in context opaque for C functions to access */
    JS_SetContextOpaque(js->ctx, js);
    js->base.due.vmt = &js->base.vm_thread;
    js->base.due.bindings = &js->meter_depth;

    /* The internal store, before any module registers into it. */
    {
        JSValue store = JS_NewObjectProto(js->ctx, JS_NULL);
        JSValue *slot = JS_IsException(store) ? NULL : malloc(sizeof *slot);
        if (!slot) {
            JS_FreeValue(js->ctx, store);
            log_error("[hull:c] could not create the internal store");
            hl_js_free(js);
            return -1;
        }
        *slot = store;
        js->internals = slot;
    }

    /* globalThis.__hull_manifest: reserved before any app code runs - a
     * non-configurable getter onto the C-held manifest, with no setter. An
     * app can neither replace it nor define its own before app.manifest(). */
    if (hl_js_define_manifest_global(js->ctx) != 0) {
        log_error("[hull:c] could not reserve __hull_manifest");
        hl_js_free(js);
        return -1;
    }

    /* Register worker VM init hooks (e.g. db.* for worker.dispatch).
     * Must happen before modules are registered since module init may
     * trigger worker VM creation. */
#ifdef HL_ENABLE_DB
    if (js->base.db_registry)
        hl_js_worker_db_init();
#endif

    /* Register hull:* built-in modules */
    if (hl_js_register_modules(js) != 0) {
        hl_js_free(js);
        return -1;
    }

    /* Register embedded JS stdlib modules */
    if (hl_js_register_stdlib(js) != 0) {
        hl_js_free(js);
        return -1;
    }
#ifdef HL_ENABLE_EVENT_TARGET
    JSValue trusted_event_factory = JS_UNDEFINED;
    if (hl_js_install_event_target(js->ctx, &trusted_event_factory) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_DOM_EXCEPTION
    if (hl_js_install_dom_exception(js->ctx) != 0) {
#ifdef HL_ENABLE_EVENT_TARGET
        JS_FreeValue(js->ctx, trusted_event_factory);
#endif
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_ABORT_SIGNAL
    if (hl_js_install_abort_signal(js->ctx, trusted_event_factory) != 0) {
        JS_FreeValue(js->ctx, trusted_event_factory);
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_EVENT_TARGET
    JS_FreeValue(js->ctx, trusted_event_factory);
#endif
#if defined(HL_ENABLE_STREAM_PIPE_TO) || defined(HL_ENABLE_FETCH)
    JSValue pipe_readable_ops = JS_UNDEFINED;
#endif
#ifdef HL_ENABLE_STREAM_PIPE_TO
    JSValue pipe_writable_ops = JS_UNDEFINED;
#endif
#ifdef HL_ENABLE_READABLE_STREAM
    if (hl_js_install_readable_stream(js->ctx,
#if defined(HL_ENABLE_STREAM_PIPE_TO) || defined(HL_ENABLE_FETCH)
                                      &pipe_readable_ops
#else
                                      NULL
#endif
                                      ) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_HEADERS
    if (hl_js_install_headers(js->ctx,
#ifdef HL_ENABLE_FETCH
                              pipe_readable_ops
#else
                              JS_UNDEFINED
#endif
                              ) != 0) {
#if defined(HL_ENABLE_STREAM_PIPE_TO) || defined(HL_ENABLE_FETCH)
        JS_FreeValue(js->ctx, pipe_readable_ops);
#endif
        hl_js_free(js);
        return -1;
    }
#if defined(HL_ENABLE_FETCH) && !defined(HL_ENABLE_STREAM_PIPE_TO)
    JS_FreeValue(js->ctx, pipe_readable_ops);
#endif
#endif
#ifdef HL_ENABLE_WRITABLE_STREAM
    if (hl_js_install_writable_stream(js->ctx,
#ifdef HL_ENABLE_STREAM_PIPE_TO
                                      &pipe_writable_ops
#else
                                      NULL
#endif
                                      ) != 0) {
#ifdef HL_ENABLE_STREAM_PIPE_TO
        JS_FreeValue(js->ctx, pipe_readable_ops);
#endif
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_STREAM_PIPE_TO
    if (hl_js_install_stream_pipe_to(js->ctx, pipe_readable_ops,
                                     pipe_writable_ops) != 0) {
        JS_FreeValue(js->ctx, pipe_readable_ops);
        JS_FreeValue(js->ctx, pipe_writable_ops);
        hl_js_free(js);
        return -1;
    }
    JS_FreeValue(js->ctx, pipe_readable_ops);
    JS_FreeValue(js->ctx, pipe_writable_ops);
#endif
#ifdef HL_ENABLE_QUEUING_STRATEGIES
    if (hl_js_install_queuing_strategies(js->ctx) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_TRANSFORM_STREAM
    if (hl_js_install_transform_stream(js->ctx) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif

#ifdef HL_ENABLE_TEXT_ENCODER
    if (hl_js_install_text_encoder(js->ctx) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_TEXT_DECODER
    if (hl_js_install_text_decoder(js->ctx) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_URL_SEARCH_PARAMS
    if (install_web(js->ctx) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_BLOB
    if (hl_js_install_blob(js->ctx) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_STRUCTURED_CLONE
    if (hl_js_install_structured_clone(js->ctx) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_BLOB
    /* File and structuredClone have captured their private Blob helpers. */
    if (hl_js_remove_blob_internal(js->ctx) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif

#ifdef HL_ENABLE_WEB_TIMERS
    if (hl_js_install_web_timers(js->ctx) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_WEB_PERFORMANCE
    if (hl_js_install_web_performance(js->ctx) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_WEB_BASE64
    if (hl_js_install_web_base64(js->ctx) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif
#ifdef HL_ENABLE_WEB_CRYPTO
    if (hl_js_install_web_crypto(js->ctx) != 0) {
        hl_js_free(js);
        return -1;
    }
#endif
    /* Freeze the standard intrinsics and lock the standard globals - after
     * every Hull module/global is registered and before ANY app code runs
     * (audit 18). The JS stdlib has no private environment the way the Lua
     * one does, so without this an app could patch a shared intrinsic
     * (%ArrayIteratorPrototype%.next, Array.prototype.join, a replaced
     * globalThis.JSON) and observe or steer values the stdlib builds from
     * private data - which databases.internal did not stop. */
    if (hl_js_harden_intrinsics(js->ctx) != 0) {
        hl_js_free(js);
        return -1;
    }

    /* Per-request scratch arena */
    js->scratch = hl_arena_create(js->base.alloc, HL_SCRATCH_SIZE);
    if (!js->scratch) {
        hl_js_free(js);
        return -1;
    }

    js->udf_runtime_alive = 1;

    js->instruction_count = 0;
    js->max_instructions = cfg->max_instructions;
    return 0;
}

/* Upper bound on module-evaluation jobs drained during manifest EXTRACTION.
 * The extractor runs untrusted app + stdlib top-levels only to read
 * app.manifest(); an adversarial or buggy app can schedule an unbounded
 * microtask chain (e.g. a self-requeuing queueMicrotask, or Promise
 * assimilation of a pathological thenable) that would spin the job drain
 * forever and wedge `hull build`. The drain STOPS as soon as the module
 * promise settles, so a legitimate app (which settles in a handful of jobs)
 * never approaches this cap; it bounds only a genuine runaway that never
 * settles. Kept modest so a runaway churns few promises before we bail - a
 * large churn of short-lived promises stresses QuickJS's teardown GC. */
#define HL_JS_EXTRACT_MAX_SETTLE_JOBS 65536u

/* Settle an ES-module evaluation started with JS_EVAL_TYPE_MODULE |
 * JS_EVAL_FLAG_ASYNC: `val` is the module's evaluation PROMISE. A module's
 * top-level runs synchronously up to the first await, so app.manifest()/route
 * registration have already executed - but a top-level throw (or a rejected /
 * failed import) does NOT surface as a JS_Eval exception; it merely rejects this
 * promise. Drain the job queue so the evaluation completes, then a REJECTED
 * promise is a real load failure surfaced synchronously - parity with a
 * compile-time exception and with the Lua loader (whose top-level errors are
 * caught by pcall). Consumes `val`. Returns 0 on success, -1 on failure.
 *
 * During manifest extraction (js->manifest_extract_lenient) the drain is BOUNDED
 * and a still-PENDING promise is ALSO a failure: an untrusted app must never be
 * able to hang the builder with a runaway microtask or a never-resolving
 * top-level await, and a half-evaluated (never-settled) module must never
 * masquerade as a clean load that drives a build. Real app load keeps the
 * unbounded drain and only fails on a REJECTED promise (its author owns any
 * hang; there is no build to wedge), so runtime behavior is unchanged. */
static int hl_js_settle_module(HlJS *js, JSValue val)
{
    if (JS_IsException(val)) {          /* synchronous compile / link error */
        hl_js_dump_error(js);
        if (!js->manifest_extract_lenient) {
            (void)hl_js_entry_end_txn_check(js);   /* audit 36 */
            hl_js_run_tag_enter(js, 0);
        }
        return -1;
    }

    if (js->manifest_extract_lenient) {
        JSContext *ctx1;
        unsigned drained = 0;
        int job_err = 0;
        /* Drain jobs until the module promise SETTLES, the queue empties, a job
         * throws, or the bound is hit. Checking the promise each iteration lets
         * a legitimate module stop the instant its top-level completes - it
         * never churns toward the cap - so the cap constrains only a runaway
         * that never settles. */
        while (drained < HL_JS_EXTRACT_MAX_SETTLE_JOBS) {
            if (JS_IsObject(val) &&
                JS_PromiseState(js->ctx, val) != JS_PROMISE_PENDING)
                break;                              /* module settled - done */
            int ret = JS_ExecutePendingJob(js->rt, &ctx1);
            if (ret < 0) { job_err = 1; break; }    /* a job threw */
            if (ret == 0) break;                    /* queue drained */
            drained++;
        }

        int rc = 0;
        if (job_err) {
            hl_js_dump_error(js);
            rc = -1;
        } else if (JS_IsObject(val)) {
            int st = JS_PromiseState(js->ctx, val);
            if (st == JS_PROMISE_REJECTED) {
                JSValue reason = JS_PromiseResult(js->ctx, val);
                JS_Throw(js->ctx, reason);
                hl_js_dump_error(js);
                rc = -1;
            } else if (st == JS_PROMISE_PENDING) {
                /* Never settled: an unresolved top-level await or a microtask
                 * chain that outran the job budget. Fail closed - a hung
                 * extractor must not be mistaken for a successful load. */
                log_error("[hull:c] module evaluation did not settle during "
                          "manifest extraction (unresolved top-level await or "
                          "runaway microtask)");
                rc = -1;
            }
        }

        JS_FreeValue(js->ctx, val);
        return rc;
    }

    hl_js_run_jobs(js);                 /* run the deferred module evaluation */
    int rc = 0;
    if (JS_IsObject(val) &&
        JS_PromiseState(js->ctx, val) == JS_PROMISE_REJECTED) {
        JSValue reason = JS_PromiseResult(js->ctx, val);
        JS_Throw(js->ctx, reason);      /* re-arm so dump_error prints it */
        hl_js_dump_error(js);
        rc = -1;
    } else if (JS_IsObject(val) &&
               JS_PromiseState(js->ctx, val) == JS_PROMISE_PENDING) {
        log_warn("[hull:c] the app's module top level has not finished: it "
                 "awaits a promise Hull does not drive. The code after that "
                 "await runs later, inside whatever run settles the promise; "
                 "put startup work in app.main instead");
    }
    /* The top level is an entry (audit 36): it ran under a run tag of its
     * own (js_toplevel_begin), and ends like every other entry. A
     * transaction it left open - forgotten, or held across a top-level
     * `await gate` - is rolled back here and the tag failed, so the code
     * after the await is never continued: run later in the drain of the
     * request that settled `gate`, it found its transaction rolled back by
     * that request's start guard and committed the rest one statement at a
     * time. Then back to tag 0, as before the load, for the code Hull runs
     * before the first entry arms its own. */
    (void)hl_js_entry_end_txn_check(js);
    hl_js_run_tag_enter(js, 0);
    JS_FreeValue(js->ctx, val);
    return rc;
}

/* The start of the app's module top level (audit 36): a run tag of its own,
 * not tag 0 - tag 0 is never failed, so a reaction the top level left on a
 * promise Hull does not drive could not be stopped. Manifest extraction (the
 * lenient, bounded drain) evaluates no real app run. */
static void js_toplevel_begin(HlJS *js)
{
    js->in_load = 1;
    if (!js->manifest_extract_lenient) {
        hl_js_run_tag_new(js);
        js->load_tag = js->entry_tag;
        /* The top level's wall-clock deadline, as Lua's load has (audit
         * 43): it ran with none, its only bound the instruction count. In
         * the runners it is polled, not watched by a thread, until the
         * phase-2 sandbox is in place (cap/run_watchdog.h). */
        hl_run_watch_arm(&js->run_watch, hl_run_watchdog_limit_ms(HL_RUN_ENTRY));
    }
}

static int js_load_app_impl(HlJS *js, const char *filename)
{
    if (!js || !js->ctx || !filename)
        return -1;

    /* Re-anchor JS stack base - see the stack-top contract block in
     * vt_js_init. After the runtime-factory refactor (item K) this
     * function is called from a shallower C stack than JS_NewRuntime,
     * so we update before JS_Eval to keep the check accurate. */
    JS_UpdateStackTop(js->rt);

    /* Extract app directory from filename (needed regardless of source) */
    size_t fn_len = strlen(filename);
    char *app_dir = hl_alloc_malloc(js->base.alloc, fn_len + 1);
    if (!app_dir)
        return -1;
    memcpy(app_dir, filename, fn_len + 1);
    char *last_slash = strrchr(app_dir, '/');
    if (last_slash)
        *last_slash = '\0';
    else {
        hl_alloc_free(js->base.alloc, app_dir, fn_len + 1);
        app_dir = hl_alloc_malloc(js->base.alloc, 2);
        if (!app_dir)
            return -1;
        app_dir[0] = '.';
        app_dir[1] = '\0';
        fn_len = 1;
    }
    js->app_dir = app_dir;
    js->app_dir_size = fn_len + 1;

    /* Try embedded VFS entry first (hull build binaries).
     * Convert filename to VFS name: "./basename"
     * e.g. "app.js" → "./app.js", "/path/to/app.js" → "./app.js" */
    if (js->base.app_vfs && js->base.app_vfs->count > 0) {
        const char *base = strrchr(filename, '/');
        base = base ? base + 1 : filename;
        char vfs_name[256];
        size_t blen = strlen(base);
        if (blen + 3 <= sizeof(vfs_name)) {
            vfs_name[0] = '.';
            vfs_name[1] = '/';
            memcpy(vfs_name + 2, base, blen + 1);

            const HlEntry *e = hl_vfs_find(js->base.app_vfs, vfs_name);
            if (e) {
                /* QuickJS lexer requires '\0' sentinel */
                size_t arena_saved = js->scratch->used;
                char *buf = sh_arena_alloc(js->scratch, (size_t)e->len + 1);
                if (!buf)
                    return -1;
                memcpy(buf, e->data, e->len);
                buf[e->len] = '\0';

                /* Named by its embedded key ("./app.js"), so the entry's
                 * relative imports resolve to embedded names, as a nested
                 * module's do: under the absolute entry path they missed
                 * every embedded module and were read from disk instead
                 * (audit 17, now refused). */
                js_toplevel_begin(js);
                JSValue val = JS_Eval(js->ctx, buf, e->len, vfs_name,
                                      JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_ASYNC);
                js->scratch->used = arena_saved;

                int settled = hl_js_settle_module(js, val);
                js->in_load = 0;
                if (settled != 0)
                    return -1;
                sh_arena_reset(js->scratch);
                return 0;
            }
        }
    }

    /* A built binary runs only its embedded entry: a miss is an error, never
     * a file read from disk (a symlink planted beside the binary ran as the
     * app; audit 40). The disk load is for development, when the app VFS is
     * empty (hl_vfs_embedded). */
    if (hl_vfs_embedded(js->base.app_vfs)) {
        log_error("[hull:c] %s is not this binary's embedded entry - a built "
                  "binary loads no app code from disk", filename);
        return -1;
    }

    /* Save arena position - buffer is only needed until
     * JS_Eval copies it into QuickJS bytecode. */
    size_t arena_saved = js->scratch->used;
    char *buf;
    size_t nread;
    const char *ebase = strrchr(filename, '/');
    ebase = ebase ? ebase + 1 : filename;
    const HlEntry *ov = hl_vfs_overlay_find(ebase);
    if (ov) {
        /* The pipeline generation's entry shadows the file (shared/
         * generation.h): its checked bytes run under the file's name, and
         * the file is never read. */
        buf = sh_arena_alloc(js->scratch, (size_t)ov->len + 1);
        if (!buf) return -1;
        memcpy(buf, ov->data, ov->len);
        nread = ov->len;
        buf[nread] = '\0';
    } else if (hl_app_name_is_ts(filename)) {
        log_error("[hull:c] %s is TypeScript and was not erased by the build "
                  "pipeline", filename);
        return -1;
    } else {
        /* Load from filesystem (development mode) */
        FILE *f = fopen(filename, "rb");
        if (!f) {
            log_error("[hull:c] cannot open %s", filename);
            return -1;
        }

        if (fseek(f, 0, SEEK_END) != 0) {
            fclose(f);
            return -1;
        }
        long size = ftell(f);
        if (size < 0 || size > HL_MODULE_MAX_SIZE) {
            fclose(f);
            log_error("[hull:c] %s too large", filename);
            return -1;
        }
        if (fseek(f, 0, SEEK_SET) != 0) {
            fclose(f);
            return -1;
        }

        buf = sh_arena_alloc(js->scratch, (size_t)size + 1);
        if (!buf) {
            fclose(f);
            return -1;
        }
        nread = fread(buf, 1, (size_t)size, f);
        int read_err = ferror(f);
        fclose(f);
        if (read_err || nread != (size_t)size) {
            js->scratch->used = arena_saved;
            return -1;
        }
        buf[nread] = '\0';

        /* --verify-sig: the entry runs with the bytes that were signed (the
         * startup check hashed the file; this is the read that runs). */
        {
            const char *base = strrchr(filename, '/');
            base = base ? base + 1 : filename;
            if (hl_vfs_disk_gate_check(base, buf, nread) != 0) {
                js->scratch->used = arena_saved;
                log_error("[hull:c] %s is not the signed file (--verify-sig)", filename);
                return -1;
            }
        }
    }

    /* Evaluate as ES module. ASYNC so a deferred top-level throw / rejected
     * import is observable as a rejected eval promise (see hl_js_settle_module),
     * not silently swallowed. */
    /* An entry path starting "hull:" (a relative app directory of that
     * name) would evaluate under a stdlib name (audit 42). */
    char entry_name[4096];
    const char *eval_name = hl_js_app_module_name(entry_name,
                                                  sizeof entry_name, filename);
    if (!eval_name) {
        js->scratch->used = arena_saved;
        log_error("[hull:c] entry path too long: %s", filename);
        return -1;
    }
    js_toplevel_begin(js);
    JSValue val = JS_Eval(js->ctx, buf, nread, eval_name,
                          JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_ASYNC);

    /* Reclaim file buffer - QuickJS owns the bytecode now */
    js->scratch->used = arena_saved;

    int settled = hl_js_settle_module(js, val);
    js->in_load = 0;
    if (settled != 0)
        return -1;

    /* Reset scratch arena - startup module loads no longer needed */
    sh_arena_reset(js->scratch);

    return 0;
}

int hl_js_load_app(HlJS *js, const char *filename)
{
    int rc = js_load_app_impl(js, filename);
    /* The top level has run (code after a top-level await included, which
     * runs past the extraction): app.manifest() is closed (audit 44). */
    if (js) js->base.manifest_closed = 1;
    return rc;
}

int hl_js_run_jobs(HlJS *js)
{
    if (!js || !js->ctx)
        return 0;

    /* A job that fails does not stop the drain: stopping left the rest of
     * the queue for the next, unrelated drain (another request's dispatch,
     * with that request's conn and life active) and its exception pending
     * on the context, where a binding that returns JS_EXCEPTION without
     * throwing surfaced it as its own. The error is taken and logged.
     *
     * Once the run is over its instruction budget the drain still empties
     * the queue, which discards it: every job fails at its first call
     * (HULL PATCH 0003), so it neither runs app code nor settles anything
     * that would queue more. */
    int count = 0;
    int failed = 0;
    JSContext *ctx1;
    /* The run whose code ran last: the drain's caller ran the active
     * entry's. An open transaction found at the top of the loop is that
     * run's - another run's stretch that ended holding one was rolled back
     * below. */
    uint64_t last_tag = js->entry_tag;
    int hold_ended = 0;
    for (;;) {
        /* A job of a run failed for holding a transaction across a wait
         * (hl_js_run_txn_hold_end, hl_js_run_tag_txn_check) is dropped
         * unrun: that run is not continued, in this drain or a later one -
         * run, its code went on with the rest of its writes autocommitted
         * and its request answered as a success (audit 32). */
        {
            uint64_t ftag = 0;
            if (JS_GetPendingJobTag(js->rt, &ftag) &&
                hl_js_run_tag_failed(js, ftag)) {
                (void)JS_DiscardPendingJob(js->rt);
                continue;
            }
        }
        /* A job of another run (audit 30) that ends with a transaction open
         * left it to whatever runs next - the active entry's own code, which
         * ran inside it: a request's acknowledged write went with the other
         * run's rollback (audit 31). Checked once that run's stretch of
         * jobs ends: at a job of another tag, or the end of the queue. */
        uint64_t tag = 0, next = 0;
        int foreign = JS_GetPendingJobTag(js->rt, &tag) &&
                      tag != js->entry_tag;
        int ret;
        if (foreign && last_tag == js->entry_tag && !hold_ended &&
            hl_js_run_txn_open(js)) {
            /* The reverse (audit 31): the active run is inside a transaction
             * across a microtask yield (`BEGIN; await null; ...`), and the
             * job at the head is another run's - run there, its writes
             * joined the active run's transaction (lost with its rollback,
             * or committed with it). The active run's own jobs go first;
             * the other run's wait until the transaction closes. With none
             * of its own left, the active run's stretch is over holding the
             * transaction: that is a wait, so it is rolled back and the run
             * failed (hl_js_run_txn_hold_end), and the drain goes on. */
            ret = JS_ExecutePendingJobTagged(js->rt, js->entry_tag, &ctx1);
            if (ret != 0) {
                foreign = 0;
            } else {
                /* The active run is failed: its jobs are dropped from here
                 * on (top of the loop), and the head job runs next. Held
                 * only once per drain: even if the rollback did not take,
                 * the drain never spins on it (audit 32). */
                hl_js_run_txn_hold_end(js);
                hold_ended = 1;
                continue;
            }
        } else {
            /* The head job is another run's code than the code that ran
             * last: reset the used connections' sessions first, so it does
             * not read (or keep) what that run set on them (audit
             * convergence §7.1). One reset per used connection per switch;
             * consecutive jobs of one run cost nothing. */
            uint64_t head = foreign ? tag : js->entry_tag;
            if (head != last_tag && JS_IsJobPending(js->rt))
                hl_js_run_session_switch(js);
            ret = JS_ExecutePendingJob(js->rt, &ctx1);
            if (ret == 0)
                break;
        }
        last_tag = foreign ? tag : js->entry_tag;
        if (foreign && (!JS_GetPendingJobTag(js->rt, &next) || next != tag)) {
            hl_js_run_tag_txn_check(js, tag);
            /* Back to the active entry's code (the queue is empty): the
             * other run's session state does not go with it. A job of a
             * third run is reset for at the top of the next turn. */
            if (!JS_IsJobPending(js->rt)) {
                hl_js_run_session_switch(js);
                last_tag = js->entry_tag;
            }
        }
        if (ret > 0) {
            count++;
            continue;
        }
        JSContext *ectx = ctx1 ? ctx1 : js->ctx;
        JSValue exc = JS_GetException(ectx);
        if (!js->budget_tripped) {
            const char *msg = JS_ToCString(ectx, exc);
            log_error("[hull:js] a promise job failed: %s",
                      msg ? msg : "(unknown)");
            if (msg) JS_FreeCString(ectx, msg);
            /* ToCString can run app code (a toString) that throws. */
            JS_FreeValue(ectx, JS_GetException(ectx));
        } else if (!failed) {
            log_error("[hull:js] %s; the run's "
                      "pending promise jobs are discarded",
                      hl_js_trip_reason(js));
        }
        failed = 1;
        JS_FreeValue(ectx, exc);
    }
    return count;
}

void hl_js_gc(HlJS *js)
{
    if (js && js->rt)
        JS_RunGC(js->rt);
}

void hl_js_reset_request(HlJS *js)
{
    hl_js_reset_request_as(js, HL_RUN_ENTRY);
}

void hl_js_reset_request_as(HlJS *js, HlRunKind kind)
{
    if (!js)
        return;
    hl_js_budget_arm_as(js, kind);
    if (js->scratch)
        sh_arena_reset(js->scratch);
}

/* Free an HlJSRoute and everything it owns. Lives here, not in
 * routes.c: routes.c is in the composed HTTP bridge archive, while
 * the teardown that calls this is in the always-linked runtime. */
void hl_js_route_destroy(HlJS *js, HlJSRoute *route)
{
    if (!route) return;
    if (route->multipart_config)
        hl_alloc_free(js->base.alloc, route->multipart_config,
                      sizeof(KlHttpMultipartConfig));
    if (route->method)
        hl_alloc_free(js->base.alloc, route->method, strlen(route->method) + 1);
    if (route->pattern)
        hl_alloc_free(js->base.alloc, route->pattern, strlen(route->pattern) + 1);
    hl_alloc_free(js->base.alloc, route, sizeof(HlJSRoute));
}

/* Forward declaration for WS client tracking */
typedef struct HlJSWsClientUD HlJSWsClientUD;

void hl_js_free(HlJS *js)
{
    if (!js)
        return;
#ifdef HL_ENABLE_DB
    hl_db_budget_unbind(js);   /* bound by every arm */
#endif
    /* The watchdog must be done with the watch before its storage goes, and
     * the teardown below is no run. */
    hl_run_watch_disarm(&js->run_watch);

    /* The header snapshots of entries that never answered (audit 12: the
     * list was file-static and outlived every runtime). */
    hl_res_base_clear(&js->res_bases);

    /* Spawned tasks that never got their loop turn, and pending hull.sleep
     * waits - before the timers and the WebSocket registry go: a sleep's
     * cancel completes its run (hl_js_async_cancel, since #786), which
     * reschedules a timer handler's HlJSTimer and runs an async ws on_close's
     * teardown on its HlWsConn, both freed below (audit 20). Shutting down
     * first, so the reschedule is refused (hl_js_timer_reschedule). Every
     * shipped teardown runs stop_async before, which empties the list; this
     * keeps hl_js_free safe on its own. */
    js->base.shutting_down = 1;
    hl_js_tasks_free(js);
    hl_js_sleep_cancel_pending(js);

    /* Cancel and free tracked timers - via async backend vtable. */
    {
        const HlAsyncBackend *be = hl_async_backend();
        for (size_t i = 0; i < js->timer_count; i++) {
            HlJSTimer *t = (HlJSTimer *)js->timers[i];
            if (t->timer_id > 0 && js->base.async_ctx)
                be->timer_cancel(js->base.async_ctx, (uint64_t)t->timer_id);
            hl_alloc_free(js->base.alloc, t, sizeof(HlJSTimer));
        }
    }
    if (js->timers) {
        hl_alloc_free(js->base.alloc, js->timers,
                      js->timer_cap * sizeof(void *));
        js->timers = NULL;
        js->timer_count = 0;
        js->timer_cap = 0;
    }

    /* Free tracked route allocations (and per-route multipart configs
     * stashed by hl_js_wire_routes_server). */
    for (size_t i = 0; i < js->route_count; i++) {
        hl_js_route_destroy(js, (HlJSRoute *)js->routes[i]);
    }
    if (js->routes) {
        hl_alloc_free(js->base.alloc, js->routes,
                      js->route_cap * sizeof(void *));
        js->routes = NULL;
        js->route_count = 0;
        js->route_cap = 0;
    }

    /* Free tracked WS route allocations */
    for (size_t i = 0; i < js->ws_route_count; i++)
        hl_alloc_free(js->base.alloc, js->ws_routes[i], sizeof(HlJSWsRoute));
    if (js->ws_routes) {
        hl_alloc_free(js->base.alloc, js->ws_routes,
                      js->ws_route_cap * sizeof(void *));
        js->ws_routes = NULL;
        js->ws_route_count = 0;
        js->ws_route_cap = 0;
    }

    /* Free tracked WS config allocations */
    for (size_t i = 0; i < js->ws_cfg_count; i++)
        hl_alloc_free(js->base.alloc, js->ws_cfgs[i],
                      sizeof(KlWsServerConfig));
    if (js->ws_cfgs) {
        hl_alloc_free(js->base.alloc, js->ws_cfgs,
                      js->ws_cfg_cap * sizeof(void *));
        js->ws_cfgs = NULL;
        js->ws_cfg_count = 0;
        js->ws_cfg_cap = 0;
    }

    /* Free tracked SSE route allocations */
    for (size_t i = 0; i < js->sse_route_count; i++)
        hl_alloc_free(js->base.alloc, js->sse_routes[i], sizeof(HlJSSseRoute));
    if (js->sse_routes) {
        hl_alloc_free(js->base.alloc, js->sse_routes,
                      js->sse_route_cap * sizeof(void *));
        js->sse_routes = NULL;
        js->sse_route_count = 0;
        js->sse_route_cap = 0;
    }

    /* Free WebSocket registry - HTTP-only; CLI builds never create one. */
#ifdef HL_ENABLE_HTTP_SERVER
    if (js->base.ws_registry) {
        hl_js_ws_conns_release(js);
        hl_http_ws_registry_free(js->base.ws_registry);
        hl_alloc_free(js->base.alloc, js->base.ws_registry,
                      sizeof(HlWsRegistry));
        js->base.ws_registry = NULL;
    }
#endif

    /* Mark runtime as dead before JS_FreeContext/JS_FreeRuntime so UDF
     * destroy callbacks (fired by sqlite3_close) don't call JS_FreeValue
     * on a dead runtime */
    js->udf_runtime_alive = 0;

    if (js->ctx && js->fn_to_string) {
        JS_FreeValue(js->ctx, *(JSValue *)js->fn_to_string);
        free(js->fn_to_string);
        js->fn_to_string = NULL;
    }
    if (js->ctx && js->manifest) {
        JS_FreeValue(js->ctx, *(JSValue *)js->manifest);
        free(js->manifest);
        js->manifest = NULL;
    }
    /* Middleware ctxs whose requests never reached a handler (dispatch.c
     * frees them as their connection slots are reused). */
    while (js->req_ctxs.head) {
        HlReqCtx *rc = js->req_ctxs.head;
        hl_reqctx_untrack(&js->req_ctxs, rc);
        if (rc->kind == HL_REQCTX_JS_VAL && js->ctx) {
            JSValue v;
            memcpy(&v, rc->js_val_bytes, sizeof v);
            JS_FreeValue(js->ctx, v);
        }
        hl_alloc_free(js->base.alloc, rc, sizeof(HlReqCtx));
    }

    if (js->ctx) {
        /* Free test state opaque data before deleting globals.
         * mod_test (and the test backend) is HTTP-only. */
#ifdef HL_ENABLE_HTTP_SERVER
        hl_js_test_free(js->ctx);
#endif
        /* The internal store, and with it every registered handler. */
        if (js->internals) {
            JS_FreeValue(js->ctx, *(JSValue *)js->internals);
            free(js->internals);
            js->internals = NULL;
        }

        /* Delete hull internal globals so GC can collect them */
        JSValue global = JS_GetGlobalObject(js->ctx);
        static const char *hull_globals[] = {
            "console", "hull", "test",
        };
        for (size_t i = 0; i < sizeof(hull_globals)/sizeof(hull_globals[0]); i++) {
            JSAtom atom = JS_NewAtom(js->ctx, hull_globals[i]);
            JS_DeleteProperty(js->ctx, global, atom, 0);
            JS_FreeAtom(js->ctx, atom);
        }
        JS_FreeValue(js->ctx, global);
        JS_RunGC(js->rt);

        JS_FreeContext(js->ctx);
        js->ctx = NULL;
    }
    if (js->rt) {
        JS_SetWorkHandler(js->rt, NULL, NULL);
        JS_FreeRuntime(js->rt);
        js->rt = NULL;
    }
    hl_js_run_tags_free(js);   /* after the runtime: its jobs are gone */
    /* After the runtime: its writers / readers hold their own references,
     * so the store goes with the last of them in any order. */
    hl_js_blob_release(js);
    if (js->app_dir) {
        hl_alloc_free_const(js->base.alloc, js->app_dir, js->app_dir_size);
        js->app_dir = NULL;
        js->app_dir_size = 0;
    }
    hl_arena_free(js->base.alloc, js->scratch);
    js->scratch = NULL;
}

JSValue hl_js_internals(JSContext *ctx)
{
    HlJS *js = ctx ? (HlJS *)JS_GetContextOpaque(ctx) : NULL;
    if (!js || !js->internals) return JS_UNDEFINED;
    return JS_DupValue(ctx, *(JSValue *)js->internals);
}

void hl_js_dump_error(HlJS *js)
{
    if (!js || !js->ctx)
        return;

    JSValue exception = JS_GetException(js->ctx);
    /* A tripped run's error is the trip. Its toString is a call, and the
     * step after a trip polls the interrupt handler (QuickJS HULL PATCH
     * 0003, also for a trip raised from C by JS_SetUncatchableException),
     * which interrupts again while the run is over - so converting the
     * error only reported "cannot be shown". Name the trip from C. */
    const char *str = js->budget_tripped ? NULL
                                         : JS_ToCString(js->ctx, exception);
    if (js->budget_tripped) {
        log_error("[hull:c] js error: InternalError: interrupted (%s)",
                  hl_js_trip_reason(js));
    } else if (str) {
        log_error("[hull:c] js error: %s", str);
        JS_FreeCString(js->ctx, str);
    } else {
        /* A throwing toString: report it without leaving its own exception
         * pending for whatever runs next. */
        log_error("[hull:c] js error: (an error that cannot be shown)");
        JS_FreeValue(js->ctx, JS_GetException(js->ctx));
    }

    /* Print stack trace if available */
    if (JS_IsError(js->ctx, exception)) {
        JSValue stack = JS_GetPropertyStr(js->ctx, exception, "stack");
        if (JS_IsException(stack)) {
            JS_FreeValue(js->ctx, JS_GetException(js->ctx));
        } else if (!JS_IsUndefined(stack)) {
            const char *stack_str = JS_ToCString(js->ctx, stack);
            if (stack_str) {
                log_error("[hull:c] %s", stack_str);
                JS_FreeCString(js->ctx, stack_str);
            } else {
                JS_FreeValue(js->ctx, JS_GetException(js->ctx));
            }
        }
        JS_FreeValue(js->ctx, stack);
    }
    JS_FreeValue(js->ctx, exception);
}

/* ── Embedded JS stdlib registration ────────────────────────────────── */

int hl_js_register_stdlib(HlJS *js)
{
    if (!js || !js->ctx)
        return -1;

    /* Embedded JS stdlib modules are loaded on-demand by the module
     * loader (hl_js_module_loader checks hl_stdlib_js_entries[] for
     * hull:* names not found as native C modules). No eager compilation
     * needed - just verify the registry is accessible. */

    (void)js->base.platform_vfs; /* ensure linked */
    return 0;
}

/* ── Vtable adapters ───────────────────────────────────────────────── */

static int vt_js_init(HlRuntime *rt, const void *config)
{
    return hl_js_init((HlJS *)rt, (const HlJSConfig *)config);
}

static int vt_js_load_app(HlRuntime *rt, const char *filename)
{
    return hl_js_load_app((HlJS *)rt, filename);
}

#ifdef HL_ENABLE_HTTP_SERVER
static int vt_js_wire_routes_server(HlRuntime *rt, KlHttpServer *server,
                                     void *(*alloc_fn)(size_t))
{
    return hl_js_wire_routes_server((HlJS *)rt, server, alloc_fn);
}
#else
/* CLI-only build: the vtable still has the slot for layout
 * compatibility, but it should never be invoked (serve.c, the only
 * caller, doesn't get compiled in). */
static int vt_js_wire_routes_server(HlRuntime *rt, KlHttpServer *server,
                                     void *(*alloc_fn)(size_t))
{
    (void)rt; (void)server; (void)alloc_fn;
    return -1;
}
#endif

static int vt_js_extract_manifest(HlRuntime *rt, HlManifest *out)
{
    HlJS *js = (HlJS *)rt;
    return hl_manifest_extract_js(js->ctx, out, js->base.alloc);
}

/* The declared manifest as JSON - for --verify-sig's policy check. */
static int vt_js_manifest_json(HlRuntime *rt, char **out, size_t *out_len)
{
    /* Encoded in C from own data properties (hl_manifest_json_js), never by
     * JSON.stringify, which an app can steer through Object.prototype.toJSON. */
    HlJS *js = (HlJS *)rt;
    return hl_manifest_json_js(js->ctx, out, out_len);
}

/* Walk a JS array property of globalThis, calling cb with method+pattern.
 * Shared body for route + middleware enumeration; the visitor differs. */
typedef struct { const char *method, *pattern; } JsRouteRow;

static int js_read_route_array(JSContext *ctx, JSValue store, const char *prop,
                               void (*emit)(void *user, const JsRouteRow *r, const char *phase),
                               void *user, const char *phase)
{
    JSValue arr = JS_GetPropertyStr(ctx, store, prop);
    int seen = 0;
    if (!JS_IsUndefined(arr) && !JS_IsNull(arr)) {
        JSValue len_val = JS_GetPropertyStr(ctx, arr, "length");
        int32_t len = 0;
        JS_ToInt32(ctx, &len, len_val);
        JS_FreeValue(ctx, len_val);
        for (int32_t i = 0; i < len; i++) {
            JSValue item = JS_GetPropertyUint32(ctx, arr, (uint32_t)i);
            JSValue m = JS_GetPropertyStr(ctx, item, "method");
            JSValue p = JS_GetPropertyStr(ctx, item, "pattern");
            const char *ms = JS_ToCString(ctx, m);
            const char *ps = JS_ToCString(ctx, p);
            JsRouteRow row = { .method = ms, .pattern = ps };
            emit(user, &row, phase);
            seen++;
            JS_FreeCString(ctx, ms);
            JS_FreeCString(ctx, ps);
            JS_FreeValue(ctx, m);
            JS_FreeValue(ctx, p);
            JS_FreeValue(ctx, item);
        }
    }
    JS_FreeValue(ctx, arr);
    return seen;
}

typedef struct { HlRouteCb cb; void *user; } RouteEmitCtx;
static void route_emit(void *user, const JsRouteRow *r, const char *phase)
{
    (void)phase;
    RouteEmitCtx *c = user;
    c->cb(c->user, r->method, r->pattern);
}

static void vt_js_enumerate_routes(HlRuntime *rt, HlRouteCb cb, void *user)
{
    if (!cb) return;
    HlJS *js = (HlJS *)rt;
    JSValue store = hl_js_internals(js->ctx);
    RouteEmitCtx c = { .cb = cb, .user = user };
    js_read_route_array(js->ctx, store, "__hull_route_defs", route_emit, &c, NULL);
    JS_FreeValue(js->ctx, store);
}

typedef struct { HlMiddlewareCb cb; void *user; } MwEmitCtx;
static void mw_emit(void *user, const JsRouteRow *r, const char *phase)
{
    MwEmitCtx *c = user;
    c->cb(c->user, r->method, r->pattern, phase);
}

static void vt_js_enumerate_middleware(HlRuntime *rt, HlMiddlewareCb cb, void *user)
{
    if (!cb) return;
    HlJS *js = (HlJS *)rt;
    JSValue store = hl_js_internals(js->ctx);
    MwEmitCtx c = { .cb = cb, .user = user };
    js_read_route_array(js->ctx, store, "__hull_middleware",      mw_emit, &c, "pre");
    js_read_route_array(js->ctx, store, "__hull_post_middleware", mw_emit, &c, "post");
    JS_FreeValue(js->ctx, store);
}

#ifdef HL_ENABLE_HTTP_SERVER
static int vt_js_has_main(HlRuntime *rt);

static int vt_js_test_setup(HlRuntime *rt, KlHttpRouter *router)
{
    HlJS *js = (HlJS *)rt;
    /* A CLI app (app.main, no routes) has nothing to wire: its tests use
     * test.runMain. Routes, when there are any, are wired as before. */
    JSValue store = hl_js_internals(js->ctx);
    JSValue defs = JS_GetPropertyStr(js->ctx, store, "__hull_route_defs");
    int32_t nroutes = 0;
    if (JS_IsArray(js->ctx, defs) &&
        hl_js_get_length32(js->ctx, defs, &nroutes) < 0)
        JS_FreeValue(js->ctx, JS_GetException(js->ctx));
    JS_FreeValue(js->ctx, defs);
    JS_FreeValue(js->ctx, store);
    if (nroutes > 0 || !vt_js_has_main(rt)) {
        if (hl_js_wire_routes(js, router) != 0)
            return -1;
    }
    hl_js_test_register(js->ctx, router, js);
    return 0;
}
#else
/* CLI-only build stub: hull test against a CLI app needs a different
 * harness (test.run_main) - placeholder so the vtable still links. */
static int vt_js_test_setup(HlRuntime *rt, KlHttpRouter *router)
{
    (void)rt; (void)router;
    return -1;
}
#endif

static int vt_js_run_test_file(HlRuntime *rt, const char *file_path,
                               HlTestCaseResult *results, int max_results,
                               int *file_total, int *file_passed, int *file_failed,
                               const char **load_err)
{
#ifndef HL_ENABLE_HTTP_SERVER
    (void)rt; (void)file_path; (void)results; (void)max_results;
    (void)file_total; (void)file_passed; (void)file_failed;
    if (load_err) *load_err = "test runner unavailable on HTTP=0 builds";
    return -1;
#else
    static const char *err_open   = "cannot open file";
    static const char *err_read   = "cannot read file";
    static const char *err_oom    = "out of memory";
    HlJS *js = (HlJS *)rt;
    hl_js_test_clear(js->ctx);

    /* Test files are a development read: a built binary runs none. */
    if (hl_vfs_embedded(js->base.app_vfs)) {
        if (load_err) *load_err = "a built binary runs no test files";
        return -1;
    }

    /* A pipeline generation entry shadows the test file, as it does a
     * module (shared/generation.h): a TypeScript test file runs from its
     * erased bytes, never from the file. The name is app-relative: the
     * runner found the file under the app VFS's root. */
    const char *rel = file_path;
    const char *root = js->base.app_vfs && js->base.app_vfs->root_dir
                       ? js->base.app_vfs->root_dir : js->app_dir;
    if (root) {
        size_t adl = strlen(root);
        while (adl > 0 && root[adl - 1] == '/') adl--;
        if (adl && strncmp(file_path, root, adl) == 0 && file_path[adl] == '/')
            rel = file_path + adl + 1;
    }
    const HlEntry *ov = hl_vfs_overlay_find(rel);
    char *src;
    long flen;
    if (ov) {
        src = malloc((size_t)ov->len + 1);
        if (!src) { if (load_err) *load_err = err_oom; return -1; }
        memcpy(src, ov->data, ov->len);
        flen = (long)ov->len;
        src[flen] = '\0';
    } else if (hl_app_name_is_ts(file_path)) {
        if (load_err) *load_err = "TypeScript test file was not erased by the build pipeline";
        return -1;
    } else {
        FILE *f = fopen(file_path, "r");
        if (!f) { if (load_err) *load_err = err_open; return -1; }
        if (fseek(f, 0, SEEK_END) != 0) { fclose(f); if (load_err) *load_err = err_read; return -1; }
        flen = ftell(f);
        if (flen < 0) { fclose(f); if (load_err) *load_err = err_read; return -1; }
        if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); if (load_err) *load_err = err_read; return -1; }
        src = malloc((size_t)flen + 1);
        if (!src) { fclose(f); if (load_err) *load_err = err_oom; return -1; }
        if (fread(src, 1, (size_t)flen, f) != (size_t)flen) {
            free(src); fclose(f); if (load_err) *load_err = err_read; return -1;
        }
        src[flen] = '\0';
        fclose(f);
    }

    /* Reset stack base - see the stack-top contract block in
     * vt_js_init (above). The test runner adds C frames between
     * JS_NewRuntime and JS_Eval, so without this anchoring even a
     * trivial test file trips "stack overflow". */
    JS_UpdateStackTop(js->rt);

    /* Loading a test file runs its top level: an entry of its own (budget
     * and wall-clock deadline), not the tail of the last file's last case. */
    /* A test file is app code: under a relative app directory named
     * "hull:*" its path started "hull:", a stdlib module name - it read
     * _hull_* tables and imported hull:_template (audit 42). */
    char test_name[4096];
    const char *eval_name = hl_js_app_module_name(test_name, sizeof test_name,
                                                  file_path);
    if (!eval_name) {
        free(src);
        if (load_err) *load_err = "test file path too long";
        return -1;
    }
    hl_js_budget_arm(js);
    JSValue result = JS_Eval(js->ctx, src, (size_t)flen, eval_name,
                             JS_EVAL_TYPE_MODULE);
    free(src);

    /* JS_Eval error message - caller receives a pointer to load_err_buf,
     * which lives until the next vt_js_run_test_file call. Hull's test
     * runner is single-threaded; if that ever changes, this becomes
     * per-HlJS state. */
    static char load_err_buf[1024];

    if (JS_IsException(result)) {
        (void)hl_js_entry_end_txn_check(js);   /* audit 36 */
        JSValue exc = JS_GetException(js->ctx);
        JSValue msg_val = JS_GetPropertyStr(js->ctx, exc, "message");
        const char *msg = JS_ToCString(js->ctx, msg_val);
        snprintf(load_err_buf, sizeof(load_err_buf), "%s", msg ? msg : "unknown");
        if (msg) JS_FreeCString(js->ctx, msg);
        JS_FreeValue(js->ctx, msg_val);
        JS_FreeValue(js->ctx, exc);
        JS_FreeValue(js->ctx, result);
        if (load_err) *load_err = load_err_buf;
        return -1;
    }
    /* A module's runtime error is not an exception here: evaluation rejects
     * the module's promise and returns it. Freed unexamined, a file whose
     * top level threw ran the tests registered before the throw and
     * reported a pass, the rest silently missing (audit 22) - as for app
     * load (hl_js_settle_module), it is a load error. */
    hl_js_run_jobs(js);
    /* The file's top level is an entry: it ends through the transaction
     * check like every other (audit 36), so a transaction it left open -
     * held across a top-level await a later case settles - is rolled back
     * and the code after the await never continued. A load error: the
     * tests it would register after the await are missing anyway. */
    if (hl_js_entry_end_txn_check(js)) {
        snprintf(load_err_buf, sizeof(load_err_buf), "%s",
                 "the test file's top level left a database transaction "
                 "open (it was rolled back)");
        JS_FreeValue(js->ctx, result);
        if (load_err) *load_err = load_err_buf;
        return -1;
    }
    if (JS_IsObject(result) &&
        JS_PromiseState(js->ctx, result) == JS_PROMISE_REJECTED) {
        JSValue reason = JS_PromiseResult(js->ctx, result);
        JSValue msg_val = JS_IsObject(reason)
            ? JS_GetPropertyStr(js->ctx, reason, "message")
            : JS_DupValue(js->ctx, reason);
        const char *msg = JS_ToCString(js->ctx, msg_val);
        snprintf(load_err_buf, sizeof(load_err_buf), "%s",
                 msg ? msg : "the test file's top level threw");
        if (msg) JS_FreeCString(js->ctx, msg);
        else JS_FreeValue(js->ctx, JS_GetException(js->ctx));
        JS_FreeValue(js->ctx, msg_val);
        JS_FreeValue(js->ctx, reason);
        JS_FreeValue(js->ctx, result);
        if (load_err) *load_err = load_err_buf;
        return -1;
    }
    /* A top level that awaits what nothing settles stops there: the tests
     * it would have registered after the await are missing, and the ones
     * before it ran and passed (audit 23, after #809). */
    if (JS_IsObject(result) &&
        JS_PromiseState(js->ctx, result) == JS_PROMISE_PENDING) {
        snprintf(load_err_buf, sizeof(load_err_buf), "%s",
                 "the test file's top level never finished (it awaits a "
                 "promise nothing settles)");
        JS_FreeValue(js->ctx, result);
        if (load_err) *load_err = load_err_buf;
        return -1;
    }
    JS_FreeValue(js->ctx, result);

    /* hl_js_test_run unconditionally writes to file_total/passed/failed.
     * The shared runner always passes non-NULL; same reasoning as the
     * Lua side. */
    hl_js_test_run(js->ctx, file_total, file_passed, file_failed,
                   NULL, results, max_results);
    return 0;
#endif
}

static void vt_js_destroy(HlRuntime *rt)
{
    hl_js_free((HlJS *)rt);
}

/* ── CLI mode (app.main) ───────────────────────────────────────────────
 *
 * Sync stdio: calls return values directly, not Promises. Full
 * async-inside-main (compute.async / gpu.async / http.fetch) needs Keel
 * event-loop integration in run_main_mode, a planned follow-up. The
 * synchronous Promise machinery in QuickJS (Promise.resolve, microtask
 * chains) still works because we drain pending jobs after main returns. */

static FILE *cli_stream_for(int magic)
{
    switch (magic) {
    case 0: return stdin;
    case 1: return stdout;
    case 2: return stderr;
    default: return NULL;
    }
}

/* stdin is the user's time, not the run's work: every read app.main's
 * ctx.stdin does is excluded from the binding dispatcher's measured charge
 * (shared/dispatch_meter.h). Only the stdio call is bracketed - nothing in
 * it raises, so the bracket always closes. */
static size_t cli_fread(void *buf, size_t sz, size_t n, FILE *f)
{
    uint64_t mx = hl_meter_exclude_begin();
    size_t r = fread(buf, sz, n, f);
    hl_meter_exclude_end(mx);
    return r;
}

static int cli_fgetc(FILE *f)
{
    uint64_t mx = hl_meter_exclude_begin();
    int c = fgetc(f);
    hl_meter_exclude_end(mx);
    return c;
}

/* ctx.stdin.readSecret(prompt?) (platform gap 4): one line with echo off
 * when stdin is a terminal (the prompt on stderr), as getpass reads a
 * password; from a pipe, one line as read() takes it, no prompt. null at end
 * of input. Throws when a SIGINT / SIGTERM arrives while it waits - echo is
 * back on by then - and past HL_STDIN_SECRET_MAX bytes. The buffer is on the
 * VM heap and scrubbed once the string is made. */
static int js_cli_secret_stopped(void *ud)
{
    return hl_main_signal_count() != *(const int *)ud;
}

static JSValue js_cli_read_secret(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv, int magic)
{
    (void)this_val; (void)magic;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    int mains = js && (js->active_cli_main ||
                       (js->cli_main_active && js->cli_main_tag != 0 &&
                        JS_GetJobTag(js->rt) == js->cli_main_tag));
    if (!mains)
        return JS_ThrowTypeError(ctx, "ctx.stdin.readSecret() is only available "
                                      "in app.main's own code (it blocks the "
                                      "event loop)");
    const char *prompt = NULL;
    if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        prompt = JS_ToCString(ctx, argv[0]);
        if (!prompt) return JS_EXCEPTION;
    }
    /* The prompt is written as js_cli_write writes (audit 50: a floor only,
     * whatever its length). */
    if (hl_js_budget_charge(ctx, HL_WORK_CLI_FLUSH_UNITS +
                                 (prompt ? hl_work_bytes_units((uint64_t)strlen(prompt))
                                         : 0)) < 0) {
        JS_FreeCString(ctx, prompt);
        return JS_EXCEPTION;
    }
    char *buf = js_malloc(ctx, HL_STDIN_SECRET_MAX);
    if (!buf) { JS_FreeCString(ctx, prompt); return JS_EXCEPTION; }
    int start = hl_main_signal_count();
    size_t n = 0;
    int rc = hl_stdin_read_secret(prompt, buf, HL_STDIN_SECRET_MAX, &n,
                                  js_cli_secret_stopped, &start);
    JS_FreeCString(ctx, prompt);
    JSValue r = rc == HL_STDIN_SECRET_OK ? JS_NewStringLen(ctx, buf, n)
                                         : JS_UNDEFINED;
    hl_secure_zero(buf, HL_STDIN_SECRET_MAX);
    js_free(ctx, buf);
    switch (rc) {
    case HL_STDIN_SECRET_OK:          return r;
    case HL_STDIN_SECRET_EOF:         return JS_NULL;
    case HL_STDIN_SECRET_INTERRUPTED: return JS_ThrowInternalError(ctx,
                                          "ctx.stdin.readSecret: interrupted");
    case HL_STDIN_SECRET_TOO_LONG:    return JS_ThrowRangeError(ctx,
                                          "ctx.stdin.readSecret: line longer "
                                          "than %d bytes", HL_STDIN_SECRET_MAX);
    default:                          return JS_ThrowInternalError(ctx,
                                          "ctx.stdin.readSecret: read failed");
    }
}

static JSValue js_cli_read(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv, int magic)
{
    (void)this_val;
    FILE *f = cli_stream_for(magic);
    if (!f) return JS_ThrowInternalError(ctx, "invalid stream");

    /* A blocking read with no deadline: fine for a CLI, whose app.main
     * holds nothing else up, but a ctx kept past main and read from a
     * request handler, a timer or a callback held the event loop until the
     * terminal or the pipe answered (audit 41). Only app.main's own code
     * may read. That includes main's code run as a promise job under main's
     * own tag while main is still pending - after `await ctx.signal.promise`
     * it runs in the interrupt's drain, where active_cli_main is 0 (audit
     * 44); QuickJS gives a job the tag of the code that awaited it (HULL
     * PATCH 0008), so no other run's code carries it. */
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    int mains = js && (js->active_cli_main ||
                       (js->cli_main_active && js->cli_main_tag != 0 &&
                        JS_GetJobTag(js->rt) == js->cli_main_tag));
    if (!mains)
        return JS_ThrowTypeError(ctx, "ctx.stdin.read() is only available in "
                                      "app.main's own code (it blocks the event loop)");
    if (hl_js_budget_charge(ctx, HL_WORK_CLI_FLUSH_UNITS) < 0) return JS_EXCEPTION;

    /* read()        → "*l" line read
     * read("a"|"l") → that mode
     * read(n)       → n bytes */
    int want_bytes = 0;
    int64_t nbytes = 0;
    /* keep[] lives for the whole function so `mode` remains valid
     * after the parse block exits. Previously `keep` was declared
     * inside the parse block and `mode` was set to point into it -
     * technically a dangling pointer once the block went out of scope
     * (cppcheck flags as invalidLifetime). Behaviour was de-facto fine
     * because no other stack slot reused the bytes, but the lifetime
     * is now correct by construction. */
    char keep[2] = {'l', 0};
    const char *mode = keep;
    if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        if (JS_IsNumber(argv[0])) {
            if (JS_ToInt64(ctx, &nbytes, argv[0]) != 0) return JS_EXCEPTION;
            if (nbytes < 0) return JS_ThrowRangeError(ctx, "read: negative count");
            want_bytes = 1;
        } else {
            const char *s = JS_ToCString(ctx, argv[0]);
            if (!s) return JS_EXCEPTION;
            const char *src = (s[0] == '*' ? s + 1 : s);
            if (src[0] != 'a' && src[0] != 'l') {
                JSValue err = JS_ThrowRangeError(ctx,
                    "read: unsupported mode '%s' (use 'l', 'a', or n bytes)", s);
                JS_FreeCString(ctx, s);
                return err;
            }
            keep[0] = src[0];  /* mode already points at keep */
            JS_FreeCString(ctx, s);
        }
    }

    if (want_bytes) {
        if (nbytes == 0) return JS_NewString(ctx, "");
        char *buf = js_malloc(ctx, (size_t)nbytes + 1);
        if (!buf) return JS_EXCEPTION;
        size_t n = cli_fread(buf, 1, (size_t)nbytes, f);
        buf[n] = 0;
        if (n == 0 && feof(f)) { js_free(ctx, buf); return JS_NULL; }
        JSValue r = JS_NewStringLen(ctx, buf, n);
        js_free(ctx, buf);
        return r;
    }

    if (mode[0] == 'a') {
        size_t cap = 4096, len = 0;
        char *buf = js_malloc(ctx, cap);
        if (!buf) return JS_EXCEPTION;
        char chunk[4096];
        size_t n;
        while ((n = cli_fread(chunk, 1, sizeof(chunk), f)) > 0) {
            if (len + n + 1 > cap) {
                while (len + n + 1 > cap) cap *= 2;
                char *nb = js_realloc(ctx, buf, cap);
                if (!nb) { js_free(ctx, buf); return JS_EXCEPTION; }
                buf = nb;
            }
            memcpy(buf + len, chunk, n);
            len += n;
        }
        JSValue r = JS_NewStringLen(ctx, buf, len);
        js_free(ctx, buf);
        return r;
    }

    /* default: line read */
    size_t cap = 256, len = 0;
    char *buf = js_malloc(ctx, cap);
    if (!buf) return JS_EXCEPTION;
    int got = 0;
    for (;;) {
        int c = cli_fgetc(f);
        if (c == EOF) break;
        got = 1;
        if (c == '\n') break;
        if (len + 2 > cap) {
            cap *= 2;
            char *nb = js_realloc(ctx, buf, cap);
            if (!nb) { js_free(ctx, buf); return JS_EXCEPTION; }
            buf = nb;
        }
        buf[len++] = (char)c;
    }
    if (!got) { js_free(ctx, buf); return JS_NULL; }
    JSValue r = JS_NewStringLen(ctx, buf, len);
    js_free(ctx, buf);
    return r;
}

static JSValue js_cli_write(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv, int magic)
{
    (void)this_val;
    FILE *f = cli_stream_for(magic);
    if (!f) return JS_ThrowInternalError(ctx, "invalid stream");
    for (int i = 0; i < argc; i++) {
        /* A string (or another primitive) is written as its UTF-8, an
         * ArrayBuffer, typed array, WasmBuffer or MappedBuffer as its bytes
         * (docs/design/platform_gaps_hsctl.md §5: JS_ToCStringLen wrote a
         * Uint8Array as "1,2,3" and an ArrayBuffer as "[object ArrayBuffer]";
         * Lua's writer was byte-safe already). A DataView is not a byte view
         * js_get_buffer takes, and no other object is converted - its
         * toString is app code. Each argument is converted and written
         * before the next is looked at, so no view is held across app code. */
        HlBufferView view = {0};
        const char *s = NULL;
        int needs_free = 0;
        if (!js_get_buffer(ctx, argv[i], &view, &s, &needs_free))
            return JS_ThrowTypeError(ctx, "write: expected a string, ArrayBuffer "
                                          "or typed array");
        size_t n = view.len;
        /* Charged before the copy (audit 41: uncharged, and a ctx kept past
         * app.main reaches request handlers). */
        if (hl_js_budget_charge(ctx, HL_WORK_CALL_UNITS +
                                     hl_work_bytes_units((uint64_t)n)) < 0) {
            if (needs_free && s) JS_FreeCString(ctx, s);
            return JS_EXCEPTION;
        }
        if (n && fwrite(view.data, 1, n, f) != n) {
            if (needs_free && s) JS_FreeCString(ctx, s);
            return JS_ThrowInternalError(ctx, "write failed");
        }
        if (needs_free && s) JS_FreeCString(ctx, s);
    }
    return JS_UNDEFINED;
}

static JSValue js_cli_flush(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv, int magic)
{
    (void)this_val; (void)argc; (void)argv;
    FILE *f = cli_stream_for(magic);
    if (hl_js_budget_charge(ctx, HL_WORK_CLI_FLUSH_UNITS) < 0)   /* audit 41 */
        return JS_EXCEPTION;
    if (f) fflush(f);
    return JS_UNDEFINED;
}

static JSValue js_cli_close(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv, int magic)
{
    /* No-op for stdin; we don't want to propagate fclose(stdin) to
     * other readers in the process. */
    (void)ctx; (void)this_val; (void)argc; (void)argv; (void)magic;
    return JS_UNDEFINED;
}

/* ── app.main's ctx.signal (shared/main_signal.h, platform gap 7) ───────
 *
 * A minimal AbortSignal-shaped object made in C (QuickJS has no AbortSignal,
 * and Hull adds no event machinery): `aborted`, `reason` ("SIGINT" /
 * "SIGTERM"), `onabort` (a function, settable) and `promise`, which settles
 * with the reason. Non-extensible, every property an accessor onto this
 * struct, so app code cannot forge a delivery or detach the promise.
 *
 * The signal is delivered on the loop thread as a run of its own
 * (vt_js_main_interrupt): onabort is called, the promise resolved and the
 * jobs that queues - main's continuation after `await ctx.signal.promise` -
 * drained, under the budget, deadline and stale-transaction guard a
 * hull:_task gets. Setting onabort or reading `promise` marks main as
 * registered, which is what earns it the grace; a main that never asked is
 * ended at once. */
typedef struct HlJsMainSignal {
    JSValue promise;
    JSValue resolve;
    JSValue reject;
    JSValue onabort;    /* JS_UNDEFINED or a function */
    int     sig;        /* delivered signal, 0 = none */
    int     watched;
} HlJsMainSignal;

static HlJsMainSignal *js_main_signal(JSContext *ctx)
{
    HlJS *js = JS_GetContextOpaque(ctx);
    return js ? (HlJsMainSignal *)js->main_signal : NULL;
}

static JSValue js_sig_get_aborted(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    HlJsMainSignal *ms = js_main_signal(ctx);
    return JS_NewBool(ctx, ms && ms->sig != 0);
}

static JSValue js_sig_get_reason(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    HlJsMainSignal *ms = js_main_signal(ctx);
    if (!ms || !ms->sig) return JS_UNDEFINED;
    return JS_NewString(ctx, hl_main_signal_name(ms->sig));
}

static JSValue js_sig_get_onabort(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    HlJsMainSignal *ms = js_main_signal(ctx);
    if (!ms) return JS_NULL;
    return JS_IsUndefined(ms->onabort) ? JS_NULL : JS_DupValue(ctx, ms->onabort);
}

static JSValue js_sig_set_onabort(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    (void)this_val;
    HlJsMainSignal *ms = js_main_signal(ctx);
    if (!ms) return JS_ThrowTypeError(ctx, "ctx.signal: app.main has ended");
    JSValueConst v = argc > 0 ? argv[0] : JS_UNDEFINED;
    if (!JS_IsNull(v) && !JS_IsUndefined(v) && !JS_IsFunction(ctx, v))
        return JS_ThrowTypeError(ctx, "ctx.signal.onabort must be a function or null");
    JS_FreeValue(ctx, ms->onabort);
    ms->onabort = JS_IsFunction(ctx, v) ? JS_DupValue(ctx, v) : JS_UNDEFINED;
    ms->watched = 1;
    return JS_UNDEFINED;
}

static JSValue js_sig_get_promise(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    HlJsMainSignal *ms = js_main_signal(ctx);
    if (!ms) return JS_ThrowTypeError(ctx, "ctx.signal: app.main has ended");
    ms->watched = 1;
    return JS_DupValue(ctx, ms->promise);
}

/* Build ctx.signal onto @p ms, or JS_EXCEPTION. */
static JSValue js_main_signal_make(JSContext *ctx, HlJsMainSignal *ms)
{
    JSValue funcs[2];
    ms->promise = JS_NewPromiseCapability(ctx, funcs);
    if (JS_IsException(ms->promise)) return JS_EXCEPTION;
    ms->resolve = funcs[0];
    ms->reject  = funcs[1];
    ms->onabort = JS_UNDEFINED;

    JSValue obj = JS_NewObject(ctx);
    if (JS_IsException(obj)) return JS_EXCEPTION;
    struct { const char *name; JSCFunction *get; JSCFunction *set; } props[] = {
        { "aborted", js_sig_get_aborted, NULL },
        { "reason",  js_sig_get_reason,  NULL },
        { "onabort", js_sig_get_onabort, js_sig_set_onabort },
        { "promise", js_sig_get_promise, NULL },
    };
    for (size_t i = 0; i < sizeof props / sizeof props[0]; i++) {
        JSAtom atom = JS_NewAtom(ctx, props[i].name);
        JSValue g = JS_NewCFunction(ctx, props[i].get, props[i].name, 0);
        JSValue st = props[i].set
            ? JS_NewCFunction(ctx, props[i].set, props[i].name, 1) : JS_UNDEFINED;
        int rc = (JS_IsException(g) || JS_IsException(st)) ? -1
               : JS_DefinePropertyGetSet(ctx, obj, atom, g, st, JS_PROP_ENUMERABLE);
        JS_FreeAtom(ctx, atom);
        if (rc < 0) {
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
    }
    if (JS_PreventExtensions(ctx, obj) < 0) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    return obj;
}

static void js_main_signal_free(JSContext *ctx, HlJsMainSignal *ms)
{
    if (!ms) return;
    JS_FreeValue(ctx, ms->promise);
    JS_FreeValue(ctx, ms->resolve);
    JS_FreeValue(ctx, ms->reject);
    JS_FreeValue(ctx, ms->onabort);
    free(ms);
}

static void js_main_signal_log(HlJS *js, JSValueConst err)
{
    const char *msg = js->budget_tripped ? NULL : JS_ToCString(js->ctx, err);
    log_error("[hull:main] interrupt handler error: %s",
              msg ? msg : js->budget_tripped ? hl_js_trip_reason(js)
                                             : "(unknown)");
    if (msg) JS_FreeCString(js->ctx, msg);
    JS_FreeValue(js->ctx, JS_GetException(js->ctx));
}

static int vt_js_main_interrupt_impl(HlRuntime *rt, int sig);
typedef struct { HlRuntime *rt; int sig; int handled; } js_main_interrupt_vmt_args;
static void vt_js_main_interrupt_vmt_job(void *ud)
{
    js_main_interrupt_vmt_args *a = (js_main_interrupt_vmt_args *)ud;
    a->handled = vt_js_main_interrupt_impl(a->rt, a->sig);
}

/* HlRuntimeVtable.main_interrupt: the runtime's half of the design above. */
static int vt_js_main_interrupt(HlRuntime *rt, int sig)
{
    HlVmThread *vmt = rt ? rt->vm_thread : NULL;
    if (vmt && !hl_vmt_on_vm_thread(vmt)) {
        js_main_interrupt_vmt_args a = { rt, sig, 0 };
        (void)hl_vmt_run(vmt, vt_js_main_interrupt_vmt_job, &a, NULL, NULL);
        return a.handled;
    }
    return vt_js_main_interrupt_impl(rt, sig);
}

static int vt_js_main_interrupt_impl(HlRuntime *rt, int sig)
{
    HlJS *js = (HlJS *)rt;
    if (!js || !js->ctx || !js->main_signal || !js->cli_main_active) return 0;
    JSContext *ctx = js->ctx;
    HlJsMainSignal *ms = (HlJsMainSignal *)js->main_signal;
    if (ms->sig) return ms->watched;   /* delivered once */
    ms->sig = sig;
    int handled = ms->watched;

    /* A run of its own, as hull:_task's fire (async.c): nothing of main's
     * stretch is active, and what this clobbers is put back after. */
    KlHttpConn   *save_conn        = js->active_conn;
    KlHttpRequest *save_req        = js->active_req;
    void         *save_timer       = js->active_timer;
    struct HlReqLife *save_life    = js->active_life;
    void        (*save_on_complete)(struct HlJS *, void *) = js->active_on_complete;
    void         *save_on_complete_ctx = js->active_on_complete_ctx;
    int           save_cli_main    = js->active_cli_main;
    void         *save_last_cont   = js->last_async_cont;
    int           save_pending     = js->async_pending;
    int64_t       save_count       = js->instruction_count;
    int           save_tripped     = js->budget_tripped;
    int           save_timed_out   = js->budget_timed_out;
    int           save_txn_failed  = js->budget_txn_failed;
    uint64_t      save_deadline    = hl_run_watch_save(&js->run_watch);
    uint64_t      save_entry_tag   = js->entry_tag;
    uint64_t      save_job_tag     = JS_GetJobTag(js->rt);
#ifdef HL_ENABLE_DB
    HlDbBudgetBinding save_budget  = hl_db_budget_current();
#endif
    js->active_conn            = NULL;
    js->active_req             = NULL;
    js->active_timer           = NULL;
    js->active_life            = NULL;
    js->active_on_complete     = NULL;
    js->active_on_complete_ctx = NULL;
    js->active_cli_main        = 0;
    js->last_async_cont        = NULL;
    js->async_pending          = 0;
    hl_js_budget_arm(js);
    hl_db_registry_guard_stale_txns(js->base.db_registry);

    JSValue reason = JS_NewString(ctx, hl_main_signal_name(sig));
    if (!JS_IsUndefined(ms->onabort)) {
        JSValue fn = JS_DupValue(ctx, ms->onabort);
        JSValueConst argv1[1] = { reason };
        JSValue ret = JS_Call(ctx, fn, JS_UNDEFINED, 1, argv1);
        JS_FreeValue(ctx, fn);
        if (JS_IsException(ret)) {
            JSValue exc = JS_GetException(ctx);
            js_main_signal_log(js, exc);
            JS_FreeValue(ctx, exc);
        } else {
            int st;
            (void)hl_js_entry_park(js, ret, &st);
            if (st == JS_PROMISE_REJECTED) {
                JSValue r = JS_PromiseResult(ctx, ret);
                js_main_signal_log(js, r);
                JS_FreeValue(ctx, r);
            }
        }
        JS_FreeValue(ctx, ret);
    }
    /* The promise settles with the reason; its reactions - main's own code
     * after `await ctx.signal.promise`, under main's tag (QuickJS HULL PATCH
     * 0008) - run in the drain below. */
    {
        JSValueConst argv1[1] = { reason };
        JSValue r = JS_Call(ctx, ms->resolve, JS_UNDEFINED, 1, argv1);
        if (JS_IsException(r)) JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, reason);
    hl_js_run_jobs(js);
    js->last_async_cont = NULL;
    (void)hl_js_entry_end_txn_check(js);

    if (js->budget_tripped)
        JS_FreeValue(ctx, JS_GetException(ctx));
    js->active_conn            = save_conn;
    js->active_req             = save_req;
    js->active_timer           = save_timer;
    js->active_life            = save_life;
    js->active_on_complete     = save_on_complete;
    js->active_on_complete_ctx = save_on_complete_ctx;
    js->active_cli_main        = save_cli_main;
    js->last_async_cont        = save_last_cont;
    js->async_pending          = save_pending;
    js->instruction_count      = save_count;
    js->budget_tripped         = save_tripped;
    js->budget_timed_out       = save_timed_out;
    js->budget_txn_failed      = save_txn_failed;
    hl_run_watch_restore(&js->run_watch, save_deadline);
    js->entry_tag = save_entry_tag;
    JS_SetJobTag(js->rt, save_job_tag);
#ifdef HL_ENABLE_DB
    hl_db_budget_restore(save_budget);
#endif
    return handled || !JS_IsUndefined(ms->onabort) ? 1 : 0;
}

/* .then / .catch callback wired to main's Promise in CLI mode. magic=0
 * → resolved, magic=1 → rejected. Captures the value on the runtime
 * and stops the event loop so vt_js_run_main can return. */
static JSValue js_cli_main_settle(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv, int magic)
{
    (void)this_val;
    HlJS *js = JS_GetContextOpaque(ctx);
    if (!js || !js->cli_main_value) return JS_UNDEFINED;

    JSValue *slot = (JSValue *)js->cli_main_value;
    JS_FreeValue(ctx, *slot);
    *slot = (argc >= 1) ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
    js->cli_main_rejected = (magic == 1) ? 1 : 0;
    js->cli_main_active   = 0;

    /* Tell the backend's event loop to exit so vt_js_run_main returns.
     * Works for both keel (kl_http_server_stop equivalent through the
     * wrapped event ctx) and the poll backend. */
    if (js->base.async_ctx)
        hl_async_backend()->stop(js->base.async_ctx);
    return JS_UNDEFINED;
}

/* Attach js_cli_main_settle's two callbacks to main's pending promise @p p
 * through the intrinsic Promise.prototype.then, running no app code. Hull
 * called whatever `p.then` read: an own `then` on the promise
 * (Object.defineProperty(p, "then", { value: f })) ran app code after
 * main's entry was parked, and was handed the callbacks - so it could end
 * main early with any exit code - and a throw from it was ignored, leaving
 * the CLI waiting (audit 24). So @p p must have the intrinsic prototype
 * and no own properties: then the `then` read from that (frozen) prototype
 * is the intrinsic one, and its species lookup reads only frozen intrinsics
 * (p.constructor -> Promise, Promise[Symbol.species]). Anything else fails
 * main. 0, or -1 with an exception pending. */
static int js_cli_main_watch(JSContext *ctx, JSValueConst p,
                             JSValueConst ok, JSValueConst bad)
{
    JSValue funcs[2];
    JSValue fresh = JS_NewPromiseCapability(ctx, funcs);
    if (JS_IsException(fresh)) return -1;
    JS_FreeValue(ctx, funcs[0]);
    JS_FreeValue(ctx, funcs[1]);
    JSValue iproto = JS_GetPrototype(ctx, fresh);   /* %Promise.prototype% */
    JS_FreeValue(ctx, fresh);
    JSValue proto = JS_GetPrototype(ctx, p);
    int same = JS_IsObject(iproto) && JS_IsObject(proto) &&
               JS_VALUE_GET_PTR(proto) == JS_VALUE_GET_PTR(iproto);
    JS_FreeValue(ctx, proto);
    if (!same) {
        JS_FreeValue(ctx, iproto);
        JS_ThrowTypeError(ctx, "app.main returned a promise whose "
                          "prototype was changed");
        return -1;
    }
    JSPropertyEnum *tab = NULL;
    uint32_t n = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &n, p,
                               JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK) < 0) {
        JS_FreeValue(ctx, iproto);
        return -1;
    }
    JS_FreePropertyEnum(ctx, tab, n);
    if (n != 0) {
        JS_FreeValue(ctx, iproto);
        JS_ThrowTypeError(ctx, "app.main returned a promise with properties "
                          "of its own (a then or constructor of its own is "
                          "not waited through)");
        return -1;
    }
    JSValue then_fn = JS_GetPropertyStr(ctx, iproto, "then");
    JS_FreeValue(ctx, iproto);
    if (JS_IsException(then_fn)) return -1;
    if (!JS_IsFunction(ctx, then_fn)) {
        JS_FreeValue(ctx, then_fn);
        JS_ThrowInternalError(ctx, "Promise.prototype.then is missing");
        return -1;
    }
    JSValueConst args[2] = { ok, bad };
    JSValue chained = JS_Call(ctx, then_fn, p, 2, args);
    JS_FreeValue(ctx, then_fn);
    if (JS_IsException(chained)) return -1;
    JS_FreeValue(ctx, chained);
    return 0;
}

static int vt_js_has_main(HlRuntime *rt)
{
    if (!rt) return 0;
    HlJS *js = (HlJS *)rt;
    if (!js->ctx) return 0;
    JSValue store = hl_js_internals(js->ctx);
    JSValue m = JS_GetPropertyStr(js->ctx, store, "__hull_main");
    int has = !JS_IsUndefined(m) && !JS_IsNull(m);
    JS_FreeValue(js->ctx, m);
    JS_FreeValue(js->ctx, store);
    return has;
}

/* True iff any route/middleware/timer/ws/sse handler has been
 * registered: a non-empty table in the internal store (hl_js_internals),
 * which only app.* registration fills. */
static int vt_js_has_server_handlers(HlRuntime *rt)
{
    if (!rt) return 0;
    HlJS *js = (HlJS *)rt;
    if (!js->ctx) return 0;
    static const char *keys[] = {
        "__hull_route_defs", "__hull_middleware", "__hull_post_middleware",
        "__hull_timer_defs", "__hull_ws_defs", "__hull_sse_defs",
        NULL
    };
    JSValue store = hl_js_internals(js->ctx);
    int found = 0;
    for (int i = 0; keys[i] && !found; i++) {
        JSValue v = JS_GetPropertyStr(js->ctx, store, keys[i]);
        if (JS_IsArray(js->ctx, v)) {
            JSValue len_val = JS_GetPropertyStr(js->ctx, v, "length");
            uint32_t len = 0;
            JS_ToUint32(js->ctx, &len, len_val);
            JS_FreeValue(js->ctx, len_val);
            if (len > 0) found = 1;
        }
        JS_FreeValue(js->ctx, v);
    }
    JS_FreeValue(js->ctx, store);
    return found;
}

/* ── test.runMain's streams (runtime/js/mod_test.c) ────────────────────
 *
 * ctx.stdin / stdout / stderr over a capture object instead of the process's
 * stdio: func_data[0] is { out: [chunks], err: [chunks], input: ArrayBuffer
 * | undefined, pos: n } (no prototypes), which js_test_run_main reads back.
 * Writes are charged as js_cli_write's; each chunk is an ArrayBuffer copy on
 * the VM heap, under its limit. The object is reachable only as these
 * functions' data. */
static int cap_list_push(JSContext *ctx, JSValueConst list, JSValue v)
{
    int32_t len = 0;
    if (hl_js_get_length32(ctx, list, &len) < 0) { JS_FreeValue(ctx, v); return -1; }
    return JS_DefinePropertyValueUint32(ctx, list, (uint32_t)len, v,
                                        JS_PROP_C_W_E) < 0 ? -1 : 0;
}

static JSValue js_cli_cap_write(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv, int magic,
                                JSValue *func_data)
{
    (void)this_val;
    JSValue list = JS_GetPropertyStr(ctx, func_data[0],
                                     magic == 2 ? "err" : "out");
    if (JS_IsException(list)) return JS_EXCEPTION;
    for (int i = 0; i < argc; i++) {
        /* As js_cli_write: a string as its UTF-8, a byte view as its bytes;
         * converted and copied before the next argument is looked at. */
        HlBufferView view = {0};
        const char *s = NULL;
        int needs_free = 0;
        if (!js_get_buffer(ctx, argv[i], &view, &s, &needs_free)) {
            JS_FreeValue(ctx, list);
            return JS_ThrowTypeError(ctx, "write: expected a string, ArrayBuffer "
                                          "or typed array");
        }
        size_t n = view.len;
        int rc = hl_js_budget_charge(ctx, HL_WORK_CALL_UNITS +
                                          hl_work_bytes_units((uint64_t)n));
        JSValue ab = JS_UNDEFINED;
        if (rc == 0 && n)
            ab = JS_NewArrayBufferCopy(ctx, (const uint8_t *)view.data, n);
        if (needs_free && s) JS_FreeCString(ctx, s);
        if (rc < 0 || JS_IsException(ab) ||
            (n && cap_list_push(ctx, list, ab) < 0)) {
            JS_FreeValue(ctx, list);
            return JS_EXCEPTION;
        }
    }
    JS_FreeValue(ctx, list);
    return JS_UNDEFINED;
}

static JSValue js_cli_cap_flush(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv, int magic,
                                JSValue *func_data)
{
    (void)this_val; (void)argc; (void)argv; (void)magic; (void)func_data;
    if (hl_js_budget_charge(ctx, HL_WORK_CLI_FLUSH_UNITS) < 0)
        return JS_EXCEPTION;
    return JS_UNDEFINED;
}

static JSValue js_cli_cap_close(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv, int magic,
                                JSValue *func_data)
{
    (void)ctx; (void)this_val; (void)argc; (void)argv; (void)magic;
    (void)func_data;
    return JS_UNDEFINED;
}

static JSValue js_cli_cap_read(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv, int magic,
                               JSValue *func_data)
{
    (void)this_val; (void)magic;
    /* As js_cli_read: only app.main's own code reads. */
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    int mains = js && (js->active_cli_main ||
                       (js->cli_main_active && js->cli_main_tag != 0 &&
                        JS_GetJobTag(js->rt) == js->cli_main_tag));
    if (!mains)
        return JS_ThrowTypeError(ctx, "ctx.stdin.read() is only available in "
                                      "app.main's own code (it blocks the event loop)");
    if (hl_js_budget_charge(ctx, HL_WORK_CLI_FLUSH_UNITS) < 0) return JS_EXCEPTION;

    int want_bytes = 0;
    int64_t nbytes = 0;
    char mode = 'l';
    if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        if (JS_IsNumber(argv[0])) {
            if (JS_ToInt64(ctx, &nbytes, argv[0]) != 0) return JS_EXCEPTION;
            if (nbytes < 0) return JS_ThrowRangeError(ctx, "read: negative count");
            want_bytes = 1;
        } else {
            const char *s = JS_ToCString(ctx, argv[0]);
            if (!s) return JS_EXCEPTION;
            const char *src = (s[0] == '*' ? s + 1 : s);
            if (src[0] != 'a' && src[0] != 'l') {
                JSValue err = JS_ThrowRangeError(ctx,
                    "read: unsupported mode '%s' (use 'l', 'a', or n bytes)", s);
                JS_FreeCString(ctx, s);
                return err;
            }
            mode = src[0];
            JS_FreeCString(ctx, s);
        }
    }
    if (want_bytes && nbytes == 0) return JS_NewString(ctx, "");

    /* A 64-bit position (audit 45: kept as uint32, an input over 4 GiB -
     * possible with a heap limit above that - wrapped and was read again). */
    int64_t pos = 0;
    {
        JSValue pv = JS_GetPropertyStr(ctx, func_data[0], "pos");
        if (JS_IsException(pv)) return JS_EXCEPTION;
        int prc = JS_ToInt64(ctx, &pos, pv);
        JS_FreeValue(ctx, pv);
        if (prc < 0) return JS_EXCEPTION;
        if (pos < 0) pos = 0;
    }
    JSValue in = JS_GetPropertyStr(ctx, func_data[0], "input");
    if (JS_IsException(in)) return JS_EXCEPTION;
    size_t len = 0;
    const uint8_t *buf = JS_IsUndefined(in) ? NULL : JS_GetArrayBuffer(ctx, &len, in);
    if (!buf) { JS_FreeValue(ctx, JS_GetException(ctx)); len = 0; }
    if ((uint64_t)pos > len) pos = (int64_t)len;
    size_t avail = len - (size_t)pos;
    const uint8_t *p = buf ? buf + pos : NULL;

    size_t take, skip = 0;
    int got;
    if (want_bytes) {
        take = (uint64_t)nbytes < (uint64_t)avail ? (size_t)nbytes : avail;
        got = take > 0;
    } else if (mode == 'a') {
        take = avail;
        got = 1;                       /* "a" at EOF is "", as stdio's */
    } else {
        const uint8_t *nl = avail ? memchr(p, '\n', avail) : NULL;
        take = nl ? (size_t)(nl - p) : avail;
        skip = nl ? 1 : 0;
        got = avail > 0;
    }
    /* The string is made before anything else runs: no app code between
     * taking the buffer's pointer and the copy. */
    JSValue r = got ? JS_NewStringLen(ctx, take ? (const char *)p : "", take)
                    : JS_NULL;
    JS_FreeValue(ctx, in);
    if (JS_IsException(r)) return r;
    if (JS_DefinePropertyValueStr(ctx, func_data[0], "pos",
                                  JS_NewInt64(ctx, pos + (int64_t)(take + skip)),
                                  JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, r);
        return JS_EXCEPTION;
    }
    return r;
}

/* test.runMain's readSecret: opts.stdin is no terminal, so one line as read()
 * takes it, the prompt ignored - what the real one does from a pipe. */
static JSValue js_cli_cap_read_secret(JSContext *ctx, JSValueConst this_val,
                                      int argc, JSValueConst *argv, int magic,
                                      JSValue *func_data)
{
    (void)argc; (void)argv;
    return js_cli_cap_read(ctx, this_val, 0, NULL, magic, func_data);
}

/* An error value's text, for a test's captured stderr: .message, else the
 * value as a string. Either conversion can run app code and throw; a throw
 * is cleared, never left pending. */
static void extract_main_error(JSContext *ctx, JSValueConst err,
                               char *buf, size_t size)
{
    const char *msg = NULL;
    JSValue m = JS_IsObject(err) ? JS_GetPropertyStr(ctx, err, "message")
                                 : JS_UNDEFINED;
    if (JS_IsException(m)) { JS_FreeValue(ctx, JS_GetException(ctx)); m = JS_UNDEFINED; }
    if (!JS_IsUndefined(m) && !JS_IsNull(m)) {
        msg = JS_ToCString(ctx, m);
        if (!msg) JS_FreeValue(ctx, JS_GetException(ctx));
    }
    if (!msg) {
        msg = JS_ToCString(ctx, err);
        if (!msg) JS_FreeValue(ctx, JS_GetException(ctx));
    }
    snprintf(buf, size, "%s", msg ? msg : "(unknown)");
    if (msg) JS_FreeCString(ctx, msg);
    JS_FreeValue(ctx, m);
}

/* One app.main invocation: the real runner's (vt_js_run_main) or a test's
 * (js_test_run_main, test.runMain). They differ only in where ctx's args,
 * env and streams come from, where the runner's own messages go, and how
 * the loop is driven while main waits. */
typedef struct HlJsMainRun {
    /* The real runner: argv, the env allowlist (values from getenv). */
    int                argc;
    char             **argv;
    const char *const *env;
    /* test.runMain: ctx.args / ctx.env are copies of these (checked by
     * js_test_run_main), the streams capture into @c cap, and the wait is
     * bounded by @c timeout_ms (0 = none) and the case's budget. */
    int                test;
    JSValueConst       args;
    JSValueConst       env_obj;
    JSValueConst       cap;
    uint32_t           timeout_ms;
    int64_t            case_used;   /* the calling case's count so far */
    /* out (test) */
    int64_t            used;        /* main's stretches' instructions in all */
    int                gave_up;     /* 1 timed out, 2 over the case's budget */
    char               msg[512];    /* what the real runner prints on stderr */
} HlJsMainRun;

static void js_test_main_abandon(HlJS *js);

static void js_main_report(HlJsMainRun *r, const char *prefix, const char *arg)
{
    if (r && r->test) {
        snprintf(r->msg, sizeof r->msg, "%s%s", prefix, arg);
        return;
    }
    hl_eprintf_line("%s%s", prefix, arg);
}

/* The exception main raised: logged by the real runner (hl_js_dump_error),
 * kept as "[hull:main] error: ..." by a test's. */
static void js_main_error(HlJS *js, HlJsMainRun *r)
{
    if (!r->test) {
        hl_js_dump_error(js);
        return;
    }
    JSValue exc = JS_GetException(js->ctx);
    if (js->budget_tripped) {
        js_main_report(r, "[hull:main] error: ", hl_js_trip_reason(js));
    } else {
        /* The error's getters are app code: run as main's, and what they
         * queue dropped with main (js_test_main_abandon; audit 45). */
        if (js->cli_main_tag)
            hl_js_run_tag_enter(js, js->cli_main_tag);
        char buf[480];
        extract_main_error(js->ctx, exc, buf, sizeof buf);
        js_main_report(r, "[hull:main] error: ", buf);
    }
    JS_FreeValue(js->ctx, exc);
    js_test_main_abandon(js);
}

static int coerce_js_exit_code(JSContext *ctx, JSValue v, HlJsMainRun *r)
{
    if (JS_IsUndefined(v) || JS_IsNull(v)) return 0;
    if (JS_IsNumber(v)) {
        int32_t i = 0;
        if (JS_ToInt32(ctx, &i, v) != 0) return 1;
        if (i < 0) i = 0;
        if (i > 255) i = i & 0xff;
        return i;
    }
    const char *s = JS_ToCString(ctx, v);
    js_main_report(r, "[hull:main] non-numeric return: ",
                   s ? s : "(unprintable)");
    if (s) JS_FreeCString(ctx, s);
    else JS_FreeValue(ctx, JS_GetException(ctx));
    return 1;
}

/* test.runMain's wait (run_until's predicate): each of main's resumes
 * re-arms the budget, so what a stretch used is taken off here, between
 * ticks, and added up; the wait ends when main has settled, when its run or
 * the case's budget is spent, or when the time bound passes. */
typedef struct {
    HlJS        *js;
    HlJsMainRun *r;
    uint64_t     deadline;   /* backend->monotonic_ms(); 0 = none */
    int          expired;    /* the wake timer at `deadline` fired */
} HlJsMainWait;

/* A timer at the wait's deadline: the loop's tick is up to 100 ms, so a
 * shorter timeout went unnoticed while main settled within the tick
 * (audit 45). */
static void js_main_test_wait_expired(void *user)
{
    ((HlJsMainWait *)user)->expired = 1;
}

static void js_main_take_used(HlJS *js, HlJsMainRun *r)
{
    (void)r;   /* r->used is js->budget_sink while a test main runs */
    hl_js_budget_sink_fold(js);
}

static int js_main_test_wait_done(void *user)
{
    HlJsMainWait *w = (HlJsMainWait *)user;
    HlJS *js = w->js;
    js_main_take_used(js, w->r);
    if (!js->cli_main_active) return 1;                  /* main settled */
    int64_t limit = js->max_instructions;
    if (js->budget_tripped ||
        (limit > 0 && (w->r->used >= limit - w->r->case_used ||
                       w->r->used > INT64_MAX - w->r->case_used))) {
        w->r->gave_up = 2;
        return 1;
    }
    if (w->expired ||
        (w->deadline && hl_async_backend()->monotonic_ms() >= w->deadline)) {
        w->r->gave_up = 1;
        return 1;
    }
    return 0;
}

/* ctx.stdin / stdout / stderr: the process's, or (test) the capture's. */
static int js_main_streams(JSContext *ctx, JSValueConst ctxobj, HlJsMainRun *r)
{
    struct { const char *prop; int magic; int writer; } streams[] = {
        { "stdin",  0, 0 },
        { "stdout", 1, 1 },
        { "stderr", 2, 1 },
    };
    for (size_t i = 0; i < sizeof(streams)/sizeof(streams[0]); i++) {
        JSValue s = JS_NewObject(ctx);
        if (JS_IsException(s)) return -1;
        const char *n1 = streams[i].writer ? "write" : "read";
        const char *n2 = streams[i].writer ? "flush" : "close";
        JSValue f1, f2;
        if (r->test) {
            JSValueConst data[1] = { r->cap };
            f1 = JS_NewCFunctionData(ctx, streams[i].writer ? js_cli_cap_write
                                                            : js_cli_cap_read,
                                     1, streams[i].magic, 1, data);
            f2 = JS_NewCFunctionData(ctx, streams[i].writer ? js_cli_cap_flush
                                                            : js_cli_cap_close,
                                     0, streams[i].magic, 1, data);
        } else {
            f1 = JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)
                                      (streams[i].writer ? js_cli_write : js_cli_read),
                                      n1, 1, JS_CFUNC_generic_magic,
                                      streams[i].magic);
            f2 = JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)
                                      (streams[i].writer ? js_cli_flush : js_cli_close),
                                      n2, 0, JS_CFUNC_generic_magic,
                                      streams[i].magic);
        }
        JS_SetPropertyStr(ctx, s, n1, f1);
        JS_SetPropertyStr(ctx, s, n2, f2);
        if (!streams[i].writer) {
            JSValue f3;
            if (r->test) {
                JSValueConst data[1] = { r->cap };
                f3 = JS_NewCFunctionData(ctx, js_cli_cap_read_secret, 1,
                                         streams[i].magic, 1, data);
            } else {
                f3 = JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_cli_read_secret,
                                          "readSecret", 1, JS_CFUNC_generic_magic,
                                          streams[i].magic);
            }
            JS_SetPropertyStr(ctx, s, "readSecret", f3);
        }
        JS_SetPropertyStr(ctx, ctxobj, streams[i].prop, s);
    }
    return 0;
}

/* A test main is over - given up on, or settled with its result read:
 * its run tag is failed, so a job it left (an un-awaited chain, or one its
 * error's getter queued while the result was read) is dropped unrun instead
 * of running inside a later case (audit 45), and forgotten, so an op of it
 * that resumes later is told apart as stale, not as a transaction held
 * across a wait. */
static void js_test_main_abandon(HlJS *js)
{
    hl_js_run_tag_abandon(js, js->cli_main_tag);
    js->cli_main_tag = 0;
}

/* Run app.main once (the real runner, or test.runMain). The exit code in
 * *exit_code_out; 0 when main settled fulfilled, -1 when it could not start,
 * threw or rejected, or (test) was given up. */
static int js_main_run(HlJS *js, HlJsMainRun *r, int *exit_code_out)
{
    JSContext *ctx = js->ctx;
    *exit_code_out = 1;

    /* Look up the main function. */
    JSValue store = hl_js_internals(ctx);
    JSValue main_fn = JS_GetPropertyStr(ctx, store, "__hull_main");
    if (!JS_IsFunction(ctx, main_fn)) {
        JS_FreeValue(ctx, main_fn);
        JS_FreeValue(ctx, store);
        return -1;
    }

    /* Build ctx object. */
    JSValue ctxobj = JS_NewObject(ctx);

    /* ctx.args = [...argv] */
    JSValue args_arr = JS_NewArray(ctx);
    if (r->test) {
        /* Checked by js_test_run_main: an array of strings, its own. */
        int32_t n = 0;
        if (JS_IsArray(ctx, r->args) && hl_js_get_length32(ctx, r->args, &n) == 0) {
            for (int32_t i = 0; i < n; i++)
                JS_SetPropertyUint32(ctx, args_arr, (uint32_t)i,
                                     JS_GetPropertyUint32(ctx, r->args, (uint32_t)i));
        }
    } else {
        for (int i = 0; i < r->argc; i++) {
            JS_SetPropertyUint32(ctx, args_arr, (uint32_t)i,
                                 JS_NewString(ctx, r->argv[i] ? r->argv[i] : ""));
        }
    }
    JS_SetPropertyStr(ctx, ctxobj, "args", args_arr);

    /* ctx.env = { NAME: value, ... } from env_allowlist; a test's is exactly
     * opts.env (names checked against the manifest by js_test_run_main). */
    JSValue env_obj;
    if (r->test) {
        env_obj = JS_NewObject(ctx);
        if (JS_IsObject(r->env_obj)) {
            JSPropertyEnum *props = NULL;
            uint32_t np = 0;
            if (JS_GetOwnPropertyNames(ctx, &props, &np, r->env_obj,
                                       JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                for (uint32_t i = 0; i < np; i++)
                    JS_SetProperty(ctx, env_obj, props[i].atom,
                                   JS_GetProperty(ctx, r->env_obj, props[i].atom));
                JS_FreePropertyEnum(ctx, props, np);
            } else {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
        }
    } else {
        env_obj = JS_NewObject(ctx);
        if (r->env) {
            for (int i = 0; r->env[i]; i++) {
                const char *name = r->env[i];
                const char *val = getenv(name);
                if (val)
                    JS_SetPropertyStr(ctx, env_obj, name, JS_NewString(ctx, val));
            }
        }
    }
    JS_SetPropertyStr(ctx, ctxobj, "env", env_obj);

    /* ctx.stdin / stdout / stderr */
    if (js_main_streams(ctx, ctxobj, r) != 0) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, ctxobj);
        JS_FreeValue(ctx, main_fn);
        JS_FreeValue(ctx, store);
        return -1;
    }

    /* ctx.signal (gap 7). Alive for the main window: freed below. */
    HlJsMainSignal *msig = calloc(1, sizeof *msig);
    if (!msig) {
        JS_FreeValue(ctx, ctxobj);
        JS_FreeValue(ctx, main_fn);
        JS_FreeValue(ctx, store);
        return -1;
    }
    msig->promise = JS_UNDEFINED;
    msig->resolve = JS_UNDEFINED;
    msig->reject  = JS_UNDEFINED;
    msig->onabort = JS_UNDEFINED;
    JSValue sigobj = js_main_signal_make(ctx, msig);
    if (JS_IsException(sigobj)) {
        js_main_error(js, r);
        js_main_signal_free(ctx, msig);
        JS_FreeValue(ctx, ctxobj);
        JS_FreeValue(ctx, main_fn);
        JS_FreeValue(ctx, store);
        return -1;
    }
    JS_SetPropertyStr(ctx, ctxobj, "signal", sigobj);
    js->main_signal = msig;

    /* Call main(ctx): an entry point like any other - its own budget, no
     * request active, and no continuation from earlier to chain to. Each
     * later resume of main's awaits re-arms the budget (async.c), so a
     * long-lived CLI is limited per uninterrupted stretch, not in total. */
    js->active_conn = NULL;
    js->active_req = NULL;
    js->active_timer = NULL;
    js->active_life = NULL;
    js->last_async_cont = NULL;
    hl_js_budget_arm_kind(js, HL_RUN_MAIN);   /* app.main's own deadline */
    hl_js_run_tag_new(js);                    /* a run of its own (audit 30) */
    js->cli_main_tag = js->entry_tag;
    JSValue call_argv[1] = { ctxobj };
    js->active_cli_main = 1;   /* the ops main makes are main's */
    JSValue ret = JS_Call(ctx, main_fn, JS_UNDEFINED, 1, call_argv);
    JS_FreeValue(ctx, ctxobj);

    if (JS_IsException(ret)) {
        js->active_cli_main = 0;
        js->last_async_cont = NULL;
        hl_js_sleep_cancel_pending(js);
        js_main_error(js, r);
        if (r->test) js_main_take_used(js, r);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, main_fn);
        JS_FreeValue(ctx, store);
        js_main_signal_free(ctx, msig);
        js->main_signal = NULL;
        return -1;
    }

    /* Drain microtasks - resolves any synchronously-resolvable Promise -
     * then, when main waits, wire its continuations into one run and check
     * the wait: a transaction open across it is rolled back and main fails
     * at its next resume (exit 1), instead of going on in autocommit with
     * its COMMIT "succeeding" (audit 7 M3). */
    int park_st;
    (void)hl_js_entry_park(js, ret, &park_st);
    if (park_st != JS_PROMISE_PENDING)
        hl_js_run_jobs(js);   /* a sync main's queued jobs */
    js->active_cli_main = 0;
    js->last_async_cont = NULL;
    /* Main's own stretch is over: a transaction still open was opened by
     * it and is held across whatever its code now waits on (a waiting main
     * was checked by the park, so nothing is open then). Rolled back, and
     * main's tag failed, so a chain it left on a promise Hull does not
     * drive - settled later by a request, when main also registered
     * routes - never runs on in autocommit (audit 35). It used to stay open
     * until the next entry's guard rolled it back unseen. */
    (void)hl_js_entry_end_txn_check(js);
    if (r->test) js_main_take_used(js, r);

    /* Branch on whether main returned a Promise. */
    JSValue value = ret;
    int owned_value = 0;
    int rejected = 0;
    JSPromiseStateEnum st = JS_PromiseState(ctx, ret);

    if (js->budget_tripped) {
        /* Over the limit before main settled: its promise never will (a
         * tripped run settles nothing), so do not wait on it. */
        js_main_report(r, "[hull:main] ", hl_js_trip_reason(js));
        hl_js_sleep_cancel_pending(js);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, main_fn);
        JS_FreeValue(ctx, store);
        js_main_signal_free(ctx, msig);
        js->main_signal = NULL;
        return -1;
    }

    if (st == JS_PROMISE_PENDING) {
        /* Main's pending promise is driven by either async backend, including
         * a standalone poll context with no HTTP server. */
        if (!js->base.async_ctx) {
            js_main_report(r, "[hull:main] ", "no async context to drive event loop");
            hl_js_sleep_cancel_pending(js);
            if (r->test) js_test_main_abandon(js);
            JS_FreeValue(ctx, ret);
            JS_FreeValue(ctx, main_fn);
            JS_FreeValue(ctx, store);
            js_main_signal_free(ctx, msig);
            js->main_signal = NULL;
            return -1;
        }

        JSValue settled_slot = JS_UNDEFINED;
        js->cli_main_active   = 1;
        js->cli_main_rejected = 0;
        js->cli_main_value    = &settled_slot;

        JSValue resolve_cb = JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)js_cli_main_settle,
            "__hull_main_resolved", 1, JS_CFUNC_generic_magic, 0);
        JSValue reject_cb = JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)js_cli_main_settle,
            "__hull_main_rejected", 1, JS_CFUNC_generic_magic, 1);
        /* Plumbing QuickJS calls when main settles: no call hooks (QuickJS
         * HULL PATCH 0011), so a tripped run still records how it ended. */
        JS_SetEmbedderFunction(resolve_cb, 0);
        JS_SetEmbedderFunction(reject_cb, 0);
        int wrc = (JS_IsException(resolve_cb) || JS_IsException(reject_cb))
                ? -1 : js_cli_main_watch(ctx, ret, resolve_cb, reject_cb);
        JS_FreeValue(ctx, resolve_cb);
        JS_FreeValue(ctx, reject_cb);
        if (wrc != 0) {
            JSValue exc = JS_GetException(ctx);
            const char *msg = JS_ToCString(ctx, exc);
            js_main_report(r, "[hull:main] ",
                           msg ? msg : "cannot wait for main's promise");
            if (msg) JS_FreeCString(ctx, msg);
            else JS_FreeValue(ctx, JS_GetException(ctx));
            JS_FreeValue(ctx, exc);
            js->cli_main_value = NULL;
            js->cli_main_active = 0;
            hl_js_sleep_cancel_pending(js);
            JS_FreeValue(ctx, settled_slot);
            JS_FreeValue(ctx, ret);
            JS_FreeValue(ctx, main_fn);
            JS_FreeValue(ctx, store);
            js_main_signal_free(ctx, msig);
            js->main_signal = NULL;
            return -1;
        }

        hl_js_run_jobs(js);  /* in case both already settled via microtasks */
        js->last_async_cont = NULL;

        if (js->cli_main_active) {
            /* Drive the event loop via the async backend. On HTTP=1
             * this is a wrap around KlHttpServer's KlEventCtx; on HTTP=0
             * it's the poll backend's standalone loop. The .then
             * callbacks attached above (js_cli_main_settle) call
             * backend->stop when main's promise settles. A test's wait is
             * bounded (js_main_test_wait_done). */
            int srv_rc;
            if (r->test) {
                const HlAsyncBackend *be = hl_async_backend();
                HlJsMainWait w = { js, r, 0, 0 };
                uint64_t wake = 0;
                if (r->timeout_ms) {
                    w.deadline = be->monotonic_ms() + r->timeout_ms;
                    wake = be->timer_add(js->base.async_ctx, r->timeout_ms,
                                         js_main_test_wait_expired, &w);
                }
                srv_rc = be->run_until(js->base.async_ctx,
                                       js_main_test_wait_done, &w);
                if (wake) be->timer_cancel(js->base.async_ctx, wake);
                js_main_take_used(js, r);   /* the last stretch */
                if (srv_rc >= 0 && js->cli_main_active) {
                    /* Given up while main still waits: its run's later jobs
                     * are dropped unrun (its tag failed), and its settle
                     * callbacks find no slot to write. */
                    if (!r->gave_up) r->gave_up = 1;
                    js_test_main_abandon(js);
                    js->cli_main_value = NULL;
                    js->cli_main_active = 0;
                    JS_FreeValue(ctx, settled_slot);
                    JS_FreeValue(ctx, ret);
                    JS_FreeValue(ctx, main_fn);
                    JS_FreeValue(ctx, store);
                    js_main_signal_free(ctx, msig);
                    js->main_signal = NULL;
                    return -1;
                }
            } else {
                srv_rc = hl_async_backend()->run(js->base.async_ctx);
            }
            int ended = r->test ? 0 : hl_main_signal_ended();
            if (srv_rc >= 0 && js->cli_main_active && ended) {
                /* An interrupt ended main (shared/main_signal.h): it is
                 * still pending, and the exit status is 128 + the signal. */
                js->cli_main_value = NULL;
                js->cli_main_active = 0;
                hl_js_sleep_cancel_pending(js);
                JS_FreeValue(ctx, settled_slot);
                JS_FreeValue(ctx, ret);
                JS_FreeValue(ctx, main_fn);
                JS_FreeValue(ctx, store);
                js_main_signal_free(ctx, msig);
                js->main_signal = NULL;
                *exit_code_out = 128 + ended;
                return -1;
            }
            if (srv_rc < 0 || js->cli_main_active) {
                js_main_report(r, "[hull:main] ", "event loop ended before main settled");
                js->cli_main_value = NULL;
                js->cli_main_active = 0;
                hl_js_sleep_cancel_pending(js);
                if (r->test) js_test_main_abandon(js);
                JS_FreeValue(ctx, settled_slot);
                JS_FreeValue(ctx, ret);
                JS_FreeValue(ctx, main_fn);
                JS_FreeValue(ctx, store);
                js_main_signal_free(ctx, msig);
                js->main_signal = NULL;
                return -1;
            }
            hl_js_run_jobs(js);  /* drain anything that landed after stop */
            if (r->test) js_main_take_used(js, r);
        }

        value = settled_slot;
        owned_value = 1;
        rejected = js->cli_main_rejected;
        js->cli_main_value = NULL;
        js->cli_main_active = 0;
    } else if (st == JS_PROMISE_FULFILLED || st == JS_PROMISE_REJECTED) {
        value = JS_PromiseResult(ctx, ret);
        owned_value = 1;
        rejected = (st == JS_PROMISE_REJECTED);
    }

    int rc;
    /* Reading the result runs app code (an error's getters, toString,
     * valueOf): under main's own tag, so whatever it queues is main's and
     * dropped with it below (js_test_main_abandon). */
    if (r->test && js->cli_main_tag)
        hl_js_run_tag_enter(js, js->cli_main_tag);
    if (rejected) {
        if (r->test) {
            char buf[480];
            extract_main_error(ctx, value, buf, sizeof buf);
            js_main_report(r, "[hull:main] promise rejected: ", buf);
        } else {
            const char *msg = JS_ToCString(ctx, value);
            hl_eprintf_line("[hull:main] promise rejected: %s",
                    msg ? msg : "(unknown)");
            if (msg) JS_FreeCString(ctx, msg);
        }
        rc = 1;
    } else {
        rc = coerce_js_exit_code(ctx, value, r);
    }

    if (owned_value) JS_FreeValue(ctx, value);
    JS_FreeValue(ctx, ret);
    JS_FreeValue(ctx, main_fn);
    JS_FreeValue(ctx, store);
    if (r->test) js_test_main_abandon(js);

    js_main_signal_free(ctx, msig);
    js->main_signal = NULL;

    *exit_code_out = rc;
    return rejected ? -1 : 0;
}

static int vt_js_run_main(HlRuntime *rt, KlHttpServer *server,
                           int argc, char **argv,
                           const char *const *env_allowlist,
                           int *exit_code_out)
{
    if (exit_code_out) *exit_code_out = 1;
    if (!rt || !exit_code_out) return -1;
    HlJS *js = (HlJS *)rt;

    /* Same reasoning as the Lua side: CLI bypasses wire_routes_server,
     * so the server pointer isn't wired. Async ops (hull.sleep,
     * compute.async, gpu.async, http.fetch) reach for js->server. */
    if (server) js->server = server;

    HlJsMainRun r;
    memset(&r, 0, sizeof r);
    r.argc = argc;
    r.argv = argv;
    r.env  = env_allowlist;
    r.args = JS_UNDEFINED;
    r.env_obj = JS_UNDEFINED;
    r.cap  = JS_UNDEFINED;
    return js_main_run(js, &r, exit_code_out);
}

/* ── test.runMain(args?, opts?) ────────────────────────────────────────
 *
 * The JS twin of Lua's test.run_main (runtime/lua/runtime.c): runs the
 * loaded app's app.main once inside the calling test case and returns
 * { code, stdout, stderr }. ctx.args is @p args (strings), ctx.stdin reads
 * opts.stdin (a string or byte view), ctx.stdout / ctx.stderr are captured,
 * and ctx.env is exactly opts.env, whose names must be in the manifest's
 * `env` list. main's waits are driven on the test's event loop until it
 * settles, at most opts.timeoutMs (default HL_TEST_MAIN_TIMEOUT_MS, never
 * past the case's own deadline); a main given up then throws. A throw or
 * rejection is code 1 with the runner's message on the captured stderr. As
 * test.get's request, main runs on the case's time: its instructions are
 * added to the case's, the case's deadline and run tag put back, and the
 * stale-transaction guard held off while the case has a transaction open. */
#define HL_TEST_MAIN_TIMEOUT_MS  10000u
#define HL_TEST_MAIN_MAX_ARGS    1024

/* The captured chunks of @p key (plus @p tail and a newline) as one string
 * (UTF-8 decoded, invalid bytes replaced) or, with @p as_bytes, as an
 * ArrayBuffer of the bytes as written (audit 45: binary output came back
 * only as the decoded string, where Lua returns the raw bytes). */
static JSValue cap_list_string(JSContext *ctx, JSValueConst cap, const char *key,
                               const char *tail, int as_bytes)
{
    JSValue list = JS_GetPropertyStr(ctx, cap, key);
    if (JS_IsException(list)) return JS_EXCEPTION;
    int32_t n = 0;
    if (hl_js_get_length32(ctx, list, &n) < 0) { JS_FreeValue(ctx, list); return JS_EXCEPTION; }
    size_t tlen = tail ? strlen(tail) : 0;
    size_t total = tlen + (tail ? 1 : 0);
    for (int32_t i = 0; i < n; i++) {
        JSValue ab = JS_GetPropertyUint32(ctx, list, (uint32_t)i);
        size_t len = 0;
        if (!JS_GetArrayBuffer(ctx, &len, ab)) JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, ab);
        if (len > SIZE_MAX / 2 - total) { JS_FreeValue(ctx, list); return JS_ThrowRangeError(ctx, "output too large"); }
        total += len;
    }
    char *buf = js_malloc(ctx, total + 1);
    if (!buf) { JS_FreeValue(ctx, list); return JS_EXCEPTION; }
    size_t off = 0;
    for (int32_t i = 0; i < n; i++) {
        JSValue ab = JS_GetPropertyUint32(ctx, list, (uint32_t)i);
        size_t len = 0;
        const uint8_t *p = JS_GetArrayBuffer(ctx, &len, ab);
        if (!p) JS_FreeValue(ctx, JS_GetException(ctx));
        else if (len <= total - off) { memcpy(buf + off, p, len); off += len; }
        JS_FreeValue(ctx, ab);
    }
    if (tail) { memcpy(buf + off, tail, tlen); off += tlen; buf[off++] = '\n'; }
    JS_FreeValue(ctx, list);
    JSValue s = as_bytes ? JS_NewArrayBufferCopy(ctx, (const uint8_t *)buf, off)
                         : JS_NewStringLen(ctx, buf, off);
    js_free(ctx, buf);
    return s;
}

JSValue js_test_run_main(JSContext *ctx, JSValueConst this_val,
                         int argc, JSValueConst *argv)
{
    (void)this_val;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js) return JS_ThrowInternalError(ctx, "test not initialized");
    if (!vt_js_has_main((HlRuntime *)js))
        return JS_ThrowTypeError(ctx, "test.runMain: the app did not register app.main");
    if (js->active_cli_main || js->cli_main_active || js->main_signal)
        return JS_ThrowTypeError(ctx, "test.runMain: app.main is already running");

    JSValueConst a0 = argc >= 1 ? argv[0] : JS_UNDEFINED;
    JSValueConst a1 = argc >= 2 ? argv[1] : JS_UNDEFINED;

    /* Copies of what the test passed, checked: main gets these, not the
     * test's own objects. */
    JSValue args = JS_NewArray(ctx);
    JSValue env = JS_UNDEFINED;
    JSValue cap = JS_UNDEFINED;
    JSValue ret = JS_EXCEPTION;
    if (JS_IsException(args)) return JS_EXCEPTION;
    if (!JS_IsUndefined(a0) && !JS_IsNull(a0)) {
        if (!JS_IsArray(ctx, a0)) {
            JS_ThrowTypeError(ctx, "test.runMain: args must be an array of strings");
            goto out;
        }
        int32_t n = 0;
        if (hl_js_get_length32(ctx, a0, &n) < 0) goto out;
        if (n > HL_TEST_MAIN_MAX_ARGS) {
            JS_ThrowRangeError(ctx, "test.runMain: more than %d args", HL_TEST_MAIN_MAX_ARGS);
            goto out;
        }
        for (int32_t i = 0; i < n; i++) {
            JSValue v = JS_GetPropertyUint32(ctx, a0, (uint32_t)i);
            if (JS_IsException(v)) goto out;
            if (!JS_IsString(v)) {
                JS_FreeValue(ctx, v);
                JS_ThrowTypeError(ctx, "test.runMain: args[%d] is not a string", (int)i);
                goto out;
            }
            if (JS_DefinePropertyValueUint32(ctx, args, (uint32_t)i, v, JS_PROP_C_W_E) < 0)
                goto out;
        }
    }

    cap = JS_NewObjectProto(ctx, JS_NULL);
    if (JS_IsException(cap)) goto out;
    {
        JSValue out_l = JS_NewArray(ctx), err_l = JS_NewArray(ctx);
        if (!JS_IsException(out_l)) JS_SetPrototype(ctx, out_l, JS_NULL);
        if (!JS_IsException(err_l)) JS_SetPrototype(ctx, err_l, JS_NULL);
        if (JS_DefinePropertyValueStr(ctx, cap, "out", out_l, JS_PROP_C_W_E) < 0 ||
            JS_DefinePropertyValueStr(ctx, cap, "err", err_l, JS_PROP_C_W_E) < 0 ||
            JS_DefinePropertyValueStr(ctx, cap, "pos", JS_NewInt32(ctx, 0), JS_PROP_C_W_E) < 0)
            goto out;
    }

    uint32_t timeout_ms = HL_TEST_MAIN_TIMEOUT_MS;
    if (!JS_IsUndefined(a1) && !JS_IsNull(a1)) {
        if (!JS_IsObject(a1)) {
            JS_ThrowTypeError(ctx, "test.runMain: opts must be an object");
            goto out;
        }
        JSValue in = JS_GetPropertyStr(ctx, a1, "stdin");
        if (JS_IsException(in)) goto out;
        if (!JS_IsUndefined(in) && !JS_IsNull(in)) {
            HlBufferView view = {0};
            const char *s = NULL;
            int needs_free = 0;
            if (!js_get_buffer(ctx, in, &view, &s, &needs_free)) {
                JS_FreeValue(ctx, in);
                JS_ThrowTypeError(ctx, "test.runMain: opts.stdin must be a string "
                                       "or bytes");
                goto out;
            }
            JSValue ab = JS_NewArrayBufferCopy(ctx, (const uint8_t *)view.data, view.len);
            if (needs_free && s) JS_FreeCString(ctx, s);
            if (JS_IsException(ab) ||
                JS_DefinePropertyValueStr(ctx, cap, "input", ab, JS_PROP_C_W_E) < 0) {
                JS_FreeValue(ctx, in);
                goto out;
            }
        }
        JS_FreeValue(ctx, in);

        int32_t t = 0;
        int got = hl_js_opt_int32(ctx, a1, "timeoutMs", &t);
        if (got < 0) goto out;
        if (got > 0) {
            if (t <= 0) {
                JS_ThrowRangeError(ctx, "test.runMain: opts.timeoutMs must be a "
                                        "positive integer");
                goto out;
            }
            timeout_ms = (uint32_t)t;
        }

        JSValue ev = JS_GetPropertyStr(ctx, a1, "env");
        if (JS_IsException(ev)) goto out;
        if (!JS_IsUndefined(ev) && !JS_IsNull(ev)) {
            if (!JS_IsObject(ev)) {
                JS_FreeValue(ctx, ev);
                JS_ThrowTypeError(ctx, "test.runMain: opts.env must be an object");
                goto out;
            }
            env = JS_NewObjectProto(ctx, JS_NULL);
            JSPropertyEnum *props = NULL;
            uint32_t np = 0;
            if (JS_IsException(env) ||
                JS_GetOwnPropertyNames(ctx, &props, &np, ev,
                                       JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) != 0) {
                JS_FreeValue(ctx, ev);
                goto out;
            }
            int bad = 0;
            for (uint32_t i = 0; !bad && i < np; i++) {
                const char *name = JS_AtomToCString(ctx, props[i].atom);
                if (!name) { bad = 1; break; }
                int allowed = 0;
                const char *const *al = js->base.test_env_allow;
                for (int k = 0; al && al[k]; k++)
                    if (strcmp(al[k], name) == 0) { allowed = 1; break; }
                if (!allowed) {
                    JS_ThrowTypeError(ctx, "test.runMain: env '%s' is not in the "
                                           "manifest's env list", name);
                    JS_FreeCString(ctx, name);
                    bad = 1;
                    break;
                }
                JS_FreeCString(ctx, name);
                JSValue v = JS_GetProperty(ctx, ev, props[i].atom);
                if (JS_IsException(v)) { bad = 1; break; }
                if (!JS_IsString(v)) {
                    JS_FreeValue(ctx, v);
                    JS_ThrowTypeError(ctx, "test.runMain: opts.env values must be "
                                           "strings");
                    bad = 1;
                    break;
                }
                if (JS_DefinePropertyValue(ctx, env, props[i].atom, v, JS_PROP_C_W_E) < 0)
                    bad = 1;
            }
            JS_FreePropertyEnum(ctx, props, np);
            JS_FreeValue(ctx, ev);
            if (bad) goto out;
        }
    }

    {
        /* Never past the case's own deadline (cap/run_watchdog.h). */
        int64_t left = hl_run_deadline_left_ms();
        if (left >= 0 && (uint64_t)left < timeout_ms)
            timeout_ms = left > 0 ? (uint32_t)left : 1;

        /* main runs inside this case, as test.get's request does (audit 10,
         * parity with Lua). */
        int64_t  saved_count    = js->instruction_count;
        uint64_t saved_deadline = hl_run_watch_save(&js->run_watch);
        uint64_t saved_entry_tag = js->entry_tag;
        uint64_t saved_job_tag   = JS_GetJobTag(js->rt);
        int      saved_kind      = js->run_kind;
        KlHttpConn       *saved_conn  = js->active_conn;
        KlHttpRequest    *saved_req   = js->active_req;
        void             *saved_timer = js->active_timer;
        struct HlReqLife *saved_life  = js->active_life;
        void             *saved_last  = js->last_async_cont;
        int hold = hl_db_registry_open_txn(js->base.db_registry) != NULL;
        if (hold) hl_db_registry_guard_hold(1);

        HlJsMainRun r;
        memset(&r, 0, sizeof r);
        r.test       = 1;
        r.args       = args;
        r.env_obj    = env;
        r.cap        = cap;
        r.timeout_ms = timeout_ms;
        r.case_used  = saved_count;
        /* main's runs count on from the case's total and stop at the case's
         * deadline (HlJS.budget_sink; audit 45: each got a fresh budget and
         * main's 10-minute deadline, and a second resume in one tick lost
         * the first one's count). Main's time is accounted that way, so
         * the binding call around it does not measure it again (a CPU loop
         * that passed in the case tripped through test.runMain). */
        int64_t  *prev_sink     = js->budget_sink;
        int64_t   prev_sink_base = js->budget_sink_base;
        uint64_t  prev_sink_dl   = js->budget_sink_deadline;
        js->budget_sink          = &r.used;
        js->budget_sink_base     = saved_count;
        js->budget_sink_deadline = saved_deadline;
        uint64_t mt0 = hl_meter_ticks();
        uint64_t mx0 = hl_meter_excluded;
        int code = 1;
        (void)js_main_run(js, &r, &code);
        hl_js_budget_sink_fold(js);
        js->budget_sink          = prev_sink;   /* a nested call's */
        js->budget_sink_base     = prev_sink_base;
        js->budget_sink_deadline = prev_sink_dl;
        if (hl_meter_exclude_depth == 0) {
            uint64_t el = hl_meter_ticks() - mt0;
            if (hl_meter_excluded - mx0 < el) hl_meter_excluded = mx0 + el;
        }

        if (hold) hl_db_registry_guard_hold(-1);
        js->active_conn     = saved_conn;
        js->active_req      = saved_req;
        js->active_timer    = saved_timer;
        js->active_life     = saved_life;
        js->last_async_cont = saved_last;
        js->run_kind        = saved_kind;
        js->instruction_count = r.used > INT64_MAX - saved_count
                                ? INT64_MAX : saved_count + r.used;
        if (js->max_instructions > 0 &&
            js->instruction_count > js->max_instructions)
            js->budget_tripped = 1;
        if (r.gave_up == 2) js->budget_tripped = 1;
        hl_run_watch_restore(&js->run_watch, saved_deadline);
        hl_js_run_tag_enter(js, saved_entry_tag);
        JS_SetJobTag(js->rt, saved_job_tag);
        if (!js->budget_tripped && hl_run_watch_stopped(&js->run_watch)) {
            js->budget_tripped = 1;
            js->budget_timed_out = 1;
        }
        if (js->budget_tripped) {
            ret = hl_js_budget_throw(ctx);
            goto out;
        }
        if (r.gave_up) {
            ret = JS_ThrowInternalError(ctx, "test.runMain: app.main did not "
                                             "finish within %u ms", timeout_ms);
            goto out;
        }

        JSValue res = JS_NewObject(ctx);
        if (JS_IsException(res)) goto out;
        const char *tail = r.msg[0] ? r.msg : NULL;
        JSValue so = cap_list_string(ctx, cap, "out", NULL, 0);
        JSValue se = JS_IsException(so) ? JS_EXCEPTION
                   : cap_list_string(ctx, cap, "err", tail, 0);
        JSValue sob = JS_IsException(se) ? JS_EXCEPTION
                    : cap_list_string(ctx, cap, "out", NULL, 1);
        JSValue seb = JS_IsException(sob) ? JS_EXCEPTION
                    : cap_list_string(ctx, cap, "err", tail, 1);
        if (JS_IsException(seb)) {
            JS_FreeValue(ctx, so);
            JS_FreeValue(ctx, se);
            JS_FreeValue(ctx, sob);
            JS_FreeValue(ctx, res);
            goto out;
        }
        JS_DefinePropertyValueStr(ctx, res, "code", JS_NewInt32(ctx, code), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, res, "stdout", so, JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, res, "stderr", se, JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, res, "stdoutBytes", sob, JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, res, "stderrBytes", seb, JS_PROP_C_W_E);
        ret = res;
    }

out:
    JS_FreeValue(ctx, args);
    JS_FreeValue(ctx, env);
    JS_FreeValue(ctx, cap);
    return ret;
}

#ifdef HL_ENABLE_HTTP_SERVER
/* Only serve.c calls it, and only with the HTTP server built in: a
 * pure-compute build links neither hl_js_request_done nor its weak stub. */
static void vt_js_request_done(HlRuntime *rt, const KlHttpRequest *req)
{
    hl_js_request_done((HlJS *)rt, req);
}
#endif

/* Teardown step one (HlRuntimeVtable.stop_async): the loop is still alive. */
static void vt_js_stop_async(HlRuntime *rt)
{
    HlJS *js = (HlJS *)rt;
    rt->shutting_down = 1;
    hl_js_sleep_cancel_pending(js);
    hl_async_teardown_run(&rt->async_live, rt->async_ctx);
    /* The Keel server goes next: nothing may reach its loop through the
     * runtime after this (a finalizer's ws.connect, the server stats;
     * audit 16). */
    js->server = NULL;
}

/* --vm-thread: the VM moved to another thread; QuickJS measures its stack
 * limit from the C stack it was last told about. */
static void vt_js_thread_switch(HlRuntime *rt)
{
    HlJS *js = (HlJS *)rt;
    if (js->rt) JS_UpdateStackTop(js->rt);
}

static struct HlRunWatch *vt_js_run_watch(HlRuntime *rt)
{
    return &((HlJS *)rt)->run_watch;
}

/* QuickJS patch 0012: the manifest's input ceilings (rt->input_limits). */
static void vt_js_apply_input_limits(HlRuntime *rt)
{
    HlJS *js = (HlJS *)rt;
    if (!js || !js->rt) return;
    HlInputLimits l = rt->input_limits;
    JS_SetInputLimits(js->rt, l.json_max_depth, l.json_max_keys,
                      l.regexp_max_source, l.normalize_max_input);
}

const HlRuntimeVtable hl_js_vtable = {
    .init                 = vt_js_init,
    .load_app             = vt_js_load_app,
    .wire_routes_server   = vt_js_wire_routes_server,
    .extract_manifest     = vt_js_extract_manifest,
    .manifest_json        = vt_js_manifest_json,
    .enumerate_routes     = vt_js_enumerate_routes,
    .enumerate_middleware = vt_js_enumerate_middleware,
    .test_setup           = vt_js_test_setup,
    .run_test_file        = vt_js_run_test_file,
    .destroy              = vt_js_destroy,
    .name                 = "QuickJS",
    .kind                 = HL_RT_JS,
    .test_file_patterns   = hl_js_test_file_patterns,
    .has_main             = vt_js_has_main,
    .has_server_handlers  = vt_js_has_server_handlers,
    .run_main             = vt_js_run_main,
    .main_interrupt       = vt_js_main_interrupt,
#ifdef HL_ENABLE_HTTP_SERVER
    .request_done         = vt_js_request_done,
#endif
    .stop_async           = vt_js_stop_async,
    .thread_switch        = vt_js_thread_switch,
    .run_watch            = vt_js_run_watch,
    .apply_input_limits   = vt_js_apply_input_limits,
};
