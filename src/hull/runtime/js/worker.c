/*
 * js_worker.c - Per-worker JS VMs for worker.dispatch()
 *
 * Manages TLS-keyed QuickJS VMs on worker threads. Each worker gets a
 * minimal JS VM with capabilities registered via init hooks
 * (e.g. db.* from js/worker_db.c).
 *
 * Zero DB knowledge - capabilities are plugged in via hooks.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* pthread_getattr_np (glibc); before any header. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "hull/runtime/js.h"
#include "internal.h"
#include "hull/shared/async.h"
#include "hull/shared/async_backend.h"
#include "hull/net_backend.h"
#include "hull/utils/alloc.h"
#include "hull/worker_db.h"   /* hl_worker_db_end_job */
#include "hull/cap/db_budget.h"
#include "hull/shared/dispatch_meter.h"   /* the binding dispatcher */

#include <keel/thread_pool.h>
#include <keel/async.h>

#include "quickjs.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "log.h"

/* ── Init hooks ────────────────────────────────────────────────────── */

#define MAX_WORKER_INIT_HOOKS 8

static HlJsWorkerInitFn init_hooks[MAX_WORKER_INIT_HOOKS];
static int              init_hook_count;

void hl_js_worker_register_init(HlJsWorkerInitFn fn)
{
    if (init_hook_count < MAX_WORKER_INIT_HOOKS)
        init_hooks[init_hook_count++] = fn;
}

/* ── Worker JS VM: a runtime per thread, a context per dispatch ─────── */

/* The runtime (atoms, shapes, allocator state) is reused on its thread; the
 * CONTEXT - every global and builtin an app can touch - is created for one
 * dispatch and freed after it. A context reused across dispatches leaked
 * state between unrelated requests: a global, or a patched builtin
 * (Array.prototype.map = ...), left by one was seen by the next. */

typedef struct {
    JSRuntime *rt;
    int64_t    instructions;
    int64_t    max_instructions;   /* 0 = none */
    int        tripped;            /* sticky for the dispatch: see below */
    int        timed_out;          /* the trip was the job's deadline */
    HlRunWatch watch;              /* the job's wall-clock deadline */
    uint64_t   meter_charged;      /* the binding dispatcher's meter */
    HlMeterState meter;            /* mode + CPU reference (hl_meter_settle) */
} HlJsWorkerCtx;

static pthread_key_t  js_worker_key;
static pthread_once_t js_worker_once = PTHREAD_ONCE_INIT;

static void js_worker_destructor(void *ptr)
{
    if (!ptr) return;
    HlJsWorkerCtx *wctx = (HlJsWorkerCtx *)ptr;
    hl_run_watch_disarm(&wctx->watch);   /* before free(wctx) */
    if (wctx->rt) {
        JS_SetWorkHandler(wctx->rt, NULL, NULL);
        JS_FreeRuntime(wctx->rt);
    }
    free(wctx);
}

static void js_worker_key_create(void)
{
    pthread_key_create(&js_worker_key, js_worker_destructor);
}

/* The same instruction budget a request handler gets: without it
 * `while (true) {}` held a pool thread for good, and a few of those starved
 * every db.async / compute.async / smtp job. Sticky like the main runtime's
 * (runtime.c): once over, every poll interrupts until the next dispatch, so
 * an async function or a promise job - which turn the interrupt into a
 * rejection - cannot let the dispatch keep running. */
static int js_worker_interrupt(JSRuntime *rt, void *opaque)
{
    (void)rt;
    HlJsWorkerCtx *wctx = (HlJsWorkerCtx *)opaque;
    if (wctx->tripped)
        return 1;
    if (hl_run_watch_stopped(&wctx->watch)) {   /* the job's deadline */
        wctx->tripped = 1;
        wctx->timed_out = 1;
        return 1;
    }
    wctx->instructions += HL_JS_INTERRUPT_WEIGHT;   /* see internal.h */
    wctx->meter_charged += HL_JS_INTERRUPT_WEIGHT;
    if (wctx->max_instructions > 0 &&
        wctx->instructions > wctx->max_instructions)
        wctx->tripped = 1;
    return wctx->tripped;
}

/* Charge @p units to the dispatch; 1 once it is (stickily) over. */
static int js_worker_charge(HlJsWorkerCtx *wctx, uint64_t units)
{
    if (wctx->tripped)
        return 1;
    if (hl_run_watch_stopped(&wctx->watch)) {   /* the job's deadline */
        wctx->tripped = 1;
        wctx->timed_out = 1;
        return 1;
    }
    wctx->meter_charged += units;
    wctx->instructions = units > (uint64_t)(INT64_MAX - wctx->instructions)
                         ? INT64_MAX : wctx->instructions + (int64_t)units;
    if (wctx->max_instructions > 0 &&
        wctx->instructions > wctx->max_instructions)
        wctx->tripped = 1;
    return wctx->tripped;
}

/* Work done inside one step (QuickJS HULL PATCH 0005; runtime.c). */
static int js_worker_work(JSRuntime *rt, void *opaque, uint64_t units)
{
    (void)rt;
    return js_worker_charge((HlJsWorkerCtx *)opaque, units);
}

#ifdef HL_ENABLE_DB
/* A dispatch's SQL is charged to the dispatch (cap/db_budget.h). */
static int js_worker_db_charge(void *ud, int64_t units)
{
    return js_worker_charge((HlJsWorkerCtx *)ud,
                            units > 0 ? (uint64_t)units : 0);
}
#endif

/* The binding dispatcher in a worker.dispatch VM (runtime.c has the main
 * runtime's twin; QuickJS HULL PATCH 0011). */
static JSValue js_worker_throw_trip(JSContext *ctx, HlJsWorkerCtx *wctx)
{
    JS_ThrowInternalError(ctx, "interrupted (%s)",
                          wctx->timed_out ? HL_RUN_TIME_LIMIT_MSG
                                          : "instruction limit exceeded");
    JS_SetUncatchableException(ctx, 1);
    return JS_EXCEPTION;
}

static int js_worker_call_enter(JSContext *ctx, void *opaque,
                                JSEmbedderCall *call)
{
    HlJsWorkerCtx *wctx = (HlJsWorkerCtx *)opaque;
    if (!wctx->tripped && hl_run_watch_stopped(&wctx->watch)) {
        wctx->tripped = 1;
        wctx->timed_out = 1;
    }
    if (wctx->tripped) {
        js_worker_throw_trip(ctx, wctx);
        return -1;
    }
    call->w[3] = wctx->max_instructions > 0;
    if (call->w[3]) {
        HlMeterMark m;
        call->w[2] = wctx->meter_charged + JS_GetPendingCharge(ctx);
        hl_meter_begin(&m, wctx->meter.mode != 0);
        call->w[0] = m.t0;
        call->w[1] = m.x0;
        call->w[4] = m.c0;
        call->w[5] = (uint64_t)m.cpu;
    }
    return 0;
}

static JSValue js_worker_call_leave(JSContext *ctx, void *opaque,
                                    JSEmbedderCall *call, JSValue ret)
{
    HlJsWorkerCtx *wctx = (HlJsWorkerCtx *)opaque;
    if (!call->w[3] || wctx->tripped)
        return ret;
    int64_t charged = (int64_t)(wctx->meter_charged +
                                JS_GetPendingCharge(ctx) - call->w[2]);
    uint64_t owed = hl_meter_settle(&(HlMeterMark){ .t0 = call->w[0],
            .x0 = call->w[1], .c0 = call->w[4], .cpu = (int)call->w[5] },
        charged, &wctx->meter);
    if (owed == 0 || !js_worker_charge(wctx, owed))
        return ret;
    if (JS_IsException(ret))
        JS_FreeValue(ctx, JS_GetException(ctx));
    else
        JS_FreeValue(ctx, ret);
    return js_worker_throw_trip(ctx, wctx);
}

#ifdef HL_ENABLE_DB
int hl_js_worker_budget_tripped(void)
{
    pthread_once(&js_worker_once, js_worker_key_create);
    HlJsWorkerCtx *wctx = (HlJsWorkerCtx *)pthread_getspecific(js_worker_key);
    return wctx && wctx->tripped;
}
#endif

static HlJsWorkerCtx *get_js_worker_rt(void)
{
    pthread_once(&js_worker_once, js_worker_key_create);

    HlJsWorkerCtx *wctx = (HlJsWorkerCtx *)pthread_getspecific(js_worker_key);
    if (wctx) return wctx;

    wctx = calloc(1, sizeof(HlJsWorkerCtx));
    if (!wctx) return NULL;
    wctx->rt = hl_js_new_runtime_keyed();   /* QuickJS HULL PATCH 0009 */
    if (!wctx->rt) {
        free(wctx);
        return NULL;
    }
    JS_SetInterruptHandler(wctx->rt, js_worker_interrupt, wctx);
    JS_SetWorkHandler(wctx->rt, js_worker_work, wctx);
    /* QuickJS HULL PATCH 0006: the job's deadline (cap/run_watchdog.h). */
    JS_SetStopFlag(wctx->rt, &wctx->watch.stop);
    /* QuickJS HULL PATCH 0011: every binding call is measured. */
    JS_SetEmbedderCallHooks(wctx->rt, js_worker_call_enter,
                            js_worker_call_leave, wctx);
    pthread_setspecific(js_worker_key, wctx);
    return wctx;
}

/* The stack this pool thread has, in bytes, or 0 when unknown. Keel's pool
 * and the poll backend's start their threads with the platform default -
 * 512 KiB plus on macOS, 8 MiB on glibc, 128 KiB on musl. */
/* The calling thread's stack size, or 0 when it cannot be read reliably.
 * Not on cosmo: what pthread_getattr_np reports there for a pool thread left
 * QuickJS too little for a 200-deep recursion once the margin was taken off,
 * so cosmo keeps the app's limit (unclamped, as before). */
static size_t js_worker_thread_stack(void)
{
#if defined(__APPLE__)
    return pthread_get_stacksize_np(pthread_self());
#elif defined(__linux__) && !defined(__COSMOPOLITAN__)
    pthread_attr_t a;
    size_t sz = 0;
    if (pthread_getattr_np(pthread_self(), &a) != 0)
        return 0;
    if (pthread_attr_getstacksize(&a, &sz) != 0)
        sz = 0;
    pthread_attr_destroy(&a);
    return sz;
#else
    return 0;
#endif
}

/* Headroom kept below the thread's stack for the frames already on it (the
 * pool, the dispatch, Hull's bindings) and the work QuickJS does after its
 * check. */
#define JS_WORKER_STACK_MARGIN ((size_t)128 * 1024)

/* The JS stack limit a dispatch on this thread gets: the app's (QuickJS's
 * default when unset), but never more than the thread has. A limit past
 * the thread's stack let recursion run into the guard page: worker.dispatch
 * of a deep recursion killed the process with SIGBUS on macOS (pool
 * threads have ~544 KiB there, the default limit is 1 MiB) instead of
 * throwing a stack-overflow error. */
static size_t js_worker_stack_limit(size_t app_limit)
{
    size_t want = app_limit ? app_limit : (size_t)JS_DEFAULT_STACK_SIZE;
    size_t have = js_worker_thread_stack();
    /* 0 on a host whose thread stack cannot be read (cppcheck analyses with
     * no platform macro, where it is always 0). */
    // cppcheck-suppress knownConditionTrueFalse
    if (have == 0)
        return want;
    size_t usable = have > 2 * JS_WORKER_STACK_MARGIN
                        ? have - JS_WORKER_STACK_MARGIN : have / 2;
    return want < usable ? want : usable;
}

/* A fresh, sandboxed context for one dispatch. */
static JSContext *js_worker_context_new(HlJsWorkerCtx *wctx,
                                        const HlJsWorkerDispatchOp *op)
{
    /* The app's limits; set per dispatch (the runtime outlives any app). */
    /* QuickJS reads a 0 limit literally (every allocation fails). */
    JS_SetMemoryLimit(wctx->rt, op->max_heap_bytes ? op->max_heap_bytes
                                                   : (size_t)-1);
    JS_SetMaxStackSize(wctx->rt, js_worker_stack_limit(op->max_stack_bytes));
    /* The app's input ceilings too (C audit L13): the runtime is shared by
     * every app's dispatches on this thread and kept the defaults. */
    JS_SetInputLimits(wctx->rt, op->input_limits.json_max_depth,
                      op->input_limits.json_max_keys,
                      op->input_limits.regexp_max_source,
                      op->input_limits.normalize_max_input);
    JS_UpdateStackTop(wctx->rt);
    wctx->instructions = 0;
    wctx->tripped = 0;
    wctx->timed_out = 0;
    /* The last job's deadline may have passed while the thread was idle:
     * none over Hull's own setup; the job's is armed at the end. */
    hl_run_watch_disarm(&wctx->watch);
    /* Unlimited while the context is set up: its allocations are charged
     * (QuickJS HULL PATCH 0005), and a small limit tripped in Hull's own
     * setup. The dispatch's limit applies from the end of it. */
    wctx->max_instructions = 0;

    JSContext *ctx = JS_NewContext(wctx->rt);
    if (!ctx) return NULL;

    /* Remove dangerous globals from worker VM */
    JSValue global = JS_GetGlobalObject(ctx);
    JSAtom eval_atom = JS_NewAtom(ctx, "eval");
    JS_DeleteProperty(ctx, global, eval_atom, 0);
    JS_FreeAtom(ctx, eval_atom);
    JSAtom fn_atom = JS_NewAtom(ctx, "Function");
    JS_DeleteProperty(ctx, global, fn_atom, 0);
    JS_FreeAtom(ctx, fn_atom);
    /* JS_NewContext adds WeakRef / FinalizationRegistry; the app runtime
     * never has them (its intrinsics are listed in runtime.c), and a
     * cleanup callback runs whenever a GC happens to find its target -
     * inside whatever code is running then (audit 10). */
    static const char *const gc_observers[] = { "WeakRef",
                                                "FinalizationRegistry" };
    for (size_t i = 0; i < sizeof gc_observers / sizeof gc_observers[0]; i++) {
        JSAtom a = JS_NewAtom(ctx, gc_observers[i]);
        JS_DeleteProperty(ctx, global, a, 0);
        JS_FreeAtom(ctx, a);
    }
    JS_FreeValue(ctx, global);
    if (hl_js_poison_code_constructors(ctx) != 0) {
        log_error("[hull:worker] could not disable the Function constructors");
        JS_FreeContext(ctx);
        return NULL;
    }
    /* The registered hooks install `db`: only for an app that declared it. */
    if (op->with_db) {
        for (int i = 0; i < init_hook_count; i++) {
            if (init_hooks[i](ctx) != 0) {
                log_error("[hull:worker] JS init hook %d failed", i);
                JS_FreeContext(ctx);
                return NULL;
            }
        }
    }
    /* Freeze the intrinsics here too: a worker.dispatch VM runs app
     * functions, so it gets the same wall as the main runtime (audit 18).
     * After the hooks, so the `db` global they install is locked and
     * frozen with the rest. */
    if (hl_js_harden_intrinsics(ctx) != 0) {
        log_error("[hull:worker] could not harden the intrinsics");
        JS_FreeContext(ctx);
        return NULL;
    }
    wctx->instructions = 0;
    wctx->max_instructions = op->max_instructions;
    hl_meter_arm(&wctx->meter);   /* the binding meter's CPU reference */
    /* A job is a run like a request's: the same wall-clock default. */
    hl_run_watch_arm(&wctx->watch, hl_run_watchdog_limit_ms(HL_RUN_ENTRY));
    return ctx;
}

/* ── KV helpers: JS object ↔ HlKV array ──────────────────────────── */

/* The ctx object a dispatch job receives. Each key is DEFINED as an own data
 * property: assigned, a key naming an inherited property of the frozen
 * Object.prototype (`__defineGetter__`, `__lookupSetter__`, ...) threw and
 * left the exception pending into JS_Call, and `__proto__` set the object's
 * prototype instead of adding the key (audit 20). A value or key that cannot
 * be made fails the job: it was dropped silently, the function running with
 * part of its ctx missing (audit 26). Returns 0, or -1 with the exception
 * pending. */
static int push_kv_object(JSContext *ctx, JSValue obj,
                           const HlKV *kvs, int count)
{
    for (int i = 0; i < count; i++) {
        JSValue v;
        switch (kvs[i].value.type) {
        case HL_TYPE_INT:    v = JS_NewInt64(ctx, kvs[i].value.i); break;
        case HL_TYPE_DOUBLE: v = JS_NewFloat64(ctx, kvs[i].value.d); break;
        case HL_TYPE_TEXT:
            v = JS_NewStringLen(ctx, kvs[i].value.s, kvs[i].value.len);
            break;
        case HL_TYPE_BOOL:   v = JS_NewBool(ctx, kvs[i].value.b); break;
        case HL_TYPE_NIL:
        default:             v = JS_NULL; break;
        }
        if (JS_IsException(v)) return -1;
        if (JS_DefinePropertyValueStr(ctx, obj, kvs[i].key, v,
                                      JS_PROP_C_W_E) < 0)
            return -1;
    }
    return 0;
}

/* Take @p n bytes of the result copy from the VM's in-flight results:
 * 0, or -2 when that would pass its heap limit. Every copy is at least a
 * byte, so @p n of 0 is a length + 1 that wrapped: refused too. */
static int capture_take(HlJsWorkerDispatchOp *op, size_t n)
{
    if (n == 0) return -2;
    return hl_offheap_shared_take(&op->result_hold, n) == 0 ? 0 : -2;
}

/* Capture a JS value into the dispatch op result fields.
 * Returns 0 on success, -1 out of memory, -2 too large (capture_take). */
static int capture_result(JSContext *ctx, JSValue val,
                          HlJsWorkerDispatchOp *op)
{
    if (JS_IsNull(val) || JS_IsUndefined(val)) {
        op->result_kind = 0;
        return 0;
    }
    if (JS_IsBool(val)) {
        op->result_kind = 1;
        op->result_bool = JS_ToBool(ctx, val);
        return 0;
    }
    if (JS_IsNumber(val)) {
        double d;
        JS_ToFloat64(ctx, &d, val);
        /* Check if it's an integer */
        if (d >= -9007199254740992.0 && d <= 9007199254740992.0 &&  /* range first: casting NaN / out-of-range is UB */
            d == (double)(int64_t)d) {
            op->result_kind = 2;
            op->result_int = (int64_t)d;
        } else {
            op->result_kind = 3;
            op->result_double = d;
        }
        return 0;
    }
    if (JS_IsString(val)) {
        op->result_kind = 4;
        size_t len;
        const char *s = JS_ToCStringLen(ctx, &len, val);
        if (!s) return -1;
        if (capture_take(op, len + 1) != 0) {
            JS_FreeCString(ctx, s);
            return -2;
        }
        op->result_str = malloc(len + 1);
        if (!op->result_str) {
            JS_FreeCString(ctx, s);
            return -1;
        }
        memcpy(op->result_str, s, len);
        op->result_str[len] = '\0';
        op->result_str_len = len;
        JS_FreeCString(ctx, s);
        return 0;
    }
    if (JS_IsObject(val)) {
        op->result_kind = 5;

        /* Enumerate own string properties. A getter that throws, or a key
         * or string that will not convert, fails the capture with the
         * exception pending: it was stored as null and the dispatch
         * reported success (audit 24). */
        JSPropertyEnum *tab = NULL;
        uint32_t tab_len = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &tab_len, val,
                                    JS_GPN_STRING_MASK |
                                    JS_GPN_ENUM_ONLY) < 0)
            return -1;

        if (tab_len == 0) {
            js_free(ctx, tab);
            op->result_kvs = NULL;
            op->result_count = 0;
            return 0;
        }

        if (capture_take(op, (size_t)tab_len * sizeof(HlKV)) != 0) {
            for (uint32_t i = 0; i < tab_len; i++)
                JS_FreeAtom(ctx, tab[i].atom);
            js_free(ctx, tab);
            return -2;
        }
        op->result_kvs = calloc(tab_len, sizeof(HlKV));
        if (!op->result_kvs) {
            for (uint32_t i = 0; i < tab_len; i++)
                JS_FreeAtom(ctx, tab[i].atom);
            js_free(ctx, tab);
            return -1;
        }
        op->result_count = 0;

        /* On failure, op_free releases everything already in result_kvs
         * (result_count counts every owned key). */
        int rc = 0;
        for (uint32_t i = 0; i < tab_len; i++) {
            const char *key = JS_AtomToCString(ctx, tab[i].atom);
            if (!key) { rc = -1; break; }

            int idx = op->result_count;
            int big = capture_take(op, strlen(key) + 1);
            op->result_kvs[idx].key = big ? NULL : strdup(key);
            JS_FreeCString(ctx, key);
            if (!op->result_kvs[idx].key) { rc = big ? -2 : -1; break; }
            HlValue *v = &op->result_kvs[idx].value;
            v->type = HL_TYPE_NIL;
            op->result_count++;

            JSValue pval = JS_GetProperty(ctx, val, tab[i].atom);
            if (JS_IsException(pval)) { rc = -1; break; }

            if (JS_IsBool(pval)) {
                v->type = HL_TYPE_BOOL;
                v->b = JS_ToBool(ctx, pval);
            } else if (JS_IsNumber(pval)) {
                double dv;
                JS_ToFloat64(ctx, &dv, pval);
                if (dv >= -9007199254740992.0 && dv <= 9007199254740992.0 &&  /* range first: casting NaN / out-of-range is UB */
                    dv == (double)(int64_t)dv) {
                    v->type = HL_TYPE_INT;
                    v->i = (int64_t)dv;
                } else {
                    v->type = HL_TYPE_DOUBLE;
                    v->d = dv;
                }
            } else if (JS_IsString(pval)) {
                size_t slen;
                const char *sv = JS_ToCStringLen(ctx, &slen, pval);
                if (sv) big = capture_take(op, slen + 1);
                char *buf = (sv && !big) ? malloc(slen + 1) : NULL;
                if (!buf) {
                    if (sv) JS_FreeCString(ctx, sv);
                    JS_FreeValue(ctx, pval);
                    rc = (sv && big) ? -2 : -1;
                    break;
                }
                memcpy(buf, sv, slen);
                buf[slen] = '\0';
                v->type = HL_TYPE_TEXT;
                v->s = buf;
                v->len = slen;
                JS_FreeCString(ctx, sv);
            }
            JS_FreeValue(ctx, pval);
        }
        for (uint32_t j = 0; j < tab_len; j++)
            JS_FreeAtom(ctx, tab[j].atom);
        js_free(ctx, tab);
        return rc;
    }

    /* Unsupported type → nil */
    op->result_kind = 0;
    return 0;
}

/* ── KlWorkItem callbacks ──────────────────────────────────────────── */

static void js_dispatch_run(HlJsWorkerCtx *wctx, JSContext *ctx,
                            HlJsWorkerDispatchOp *op);

/* Run the dispatch's pending promise jobs until none is left. Bounded by
 * the budget: every job runs JS, and once the budget trips every job fails
 * at its first call (QuickJS HULL PATCH 0003) without settling anything
 * that would queue more - which is also how leftovers are discarded. */
static void js_worker_drain(JSRuntime *rt)
{
    JSContext *ctx1;
    for (;;) {
        int ret = JS_ExecutePendingJob(rt, &ctx1);
        if (ret == 0) break;
        if (ret < 0 && ctx1)
            JS_FreeValue(ctx1, JS_GetException(ctx1));
    }
}

static void js_dispatch_work_fn(void *ud)
{
    HlJsWorkerDispatchOp *op = (HlJsWorkerDispatchOp *)ud;

    HlJsWorkerCtx *wctx = get_js_worker_rt();
    JSContext *ctx = wctx ? js_worker_context_new(wctx, op) : NULL;
    if (!ctx) {
        op->error = 1;
        snprintf(op->error_msg, sizeof(op->error_msg),
                 "failed to create worker JS VM");
        return;
    }
#ifdef HL_ENABLE_DB
    /* Scoped to the dispatch: the thread's db.async ops are not its. */
    HlDbBudgetBinding budget = hl_db_budget_swap(js_worker_db_charge, wctx);
#endif
    js_dispatch_run(wctx, ctx, op);
    hl_run_watch_disarm(&wctx->watch);   /* the job's run is over */
    /* The runtime outlives the context, and so did a job left in its queue
     * (`Promise.resolve().then(...)` the function did not wait for): it held
     * the freed context alive through its function's realm, so every such
     * dispatch leaked a whole context against the heap limit until the pool
     * thread failed every dispatch with out-of-memory. Discard them - as
     * over budget, so none runs app code - before the context goes. */
    wctx->tripped = 1;
    js_worker_drain(wctx->rt);
    JS_FreeValue(ctx, JS_GetException(ctx));
    JS_FreeContext(ctx);
    JS_RunGC(wctx->rt);   /* cycles the dispatch left behind */
#ifdef HL_ENABLE_DB
    hl_db_budget_restore(budget);
    if (op->with_db &&
        hl_worker_db_end_job(op->error ? NULL : op->error_msg,
                             sizeof(op->error_msg)))
        op->error = 1;
#endif
}

/* Message for a failed dispatch: the error's text, or the limit. A tripped
 * run cannot run a toString. */
static void js_dispatch_fail(HlJsWorkerCtx *wctx, JSContext *ctx,
                             HlJsWorkerDispatchOp *op, JSValueConst err)
{
    op->error = 1;
    if (wctx->tripped) {
        snprintf(op->error_msg, sizeof(op->error_msg),
                 "dispatch: interrupted (%s)",
                 wctx->timed_out ? HL_RUN_TIME_LIMIT_MSG
                                 : "instruction limit exceeded");
        return;
    }
    const char *msg = JS_ToCString(ctx, err);
    snprintf(op->error_msg, sizeof(op->error_msg),
             "dispatch: %s", msg ? msg : "(unknown)");
    if (msg) JS_FreeCString(ctx, msg);
    else JS_FreeValue(ctx, JS_GetException(ctx));
}

static void js_dispatch_run(HlJsWorkerCtx *wctx, JSContext *ctx,
                            HlJsWorkerDispatchOp *op)
{
    /* Compile function source text: wrap in parens to get an expression.
     * Source comes from fn.toString(), e.g. "(ctx) => { ... }" or
     * "function(ctx) { ... }".  Evaluating "(<source>)" yields the function
     * value with free variables resolved against the worker VM's globals
     * (where db.*, json.* etc. are set by init hooks). */
    size_t wrap_len = 1 + op->fn_source_len + 1 + 1;  /* '(' + src + ')' + NUL */
    char *wrap = malloc(wrap_len);
    if (!wrap) {
        op->error = 1;
        snprintf(op->error_msg, sizeof(op->error_msg), "out of memory");
        return;
    }
    wrap[0] = '(';
    memcpy(wrap + 1, op->fn_source, op->fn_source_len);
    wrap[1 + op->fn_source_len] = ')';
    wrap[1 + op->fn_source_len + 1] = '\0';

    JSValue eval_fn = JS_Eval(ctx, wrap, wrap_len - 1,
                               "<worker:dispatch>", JS_EVAL_TYPE_GLOBAL);
    free(wrap);

    if (JS_IsException(eval_fn)) {
        op->error = 1;
        JSValue exc = JS_GetException(ctx);
        const char *msg = JS_ToCString(ctx, exc);
        snprintf(op->error_msg, sizeof(op->error_msg),
                 "eval: %s", msg ? msg : "(unknown)");
        if (msg) JS_FreeCString(ctx, msg);
        JS_FreeValue(ctx, exc);
        return;
    }

    /* Reconstruct ctx object from HlKV array */
    JSValue ctx_obj = JS_NewObject(ctx);
    if (JS_IsException(ctx_obj) ||
        (op->ctx_kvs && op->ctx_count > 0 &&
         push_kv_object(ctx, ctx_obj, op->ctx_kvs, op->ctx_count) != 0)) {
        JS_FreeValue(ctx, ctx_obj);
        JS_FreeValue(ctx, eval_fn);
        JSValue exc = JS_GetException(ctx);
        js_dispatch_fail(wctx, ctx, op, exc);
        JS_FreeValue(ctx, exc);
        return;
    }

    /* Call fn(ctx) */
    JSValue result = JS_Call(ctx, eval_fn, JS_UNDEFINED, 1, &ctx_obj);
    JS_FreeValue(ctx, ctx_obj);
    JS_FreeValue(ctx, eval_fn);

    if (JS_IsException(result)) {
        JSValue exc = JS_GetException(ctx);
        js_dispatch_fail(wctx, ctx, op, exc);
        JS_FreeValue(ctx, exc);
        return;
    }

    /* Run the function's own promise jobs: an async function's body past
     * its first await, a .then it chained. Its result is the settled value
     * of the promise it returned - which used to come back as a Promise
     * object (captured as {}), its jobs never run. */
    js_worker_drain(wctx->rt);
    if (wctx->tripped) {
        JS_FreeValue(ctx, result);
        js_dispatch_fail(wctx, ctx, op, JS_UNDEFINED);
        return;
    }
    JSPromiseStateEnum st = JS_PromiseState(ctx, result);
    if (st == JS_PROMISE_REJECTED) {
        JSValue reason = JS_PromiseResult(ctx, result);
        js_dispatch_fail(wctx, ctx, op, reason);
        JS_FreeValue(ctx, reason);
        JS_FreeValue(ctx, result);
        return;
    }
    if (st == JS_PROMISE_PENDING) {
        /* Nothing in a worker VM can settle it later: no event loop, no
         * Hull async ops. */
        JS_FreeValue(ctx, result);
        op->error = 1;
        snprintf(op->error_msg, sizeof(op->error_msg),
                 "dispatch: the function's promise never settled (a worker "
                 "has no event loop to await anything on)");
        return;
    }
    if (st == JS_PROMISE_FULFILLED) {
        JSValue v = JS_PromiseResult(ctx, result);
        JS_FreeValue(ctx, result);
        result = v;
    }

    /* Capture the return value. Its getters run app code: one that went
     * over the budget left a partly captured result (the rest read as
     * null), which used to be reported as success (L4); one that threw
     * fails the dispatch with its error (audit 24). */
    int crc = capture_result(ctx, result, op);
    if (crc != 0 && !wctx->tripped) {
        if (crc == -1 && JS_HasException(ctx)) {
            JSValue exc = JS_GetException(ctx);
            js_dispatch_fail(wctx, ctx, op, exc);
            JS_FreeValue(ctx, exc);
        } else {
            op->error = 1;
            snprintf(op->error_msg, sizeof(op->error_msg), "%s", crc == -2
                     ? "dispatch: result too large (the VM's in-flight async "
                       "results would exceed its heap limit)"
                     : "out of memory");
        }
    }
    if (wctx->tripped) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        js_dispatch_fail(wctx, ctx, op, JS_UNDEFINED);
    }
    JS_FreeValue(ctx, result);
}

static void js_dispatch_done_fn(void *ud)
{
    HlJsWorkerDispatchOp *op = (HlJsWorkerDispatchOp *)ud;
    if (op->cancelled) {
        HlAsyncCtx *ctx = op->async_ctx;
        hl_js_worker_dispatch_op_free(op);
        free(op);
        if (ctx) hl_async_ctx_free(ctx);
        return;
    }
    HlAsyncCtx *ctx = op->async_ctx;
    if (ctx->detached)
        hl_async_ctx_resume_detached(ctx);
    else
        hl_net_op_complete(ctx->net_ctx, (HlSuspendOp *)&ctx->op);
}

static void js_dispatch_cancel_fn(void *ud)
{
    /* Never ran: release the continuation (an attached op through the
     * server first) before the ctx goes (audit 14 G1). */
    HlJsWorkerDispatchOp *op = (HlJsWorkerDispatchOp *)ud;
    hl_async_ctx_drop_unrun(op->async_ctx);
    hl_js_worker_dispatch_op_free(op);
    free(op);
}

/* ── Public API ────────────────────────────────────────────────────── */

int hl_js_worker_dispatch_submit(HlAsyncBackendPool *pool,
                                   HlJsWorkerDispatchOp *op)
{
    if (!pool || !op) return -1;
    const HlAsyncBackend *be = hl_async_backend();
    return be->pool_submit(pool, js_dispatch_work_fn, js_dispatch_done_fn,
                           js_dispatch_cancel_fn, op);
}

void hl_js_worker_dispatch_op_free(HlJsWorkerDispatchOp *op)
{
    if (!op) return;
    free(op->fn_source);
    hl_kv_free(op->ctx_kvs, op->ctx_count);
    op->ctx_kvs = NULL;
    free(op->result_str);
    hl_kv_free(op->result_kvs, op->result_count);
    op->result_kvs = NULL;
    hl_offheap_shared_drop(&op->result_hold);
    hl_offheap_drop(&op->copy_hold);
}

void hl_js_worker_dispatch_op_free_all(void *ptr)
{
    HlJsWorkerDispatchOp *op = (HlJsWorkerDispatchOp *)ptr;
    hl_js_worker_dispatch_op_free(op);
    free(op);
}

void hl_js_worker_dispatch_cancel(KlAsyncOp *kl_op, void *user_data)
{
    (void)kl_op;
    HlAsyncCtx *ctx = (HlAsyncCtx *)user_data;
    HlJsWorkerDispatchOp *op = (HlJsWorkerDispatchOp *)ctx->driver;

    op->cancelled = 1;
    if (ctx->cont) {
        ctx->cont->cancel(ctx->cont);
        ctx->cont->destroy(ctx->cont);
        ctx->cont = NULL;
    }
}
