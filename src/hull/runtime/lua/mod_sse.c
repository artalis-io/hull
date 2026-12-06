/*
 * mod_sse.c - SSE stream userdata for Lua
 *
 * Provides:
 *   - stream:event(name, data [, id])
 *   - stream:comment(text)
 *   - stream:close()
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/shared/req_life.h"
#include "hull/net_life.h"
#include "internal.h"   /* get_hl_lua_from_L */
#include "mod_buffer.h"
#include "hull/shared/work_charge.h"   /* hl_work_sse_units */

#include <string.h>

/* ── Metatable name ────────────────────────────────────────────────── */

#define HL_SSE_STREAM_MT "HlSseStream"

typedef struct HlSseStreamUD HlSseStreamUD;

/* ── Methods ───────────────────────────────────────────────────────── */

/* Closed by the script, or its request is over: a stream kept past its
 * request (fan-out lists are the usual case) holds a write path into a
 * connection that may have gone away, so it fails closed. */
static int stream_dead(lua_State *L, const HlSseStreamUD *ud)
{
    if (ud->closed || !hl_req_life_live(ud->life)) return 1;
    /* Keel's authority contract (net_life.h): its response is reached inside
     * a frame of the request or through the pending suspension's token,
     * fetched again for every call. */
    if (!ud->life) return 0;   /* not tracked: an in-process test stream */
    HlLua *hlua = get_hl_lua_from_L(L);
    return !hlua || !hl_life_response(hlua->base.net_ctx, ud->life,
                                      hlua->active_conn, ud->sse.res);
}

/* The finalizer. Releasing the life also closes the stream: a NULL life
 * reads as "live" (hl_req_life_live), so a stream whose life was released
 * early - `stream:__gc()` reached the finalizer through __index - stayed
 * writable after its request was gone. It is no longer reachable that way
 * either (methods are a separate table, the metatable is locked). */
static int lua_sse_gc(lua_State *L)
{
    HlSseStreamUD *ud = (HlSseStreamUD *)luaL_checkudata(L, 1, HL_SSE_STREAM_MT);
    hl_req_life_release(ud->life);
    ud->life = NULL;
    ud->closed = 1;
    return 0;
}

static int lua_sse_event(lua_State *L)
{
    HlSseStreamUD *ud = (HlSseStreamUD *)luaL_checkudata(L, 1, HL_SSE_STREAM_MT);
    if (stream_dead(L, ud))
        return luaL_error(L, "SSE stream is closed");

    const char *event_name = luaL_optstring(L, 2, NULL);
    size_t data_len = 0;
    const char *data = luaL_checklstring(L, 3, &data_len);
    const char *id = luaL_optstring(L, 4, NULL);

    /* Charged before the write (audit 14): Keel writes every line as its own
     * field (batched into chunks since Keel 3.3.1), in this one call. */
    lua_hlwork(L, (size_t)hl_work_sse_units(data, data_len,
                    (event_name ? strlen(event_name) : 0) + (id ? strlen(id) : 0)), 0);
    /* Again, now that the arguments are converted (audit 24): a number
     * converted to a string allocates, and an allocation can run a __gc
     * finalizer that calls stream:close() - the event went out after the
     * stream's terminator. */
    if (stream_dead(L, ud))
        return luaL_error(L, "SSE stream is closed");

    int rc = kl_http_sse_event(&ud->sse, event_name, data, data_len, id);
    if (rc < 0)
        return luaL_error(L, "SSE write failed");

    return 0;
}

static int lua_sse_comment(lua_State *L)
{
    HlSseStreamUD *ud = (HlSseStreamUD *)luaL_checkudata(L, 1, HL_SSE_STREAM_MT);
    if (stream_dead(L, ud))
        return luaL_error(L, "SSE stream is closed");

    size_t len;
    const char *text = luaL_checklstring(L, 2, &len);
    lua_hlwork(L, (size_t)hl_work_sse_units(text, len, 0), 0);   /* audit 14 */
    if (stream_dead(L, ud))   /* audit 24, see lua_sse_event */
        return luaL_error(L, "SSE stream is closed");

    int rc = kl_http_sse_comment(&ud->sse, text, len);
    if (rc < 0)
        return luaL_error(L, "SSE write failed");

    return 0;
}

static int lua_sse_close(lua_State *L)
{
    HlSseStreamUD *ud = (HlSseStreamUD *)luaL_checkudata(L, 1, HL_SSE_STREAM_MT);
    if (stream_dead(L, ud))
        return 0;

    kl_http_sse_end(&ud->sse);
    ud->closed = 1;
    return 0;
}

static const luaL_Reg sse_stream_methods[] = {
    {"event",   lua_sse_event},
    {"comment", lua_sse_comment},
    {"close",   lua_sse_close},
    {NULL, NULL}
};

void hl_lua_sse_register_mt(lua_State *L)
{
    luaL_newmetatable(L, HL_SSE_STREAM_MT);
    lua_newtable(L);
    hl_lua_setfuncs(L, sse_stream_methods, 0);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, lua_sse_gc);
    lua_setfield(L, -2, "__gc");
    lua_pushliteral(L, "locked");
    lua_setfield(L, -2, "__metatable");
    lua_pop(L, 1); /* pop metatable */
}

/* Create and push an SSE stream userdata. Calls kl_http_sse_begin.
 * Returns pointer to the userdata, or NULL on error. */
struct HlSseStreamUD *hl_lua_sse_push_stream(lua_State *L, KlHttpResponse *res,
                                             struct HlReqLife *life)
{
    HlSseStreamUD *ud = (HlSseStreamUD *)lua_newuserdata(L, sizeof(HlSseStreamUD));
    ud->closed = 0;
    ud->life = NULL;

    if (kl_http_sse_begin(res, &ud->sse) < 0) {
        lua_pop(L, 1);
        return NULL;
    }

    ud->life = life;
    hl_req_life_retain(life);
    luaL_setmetatable(L, HL_SSE_STREAM_MT);
    return ud;
}
