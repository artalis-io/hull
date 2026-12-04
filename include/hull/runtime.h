/**
 * @file runtime.h
 * @brief Pluggable runtime vtable.
 *
 * Defines #HlRuntime (shared base) and #HlRuntimeVtable so main.c can
 * drive Lua or QuickJS through a single polymorphic interface. Each
 * concrete runtime (`HlLua`, `HlJS`) keeps `HlRuntime` as its first
 * member so the base pointer can be cast back to the concrete type.
 *
 * @par Lifecycle:
 *   1. The factory registry (`runtime/factory.h`) selects a runtime
 *      based on the entry-point file extension (`.lua` / `.js`).
 *   2. The factory's `create()` returns a heap-allocated runtime with
 *      `HlRuntime::vt` pointing at the appropriate vtable.
 *   3. The runtime loads the app, extracts the manifest, wires routes
 *      onto Keel's router via the vtable hooks, and serves.
 *   4. `vt->destroy()` tears down all module state and frees the
 *      runtime.
 *
 * Stability: Tier 3 (internal API; will evolve with the runtime split).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_RUNTIME_H
#define HL_RUNTIME_H

#include "hull/shared/due.h"
#include <stddef.h>
#include <stdint.h>  /* uint32_t / int64_t / uint64_t in wasm_config */

#include "hull/limits/core.h"  /* HL_MODULE_BITSET_WORDS / other limits */
#include "hull/manifest.h"     /* HL_MANIFEST_MAX_MODULES (import tracker) */

/* Forward declarations */
typedef struct HlAllocator HlAllocator;
typedef struct HlAsyncBackendCtx  HlAsyncBackendCtx;
typedef struct HlAsyncBackendPool HlAsyncBackendPool;
typedef struct HlNetBackendCtx    HlNetBackendCtx;
typedef struct HlTestCaseResult HlTestCaseResult;
typedef struct KlHttpRouter KlHttpRouter;
typedef struct HlFsConfig HlFsConfig;
typedef struct HlEnvConfig HlEnvConfig;
typedef struct HlClientTls HlClientTls;
typedef struct HlHttpConfig HlHttpConfig;
typedef struct HlSmtpConfig HlSmtpConfig;
typedef struct HlSmtpServerCtx HlSmtpServerCtx;
typedef struct HlManifest HlManifest;
typedef struct HlResolvedModuleSet HlResolvedModuleSet;
typedef struct HlVfs HlVfs;
typedef struct HlWasmCache HlWasmCache;
typedef struct HlGpuCtx HlGpuCtx;
typedef struct HlDbHandle HlDbHandle;
typedef struct HlDbRegistry HlDbRegistry;
typedef struct HlWsRegistry HlWsRegistry;
typedef struct KlHttpServer KlHttpServer;
typedef struct KlHttpRequest KlHttpRequest;
typedef struct HlRuntime HlRuntime;

/*
 * Route enumeration callback. Invoked once per registered route handler.
 * `method` is the HTTP method ("GET", "POST", ...) or "*" for any.
 * `pattern` is the path pattern (e.g. "/users/:id").
 */
typedef void (*HlRouteCb)(void *user, const char *method, const char *pattern);

/*
 * Middleware enumeration callback. Invoked once per registered middleware.
 * `phase` is "pre" or "post" (pre-body vs post-body).
 */
typedef void (*HlMiddlewareCb)(void *user,
                               const char *method, const char *pattern,
                               const char *phase);

/*
 * Runtime discriminator, carried in the vtable. Lets consumers branch on the
 * concrete runtime (rt->vt->kind == HL_RT_LUA) WITHOUT taking the address of a
 * concrete runtime symbol (&hl_lua_vtable), so base-lib code links cleanly
 * against a build that composes only one runtime. See docs/runtime_feature_phase1.md.
 */
typedef enum {
    HL_RT_LUA = 1,
    HL_RT_JS  = 2,
} HlRuntimeKind;

typedef struct HlRuntimeVtable {
    int   (*init)(HlRuntime *rt, const void *config);
    int   (*load_app)(HlRuntime *rt, const char *filename);
    int   (*wire_routes_server)(HlRuntime *rt, KlHttpServer *server,
                                void *(*alloc_fn)(size_t));
    /* 0: extracted; -1: none declared; -2: the extraction failed (out of
     * memory part-way - logged, `out` zeroed), which a runner refuses to
     * start on. */
    int   (*extract_manifest)(HlRuntime *rt, HlManifest *out);

    /* The declared manifest as JSON (malloc'd into *out, NULL when none is
     * declared), encoded as the build encodes it - for --verify-sig's
     * run-time policy check. 0 / -1. */
    int   (*manifest_json)(HlRuntime *rt, char **out, size_t *out_len);

    /* Walk every registered route + middleware. Either callback may be
     * NULL to skip that category. Used by agent_lib::routes for
     * introspection - folds parallel Lua/JS code paths into one. */
    void  (*enumerate_routes)(HlRuntime *rt, HlRouteCb cb, void *user);
    void  (*enumerate_middleware)(HlRuntime *rt, HlMiddlewareCb cb, void *user);

    /* Wire app routes + register the `test` global onto the router.
     * Called once per runtime by the shared test runner before any
     * test files load. Returns 0 on success, -1 if no app routes
     * were registered (caller should report "no routes"). */
    int   (*test_setup)(HlRuntime *rt, KlHttpRouter *router);

    /* Run a single test file end-to-end:
     *   1. clear test cases left over from a previous file
     *   2. load + execute file_path (registers test cases via test(name,fn))
     *   3. run all registered test cases, filling results[] up to max_results
     *
     * On success: returns 0, fills *file_total/passed/failed and results[].
     * On load error: returns -1, sets *load_err to a static string.
     * Used by the shared test runner (src/hull/test_runner.c). */
    int   (*run_test_file)(HlRuntime *rt, const char *file_path,
                           HlTestCaseResult *results, int max_results,
                           int *file_total, int *file_passed, int *file_failed,
                           const char **load_err);

    void  (*destroy)(HlRuntime *rt);
    const char *name;

    /* Runtime discriminator (HL_RT_LUA / HL_RT_JS). Consumers branch on this
     * instead of `rt->vt == &hl_<rt>_vtable` so no base TU references a concrete
     * runtime symbol (the precondition for a runtime-slim link). */
    HlRuntimeKind kind;

    /* Glob patterns for test files in this runtime, NULL-terminated
     * ({ "test_*.lua", NULL }; JS adds the TypeScript names). Used by the
     * shared test runner - avoids switching on rt->vt->name to pick the
     * file pattern. */
    const char *const *test_file_patterns;

    /* Returns 1 if the loaded app registered app.main(fn), 0 otherwise.
     * Returns 0 if the runtime hasn't been told to look (no app loaded).
     * Used by serve.c to decide whether to invoke the startup hook. */
    int   (*has_main)(HlRuntime *rt);

    /* Returns 1 if the app registered any route, middleware, timer,
     * WebSocket endpoint, or SSE endpoint. Used by serve.c to decide
     * whether to enter the server loop after app.main returns (or as
     * the primary dispatch when there's no main). 0 means "nothing
     * for the server loop to do - just exit when main completes." */
    int   (*has_server_handlers)(HlRuntime *rt);

    /* Run the registered app.main(fn) and return its exit code via
     * `exit_code_out` (clamped to 0..255).
     *
     *   server          : Keel server whose event loop drives async ops
     *                     inside main (compute.async, gpu.async, http.fetch,
     *                     hull.sleep). May be NULL only if the runtime can
     *                     guarantee main is purely synchronous; otherwise
     *                     async ops will fail with "requires an active
     *                     server".
     *   argv/argc       : positional args passed to main as `ctx.args`
     *   env_allowlist   : NULL-terminated array of env-var names allowed
     *                     by the manifest; only these populate `ctx.env`.
     *                     NULL or empty → `ctx.env` is an empty table.
     *
     * Returns 0 on success, -1 if main was not registered, or if the
     * function threw / failed to coerce a return value. On failure,
     * exit_code_out is set to 1. */
    int   (*run_main)(HlRuntime *rt, KlHttpServer *server,
                      int argc, char **argv,
                      const char *const *env_allowlist,
                      int *exit_code_out);

    /* A request's response has been sent (Keel's per-response access-log
     * hook, wired by serve.c), whether or not it reached a handler: a 404 /
     * 405 Keel answered itself, a middleware short-circuit, a handler's
     * response. Drops whatever the runtime still keeps for @p req (a
     * middleware's req.ctx). Called on the event-loop thread, outside any
     * script run; must not raise. NULL = nothing kept. */
    void  (*request_done)(HlRuntime *rt, const KlHttpRequest *req);

    /* Teardown, step one (audit 14 G1 / audit 15): called by every entry
     * point that owns an event loop, after the thread pool is freed and
     * BEFORE the loop, the Keel server and the runtime go. Sets
     * rt->shutting_down and stops everything the runtime still has pending
     * on the loop outside a request - detached ops (http.fetch, hull.sleep,
     * tui.poll, task / ssh parks started from a timer, a WebSocket callback
     * or app.main) and WebSocket clients - releasing their continuations
     * while the runtime is alive. Runs no app code. Idempotent. */
    void  (*stop_async)(HlRuntime *rt);

    /* --vm-thread (cap/vm_thread.h): the VM is about to run on a thread other
     * than the one it last ran on. QuickJS re-reads its C stack bounds
     * (JS_UpdateStackTop); NULL = nothing to do (Lua). Runs no app code. */
    void  (*thread_switch)(HlRuntime *rt);
    /* app.main observed SIGINT / SIGTERM (shared/main_signal.h): deliver
     * @p sig to the app as a run of its own - JS: ctx.signal's onabort and
     * promise; Lua: the ctx.on_interrupt callback - with the budget, the
     * deadline and the stale-transaction guard every entry gets. Returns 1
     * when the app had registered for it (an onabort, a read of
     * ctx.signal.promise, an on_interrupt callback, or a ctx.interrupted()
     * poll), so main is given the grace to finish; 0 when it had not, so the
     * runner ends the process at once. Called on the loop thread, inside the
     * main window only. NULL = no delivery (the runner ends at once). */
    int   (*main_interrupt)(HlRuntime *rt, int sig);

    /* The VM's run watch (cap/run_watchdog.h): --vm-thread measures a run
     * against its deadline. NULL = the runtime has none (then the VM thread
     * is not used). */
    struct HlRunWatch *(*run_watch)(HlRuntime *rt);
    /* rt->input_limits changed (hl_runtime_apply_input_limits): push them
     * into the engine. NULL = the runtime reads rt->input_limits itself. */
    void  (*apply_input_limits)(HlRuntime *rt);
} HlRuntimeVtable;

typedef struct HlVmThread HlVmThread;

struct HlRuntime {
    /* ── Capability policy: the leading HL_POLICY_SPAN bytes ──────────
     * Everything the cap layer consults to decide what the app may do.
     * A factory allocates the runtime page-aligned, and the last step of
     * wiring seals this span read-only (hl_policy_seal_runtime), so these
     * ROOT pointers to sealed policy cannot be repointed either. Written
     * only while wiring; the rest of the struct stays writable. */
    union {
        struct {
            HlFsConfig   *fs_cfg;
            /* kv.open(dsn) allowlist policy (manifest kv.dynamic). Borrowed pointer into
             * the sealed manifest; NULL means no policy (kv.open fails closed). */
            const HlManifestKvDynamic *kv_policy;
            /* ssh.connect allowlist policy (manifest ssh). Borrowed pointer into the
             * sealed manifest; NULL means no policy, and the check fails closed. This
             * is the ONLY grant of outbound stream authority, and it is granted to the
             * SSH stdlib rather than to the app - see cap/ssh_policy.h. */
            const HlManifestSsh *ssh_policy;
            HlEnvConfig  *env_cfg;
            /* The host's resolved OUTBOUND TLS trust, borrowed. NULL when this build
             * or this invocation has none (TLS not composed, no CA bundle found).
             *
             * ONE anchor for every outbound connection Hull makes, so --ca-bundle,
             * --no-ca-bundle and the system/embedded ladder mean the same thing to
             * http.fetch and to an SSH tunnel alike. Consumers must read NULL as
             * "this cannot do TLS" and refuse - never as "go plaintext". Wrapped in
             * a named struct rather than held as a KlTlsConfig* because KlTlsConfig
             * is an anonymous typedef, and this header forward-declares its Keel
             * types instead of including Keel (see KlHttpRouter above). */
            const HlClientTls *client_tls;
            HlHttpConfig *http_cfg;
            HlSmtpConfig *smtp_cfg;
            const char   *csp_policy;  /* CSP header value for HTML responses (NULL = none) */
            /* Frozen module set: which first-party stdlib modules the app may
             * import. Borrowed pointer; lifetime exceeds the runtime. NULL means
             * no gating (legacy entry points: test runner, agent, mcp). When
             * non-NULL, gating fires for any registry-known name not in the set. */
            const HlResolvedModuleSet *module_set;
            /* The manifest's `exec` section, encoded and validated
             * (cap/exec.h). Borrowed: the sealed manifest's copy (serve.c)
             * or the app context's (app_context.c). NULL = no commands. */
            const uint8_t *exec_policy;
            size_t         exec_policy_len;
            /* The manifest's net.unix_socket.paths, resolved (cap/unix_sock.h): the
             * sockets unixSocket.exchange may dial. NULL = none. Sealed with the
             * cap configs (hl_policy_seal_cap_configs). */
            const struct HlUnixSockSet *unix_sockets;
            HlGpuCtx *gpu_ctx;                /* GPU compute context; NULL when no backend
                                                * (base build without a composed gpu feature) */
#ifdef HL_ENABLE_WASM
            HlWasmCache *wasm_cache;           /* WAMR compute module cache (NULL if disabled) */
            struct {
                uint32_t heap_size;   /* ceiling: 0 = use compile-time default */
                uint32_t stack_size;
                int64_t  gas;
                uint32_t timeout_ms;  /* wall-clock ceiling: 0 = default */
                uint64_t max_input;
                uint64_t max_output;
            } wasm_config;                     /* three-tier resolved limits (CLI > manifest > defaults) */
#endif
        };
        unsigned char policy_span[65536];   /* == HL_POLICY_SPAN */
    };
    int policy_page_owned;   /* allocated by a factory: page-aligned */
    int policy_sealed;       /* the span is read-only now */

    const HlRuntimeVtable *vt;
    HlDbRegistry *db_registry;    /* owns all DB connections, incl. "default".
                                   * Resolve the default via
                                   * hl_db_registry_default(); there is no
                                   * separate default-handle field. NULL under
                                   * --no-db / pure-compute builds. */
    HlAllocator  *alloc;
    HlSmtpServerCtx *smtp_async;  /* model-2 async SMTP ctx (admission+registry+trust) */
    const HlVfs  *app_vfs;       /* app entries (embedded + dev fallback) */
    const HlVfs  *platform_vfs;  /* stdlib entries (always embedded) */
    /* Pre-manifest import tracker. Top-level Lua require() / JS import
     * statements run before module_set is wired (the manifest hasn't
     * been extracted yet, so the resolver hasn't run). To prevent
     * silent-bypass, the gate records every registry-known canonical
     * name it lets through during that window into this fixed-size
     * array. After the resolver runs in serve.c, the validator walks
     * the array and rejects any name that the resolved set doesn't
     * cover. See hl_import_tracker_record / _validate in
     * module_resolver.c.
     *
     * Capacity is the registry's (names are registry names, recorded
     * once each), so it cannot fill. It was HL_MANIFEST_MAX_MODULES (32):
     * an app's 33rd distinct top-level import went unrecorded, and an
     * undeclared module imported then was never checked. Overflow, should
     * the bound ever be wrong, fails validation rather than passing. */
    int import_tracker_count;
    int import_tracker_overflow;
    const char *import_tracker_names[HL_MODULE_BITSET_WORDS * 64];
    HlAsyncBackendPool *thread_pool; /* worker pool for async work (NULL if not created) */
    /* HlAsyncBackend context - the event loop primitives layer. In
     * server-mode builds this is a wrap around the KlHttpServer's
     * embedded event ctx; in CLI-mode builds it's an independent
     * loop created via backend->init(). Consumers use the vtable
     * (hl_async_backend()->timer_add(rt->async_ctx, ...)) instead
     * of touching KlHttpServer / KlEventCtx directly. NULL means async
     * primitives are unavailable on this runtime (rare). */
    HlAsyncBackendCtx *async_ctx;
    /* The test runner only (test_runner.c): the manifest's `env` names,
     * NULL-terminated, borrowed for the run. test.run_main / runMain take
     * opts.env names only from it, so a test cannot give app.main a
     * variable the manifest does not declare. NULL elsewhere (no names). */
    const char *const *test_env_allow;
    /* HlNetBackend context - the HTTP/connection lifecycle layer.
     * Borrowed from HlServerState (which owns the wrap around KlHttpServer).
     * Consumers route connection-bound async-op suspend/complete
     * (hl_net_op_suspend / hl_net_op_complete) through this so they
     * don't need to know about Keel directly. NULL in CLI-mode builds
     * (no net layer). */
    HlNetBackendCtx *net_ctx;
    const char   *db_path;       /* SQLite file path (borrowed, for worker connections) */
    struct KlCompressConfig *compress;  /* response compression config (NULL = disabled) */
    HlWsRegistry *ws_registry;          /* WebSocket connection registry (NULL if no WS endpoints) */
    /* Phase gate for the `app.X` registration bindings (app.get / use /
     * use_post / ws / sse / every / daily).  Set to 1 by serve.c
     * (hl_serve_wire_routes) after the route registry has been flushed
     * to Keel and before kl_http_server_freeze.
     *
     * Once set, the bindings throw a structured Lua error / JS exception
     * - "app.X() can only be called at app startup ..." - instead of
     * silently accepting the registration and stashing it in a table
     * that no consumer reads (the underlying KlHttpRouter is also frozen
     * post this point, so even if the binding did push, kl_http_router_add
     * would return -1).
     *
     * Top-level app code, manifest extraction, and app.main(fn) all run
     * BEFORE the flag is flipped, so they continue to register normally.
     * Request handlers, app.every/app.daily timer callbacks, and any
     * other code that executes after the serve loop begins see the flag
     * set and get the clear error.
     *
     * Build-time gated: only meaningful on HL_ENABLE_HTTP_SERVER builds
     * (CLI builds don't compile the registration bindings).  Kept on
     * the base struct unconditionally so consumers don't need ifdefs. */
    int registration_closed;

    /* Set once the app's top level has run (hl_lua_load_app /
     * hl_js_load_app return): app.manifest() is refused from then on. The
     * manifest the runners extract, resolve, check (env refs) and verify
     * (--verify-sig) is the one the top level declared; a later call - from
     * app.main or a handler - installed decorations and made
     * app.get_manifest() / __hull_manifest report a manifest none of those
     * steps saw (audit 44). */
    int manifest_closed;

    /* Teardown list (shared/async.h HlAsyncTeardown): every detached op and
     * WebSocket client still pending on the loop. Drained by
     * vt->stop_async. */
    struct HlAsyncTeardown *async_live;

    /* The finished response to hand to Keel at the exit of the outermost entry
     * (shared/due.h). */
    HlDueSlot due;
    /* http.fetch ops in flight on this VM (attached and detached), at most
     * HL_HTTP_MAX_INFLIGHT; each op's ctx decrements it when it goes
     * (HlAsyncCtx.inflight, audit 31). */
    int http_inflight;
    /* unixSocket.exchange ops in flight on this VM, at most HL_UNIX_MAX_INFLIGHT;
     * each op's ctx decrements it when it goes (HlAsyncCtx.inflight). */
    int unix_inflight;
    /* ws.connect clients whose Keel connection still exists on this VM, at
     * most HL_WS_CLIENT_MAX_LIVE (audit 32); each gives its slot back when
     * the Keel client is freed (hl_ws_client_slot_release). */
    int ws_clients;
    /* Set by vt->stop_async: the server is being torn down. A WebSocket
     * closed by that teardown runs no on_close handler - the event loop is
     * going away under it (audit 15). */
    int shutting_down;
    /* > 0 while test.get / test.post / ... dispatches a synthetic request:
     * its response lives on that call's stack, so the request's handler may
     * not wait (HlReqLife.no_conn; audit 45). */
    int test_dispatching;
    /* --vm-thread (cap/vm_thread.h): the thread the VM's offloaded entries
     * run on, set by serve.c once the server is about to run and cleared
     * before it is joined. NULL (the default, and always under hull test /
     * agent / app.main runner): every entry runs inline, as before. */
    HlVmThread *vm_thread;
    /* Input ceilings (hull/limits/input.h): the defaults, with the manifest's
     * `limits` over them once it is applied (hl_runtime_apply_input_limits).
     * Read by the Lua JSON decoder (hull._limits); pushed into QuickJS by
     * vt->apply_input_limits. Zero = not resolved yet: the defaults. */
    HlInputLimits input_limits;
};

/* Resolve the manifest's `limits` (NULL: none) into rt->input_limits and hand
 * them to the runtime. Called by every entry point once the manifest is
 * extracted (serve.c, the app context behind app.main / hull test / agent). */
static inline void hl_runtime_apply_input_limits(HlRuntime *rt, const HlManifest *m)
{
    if (!rt) return;
    rt->input_limits = m ? hl_input_limits_resolve(m->limits.json_max_depth,
                                                   m->limits.json_max_keys,
                                                   m->limits.regexp_max_source,
                                                   m->limits.normalize_max_input)
                         : hl_input_limits_default();
    if (rt->vt && rt->vt->apply_input_limits)
        rt->vt->apply_input_limits(rt);
}

#endif /* HL_RUNTIME_H */
