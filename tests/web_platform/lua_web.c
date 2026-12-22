/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Exercise the embedded Lua registry with the application require gate. */
#include "hull/runtime/lua.h"
#include "hull/manifest.h"
#include "hull/module_registry.h"
#include "hull/module_resolver.h"
#include "hull/stdlib_feature.h"
#include "hull/vfs.h"
#include <lua.h>
#include <lauxlib.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc != 7) return 2;
    static HlManifest manifest;
    manifest.modules[0].name = "hull/encoding";
    manifest.modules[1].name = !strcmp(argv[6], "1") ? "hull/encoding/form_data"
                             : !strcmp(argv[5], "1") ? "hull/encoding/file" : "hull/time";
    manifest.modules[0].api_major = manifest.modules[1].api_major = 1;
    manifest.modules_declared = 1;
    HlResolvedModuleSet set = {0};
    HlLua vm = {0};
    HlLuaConfig cfg = HL_LUA_CONFIG_DEFAULT;
    HlVfs vfs = {0};
    void *owned = NULL;
    hl_platform_vfs_init(&vfs, &owned);
    vm.base.platform_vfs = &vfs;
    int failed = hl_lua_init(&vm, &cfg) != 0;
    if (!failed) {
        vm.base.module_set = &set;
        /* Before admission, pure encoding, full profile, then cached denial. */
        const int counts[] = {0, 1, 2, 1, 0};
        for (size_t i = 0; i < sizeof counts / sizeof counts[0]; i++) {
            char err[256] = {0};
            manifest.modules_count = counts[i];
            hl_module_set_clear(&set);
            if (hl_module_resolver_resolve_caps(&manifest, &set, hl_module_build_caps(),
                                                err, sizeof err)) {
                fprintf(stderr, "%s\n", err);
                failed = 1;
                break;
            }
            lua_State *L = vm.L;
            int rc = luaL_loadfile(L, "tests/web_platform/lua_web.lua");
            if (rc == LUA_OK) {
                lua_pushinteger(L, counts[i]);
                for (int j = 1; j < argc; j++)
                    lua_pushboolean(L, !strcmp(argv[j], "1"));
                rc = lua_pcall(L, argc, 0, 0);
            }
            if (rc != LUA_OK) {
                fprintf(stderr, "phase %zu: %s\n", i, lua_tostring(L, -1));
                failed = 1;
                break;
            }
        }
        hl_lua_free(&vm);
    }
    hl_platform_vfs_dispose(owned);
    return failed;
}
