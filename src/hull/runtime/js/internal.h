/*
 * internal.h - private cross-file declarations for JS runtime
 *
 * Shared declarations for runtime.c / dispatch.c / routes.c / timers.c /
 * ws.c / sse.c after the runtime.c god-module was split. Each of those
 * files used to live in a single TU and freely called static helpers
 * from a sibling section; here we surface only the symbols that now
 * need to cross the new file boundaries.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_RUNTIME_JS_INTERNAL_H
#define HL_RUNTIME_JS_INTERNAL_H

#include <stdint.h>
#include <stddef.h>
#include "hull/runtime/js.h"
#include "hull/cap/types.h"   /* HlKV for worker dispatch op */
#include "hull/shared/offheap.h"   /* HlOffheapHold */
#include "hull/limits/core.h" /* HL_WORKER_ERR_SIZE */
#include "hull/limits/input.h" /* HlInputLimits */
#include "quickjs.h"
#include "hull/shared/async.h"   /* HlAsyncCont (the run links below) */

/* INV-19 (docs/design/gateway_server_gaps.md §3.1): link a detached op / a
 * loop-bound object into the runtime's teardown list, owned by the active
 * request when one is live - its abort then stops it. Every runtime track
 * goes through one of these, never hl_async_ctx_track /
 * hl_async_teardown_link directly. _unowned: an object that outlives its
 * request by design (a ws client). */
void hl_js_async_track(HlJS *js, HlAsyncCtx *actx);
void hl_js_teardown_link(HlJS *js, HlAsyncTeardown *node);
void hl_js_teardown_link_unowned(HlJS *js, HlAsyncTeardown *node);
/* §3: the client hung up while this request's holder had the connection:
 * commit its abort (not after an early-committed response, not at
 * teardown). The caller then kills the life. */
struct HlReqLife;
void hl_js_req_commit_hangup(HlJS *js, struct HlReqLife *life);

#include <stdio.h>
#include <string.h>

/* 1 when a script / module name is the stdlib's (audit 42). Trust in this
 * runtime is decided by name: a "hull:" module may touch _hull_* tables
 * (mod_db.c) and import the stdlib's internal ":_" modules (the module
 * normalizer). A stdlib module is named "hull:web:csrf", never a path; a
 * path-derived name that starts "hull:" - a file under a relative app
 * directory called "hull:evil", evaluated as "hull:evil/tests/test_x.js" by
 * `hull test hull:evil` - is app code. Every loader of an app file names it
 * so it cannot start "hull:" (hl_js_app_module_name); this is the second
 * line behind them. */
static inline int hl_js_name_is_stdlib(const char *name)
{
    return name && strncmp(name, "hull:", 5) == 0 &&
           strchr(name, '/') == NULL && strchr(name, '\\') == NULL;
}

/* The module name an APP file read from disk is evaluated under: its path,
 * with an explicit "./" in front when the path itself starts "hull:" (it
 * names the same file). NULL when that does not fit in @p buf. */
static inline const char *hl_js_app_module_name(char *buf, size_t n,
                                                const char *path)
{
    if (strncmp(path, "hull:", 5) != 0) return path;
    int len = snprintf(buf, n, "./%s", path);
    return (len > 0 && (size_t)len < n) ? buf : NULL;
}

/* Forward declarations to keep internal.h small. */
typedef struct HlAsyncCtx     HlAsyncCtx;
typedef struct HlAllocator    HlAllocator;
typedef struct KlHttpServer       KlHttpServer;
typedef struct KlAsyncOp      KlAsyncOp;
typedef struct HlAsyncBackendPool HlAsyncBackendPool;

/* ── Internal op structs (moved from public js.h, roadmap item J) ── */

/* Per-timer context. Allocated by app.every/app.daily registration. */
typedef struct HlJSTimer {
    struct HlJS *js;
    int         handler_id;
    int64_t     interval_ms;
    int64_t     timer_id;
    int         daily;
    int         localtime;
    int         hour;
    int         minute;
    int         in_flight;
} HlJSTimer;

/* Worker dispatch operation - runtime-specific, submitted to thread pool. */
typedef struct HlJsWorkerDispatchOp {
    HlAsyncCtx   *async_ctx;
    HlAllocator  *alloc;
    KlHttpServer     *server;

    /* Input (deep-copied, owned) */
    char         *fn_source;
    size_t        fn_source_len;
    HlKV         *ctx_kvs;
    int           ctx_count;

    /* The app's own limits, applied to the worker VM (0 = none), and
     * whether it declared hull/db (the worker `db` global). */
    size_t        max_heap_bytes;
    size_t        max_stack_bytes;
    int64_t       max_instructions;
    int           with_db;
    /* The app VM's input ceilings (the manifest's `limits`), applied to the
     * worker runtime per dispatch (C audit L13): a worker VM kept the
     * defaults, so a tightened cap was not honoured there. */
    HlInputLimits input_limits;

    /* The fn and ctx copies, held on the submitting VM's off-heap total
     * under its heap limit: uncounted, a ctx whose keys all named one big
     * string copied it once per key (audit 22). Given back by op_free. */
    HlOffheapHold copy_hold;
    /* The return value's copy, on the VM's async_result_bytes under its
     * heap limit, taken on the pool thread: it had no bound at all, so a
     * table of 500k keys naming one 30 MB string was copied 500k times
     * (audit 23). Given back by op_free. */
    HlOffheapShared result_hold;

    /* Output (set by worker thread) */
    int           result_kind;
    int64_t       result_int;
    double        result_double;
    int           result_bool;
    char         *result_str;
    size_t        result_str_len;
    HlKV         *result_kvs;
    int           result_count;

    int           error;
    char          error_msg[HL_WORKER_ERR_SIZE];
    int           cancelled;
} HlJsWorkerDispatchOp;

int  hl_js_worker_dispatch_submit(HlAsyncBackendPool *pool,
                                  HlJsWorkerDispatchOp *op);
void hl_js_worker_dispatch_op_free(HlJsWorkerDispatchOp *op);
void hl_js_worker_dispatch_op_free_all(void *ptr);
void hl_js_worker_dispatch_cancel(KlAsyncOp *op, void *user_data);
#ifdef HL_ENABLE_DB
void hl_js_worker_db_init(void);
/* 1 while this pool thread's worker.dispatch is over its instruction budget
 * (its db bindings then throw the uncatchable interrupt). */
int  hl_js_worker_budget_tripped(void);
#endif

/* Forward declaration for Keel WS server connection (avoid pulling
 * <keel/websocket_server.h> into every TU). */
struct KlWsServerConn;

/* Forward struct types used across files */
typedef struct HlJSWsRoute HlJSWsRoute;
typedef struct HlJSSseRoute HlJSSseRoute;
struct HlJSWsRoute {
    HlJS *js;
    int   on_open_id;
    int   on_message_id;
    int   on_close_id;
    char  path[256];
};
struct HlJSSseRoute {
    HlJS *js;
    int   handler_id;
    char  path[256];   /* Keel stores the route pattern pointer: Hull owns it */
};

/* ── Promoted: defined in timers.c, used in routes.c (initial schedule
 * during wire_routes_server) and from within timers.c itself. */
int64_t hl_js_compute_daily_delay_ms(int hour, int minute, int use_local);
void hl_js_timer_trampoline(void *user_data);
int hl_js_track_timer(HlJS *js, void *timer);

/* ── Promoted: defined in ws.c, used in routes.c (kl_ws_server_config
 * wiring during wire_routes_server). */
void hl_js_ws_on_open(struct KlWsServerConn *ws_conn, void *user_data);
void hl_js_ws_on_message(struct KlWsServerConn *ws_conn, const char *data,
                         size_t len, int is_binary, void *user_data);
void hl_js_ws_on_close(struct KlWsServerConn *ws_conn, uint16_t code,
                       const char *reason, size_t reason_len,
                       void *user_data);

/* ── Promoted: defined in sse.c, used in routes.c (kl_http_server_route for
 * SSE endpoints during wire_routes_server). */
void hl_js_sse_handler(struct KlHttpRequest *req, struct KlHttpResponse *res,
                       void *user_data);

/* ── Promoted: defined in routes.c, used by sibling files when they
 * need to register additional dynamically-created routes. Currently
 * only routes.c uses them, but keep declarations here so future split
 * files can reuse without re-introducing duplicates. */
int hl_js_track_route(HlJS *js, void *route);
/* Free an HlJSRoute and everything it owns (multipart config, method /
 * pattern copies). NULL-safe. Defined in runtime.c (always linked). */
void hl_js_route_destroy(HlJS *js, HlJSRoute *route);
int hl_js_track_alloc(HlJS *js, void ***arr, size_t *count,
                      size_t *cap, void *ptr);

/* ── Module-declaration gate ─────────────────────────────────────────
 *
 * Called from each native module's QuickJS init callback to enforce
 * the resolved module set. Returns 0 if the import is admitted
 * (permissive when no set is wired, or the name is not in the
 * registry - e.g. private bridges like hull:_template). Returns -1
 * after throwing a ReferenceError when the module is registry-known
 * but absent from the app's declared modules.
 *
 *   canonical_name: registry-canonical form, e.g. "hull/db"
 *   runtime_name  : how the user wrote it, e.g. "hull:db" (used in
 *                   the thrown error message)
 *
 * Native modules ARE registered with QuickJS up front (otherwise
 * `import "hull:db"` would fail with "module not found" even when
 * declared), but their init callback - which populates exports -
 * doesn't run until first import. That's the hook this gate uses.
 */
int hl_js_check_module_declared(JSContext *ctx,
                                 const char *canonical_name,
                                 const char *runtime_name);

/* ── Defined in mod_request.c, called from bindings.c + modules.c. */
struct KlHttpBodyReader;
/* Register MultipartIter / MultipartPart / MultipartChunks classes
 * (once per VM, called from hl_js_register_modules). */
void hl_js_request_register(JSContext *ctx);
#ifdef HL_ENABLE_WEB_REQUEST_STREAM
int hl_js_request_install_raw_chunks(JSContext *ctx, JSValue req_obj,
                                      struct KlHttpBodyReader *body_reader,
                                      struct HlReqLife *life, KlHttpConn *conn,
                                      struct KlHttpRequest *req);
#endif
/* Install req.multipart() on the request object - no-op for non-
 * streaming routes (body_reader is not a multipart wrapper). */
/* ── One handler run's continuations ─────────────────────────────────
 *
 * A handler awaiting several Hull operations at once (Promise.all / race)
 * has one continuation per operation - standard ones (async.c) and
 * multipart ones (mod_request.c) alike. Only one may run the completion
 * (the response, a timer reschedule, a ws teardown), and whichever resumes
 * LAST must still hold the handler promise. Every JS continuation type
 * starts with HlJsContHead, so the chain links any of them. */
typedef struct HlJsRunOnce {   /* tagged: http_weakstub.c names it */
    int refs;
    int done;
    /* The run went over its instruction budget. Its handler promise will
     * never settle (a tripped run settles nothing), so the continuation that
     * resumes next completes the run as failed instead of waiting. */
    int tripped;
    int timed_out;   /* the trip was the run's time limit (answered 503) */
    /* The run waited (suspended on an op, or parked on a multipart read)
     * while a registry connection was inside a transaction. The transaction
     * was rolled back at that point; the run is failed at its next resume
     * without being continued - continued, its remaining statements would
     * autocommit and its COMMIT "succeed" (audit 6 M2). */
    int txn_held;
    /* A request run waiting only on ops that run detached (the one op that
     * had the connection suspended has resumed): the hold op (HlAsyncCtx *)
     * that keeps the connection suspended until the run completes, or NULL.
     * Without it Keel sent the response as it stood - an empty 200 - and the
     * handler's later res.json wrote into a recycled connection slot. */
    void *hold;
} HlJsRunOnce;

typedef struct HlJsRunLink {
    JSValue             handler_promise;  /* outer handler promise */
    struct HlJsRunLink *unwired_prev;     /* earlier cont of this run, not yet wired */
    HlJsRunOnce        *once;             /* shared with the run's other conts */
    uint64_t            run_tag;          /* the run that made it (audit 30) */
} HlJsRunLink;

typedef struct {
    HlAsyncCont base;
    HlJsRunLink link;
} HlJsContHead;

/* The link of a JS continuation (every one js->last_async_cont can hold). */
static inline HlJsRunLink *hl_js_cont_link(HlAsyncCont *c)
{
    return c ? &((HlJsContHead *)c)->link : NULL;
}

/* async.c: give @p promise to @p last and every unwired continuation made
 * before it in the run, all sharing @p once (a new one when NULL). */
void hl_js_run_wire(HlJsRunLink *last, JSContext *ctx, JSValue promise,
                    HlJsRunOnce *once);
/* True once per run: the caller runs the handler's completion. */
int  hl_js_run_claim(HlJsRunLink *link);
/* Drop the link's references (destroy). */
void hl_js_run_unlink(HlJsRunLink *link, JSContext *ctx);
/* Chain a new continuation behind js->last_async_cont and make it the last. */
void hl_js_run_push(HlJS *js, HlAsyncCont *cont);

/* Run tags (audit 30, HlJS.entry_tag). The QuickJS job queue is shared: an
 * entry's drain also runs the jobs of other runs whose promises this entry
 * settled - a request that awaited a promise Hull does not drive was ended,
 * and its code then resumed inside whichever entry resolved it. Each run has
 * a tag; QuickJS runs a promise job with the tag of the code that awaited
 * (HULL PATCH 0008), so the code now running belongs to the active entry
 * only when the two tags agree. hl_js_budget_arm starts a new run (every
 * entry arms it); a resume re-enters its continuation's run. */
void hl_js_run_tag_new(HlJS *js);
void hl_js_run_tag_enter(HlJS *js, uint64_t tag);
/* 1 when the code now running is not the active entry's run's. */
int  hl_js_run_foreign(const HlJS *js);
/* An entry point's handler returned pending with continuations made: give
 * them @p promise (js->last_async_cont and the run chain behind it), mark the
 * run tripped if the handler went over its budget, and clear
 * last_async_cont. Returns the run record with a reference held (release
 * with hl_js_run_drop), or NULL - for a caller that drains more of the run
 * afterwards and must mark a trip that happens there. */
HlJsRunOnce *hl_js_run_attach(HlJS *js, JSValue promise);
/* Drop a reference hl_js_run_attach returned, marking the run tripped first
 * when the runtime's budget is now tripped. */
void hl_js_run_drop(HlJS *js, HlJsRunOnce *run);

/* An entry point's handler returned @p ret (not an exception). Run the jobs
 * it queued with the entry still active - the caller keeps js->active_* (the
 * request, its life, the timer, the teardown hook) set - so its own code
 * after an `await` runs as part of it, and an op that code starts belongs to
 * it; left for a later drain they ran with no entry active (a detached op the
 * run never waited for: an early, empty response, then res.json into a
 * recycled connection slot) or inside another entry's. Then, when the
 * handler is still pending with continuations made, wire them all into one
 * run and check the wait (hl_js_run_yield_check) - after the drain, which may
 * open the transaction. Returns 1 when the run now waits on its
 * continuations, else 0; *state is the handler's promise state after the
 * drain (-1 when @p ret is not a promise, in which case nothing is drained).
 * Continuations made by a handler that settled are left in
 * js->last_async_cont for the caller (they belong to no run). */
int hl_js_entry_park(HlJS *js, JSValue ret, int *state);

/* The connection an op made by @p cont must suspend (attached mode), or NULL
 * when it runs detached: outside a request, or while another op of the same
 * request already has the connection suspended - then the op still belongs to
 * the request's run (it completes it if it resumes last). @p cont is an
 * HlJsAsyncCont (hl_js_async_cont_create). */
KlHttpConn *hl_js_cont_suspend_conn(HlAsyncCont *cont);

/* ── Detached tasks: hull:_task (async.c) ───────────────────────────── */

/* Register the stdlib-only hull:_task module (`_task.spawn(fn)`). */
int hl_js_init_task_module(JSContext *ctx, HlJS *js);

/* Cancel every spawned task that has not run yet and release its function.
 * Called by hl_js_free while the context is still alive. */
#ifdef HL_ENABLE_WEB_PERFORMANCE
int hl_js_install_web_performance(JSContext *ctx);
#endif
#ifdef HL_ENABLE_WEB_BASE64
int hl_js_install_web_base64(JSContext *ctx);
#endif
#ifdef HL_ENABLE_WEB_CRYPTO
int hl_js_install_web_crypto(JSContext *ctx);
#endif
void hl_js_tasks_free(HlJS *js);
#ifdef HL_ENABLE_WEB_TIMERS
void hl_js_web_timers_end(HlJS *js, uint64_t tag);
int hl_js_install_web_timers(JSContext *ctx);
#endif
#ifdef HL_ENABLE_ABORT_SIGNAL
int hl_js_task_schedule_abort_timeout(HlJS *js, JSValueConst fn,
                                      uint64_t delay_ms);
#endif
void hl_js_sleep_cancel_pending(HlJS *js);

/* As JS_SetPropertyFunctionList, but every JS_CFUNC_DEF / JS_CFUNC_MAGIC_DEF
 * entry is made with JS_NewCFunction2, so its calls go through the binding
 * dispatcher (QuickJS HULL PATCH 0011: QuickJS instantiates a function list
 * with its own, unmarked constructor). Other entries are defined as
 * JS_SetPropertyFunctionList defines them. 0, or -1 with an exception. */
int hl_js_set_function_list(JSContext *ctx, JSValueConst obj,
                            const JSCFunctionListEntry *tab, int len);

/* ── Instruction budget (runtime.c) ─────────────────────────────────── */

/* (hl_js_budget_arm, which re-arms it at each entry point, is in js.h.) */
/* Throw the instruction-limit interrupt as an uncatchable error: for a C
 * binding whose callback (a SQL UDF, a compute.stream sink) was interrupted
 * and would otherwise report it as an ordinary, catchable error. */
JSValue hl_js_budget_throw(JSContext *ctx);

/* Charge @p units to the run's instruction budget before a C binding does
 * work one call cannot otherwise be charged for (a hash over megabytes, a
 * PBKDF2 derivation): the interrupt handler only counts calls and backward
 * jumps, so a loop of them was not bounded in time. Trips the budget (sticky)
 * when that goes over it; then -1 with the uncatchable interrupt pending,
 * and the binding returns JS_EXCEPTION without doing the work. The Lua twin
 * is lua_hlcharge (runtime/lua/mod_crypto.c crypto_charge). */
int hl_js_budget_charge(JSContext *ctx, uint64_t units);
/* Collect once before a binding retries a call refused at a handle cap
 * (fs.mmap's guard slots, blob handles, kv connections, ws clients, compute
 * buffers): objects the app dropped hold their slots until collected. A full
 * JS_RunGC costs time in proportion to the heap, so it is charged first -
 * one unit per 64 bytes the runtime holds (audit 39: uncharged, a refused
 * call in a loop over a 150k-object heap cost 8.6 ms for ~3,000 units).
 * 0 after the collection, or -1 with the uncatchable interrupt pending and
 * nothing collected. Every retry site goes through this, never a bare
 * JS_RunGC. */
int hl_js_gc_for_retry(JSContext *ctx);
/* A QuickJS runtime whose atom and Map / Set hashes are keyed by a fresh
 * 128-bit secret from hl_cap_crypto_random (QuickJS HULL PATCH 0009,
 * JS_NewRuntimeKeyed; audit 40). NULL when randomness or the allocation
 * fails - the caller fails its init: an unkeyed runtime puts every
 * property name in a bucket known in advance. The main runtime and every
 * worker.dispatch VM are made through this. */
JSRuntime *hl_js_new_runtime_keyed(void);
/* hl_js_budget_charge as an HlFsChargeFn (cap/fs_resolve.h), @p ud the
 * JSContext: for the fs capability's charge scope (mod_fs.c, audit 38). */
int hl_js_fs_charge(void *ud, uint64_t units);

/* Log each argument as one record at @p level, "<tag> <text>": converted,
 * charged, CR / LF escaped (mod_log.c; hull:log and console.*). 0, or -1
 * with an exception pending. */
int hl_js_log_args(JSContext *ctx, int level, const char *file,
                   const char *tag, int argc, JSValueConst *argv);

/* ── Async-op gate (async.c) ────────────────────────────────────────── */

/* Every Hull async op (hull.sleep, db.async, compute.async, gpu.async,
 * worker.dispatch, http.fetch, smtp.send, ...) calls this before it makes its
 * continuation. Refuses - throwing, returns -1 - when the op could not be
 * driven safely: inside middleware (synchronous: an attached op would suspend
 * the connection the rest of the chain still runs on), or while
 * req.multipart() is parked for more body on this request (the op's suspend
 * and the park each take over the connection's state). @p what names the op
 * in the error. */
int hl_js_async_gate(JSContext *ctx, HlJS *js, const char *what);
int hl_js_notification_gate(JSContext *ctx, HlJS *js, const char *what);

/* A resume whose handler has settled while an op of its run (one it did not
 * await) still has the request's connection suspended (life->owner OP, not
 * by the run's hold op): wire the continuations made in this resume
 * (js->last_async_cont) into the run, so the holder completes it - the
 * response is never sent over a live suspension. 1 = deferred (treat the run
 * as still pending), 0 = not. */
int hl_js_run_defer_to_holder(HlJS *js, HlJsRunLink *link, struct HlReqLife *life);
/* The run is over and the only thing holding @p life's connection is a body
 * read it left parked (D1a: "OP, a body read the run left parked"): the read
 * is unregistered and freed, never to resume, and the record is FREE again,
 * so the frame answers. 1 = it dropped one. */
int hl_js_drop_left_read(struct HlReqLife *life);
/* The frame's handler is still pending, and the only continuation it made
 * (js->last_async_cont, nothing unwired before it) is a body read of @p life
 * whose promise no code reacts to (JS_PromiseIsHandled 0; QuickJS patch
 * 0013): the run does not wait on that read (D1a O20), so it is dropped
 * (hl_js_drop_left_read). In a pump (@p in_pump), @p run must be the run's
 * record with no other continuation and no hold. 1 = dropped. */
int hl_js_drop_unwaited_read(HlJS *js, struct HlReqLife *life,
                             const HlJsRunOnce *run, int in_pump);

/* The resume running now stopped at its time limit (answered 503, not 500).
 * Read while its flags are current: the next arm resets them. */
static inline int hl_js_run_hit_limit(const HlJS *js)
{ return js->budget_tripped && js->budget_timed_out && !js->budget_txn_failed; }

/* Record that @p once tripped, if the resume running now did. The FIRST
 * cause is the run's: a later continuation runs under a fresh budget, and its
 * own trip does not change how the run ended (review F2). */
static inline void hl_js_run_mark_tripped(const HlJS *js, HlJsRunOnce *once)
{
    if (!once || !js->budget_tripped || once->tripped) return;
    once->tripped = 1;
    once->timed_out = hl_js_run_hit_limit(js);
}

/* How a run ended, from its own record once it has one (the continuation
 * ending it may run under a fresh budget); a transaction held across a wait
 * comes first, as on a synchronous entry. */
static inline int hl_js_run_once_hit_limit(const HlJS *js, const HlJsRunOnce *once)
{
    if (once && once->txn_held) return 0;
    if (once && once->tripped) return once->timed_out;
    return hl_js_run_hit_limit(js);
}
const char *hl_js_run_once_reason(const HlJS *js, const HlJsRunOnce *once);

/* May this resume's frame answer its request (req_owner.h FrameEnd)? */
struct HlReqLife;
int hl_js_frame_may_send(HlJS *js, struct KlHttpConn *conn,
                         const struct HlReqLife *life);

/* Keel 4.0 request owner integration for an open native response stream. */
int hl_js_hold_open(HlJS *js, struct KlHttpConn *conn,
                    struct KlHttpRequest *req, struct HlReqLife *life);
int hl_js_hold_commit(HlJS *js, struct HlReqLife *life, int clean);
void hl_js_hold_frame_end(HlJS *js, struct HlReqLife *life);
int hl_js_run_end_holder(HlJS *js, struct HlReqLife *life, int ok);
struct HlVmtHttp;
int hl_js_vmt_abandoned(HlJS *js, struct HlReqLife *life,
                        const struct HlVmtHttp *http);
int hl_js_res_stream_finish(struct HlReqLife *life, int ok);

/* A run is about to wait (its handler returned / re-yielded pending with a
 * continuation, or a multipart read re-parks). The creation-time check
 * (hl_js_db_refuse_wait) cannot see a transaction opened AFTER the op was
 * started and before the await: `const p = http.fetch(..);
 * conn.exec("BEGIN"); await p`. If a registry connection is in a
 * transaction now, roll it back, log, and mark @p run (txn_held) so its next
 * resume fails it instead of continuing it, and its @p tag failed so a
 * pending job of it is dropped whenever it is queued (audit 33). 1 = the run
 * is failed. */
int hl_js_run_yield_check(HlJS *js, HlJsRunOnce *run, uint64_t tag);
/* Free the failed-run set (hl_js_free, after the QuickJS runtime). */
void hl_js_run_tags_free(HlJS *js);

/* Audit 31: a transaction found open where code of run @p tag stops - the
 * end of a resume whose continuation no entry waits on (an un-awaited
 * `hull.sleep(5).then(async () => ...)`, an op made by another run's job),
 * or the end of another run's job inside an entry's drain. That code is
 * suspended holding it (or abandoned it), and what runs next - the active
 * entry's own code, another request - would run inside it. Roll it back,
 * log, and mark @p tag failed (hl_js_run_tag_failed), so no later resume of
 * that run continues it. Nothing while the guard is held
 * (hl_db_registry_guard_held: a test case's live transaction). 1 = found. */
int hl_js_run_tag_txn_check(HlJS *js, uint64_t tag);
/* The drain is about to switch from one run's code to another's (a job of
 * another tag, or the end of another run's stretch, back to the active
 * entry): reset the session of every connection used since its last reset
 * (hl_db_registry_guard_stale_txns), so session state - user variables,
 * set_config GUCs, the time zone, a role - never crosses runs (audit
 * convergence §7.1: a request's continuation run in another request's drain
 * read that request's session). The transaction checks above run first, so
 * none is open here but a held test case's (the guard does nothing then).
 * Cheap when nothing was used: each backend's guard returns at once. */
void hl_js_run_session_switch(HlJS *js);
/* (hl_js_entry_end_txn_check, the end of every JS entry, is in js.h.) */
/* 1 when run @p tag held a transaction across a wait (above, or
 * hl_js_run_yield_check): its continuations resume without continuing it. */
int hl_js_run_tag_failed(const HlJS *js, uint64_t tag);

#ifdef HL_ENABLE_EVENT_TARGET
typedef struct HlJsEventOwner {
    uint64_t tag;
    struct HlJsEventOwner *next, **link;
} HlJsEventOwner;
#endif
/* Fail run @p tag outright: its pending and later promise jobs are dropped
 * unrun. For an app.main test.runMain gave up on (runtime.c). */
void hl_js_run_tag_abandon(HlJS *js, uint64_t tag);
/* test.runMain(args?, opts?) (runtime.c, registered by mod_test.c): run the
 * app's app.main once inside the calling test case, ctx.stdout / stderr
 * captured, and return { code, stdout, stderr }. */
JSValue js_test_run_main(JSContext *ctx, JSValueConst this_val,
                         int argc, JSValueConst *argv);
/* 1 when hl_js_run_jobs should hold other runs' jobs back: a registry /
 * db.open connection is in a transaction, the guard is not held, and the
 * run is not over its budget (its jobs are being discarded). */
int hl_js_run_txn_open(HlJS *js);
/* The active run has no job left and a transaction still open while other
 * runs' jobs wait (audit 31): its stretch ended holding it. Roll it back,
 * log, and mark the active run's tag failed, so a resume does not continue
 * it (the park's hl_js_run_yield_check no longer sees the transaction). */
void hl_js_run_txn_hold_end(HlJS *js);

/* Suspend js->active_conn for an attached op - hl_net_op_suspend, after the
 * gate's checks once more: the binding's argument conversions, between the
 * gate and here, can run app code (a getter) that parked a multipart read.
 * Returns -1 (nothing suspended) when it may not. */
struct HlSuspendOp;
int hl_js_op_suspend(HlJS *js, struct HlSuspendOp *op);

/* QuickJS calls the interrupt handler once per JS_INTERRUPT_COUNTER_INIT
 * (10000, quickjs.c) countdown steps - calls and backward jumps - not once
 * per instruction. Each call is charged that much, so max_instructions means
 * what its name says (counted one per call, the default 100M allowed ~10^12
 * steps: a `while (true) {}` held the event loop for hours). */
#define HL_JS_INTERRUPT_WEIGHT 10000

/* Off-heap bytes (HlJS.offheap_gc_debt) wrapped in JS objects between forced
 * full collections (audit 12): WasmBuffer results whose bytes, or whose
 * checked-out WASM instance, QuickJS's malloc counter never sees. */
#define HL_JS_OFFHEAP_GC_DEBT ((size_t)32 * 1024 * 1024)

struct HlReqLife;
/* 0, or -1 with an exception pending (a value could not be made). */
int hl_js_request_install_multipart(JSContext *ctx, JSValue req_obj,
                                    struct KlHttpBodyReader *body_reader,
                                    struct HlReqLife *life, KlHttpConn *conn,
                                    KlHttpRequest *req);

/* db.batch's synchronous-fn checks (mod_db.c), shared with the worker VM's
 * batch (worker_db.c). hl_js_fn_is_async: 1 when @p fn is an async (or
 * async generator) function. hl_js_is_thenable: 1 when @p v is a promise or
 * has a callable `then` (reading it can run a getter). Both 0 when not, -1
 * on an exception. */
int hl_js_fn_is_async(JSContext *ctx, JSValueConst fn);
int hl_js_is_thenable(JSContext *ctx, JSValueConst v);

/* Make the four code-compiling constructors unreachable from script. Deleting
 * the `Function` global is not enough: (() => 0).constructor is Function, and
 * the async / generator / async-generator prototypes reach their own
 * constructors the same way, each of which compiles a string into code. Each
 * prototype's `constructor` is replaced by a non-writable, non-configurable
 * stub with the same name that throws. Returns 0, or -1 if it could not. Used
 * by the main runtime and the worker VMs. */
int hl_js_poison_code_constructors(JSContext *ctx);

/* Freeze the standard intrinsics + lock the standard globals before any app
 * code runs (audit 18, runtime/js/harden.c). Fatal on failure. */
int hl_js_harden_intrinsics(JSContext *ctx);

/* Freeze a Hull-owned object and what its own properties reach (stops at
 * non-extensible objects; does not follow [[Prototype]]). 0 / -1. */
int hl_js_freeze_value(JSContext *ctx, JSValueConst v);
/* app.transform for a manifest declaring hull/build-plugin (build_plugin.c):
 * evaluates the stdlib's hull/_build_plugin.js and calls it with @p app and
 * the channel. 0, or -1 with an exception pending. */
int hl_js_install_app_transform(JSContext *ctx, JSValueConst app);
/* The stub runner test.runTransform calls (hull:_build_plugin's return), or
 * undefined when the app is not a build plugin. */
JSValue hl_js_transform_stub(JSContext *ctx);
/* JS_SetModuleExport of a frozen value (a native module's export object is
 * shared by app code and the stdlib). Exports undefined if freezing fails. */
int hl_js_export_frozen(JSContext *ctx, JSModuleDef *m, const char *name,
                        JSValue val);
/* A js_malloc'd, NUL-terminated copy of an embedded stdlib module's source
 * with the footer that freezes its exports appended (*out_len excludes the
 * NUL). NULL with an exception pending on failure. */
char *hl_js_stdlib_source_frozen(JSContext *ctx, const char *module_name,
                                 const char *src, size_t len, size_t *out_len);
/* JS_SetClassProto of a frozen prototype (shared by every instance). */
void hl_js_set_class_proto_frozen(JSContext *ctx, JSClassID id, JSValue proto);

/* Reserve globalThis.__hull_manifest (mod_app.c): a non-configurable getter
 * onto HlJS.manifest, defined before any app code runs. 0 / -1. */
int hl_js_define_manifest_global(JSContext *ctx);

/* The runtime's internal store (HlJS.internals, runtime.c): a prototype-less
 * object held in C, never reachable from script, holding the tables app.*
 * registration fills and the wiring reads - __hull_routes, __hull_route_defs,
 * __hull_middleware, __hull_post_middleware, __hull_timers,
 * __hull_timer_defs, __hull_ws_defs, __hull_sse_defs, __hull_main,
 * __hull_app_ref, __hull_test_state. They were globals: app code could
 * define them itself and have routes or timers wired without declaring the
 * modules (audit 15). The Lua runtime keeps them in the registry. Main VM
 * only (not a worker context). A new reference; undefined before init. */
JSValue hl_js_internals(JSContext *ctx);

/* Free req->ctx (a middleware's req.ctx, or a test dispatch's JSON) and
 * clear it, and any ctx an earlier request on the same connection slot left
 * tracked (dispatch.c). Idempotent. */
void hl_js_req_ctx_free(HlJS *js, KlHttpRequest *req);

/* Read an optional integer option obj[key] (audit 23). 1 = present (*out
 * set), 0 = absent / undefined (*out untouched), -1 = an exception is
 * pending: a throwing getter, a valueOf that throws, or the uncatchable
 * budget interrupt. A binding must return JS_EXCEPTION on -1 - carrying on
 * with a default left the exception pending while the call proceeded. */
static inline int hl_js_opt_int64(JSContext *ctx, JSValueConst obj,
                                  const char *key, int64_t *out)
{
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    if (JS_IsException(v)) return -1;
    if (JS_IsUndefined(v)) return 0;
    int64_t n;
    int rc = JS_ToInt64(ctx, &n, v);
    JS_FreeValue(ctx, v);
    if (rc < 0) return -1;
    *out = n;
    return 1;
}

/* As hl_js_opt_int64, with JS_ToInt32's (modular) conversion. */
static inline int hl_js_opt_int32(JSContext *ctx, JSValueConst obj,
                                  const char *key, int32_t *out)
{
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    if (JS_IsException(v)) return -1;
    if (JS_IsUndefined(v)) return 0;
    int32_t n;
    int rc = JS_ToInt32(ctx, &n, v);
    JS_FreeValue(ctx, v);
    if (rc < 0) return -1;
    *out = n;
    return 1;
}

/* As hl_js_opt_int32, with JS_ToUint32's conversion. */
static inline int hl_js_opt_uint32(JSContext *ctx, JSValueConst obj,
                                   const char *key, uint32_t *out)
{
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    if (JS_IsException(v)) return -1;
    if (JS_IsUndefined(v)) return 0;
    uint32_t n;
    int rc = JS_ToUint32(ctx, &n, v);
    JS_FreeValue(ctx, v);
    if (rc < 0) return -1;
    *out = n;
    return 1;
}

/* obj[key] converted with JS_ToUint32 whether present or not (undefined
 * converts to 0). 0, or -1 with the exception pending (audit 23). */
static inline int hl_js_get_uint32(JSContext *ctx, JSValueConst obj,
                                   const char *key, uint32_t *out)
{
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    if (JS_IsException(v)) return -1;
    int rc = JS_ToUint32(ctx, out, v);
    JS_FreeValue(ctx, v);
    return rc < 0 ? -1 : 0;
}

/* An array's length, saturated to [0, INT32_MAX]: 0, or -1 with the
 * exception pending - a Proxy's length trap is app code (audit 23). Read
 * as JS_ToInt32 it wrapped: a length in [2^31, 2^32) went negative and
 * 2^32 + 1 read as 1, so a caller's cap never saw it (audit 24). Callers
 * clamp to their own maximum, so a saturated length is refused or capped,
 * never wrapped. */
static inline int hl_js_get_length32(JSContext *ctx, JSValueConst arr,
                                     int32_t *out)
{
    *out = 0;
    JSValue v = JS_GetPropertyStr(ctx, arr, "length");
    if (JS_IsException(v)) return -1;
    int64_t n = 0;
    int rc = JS_ToInt64(ctx, &n, v);
    JS_FreeValue(ctx, v);
    if (rc < 0) return -1;
    *out = n < 0 ? 0 : n > INT32_MAX ? INT32_MAX : (int32_t)n;
    return 0;
}

/* As hl_js_opt_int64, for a double option. */
static inline int hl_js_opt_float64(JSContext *ctx, JSValueConst obj,
                                    const char *key, double *out)
{
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    if (JS_IsException(v)) return -1;
    if (JS_IsUndefined(v)) return 0;
    double n;
    int rc = JS_ToFloat64(ctx, &n, v);
    JS_FreeValue(ctx, v);
    if (rc < 0) return -1;
    *out = n;
    return 1;
}

/* An optional boolean option (audit 23): 1 / 0 = its truthiness (absent is
 * 0), -1 = the getter threw. */
static inline int hl_js_opt_bool(JSContext *ctx, JSValueConst obj,
                                 const char *key)
{
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    if (JS_IsException(v)) return -1;
    int b = JS_ToBool(ctx, v);
    JS_FreeValue(ctx, v);
    return b;
}

#ifdef HL_ENABLE_TEXT_ENCODER
int hl_js_install_text_encoder(JSContext *ctx);
#endif
#ifdef HL_ENABLE_TEXT_DECODER
int hl_js_install_text_decoder(JSContext *ctx);
#endif

#endif /* HL_RUNTIME_JS_INTERNAL_H */
