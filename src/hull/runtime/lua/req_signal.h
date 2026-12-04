/*
 * req_signal.h - req:state() / req:aborted() / req:on_abort() (Lua),
 * runtime/lua/req_signal.c. Design: docs/design/gateway_server_gaps.md §3, D2.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_LUA_REQ_SIGNAL_H
#define HL_LUA_REQ_SIGNAL_H

#include "lua.h"

struct HlLua;
struct HlReqLife;

/* Install the §3 commit hook on a handler's life. */
void hl_lua_req_life_arm(struct HlLua *lua, struct HlReqLife *life);

/* Set state / aborted / on_abort on the request table at the top of @p L. */
void hl_lua_req_signal_install(lua_State *L, struct HlReqLife *life);

#endif /* HL_LUA_REQ_SIGNAL_H */
