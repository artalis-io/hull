/*
 * internal.h - private cross-file declarations for Lua runtime
 *
 * Shared declarations for runtime.c / dispatch.c / routes.c / timers.c /
 * ws.c / sse.c after the runtime.c god-module was split. Each of those
 * files used to live in a single TU and freely called static helpers
 * from a sibling section; here we surface only the symbols that now
 * need to cross the new file boundaries.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_RUNTIME_LUA_INTERNAL_H
#define HL_RUNTIME_LUA_INTERNAL_H

#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <stdint.h>
#include "hull/runtime/lua.h"
#include "hull/cap/types.h"   /* HlKV for worker dispatch op */
#include "hull/shared/offheap.h"   /* HlOffheapHold */
#include "hull/limits/core.h" /* HL_WORKER_ERR_SIZE */

/* INV-19: the Lua twins of hl_js_async_track & co (runtime/js/internal.h). */
struct HlAsyncCtx;
struct HlAsyncTeardown;
void hl_lua_async_track(HlLua *lua, struct HlAsyncCtx *actx);
void hl_lua_teardown_link(HlLua *lua, struct HlAsyncTeardown *node);
void hl_lua_teardown_link_unowned(HlLua *lua, struct HlAsyncTeardown *node);
struct HlReqLife;
void hl_lua_req_commit_hangup(HlLua *lua, struct HlReqLife *life);
#include "lua.h"
#include <sh_arena.h>

/* Forward declarations to keep internal.h small. */
typedef struct HlAsyncCtx     HlAsyncCtx;
typedef struct HlAllocator    HlAllocator;
typedef struct KlHttpServer       KlHttpServer;
typedef struct KlAsyncOp      KlAsyncOp;
typedef struct HlAsyncBackendPool HlAsyncBackendPool;

/* ── Internal op structs (moved from public lua.h, roadmap item J) ── */

/* Per-timer context. Allocated by app.every/app.daily registration. */
typedef struct HlLuaTimer {
    struct HlLua *lua;
    int         handler_id;    /* index into __hull_timers */
    int64_t     interval_ms;   /* repeat interval (or recomputed for daily) */
    int64_t     timer_id;      /* HlAsyncBackend->timer_add return, for cancellation */
    int         daily;         /* 1 = daily timer */
    int         localtime;     /* 1 = local time, 0 = UTC */
    int         hour;          /* for daily: target hour */
    int         minute;        /* for daily: target minute */
    int         in_flight;     /* 1 = callback currently running (async) */
} HlLuaTimer;

/* Worker dispatch operation - runtime-specific, submitted to thread pool. */
typedef struct HlLuaWorkerDispatchOp {
    HlAsyncCtx   *async_ctx;
    HlAllocator  *alloc;
    KlHttpServer     *server;

    /* Input (deep-copied, owned) */
    uint8_t      *bytecode;
    size_t        bytecode_len;
    HlKV         *ctx_kvs;
    int           ctx_count;

    /* The app's own limits, applied to the worker VM (0 = none), and
     * whether it declared hull/db (the worker `db` global). */
    size_t        mem_limit;
    int64_t       max_instructions;
    int           with_db;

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
    int           result_kind;       /* 0=nil,1=bool,2=int,3=double,4=text,5=table */
    int64_t       result_int;
    double        result_double;
    int           result_bool;
    char         *result_str;        /* owned */
    size_t        result_str_len;
    HlKV         *result_kvs;        /* owned, for table result */
    int           result_count;

    int           error;
    char          error_msg[HL_WORKER_ERR_SIZE];
    int           cancelled;
} HlLuaWorkerDispatchOp;

/* Submit a worker.dispatch operation to the thread pool.
 * Returns 0 on success, -1 on error. */
int hl_lua_worker_dispatch_submit(HlAsyncBackendPool *pool,
                                   HlLuaWorkerDispatchOp *op);

/* Free resources owned by a dispatch op (bytecode, kvs, result). */
void hl_lua_worker_dispatch_op_free(HlLuaWorkerDispatchOp *op);

/* Free dispatch op struct and all owned data (for use as free_driver). */
void hl_lua_worker_dispatch_op_free_all(void *ptr);

/* KlAsyncOp on_cancel handler for worker.dispatch operations. */
void hl_lua_worker_dispatch_cancel(KlAsyncOp *op, void *user_data);

/* Wire db.* module into worker Lua VMs. Call during runtime init. */
#ifdef HL_ENABLE_DB
void hl_lua_worker_db_init(void);
#endif

/* Forward declaration for Keel WS server connection (avoid pulling
 * <keel/websocket_server.h> into every TU that just needs to call
 * an on_* trampoline). */
struct KlWsServerConn;

/* Forward struct types used across files */
typedef struct HlLuaWsRoute HlLuaWsRoute;
typedef struct HlLuaSseRoute HlLuaSseRoute;
struct HlLuaWsRoute {
    HlLua *lua;
    int     on_open_id;
    int     on_message_id;
    int     on_close_id;
    char    path[256];
};
struct HlLuaSseRoute {
    HlLua *lua;
    int     handler_id;
    char    path[256];   /* Keel stores the route pattern pointer: Hull owns it */
};

/* Clamp int64_t instruction count to int for lua_sethook */

/* ── Promoted: defined in runtime.c, used in dispatch.c/timers.c/ws.c/sse.c
 * Lua instruction-count hook (gas metering). */
void hl_lua_instruction_hook(lua_State *L, lua_Debug *ar);

/* The instruction budget (budget.c). install: once per VM - registers @p b
 * and replaces pcall / xpcall with versions that do not swallow a trip.
 * arm: at each entry point, on the thread about to run - resets the budget
 * to @p limit (0 = none). tripped: whether the current run went over. */
void hl_lua_budget_install(lua_State *L, HlLuaBudget *b);
void hl_lua_budget_arm(lua_State *thread, HlLuaBudget *b, int64_t limit,
                       uint32_t run_ms);
int  hl_lua_budget_tripped(lua_State *L);
/* The trip's message: "instruction limit exceeded", or
 * HL_RUN_TIME_LIMIT_MSG when the run's wall-clock deadline passed. */
const char *hl_lua_trip_reason(const HlLuaBudget *b);
/* Raise the trip's error. The message is a string made at install, so the
 * raise allocates nothing (budget.c explains why that matters). */
int  hl_lua_budget_raise(lua_State *L);
/* Charge @p units of C work straight to the run's budget and check its
 * deadline, WITHOUT raising: for a cap loop a binding cannot longjmp out of
 * (compute.stream's chunks). Returns 1 once the run is tripped; the binding
 * cleans up and then calls hl_lua_budget_raise. 0 on a VM with no budget. */
int  hl_lua_budget_charge(lua_State *L, int64_t units);
/* hl_lua_budget_charge as an HlFsChargeFn (cap/fs_resolve.h), @p ud the
 * lua_State: for the fs capability's charge scope (mod_fs.c, audit 38). */
int  hl_lua_fs_charge(void *ud, uint64_t units);

/* The stored manifest (registry "__hull_manifest") as JSON, encoded in C with
 * raw accessors - what the build signs and --verify-sig compares
 * (manifest_json.c). 0 with *out malloc'd, or -1. */
int hl_lua_manifest_json(lua_State *L, char **out, size_t *out_len);

/* Arm the runtime's budget on @p thread for a new run. */
/* A new run also starts with an empty scratch arena: only the HTTP entry
 * points used to reset it, so ws / ws-client / app.main / async-resumed
 * code filled it for good, and http.fetch then dropped headers it could not
 * copy (an Authorization lost). Every entry point arms the budget, so this
 * is the one place none can miss. No run reads scratch data across a yield
 * (another request's dispatch resets it meanwhile already). */
/* The run's wall-clock deadline is armed with the budget (cap/run_watchdog.h):
 * app.main's own runs get the HL_RUN_MAIN default, every other one
 * HL_RUN_ENTRY. The tool VM has none. */
#define HL_LUA_RUN_MS(lua, kind)                                              \
    ((lua)->run_watch_on ? hl_run_watchdog_limit_ms(kind) : 0u)
#define HL_LUA_ARM_KIND(lua, thread, kind) do {                               \
        (lua)->run_kind = (int)(kind);                                        \
        hl_lua_budget_arm((thread), &(lua)->budget, (lua)->max_instructions,  \
                          HL_LUA_RUN_MS((lua), (kind)));                      \
        if ((lua)->scratch) sh_arena_reset((lua)->scratch);                   \
    } while (0)
#define HL_LUA_ARM(lua, thread) HL_LUA_ARM_KIND((lua), (thread), HL_RUN_ENTRY)

/* Keep the value at `idx` reachable until the binding returns, by storing it
 * in the anchor table at absolute index `anchor` (a lua_newtable the binding
 * made first). For a pointer taken from a value that is then popped
 * (lua_tolstring, a buffer view, an image's pixels): a number converted in
 * place, or an __index result, has no other reference, and GC during the
 * rest of the parse freed what the pointer still named. */
static inline void hl_lua_anchor(lua_State *L, int anchor, int idx)
{
    idx = lua_absindex(L, idx);
    lua_pushvalue(L, idx);
    lua_rawseti(L, anchor, (lua_Integer)lua_rawlen(L, anchor) + 1);
}

/* Every binding that suspends the running coroutine calls this before it
 * arms anything (allocates an op, submits, suspends): its continuation will
 * resume lua->active_co, and lua_yieldk only raises after the op is armed.
 * Raises unless L is the coroutine the runtime drives and can yield - so not
 * while a module loads, in a C callback (string.gsub, table.sort), or in a
 * coroutine the app made - or while a transaction is open. Call it AFTER the
 * arguments and options are read, with no app code between it and the arm:
 * an opts __index, a __tostring or a __gc finalizer (any Lua allocation can
 * run one) is app code that can BEGIN a transaction after an earlier check
 * (audit 15). Defined in async.c. */
int hl_lua_check_can_wait(lua_State *L, const char *what);

/* The same test without raising: 1 when hl_lua_check_can_wait would pass.
 * For a binding that must free what it copied before it raises. */
int hl_lua_can_wait(lua_State *L);

/* Wrap coroutine.resume / coroutine.close / coroutine.wrap so they refuse a
 * coroutine the runtime has parked on a Hull operation, or one that yielded
 * inside a transaction in another run; coroutine.yield records the latter
 * (async.c, audit 35). */
void hl_lua_guard_coroutine_lib(lua_State *L);

/* Called first by every binding continuation (the lua_KFunction of a
 * lua_yieldk): 1 when this is the runtime's own resume of the wait, which
 * may read the kctx; 0 otherwise - the continuation must then raise without
 * touching kctx, which may be freed (audit 33). Consumes the mark. */
int hl_lua_async_k_ok(lua_State *L);

/* The status to act on after a runtime lua_resume of @p co: a LUA_YIELD
 * that no Hull operation caused (a bare coroutine.yield()) becomes
 * LUA_ERRRUN, with the coroutine closed and a message on its top.
 * @p from is the resumer - the same state the lua_resume was given: closing
 * the coroutine runs its __close handlers, and lua_closethread takes the C
 * call depth from @p from and hands it their unreported work (Lua patch
 * 0004). NULL reset the depth to 0 and dropped the work, so a task spawned
 * inline (hull._spawn, tui.async) whose __close spawned another dying task
 * nested C frames with no limit until the native stack overflowed, and each
 * closed task's handlers ran up to a hook stride uncharged (audit 39). */
int hl_lua_resume_status(lua_State *co, lua_State *from, int status);

/* Mark @p co abandoned (async.c): a wait it is parked on that completes or
 * is cancelled later ends it without resuming it, and coroutine.resume /
 * close refuse it. For an app.main test.run_main gave up on (runtime.c);
 * the caller keeps @p co referenced, since its continuation still names it. */
void hl_lua_async_abandon(lua_State *co);
/* The same for a main test.run_main gave up on: its registry ref is handed
 * to its pending continuation, which releases it (audit 45). */
void hl_lua_async_abandon_owned(lua_State *co);

/* test.run_main(args?, opts?) (runtime.c, registered by mod_test.c): run the
 * app's app.main once inside the calling test case, ctx.stdout / stderr
 * captured, and return { code, stdout, stderr }. */
int hl_lua_test_run_main(lua_State *L);

/* Start an event-loop entry protected (runtime.c): a new coroutine holding
 * the handler from registry table @p table at @p handler_id, then the
 * arguments @p push builds on the (main) state it is given - all under one
 * lua_pcall, so a memory error fails this entry, not the process. Returns
 * the coroutine (anchored by *thread_ref) with handler + *nargs arguments on
 * it, or NULL (logged; nothing to clean up). @p push returns its count. */
typedef int (*HlLuaPushArgs)(lua_State *L, void *ud);
lua_State *hl_lua_entry_prepare(HlLua *lua, const char *table, int handler_id,
                                HlLuaPushArgs push, void *ud,
                                int *thread_ref, int *nargs);

/* The text of the error value at `idx` on `from`, into `buf` (always
 * returned, always terminated). A string or number as is; anything else
 * through a protected tostring on the main state, so an error object with
 * __tostring reads as its message. lua_tostring returns NULL for those, which
 * printed "(unknown)" or reached a "%s" as NULL. Never lua_tostring of a
 * number: that converts it in place, an allocation that can raise outside a
 * protected call (audit 51). `lua` may be NULL (a worker VM): a value that is
 * neither then reads "(<type> error value)". Defined in runtime.c. */
const char *hl_lua_error_text(HlLua *lua, lua_State *from, int idx,
                              char *buf, size_t size);

/* The number at `idx` as Lua's tostring writes it, into `buf`, without
 * touching the stack. Defined in runtime.c. */
void hl_lua_number_text(lua_State *L, int idx, char *buf, size_t size);

/* hull.async(fn): spawn a detached coroutine on the event loop (async.c).
 * Shared by the `hull` global and hull.tui's `tui.async` alias. */
int lua_hull_spawn(lua_State *L);

/* hull._task (stdlib-only): spawn(fn) runs fn as a detached entry of its own
 * on a later loop turn (async.c). hl_lua_tasks_free releases the tasks that
 * never ran (hl_lua_free). */
int luaopen_hull_task(lua_State *L);
void hl_lua_tasks_free(HlLua *lua);

/* ── Promoted: defined in timers.c, used in routes.c (initial schedule
 * during wire_routes_server) and from within timers.c itself. */
int64_t hl_compute_daily_delay_ms(int hour, int minute, int use_local);
void hl_lua_timer_trampoline(void *user_data);
int hl_lua_track_timer(HlLua *lua, void *timer);

/* ── Promoted: defined in ws.c, used in routes.c (kl_ws_server_config
 * wiring during wire_routes_server). */
void hl_lua_ws_on_open(struct KlWsServerConn *ws_conn, void *user_data);
void hl_lua_ws_on_message(struct KlWsServerConn *ws_conn, const char *data,
                          size_t len, int is_binary, void *user_data);
void hl_lua_ws_on_close(struct KlWsServerConn *ws_conn, uint16_t code,
                        const char *reason, size_t reason_len,
                        void *user_data);

/* ── Promoted: defined in sse.c, used in routes.c (kl_http_server_route for
 * SSE endpoints during wire_routes_server). */
void hl_lua_sse_handler(struct KlHttpRequest *req, struct KlHttpResponse *res,
                        void *user_data);

/* ── Promoted: defined in routes.c, used elsewhere if route/alloc tracking
 * is needed. Currently only routes.c uses them, but keep declarations
 * here so future split files can reuse without re-introducing dupes. */
int hl_lua_track_route(HlLua *lua, void *route);
/* Free an HlLuaRoute and everything it owns (multipart config, method /
 * pattern copies). NULL-safe. Defined in runtime.c (always linked). */
void hl_lua_route_destroy(HlLua *lua, HlLuaRoute *route);
int hl_lua_track_alloc(HlLua *lua, void ***arr, size_t *count,
                       size_t *cap, void *ptr);

/* Retrieve the HlLua owner from the Lua registry (__hull_lua). Defined in
 * bindings.c; shared with bindings_response.c (the res:* helpers). */
HlLua *get_hl_lua_from_L(lua_State *L);

/* ── Defined in mod_request.c, called from bindings.c + modules.c. */
struct KlHttpBodyReader;
/* Register HlMpIter / HlMpPart / HlMpChunks metatables (once per VM). */
void hl_lua_request_register(lua_State *L);
/* Install `req.multipart` closure on the request table at -1 when the
 * route was registered with kl_http_server_route_streaming. No-op for
 * non-streaming routes (body_reader is not a multipart wrapper). */
struct HlReqLife;
void hl_lua_request_install_multipart(lua_State *L, HlLua *lua,
                                      struct KlHttpBodyReader *body_reader,
                                      struct HlReqLife *life, KlHttpConn *conn);


/* ── Chunk names ──────────────────────────────────────────────────
 *
 * Mark a chunkname as a FILE name with a leading "@". Lua then renders
 * errors as "name:line:" instead of [string "name"]:line:, and
 * luaO_chunkid truncates an over-long name from the FRONT, keeping the
 * tail - the part that identifies the module. Without the marker the
 * name is a "string source", rendered in brackets and truncated from
 * the back, so a long path or a deep module name loses exactly the
 * identifying part.
 *
 * Returns @p buf, or @p name unchanged when the marker would not fit
 * (which is only ever the previous behaviour).
 */
static inline const char *hl_lua_chunkname(char *buf, size_t n,
                                           const char *name)
{
    int len = snprintf(buf, n, "@%s", name);
    if (len > 0 && (size_t)len < n) return buf;
    return name;
}

/* require() for the runtime's own C code (mod_fs.c): the same lookup as the
 * `require` global, without the caller checks that refuse undeclared and
 * internal modules to app code - a C caller has no Lua frame to check. */
int hl_lua_require_trusted(lua_State *L);

/* app.transform for a manifest declaring hull/build-plugin (build_plugin.c):
 * hands the stdlib's hull._build_plugin the live `app` and the channel. */
void hl_lua_install_app_transform(lua_State *L);
/* Push the stub runner test.run_transform calls (hull._build_plugin's
 * return): 1, or 0 with nothing pushed when the app is not a build plugin. */
int hl_lua_push_transform_stub(lua_State *L);

/* Pushes app code's read-only view of the table at @p idx (readonly_view.c,
 * audit 43): reads go through to it, writes raise, nested tables read through
 * it are views too, one view per table per VM. A non-table, or a view, is
 * pushed as it is. The untrusted `require` hands app code a view of every
 * stdlib module, and the app's `hull` global is a view; the stdlib keeps the
 * real tables. */
void hl_lua_push_readonly(lua_State *L, int idx);

/* hull._readonly (stdlib-only): view(t). */
int luaopen_hull_readonly(lua_State *L);

/* on_complete hook (HlLua::active_on_complete) that ends a request life
 * (shared/req_life.h): the handler that owned it has finished, failed, or
 * was cancelled because the client went away. */
void hl_lua_req_life_end_cb(struct HlLua *lua, void *life);

/* req.ctx carried from a middleware stage to the next stage / the handler
 * (bindings.c): kept under the request's address in one registry table,
 * with req->ctx == &hl_lua_req_ctx_marker saying the request has one.
 * _store (may raise) keeps the table at @p idx for @p req; _drop (never
 * raises) forgets it. */
struct HlReqCtx;
struct KlHttpRequest;
extern const char       hl_lua_req_ctx_key;
extern struct HlReqCtx  hl_lua_req_ctx_marker;
/* Registry key set (true) in the tool VM only: the VM that loads the CLI
 * plugins (stdlib/cli/lua) and may require them by name. */
#define HL_LUA_TOOL_VM_KEY "__hull_tool_vm"

void hl_lua_req_ctx_store(lua_State *L, struct KlHttpRequest *req, int idx);
void hl_lua_req_ctx_drop(lua_State *L, const struct KlHttpRequest *req);
/* Forget whatever req->ctx carries (dispatch.c). Never raises. Called once
 * the request's req table is built, or once a middleware answered it. */
void hl_lua_free_req_ctx(struct HlLua *lua, struct KlHttpRequest *req);

/* The chunkname for an APP file loaded from disk. A chunkname starting with
 * "hull." is what marks the stdlib (hl_lua_source_is_stdlib), and a dev-mode
 * path is app-relative with its "./" collapsed, so `require("./hull.evil")`
 * named its chunk "@hull.evil.lua" and ran with stdlib privilege. Such a path
 * keeps an explicit "./". On failure returns a name that is never stdlib. */
static inline const char *hl_lua_app_chunkname(char *buf, size_t n,
                                               const char *path)
{
    int spoof = strncmp(path, "hull.", 5) == 0;
    int len = snprintf(buf, n, spoof ? "@./%s" : "@%s", path);
    if (len > 0 && (size_t)len < n) return buf;
    return "=app";
}

/* ── Chunk-source namespace test (mod_db.c, mod_fs.c) ─────────────
 *
 * Lua's `ar.source` carries the chunkname VERBATIM, including the
 * leading marker: "@" for a file, "=" for a literal, none for a
 * string source. (Only `short_src` renders it for display.) Modules
 * are loaded with an "@" marker so errors read "name:line:" rather
 * than [string "name"]:line:, so a raw strncmp against "hull." would
 * no longer match the stdlib - and the callers below use that test to
 * decide whether _hull_* internal tables may be touched, and whether a
 * require came from user code. Skip the marker first.
 */
static inline int hl_lua_source_is_stdlib(const char *source)
{
    if (!source) return 0;
    if (*source == '@' || *source == '=') source++;
    if (strncmp(source, "hull.", 5) != 0) return 0;
    /* A stdlib chunk is named by its dotted module name ("@hull.web.csrf"),
     * never by a path. A path-derived name that happens to start "hull." -
     * a file under a relative app directory called "hull.evil", loaded as
     * "@hull.evil/tests/test_x.lua" by `hull test hull.evil` - is app code
     * (audit 42): every loader of an app file names it so it cannot start
     * "hull." (hl_lua_app_chunkname, the "./" entry / test-file prefix), and
     * this is the second line behind them. */
    return strchr(source, '/') == NULL && strchr(source, '\\') == NULL;
}

/* Keel 4.0 request owner integration for an open native response stream. */
struct HlReqLife;
struct KlHttpConn;
struct KlHttpRequest;
int hl_lua_hold_open(HlLua *lua, struct KlHttpConn *conn,
                     struct KlHttpRequest *req, struct HlReqLife *life);
int hl_lua_hold_commit(HlLua *lua, struct HlReqLife *life, int clean);
void hl_lua_hold_frame_end(HlLua *lua, struct HlReqLife *life);
int hl_lua_run_end_holder(HlLua *lua, struct HlReqLife *life, int ok);
struct HlVmtHttp;
int hl_lua_vmt_abandoned(HlLua *lua, struct HlReqLife *life,
                         const struct HlVmtHttp *http);
int hl_lua_res_stream_finish(struct HlReqLife *life, int ok);

#endif /* HL_RUNTIME_LUA_INTERNAL_H */
