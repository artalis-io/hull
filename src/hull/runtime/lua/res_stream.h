/*
 * res_stream.h - res:stream() for the Lua runtime (res_stream.c): opening a
 * stream, and the hook the dispatch / resume paths call when the handler
 * ends.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_LUA_RES_STREAM_H
#define HL_LUA_RES_STREAM_H

#include "lua.h"

struct HlLua;
struct HlReqLife;
struct KlHttpResponse;

/* res:stream(): begin the stream (the head goes out now) and push its
 * object. Returns 1 (one value pushed); raises on refusal. */
int hl_lua_res_stream_open(lua_State *L, struct HlLua *lua,
                           struct KlHttpResponse *res,
                           struct HlReqLife *life, int status);

/* The handler is over: end the open stream cleanly (ok) or fail it (cut
 * short), and release its holder. 1 if there was a stream. */
int hl_lua_res_stream_finish(struct HlReqLife *life, int ok);

#endif /* HL_LUA_RES_STREAM_H */
