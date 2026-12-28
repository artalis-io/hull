/*
 * runtime/lua.h - Lua 5.4 runtime for Hull
 *
 * Manages Lua VM lifecycle: init, sandbox, module loader, and request dispatch.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_RUNTIME_LUA_H
#define HL_RUNTIME_LUA_H

#include <stddef.h>
#include <stdint.h>
#include "hull/limits/runtime.h"  /* transitively pulls in core.h */
#include "hull/runtime.h"
#include "hull/cap/types.h"
#include "hull/cap/run_watchdog.h"
#include "hull/shared/dispatch_meter.h" /* HlMeterMark */
#include "hull/shared/res_base.h" /* HlResBaseList */

/* Forward declarations */
typedef struct lua_State lua_State;
typedef struct KlHttpRequest KlHttpRequest;
typedef struct KlHttpResponse KlHttpResponse;
typedef struct KlHttpRouter KlHttpRouter;
typedef struct KlHttpServer KlHttpServer;
typedef struct KlHttpConn KlHttpConn;
typedef struct KlAsyncOp KlAsyncOp;
typedef struct SHArena SHArena;
typedef struct HlToolUnveilCtx HlToolUnveilCtx;
typedef struct HlAsyncCtx HlAsyncCtx;

/*
 * HlLuaTimer + HlLuaWorkerDispatchOp moved to
 * src/hull/runtime/lua/internal.h as part of architectural roadmap
 * item J - they're Hull-internal op structs that no external consumer
 * references.
 */

/* The instruction budget of one VM, charged by every thread's count hook
 * and re-armed at each entry point (runtime/lua/budget.c). */
/* One binding call in progress under the dispatcher (budget.c): the thread
 * it runs on, that thread's innermost error handler when it started (an
 * error thrown to that handler unwinds it), and the clock, excluded-time
 * and charge readings it started with. */
typedef struct HlLuaMeterFrame {
    lua_State  *L;
    const void *ej;
    HlMeterMark mark;   /* clock, excluded time, CPU time */
    uint64_t    m0;     /* charged + lua_hlpending(L) */
} HlLuaMeterFrame;

/* Binding calls measured at once. A call nested deeper (binding -> script
 * -> binding ... past this depth) is not measured; it is charged
 * HL_LUA_METER_DEEP_UNITS before it runs instead (C audit L18), so the
 * depth is no way to run bindings free. */
#define HL_LUA_METER_DEPTH 32
/* 1 ms at the measured rate of hull/shared/work_charge.h (64 units / us). */
#define HL_LUA_METER_DEEP_UNITS 65536

typedef struct HlLuaBudget {
    int64_t limit;      /* 0 = none */
    int64_t used;
    int     tripped;    /* sticky until re-armed */
    int     timed_out;  /* the trip was the run's wall-clock deadline */
    HlRunWatch *watch;  /* the VM's run watchdog (cap/run_watchdog.h) */
    /* The binding dispatcher (shared/dispatch_meter.h): every unit ever
     * charged (never re-armed, so a nested run cannot make it go back), and
     * the binding calls in progress. */
    uint64_t        charged;
    int             meter_off;   /* the tool VM: bindings registered plain */
    HlMeterState    meter;       /* mode + CPU reference (hl_meter_settle) */
    int             nframes;
    HlLuaMeterFrame frames[HL_LUA_METER_DEPTH];
    /* test.run_main in progress (audit 45): every arm adds what the run
     * before it used to *sink (main runs inside the calling case, and
     * several stretches can run between two of the wait's reads), and
     * holds the new run to what the case has left - sink_cap instructions
     * in all (0 = no count limit) and the case's deadline (monotonic ms,
     * 0 = none). NULL outside test.run_main. */
    int64_t        *sink;
    int64_t         sink_cap;
    uint64_t        sink_deadline;
} HlLuaBudget;

/* Register binding functions through the dispatcher (budget.c): as
 * luaL_setfuncs / lua_pushcclosure, but each function is a closure that
 * measures its call and charges the run for it. On a VM with no budget
 * (the tool VM before install) they are plain registrations. __gc and
 * __close entries are never wrapped: finalizers run at collection, in
 * whatever run that is. At most 2 upvalues are wrapped. */
struct luaL_Reg;
void hl_lua_setfuncs(lua_State *L, const struct luaL_Reg *l, int nup);
void hl_lua_pushcclosure(lua_State *L, int (*fn)(lua_State *L), int n);
#define hl_lua_pushcfunction(L, f) hl_lua_pushcclosure((L), (f), 0)
/* 1 when the value at @p idx is a dispatched binding (tests, lint). */
int hl_lua_is_dispatched(lua_State *L, int idx);
#define hl_lua_newlib(L, l)                                                  \
    (lua_createtable((L), 0, (int)(sizeof(l) / sizeof((l)[0]) - 1)),         \
     hl_lua_setfuncs((L), (l), 0))

/* ── Configuration ──────────────────────────────────────────────────── */

typedef struct {
    size_t  max_heap_bytes;       /* Lua heap limit (default: 64 MB) */
    int     sandbox;              /* 1 = sandbox (default), 0 = full access */
    int64_t max_instructions;     /* 0 = unlimited (default: 100M) */
} HlLuaConfig;

/* Sensible defaults */
#define HL_LUA_CONFIG_DEFAULT {                      \
    .max_heap_bytes   = HL_LUA_DEFAULT_HEAP,         \
    .sandbox          = 1,                           \
    .max_instructions = HL_DEFAULT_INSTRUCTIONS,     \
}

/* ── Runtime context ────────────────────────────────────────────────── */

/*
 * Stability: Tier 4 (internal - see docs/stability.md). All fields below
 * `base` are Hull-internal implementation detail; the layout may change
 * in any release. External code must reach HlLua only via:
 *   - the lifecycle functions (hl_lua_init / _free / _load_app)
 *   - the runtime vtable (rt->vt->...)
 *   - the public `base` field (HlRuntime, Tier-2 stable)
 *
 * The struct stays in this public header for now so app_context.c and
 * tool.c can stack-allocate it; that storage strategy is itself Tier 4
 * and may move to a heap factory (hl_lua_create()) post-v0.1.0.
 */
typedef struct HlLua {
    HlRuntime       base;          /* vtable + shared capabilities - Tier 2 */

    lua_State      *L;

    /* Lua sub-limit tracking */
    size_t          mem_used;
    size_t          mem_limit;
    /* OWNED WasmBuffer bytes the VM's userdata hold off the Lua heap (server
     * allocator), capped at mem_limit (hl_wasm_buffer_account, audit 18),
     * and the copies in-flight compute.async / gpu.async ops, compute.stream
     * and the GPU image pins hold (HlOffheapHold, shared/offheap.h, audit 20). */
    size_t          wasm_buf_bytes;
    /* What in-flight db.async results and worker.dispatch return values
     * hold off the heap, copied on the pool threads (HlOffheapShared,
     * shared/offheap.h, audit 23). Atomic access only. */
    size_t          async_result_bytes;
    size_t          watched_req_notifications; /* active or scheduled callbacks */
    int64_t         max_instructions;  /* 0 = no limit */
    HlLuaBudget     budget;            /* shared by all threads of L */
    int             run_kind;          /* HlRunKind of the run armed last:
                                          a continuation keeps it, so the
                                          resume gets the same deadline */
    HlRunWatch      run_watch;         /* the run's wall-clock deadline */
    int             run_watch_on;      /* app VMs only (not the tool VM) */

    /* Module search paths */
    const char     *app_dir;         /* application root directory */
    size_t          app_dir_size;    /* allocation size for tracked free */

    /* Per-request scratch arena (reset between dispatches) */
    SHArena        *scratch;

    /* Tracked route allocations (freed in hl_lua_free) */
    void          **routes;
    size_t          route_count;
    size_t          route_cap;

    /* Tool-mode unveil context (NULL in sandbox mode) */
    HlToolUnveilCtx *tool_unveil_ctx;

    /* Tracked WS route allocations (freed in hl_lua_free) */
    void          **ws_routes;
    size_t          ws_route_count;
    size_t          ws_route_cap;

    /* Tracked WS config allocations (freed in hl_lua_free) */
    void          **ws_cfgs;
    size_t          ws_cfg_count;
    size_t          ws_cfg_cap;

    /* Tracked SSE route allocations (freed in hl_lua_free) */
    void          **sse_routes;
    size_t          sse_route_count;
    size_t          sse_route_cap;

    /* Tracked timer allocations (freed in hl_lua_free) */
    void          **timers;
    size_t          timer_count;
    size_t          timer_cap;

    /* Per-request async state (set during dispatch, cleared after) */
    KlHttpServer   *server;             /* set once during wire_routes_server */
    KlHttpConn     *active_conn;        /* current connection (per dispatch) */
    /* The connection a Keel frame is driving now: its handler, its holder op's
     * on_resume, its body reader's callback. Unlike active_conn, a run nested in
     * the frame (a task's inline stretch, a failure hook) leaves it set; a
     * detached resume never sets it. net_life.h's in-frame test. */
    const void         *frame_conn;
    KlHttpRequest  *active_req;         /* current request (for compression check) */
    int         active_thread_ref;  /* registry ref to coroutine (LUA_NOREF = none) */
    lua_State  *active_co;          /* coroutine state (NULL = none) */
    lua_State  *notification_co;    /* terminal notification: cannot park */

    /* Timer callback context: if non-NULL, hl_lua_async_cont_create
     * will wire timer_ctx on the new continuation. */
    void       *active_timer;       /* HlLuaTimer* during timer callback */

    /* Deferred-teardown hook: if set while a handler runs,
     * hl_lua_async_cont_create captures it so the action (e.g. ws on_close
     * conn teardown in ws.c) runs only once the async handler completes,
     * not while it is still suspended. Subsystem-agnostic. */
    void      (*active_on_complete)(struct HlLua *lua, void *ctx);
    void       *active_on_complete_ctx;
    /* The life of the request whose handler is running (dispatch.c, its
     * resumes); NULL in any other code: a task, a timer, a callback. */
    struct HlReqLife *active_life;
    /* A holder due inside its own Keel frame completes at that frame's end. */
    struct HlReqLife *frame_life;
    int               frame_dispatch;
    struct HlReqLife **dispatch_life_out;

    /* UDF lifecycle: 1 while Lua state is valid, 0 before lua_close.
     * UDF destroy callbacks check this before calling luaL_unref. */
    int         udf_runtime_alive;

    /* CLI mode (app.main) - non-NULL while main's coroutine is alive.
     * When the existing async resume machinery sees the resumed coroutine
     * == cli_main_co and the status is no longer LUA_YIELD, it knows
     * main has terminated and calls kl_http_server_stop on `server` so the
     * event loop returns. */
    lua_State  *cli_main_co;
    /* 1 for the whole of a test.run_main: cli_main_co is cleared as soon as
     * main ends, while the call still has main's status to read, and a task
     * resumed in that window could start another run_main over it (audit 45;
     * JS keeps main_signal set for its whole call). */
    int         test_main_running;
    /* The handler coroutine of a request test.get dispatched, while it runs
     * (dispatch.c / sse.c): it may not wait (HlReqLife.no_conn; audit 45). */
    lua_State  *test_req_co;

    /* app.main's final status, set by hl_lua_async_resume when main ends
     * inside the loop: a coroutine closed after it raised reads LUA_OK
     * from lua_status (audit 38). LUA_YIELD while main has not ended. */
    int         cli_main_status;

    /* app.main's interrupt (shared/main_signal.h, platform gap 7): the
     * signal delivered (0 = none), the registry ref of the ctx.on_interrupt
     * callback (LUA_NOREF = none), and whether main registered for it at all
     * (a callback set, or ctx.interrupted() polled) - the runner gives an
     * unregistered main no grace. Reset by vt_lua_run_main. */
    int         main_sig;
    int         main_sig_ref;
    int         main_sig_watched;

    /* hull._task tasks spawned but not yet run (HlLuaTask list, async.c);
     * released by hl_lua_free. */
    void       *tasks;

    /* The header lines each in-flight script entry's response started with
     * (shared/res_base.h): the entry's 500 keeps the ones earlier middleware
     * set. Per runtime, freed with it (audit 12). Event-loop thread only. */
    HlResBaseList   res_bases;
} HlLua;

/* ── Async push_result callback ─────────────────────────────────────── */

/*
 * Callback that pushes a driver result onto the Lua coroutine stack
 * on async resume. Each driver type provides its own implementation.
 * NULL = no result (e.g. hull.sleep).
 */
typedef void (*HlLuaPushResultFn)(lua_State *L, void *driver);

/* ── Worker dispatch ────────────────────────────────────────────────── */

/* Init hook: called when creating a per-worker Lua VM.
 * Use to register modules (e.g. db.*) into the worker environment. */
typedef int (*HlLuaWorkerInitFn)(lua_State *L);

/* Register an init hook for worker Lua VMs. Call before workers spawn. */
void hl_lua_worker_register_init(HlLuaWorkerInitFn fn);
/* Registered hooks install the worker `db` global, so a dispatch runs them
 * only when the app declared hull/db (op->with_db). */

/*
 * HlLuaWorkerDispatchOp + the hl_lua_worker_dispatch_* functions and
 * hl_lua_worker_db_init moved to src/hull/runtime/lua/internal.h
 * as part of architectural roadmap item J - they're Hull-internal
 * machinery, not consumed by any external code.
 */

/* ── Vtable ────────────────────────────────────────────────────────── */

extern const HlRuntimeVtable hl_lua_vtable;

/* ── Lifecycle ──────────────────────────────────────────────────────── */

/*
 * Initialize the Lua runtime with sandboxing: no io, no os, no loadfile,
 * no dofile, no load. Registers hull.* modules.
 *
 * Returns 0 on success, -1 on error.
 */
int hl_lua_init(HlLua *lua, const HlLuaConfig *cfg);

/*
 * Load and execute the application entry point (app.lua).
 * This registers routes, middleware, config, etc.
 * Returns 0 on success, -1 on error.
 */
int hl_lua_load_app(HlLua *lua, const char *filename);

/*
 * Dispatch an HTTP request to the Lua handler that matched the route.
 * Called from Hull's Keel middleware/handler bridge.
 *
 * `handler_id` is the 1-based route index registered during app loading.
 * Creates Lua request/response objects, calls the handler, and
 * marshals the response back to KlHttpResponse.
 *
 * Returns 0 on success, -1 on error.
 */
int hl_lua_dispatch(HlLua *lua, int handler_id,
                       KlHttpRequest *req, KlHttpResponse *res);

/*
 * Destroy the Lua runtime and free all resources.
 */
void hl_lua_free(HlLua *lua);

/* Arm a new run on the main state (instruction budget + run deadline), as
 * every entry does: for host code outside the runtime that runs app-VM code
 * of its own (`hull agent eval` / `template`, MCP's warm context). The JS
 * twin is hl_js_budget_arm. */
void hl_lua_arm_entry(HlLua *lua);

/*
 * Read the manifest of the Lua app at @p path by running its top level in a
 * fresh, sandboxed runtime of its own (runtime/lua/manifest_extract.c), never
 * the caller's VM. @p platform_vfs supplies the stdlib.
 *
 * On return *out_json is the manifest as malloc'd JSON (NULL when the app
 * declared none) and *out_err a malloc'd message when the top level raised
 * (NULL otherwise); a manifest declared before the error still comes back.
 * Returns -1 only when there is no manifest AND the app failed to load.
 */
int hl_lua_extract_manifest_json(const char *path, const HlVfs *platform_vfs,
                                 char **out_json, size_t *out_len, char **out_err);

/*
 * Give every first-party module this runtime has no backing for (hull.db with
 * no database, hull.compute with no WASM, ...) a stand-in whose every field is
 * a function doing nothing, so an app's top-level require of it resolves while
 * its manifest is read. Never for a runtime that serves the app.
 */
void hl_lua_stub_unbacked_modules(lua_State *L);

/* ── Module registration ────────────────────────────────────────────── */

/*
 * Register all hull.* built-in modules (app, db, time, env, crypto, log).
 * Called internally by hl_lua_init().
 */
int hl_lua_register_modules(HlLua *lua);

/*
 * Register Lua stdlib: custom require(), embedded module table,
 * loaded-module cache, and pre-loaded globals (json).
 * Called internally by hl_lua_init() after hl_lua_register_modules().
 */
int hl_lua_register_stdlib(HlLua *lua);

/* ── Error reporting ────────────────────────────────────────────────── */

/*
 * Print the current Lua error to stderr with stack trace.
 */
void hl_lua_dump_error(HlLua *lua);

/* ── Bindings (defined in lua_bindings.c) ───────────────────────────── */

/*
 * Push a Lua table representing the HTTP request onto the stack.
 */
struct HlReqLife;
/* @p life: the request's life (may be NULL outside a request), held by the
 * objects in the table that point into the request (req.multipart). */
void hl_lua_make_request(lua_State *L, KlHttpRequest *req,
                         struct HlReqLife *life);

/*
 * Push a Lua userdata representing the HTTP response onto the stack.
 */
void hl_lua_make_response(lua_State *L, KlHttpResponse *res);
/* A handler or middleware starts on @p res (a request on @p conn): the
 * headers the response has now - the ones earlier middleware set - are kept
 * by the entry's 500 (hl_lua_http_error_response, audits 11 / 12). Called
 * before any of the entry's error paths. _answered: the entry answered, the
 * snapshot goes. */
void hl_lua_res_entry_begin(HlLua *lua, KlHttpResponse *res, const void *conn);
void hl_lua_res_answered(HlLua *lua, KlHttpResponse *res);
/* As hl_lua_make_response, tied to a request life (shared/req_life.h): once
 * the life ends, every method on the object fails closed. Takes a reference. */
struct HlReqLife;
void hl_lua_make_response_life(lua_State *L, KlHttpResponse *res,
                               struct HlReqLife *life);

/* ── Route wiring ──────────────────────────────────────────────────── */

/*
 * Per-route context: associates a Keel route with a Lua handler.
 *
 * multipart_config is set when the route was registered with
 *   app.post("/upload", handler, { multipart = {...} })
 * Non-NULL flags this as a streaming route: routes.c uses
 * kl_http_server_route_streaming_async + the multipart factory shim
 * instead of the regular kl_http_server_route + buffer factory. Stored as void* so
 * this public header doesn't pull in keel's body_reader_multipart.h
 * (the actual type is `KlHttpMultipartConfig *`); freed alongside the
 * route in hl_lua_free.
 *
 * method / pattern are Hull-owned copies (freed with the route): Keel's
 * router keeps the pointers it is given without copying them.
 */
typedef struct {
    HlLua *lua;
    int    handler_id;
    void  *multipart_config;  /* (KlHttpMultipartConfig *), NULL = not streaming */
    char  *method;            /* owned copy; Keel stores this pointer */
    char  *pattern;           /* owned copy; Keel stores this pointer */
} HlLuaRoute;

/*
 * Keel handler bridge: dispatches a request to the Lua handler.
 */
void hl_lua_keel_handler(KlHttpRequest *req, KlHttpResponse *res, void *user_data);

/*
 * Wire Lua routes from __hull_route_defs into a KlHttpRouter.
 * Allocates HlLuaRoute structs using malloc (caller must track).
 *
 * `alloc_fn` is called to allocate per-route context. Pass NULL to use malloc.
 *
 * Returns 0 on success, -1 on error.
 */
int hl_lua_wire_routes(HlLua *lua, KlHttpRouter *router);

/*
 * Wire Lua routes into a KlHttpServer (with body reader factory).
 * `alloc_fn` allocates per-route context (pass NULL to use malloc).
 * Returns 0 on success, -1 on error.
 */
int hl_lua_wire_routes_server(HlLua *lua, KlHttpServer *server,
                               void *(*alloc_fn)(size_t));

/*
 * The request's response has been sent (HlRuntimeVtable.request_done):
 * drop the req.ctx a middleware kept for it, if it is still kept (a 404 /
 * 405 after a passing middleware never reaches the handler that takes it).
 * Never raises.
 */
void hl_lua_request_done(HlLua *lua, const KlHttpRequest *req);

/*
 * Teardown backstop (hl_lua_free, before the WebSocket registry goes and
 * before lua_close): invalidate the conn userdata of every connection still
 * in the registry, so a __gc finalizer lua_close runs reads the conn as
 * closed instead of reaching a freed node (audit 44). The twin of
 * hl_js_ws_conns_release. Never raises.
 */
void hl_lua_ws_conns_release(HlLua *lua);

/*
 * Dispatch a middleware call to the Lua handler.
 * Returns 0 (continue), positive (short-circuit), or -1 (error).
 */
int hl_lua_dispatch_middleware(HlLua *lua, int handler_id,
                               KlHttpRequest *req, KlHttpResponse *res);

/*
 * Keel middleware bridge: dispatches a request to the Lua middleware.
 * Returns 0 (continue) or non-zero (short-circuit).
 */
int hl_lua_keel_middleware(KlHttpRequest *req, KlHttpResponse *res, void *user_data);

#endif /* HL_RUNTIME_LUA_H */
