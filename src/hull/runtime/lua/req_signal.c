/*
 * req_signal.c - req:state(), req:aborted(), req:on_abort(fn) (Lua 5.4).
 * Design: docs/design/gateway_server_gaps.md §3 (commit / notify), D2.
 * The QuickJS twin is runtime/js/req_signal.c.
 *
 *   req:state()        -- "active", then "completed" | "aborted" | "failed"
 *   req:aborted()      -- nil, then "client_gone"
 *   req:on_abort(fn)   -- called once with the reason, as an entry of its own
 *
 * The commit hook (lua_req_commit) runs once inside hl_req_life_commit,
 * possibly inside Keel's on_cancel: no Lua code. On an abort it retires the
 * request's owned teardown entries (INV-19) - the handler coroutine is
 * abandoned through its cancelled op - and schedules the notification when
 * a callback is stored. The notification (INV-18) is a 0 ms backend timer,
 * run as a callback entry on a coroutine of its own; teardown cancels one
 * not yet run.
 *
 * The callback lives in the registry table __hull_req_abort, at the slot
 * life->rt_ref (0 = none); every terminal clears it.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "internal.h"
#include "req_signal.h"

#include "hull/cap/db_registry.h"
#include "hull/cap/vm_thread.h"
#include "hull/shared/async.h"
#include "hull/shared/async_backend.h"
#include "hull/shared/req_life.h"
#include "hull/utils/alloc.h"

#include "lua.h"
#include "lauxlib.h"

#include <log.h>
#include <sh_arena.h>
#include <assert.h>
#include <stddef.h>

#define HL_REQ_ABORT_TABLE  "__hull_req_abort"
#define HL_REQ_SIGNAL_MT    "hull.RequestSignal"

/* The scheduled notification. */
typedef struct HlLuaReqNotify {
    HlLua          *lua;
    HlReqLife      *life;       /* ref held */
    uint64_t        timer_id;
    HlAsyncTeardown teardown;   /* linked until it runs (unowned) */
} HlLuaReqNotify;

/* Drop the stored callback, if any. */
static void cb_clear(HlLua *lua, HlReqLife *life)
{
    if (!life) return;
    if (life->watched) {
        assert(lua->watched_req_notifications > 0);
        --lua->watched_req_notifications;
        life->watched = 0;
    }
    if (life->rt_ref == 0) return;
    lua_State *L = lua->L;
    if (lua_checkstack(L, 2)) {
        lua_getfield(L, LUA_REGISTRYINDEX, HL_REQ_ABORT_TABLE);
        if (lua_istable(L, -1)) luaL_unref(L, -1, life->rt_ref);
        lua_pop(L, 1);
    }
    life->rt_ref = 0;
}

static void notify_free(HlLuaReqNotify *n)
{
    hl_async_teardown_unlink(&n->teardown);
    hl_req_life_release(n->life);
    hl_alloc_free(n->lua->base.alloc, n, sizeof *n);
}

/* ── The notification entry ────────────────────────────────────────── */

static int push_reason(lua_State *L, void *ud)
{
    const HlReqLife *life = (const HlReqLife *)ud;
    lua_pushstring(L, life && life->reason ? life->reason : "client_gone");
    return 1;
}

static void notify_impl(void *ud);
typedef struct { void *ud; } notify_vmt_args;
static void notify_vmt_job(void *ud) { notify_impl(((notify_vmt_args *)ud)->ud); }
static void notify_fire(void *ud)
{
    HlVmThread *vmt = ((HlLuaReqNotify *)ud)->lua->base.vm_thread;
    if (vmt && !hl_vmt_on_vm_thread(vmt)) {
        notify_vmt_args a = { ud };
        (void)hl_vmt_run(vmt, notify_vmt_job, &a, NULL, NULL);
        return;
    }
    notify_impl(ud);
}

static void notify_impl(void *ud)
{
    HlLuaReqNotify *n = (HlLuaReqNotify *)ud;
    HlLua *lua = n->lua;
    HlReqLife *life = n->life;
    n->timer_id = 0;
    hl_async_teardown_unlink(&n->teardown);
    int ref = life->rt_ref;
    life->notify = HL_REQ_NOTIFY_DONE;
    if (ref == 0) {   /* removed while scheduled: release its queued slot */
        cb_clear(lua, life);
        notify_free(n);
        return;
    }

    sh_arena_reset(lua->scratch);
    hl_db_registry_guard_stale_txns(lua->base.db_registry);
    lua->active_conn = NULL;
    lua->active_req = NULL;
    lua->active_life = NULL;
    lua->active_timer = NULL;
    lua->active_thread_ref = LUA_NOREF;
    lua->active_co = NULL;

    int thread_ref = LUA_NOREF, nargs = 0;
    lua_State *co = hl_lua_entry_prepare(lua, HL_REQ_ABORT_TABLE, ref,
                                         push_reason, life, &thread_ref, &nargs);
    cb_clear(lua, life);   /* the coroutine holds the function now */
    if (!co) { notify_free(n); return; }
    lua->active_co = co;
    lua->active_thread_ref = thread_ref;
    HL_LUA_ARM_KIND(lua, co, HL_RUN_CALLBACK);

    int nres = 0;
    lua_State *prior_notification_co = lua->notification_co;
    lua->notification_co = co;
    int status = lua_resume(co, lua->L, nargs, &nres);
    status = hl_lua_resume_status(co, lua->L, status);
    lua->notification_co = prior_notification_co;
    hl_db_registry_guard_stale_txns(lua->base.db_registry);
    if (status == LUA_OK) {
        luaL_unref(lua->L, LUA_REGISTRYINDEX, thread_ref);
    } else if (status != LUA_YIELD) {
        /* Logged once, never retried (§3.3). */
        char ebuf[512];
        log_error("[hull:signal] on_abort: %s",
                  hl_lua_error_text(lua, co, -1, ebuf, sizeof ebuf));
        luaL_unref(lua->L, LUA_REGISTRYINDEX, thread_ref);
    }
    /* The notification never transfers coroutine ownership. All Hull waits
     * are refused before arming; an unexpected parked yield is an error. */
    if (status == LUA_YIELD) {
        log_error("[hull:signal] on_abort yielded without an owner");
        luaL_unref(lua->L, LUA_REGISTRYINDEX, thread_ref);
    }
    lua->active_thread_ref = LUA_NOREF;
    lua->active_co = NULL;
    notify_free(n);
}

static void notify_teardown_stop(HlAsyncTeardown *self, HlAsyncBackendCtx *loop)
{
    HlLuaReqNotify *n = (HlLuaReqNotify *)((char *)self -
                                           offsetof(HlLuaReqNotify, teardown));
    if (n->timer_id && loop) hl_async_backend()->timer_cancel(loop, n->timer_id);
    n->timer_id = 0;
    n->life->notify = HL_REQ_NOTIFY_DONE;
    cb_clear(n->lua, n->life);
    notify_free(n);
}

/* ── The commit hook ───────────────────────────────────────────────── */

static void lua_req_commit(HlReqLife *life, void *ud)
{
    HlLua *lua = (HlLua *)ud;
    if (life->terminal == HL_REQ_ABORTED) {
        /* (b) Logical cancellation: the request's detached ops (the handler
         * coroutine is abandoned through its cancelled op) and objects. */
        (void)hl_async_teardown_run_owned(&lua->base.async_live,
                                          lua->base.async_ctx, life);
        /* (c) The notification, only when a callback is stored (D2). */
        if (life->rt_ref != 0 && !lua->base.shutting_down && lua->base.async_ctx) {
            HlLuaReqNotify *n = hl_alloc_calloc(lua->base.alloc, 1, sizeof *n);
            if (n) {
                n->lua = lua;
                n->life = life;
                hl_req_life_retain(life);
                n->timer_id = hl_async_backend()->timer_add(lua->base.async_ctx, 0,
                                                            notify_fire, n);
                if (n->timer_id) {
                    n->teardown.stop = notify_teardown_stop;
                    hl_lua_teardown_link_unowned(lua, &n->teardown);
                    life->notify = HL_REQ_NOTIFY_SCHEDULED;
                    return;
                }
                notify_free(n);
            }
            log_error("[hull:signal] cannot schedule the on_abort notification");
        }
        life->notify = HL_REQ_NOTIFY_DONE;
        cb_clear(lua, life);
        return;
    }
    (void)hl_async_teardown_disown(&lua->base.async_live, life);
    life->notify = HL_REQ_NOTIFY_DONE;
    cb_clear(lua, life);
}

void hl_lua_req_life_arm(HlLua *lua, HlReqLife *life)
{
    if (!lua || !life) return;
    life->on_commit = lua_req_commit;
    life->on_commit_ud = lua;
}

/* ── req:state(), req:aborted(), req:on_abort(fn) ──────────────────── */

typedef struct { HlReqLife *life; } HlLuaReqSignal;

static HlReqLife *upvalue_life(lua_State *L)
{
    HlLuaReqSignal *o = (HlLuaReqSignal *)luaL_checkudata(L, lua_upvalueindex(1),
                                                          HL_REQ_SIGNAL_MT);
    return o->life;
}

static int lua_req_state(lua_State *L)
{
    lua_pushstring(L, hl_req_life_state(upvalue_life(L)));
    return 1;
}

static int lua_req_aborted(lua_State *L)
{
    HlReqLife *l = upvalue_life(L);
    if (l && l->terminal == HL_REQ_ABORTED)
        lua_pushstring(L, l->reason ? l->reason : "client_gone");
    else
        lua_pushnil(L);
    return 1;
}

/* D2's table: stored while active or while the notification is scheduled
 * (replace; nil removes; never a second entry); ignored once it is done,
 * and on a request that completed or failed. */
static int lua_req_on_abort(lua_State *L)
{
    HlReqLife *l = upvalue_life(L);
    /* req:on_abort(fn): the function is the last argument. */
    int idx = lua_gettop(L);
    if (idx < 1 || (!lua_isfunction(L, idx) && !lua_isnil(L, idx)))
        return luaL_error(L, "req:on_abort: a function, or nil");
    int storable = l && (l->terminal == HL_REQ_ACTIVE ||
                         (l->terminal == HL_REQ_ABORTED &&
                          l->notify == HL_REQ_NOTIFY_SCHEDULED));
    if (!storable) return 0;
    HlLua *lua = get_hl_lua_from_L(L);
    if (!lua) return 0;
    int is_fn = lua_isfunction(L, idx);
    if (is_fn && !l->watched &&
        lua->watched_req_notifications >= HL_REQ_NOTIFY_MAX_WATCHED)
        return luaL_error(L, "req:on_abort: watched request limit reached");
    lua_settop(L, idx);
    /* The table, made the first time. */
    lua_getfield(L, LUA_REGISTRYINDEX, HL_REQ_ABORT_TABLE);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, HL_REQ_ABORT_TABLE);
    }
    int new_ref = 0;
    if (is_fn) {
        lua_pushvalue(L, idx);
        new_ref = luaL_ref(L, -2);   /* may raise: nothing changed yet */
    }
    if (l->rt_ref != 0) luaL_unref(L, -1, l->rt_ref);
    if (is_fn && !l->watched) ++lua->watched_req_notifications;
    if (!is_fn && l->watched && l->notify != HL_REQ_NOTIFY_SCHEDULED) {
        assert(lua->watched_req_notifications > 0);
        --lua->watched_req_notifications;
    }
    l->rt_ref = new_ref;
    l->watched = is_fn || (l->watched && l->notify == HL_REQ_NOTIFY_SCHEDULED);
    return 0;
}

static int signal_gc(lua_State *L)
{
    HlLuaReqSignal *o = (HlLuaReqSignal *)luaL_checkudata(L, 1, HL_REQ_SIGNAL_MT);
    hl_req_life_release(o->life);
    o->life = NULL;
    return 0;
}

void hl_lua_req_signal_install(lua_State *L, HlReqLife *life)
{
    if (!life || !lua_istable(L, -1)) return;
    int req_idx = lua_absindex(L, -1);
    HlLuaReqSignal *o = (HlLuaReqSignal *)lua_newuserdatauv(L, sizeof *o, 0);
    o->life = NULL;
    if (luaL_newmetatable(L, HL_REQ_SIGNAL_MT)) {
        lua_pushcfunction(L, signal_gc);
        lua_setfield(L, -2, "__gc");
        lua_pushliteral(L, "locked");
        lua_setfield(L, -2, "__metatable");
    }
    lua_setmetatable(L, -2);
    o->life = life;
    hl_req_life_retain(life);   /* released by signal_gc */
    int o_idx = lua_absindex(L, -1);

    lua_pushvalue(L, o_idx);
    hl_lua_pushcclosure(L, lua_req_state, 1);
    lua_setfield(L, req_idx, "state");
    lua_pushvalue(L, o_idx);
    hl_lua_pushcclosure(L, lua_req_aborted, 1);
    lua_setfield(L, req_idx, "aborted");
    lua_pushvalue(L, o_idx);
    hl_lua_pushcclosure(L, lua_req_on_abort, 1);
    lua_setfield(L, req_idx, "on_abort");
    lua_pop(L, 1);   /* the userdata */
}
