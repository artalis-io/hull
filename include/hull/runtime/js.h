/*
 * runtime/js.h - QuickJS runtime for Hull
 *
 * Manages QuickJS VM lifecycle: init, sandbox, allocator integration,
 * interrupt handler, module loader, and request dispatch.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_RUNTIME_JS_H
#define HL_RUNTIME_JS_H

#include <stddef.h>
#include <stdint.h>
#include "hull/limits/runtime.h"  /* transitively pulls in core.h */
#include "hull/runtime.h"
#include "hull/cap/types.h"
#include "hull/cap/run_watchdog.h"
#include "hull/shared/dispatch_meter.h" /* HlMeterState */
#include "hull/reqctx.h"          /* HlReqCtxList */
#include "hull/shared/res_base.h" /* HlResBaseList */

/* Forward declarations */
typedef struct JSRuntime JSRuntime;
typedef struct JSContext JSContext;
typedef struct KlHttpRequest KlHttpRequest;
typedef struct KlHttpResponse KlHttpResponse;
typedef struct KlHttpRouter KlHttpRouter;
typedef struct KlHttpServer KlHttpServer;
typedef struct KlHttpConn KlHttpConn;
typedef struct KlAsyncOp KlAsyncOp;
typedef struct SHArena SHArena;
typedef struct HlAsyncCtx HlAsyncCtx;
typedef struct HlAllocator HlAllocator;

/*
 * HlJSTimer + HlJsWorkerDispatchOp moved to
 * src/hull/runtime/js/internal.h as part of architectural roadmap
 * item J - they're Hull-internal op structs that no external consumer
 * references.
 */

/* ── Configuration ──────────────────────────────────────────────────── */

typedef struct {
    size_t  max_heap_bytes;       /* JS heap limit (default: 64 MB) */
    size_t  max_stack_bytes;      /* JS stack limit (default: 1 MB) */
    int64_t max_instructions;     /* 0 = unlimited */
    size_t  gc_threshold;         /* bytes before cycle GC (default: 256 KB) */
} HlJSConfig;

/* Sensible defaults */
#define HL_JS_CONFIG_DEFAULT {                   \
    .max_heap_bytes   = HL_JS_DEFAULT_HEAP,      \
    .max_stack_bytes  = HL_JS_DEFAULT_STACK,      \
    .max_instructions = HL_DEFAULT_INSTRUCTIONS,  \
    .gc_threshold     = HL_JS_GC_THRESHOLD,       \
}

/* ── Runtime context ────────────────────────────────────────────────── */

/*
 * Stability: Tier 4 (internal - see docs/stability.md). All fields below
 * `base` are Hull-internal implementation detail; the layout may change
 * in any release. External code must reach HlJS only via:
 *   - the lifecycle functions (hl_js_init / _free / _load_app)
 *   - the runtime vtable (rt->vt->...)
 *   - the public `base` field (HlRuntime, Tier-2 stable)
 *
 * The struct stays in this public header for now so app_context.c can
 * stack-allocate it; that storage strategy is itself Tier 4 and may move
 * to a heap factory (hl_js_create()) post-v0.1.0.
 */
typedef struct HlJS {
    HlRuntime       base;          /* vtable + shared capabilities - Tier 2 */

    JSRuntime      *rt;
    JSContext      *ctx;

    /* Interrupt / gas metering. The budget is per uninterrupted run: every
     * entry point re-arms it (hl_js_budget_arm). budget_tripped is sticky
     * until then - once over, every later poll of the run interrupts again,
     * so an async body or promise job that turned the interrupt into a
     * rejection cannot let its caller keep running. */
    int64_t         instruction_count;
    int64_t         max_instructions;
    int             budget_tripped;
    /* test.runMain / test.get in progress (audit 45): the runs they start
     * run on the calling case's count. Every arm folds what the count grew
     * by since budget_sink_base into *budget_sink and goes on counting from
     * there instead of from 0 (so max_instructions bounds the case and its
     * nested runs together, and a second stretch in one tick keeps the
     * first's count), and holds the run to budget_sink_deadline (the
     * case's, monotonic ms, 0 = none). NULL otherwise. */
    int64_t        *budget_sink;
    int64_t         budget_sink_base;
    uint64_t        budget_sink_deadline;
    /* HlRunKind of the run armed last: a continuation keeps it, so the
     * resume gets the same deadline (cap/run_watchdog.h). */
    int             run_kind;
    /* Every unit ever charged to this VM (never re-armed): the binding
     * dispatcher's meter (shared/dispatch_meter.h, runtime.c). */
    uint64_t        meter_charged;
    /* The binding meter's mode and CPU reference (hl_meter_settle), and
     * the binding calls in progress (every one, metered or not: the due
     * slot's exit reads it, shared/due.h). */
    HlMeterState    meter;
    int             meter_depth;
    /* The run's wall-clock deadline (cap/run_watchdog.h), armed with the
     * budget. budget_timed_out: the trip was that deadline, not the count. */
    HlRunWatch      run_watch;
    int             budget_timed_out;
    /* budget_txn_failed: the trip is the run having waited holding a
     * database transaction (audit 32, hl_js_run_txn_fail_active): its
     * completion is then decided as a failed run's. */
    int             budget_txn_failed;
    /* Measured idle time tui.pollSync has waited, with no event, since the
     * run was last armed. Once it reaches HL_JS_TUI_REARM_MIN_MS the poll
     * starts a new run; every arm resets it (audit 28). */
    uint64_t        tui_idle_ms;

    /* 1 while a middleware runs (and its microtasks drain). Middleware is
     * synchronous: an async op started now would suspend the connection the
     * rest of the chain and the handler still run on, so the ops refuse. */
    int             in_middleware;

    /* Off-heap bytes handed to JS objects QuickJS sizes as a few bytes - a
     * WasmBuffer's tracked copy or checked-out WASM instance - since the
     * last forced GC. QuickJS has no incremental step to charge them as
     * debt, so past HL_JS_OFFHEAP_GC_DEBT a full GC runs (audit 12). */
    size_t          offheap_gc_debt;
    /* OWNED WasmBuffer bytes JS objects hold off the QuickJS heap (server
     * allocator), capped at max_heap_bytes (hl_wasm_buffer_account,
     * audit 18), and the input / buffer copies in-flight compute.async and
     * gpu.async ops hold (HlOffheapHold, shared/offheap.h, audit 20). */
    size_t          wasm_buf_bytes;
    /* What in-flight db.async results and worker.dispatch return values
     * hold off the heap, copied on the pool threads (HlOffheapShared,
     * shared/offheap.h, audit 23). Atomic access only. */
    size_t          async_result_bytes;
#ifdef HL_ENABLE_WEB_SUBTLE_CRYPTO
    /* Native-backed CryptoKeys and queued/running Web Crypto jobs. The
     * worker slot remains held until its terminal pool callback. */
    size_t          web_crypto_key_bytes;
    int             web_crypto_inflight;
    /* C-only fault controls for the native-backed CryptoKey allocation
     * fixture. Never exposed through standard objects or manifest grants. */
    int             web_crypto_secret_fault_stage_for_test;
    int             web_crypto_secret_fault_observed_for_test;
#endif
    /* Capacity of every part.read() accumulator of this VM's multipart
     * readers (server allocator, off the QuickJS heap), capped in SUM at
     * max_heap_bytes (read_buf_append, audit 19: the cap was per part, so
     * concurrent uploads held max_heap_bytes each). */
    size_t          mp_read_bytes;
    size_t          watched_req_notifications; /* active or scheduled observers */

    /* Module search paths */
    const char     *app_dir;         /* application root directory */
    size_t          app_dir_size;    /* allocation size for tracked free */

    /* Per-request scratch arena (reset between dispatches) */
    SHArena        *scratch;

    /* Per-runtime response class (avoids global statics) */
    uint32_t        response_class_id;
    int             response_class_registered;
    int             req_signal_class_registered;   /* req.signal (runtime/js/req_signal.c) */
    int             res_stream_class_registered;   /* res.stream() (runtime/js/res_stream.c) */

    /* Manifest-extraction leniency (issue #114): a transient runtime that only
     * reads app.manifest() sets this so an unresolvable `hull:*` import (a
     * feature-module stdlib file that rides the composed feature, e.g. hull:tui)
     * resolves to a null-export stub instead of throwing. The app top-level runs,
     * app.manifest() is captured, and handlers registered-but-not-run don't touch
     * the stub. Off for a real app load, which must reject undeclared imports. */
    int             manifest_extract_lenient;

    /* Tracked route allocations (freed in hl_js_free) */
    void          **routes;
    size_t          route_count;
    size_t          route_cap;

    /* Tracked timer allocations (freed in hl_js_free) */
    void          **timers;
    size_t          timer_count;
    size_t          timer_cap;

    /* Tracked WS route allocations (freed in hl_js_free) */
    void          **ws_routes;
    size_t          ws_route_count;
    size_t          ws_route_cap;

    /* Tracked WS config allocations (freed in hl_js_free) */
    void          **ws_cfgs;
    size_t          ws_cfg_count;
    size_t          ws_cfg_cap;

    /* Tracked SSE route allocations (freed in hl_js_free) */
    void          **sse_routes;
    size_t          sse_route_count;
    size_t          sse_route_cap;

    /* Per-request async state (set during dispatch, cleared after) */
    KlHttpServer       *server;          /* set once during wire_routes_server */
    KlHttpConn         *active_conn;     /* current connection (per dispatch) */
    /* The connection a Keel frame is driving now: its handler, its holder op's
     * on_resume, its body reader's callback. Unlike active_conn, a run nested in
     * the frame (a task's inline stretch, a failure hook) leaves it set; a
     * detached resume never sets it. net_life.h's in-frame test. */
    const void         *frame_conn;
    KlHttpRequest      *active_req;      /* current request (for compression check) */
    int             async_pending;   /* 1 = handler returned pending Promise */
    void           *last_async_cont; /* last-created HlJsAsyncCont (for handler_promise wiring) */

    /* Timer callback context: if non-NULL, hl_js_async_cont_create
     * will wire timer_ctx on the new continuation. */
    void           *active_timer;    /* HlJSTimer* during timer callback */

    /* Deferred-teardown hook: if set while a handler runs,
     * hl_js_async_cont_create captures it so the action (e.g. ws on_close
     * conn teardown in ws.c) runs only once the async handler completes,
     * not while it is still suspended. Subsystem-agnostic. */
    void          (*active_on_complete)(struct HlJS *js, void *ctx);
    void           *active_on_complete_ctx;
    /* The life (shared/req_life.h) of the request whose handler is running:
     * a continuation created now takes a reference, and kills it when the
     * handler completes or the continuation is cancelled. */
    struct HlReqLife *active_life;
    /* A holder due inside its own Keel frame completes at that frame's end. */
    struct HlReqLife *frame_life;
    int               frame_dispatch;
    struct HlReqLife **dispatch_life_out;
    /* The run whose code the active_* fields describe (audit 30). Every
     * entry starts a run with a fresh tag (hl_js_run_tag_new), a resume
     * re-enters its continuation's (hl_js_run_tag_enter), and QuickJS runs a
     * promise job with the tag current where it was awaited (HULL PATCH
     * 0008). A job of another run that this entry's drain runs - a handler
     * that awaited a promise this entry settled - has another tag, and the
     * op it makes is not this entry's (hl_js_async_cont_create). */
    uint64_t        run_tag_next;   /* last tag handed out */
    uint64_t        entry_tag;      /* the active run's */
    uint64_t        notification_tag; /* terminal callback run, while it drains */
    uint64_t        cli_main_tag;   /* app.main's own run's (0 = none) */
    /* The app's module top level (C audit L4): set while hl_js_load_app
     * evaluates it, and the tag it ran under (0 = none, or manifest
     * extraction). hl_js_async_gate refuses a Hull async op while either
     * says the top level is the code running - its twin of Lua's
     * `L != active_co` rule, so the top level cannot start the worker pool
     * before the phase-2 sandbox. */
    int             in_load;
    uint64_t        load_tag;
    /* Times hl_js_run_jobs switched runs and reset the used connections'
     * sessions (hl_js_run_session_switch; audit convergence §7.1). Read by
     * the unit tests. */
    uint64_t        session_switches;
    /* Runs that held a transaction across a wait (audits 31-33): their
     * tags, sorted. A resume of a continuation whose run_tag is here is not
     * continued, and a pending job queued under one is dropped unrun
     * (hl_js_run_jobs) - whenever it is queued: a reaction the run left on a
     * promise Hull does not drive can be queued long after the run was
     * answered. A tag is forgotten only once no code can run under it any
     * more - no pending job, promise reaction or retained event listener
     * carries it (the sweep in hl_js_run_tag_fail) - so no live
     * failed run is ever evicted (audit 33: a 32-slot ring overwrote, and a
     * run's slot was freed when its request was answered). */
    /* Non-owning list of listener tags, unlinked by QuickJS finalizers. */
    struct HlJsEventOwner *event_owners;
    uint64_t       *txn_dead_tags;
    size_t          txn_dead_len;
    size_t          txn_dead_cap;
    size_t          txn_dead_sweep_at;   /* sweep when len reaches this */
    int             txn_dead_oom;        /* a tag could not be recorded */

    /* Every middleware req.ctx stored on a request (reqctx.h), so one whose
     * request ended without reaching a handler is freed (dispatch.c). */
    HlReqCtxList    req_ctxs;
    /* 1 while app.manifest() runs (mod_app.c): a nested call - from a
     * toJSON, a getter, a Proxy trap its argument runs - is refused. */
    int             manifest_busy;

    /* UDF lifecycle: 1 while JS runtime is valid, 0 before JS_FreeRuntime.
     * UDF destroy callbacks check this before calling JS_FreeValue. */
    int             udf_runtime_alive;

    /* CLI mode (app.main) - tracks main's eventual completion when it
     * returns a pending Promise. Set in vt_js_run_main; the C-side
     * .then callbacks attached to main's Promise stash the resolved
     * value here and stop the async backend. cli_main_value points at a
     * borrowed stack JSValue (opaque here to avoid pulling in quickjs.h);
     * run_main clears the pointer before returning. */
    int             cli_main_active;     /* 1 = waiting on main's Promise */
    /* 1 while app.main's own code runs (its call, and the resume of one of
     * its continuations): a continuation made now is main's, and only a
     * trip in one of main's continuations ends the CLI - not a trip in a
     * ws-client callback's op or another detached op (audit 6 M3). */
    int             active_cli_main;
    int             cli_main_rejected;   /* 1 = Promise rejected, 0 = fulfilled */
    void           *cli_main_value;      /* JSValue * - borrowed in runtime.c */
    /* app.main's ctx.signal (shared/main_signal.h, platform gap 7): an
     * HlJsMainSignal* (runtime.c) alive for the main window - the promise's
     * resolve function, the onabort callback, the signal delivered and
     * whether main registered for it. NULL outside run_main: the getters
     * on a ctx.signal kept past main read "not aborted". */
    void           *main_signal;

    /* The ORIGINAL Function.prototype.toString (JSValue *, owned), taken
     * before any app code runs. worker.dispatch compiles the function's
     * source text in the worker VM; asking the function itself (its own,
     * overridable toString) let an app hand over any string to compile -
     * an eval. */
    void           *fn_to_string;

    /* Limits applied to worker.dispatch VMs (the app's own). */
    size_t          max_heap_bytes;
    size_t          max_stack_bytes;

    /* hull:blob's current store (HlJsBlobRef*, mod_blob.c): held here, not
     * on a global an app accessor could swap out from under C. */
    void           *blob_ref;

    /* Detached tasks spawned through hull:_task and not yet run (an
     * HlJsTask list, async.c): each holds its function until its loop turn,
     * and hl_js_free releases the ones that never got one. */
    void           *tasks;
#ifdef HL_ENABLE_WEB_HANDLER
    size_t          web_gc_baseline;
#endif
#ifdef HL_ENABLE_WEB_TIMERS
    size_t          web_timer_count;
    uint64_t        web_callback_tag, web_timer_owner; /* cancellation only */
    int32_t         web_timer_serial;
    int             web_timers_allowed;
#endif
#ifdef HL_ENABLE_WEB_PERFORMANCE
    int             web_performance_allowed;
#endif
#ifdef HL_ENABLE_WEB_BASE64
    int             web_base64_allowed;
#endif
#ifdef HL_ENABLE_WEB_CRYPTO
    int             web_crypto_allowed;
#endif
    size_t          abort_timeout_count; /* pending standalone timeout tasks */
    /* Detached sleep timers still holding promise references (async.c). */
    struct HlJsSleepTimer *sleep_timers;

    /* The manifest app.manifest() declared (JSValue *, owned): a frozen,
     * plain-data copy, set once and only by app.manifest. The policy
     * extractor and the --verify-sig JSON encoder (manifest_js.c) both read
     * THIS value, never a global: globalThis.__hull_manifest is only a
     * non-configurable getter onto it, so app code cannot define its own
     * (a Proxy that showed the encoder one policy and the extractor another)
     * before or instead of calling app.manifest(). */
    void           *manifest;

    /* The internal store (JSValue *, owned; hl_js_internals): a
     * prototype-less object the runtime's __hull_* tables live on, held
     * here rather than on globalThis so app code cannot reach them. */
    void           *internals;

    /* The header lines each in-flight script entry's response started with
     * (shared/res_base.h): the entry's 500 keeps the ones earlier middleware
     * set. Per runtime, freed with it (audit 12). Event-loop thread only. */
    HlResBaseList   res_bases;
} HlJS;

/* ── Vtable ────────────────────────────────────────────────────────── */

extern const HlRuntimeVtable hl_js_vtable;

/* ── Lifecycle ──────────────────────────────────────────────────────── */

/*
 * Initialize the QuickJS runtime with custom allocator routing all
 * allocations through the process malloc (future: KlAllocator).
 * Applies sandbox: removes eval, does not load std/os modules,
 * sets memory limit, sets interrupt handler, registers module loader.
 *
 * Returns 0 on success, -1 on error.
 */
int hl_js_init(HlJS *js, const HlJSConfig *cfg);

/*
 * Load and evaluate the application entry point (app.js).
 * This registers routes, middleware, config, etc.
 * Returns 0 on success, -1 on error.
 */
int hl_js_load_app(HlJS *js, const char *filename);

/*
 * Dispatch an HTTP request to the JS handler that matched the route.
 * Called from Hull's Keel middleware/handler bridge.
 *
 * `handler_id` is the route index registered during app loading.
 * Creates JS request/response objects, calls the handler, and
 * marshals the response back to KlHttpResponse.
 *
 * Returns 0 on success, -1 on error.
 */
int hl_js_dispatch(HlJS *js, int handler_id,
                     KlHttpRequest *req, KlHttpResponse *res);

/*
 * Run pending microtasks / jobs (e.g. from app.spawn()).
 * Call between event loop iterations with a time budget.
 * Returns number of jobs executed.
 */
int hl_js_run_jobs(HlJS *js);

/*
 * Optional: run garbage collector between requests if memory pressure
 * is high. Safe to call at any time.
 */
void hl_js_gc(HlJS *js);

/*
 * Reset per-request state (instruction counter, etc.).
 * Call before each request dispatch.
 */
void hl_js_reset_request(HlJS *js);
/* As hl_js_reset_request, for a run of @p kind (its deadline). */
void hl_js_reset_request_as(HlJS *js, HlRunKind kind);

/*
 * Re-arm the instruction budget for a new run: count zero, trip cleared (and
 * any interrupt a tripped run left pending on the context dropped). Every
 * entry point calls it - dispatch and middleware (via hl_js_reset_request),
 * a timer, an SSE / ws / ws-client callback, an async or multipart resume,
 * app.main, a hull test case. It also arms the run's wall-clock deadline
 * (cap/run_watchdog.h); _kind picks the default (app.main's own runs get
 * HL_RUN_MAIN).
 */
void hl_js_budget_arm(HlJS *js);
/* As hl_js_budget_arm, for a run of @p kind (its deadline). */
void hl_js_budget_arm_as(HlJS *js, HlRunKind kind);
void hl_js_budget_arm_kind(HlJS *js, HlRunKind kind);
/* Fold what the count grew by since HlJS.budget_sink_base into
 * *budget_sink (no-op without one). */
void hl_js_budget_sink_fold(HlJS *js);

/* Test seam: the @p n-th value the request object is built from (1-based)
 * fails as an allocation failure would; 0 = off (bindings.c). */
void hl_js_make_request_fail_for_test(int n);

/* Audit 35: the end of every JS entry (the list is at the definition in
 * runtime/js/async.c - the app's module top level included, audit 36).
 * Rolls back a transaction still open - as the bare stale guard did - and,
 * when there was one, fails the entry's run tag (js->entry_tag), so a
 * reaction the run left on a promise Hull does not drive never runs. Call
 * it in place of hl_db_registry_guard_stale_txns at every way out of an
 * entry, after the entry's drain. 1 = there was one. */
int hl_js_entry_end_txn_check(HlJS *js);

/* Why the run tripped: "instruction limit exceeded", or
 * HL_RUN_TIME_LIMIT_MSG when its wall-clock deadline passed. */
const char *hl_js_trip_reason(const HlJS *js);

/*
 * Destroy the QuickJS runtime and free all resources.
 */
void hl_js_free(HlJS *js);

/* ── Module registration ────────────────────────────────────────────── */

/*
 * Register all hull:* built-in modules (app, db, json, session, etc.).
 * Called internally by hl_js_init().
 */
int hl_js_register_modules(HlJS *js);

/*
 * Register embedded JS stdlib modules (from auto-generated registry).
 * Populates the embedded module lookup table used by the module loader.
 * Called internally by hl_js_init().
 */
int hl_js_register_stdlib(HlJS *js);

/* ── Error reporting ────────────────────────────────────────────────── */

/*
 * Print the current JS exception to stderr with stack trace.
 * Call after any JS_IsException() check.
 */
void hl_js_dump_error(HlJS *js);

/* ── Route wiring ──────────────────────────────────────────────────── */

/*
 * Per-route context: associates a Keel route with a JS handler.
 *
 * multipart_config is set when the route was registered with
 *   app.post("/upload", handler, { multipart: {...} })
 * Non-NULL flags this as a streaming route: routes.c uses
 * kl_http_server_route_streaming_async + the multipart factory shim
 * instead of the regular kl_http_server_route + buffer factory. Stored as void* so
 * this public header doesn't pull in keel's body_reader_multipart.h
 * (the actual type is `KlHttpMultipartConfig *`); freed alongside the
 * route in hl_js_free.
 *
 * method / pattern are Hull-owned copies (freed with the route): Keel's
 * router keeps the pointers it is given without copying them, so they must
 * outlive the router, not the JS strings they were read from.
 */
typedef struct {
    HlJS *js;
    int   handler_id;
    void *multipart_config;  /* (KlHttpMultipartConfig *), NULL = not streaming */
    char *method;            /* owned copy; Keel stores this pointer */
    char *pattern;           /* owned copy; Keel stores this pointer */
#ifdef HL_ENABLE_WEB_REQUEST_STREAM
    int raw_stream;           /* route opted into the incoming byte reader */
#endif
} HlJSRoute;

/*
 * Keel handler bridge: dispatches a request to the JS handler.
 */
void hl_js_keel_handler(KlHttpRequest *req, KlHttpResponse *res, void *user_data);

/*
 * Wire JS routes from __hull_route_defs into a KlHttpRouter.
 * Returns 0 on success, -1 on error.
 */
int hl_js_wire_routes(HlJS *js, KlHttpRouter *router);

/*
 * Wire JS routes into a KlHttpServer (with body reader factory).
 * `alloc_fn` allocates per-route context (pass NULL to use malloc).
 * Returns 0 on success, -1 on error.
 */
int hl_js_wire_routes_server(HlJS *js, KlHttpServer *server,
                              void *(*alloc_fn)(size_t));

/*
 * The request's response has been sent (HlRuntimeVtable.request_done):
 * free the req.ctx a middleware left for it, if it is still kept (a 404 /
 * 405 after a passing middleware never reaches the handler that takes it).
 * Never raises.
 */
void hl_js_request_done(HlJS *js, const KlHttpRequest *req);

/*
 * Teardown backstop (hl_js_free, before the WebSocket registry goes):
 * release the conn object every connection still in the registry holds.
 * The on_close path (or its deferred completion hook) releases it; a conn
 * whose teardown never ran would otherwise keep its object alive into
 * JS_FreeRuntime, which aborts on it (audit 22). Never raises.
 */
void hl_js_ws_conns_release(HlJS *js);

/*
 * Dispatch a middleware call to the JS handler.
 * Returns 0 (continue), positive (short-circuit), or -1 (error).
 */
int hl_js_dispatch_middleware(HlJS *js, int handler_id,
                              KlHttpRequest *req, KlHttpResponse *res);

/*
 * Keel middleware bridge: dispatches a request to the JS middleware.
 * Returns 0 (continue) or non-zero (short-circuit).
 */
int hl_js_keel_middleware(KlHttpRequest *req, KlHttpResponse *res, void *user_data);

/* A handler or middleware starts on @p res (a request on @p conn): the
 * headers the response has now - the ones earlier middleware set - are kept
 * by the entry's 500 (hl_js_http_error_response, audits 11 / 12). Called
 * before any of the entry's error paths. _answered: the entry answered, the
 * snapshot goes. (bindings_response.c) */
void hl_js_res_entry_begin(HlJS *js, KlHttpResponse *res, const void *conn);
void hl_js_res_answered(HlJS *js, KlHttpResponse *res);

/* ── Worker dispatch ────────────────────────────────────────────────── */

/* Init hook: called when creating a per-worker JS VM.
 * Use to register modules (e.g. db.*) into the worker environment. */
typedef int (*HlJsWorkerInitFn)(JSContext *ctx);

/* Register an init hook for worker JS VMs. Call before workers spawn. */
void hl_js_worker_register_init(HlJsWorkerInitFn fn);
/* Registered hooks install the worker `db` global, so a dispatch runs them
 * only when the app declared hull/db (op->with_db). */

/*
 * HlJsWorkerDispatchOp + the hl_js_worker_dispatch_* functions and
 * hl_js_worker_db_init moved to src/hull/runtime/js/internal.h as
 * part of architectural roadmap item J - they're Hull-internal
 * machinery, not consumed by any external code.
 */

#endif /* HL_RUNTIME_JS_H */
