/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Test the merged module in Hull's vendored Lua 5.4 engine. */
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include <stdio.h>

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    lua_State *L = luaL_newstate();
    if (!L) return 3;
    luaL_openlibs(L);
    lua_pushstring(L, argv[2]);
    lua_setglobal(L, "audit_mode");
    int rc = luaL_dofile(L, argv[1]);
    if (rc) fprintf(stderr, "%s\n", lua_tostring(L, -1));
    lua_close(L);
    return rc ? 1 : 0;
}
