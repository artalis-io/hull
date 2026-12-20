/*
 * lua_async.c - Lua async continuation + hull.sleep()
 *
 * Implements HlLuaAsyncCont (the Lua-specific HlAsyncCont vtable) and
 * the hull.sleep() yielding C function.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/shared/lifecycle_stats.h"
#include "refusal.h"
#include "hull/runtime/lua.h"
#include "internal.h"
#include "hull/shared/req_life.h"
#include "hull/shared/completion_mark.h"
#include "protected.h"
#include "hull/http_feature.h"  /* hl_lua_http_error_response (HTTP-feature seam) */
#include "hull/shared/async.h"
#include "hull/shared/async_backend.h"
#include "hull/net_backend.h"
#include "hull/utils/alloc.h"
#include "hull/cap/db_registry.h"   /* hl_db_registry_open_txn */
#include "hull/cap/db_backend.h"    /* hl_db_txn_gen */
#include "hull/cap/vm_thread.h"     /* the --vm-thread test hook */
#ifdef HL_ENABLE_DB
#include "hull/cap/db_budget.h"     /* hl_db_budget_current (hull._task) */
#endif

#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"

#include <keel/keel.h>

#include "log.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── HlLuaAsyncCont ───────────────────────────────────────────────── */

typedef struct HlLuaAsyncCont {
    HlAsyncCont        base;          /* vtable - must be first member */
    HlLua             *lua;           /* runtime instance */
    HlAllocator       *alloc;
    HlLuaPushResultFn  push_result;   /* NULL = no result (sleep) */
    lua_State         *co;            /* coroutine to resume */
    int                thread_ref;    /* registry ref for coroutine */
    KlHttpConn            *conn;          /* connection to resume (NULL = detached) */
    KlHttpRequest         *req;           /* request (for kl_http_request_send_response) */
    void              *timer_ctx;     /* HlLuaTimer* if running in a timer callback */
    /* Generic "handler finally completed" hook. Lets a dispatch site defer
     * teardown that must not run while the handler is still suspended (e.g.
     * the ws on_close conn teardown in ws.c) without coupling this async
     * core to any subsystem. Called once on LUA_OK / error completion. */
    void             (*on_complete)(HlLua *lua, void *ctx);
    void              *on_complete_ctx;
    int                settled;       /* resumed or cancelled */
    int                is_main;       /* co is app.main's: its ref is vt_lua_run_main's */
    int                run_kind;      /* HlRunKind of the run that parked */
    struct HlReqLife  *life;          /* its request (ref held), or NULL */
    int                holds;         /* took the connection (req_owner.h OP) */
} HlLuaAsyncCont;

/*
 * Resume the Lua handler by calling lua_resume on the saved coroutine.
 *
 * The coroutine state (co, thread_ref, conn) is stored per-continuation
 * rather than in the HlLua singleton.  This allows multiple connections
 * to be suspended concurrently (e.g., self-fetch: the original connection
 * is suspended for the async HTTP response, while the server-side
 * connection for /api/slow can also suspend for hull.sleep).
 *
 * Under Keel v3 this only FINALIZES the response; it does NOT drive the
 * connection state machine (Keel owns the send after on_resume; see
 * include/hull/shared/async.h). Per result:
 *   LUA_OK    → build the response, kl_async_complete lets Keel send it
 *   LUA_YIELD → handler re-yielded; a new op is active, conn stays suspended
 *   error     → build a 500, kl_async_complete lets Keel send it
 */
/* Forward declarations for timer reschedule (defined in timers.c -
 * dropped under HL_ENABLE_HTTP=0; the corresponding call sites are
 * guarded so the symbol is never referenced in CLI builds). */
static void hl_lua_task_failed_now(HlLua *lua, int thread_ref, const char *msg);

#ifdef HL_ENABLE_HTTP_SERVER
void hl_lua_timer_reschedule(HlLuaTimer *t);
#endif

/* ── Parked coroutines ─────────────────────────────────────────────────
 *
 * A coroutine waiting on a Hull operation is marked in its thread's extra
 * space (no allocation, so marking cannot raise). The app can reach such a
 * coroutine - coroutine.running() inside a handler, passed to another task -
 * and coroutine.resume on it fed the yield values the app chose while a
 * worker could still be writing the op's result, after which the real
 * continuation resumed a dead coroutine. coroutine.resume / close refuse a
 * parked coroutine (hl_lua_guard_coroutine_lib). */
static int hl_lua_parked_marker;

/* A coroutine whose wait the runtime gave up on - its result could not be
 * built (out of memory) or the op was cancelled (the request went away, the
 * pool was torn down) - stays suspended inside the binding's lua_yieldk with
 * the op freed under it. Unmarked, coroutine.resume from a later request ran
 * the binding's continuation on the freed op (lua_db_async_k,
 * lua_compute_async_k) and the dead handler on inside another run (audit
 * 33). The mark is sticky: nothing clears it, so the coroutine is refused
 * for good. */
static int hl_lua_abandoned_marker;

/* A runtime-run coroutine (a handler, timer, task, app.main) the runtime
 * closed after it raised or made a bare yield (hl_lua_resume_status). Closed,
 * its status reads LUA_OK with the error object left on its stack for the
 * runtime to report, so lcorolib would take it for a suspended coroutine
 * whose body is that object; the app may still hold it
 * (coroutine.running()). Sticky: coroutine.resume / close refuse it and
 * coroutine.status reports it dead (audit 38). */
static int hl_lua_died_marker;

/* Abandoned, as above, by test.run_main giving up on app.main (audit 45):
 * the coroutine's registry ref then belongs to its pending continuation,
 * which releases it when the op completes or is cancelled - it was kept
 * until the VM ended. Read as abandoned everywhere else. */
static int hl_lua_abandoned_owned_marker;

/* Set by hl_lua_async_resume for the span of its own lua_resume: the one
 * resume a binding's continuation may act on (hl_lua_async_k_ok). */
static int hl_lua_resuming_marker;

/* A coroutine the app made that yielded inside a transaction IT opened, on a
 * registry connection or a db.open handle (audits 35 / 36). Its extra space
 * then holds that transaction's generation (hl_db_txn_gen,
 * cap/db_backend.h) tagged 01 in the low bits - the markers above are ints,
 * so their addresses are multiples of 4 and cannot collide. It may be
 * resumed or closed only while that same transaction is still open: once
 * it ended - the stale-transaction guard rolled it back when its run ended,
 * or anything else committed or rolled it back - the coroutine's next
 * statements would autocommit one by one and its COMMIT "succeed" with the
 * earlier writes gone. The check is against the transaction, not the run,
 * so app code that runs after a run's closing guard and before the next
 * entry (an error object's __tostring, a __gc finalizer) cannot resume it
 * either (audit 36). Within the transaction - a generator yielding rows
 * inside its own db.batch - it resumes as before.
 *
 * Only a transaction the coroutine opened counts. While it runs, its extra
 * space records whether a transaction was already open when it was resumed,
 * and which one (the generation, tagged 11); a yield inside that same
 * transaction - the resumer's db.batch around `v = gen()` - leaves no tag,
 * since the transaction is the resumer's to finish. Tagged on every yield
 * inside a transaction, a generator consumed inside each request's batch
 * was refused for good from the second request on (audit 36). */
_Static_assert(_Alignof(int) >= 4, "marker addresses must be multiples of 4");

#define HL_LUA_MARK_TXN_YIELD   ((uintptr_t)1)   /* yielded in its own txn */
#define HL_LUA_MARK_TXN_RESUMED ((uintptr_t)3)   /* resumed inside a txn */

static void *hl_lua_txn_mark(uint64_t gen, uintptr_t kind)
{
    return (void *)(((uintptr_t)gen << 2) | kind);
}

static int hl_lua_mark_is_txn(void *mark)
{
    return ((uintptr_t)mark & (uintptr_t)1) != 0;
}

static int hl_lua_mark_kind(void *mark)
{
    return (int)((uintptr_t)mark & (uintptr_t)3);
}

static void **hl_lua_co_mark(lua_State *co)
{
    return (void **)lua_getextraspace(co);
}

static int hl_lua_thread_is_abandoned(lua_State *co)
{
    return co && (*hl_lua_co_mark(co) == &hl_lua_abandoned_marker ||
                  *hl_lua_co_mark(co) == &hl_lua_abandoned_owned_marker);
}

/* An abandoned test main's continuation releases the coroutine's ref (once:
 * the mark becomes the plain abandoned one). */
static void hl_lua_release_owned_main(HlLua *lua, lua_State *co, int *ref)
{
    if (co && *hl_lua_co_mark(co) == &hl_lua_abandoned_owned_marker &&
        *ref != LUA_NOREF) {
        *hl_lua_co_mark(co) = &hl_lua_abandoned_marker;
        luaL_unref(lua->L, LUA_REGISTRYINDEX, *ref);
        *ref = LUA_NOREF;
    }
}

static void hl_lua_set_parked(lua_State *co, int on)
{
    if (co && !hl_lua_thread_is_abandoned(co))
        *hl_lua_co_mark(co) = on ? &hl_lua_parked_marker : NULL;
}

static void hl_lua_set_abandoned(lua_State *co)
{
    if (co) *hl_lua_co_mark(co) = &hl_lua_abandoned_marker;
}

void hl_lua_async_abandon(lua_State *co)
{
    hl_lua_set_abandoned(co);
}

void hl_lua_async_abandon_owned(lua_State *co)
{
    if (co) *hl_lua_co_mark(co) = &hl_lua_abandoned_owned_marker;
}

static int hl_lua_thread_is_parked(lua_State *co)
{
    return co && (*hl_lua_co_mark(co) == &hl_lua_parked_marker ||
                  hl_lua_thread_is_abandoned(co));
}

int hl_lua_async_k_ok(lua_State *L)
{
    if (*hl_lua_co_mark(L) != &hl_lua_resuming_marker)
        return 0;
    *hl_lua_co_mark(L) = NULL;
    return 1;
}

/* coroutine.resume / coroutine.close, refusing a parked coroutine; the
 * original function is upvalue 1. A failure that was the instruction budget
 * running out is re-raised, not returned as (false, err): returned, a loop
 * resuming coroutine after coroutine never ended (budget.c). */
static HlLua *hl_lua_from_registry(lua_State *L)
{
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_lua");
    HlLua *lua = (HlLua *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    return lua;
}

/* The transaction open on this VM's connections right now, if any: its
 * generation in *gen. */
static int hl_lua_txn_open(lua_State *L, uint64_t *gen)
{
    HlLua *lua = hl_lua_from_registry(L);
    *gen = hl_db_txn_gen();
    // cppcheck-suppress knownConditionTrueFalse
    return lua && hl_db_registry_open_txn(lua->base.db_registry) != NULL;
}

/* lcorolib's "suspended": a coroutine coroutine.resume would run. */
static int hl_lua_co_resumable(lua_State *L, lua_State *co)
{
    if (co == L) return 0;
    if (lua_status(co) == LUA_YIELD) return 1;
    lua_Debug ar;
    return lua_status(co) == LUA_OK && lua_getstack(co, 0, &ar) == 0 &&
           lua_gettop(co) > 0;
}

/* Raises when @p co may not be resumed or closed from here: parked on a Hull
 * operation, abandoned, or yielded inside a transaction of its own that has
 * since ended. Otherwise, for a coroutine about to run, records whether a
 * transaction is open as it starts (hl_lua_co_yield reads it). */
static void hl_lua_co_check(lua_State *L, lua_State *co)
{
    if (!co) return;
    if (hl_lua_thread_is_abandoned(co))
        (void)luaL_error(L, "cannot resume or close a coroutine whose Hull "
                            "operation was abandoned");
    if (hl_lua_thread_is_parked(co))
        (void)luaL_error(L, "cannot resume or close a coroutine that is "
                            "waiting on a Hull operation");
    if (*hl_lua_co_mark(co) == &hl_lua_died_marker)
        (void)luaL_error(L, "cannot resume or close a coroutine that ended "
                            "by an error (it was closed when it raised)");
    void **mark = hl_lua_co_mark(co);
    if (*mark != NULL && !hl_lua_mark_is_txn(*mark))
        return;   /* a runtime marker: not ours to touch */
    /* Defence in depth (audit 38): a coroutine that died by an error is
     * closed in the run that raised (hl_lua_close_errored), so none should
     * be left with pending __close handlers. One that still were, tagged
     * inside a transaction of its own that has since ended, may not be
     * closed: its handlers would run in autocommit. */
    int cst = lua_status(co);
    if (cst != LUA_OK && cst != LUA_YIELD &&
        hl_lua_mark_kind(*mark) == (int)HL_LUA_MARK_TXN_YIELD) {
        uint64_t egen;
        int eopen = hl_lua_txn_open(L, &egen);
        // cppcheck-suppress knownConditionTrueFalse
        if (!eopen || *mark != hl_lua_txn_mark(egen, HL_LUA_MARK_TXN_YIELD))
            (void)luaL_error(L, "cannot close a coroutine that raised inside "
                                "a database transaction that has since "
                                "ended: its __close handlers would commit "
                                "statement by statement");
    }
    /* Not about to run (running, normal or dead): coroutine.resume fails
     * on its own, and the coroutine's own record must stay as it is - a
     * coroutine resuming itself would otherwise rewrite it. */
    if (!hl_lua_co_resumable(L, co))
        return;
    uint64_t gen;
    int open = hl_lua_txn_open(L, &gen);
    if (hl_lua_mark_kind(*mark) == (int)HL_LUA_MARK_TXN_YIELD &&
        lua_status(co) == LUA_YIELD &&
        (!open || *mark != hl_lua_txn_mark(gen, HL_LUA_MARK_TXN_YIELD)))
        (void)luaL_error(L, "cannot resume or close a coroutine that "
                            "yielded inside a database transaction that has "
                            "since ended (rolled back when its run ended, or "
                            "committed): what follows would commit "
                            "statement by statement");
    /* Yielded inside its own transaction, which is still open: it keeps
     * the tag, so a later yield inside that same transaction tags it again.
     * Rewritten to "resumed inside a transaction", the next yield read the
     * transaction as the resumer's and left it untagged - a coroutine that
     * yielded twice inside its own transaction could be resumed from a
     * later run after the guard had rolled it back (audit 37). */
    if (hl_lua_mark_kind(*mark) == (int)HL_LUA_MARK_TXN_YIELD &&
        lua_status(co) == LUA_YIELD)
        return;
    *mark = open ? hl_lua_txn_mark(gen, HL_LUA_MARK_TXN_RESUMED) : NULL;
}

/* A coroutine that raised is closed at once, its to-be-closed variables run
 * inside the run that raised (lcorolib leaves them pending until
 * coroutine.close). Pending, a later run's coroutine.close(co) ran the
 * coroutine's own __close handlers - written to run inside its transaction -
 * after the stale-transaction guard had rolled that transaction back: their
 * statements committed in autocommit, a half-applied write (audit 38). The
 * error object left on top is the original error, or the error a __close
 * handler raised, as coroutine.close reports it. Returns the status to
 * report; @p status when @p co did not die by an error. */
static int hl_lua_close_errored(lua_State *co, lua_State *from, int status)
{
    int st = lua_status(co);
    if (st == LUA_OK || st == LUA_YIELD)
        return status;   /* not an error in the coroutine (dead, running) */
    st = lua_closethread(co, from);
    return st != LUA_OK ? st : status;
}

/* coroutine.resume: lcorolib's luaB_coresume behind hl_lua_co_check. The
 * check runs again right before lua_resume, after the stack growth that can
 * run a __gc finalizer (which could end the transaction the coroutine
 * yielded inside); nothing between that second check and the resume
 * allocates (audit 37). */
static int hl_lua_co_resume(lua_State *L)
{
    lua_State *co = lua_tothread(L, 1);
    luaL_argexpected(L, co, 1, "coroutine");
    hl_lua_co_check(L, co);
    int narg = lua_gettop(L) - 1;
    int nres = 0;
    if (!lua_checkstack(co, narg)) {
        lua_pushboolean(L, 0);
        lua_pushliteral(L, "too many arguments to resume");
        return 2;
    }
    hl_lua_co_check(L, co);
    lua_xmove(L, co, narg);
    int status = lua_resume(co, L, narg, &nres);
    if (hl_lua_budget_tripped(L)) {
        if (status == LUA_OK || status == LUA_YIELD)
            lua_pop(co, nres);
        else {   /* closed in this run too (audit 38): never left pending */
            (void)hl_lua_close_errored(co, L, status);
            lua_settop(co, 0);   /* the error object: else it reads suspended */
        }
        return hl_lua_budget_raise(L);
    }
    if (status == LUA_OK || status == LUA_YIELD) {
        if (!lua_checkstack(L, nres + 1)) {
            lua_pop(co, nres);
            lua_pushboolean(L, 0);
            lua_pushliteral(L, "too many results to resume");
            return 2;
        }
        lua_pushboolean(L, 1);
        lua_xmove(co, L, nres);
        return nres + 1;
    }
    /* An error in the coroutine: its to-be-closed variables run now, in
     * this run (hl_lua_close_errored, audit 38). The error returned is the
     * original one, or a __close handler's, as coroutine.close reports. */
    (void)hl_lua_close_errored(co, L, status);
    lua_pushboolean(L, 0);
    lua_xmove(co, L, 1);   /* the error */
    return 2;
}

/* coroutine.status: a coroutine the runtime closed after it died is dead
 * (hl_lua_died_marker). Upvalue 1 is lcorolib's. */
static int hl_lua_co_status(lua_State *L)
{
    lua_State *co = lua_tothread(L, 1);
    if (co && *hl_lua_co_mark(co) == &hl_lua_died_marker) {
        lua_pushliteral(L, "dead");
        return 1;
    }
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
    return lua_gettop(L);
}

static int hl_lua_co_guarded(lua_State *L)
{
    hl_lua_co_check(L, lua_tothread(L, 1));
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
    if (hl_lua_budget_tripped(L))
        return hl_lua_budget_raise(L);
    return lua_gettop(L);
}

int hl_lua_resume_status(lua_State *co, lua_State *from, int status)
{
    if (status != LUA_OK && status != LUA_YIELD) {
        /* Its __close handlers run now, inside this run, before the
         * caller's stale-transaction guard (audit 38). */
        int st = lua_status(co);
        status = hl_lua_close_errored(co, from, status);
        if (st != LUA_OK && st != LUA_YIELD)
            *hl_lua_co_mark(co) = &hl_lua_died_marker;
        return status;
    }
    if (status != LUA_YIELD || hl_lua_thread_is_parked(co))
        return status;
    /* Yielded with no Hull operation behind it: a bare coroutine.yield()
     * in the handler. Taken as "suspended", nothing would ever resume it -
     * the request's life never ended (its `res` stayed usable over a
     * response Keel had already sent and reused), a timer stayed in
     * flight for good. It ends here, as an error. Closed first, so a
     * reference the app kept to it cannot run it again. */
    (void)lua_closethread(co, from);   /* @p from: audit 39 */
    *hl_lua_co_mark(co) = &hl_lua_died_marker;   /* audit 38 */
    /* Pushed protected: out of memory here aborted the process (no panic
     * handler). Without room for the message, nil stands in - the callers
     * read the error object with hl_lua_error_text, which takes any value. */
    static const char msg[] = "coroutine.yield() in a handler: only a Hull "
                              "operation may suspend it";
    if (hl_lua_pushlstring_safe(co, msg, sizeof msg - 1) != 0)
        lua_pushnil(co);
    return LUA_ERRRUN;
}

/* coroutine.yield: records, in the yielding coroutine's extra space,
 * whether it yields inside a transaction it opened itself (audits 35 / 36,
 * hl_lua_txn_mark). Written only on a coroutine that can yield - never the
 * main thread, whose extra space every new thread copies - and never over a
 * runtime marker. */
static int hl_lua_co_yield(lua_State *L)
{
    if (lua_isyieldable(L)) {   /* never the main thread */
        void **mark = hl_lua_co_mark(L);
        if (*mark == NULL || hl_lua_mark_is_txn(*mark)) {
            uint64_t gen;
            int open = hl_lua_txn_open(L, &gen);
            // cppcheck-suppress knownConditionTrueFalse
            if (!open)
                *mark = NULL;
            else if (*mark == hl_lua_txn_mark(gen, HL_LUA_MARK_TXN_RESUMED))
                *mark = NULL;   /* the resumer's transaction, still open */
            else
                *mark = hl_lua_txn_mark(gen, HL_LUA_MARK_TXN_YIELD);
        }
    }
    return lua_yield(L, lua_gettop(L));
}

/* coroutine.wrap's function: lcorolib's auxwrap, behind the same check as
 * coroutine.resume. Upvalue 1 is the thread. */
static int hl_lua_co_auxwrap(lua_State *L)
{
    lua_State *co = lua_tothread(L, lua_upvalueindex(1));
    hl_lua_co_check(L, co);
    int narg = lua_gettop(L);
    int nres = 0;
    if (!lua_checkstack(co, narg)) {
        lua_pushliteral(L, "too many arguments to resume");
        return lua_error(L);
    }
    hl_lua_co_check(L, co);   /* again, after the growth (hl_lua_co_resume) */
    lua_xmove(L, co, narg);
    int status = lua_resume(co, L, narg, &nres);
    if (status == LUA_OK || status == LUA_YIELD) {
        if (!lua_checkstack(L, nres + 1)) {
            lua_pop(co, nres);
            lua_pushliteral(L, "too many results to resume");
            return lua_error(L);
        }
        lua_xmove(co, L, nres);
        return nres;
    }
    lua_xmove(co, L, 1);                     /* the error */
    int stat = lua_status(co);
    if (stat != LUA_OK && stat != LUA_YIELD) {   /* an error in the coroutine */
        stat = lua_closethread(co, L);       /* close its tbc variables */
        lua_xmove(co, L, 1);
    }
    if (stat != LUA_ERRMEM && lua_type(L, -1) == LUA_TSTRING) {
        luaL_where(L, 1);
        lua_insert(L, -2);
        lua_concat(L, 2);
    }
    return lua_error(L);
}

/* coroutine.wrap(f) */
static int hl_lua_co_wrap(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    lua_State *NL = lua_newthread(L);
    lua_pushvalue(L, 1);
    lua_xmove(L, NL, 1);
    lua_pushcclosure(L, hl_lua_co_auxwrap, 1);
    return 1;
}

void hl_lua_guard_coroutine_lib(lua_State *L)
{
    /* Every thread starts with a copy of the main thread's extra space, so
     * clearing it here makes "not parked" the default for all of them (it
     * was never written: the parked check read uninitialized memory). */
    *(void **)lua_getextraspace(L) = NULL;
    lua_getglobal(L, "coroutine");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
    lua_pushcfunction(L, hl_lua_co_resume);
    lua_setfield(L, -2, "resume");
    static const char *const fns[] = { "close" };
    for (size_t i = 0; i < sizeof fns / sizeof fns[0]; i++) {
        lua_getfield(L, -1, fns[i]);
        if (lua_isfunction(L, -1)) {
            lua_pushcclosure(L, hl_lua_co_guarded, 1);
            lua_setfield(L, -2, fns[i]);
        } else {
            lua_pop(L, 1);
        }
    }
    lua_getfield(L, -1, "status");
    if (lua_isfunction(L, -1)) {
        lua_pushcclosure(L, hl_lua_co_status, 1);
        lua_setfield(L, -2, "status");
    } else {
        lua_pop(L, 1);
    }
    lua_pushcfunction(L, hl_lua_co_wrap);
    lua_setfield(L, -2, "wrap");
    lua_pushcfunction(L, hl_lua_co_yield);
    lua_setfield(L, -2, "yield");
    lua_pop(L, 1);
}

/* lua_pcall body for building an op's result: (cont, driver) lightuserdata
 * in, the result out. */
static int hl_lua_async_push_k(lua_State *L)
{
    HlLuaAsyncCont *lc = (HlLuaAsyncCont *)lua_touserdata(L, 1);
    void *driver = lua_touserdata(L, 2);
    lua_settop(L, 0);
    lc->push_result(L, driver);
    return 1;
}

/* ── The request's holder op (D1a; D1b.1 "Lua has no holder yet") ──────
 *
 * The twin of runtime/js/async.c's hold op. A Lua request runs on one
 * coroutine and waits on one op at a time, so a Lua run arms no holder for
 * its own waits; res:stream() arms one (FREE to HOLDER) before its head.
 * While it holds, the run's ops run detached (lua->active_conn is NULL for
 * them). close() and the run's end commit it (HOLDER to RELEASING): in the
 * request's own Keel frame it is completed at that frame's end (D1b.2 rule
 * 1), elsewhere it joins the due list (rule 2); its deadline is the
 * fallback, through the guarded function. A hang-up cancels it. */

enum { HL_LUA_HOLD_SEND = 1, HL_LUA_HOLD_ERROR = 2, HL_LUA_HOLD_CUT = 3 };

typedef struct {
    HlAsyncCont    base;
    HlLua         *lua;
    HlReqLife     *life;    /* ref held; life->holder is our ctx */
    KlHttpConn    *conn;
    KlHttpRequest *req;
    HlAllocator   *alloc;
    int            outcome;
    int            in_frame;   /* 1 dispatch frame, 2 attached resume (as JS) */
    HlDue          due;
    HlAsyncCtx    *actx;
} HlLuaHoldCont;

static void lua_hold_detach(HlLuaHoldCont *h)
{
    if (h->life && h->life->holder == h->actx) h->life->holder = NULL;
    hl_due_unlink(&h->lua->base.due, &h->due);
}

static void lua_hold_resume(HlAsyncCont *self, void *driver)
{
    (void)driver;
    HlLuaHoldCont *h = (HlLuaHoldCont *)self;
    lua_hold_detach(h);
    HL_OWNER_EXPECT(hl_owner_released(&h->life->owner));
#ifdef HL_ENABLE_HTTP_SERVER
    if (h->in_frame == 1) return;   /* Keel answers when the frame returns */
    if (h->outcome == HL_LUA_HOLD_SEND)
        hl_lua_http_resume_send(h->lua, h->conn, h->req);
    else if (h->outcome == HL_LUA_HOLD_ERROR)
        hl_lua_http_resume_error(h->lua, h->conn, h->req);
    /* HL_LUA_HOLD_CUT: the stream failed; Keel closes with no clean end. */
#endif
}

static void lua_hold_cancel(HlAsyncCont *self)
{
    HlLuaHoldCont *h = (HlLuaHoldCont *)self;
    lua_hold_detach(h);
    HL_OWNER_EXPECT(hl_owner_gone(&h->life->owner));
    if (h->life->stream && h->life->stream_gone)
        h->life->stream_gone(h->life->stream);
    hl_lua_req_commit_hangup(h->lua, h->life);
    hl_req_life_kill(h->life);
}

static void lua_hold_destroy(HlAsyncCont *self)
{
    HlLuaHoldCont *h = (HlLuaHoldCont *)self;
    if (hl_due_linked(&h->due)) HL_OWNER_NEVER("a holder was freed while still due");
    lua_hold_detach(h);
    hl_req_life_release(h->life);
    HL_LC_ADD(holds, -1);
    hl_alloc_free(h->alloc, h, sizeof *h);
}

static void lua_hold_complete(HlDue *d)
{
    HlAsyncCtx *actx = ((HlLuaHoldCont *)(void *)((char *)d - offsetof(HlLuaHoldCont, due)))->actx;
    hl_net_op_complete(actx->net_ctx, (HlSuspendOp *)&actx->op);
}

static void lua_hold_due(KlAsyncOp *op, void *user_data)
{
    HlLuaHoldCont *h = (HlLuaHoldCont *)((HlAsyncCtx *)user_data)->cont;
    (void)op;
    HL_OWNER_ENTRY(h->conn, &h->life->owner, "deadline");
    HL_OWNER_NOTE(&h->life->owner, "deadline");
    log_warn("[hull:c] a finished response was handed to Keel by its "
             "deadline, not at the exit of its entry");
    /* Completed here, outside any frame of the connection: the outcome is
     * applied as for a listed holder (an in-frame one relied on its frame's
     * return to answer, and that frame is long gone). */
    h->in_frame = 0;
    hl_due_complete_deadline(&h->lua->base.due, &h->due);
}

static void lua_hold_release(HlAsyncCtx *hold, int outcome)
{
    if (!hold) return;
    HlLuaHoldCont *h = (HlLuaHoldCont *)hold->cont;
    if (!hl_owner_release(&h->life->owner)) return;
    h->outcome = outcome;
    h->due.complete = lua_hold_complete;
    h->in_frame = h->lua->frame_life != h->life ? 0
                : h->lua->frame_dispatch ? 1 : 2;
    if (!h->in_frame)
        hl_due_join(&h->lua->base.due, &h->due);
    hold->op.on_deadline = lua_hold_due;
    hold->op.deadline_ms = 1;   /* past */
}

/* --vm-thread: the entry's run was abandoned (D1b.2 rule 1); the twin of
 * hl_js_vmt_abandoned. 1: touch nothing more; 0: the caller's own finish. */
int hl_lua_vmt_abandoned(HlLua *lua, HlReqLife *life, const HlVmtHttp *http)
{
    int by = hl_vmt_claimed_by(http);
    if (by == HL_VMT_CLAIM_COMPLETE) return 1;
    if (!life) return 0;
    switch (life->owner) {
    case HL_OWNER_HOLDER:
    case HL_OWNER_RELEASING:
        if (life->holder) {
            HlAsyncCtx *actx = (HlAsyncCtx *)life->holder;
            HL_OWNER_NOTE(&life->owner, "abandoned_cancel");
            hl_net_op_cancel(lua->base.net_ctx, (HlSuspendOp *)&actx->op);
        }
        return 1;
    case HL_OWNER_OP:
        return 1;
    default:
        return 0;
    }
}

int hl_lua_hold_open(HlLua *lua, KlHttpConn *conn, KlHttpRequest *req,
                     HlReqLife *life)
{
    if (!lua || !conn || !life || life->holder || life->owner != HL_OWNER_FREE)
        return -1;
    HlAsyncCtx *actx = hl_async_ctx_create(lua->server, lua->base.net_ctx,
                                           lua->base.alloc);
    if (!actx) return -1;
    HlLuaHoldCont *h = hl_alloc_malloc(lua->base.alloc, sizeof *h);
    if (!h) {
        hl_async_ctx_free(actx);
        return -1;
    }
    memset(h, 0, sizeof *h);
    HL_LC_ADD(holds, 1);
    h->base.resume  = lua_hold_resume;
    h->base.cancel  = lua_hold_cancel;
    h->base.destroy = lua_hold_destroy;
    h->lua = lua; h->conn = conn; h->req = req; h->alloc = lua->base.alloc;
    h->life = life; hl_req_life_retain(life);
    h->actx = actx;
    actx->cont = &h->base;
    if (hl_net_op_suspend(lua->base.net_ctx, (HlReqHandle *)conn,
                          (HlSuspendOp *)&actx->op) < 0) {
        lua_hold_destroy(&h->base);
        hl_async_ctx_free(actx);
        return -1;
    }
    life->holder = actx;
    HL_OWNER_EXPECT(hl_owner_hold(&life->owner));
    HL_OWNER_NOTE(&life->owner, "stream_open");
    return 0;
}

int hl_lua_hold_commit(HlLua *lua, HlReqLife *life, int clean)
{
    (void)lua;
    if (!life || !life->holder || life->owner != HL_OWNER_HOLDER) return 0;
    HL_OWNER_NOTE(&life->owner, "commit");
    lua_hold_release((HlAsyncCtx *)life->holder,
                     clean ? HL_LUA_HOLD_SEND : HL_LUA_HOLD_CUT);
    return life->owner == HL_OWNER_RELEASING;
}

void hl_lua_hold_frame_end(HlLua *lua, HlReqLife *life)
{
    if (!life || !life->holder || life->owner != HL_OWNER_RELEASING) return;
    HlAsyncCtx *actx = (HlAsyncCtx *)life->holder;
    HlLuaHoldCont *h = (HlLuaHoldCont *)actx->cont;
    if (!h->in_frame) return;   /* listed: the exit's */
    HlVmThread *vmt = lua->base.vm_thread;
    if (vmt && hl_vmt_on_vm_thread(vmt) &&
        !hl_vmt_claim_complete(hl_vmt_current_http(vmt))) {
        HL_OWNER_NOTE(&life->owner, "frame_complete_refused");
        return;   /* standby's: the loop-side branch cancels the holder */
    }
    HL_OWNER_NOTE(&life->owner, "frame_complete");
    HL_COMPLETION_BEGIN();
    hl_net_op_complete(actx->net_ctx, (HlSuspendOp *)&actx->op);
    HL_COMPLETION_END();
}

int hl_lua_run_end_holder(HlLua *lua, HlReqLife *life, int ok)
{
    (void)lua;
    if (!life) return 0;
    if (!life->holder || life->owner != HL_OWNER_HOLDER) {
#ifdef HL_ENABLE_HTTP_SERVER
        if (life->stream) (void)hl_lua_res_stream_finish(life, ok == 1);
#endif
        return 0;
    }
#ifdef HL_ENABLE_HTTP_SERVER
    int st = hl_lua_res_stream_finish(life, ok == 1);   /* -1: no stream */
#else
    int st = -1;   /* no HTTP response stream is composed in this build */
#endif
    int outcome = st >= 0 ? (st ? HL_LUA_HOLD_SEND : HL_LUA_HOLD_CUT)
                : ok == 1 ? HL_LUA_HOLD_SEND : HL_LUA_HOLD_ERROR;
    lua_hold_release((HlAsyncCtx *)life->holder, outcome);
    return 1;
}

/* --vm-thread (cap/vm_thread.h): an async resume runs on the VM thread. */
static void hl_lua_async_cancel(HlAsyncCont *self);
static void hl_lua_async_resume_impl(HlAsyncCont *self, void *driver);
typedef struct {
    HlAsyncCont *self;
    void *driver;
} hl_lua_async_resume_vmt_args;
static void hl_lua_async_resume_vmt_job(void *ud)
{
    hl_lua_async_resume_vmt_args *a = (hl_lua_async_resume_vmt_args *)ud;
    hl_lua_async_resume_impl(a->self, a->driver);
}
static void lua_async_resume_entry_body(HlAsyncCont *self, void *driver);
static void hl_lua_async_resume(HlAsyncCont *self, void *driver)
{
    int cm_saved;
    HL_COMPLETION_ENTRY_SAVE(cm_saved);
    lua_async_resume_entry_body(self, driver);
    HL_COMPLETION_ENTRY_RESTORE(cm_saved);
}

static void lua_async_resume_entry_body(HlAsyncCont *self, void *driver)
{
    HlLuaAsyncCont *lc = (HlLuaAsyncCont *)self;
    HlVmThread *vmt = lc->lua->base.vm_thread;
    if (vmt && !hl_vmt_on_vm_thread(vmt) && lc->holds && lc->life) {
        HlVmtHttp http = { -1, 0, 0, 0 };
        HlReqLife *life = lc->life;
        HlLua *lua = lc->lua;
        hl_req_life_retain(life);
        hl_lua_async_resume_vmt_args a = { self, driver };
        int rc = hl_vmt_run(vmt, hl_lua_async_resume_vmt_job, &a, &http, NULL);
        if (rc == HL_VMT_ABANDONED)
            (void)hl_lua_vmt_abandoned(lua, life, &http);
        hl_req_life_release(life);
        return;
    }
    if (vmt && !hl_vmt_on_vm_thread(vmt)) {
        hl_lua_async_resume_vmt_args a = { self, driver };
        (void)hl_vmt_run(vmt, hl_lua_async_resume_vmt_job, &a, NULL, NULL);
        return;
    }
    hl_lua_async_resume_impl(self, driver);
}

/* The end of a resume's frame with the run over (req_owner.h FrameEnd): does
 * this frame answer the request? Only when the request's connection is
 * free: anything else would answer over a suspended op, or the next request
 * on the connection. */
static int lua_frame_may_send(HlLuaAsyncCont *lc)
{
    if (!lc->life) return 1;
    if (hl_owner_frame_end(lc->life->owner, 1) == HL_FRAME_RUN_ONLY) return 0;
    if (hl_owner_frame_end(lc->life->owner, 1) == HL_FRAME_SEND)
        return hl_owner_send(&lc->life->owner);
    HL_OWNER_NEVER("a resume may not answer");
    log_error("[hull:c] a resumed request's connection is not its run's to "
              "answer; nothing is sent from this resume");
    return 0;
}

static void lua_async_resume_body(HlAsyncCont *self, void *driver);
static void hl_lua_async_resume_impl(HlAsyncCont *self, void *driver)
{
    HlLuaAsyncCont *lc = (HlLuaAsyncCont *)self;
    HlLua *lua = lc->lua;
    HlReqLife *fl = lc->holds ? lc->life : NULL;
    HL_OWNER_ENTRY(lc->holds ? (void *)lc->conn : NULL,
                   lc->life ? (void *)&lc->life->owner : NULL, "resume");
    hl_req_life_retain(fl);
    HlReqLife *saved = lua->frame_life;
    int saved_kind = lua->frame_dispatch;
    lua->frame_life = fl;
    lua->frame_dispatch = 0;
    lua_async_resume_body(self, driver);
    lua->frame_life = saved;
    lua->frame_dispatch = saved_kind;
    hl_lua_hold_frame_end(lua, fl);
    hl_req_life_release(fl);
}

static void lua_async_resume_body(HlAsyncCont *self, void *driver)
{
    HlLuaAsyncCont *lc = (HlLuaAsyncCont *)self;
    lc->settled = 1;
    HlLua *lua = lc->lua;
    lua_State *co = lc->co;
    KlHttpConn *conn = lc->conn;

    if (co && hl_lua_thread_is_abandoned(co)) {
        if (lc->is_main)
            hl_lua_release_owned_main(lua, co, &lc->thread_ref);
        return;
    }
    if (!co) return;
    /* The op that had the connection is over: this resume is a Keel frame
     * of the request (req_owner.h OpResume). */
    if (lc->holds) {
        lc->holds = 0;
        HL_OWNER_EXPECT(hl_owner_op_resumed(&lc->life->owner));
    }
    /* §3: its request was aborted (a pool job finished after the commit):
     * the result is dropped, none of the request's code runs. */
    if (lc->life && lc->life->terminal == HL_REQ_ABORTED) {
        hl_lua_async_cancel(self);
        return;
    }
    /* Defence in depth (audit 39): only a coroutine suspended on this wait
     * is resumed. One that is not suspended (running, dead, closed) or no
     * longer carries the parked mark is not this continuation's to run:
     * lua_resume would fail on it and the error path would close it -
     * possibly a thread that is running further up the C stack. It ends
     * through the error path below without being resumed. */
    int refused = (lua_status(co) != LUA_YIELD ||
                   *hl_lua_co_mark(co) != &hl_lua_parked_marker);
    /* The coroutine stays marked parked while its result is built below:
     * push_result allocates under lua_pcall, and a __gc finalizer that
     * allocation runs is app code that must not resume it (audit 36). The
     * mark is replaced by the resuming marker (or abandoned) right before
     * lua_resume. */

    /* Restore per-request context so C functions called during resume
     * (e.g., another http.async.get) can find the active connection */
    lua->active_co = co;
    lua->active_conn = conn;
    lua->frame_conn = conn;   /* a Lua wait with a connection suspended it: Keel's frame */
    lua->active_req = lc->req;
    lua->active_life = lc->life;
    lua->active_thread_ref = lc->thread_ref;
    /* Re-arm the deferred-teardown hook so a further yield inside the handler
     * carries it onto the next continuation. */
    lua->active_on_complete     = lc->on_complete;
    lua->active_on_complete_ctx = lc->on_complete_ctx;

    /* Push driver result onto the coroutine stack so lua_resume
     * delivers it as the return value of the yield point */
    /* The result is built on the main state under lua_pcall, then moved to
     * the coroutine. Built straight onto the suspended coroutine, an
     * allocation failure (a large db.async result, an http.fetch body near
     * the heap limit) raised with no handler anywhere on that path, and Lua
     * aborted the whole process. Now the memory error itself is handed to the
     * coroutine, which takes the error path below - one request fails. */
    int nargs = 0;
    int push_failed = 0;
    if (refused) {
        push_failed = 1;
    } else if (driver && lc->push_result) {
        lua_State *M = lua->L;
        if (!lua_checkstack(M, 3) || !lua_checkstack(co, 2)) {
            push_failed = -1;
        } else {
            lua_pushcfunction(M, hl_lua_async_push_k);
            lua_pushlightuserdata(M, lc);
            lua_pushlightuserdata(M, driver);
            if (lua_pcall(M, 2, 1, 0) != LUA_OK)
                push_failed = 1;            /* the error object is on M */
            lua_xmove(M, co, 1);            /* the result, or the error */
            nargs = 1;
        }
    }

    /* ...and the timer, so a further yield inside a timer handler carries it
     * too: hl_lua_async_cont_create reads active_timer. Without it the second
     * wait of a timer handler lost the timer, in_flight was never cleared,
     * and the timer never fired again. */
    void *saved_timer = lua->active_timer;
    lua->active_timer = lc->timer_ctx;

    int nres = 0;
    int status;
    if (push_failed) {
        /* Not resumed: the coroutine ends here, through the error path,
         * with the error object on top (or, with no stack room even for
         * that, whatever is on top - hl_lua_error_text reads any value). */
        status = refused ? LUA_ERRRUN : LUA_ERRMEM;
        /* The coroutine stays suspended in the binding's lua_yieldk, and the
         * op its continuation would read is freed once this returns: no one
         * may resume it again (audit 33). A refused one that already died
         * keeps its died mark (refused too, and reported dead). */
        if (!refused || *hl_lua_co_mark(co) != &hl_lua_died_marker)
            hl_lua_set_abandoned(co);
    } else {
        /* audit 6 M1: a stale txn must not be joined. The guard also resets
         * the session of every connection used since its last reset, here
         * and after the resume: Lua has no shared job queue, so this resume
         * is the only point where one run's code follows another's, and no
         * session state (user variables, GUCs, a role) crosses it - the
         * twin of hl_js_run_session_switch (audit convergence §7.1). */
        hl_db_registry_guard_stale_txns(lua->base.db_registry);
        /* A new run: budget.c. A resume of app.main itself keeps main's
         * deadline default (cap/run_watchdog.h). */
        HL_LUA_ARM_KIND(lua, co, co == lua->cli_main_co
                                     ? HL_RUN_MAIN : (HlRunKind)lc->run_kind);
        *hl_lua_co_mark(co) = &hl_lua_resuming_marker;   /* hl_lua_async_k_ok */
        status = lua_resume(co, lua->L, nargs, &nres);
        if (*hl_lua_co_mark(co) == &hl_lua_resuming_marker)
            *hl_lua_co_mark(co) = NULL;   /* no continuation took it */
        status = hl_lua_resume_status(co, lua->L, status);
        hl_db_registry_guard_stale_txns(lua->base.db_registry);  /* audit 6 M1: any open txn is stale now */
    }

    lua->active_timer           = saved_timer;
    lua->active_life            = NULL;
    lua->active_on_complete     = NULL;
    lua->active_on_complete_ctx = NULL;

    if (status == LUA_OK) {
        /* Handler completed */
        int cancelled = 0;
        if (lc->timer_ctx && nres > 0 &&
            lua_isboolean(co, -1) && !lua_toboolean(co, -1))
            cancelled = 1;

        /* CLI main coroutine just finished - stop the server so the
         * dispatching event loop returns. Detection is set-based: only
         * one coroutine is ever stored as cli_main_co (mutually
         * exclusive with server-mode handlers + timers + ws + sse, all
         * gated at registration). */
        int was_main = (lua->cli_main_co == co);

        /* The main coroutine's registry ref belongs to vt_lua_run_main, which
         * reads its results once the loop stops and then releases it. Released
         * here as well, the same slot went onto Lua's free list twice: the
         * next two luaL_ref calls returned one slot, so a later request's
         * parked coroutine lost its only reference and was resumed from freed
         * memory. */
        if (!was_main)
            luaL_unref(lua->L, LUA_REGISTRYINDEX, lc->thread_ref);
        lc->thread_ref = LUA_NOREF;
        lc->co = NULL;
        lua->active_thread_ref = LUA_NOREF;
        lua->active_co = NULL;
        lua->active_conn = NULL;
        lua->frame_conn = NULL;
        lua->active_req = NULL;

        (void)hl_req_life_commit(lc->life, HL_REQ_COMPLETED, NULL);   /* §3 */
        /* Handler that yielded has now completed - run any deferred-teardown
         * hook (e.g. ws on_close conn teardown). */
        if (lc->on_complete) {
            lc->on_complete(lua, lc->on_complete_ctx);
            lc->on_complete = NULL;
        }

        /* Attached mode - finalize + send the resumed handler's response entirely
         * behind the HTTP-feature seam, so this base-runtime object holds NO Keel
         * refs (a compute app composes no HTTP and must link zero Keel). The seam
         * ends a streamed body and transitions the conn to SENDING - needed both
         * on the poll backend (kl_async_complete alone does not drive a resumed
         * handler's send) and on the streaming-async multipart route resumed from
         * the body reader's on_data. */
        if (!hl_lua_run_end_holder(lua, lc->life, 1) && conn &&
            lua_frame_may_send(lc))
            hl_lua_http_resume_send(lua, conn, lc->req);

        /* Timer async completion: clear in_flight and reschedule.
         * Timers only exist in HTTP builds (app.every / app.daily); the
         * timer_ctx field is always NULL in CLI-only builds so the
         * branch is dead but the symbol reference would still need to
         * link - guard it out entirely. */
#ifdef HL_ENABLE_HTTP_SERVER
        if (lc->timer_ctx) {
            HlLuaTimer *t = (HlLuaTimer *)lc->timer_ctx;
            t->in_flight = 0;
            if (!cancelled)
                hl_lua_timer_reschedule(t);
        }
#else
        (void)cancelled;
#endif

        if (was_main && lua->base.async_ctx) {
            lua->cli_main_status = LUA_OK;
            lua->cli_main_co = NULL;
            hl_async_backend()->stop(lua->base.async_ctx);
        }
    } else if (status == LUA_YIELD) {
        /* Handler yielded again - new HlAsyncCtx already set up. The new
         * continuation captured co/conn/thread_ref, and the timer through
         * active_timer set above; the globals no longer describe a running
         * handler (audit 9 L6, as dispatch.c). */
        lua->active_thread_ref = LUA_NOREF;
        lua->active_co = NULL;
        lua->active_conn = NULL;
        lua->frame_conn = NULL;
        lua->active_req = NULL;
    } else {
        /* Error */
        char ebuf[512];
        const char *msg = refused
            ? "a Hull operation completed for a coroutine that was not "
              "waiting on it"
            : hl_lua_error_text(lua, co, -1, ebuf, sizeof(ebuf));
        int was_main = (lua->cli_main_co == co);
        if (conn)
            log_error("[hull:c] async lua handler error: %s",
                      msg ? msg : "(unknown)");
        else if (!was_main)   /* main: vt_lua_run_main reports it */
            log_error("[hull:timer] error: %s", msg ? msg : "(unknown)");

        /* A hull.async task that died uncaught: finish it, so its waiters
         * wake (audit 9 M3). A no-op for anything without a hook. */
        if (!was_main && !conn)
            hl_lua_task_failed_now(lua, lc->thread_ref, msg);

        /* As on success: the main coroutine's ref is vt_lua_run_main's. */
        if (!was_main)
            luaL_unref(lua->L, LUA_REGISTRYINDEX, lc->thread_ref);
        lc->thread_ref = LUA_NOREF;
        lc->co = NULL;
        lua->active_thread_ref = LUA_NOREF;
        lua->active_co = NULL;
        lua->active_conn = NULL;
        lua->frame_conn = NULL;
        lua->active_req = NULL;

        (void)hl_req_life_commit(lc->life, HL_REQ_FAILED, NULL);   /* §3 */
        /* Run any deferred-teardown hook (handler errored after yielding). */
        if (lc->on_complete) {
            lc->on_complete(lua, lc->on_complete_ctx);
            lc->on_complete = NULL;
        }

#ifdef HL_ENABLE_HTTP_SERVER
        if (!hl_lua_run_end_holder(lua, lc->life, 0) && conn &&
            lua_frame_may_send(lc))
            hl_lua_http_resume_error(lua, conn, lc->req);  /* 500 + send, behind the seam */
#endif

        /* Timer error: clear in_flight and reschedule anyway. CLI-only
         * builds have no timers, so this branch is dead - guard out. */
#ifdef HL_ENABLE_HTTP_SERVER
        if (lc->timer_ctx) {
            HlLuaTimer *t = (HlLuaTimer *)lc->timer_ctx;
            t->in_flight = 0;
            hl_lua_timer_reschedule(t);
        }
#endif

        if (was_main && lua->base.async_ctx) {
            lua->cli_main_status = status;   /* closed: lua_status reads OK */
            lua->cli_main_co = NULL;
            hl_async_backend()->stop(lua->base.async_ctx);
        }
    }
}

/*
 * Cancel the Lua handler - free the coroutine registry ref without
 * invoking the handler.
 */
static void hl_lua_async_cancel(HlAsyncCont *self)
{
    HlLuaAsyncCont *lc = (HlLuaAsyncCont *)self;
    HlLua *lua = lc->lua;
    lc->settled = 1;
    int was_attached = lc->conn != NULL;   /* §3 */
    /* Keel cancelled the op that had the connection (req_owner.h Hangup). */
    if (lc->holds) {
        lc->holds = 0;
        HL_OWNER_EXPECT(hl_owner_gone(&lc->life->owner));
    }

    if (lc->is_main) {
        /* app.main's coroutine is owned by vt_lua_run_main, which releases
         * its ref once the loop stops. A cancel at shutdown (pool teardown,
         * the SMTP sweep) comes after that: unref'd here as well, the slot
         * went onto the free list twice, and the parked mark was written
         * into a coroutine that may already have been collected. Touched
         * only while main is still alive. */
        if (lua->cli_main_co == lc->co)
            hl_lua_set_abandoned(lc->co);   /* audit 33, as below */
        else
            hl_lua_release_owned_main(lua, lc->co, &lc->thread_ref);
        lc->thread_ref = LUA_NOREF;
        lc->co = NULL;
    } else {
        /* Never resumed, and never resumable: it stays suspended in the
         * binding's lua_yieldk with the op about to be freed. The app may
         * still hold it (coroutine.running()); merely unparked,
         * coroutine.resume ran the continuation on the freed op (audit 33). */
        hl_lua_set_abandoned(lc->co);
        if (lc->thread_ref != LUA_NOREF) {
            luaL_unref(lua->L, LUA_REGISTRYINDEX, lc->thread_ref);
            lc->thread_ref = LUA_NOREF;
            lc->co = NULL;
        }
    }
    /* Its connection is gone: so is the snapshot its 500 would have kept
     * (audit 12). */
    hl_res_base_forget_conn(&lua->res_bases, lc->conn);
    lc->conn = NULL;
    /* §3: it held the connection, so the client hung up. */
    if (was_attached) hl_lua_req_commit_hangup(lua, lc->life);
    /* The handler will never complete, so this is its end too: run the
     * completion hook (end the request's life, tear down a ws conn) rather
     * than leaving objects that point into a closed connection usable. */
    if (lc->on_complete) {
        lc->on_complete(lua, lc->on_complete_ctx);
        lc->on_complete = NULL;
    }
#ifdef HL_ENABLE_HTTP_SERVER
    /* A timer handler's wait that is cancelled ends the handler too: clear
     * in_flight and reschedule, as its completion would. Left set, every
     * later fire saw it in flight and only retried (audit 15). Not at
     * shutdown: the loop is going away. */
    if (lc->timer_ctx) {
        HlLuaTimer *t = (HlLuaTimer *)lc->timer_ctx;
        lc->timer_ctx = NULL;
        t->in_flight = 0;
        if (!lua->base.shutting_down && lua->base.async_ctx)
            hl_lua_timer_reschedule(t);
    }
#endif
}

/*
 * Destroy the cont struct. Does NOT free the coroutine ref - that's
 * managed by the resume/cancel functions above.
 */
static void hl_lua_async_destroy(HlAsyncCont *self)
{
    HlLuaAsyncCont *lc = (HlLuaAsyncCont *)self;
    /* Destroyed before it was ever resumed or cancelled: the operation that
     * made it failed to arm, and the handler carries on (it got an error).
     * Its coroutine is not waiting on anything - left marked parked, it
     * refused coroutine.resume / close for good. */
    if (!lc->settled && (!lc->is_main || lc->lua->cli_main_co == lc->co))
        hl_lua_set_parked(lc->co, 0);
    if (lc->holds)   /* never suspended: the frame has its connection back */
        HL_OWNER_EXPECT(hl_owner_undo_op(&lc->life->owner));
    hl_req_life_release(lc->life);
    HL_LC_ADD(lua_conts, -1);
    hl_alloc_free(lc->alloc, lc, sizeof(HlLuaAsyncCont));
}

/*
 * Create a Lua async continuation.
 * push_result: called on resume to push driver result onto Lua stack.
 *              NULL for sleep (no result to push).
 */
HlAsyncCont *hl_lua_async_cont_create(HlLua *lua, HlAllocator *alloc,
                                       HlLuaPushResultFn push_result)
{
    /* A terminal notification has no request owner to retain a continuation.
     * Every binding checks before arming; this is the last native backstop. */
    if (lua->notification_co && lua->active_co == lua->notification_co) {
        log_error("[hull:signal] a notification attempted to park");
        return NULL;
    }
    HlLuaAsyncCont *lc = hl_alloc_malloc(alloc, sizeof(HlLuaAsyncCont));
    if (!lc) return NULL;
    HL_LC_ADD(lua_conts, 1);

    lc->base.resume  = hl_lua_async_resume;
    lc->base.cancel  = hl_lua_async_cancel;
    lc->base.destroy = hl_lua_async_destroy;
    lc->lua         = lua;
    lc->alloc       = alloc;
    lc->push_result = push_result;
    lc->base.due    = &lua->base.due;
    lc->life        = lua->active_life;
    lc->holds       = 0;
    /* Every wait of a request with its connection takes it here, a parked
     * body read too, before its op is armed: undone if it never is. */
    if (lua->active_conn && lc->life && !hl_owner_take_op(&lc->life->owner)) {
        HL_OWNER_NEVER("a wait was refused");
        log_error("[hull:c] a wait was refused: the request's connection is "
                  "not its run's to suspend");
        HL_LC_ADD(lua_conts, -1);
        hl_alloc_free(alloc, lc, sizeof(HlLuaAsyncCont));
        return NULL;
    }
    lc->holds = lua->active_conn != NULL && lc->life != NULL;
    HL_OWNER_NOTE(lc->life ? &lc->life->owner : NULL, lc->holds ? "wait conn=1" : "wait conn=0");
    hl_req_life_retain(lc->life);

    /* Capture per-request coroutine state so multiple connections can
     * be suspended concurrently without clobbering each other */
    lc->co         = lua->active_co;
    lc->thread_ref = lua->active_thread_ref;
    lc->run_kind   = lua->run_kind;   /* the resume's deadline (§6.2) */
    lc->conn       = lua->active_conn;
    lc->req        = lua->active_req;
    lc->timer_ctx  = lua->active_timer;  /* inherit timer ctx if in timer callback */
    lc->on_complete     = lua->active_on_complete;     /* deferred-teardown hook */
    lc->on_complete_ctx = lua->active_on_complete_ctx;
    lc->settled         = 0;
    lc->is_main         = (lc->co != NULL && lc->co == lua->cli_main_co);
    hl_lua_set_parked(lc->co, 1);

    return &lc->base;
}

/*
 * Set the timer context on a Lua async continuation.
 * Called by the timer trampoline so that async resume can reschedule.
 */
void hl_lua_async_cont_set_timer(HlAsyncCont *cont, void *timer)
{
    HlLuaAsyncCont *lc = (HlLuaAsyncCont *)cont;
    lc->timer_ctx = timer;
}

/* A primitive that waits may only run on the coroutine the runtime is
 * driving: its continuation resumes lua->active_co, and lua_yieldk raises only
 * after the op is armed. So check first. Not yieldable: module load (require
 * runs under lua_pcall), a C callback such as string.gsub or table.sort.
 * Yieldable but not active_co: a coroutine the app created itself. */
/* The handler of a request test.get dispatched: its response lives on
 * test.get's stack and is gone once test.get returns, so a wait there would
 * resume into a freed response (audit 45). The request entries name that
 * handler's coroutine (HlLua.test_req_co); a task runs on its own. */
static int lua_in_no_conn_request(lua_State *L, const HlLua *lua)
{
    return lua->test_req_co != NULL && L == lua->test_req_co;
}

/* A request's wait takes its connection (req_owner.h): not while something
 * else has it. Every wait asks before it makes anything, so the refusal has
 * its code; hl_lua_async_cont_create refusing is the backstop. */
static int lua_owner_refuses_wait(const HlLua *lua)
{
    return lua->active_conn && lua->active_life &&
           lua->active_life->owner != HL_OWNER_FREE;
}

int hl_lua_can_wait(lua_State *L)
{
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_lua");
    HlLua *lua = (HlLua *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    if (!lua || !lua_isyieldable(L) || L != lua->active_co)
        return 0;
    if (L == lua->notification_co)
        return 0;
    if (lua->base.shutting_down)   /* audit 29, see hl_lua_check_can_wait */
        return 0;
    if (lua_in_no_conn_request(L, lua))   /* audit 45 */
        return 0;
    if (lua_owner_refuses_wait(lua))
        return 0;
    if (hl_lua_budget_charge(L, 0) != 0)   /* C audit L1, see below */
        return 0;
    const char *txn = hl_db_registry_open_txn(lua->base.db_registry);
    /* Always NULL only in a DB-less build (the inline stub). */
    // cppcheck-suppress knownConditionTrueFalse
    return txn == NULL;
}

int hl_lua_check_can_wait(lua_State *L, const char *what)
{
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_lua");
    HlLua *lua = (HlLua *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    if (!lua || !lua_isyieldable(L) || L != lua->active_co)
        return hl_lua_refuse(L, HL_LUA_REFUSAL_WAIT "%s can only wait in a handler, a task or "
                          "app.main - not while a module loads, inside a C "
                          "callback such as string.gsub or table.sort, or in "
                          "a coroutine the app created", what);
    if (L == lua->notification_co)
        return hl_lua_refuse(L, HL_LUA_REFUSAL_WAIT
                             "%s cannot wait in a request-abort notification", what);
    /* At teardown nothing that waits can complete (audit 29): the loop never
     * runs again, so a timer or op armed now - from a __gc finalizer
     * lua_close runs, or code a cancelled op resumes - and the ctx it tracks
     * after the teardown sweep would be stranded. One gate for every wait
     * (sleep, http.fetch, db.async, compute, gpu, ssh, smtp,
     * worker.dispatch, tui.poll). */
    if (lua_owner_refuses_wait(lua))
        return hl_lua_refuse(L, HL_LUA_REFUSAL_WAIT "%s cannot wait: the request's "
                          "connection is not its handler's to suspend", what);
    if (lua->base.shutting_down)
        return hl_lua_refuse(L, HL_LUA_REFUSAL_WAIT "%s cannot wait: the runtime is shutting down",
                          what);
    if (lua_in_no_conn_request(L, lua))
        return hl_lua_refuse(L, HL_LUA_REFUSAL_WAIT "%s cannot wait in a request "
                          "test.get dispatches: its response is gone once "
                          "test.get returns; test the waiting code from the "
                          "test case itself, or through test.run_main", what);
    /* A run that is over - its deadline passed, its budget spent - does not
     * park (C audit L1). The trip lands at the next instruction, but a
     * binding that parks runs none: under --vm-thread an abandoned run
     * whose stuck native call returned straight into a wait parked after
     * standby had already answered its connection 503, and its resume came
     * back with a fresh deadline to a shut socket. Raise the trip here. */
    if (hl_lua_budget_charge(L, 0) != 0)
        return hl_lua_budget_raise(L);
    /* Another request, SSE event or timer runs while this one is parked, on
     * the SAME connection: a transaction held across the wait was rolled
     * back under it (or joined by the other entry), and the rest of this
     * handler then autocommitted (audit 5 M1, db_registry.h). */
    const char *txn = hl_db_registry_open_txn(lua->base.db_registry);
    /* Always NULL only in a DB-less build (the inline stub). */
    // cppcheck-suppress knownConditionTrueFalse
    if (txn)
        return hl_lua_refuse(L, HL_LUA_REFUSAL_WAIT "%s cannot wait while a transaction is open on "
                          "database connection '%s': other requests use the "
                          "same connection while this one waits. Commit or "
                          "roll back first - on MySQL also SET autocommit = 1 and "
                          "UNLOCK TABLES - (and do the waiting outside "
                          "db.batch)", what, txn);
    return 0;
}

/* ── hull.sleep(ms) ───────────────────────────────────────────────── */

/*
 * hull.sleep(ms) - yield the handler for `ms` milliseconds.
 * Uses KlAsyncOp deadline (no driver, no FD). The Keel deadline sweep
 * fires hl_async_on_deadline_sleep, which calls kl_async_complete.
 */
/* A detached sleep still pending at teardown (HlAsyncCtx.on_shutdown). */
static void lua_sleep_shutdown(HlAsyncCtx *ctx, HlAsyncBackendCtx *loop)
{
    if (loop && ctx->detached_timer > 0)
        hl_async_backend()->timer_cancel(loop, (uint64_t)ctx->detached_timer);
    ctx->detached_timer = 0;
}

static int lua_hull_sleep(lua_State *L)
{
    lua_Integer ms = luaL_checkinteger(L, 1);
    if (ms <= 0) return 0; /* no-op for zero/negative */

    /* Retrieve runtime context */
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_lua");
    HlLua *lua = (HlLua *)lua_touserdata(L, -1);
    lua_pop(L, 1);

    if (!lua || !lua->base.async_ctx)
        return luaL_error(L, "hull.sleep() requires an active event loop");
    hl_lua_check_can_wait(L, "hull.sleep()");

    KlHttpServer *server = lua->server;
    KlHttpConn *conn = lua->active_conn;

    /* Create async ctx */
    HlAsyncCtx *ctx = hl_async_ctx_create(server, lua->base.net_ctx, lua->base.alloc);
    if (!ctx)
        return luaL_error(L, "hull.sleep(): out of memory");

    /* Create Lua continuation (no push_result - sleep has no return value) */
    HlAsyncCont *cont = hl_lua_async_cont_create(lua, lua->base.alloc, NULL);
    if (!cont) {
        hl_async_ctx_free(ctx);
        return luaL_error(L, "hull.sleep(): out of memory");
    }
    ctx->cont = cont;

    if (conn) {
        /* Attached mode: use KlAsyncOp deadline via kl_async_suspend */
        ctx->op.deadline_ms = hl_async_backend()->monotonic_ms() + (uint64_t)ms;
        ctx->op.on_deadline = hl_async_on_deadline_sleep;
        ctx->driver = NULL;
        ctx->free_driver = NULL;
        ctx->detached = 0;

        if (hl_net_op_suspend(lua->base.net_ctx, (HlReqHandle *)conn, (HlSuspendOp *)&ctx->op) < 0) {
            ctx->cont->destroy(ctx->cont);
            hl_async_ctx_free(ctx);
            return luaL_error(L, "hull.sleep(): failed to suspend connection");
        }
    } else {
        /* Detached mode: schedule via the async backend vtable. The
         * underlying loop is the same one KlHttpServer drives (wrapped in
         * wire_caps), so the timer fires alongside HTTP work. */
        ctx->driver = NULL;
        ctx->free_driver = NULL;
        ctx->detached = 1;

        const HlAsyncBackend *be = hl_async_backend();
        uint64_t tid = be->timer_add(lua->base.async_ctx, (uint64_t)ms,
                                      hl_detached_timer_fire, ctx);
        if (tid == 0) {
            ctx->cont->destroy(ctx->cont);
            hl_async_ctx_free(ctx);
            return luaL_error(L, "hull.sleep(): failed to add timer");
        }
        /* No request holds it: teardown cancels the timer and releases the
         * coroutine (audit 14). */
        ctx->detached_timer = (int64_t)tid;
        ctx->on_shutdown = lua_sleep_shutdown;
        hl_lua_async_track(lua, ctx);
    }

    return lua_yieldk(L, 0, 0, NULL);
}

/* ── A task's failure hook (audit 9 M3) ───────────────────────────── */

/* hull._spawn(fn, on_fail): when fn's coroutine dies with an error that its
 * own code did not catch - a tripped instruction budget, which pcall
 * re-raises, or a memory error in the task wrapper - on_fail(message) runs
 * as an entry of its own, on the main thread, under a freshly armed budget.
 *
 * hull._async marks a task done from inside the task, after pcall(fn): a
 * task that tripped the budget after its first yield never got there, so its
 * waiters (task:wait, hull.gather / map, jobs.run_worker) stayed parked for
 * good and hull._running stayed raised. Lua cannot finish the task from the
 * dead coroutine - the trip is sticky for that run - so the runtime calls the
 * hook once the run is over.
 *
 * The hooks live in a weak-keyed registry table, keyed by the task's thread:
 * a task that returns is unreferenced and its entry goes with it. */
static const char hl_lua_task_fail_key = 0;

/* Pushes and removes the failure hook of the thread at the top of L's stack
 * (popping the thread): 1 with the hook on the stack, 0 with nothing pushed.
 * Allocates nothing. */
static int task_take_hook(lua_State *L)
{
    if (lua_rawgetp(L, LUA_REGISTRYINDEX, &hl_lua_task_fail_key) != LUA_TTABLE) {
        lua_pop(L, 2);
        return 0;
    }
    lua_pushvalue(L, -2);                /* thread */
    if (lua_rawget(L, -2) != LUA_TFUNCTION) {
        lua_pop(L, 3);
        return 0;
    }
    lua_pushvalue(L, -3);                /* thread */
    lua_pushnil(L);
    lua_rawset(L, -4);                   /* t[thread] = nil: an existing key */
    lua_replace(L, -3);                  /* hook where the thread was */
    lua_pop(L, 1);                       /* the table */
    return 1;
}

static int task_hook_call(lua_State *L)
{
    const char *msg = (const char *)lua_touserdata(L, 2);
    lua_settop(L, 1);
    lua_pushstring(L, msg ? msg : "(an error)");
    lua_call(L, 1, 0);
    return 0;
}

/* Run the hook at the top of lua->L's stack (popped) with msg, as an entry. */
static void task_hook_run(HlLua *lua, const char *msg)
{
    lua_State *L = lua->L;
    if (!lua_checkstack(L, 3)) {
        lua_pop(L, 1);
        log_error("[hull:async] a failed task's waiters could not be woken");
        return;
    }
    /* Nothing of the run that ended is active while the hook runs, and what
     * this clobbers - the active run's state, its budget and SQL budget
     * binding, its completion hook - is put back after, as lua_task_fire
     * does (audit 12: a hook run from inside a resumed run's error branch
     * left that run with the hook's budget, and an op the hook made captured
     * the run's on_complete). */
    lua_State     *saved_co   = lua->active_co;
    int            saved_ref  = lua->active_thread_ref;
    KlHttpConn    *saved_conn = lua->active_conn;
    KlHttpRequest *saved_req  = lua->active_req;
    void          *saved_tmr  = lua->active_timer;
    struct HlReqLife *saved_oc_life = lua->active_life;
    void         (*saved_oc)(struct HlLua *, void *) = lua->active_on_complete;
    void          *saved_oc_ctx = lua->active_on_complete_ctx;
    HlLuaBudget    saved_budget = lua->budget;
    /* And its wall-clock deadline: the arm below sets the hook's own, as
     * hull._task's fire does (audit 14: the run the hook interrupted came
     * back with the hook's deadline, or none). */
    uint64_t       saved_deadline = hl_run_watch_save(&lua->run_watch);
#ifdef HL_ENABLE_DB
    HlDbBudgetBinding saved_db_budget = hl_db_budget_current();
#endif
    lua->active_co              = NULL;
    lua->active_thread_ref      = LUA_NOREF;
    lua->active_conn            = NULL;
    lua->active_req             = NULL;
    lua->active_timer           = NULL;
    lua->active_on_complete     = NULL;
    lua->active_life            = NULL;
    lua->active_on_complete_ctx = NULL;

    hl_db_registry_guard_stale_txns(lua->base.db_registry);
    HL_LUA_ARM(lua, L);   /* a run of its own: the task's run is over */
    lua_pushcfunction(L, task_hook_call);
    lua_insert(L, -2);
    lua_pushlightuserdata(L, (void *)(uintptr_t)msg);   /* read only */
    if (lua_pcall(L, 2, 0, 0) != LUA_OK) {
        char ebuf[512];
        log_error("[hull:async] failed task: %s",
                  hl_lua_error_text(lua, L, -1, ebuf, sizeof(ebuf)));
        lua_pop(L, 1);
    }
    hl_db_registry_guard_stale_txns(lua->base.db_registry);

    lua->active_co              = saved_co;
    lua->active_thread_ref      = saved_ref;
    lua->active_conn            = saved_conn;
    lua->active_req             = saved_req;
    lua->active_timer           = saved_tmr;
    lua->active_on_complete     = saved_oc;
    lua->active_life            = saved_oc_life;
    lua->active_on_complete_ctx = saved_oc_ctx;
    lua->budget                 = saved_budget;
    hl_run_watch_restore(&lua->run_watch, saved_deadline);
#ifdef HL_ENABLE_DB
    hl_db_budget_restore(saved_db_budget);
#endif
}

/* From the end of a resumed run (hl_lua_async_resume's error branch): the
 * coroutine `thread_ref` names died with msg. */
static void hl_lua_task_failed_now(HlLua *lua, int thread_ref, const char *msg)
{
    lua_State *L = lua->L;
    if (thread_ref == LUA_NOREF || thread_ref == LUA_REFNIL ||
        !lua_checkstack(L, 4))
        return;
    lua_rawgeti(L, LUA_REGISTRYINDEX, thread_ref);
    if (task_take_hook(L))
        task_hook_run(lua, msg);
}

typedef struct {
    HlLua *lua;
    int    hook_ref;
    char   msg[512];
} HlLuaTaskFail;

static void task_fail_fire(void *user_data)
{
    HlLuaTaskFail *f = (HlLuaTaskFail *)user_data;
    lua_State *L = f->lua->L;
    if (lua_checkstack(L, 4)) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, f->hook_ref);
        luaL_unref(L, LUA_REGISTRYINDEX, f->hook_ref);
        task_hook_run(f->lua, f->msg);
    } else {
        luaL_unref(L, LUA_REGISTRYINDEX, f->hook_ref);
    }
    free(f);
}

/* From inside the spawner's run (lua_hull_spawn's first resume failed): the
 * spawner's run may be the one that tripped, so the hook runs later, from
 * the loop. The thread is at the top of L's stack (popped). */
static void hl_lua_task_failed_later(HlLua *lua, lua_State *L, const char *msg)
{
    /* msg may live on the dead task's stack, and the task is reachable only
     * through the thread on L's stack until task_take_hook swaps it for the
     * hook: copy it now. */
    char mbuf[512];
    snprintf(mbuf, sizeof mbuf, "%s", msg ? msg : "(an error)");
    if (!task_take_hook(L))
        return;
    if (!lua->base.async_ctx || lua->base.shutting_down) {
        lua_pop(L, 1);
        /* No loop, or one going away: nothing can be waiting on the task,
         * and a 0 ms timer armed now would never fire - its record was
         * left behind (audit 19). */
        return;
    }
    /* The ref first: luaL_ref can raise (out of memory), and nothing is
     * held yet that the raise would leak (audit 17: the calloc was). Its
     * caller has already put its own state back. */
    int hook_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    HlLuaTaskFail *f = calloc(1, sizeof *f);
    if (!f) {
        luaL_unref(L, LUA_REGISTRYINDEX, hook_ref);
        log_error("[hull:async] a failed task's waiters could not be woken");
        return;
    }
    f->lua = lua;
    f->hook_ref = hook_ref;
    snprintf(f->msg, sizeof f->msg, "%s", mbuf);
    if (hl_async_backend()->timer_add(lua->base.async_ctx, 0,
                                      task_fail_fire, f) == 0) {
        luaL_unref(L, LUA_REGISTRYINDEX, f->hook_ref);
        free(f);
        log_error("[hull:async] a failed task's waiters could not be woken");
    }
}

/* hull._spawn(fn) - spawn fn in a detached coroutine running on the event loop.
 *
 * Private: apps reach it through hull.async (hull._async), which wraps the body
 * so it can be joined. This is the raw fire-and-forget primitive underneath.
 * The body may call async-yielding primitives (hull.sleep, compute.async,
 * http.fetch, db.async); those capture `lua->active_co` at suspension, so we
 * set active_co (+ dispatch bookkeeping) to the bg coroutine for its first
 * resume. Subsequent resumes go through hl_lua_async_resume, which sets it
 * itself. A registry ref keeps the coroutine alive until it returns (here on a
 * synchronous finish, or later in hl_lua_async_resume's OK/error branches).
 *
 * Detached = fire-and-forget (no join). Used by jobs.run_worker's concurrency
 * (N in-flight claim-loops) and by hull.tui (tui.async aliases this). */
int lua_hull_spawn(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    int has_hook = !lua_isnoneornil(L, 2);
    if (has_hook)
        luaL_checktype(L, 2, LUA_TFUNCTION);
    lua_settop(L, 2);

    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_lua");
    HlLua *lua = (HlLua *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    if (!lua)
        return luaL_error(L, "hull._spawn: no runtime context");
    /* At teardown (a __gc finalizer lua_close runs) the loop is going away,
     * as hull._task.spawn refuses (audit 29): the task runs inline and a
     * wait in it armed a timer and tracked its ctx after the teardown sweep,
     * stranded. */
    if (lua->base.shutting_down)
        return luaL_error(L, "hull.async(): the runtime is shutting down");

    lua_State *co = lua_newthread(L);
    if (has_hook) {
        /* The failure hook (audit 9 M3), keyed by the thread, weakly. */
        if (lua_rawgetp(L, LUA_REGISTRYINDEX, &hl_lua_task_fail_key) != LUA_TTABLE) {
            lua_pop(L, 1);
            lua_newtable(L);
            lua_newtable(L);
            lua_pushliteral(L, "k");
            lua_setfield(L, -2, "__mode");
            lua_setmetatable(L, -2);
            lua_pushvalue(L, -1);
            lua_rawsetp(L, LUA_REGISTRYINDEX, &hl_lua_task_fail_key);
        }
        lua_pushvalue(L, -2);   /* the thread */
        lua_pushvalue(L, 2);    /* the hook */
        lua_rawset(L, -3);
        lua_pop(L, 1);
    }
    int co_ref = luaL_ref(L, LUA_REGISTRYINDEX);

    lua_pushvalue(L, 1);
    lua_xmove(L, co, 1);

    /* The task inherits none of its spawner's per-dispatch context. A
     * continuation it creates captures all of these: with the spawner's timer
     * its completion would clear the timer's in_flight and reschedule it while
     * the timer's own handler still runs; with the spawner's teardown hook (a
     * ws on_close) it would run that teardown a second time. */
    lua_State      *saved_co         = lua->active_co;
    int             saved_thread_ref = lua->active_thread_ref;
    KlHttpConn     *saved_conn       = lua->active_conn;
    KlHttpRequest  *saved_req        = lua->active_req;
    void           *saved_timer      = lua->active_timer;
    struct HlReqLife *saved_oc_life = lua->active_life;
    void          (*saved_oc)(struct HlLua *, void *) = lua->active_on_complete;
    void           *saved_oc_ctx     = lua->active_on_complete_ctx;

    lua->active_co              = co;
    lua->active_thread_ref      = co_ref;
    lua->active_conn            = NULL;  /* bg is always detached */
    lua->active_req             = NULL;
    lua->active_timer           = NULL;
    lua->active_on_complete     = NULL;
    lua->active_life            = NULL;
    lua->active_on_complete_ctx = NULL;

    int nres = 0;
    int sr   = lua_resume(co, L, 0, &nres);
    sr = hl_lua_resume_status(co, L, sr);   /* a bare yield: an error */

    /* The spawner's state back before anything below that can raise (a
     * luaL_ref out of memory; the trip): a raise skipped it (audit 17). */
    lua->active_co              = saved_co;
    lua->active_thread_ref      = saved_thread_ref;
    lua->active_conn            = saved_conn;
    lua->active_req             = saved_req;
    lua->active_timer           = saved_timer;
    lua->active_on_complete     = saved_oc;
    lua->active_life            = saved_oc_life;
    lua->active_on_complete_ctx = saved_oc_ctx;

    if (sr == LUA_OK) {
        luaL_unref(L, LUA_REGISTRYINDEX, co_ref);
    } else if (sr == LUA_YIELD) {
        /* Bg yielded; hl_lua_async_resume owns cleanup when it returns. */
    } else {
        char ebuf[512];
        const char *msg = hl_lua_error_text(lua, co, -1, ebuf, sizeof(ebuf));
        log_error("[hull:async] coroutine error: %s", msg);
        /* A task's failure hook runs later, from the loop (audit 9 M3). The
         * thread on L's stack keeps the task alive once co_ref is gone. */
        int pushed = lua_checkstack(L, 4);
        if (pushed)
            lua_rawgeti(L, LUA_REGISTRYINDEX, co_ref);
        luaL_unref(L, LUA_REGISTRYINDEX, co_ref);
        if (pushed)
            hl_lua_task_failed_later(lua, L, msg);
    }

    /* The task ran on the spawner's budget: a task that tripped it ended
     * the spawner's run too. The spawner's hook still had its stride to go,
     * so it ran on past the limit; raise the trip here (audit 17). */
    if (hl_lua_budget_tripped(L))
        return hl_lua_budget_raise(L);
    return 0;
}

/* ── hull._task: detached tasks (the twin of JS hull:_task) ───────────
 *
 * require("hull._task").spawn(fn) runs fn on a loop turn of its own (a
 * zero-delay backend timer), after the entry that spawned it has finished,
 * as a run that belongs to nothing: no request, connection, timer or
 * teardown hook is active, so every op it makes runs detached and a `res`
 * its closure captured belongs to a request that is over.
 *
 * hull._spawn (under hull.async) runs its body at once, inside the
 * spawner's run: a body that must not run on the request's clock or inside
 * its transaction had to wait first (hull.sleep), and a wait is refused
 * while a transaction is open (hl_lua_check_can_wait) - so under db.batch /
 * transaction middleware there was no way out of the request. A task fires
 * from the loop, after the request (and its transaction) ended.
 *
 * The task is an entry like the others: its own coroutine, so it may wait;
 * its own instruction budget; a stale transaction rolled back before and
 * after it. An error is logged, never raised into the spawner, which has
 * moved on. Pending tasks are released by hl_lua_free.
 *
 * Stdlib-only (an underscore module): auth-flows defers its mail with it. */

typedef struct HlLuaTask {
    struct HlLuaTask *next;
    struct HlLuaTask *prev;
    HlLua            *lua;
    int               fn_ref;
    uint64_t          timer_id;
} HlLuaTask;

static void lua_task_unlink(HlLuaTask *t)
{
    if (t->prev) t->prev->next = t->next;
    else         t->lua->tasks = t->next;
    if (t->next) t->next->prev = t->prev;
    t->next = t->prev = NULL;
}

/* The task's coroutine, made under lua_pcall: lua_newthread and luaL_ref
 * allocate, and a memory error raised from a timer callback has no handler
 * (Lua would abort the process). */
typedef struct {
    int        fn_ref;
    int        co_ref;
    lua_State *co;
} HlLuaTaskPrep;

static int lua_task_prepare_k(lua_State *L)
{
    HlLuaTaskPrep *p = (HlLuaTaskPrep *)lua_touserdata(L, 1);
    lua_State *co = lua_newthread(L);
    lua_rawgeti(co, LUA_REGISTRYINDEX, p->fn_ref);
    p->co_ref = luaL_ref(L, LUA_REGISTRYINDEX);   /* pops the thread */
    p->co = co;
    return 0;
}

/* --vm-thread (cap/vm_thread.h): a hull._task run runs on the VM thread. */
static void lua_task_fire_impl(void *user);
typedef struct {
    void *user;
} lua_task_fire_vmt_args;
static void lua_task_fire_vmt_job(void *ud)
{
    lua_task_fire_vmt_args *a = (lua_task_fire_vmt_args *)ud;
    lua_task_fire_impl(a->user);
}
static void lua_task_fire(void *user)
{
    HlVmThread *vmt = ((HlLuaTask *)user)->lua->base.vm_thread;
    if (vmt && !hl_vmt_on_vm_thread(vmt)) {
        lua_task_fire_vmt_args a = { user };
        (void)hl_vmt_run(vmt, lua_task_fire_vmt_job, &a, NULL, NULL);
        return;
    }
    lua_task_fire_impl(user);
}

static void lua_task_fire_impl(void *user)
{
    HlLuaTask *t = (HlLuaTask *)user;
    HlLua *lua = t->lua;
    lua_State *L = lua->L;
    HlLuaTaskPrep prep = { t->fn_ref, LUA_NOREF, NULL };
    lua_task_unlink(t);
    hl_alloc_free(lua->base.alloc, t, sizeof *t);

    if (!lua_checkstack(L, 3)) {
        luaL_unref(L, LUA_REGISTRYINDEX, prep.fn_ref);
        log_error("[hull:lua] spawned task error: out of stack");
        return;
    }
    lua_pushcfunction(L, lua_task_prepare_k);
    lua_pushlightuserdata(L, &prep);
    int prc = lua_pcall(L, 1, 0, 0);
    luaL_unref(L, LUA_REGISTRYINDEX, prep.fn_ref);
    if (prc != LUA_OK) {
        lua_pop(L, 1);
        log_error("[hull:lua] spawned task error: out of memory");
        return;
    }
    lua_State *co = prep.co;

    /* What this clobbers, put back after. From the event loop nothing is
     * active; a loop pumped from inside another run (an in-process test
     * harness) fires the task inside that run, whose state and budget must
     * come back as they were (audit 9 L1, the JS twin). */
    lua_State      *save_co         = lua->active_co;
    int             save_thread_ref = lua->active_thread_ref;
    KlHttpConn     *save_conn       = lua->active_conn;
    KlHttpRequest  *save_req        = lua->active_req;
    void           *save_timer      = lua->active_timer;
    struct HlReqLife *save_oc_life = lua->active_life;
    void          (*save_oc)(struct HlLua *, void *) = lua->active_on_complete;
    void           *save_oc_ctx     = lua->active_on_complete_ctx;
    HlLuaBudget     save_budget     = lua->budget;
    /* And its wall-clock deadline: the arm below sets the task's own
     * (cap/run_watchdog.h). */
    uint64_t        save_deadline   = hl_run_watch_save(&lua->run_watch);
#ifdef HL_ENABLE_DB
    /* The arm below rebinds this thread's SQL budget to this run. */
    HlDbBudgetBinding save_db_budget = hl_db_budget_current();
#endif

    /* Nothing of whatever ran last is active: an op the task makes captures
     * all of these, and runs detached. */
    lua->active_co              = co;
    lua->active_thread_ref      = prep.co_ref;
    lua->active_conn            = NULL;
    lua->active_req             = NULL;
    lua->active_timer           = NULL;
    lua->active_on_complete     = NULL;
    lua->active_life            = NULL;
    lua->active_on_complete_ctx = NULL;

    hl_db_registry_guard_stale_txns(lua->base.db_registry);   /* audit 6 M1 */
    HL_LUA_ARM(lua, co);                                       /* its own run */
    int nres = 0;
    int st = lua_resume(co, L, 0, &nres);
    st = hl_lua_resume_status(co, L, st);   /* a bare yield: an error */
    hl_db_registry_guard_stale_txns(lua->base.db_registry);   /* audit 6 M1 */

    if (st == LUA_OK) {
        luaL_unref(L, LUA_REGISTRYINDEX, prep.co_ref);
    } else if (st == LUA_YIELD) {
        /* Parked on a Hull op: hl_lua_async_resume owns the ref now. */
    } else {
        char ebuf[512];
        log_error("[hull:lua] spawned task error: %s",
                  hl_lua_error_text(lua, co, -1, ebuf, sizeof(ebuf)));
        luaL_unref(L, LUA_REGISTRYINDEX, prep.co_ref);
    }

    lua->active_co              = save_co;
    lua->active_thread_ref      = save_thread_ref;
    lua->active_conn            = save_conn;
    lua->active_req             = save_req;
    lua->active_timer           = save_timer;
    lua->active_on_complete     = save_oc;
    lua->active_life            = save_oc_life;
    lua->active_on_complete_ctx = save_oc_ctx;
    lua->budget                 = save_budget;
    hl_run_watch_restore(&lua->run_watch, save_deadline);
#ifdef HL_ENABLE_DB
    hl_db_budget_restore(save_db_budget);
#endif
}

/* hull._task.spawn(fn) */
static int lua_task_spawn(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    lua_settop(L, 1);
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_lua");
    HlLua *lua = (HlLua *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    if (!lua || !lua->base.async_ctx)
        return luaL_error(L, "hull._task.spawn() requires an active event loop");
    /* At teardown (a __gc finalizer lua_close runs) the loop is going away:
     * the task's timer would never fire (audit 19), as ws.connect refuses. */
    if (lua->base.shutting_down)
        return luaL_error(L, "hull._task.spawn(): the runtime is shutting down");

    /* The ref first: luaL_ref can raise (out of memory), and nothing is
     * allocated yet to leak. */
    lua_pushvalue(L, 1);
    int fn_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    HlLuaTask *t = hl_alloc_malloc(lua->base.alloc, sizeof *t);
    if (!t) {
        luaL_unref(L, LUA_REGISTRYINDEX, fn_ref);
        return luaL_error(L, "hull._task.spawn(): out of memory");
    }
    t->lua      = lua;
    t->fn_ref   = fn_ref;
    t->timer_id = 0;
    t->prev     = NULL;
    t->next = (HlLuaTask *)lua->tasks;
    if (t->next) t->next->prev = t;
    lua->tasks = t;
    t->timer_id = hl_async_backend()->timer_add(lua->base.async_ctx, 0,
                                                lua_task_fire, t);
    if (t->timer_id == 0) {
        lua_task_unlink(t);
        luaL_unref(L, LUA_REGISTRYINDEX, t->fn_ref);
        hl_alloc_free(lua->base.alloc, t, sizeof *t);
        return luaL_error(L, "hull._task.spawn(): failed to add timer");
    }
    return 0;
}

void hl_lua_tasks_free(HlLua *lua)
{
    if (!lua) return;
    const HlAsyncBackend *be = hl_async_backend();
    while (lua->tasks) {
        HlLuaTask *t = (HlLuaTask *)lua->tasks;
        lua_task_unlink(t);
        if (lua->base.async_ctx)
            be->timer_cancel(lua->base.async_ctx, t->timer_id);
        if (lua->L)
            luaL_unref(lua->L, LUA_REGISTRYINDEX, t->fn_ref);
        hl_alloc_free(lua->base.alloc, t, sizeof *t);
    }
}

int luaopen_hull_task(lua_State *L)
{
    lua_newtable(L);
    hl_lua_pushcfunction(L, lua_task_spawn);
    lua_setfield(L, -2, "spawn");
    return 1;
}

/* ── Park / wake: the join primitive ─────────────────────────────── */

/*
 * hull._token()        -> a wake token, not yet fired
 * hull._park(token)    -> suspend until the token is fired (at once if it
 *                         already has been)
 * hull._wake(token)    -> fire it; a coroutine parked on it resumes
 *
 * Private to hull._async, which builds joinable tasks on them. The wake is
 * always DEFERRED to the event loop (a zero-delay timer), never an inline
 * resume: the waker is usually a task finishing inside its own resume, and
 * resuming another coroutine from there would replace the active-coroutine
 * state it is still running under.
 *
 * The token's state lives in a separate heap slot, not in the userdata:
 * resuming the parked coroutine runs Lua, which can collect the token before
 * the async ctx releases it (free_driver). The slot is freed by whichever of
 * its holders - the token's __gc, the parked ctx, a pending wake timer - lets
 * go last.
 */

#define HL_LUA_TOKEN_MT "hull.token"

typedef struct HlParkSlot {
    HlLua      *lua;
    HlAsyncCtx *ctx;      /* set while parked; cleared when the ctx lets go */
    int         fired;
    int         refs;
} HlParkSlot;

typedef struct { HlParkSlot *slot; } HlLuaToken;

static void slot_release(HlParkSlot *s)
{
    if (s && --s->refs == 0) free(s);
}

/* free_driver for a parked ctx: every resume and cancel path calls it before
 * the ctx is freed, so the slot never points at a freed ctx. */
static void slot_ctx_gone(void *driver)
{
    HlParkSlot *s = (HlParkSlot *)driver;
    s->ctx = NULL;
    slot_release(s);
}

static HlLuaToken *check_token(lua_State *L, int idx)
{
    return (HlLuaToken *)luaL_checkudata(L, idx, HL_LUA_TOKEN_MT);
}

static int lua_token_gc(lua_State *L)
{
    HlLuaToken *t = check_token(L, 1);
    slot_release(t->slot);
    t->slot = NULL;
    return 0;
}

static int lua_hull_token(lua_State *L)
{
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_lua");
    HlLua *lua = (HlLua *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    if (!lua) return luaL_error(L, "hull._token: no runtime context");

    HlLuaToken *t = lua_newuserdatauv(L, sizeof *t, 0);
    t->slot = NULL;
    luaL_setmetatable(L, HL_LUA_TOKEN_MT);
    HlParkSlot *s = calloc(1, sizeof *s);
    if (!s) return luaL_error(L, "hull._token: out of memory");
    s->lua  = lua;
    s->refs = 1;                      /* the token's */
    t->slot = s;
    return 1;
}

static int lua_hull_park(lua_State *L)
{
    HlLuaToken *t = check_token(L, 1);
    HlParkSlot *s = t->slot;
    if (!s) return luaL_error(L, "hull._park: dead token");
    if (s->fired) return 0;           /* already woken: nothing to wait for */
    if (s->ctx) return luaL_error(L, "hull._park: token already has a waiter");

    HlLua *lua = s->lua;
    if (!lua->base.async_ctx)
        return luaL_error(L, "hull._park: requires an active event loop");
    hl_lua_check_can_wait(L, "task:wait()");

    HlAsyncCtx *ctx = hl_async_ctx_create(lua->server, lua->base.net_ctx,
                                          lua->base.alloc);
    if (!ctx) return luaL_error(L, "hull._park: out of memory");
    HlAsyncCont *cont = hl_lua_async_cont_create(lua, lua->base.alloc, NULL);
    if (!cont) {
        hl_async_ctx_free(ctx);
        return luaL_error(L, "hull._park: out of memory");
    }
    ctx->cont        = cont;
    ctx->driver      = s;             /* not pushed: push_result is NULL */
    ctx->free_driver = slot_ctx_gone;

#ifdef HL_ENABLE_HTTP_SERVER
    KlHttpConn *conn = lua->active_conn;
    if (conn) {
        /* Attached (a request handler): suspend the request with no
         * deadline; the wake completes the op. */
        ctx->op.deadline_ms = 0;
        ctx->op.on_deadline = hl_async_on_deadline_sleep;
        ctx->detached = 0;
        if (hl_net_op_suspend(lua->base.net_ctx, (HlReqHandle *)conn,
                              (HlSuspendOp *)&ctx->op) < 0) {
            ctx->cont->destroy(ctx->cont);
            hl_async_ctx_free(ctx);
            return luaL_error(L, "hull._park: failed to suspend connection");
        }
    } else
#endif
    {
        /* Detached (app.main, a timer, a task): nothing is armed; only the
         * wake resumes it - or teardown cancels it (audit 14). */
        ctx->detached = 1;
        hl_lua_async_track(lua, ctx);
    }
    s->ctx = ctx;
    s->refs++;                        /* the ctx's, until slot_ctx_gone */
    return lua_yieldk(L, 0, 0, NULL);
}

/* The deferred half of a wake, on the loop. */
static void slot_wake_fire(void *user_data)
{
    HlParkSlot *s = (HlParkSlot *)user_data;
    HlAsyncCtx *ctx = s->ctx;
    if (ctx) {
        /* Still parked (not cancelled with its request meanwhile). */
        if (ctx->detached) {
            hl_async_ctx_resume_detached(ctx);
        }
#ifdef HL_ENABLE_HTTP_SERVER
        else {
            hl_net_op_complete(ctx->net_ctx, (HlSuspendOp *)&ctx->op);
        }
#endif
    }
    slot_release(s);                  /* the timer's */
}

static int lua_hull_wake(lua_State *L)
{
    HlLuaToken *t = check_token(L, 1);
    HlParkSlot *s = t->slot;
    if (!s || s->fired) return 0;
    s->fired = 1;
    if (!s->ctx) return 0;            /* nobody parked yet: park returns at once */

    HlLua *lua = s->lua;
    /* At teardown the parked coroutine is cancelled, not resumed: a wake
     * timer would never fire (audit 19). */
    if (lua->base.shutting_down || !lua->base.async_ctx) return 0;
    s->refs++;                        /* the timer's, until slot_wake_fire */
    uint64_t tid = hl_async_backend()->timer_add(lua->base.async_ctx, 0,
                                                 slot_wake_fire, s);
    if (tid == 0) {
        s->refs--;
        s->fired = 0;                 /* not woken after all */
        return luaL_error(L, "hull._wake: failed to schedule the wake");
    }
    return 0;
}

/* hull._test_lifecycle_stats(): as JS hull._testLifecycleStats(), present
 * only under HULL_TEST_LIFECYCLE=1. */
static int lua_hull_test_lifecycle_stats(lua_State *L)
{
    HlLua *lua = get_hl_lua_from_L(L);
    const HlLifecycleStats *s = &hl_lifecycle;
    lua_createtable(L, 0, 8);
    struct { const char *k; long v; } f[] = {
        { "lives", s->lives }, { "lives_made", s->lives_made }, { "lives_ended", s->lives_ended },
        { "lua_conts", s->lua_conts }, { "async_ctxs", s->async_ctxs },
        { "stale_active", s->stale_active },
        { "res_bases", lua ? (long)lua->res_bases.count : -1 },
    };
    for (size_t i = 0; i < sizeof f / sizeof f[0]; i++) {
        lua_pushinteger(L, (lua_Integer)f[i].v);
        lua_setfield(L, -2, f[i].k);
    }
    return 1;
}

static int lifecycle_hook_enabled(void)
{
    const char *e = getenv("HULL_TEST_LIFECYCLE");
    return e && e[0] == '1' && e[1] == '\0';
}

/* hull._test_native_sleep(ms): the --vm-thread test hook (cap/vm_thread.h),
 * present only under HULL_TEST_NATIVE_SLEEP=1. Sleeps in C, deaf to the
 * budget and the run deadline. */
static int lua_hull_test_native_sleep(lua_State *L)
{
    lua_Integer ms = luaL_checkinteger(L, 1);
    if (ms < 1 || ms > (lua_Integer)HL_VMT_TEST_SLEEP_MAX_MS)
        return luaL_error(L, "hull._test_native_sleep: ms must be 1..%d",
                          (int)HL_VMT_TEST_SLEEP_MAX_MS);
    hl_vmt_test_native_sleep((uint32_t)ms);
    return 0;
}

#ifdef HL_SANDBOX_TEST_HOOKS
/* hull._test_sandbox(kind): the sandbox release gates' probe
 * (tests/e2e_sandbox_gates.sh), compiled only with HL_SANDBOX_TEST_HOOKS -
 * never in a release.
 *   "mdwe"      -> prctl(PR_GET_MDWE) (-1 where there is none)
 *   "exec_gain" -> map a page writable, write it, mprotect it executable:
 *                  0 when the kernel let it, else errno (a seccomp KILL
 *                  penalty ends the process instead). The page is never run.
 *   "abstract_connect", NAME -> connect to the abstract unix socket NAME:
 *                  0 when allowed, else errno (EPERM under the Landlock scope).
 *   "signal", PID  -> kill(PID, SIGCONT): 0 when allowed, else errno; a signal
 *                  to another process ends a sandboxed one (pledge allows
 *                  kill of itself only). */
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <signal.h>
#include <stddef.h>
#if defined(__linux__) && !defined(__COSMOPOLITAN__)
#include <sys/prctl.h>
#ifndef PR_GET_MDWE
#define PR_GET_MDWE 66
#endif
#endif
static int lua_hull_test_sandbox(lua_State *L)
{
    const char *kind = luaL_checkstring(L, 1);
    if (strcmp(kind, "mdwe") == 0) {
#if defined(__linux__) && !defined(__COSMOPOLITAN__)
        lua_pushinteger(L, prctl(PR_GET_MDWE, 0L, 0L, 0L, 0L));
#else
        lua_pushinteger(L, -1);
#endif
        return 1;
    }
    if (strcmp(kind, "exec_gain") == 0) {
        long pg = sysconf(_SC_PAGESIZE);
        size_t len = pg > 0 ? (size_t)pg : 4096;
        void *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED)
            return luaL_error(L, "hull._test_sandbox: mmap failed");
        ((volatile unsigned char *)p)[0] = 0xc3;
        int rc = mprotect(p, len, PROT_READ | PROT_EXEC);
        int e = errno;
        munmap(p, len);
        lua_pushinteger(L, rc == 0 ? 0 : e);
        return 1;
    }
    /* Landlock scopes (HULL PATCH 0009): connect to an abstract-namespace
     * unix socket by name, and signal a process, both outside the sandbox. */
    if (strcmp(kind, "abstract_connect") == 0) {
        size_t nlen = 0;
        const char *name = luaL_checklstring(L, 2, &nlen);
        struct sockaddr_un a;
        memset(&a, 0, sizeof a);
        a.sun_family = AF_UNIX;
        if (nlen == 0 || nlen > sizeof a.sun_path - 1)
            return luaL_error(L, "hull._test_sandbox: bad socket name");
        memcpy(a.sun_path + 1, name, nlen);   /* sun_path[0] = 0: abstract */
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) { lua_pushinteger(L, errno); return 1; }
        int rc = connect(fd, (struct sockaddr *)&a,
                         (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen));
        int e = errno;
        close(fd);
        lua_pushinteger(L, rc == 0 ? 0 : e);
        return 1;
    }
    if (strcmp(kind, "signal") == 0) {
        lua_Integer pid = luaL_checkinteger(L, 2);
        if (pid <= 1) return luaL_error(L, "hull._test_sandbox: bad pid");
        int rc = kill((pid_t)pid, SIGCONT);
        lua_pushinteger(L, rc == 0 ? 0 : errno);
        return 1;
    }
    return luaL_error(L, "hull._test_sandbox: unknown kind");
}
#endif

/* ── Module registration ──────────────────────────────────────────── */

static const luaL_Reg hull_funcs[] = {
    {"sleep",  lua_hull_sleep},
    {"_spawn", lua_hull_spawn},
    {"_token", lua_hull_token},
    {"_park",  lua_hull_park},
    {"_wake",  lua_hull_wake},
    {NULL, NULL}
};

/* async / gather / map live in Lua (hull._async) and are loaded the first time
 * one is touched, so a program that never uses them never loads it. */
static int lua_hull_index(lua_State *L)
{
    const char *k = lua_tostring(L, 2);
    if (!k || (strcmp(k, "async") != 0 && strcmp(k, "gather") != 0
               && strcmp(k, "map") != 0))
        return 0;
    lua_pushcfunction(L, hl_lua_require_trusted);
    lua_pushliteral(L, "hull._async");
    lua_call(L, 1, 1);
    const char *names[] = { "async", "gather", "map" };
    for (int i = 0; i < 3; i++) {
        lua_getfield(L, -1, names[i]);
        lua_setfield(L, 1, names[i]);  /* cache on the hull table */
    }
    lua_pop(L, 1);
    lua_rawget(L, 1);                  /* the key (still at 2) */
    return 1;
}

int luaopen_hull_hull(lua_State *L)
{
    if (luaL_newmetatable(L, HL_LUA_TOKEN_MT)) {
        lua_pushcfunction(L, lua_token_gc);
        lua_setfield(L, -2, "__gc");
        lua_pushliteral(L, "hull.token");
        lua_setfield(L, -2, "__metatable");
    }
    lua_pop(L, 1);

    hl_lua_newlib(L, hull_funcs);
    if (lifecycle_hook_enabled()) {
        hl_lua_pushcfunction(L, lua_hull_test_lifecycle_stats);
        lua_setfield(L, -2, "_test_lifecycle_stats");
    }
    if (hl_vmt_test_hook_enabled()) {
        hl_lua_pushcfunction(L, lua_hull_test_native_sleep);
        lua_setfield(L, -2, "_test_native_sleep");
    }
#ifdef HL_SANDBOX_TEST_HOOKS
    hl_lua_pushcfunction(L, lua_hull_test_sandbox);
    lua_setfield(L, -2, "_test_sandbox");
#endif
    lua_newtable(L);
    lua_pushcfunction(L, lua_hull_index);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    return 1;
}

/* §3: a hangup is an abort, unless the response was committed or the
 * runtime is shutting down (see the JS twin). */
void hl_lua_req_commit_hangup(HlLua *lua, HlReqLife *life)
{
    if (!lua || !life || lua->base.shutting_down) return;
    (void)hl_req_life_commit(life, HL_REQ_ABORTED, "client_gone");
}

/* ── INV-19: request-owned teardown entries (see the JS twin) ───────── */

static const void *lua_track_owner(const HlLua *lua)
{
    const HlReqLife *l = lua->active_life;
    return (l && l->live && l->terminal == HL_REQ_ACTIVE) ? l : NULL;
}

void hl_lua_async_track(HlLua *lua, HlAsyncCtx *actx)
{
    if (!lua || !actx) return;
    actx->track.owner = lua_track_owner(lua);
    hl_async_ctx_track(actx, &lua->base.async_live);
}

void hl_lua_teardown_link(HlLua *lua, HlAsyncTeardown *node)
{
    if (!lua || !node) return;
    node->owner = lua_track_owner(lua);
    hl_async_teardown_link(&lua->base.async_live, node);
}

void hl_lua_teardown_link_unowned(HlLua *lua, HlAsyncTeardown *node)
{
    if (!lua || !node) return;
    node->owner = NULL;
    hl_async_teardown_link(&lua->base.async_live, node);
}
