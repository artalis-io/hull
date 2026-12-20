/*
 * res_stream.h - res:stream() for the Lua runtime (res_stream.c). The
 * run-end hook (hl_lua_res_stream_finish) is declared in internal.h, with a
 * weak default in http_weakstub.c.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_LUA_RES_STREAM_H
#define HL_LUA_RES_STREAM_H

#include "lua.h"
#include "hull/cap/res_stream.h"   /* HlResStreamHdr */

struct HlLua;
struct HlReqLife;
struct KlHttpResponse;

/* res:stream(): arm the request's holder, begin the stream (the head goes
 * out now) and push its object. Returns 1 (one value pushed); raises on
 * refusal. */
int hl_lua_res_stream_open(lua_State *L, struct HlLua *lua,
                           struct KlHttpResponse *res, struct HlReqLife *life,
                           int status, const HlResStreamHdr *hdrs, size_t nh,
                           int *attempted);
/* The refusals alone; raises, changes nothing. */
void hl_lua_res_stream_precheck(lua_State *L, struct HlLua *lua,
                                struct KlHttpResponse *res,
                                struct HlReqLife *life);

#endif /* HL_LUA_RES_STREAM_H */
