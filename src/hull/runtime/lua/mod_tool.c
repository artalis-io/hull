/*
 * runtime/lua/mod_tool.c - Lua bindings for the `tool` global
 *
 * Thin Lua surface over the pure-C tool capability (src/hull/cap/tool.c):
 * spawn / spawn_read / find_files / copy / mkdir / rmdir / tmpdir /
 * exit / read_file / write_file / file_exists / file_mtime / stderr /
 * loadfile / extract_platform[_cosmo] / platform_archs, plus the
 * compiler vtable exposure (tool.compiler.*).
 *
 * Orchestration entries that pull cross-layer dependencies - the
 * resolver, doctor JSON renderer, agent JSON producers, dev-state
 * accessors, migration introspection - used to live here too. They
 * moved to src/hull/tool_orchestration.c per architectural audit A-1
 * so this file stays a binding layer and runtime/lua/ doesn't pull
 * commands/, dev_state, agent_lib, etc. into its include set.
 * `hl_lua_tool_register_orchestration` splices them onto the same
 * `tool` global after `hl_lua_tool_register` has installed the base
 * table; both calls happen in runtime/lua/runtime.c during init.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/runtime/cache_common.h"   /* sealed cache get/put */
#include "hull/cap/tool.h"
#include "hull/shared/cache_dir.h"
#include "hull/shared/cache_registry.h"
#include "hull/shared/blob_store.h"
#include "hull/runtime/tool.h"
#include "hull/build_assets.h"
#include "hull/compiler.h"
#include "hull/cosmocc_identity.h"   /* tool.cosmocc_identity */
#include "hull/obj_emit.h"
#include "hull/linker.h"
#include "hull/bundled_objs.h"
#include "../../utils/hex.h"
#include "hull/tools_install.h"
#include "hull/embedded_platform_sig.h"
#include "hull/platform_sig.h"
#include "hull/release_io.h"
#include "hull/shared/app_entry.h"
#include "hull/shared/host.h"
#include "hull/shared/cli_log.h"
#include "hull/shared/term_escape.h"   /* tool.stderr / stdout (audit 33) */
#include "hull/shared/json_term_safe.h" /* tool.stdout_json / stderr_json (audit 50) */
#include "hull/shared/dev_session.h"   /* tool.dev_sidecar_mac (audit 37) */
#include "hull/tool.h"                 /* hl_tool_set_dev_session */
#include "hull/cap/crypto.h"
#include "hull/cap/tar.h"        /* tool.bundle_verify */
#include "hull/cap/gpu.h"        /* tool.gpu_shaders_check */
#include "hull/release.h"        /* hl_release_verify_manifest_sig */
#include "hull/signature.h"  /* HL_PLATFORM_PUBKEY_HEX */
#include "hull/manifest_extract_file.h"
#include "hull/shared/generation.h"   /* hl_generation_fd, hl_generation_install */
#include "hull/vfs.h"                 /* hl_vfs_overlay_active / _reset */
#ifdef HL_FRONTEND_JS
#include "hull/frontend/js_generation.h"  /* JS source-frontend generation/session manager */
#endif

#include <signal.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#ifndef HL_VERSION
#define HL_VERSION "dev"
#endif
#include <stdlib.h>
#include <fcntl.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef HL_ENABLE_LUA

#include "lua.h"
#include "lauxlib.h"
#include "internal.h"          /* get_hl_lua_from_L, HlLua */
#include "protected.h"         /* hl_lua_pushlstring_safe */
#include "mod_buildctx.h"

/* Registry key for the unveil context pointer */
#define TOOL_UNVEIL_KEY "__hull_tool_unveil"


/* ── Lua helper: get unveil context from registry ──────────────────── */

static HlToolUnveilCtx *get_unveil_ctx(lua_State *L)
{
    lua_getfield(L, LUA_REGISTRYINDEX, TOOL_UNVEIL_KEY);
    HlToolUnveilCtx *ctx = (HlToolUnveilCtx *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    return ctx;
}

HlToolUnveilCtx *hl_lua_tool_unveil_ctx(lua_State *L)
{
    return get_unveil_ctx(L);
}

/* The path argument at @p idx of a binding that writes there (a file, or a
 * directory it fills), or NULL when the tool sandbox does not grant writing
 * and creating it. Audit 10: these bindings wrote wherever the script named,
 * past the allowlist every other tool write checks. */
static const char *tool_out_path(lua_State *L, int idx)
{
    const char *path = luaL_checkstring(L, idx);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);
    if (ctx && (hl_tool_unveil_check(ctx, path, 'w') != 0 ||
                hl_tool_unveil_check(ctx, path, 'c') != 0))
        return NULL;
    return path;
}

/* ── argv / env for a spawn ───────────────────────────────────────── *
 * Both live in Lua-owned memory (userdata left on the stack, strings held by
 * tables on the stack), so a raise anywhere - a bad argument, a conversion,
 * out of memory - leaks nothing; malloc'd copies leaked on every raise and a
 * failed env malloc dropped the variable without a word. */

/* The array at @p idx as a NULL-terminated list of its strings: a userdata
 * left on the stack, the strings held by the table. Raises on a non-string
 * element. */
static const char **tool_string_list(lua_State *L, int idx, const char *what)
{
    lua_Integer n = luaL_len(L, idx);
    if (n < 0 || (lua_Unsigned)n > (lua_Unsigned)(SIZE_MAX / sizeof(char *)) - 1)
        luaL_error(L, "%s: bad list length", what);
    const char **list = (const char **)lua_newuserdatauv(
        L, ((size_t)n + 1) * sizeof *list, 0);
    for (lua_Integer i = 1; i <= n; i++) {
        lua_rawgeti(L, idx, i);
        if (lua_type(L, -1) != LUA_TSTRING)
            luaL_error(L, "%s: element %d must be a string", what, (int)i);
        list[i - 1] = lua_tostring(L, -1);
        lua_pop(L, 1);
    }
    list[n] = NULL;
    return list;
}

/* Is @p path the program Hull's own lookup (hl_tools_lookup_path: the
 * managed tools, hull's directory, then $PATH) finds for its name? A
 * bare name would run that same file, so naming it by path grants nothing
 * more. Compared after hl_host_normalize_path, without case on Windows. */
static int tool_is_resolved_program(lua_State *L, const char *path)
{
    char base[256];   /* the NAME: clang.exe looks up as clang */
    if (hl_host_tool_name(path, base, sizeof(base)) != 0 || !base[0]) return 0;

    const char *hull_exe = NULL;
    lua_getglobal(L, "__hull_exe");
    if (lua_isstring(L, -1)) hull_exe = lua_tostring(L, -1);
    char found[PATH_MAX];
    int rc = hl_tools_lookup_path(base, hull_exe, found, sizeof(found));
    lua_pop(L, 1);
    if (rc != 0) return 0;

    char a[PATH_MAX], b[PATH_MAX];
    if (hl_host_normalize_path(path, a, sizeof(a)) < 0 ||
        hl_host_normalize_path(found, b, sizeof(b)) < 0)
        return 0;
    return hl_host_is_windows() ? strcasecmp(a, b) == 0 : strcmp(a, b) == 0;
}

/* argv from the array at index 1, or NULL (nothing pushed) for an empty
 * one. A program named by path must lie where the tool sandbox grants
 * execute: only its basename met the allowlist, so on a host with no kernel
 * unveil (macOS, Windows) ~/Downloads/evil/cc ran. The one exception is the
 * program Hull itself resolved for that name (tool.find_tool's answer, e.g.
 * a clang on $PATH in C:/msys64/ucrt64/bin, which no plan entry covers). */
static const char **tool_spawn_argv(lua_State *L, const char *what)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    if (luaL_len(L, 1) <= 0)
        return NULL;
    const char **argv = tool_string_list(L, 1, what);
    if (strchr(argv[0], '/') || strchr(argv[0], '\\')) {
        HlToolUnveilCtx *uctx = get_unveil_ctx(L);
        if (uctx && hl_tool_unveil_check(uctx, argv[0], 'x') != 0 &&
            !tool_is_resolved_program(L, argv[0]))
            luaL_error(L, "%s: %s is outside the tool sandbox", what, argv[0]);
    }
    return argv;
}

/* ── tool.spawn(argv_table [, env_table]) → (bool, int) ────────────── */

static int l_tool_spawn(lua_State *L)
{
    /* Fix the argument slots first: the argv list is left on the stack, and
     * with one argument it would otherwise sit at index 2 and be read as the
     * env table. */
    lua_settop(L, 2);
    const char **argv = tool_spawn_argv(L, "tool.spawn");
    if (!argv) {
        lua_pushboolean(L, 0);
        lua_pushinteger(L, -1);
        return 2;
    }

    /* Optional arg 2: an env table { KEY = VALUE, ... } applied in the child
     * before exec (e.g. ZIG_GLOBAL_CACHE_DIR for a sandbox-writable zig cache):
     * a NULL-terminated array of "KEY=VALUE" strings a table keeps alive. */
    const char **envadd = NULL;
    if (!lua_isnoneornil(L, 2)) {
        luaL_checktype(L, 2, LUA_TTABLE);
        size_t cap = 0;
        lua_pushnil(L);
        while (lua_next(L, 2) != 0) { cap++; lua_pop(L, 1); }
        envadd = (const char **)lua_newuserdatauv(L, (cap + 1) * sizeof *envadd, 0);
        lua_newtable(L);                       /* holds the KEY=VALUE strings */
        int hold = lua_gettop(L);
        size_t envn = 0;
        lua_pushnil(L);
        while (envn < cap && lua_next(L, 2) != 0) {
            /* Only string KEYS: never lua_tostring a key during a lua_next
             * walk (it converts a numeric key in place and can corrupt the
             * traversal). A non-string key or value is refused. */
            if (lua_type(L, -2) != LUA_TSTRING ||
                (lua_type(L, -1) != LUA_TSTRING && lua_type(L, -1) != LUA_TNUMBER))
                return luaL_error(L, "tool.spawn: env entries must be string = string");
            const char *k = lua_tostring(L, -2);
            const char *v = luaL_tolstring(L, -1, NULL);   /* pushes a copy */
            lua_pushfstring(L, "%s=%s", k, v);
            lua_remove(L, -2);                 /* the tolstring copy */
            envadd[envn] = lua_tostring(L, -1);
            lua_rawseti(L, hold, (lua_Integer)++envn);
            lua_pop(L, 1);                     /* value */
        }
        envadd[envn] = NULL;
    }

    int rc = envadd ? hl_tool_spawn_env(argv, envadd) : hl_tool_spawn(argv);
    lua_pushboolean(L, rc == 0);
    lua_pushinteger(L, rc);
    return 2;
}

/* ── tool.spawn_read(argv_table) → string | nil ──────────────────── */

static int l_tool_spawn_read(lua_State *L)
{
    const char **argv = tool_spawn_argv(L, "tool.spawn_read");
    if (!argv) {
        lua_pushnil(L);
        return 1;
    }

    size_t out_len = 0;
    char *output = hl_tool_spawn_read(argv, &out_len);
    if (!output) {
        lua_pushnil(L);
        return 1;
    }
    int pushed = hl_lua_pushlstring_safe(L, output, out_len);
    free(output);
    if (pushed != 0)
        return luaL_error(L, "tool.spawn_read: out of memory");
    return 1;
}

/* ── tool.find_files(dir, pattern, opts?) → table ─────────────────
 * opts.include_vendor (bool, default false): walk into directories
 * named "vendor". Useful for `static/vendor/*` asset enumeration;
 * source walks should leave it at the default. node_modules and
 * dotfiles are still always skipped, unless
 * opts.all_entries (bool, default false): every entry that is not a
 * directory, dot-names and symbolic links included, with every real
 * directory walked (HL_TOOL_FIND_ALL) - the view `hull verify` needs to
 * agree with --verify-sig's startup scan (audit 22). */

static int find_files_push_k(lua_State *L)
{
    char **files = (char **)lua_touserdata(L, 1);
    lua_newtable(L);
    lua_Integer idx = 1;
    for (char **p = files; *p; p++) {
        lua_pushstring(L, *p);
        lua_rawseti(L, -2, idx++);
    }
    return 1;
}

static int l_tool_find_files(lua_State *L)
{
    const char *dir = luaL_checkstring(L, 1);
    const char *pattern = luaL_checkstring(L, 2);
    int include_vendor = 0;
    char **extra = NULL;                  /* NULL-terminated (calloc-zeroed), C-owned */
    int exclude_requested = 0, exclude_ok = 1;
    if (lua_type(L, 3) == LUA_TTABLE) {
        lua_getfield(L, 3, "include_vendor");
        include_vendor = lua_toboolean(L, -1) ? HL_TOOL_FIND_VENDOR : 0;
        lua_pop(L, 1);
        lua_getfield(L, 3, "all_entries");
        if (lua_toboolean(L, -1)) include_vendor |= HL_TOOL_FIND_ALL;
        lua_pop(L, 1);
        lua_getfield(L, 3, "exclude_dirs");
        if (lua_type(L, -1) == LUA_TTABLE) {
            exclude_requested = 1;
            size_t n = lua_rawlen(L, -1);
            extra = calloc(n + 1, sizeof(char *));   /* zeroed -> NULL-terminated at any k */
            if (!extra) {
                exclude_ok = 0;
            } else {
                size_t k = 0;
                for (size_t i = 1; i <= n; i++) {
                    lua_rawgeti(L, -1, (lua_Integer)i);
                    /* strings only: converting a number allocates, and a
                     * raise here would leak 'extra' */
                    const char *s = lua_type(L, -1) == LUA_TSTRING
                                  ? lua_tostring(L, -1) : NULL;
                    lua_pop(L, 1);
                    if (!s) continue;
                    char *dup = strdup(s);
                    if (!dup) { exclude_ok = 0; break; }   /* fail closed: no unpruned run */
                    extra[k++] = dup;
                }
            }
        }
        lua_pop(L, 1);                    /* pop exclude_dirs (table or nil) */
    }

    /* Exclusions requested but not buildable -> fail closed rather than run an UNPRUNED
     * discovery the caller would treat as authoritative. */
    if (exclude_requested && !exclude_ok) {
        if (extra) { for (char **e = extra; *e; e++) free(*e); free(extra); }
        lua_newtable(L);
        lua_pushstring(L, "find_files: could not build exclusion list (out of memory)");
        return 2;
    }

    HlToolUnveilCtx *ctx = get_unveil_ctx(L);

    char **files = hl_tool_find_files_ex(dir, pattern, ctx, include_vendor,
                                         (const char *const *)extra);
    if (extra) { for (char **e = extra; *e; e++) free(*e); free(extra); }

    if (!files) {                        /* NULL = error (OOM / access denied), NOT empty */
        lua_newtable(L);
        lua_pushstring(L, "find_files: discovery failed (out of memory or access denied)");
        return 2;
    }

    /* Built under lua_pcall: a raise mid-way leaked the rest of 'files'. */
    int ok = lua_checkstack(L, 2);
    if (ok) {
        lua_pushcfunction(L, find_files_push_k);
        lua_pushlightuserdata(L, files);
        ok = lua_pcall(L, 1, 1, 0) == LUA_OK;
        if (!ok) lua_pop(L, 1);
    }
    for (char **p = files; *p; p++) free(*p);
    free(files);
    if (!ok)
        return luaL_error(L, "tool.find_files: out of memory");
    return 1;
}

/* ── tool.copy(src, dst) → bool ───────────────────────────────────── */

static int l_tool_copy(lua_State *L)
{
    const char *src = luaL_checkstring(L, 1);
    const char *dst = luaL_checkstring(L, 2);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);

    int rc = hl_tool_copy(src, dst, ctx);
    lua_pushboolean(L, rc == 0);
    return 1;
}

/* ── tool.rename(src, dst) → bool ──────────────────────────────────
 *
 * POSIX-atomic rename. Used by the AOT cache (and any other
 * content-addressed writer) to publish a tmp file under the final
 * cache name without observers ever seeing a partially-written
 * artifact. Both paths get unveil-checked for write AND create: a
 * rename removes the source's directory entry and adds the
 * destination's. 'r' on the source let a read-only grant (the app
 * directory, hull's own directory, ~/.hull/tools) lose files where only
 * the userspace list applies; Landlock refused the same call.
 */
static int l_tool_rename(lua_State *L)
{
    const char *src = luaL_checkstring(L, 1);
    const char *dst = luaL_checkstring(L, 2);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);
    if (ctx) {
        if (hl_tool_unveil_check(ctx, src, 'w') != 0 ||
            hl_tool_unveil_check(ctx, src, 'c') != 0 ||
            hl_tool_unveil_check(ctx, dst, 'w') != 0 ||
            hl_tool_unveil_check(ctx, dst, 'c') != 0) {
            lua_pushboolean(L, 0);
            return 1;
        }
    }
    lua_pushboolean(L, rename(src, dst) == 0);
    return 1;
}

/* ── tool.remove_file(path) → bool ─────────────────────────────────
 *
 * Best-effort unlink, gated by tool-mode unveil ('w'). Returns true
 * if the file is gone after the call (either we unlinked it or it
 * was already absent), false otherwise. Used to clean up tmp files
 * left over from cache writes.
 */
static int l_tool_remove_file(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);
    if (ctx && hl_tool_unveil_check(ctx, path, 'w') != 0) {
        lua_pushboolean(L, 0);
        return 1;
    }
    int rc = unlink(path);
    if (rc == 0 || errno == ENOENT) {
        lua_pushboolean(L, 1);
    } else {
        lua_pushboolean(L, 0);
    }
    return 1;
}

/* ── tool.mkdir(path) → bool ──────────────────────────────────────── */

static int l_tool_mkdir(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);

    int rc = hl_tool_mkdir(path, ctx);
    lua_pushboolean(L, rc == 0);
    return 1;
}

/* ── tool.rmdir(path) → bool ──────────────────────────────────────── */

static int l_tool_rmdir(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);

    int rc = hl_tool_rmdir(path, ctx);
    lua_pushboolean(L, rc == 0);
    return 1;
}

/* ── tool.tmpdir() ─────────────────────────────────────────────────── */

static int l_tool_tmpdir(lua_State *L)
{
    /* On a cosmo hull on Windows, ensure the shared TMPDIR is set BEFORE
     * mkdtemp, and create the build tempdir under it - so hull's inputs
     * (app_registry.c, ...) land where cosmocc, driven later through busybox,
     * resolves them (cosmo maps `/tmp` via $TMPDIR). No-op / `/tmp` elsewhere. */
    const char *base = "/tmp";
#ifdef __COSMOPOLITAN__
    char cosmo_td[512];
    hl_tool_cosmo_prepare_tmpdir();
    if (hl_tool_cosmo_tmpdir(cosmo_td, sizeof(cosmo_td)) == 0)
        base = cosmo_td;   /* forward-slash shared dir on cosmo/Windows */
#endif
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);
    if (ctx && hl_tool_unveil_check(ctx, base, 'c') != 0) {
        lua_pushnil(L);
        return 1;
    }
    char tmpl[600];
    int n = snprintf(tmpl, sizeof(tmpl), "%s/hull_XXXXXX", base);
    if (n < 0 || (size_t)n >= sizeof(tmpl)) {
        lua_pushnil(L);
        return 1;
    }
    char *dir = mkdtemp(tmpl);
    if (!dir) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushstring(L, dir);
    return 1;
}

/* ── tool.exit(code) ───────────────────────────────────────────────── */

static int l_tool_exit(lua_State *L)
{
    int code = (int)luaL_checkinteger(L, 1);
    exit(code);
    return 0; /* unreachable */
}

/* ── tool.read_file(path) ──────────────────────────────────────────── */

static int l_tool_read_file(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);

    if (ctx && hl_tool_unveil_check(ctx, path, 'r') != 0) {
        lua_pushnil(L);
        return 1;
    }

    /* Regular files only (O_NONBLOCK: opening a FIFO does not wait for a
     * writer, and fstat then refuses it), read whole in C, the descriptor
     * closed before anything can raise: the luaL_Buffer reads raised with
     * the FILE* open. */
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        lua_pushnil(L);
        return 1;
    }
    struct stat st;
    char *data = NULL;
    size_t len = 0, cap = 0;
    int ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    while (ok) {
        if (len == cap) {
            size_t ncap = cap ? cap * 2 : 65536;
            char *nd = ncap > cap ? (char *)realloc(data, ncap) : NULL;
            if (!nd) { ok = 0; break; }
            data = nd;
            cap = ncap;
        }
        ssize_t r = read(fd, data + len, cap - len);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { ok = 0; break; }
        if (r == 0) break;
        len += (size_t)r;
    }
    close(fd);
    if (!ok) {
        free(data);
        lua_pushnil(L);
        return 1;
    }
    int pushed = hl_lua_pushlstring_safe(L, data ? data : "", len);
    free(data);
    if (pushed != 0)
        return luaL_error(L, "tool.read_file: out of memory");
    return 1;
}

/* ── tool.write_file(path, data) ───────────────────────────────────── */

/* Open a tool output for writing. O_NOFOLLOW: a package.sig (or any output)
 * planted in an app tree as a symlink redirected this write - `hull build
 * --sign` overwrote its target. O_NONBLOCK + regular files only: opening a
 * planted FIFO for writing waited for a reader for ever (audit 47). The
 * caller has already checked the path against the tool allowlist. */
static FILE *tool_open_output(const char *path)
{
    int wfd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC,
                   0644);
    struct stat wst;
    if (wfd >= 0 && (fstat(wfd, &wst) != 0 || !S_ISREG(wst.st_mode))) {
        close(wfd);
        wfd = -1;
    }
    FILE *f = wfd >= 0 ? fdopen(wfd, "wb") : NULL;
    if (!f && wfd >= 0) close(wfd);
    return f;
}

static int l_tool_write_file(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    size_t len;
    const char *data = luaL_checklstring(L, 2, &len);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);

    if (ctx && hl_tool_unveil_check(ctx, path, 'w') != 0) {
        lua_pushboolean(L, 0);
        return 1;
    }

    FILE *f = tool_open_output(path);
    if (!f) {
        lua_pushboolean(L, 0);
        return 1;
    }
    size_t written = fwrite(data, 1, len, f);
    fclose(f);
    lua_pushboolean(L, written == len);
    return 1;
}

/* ── tool.file_exists(path) ────────────────────────────────────────── */

static int l_tool_file_exists(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);

    if (ctx && hl_tool_unveil_check(ctx, path, 'r') != 0) {
        lua_pushboolean(L, 0);
        return 1;
    }

    lua_pushboolean(L, access(path, F_OK) == 0);
    return 1;
}

/* ── tool.path_kind(path) → "dir"|"file"|"other"|nil ───────────────────
 * stat() (follows symlinks): an explicitly-named root/target may legitimately be a
 * symlink; directory discovery uses find_files (which lstat's + skips symlinks). Used
 * by hull analyze for positional resolution + explicit-target regular-file checks;
 * file_exists is access(F_OK) only and cannot distinguish a directory. */
static int l_tool_path_kind(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);

    if (ctx && hl_tool_unveil_check(ctx, path, 'r') != 0) {
        lua_pushnil(L);
        return 1;
    }

    struct stat st;
    if (stat(path, &st) != 0) {
        lua_pushnil(L);
    } else if (S_ISDIR(st.st_mode)) {
        lua_pushstring(L, "dir");
    } else if (S_ISREG(st.st_mode)) {
        lua_pushstring(L, "file");
    } else {
        lua_pushstring(L, "other");
    }
    return 1;
}

/* ── tool.is_symlink(path) → true | false (nil when not readable) ──────
 * lstat(): whether @p path itself is a symbolic link. find_files skips links
 * BELOW its root but opens the root by name, following it, so hull build
 * embedded whatever a symlinked static/ (templates/, migrations/, compute/,
 * shaders/) pointed at - other projects under the invocation directory,
 * served publicly from the signed binary (audit 20). build.lua refuses such
 * a root with this, as the dev server's static serving does. */
static int l_tool_is_symlink(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);
    /* lstat reads only the directory entry, so the grant that matters is the
     * PARENT directory's. Checking the path itself resolved it - following the
     * very link being asked about - so a link pointing outside the grants was
     * "denied", read as nil, and every caller took nil for "not a link": a
     * cloned app's static/ -> ../elsewhere was embedded (macOS, whose temp
     * dirs are outside the tool grants). */
    if (ctx) {
        size_t n = strlen(path);
        while (n > 1 && path[n - 1] == '/') n--;
        size_t slash = n;
        while (slash > 0 && path[slash - 1] != '/') slash--;
        char parent[PATH_MAX];
        if (slash == 0) {
            parent[0] = '.'; parent[1] = '\0';
        } else {
            size_t plen = slash > 1 ? slash - 1 : 1;   /* keep "/" for root */
            if (plen >= sizeof(parent)) { lua_pushnil(L); return 1; }
            memcpy(parent, path, plen);
            parent[plen] = '\0';
        }
        if (hl_tool_unveil_check(ctx, parent, 'r') != 0) {
            lua_pushnil(L);
            return 1;
        }
    }
    struct stat st;
    lua_pushboolean(L, lstat(path, &st) == 0 && S_ISLNK(st.st_mode));
    return 1;
}

/* tool.realpath(path) -> canonical_abs | (nil, "missing"|"denied"|"error").
 * Resolves symlinks + . / .. to a canonical absolute path. Used by hull analyze to
 * enforce containment on the REAL location of an explicit target (a symlink whose
 * spelling is inside the root but which resolves outside must be rejected), and to
 * distinguish a missing target (ENOENT) from an inaccessible one (EACCES). */
static int l_tool_realpath(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);

    if (ctx && hl_tool_unveil_check(ctx, path, 'r') != 0) {
        lua_pushnil(L);
        lua_pushstring(L, "denied");
        return 2;
    }

    char buf[PATH_MAX];
    if (realpath(path, buf) == NULL) {
        int e = errno;
        lua_pushnil(L);
        lua_pushstring(L, (e == ENOENT || e == ENOTDIR) ? "missing"
                          : (e == EACCES ? "denied" : "error"));
        return 2;
    }
    lua_pushstring(L, buf);
    return 1;
}

/* ── tool.app_entry_ts(dir) → path | nil | (nil, err) ─────────────────
 * The TypeScript entry of the app at @p dir ("<dir>/app.ts" or app.mts), nil
 * when it has none, or (nil, err) when one sits beside another entry: the
 * same rule every runner applies (hl_app_entry_ts), so a tool command reads
 * the entry `hull dev` / `hull test` would run, or refuses as they do. */
static int l_tool_app_entry_ts(lua_State *L)
{
    const char *dir = luaL_checkstring(L, 1);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);

    if (ctx && hl_tool_unveil_check(ctx, dir, 'r') != 0) {
        lua_pushnil(L);
        return 1;
    }
    char path[PATH_MAX], err[512];
    int ts = hl_app_entry_ts(dir, path, sizeof path, err, sizeof err);
    if (ts < 0) {
        lua_pushnil(L);
        lua_pushstring(L, err);
        return 2;
    }
    if (ts == 0)
        lua_pushnil(L);
    else
        lua_pushstring(L, path);
    return 1;
}

/* ── tool.file_mtime(path) → number|nil ────────────────────────────── */

static int l_tool_file_mtime(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);

    if (ctx && hl_tool_unveil_check(ctx, path, 'r') != 0) {
        lua_pushnil(L);
        return 1;
    }

    struct stat st;
    if (stat(path, &st) != 0) {
        lua_pushnil(L);
        return 1;
    }
    /* Return seconds since epoch as a Lua number. */
    lua_pushnumber(L, (lua_Number)st.st_mtime);
    return 1;
}

/* ── tool.stderr(msg) ──────────────────────────────────────────────── */

/* tool.stderr(str): write to stderr with control bytes escaped
 * (hl_term_fwrite_escaped: LF / tab kept, CR as \r, every other control -
 * ESC and NUL included - and DEL as \xNN; UTF-8 unchanged). A plugin's
 * message names files, manifest strings and package.sig fields of the tree
 * it works on, and written raw an ESC / OSC sequence there rewrote the
 * terminal or set the clipboard under hull verify / inspect / deploy /
 * modules / check / analyze / compute / eject (audit 33). tool.stderr_raw
 * writes verbatim, for text the plugin built entirely itself. */
static int l_tool_stderr(lua_State *L)
{
    size_t len = 0;
    const char *msg = luaL_checklstring(L, 1, &len);
    hl_term_fwrite_escaped(stderr, msg, len);
    return 0;
}

static int l_tool_stderr_raw(lua_State *L)
{
    size_t len = 0;
    const char *msg = luaL_checklstring(L, 1, &len);
    fwrite(msg, 1, len, stderr);
    return 0;
}

/* tool.escape(str) -> str: app-derived text (a manifest-extraction error, a
 * file name from the app's tree) made safe to print, with the rules
 * hl_log_escape_line applies to log records: CR / LF as the two characters
 * \r / \n, every other control byte but tab (ESC above all) and DEL as
 * \xNN: one line of text. An ESC / OSC 52 sequence in an app's error
 * message rewrote the terminal or set the clipboard under `hull build` /
 * `manifest` / `check` / `modules` / `deploy` (audit 32). Since audit 33
 * tool.stderr / tool.stdout / print escape every control byte but LF and
 * tab themselves, so this is for keeping app text on one line; its output
 * holds no control byte, so the writers leave it as it is. Embedded NULs are
 * escaped too (\x00): the text is taken by length. */
static void tool_push_escaped(lua_State *L, const char *s, size_t len)
{
    static const char hex[] = "0123456789abcdef";
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\n' || c == '\r') {
            luaL_addchar(&b, '\\');
            luaL_addchar(&b, c == '\n' ? 'n' : 'r');
        } else if ((c < 0x20 && c != '\t') || c == 0x7f) {
            luaL_addchar(&b, '\\');
            luaL_addchar(&b, 'x');
            luaL_addchar(&b, hex[c >> 4]);
            luaL_addchar(&b, hex[c & 15]);
        } else {
            luaL_addchar(&b, (char)c);
        }
    }
    luaL_pushresult(&b);
}

static int l_tool_escape(lua_State *L)
{
    size_t len = 0;
    const char *s = luaL_tolstring(L, 1, &len);
    tool_push_escaped(L, s, len);
    return 1;
}

/* tool.stdout(str): write to STDOUT (and flush), control bytes escaped as
 * tool.stderr escapes them (audit 33). `print` in every Hull Lua VM is routed
 * to stderr (hl_lua_print), so a command whose primary output is DATA (e.g.
 * hull analyze --json, which must keep stdout pure JSON) writes it here.
 * tool.stdout_raw writes verbatim: for an already-encoded payload (JSON from
 * json.encode, which escapes every C0 control itself) whose bytes must not
 * change - DEL is legal raw in JSON, and \x7f would not be. */
static int l_tool_stdout(lua_State *L)
{
    size_t len = 0;
    const char *msg = luaL_checklstring(L, 1, &len);
    hl_term_fwrite_escaped(stdout, msg, len);
    fflush(stdout);
    return 0;
}

/* ── tool.dev_sidecar_mac(kind, app_dir, session_pid, content) ──────── *
 *
 * The MAC a `hull dev --agent` sidecar carries (include/hull/shared/
 * dev_session.h), keyed by the session key the publisher took from
 * HL_DEV_SESSION_ENV before this VM started (hl_tool_set_dev_session). Only
 * the discovery kind, for hull.project.publish. nil when this process has
 * no session key (a publish run by hand) - the generation is then written
 * without a MAC and never served as the live one (audit 37). The key itself
 * never reaches Lua. */
static char g_tool_dev_session[HL_DEV_SESSION_NONCE_LEN + 1];

void hl_tool_set_dev_session(const char *nonce)
{
    if (nonce && hl_dev_session_nonce_valid(nonce))
        memcpy(g_tool_dev_session, nonce, sizeof g_tool_dev_session);
    else
        hl_secure_zero(g_tool_dev_session, sizeof g_tool_dev_session);
}

static int l_tool_dev_sidecar_mac(lua_State *L)
{
    const char *kind = luaL_checkstring(L, 1);
    const char *app_dir = luaL_checkstring(L, 2);
    lua_Integer sp = luaL_checkinteger(L, 3);
    size_t len = 0;
    const char *content = luaL_checklstring(L, 4, &len);
    char mac[HL_DEV_SIDECAR_MAC_LEN + 1];
    if (!g_tool_dev_session[0] || strcmp(kind, HL_DEV_SIDECAR_DISCOVERY) != 0 ||
        sp <= 0 || sp > INT_MAX ||
        hl_dev_sidecar_mac(g_tool_dev_session, kind, app_dir, (long)sp,
                           content, len, mac) != 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushstring(L, mac);
    return 1;
}

/* tool.stdout_is_tty() -> bool: whether stdout is a terminal. `hull plugins
 * generation` refuses one: its bundle carries plugin output bytes raw, and a
 * cloned tree's plugin could write ESC / OSC 52 to the user's terminal
 * (audit 51). */
static int l_tool_stdout_is_tty(lua_State *L)
{
    lua_pushboolean(L, isatty(STDOUT_FILENO) == 1);
    return 1;
}

static int l_tool_stdout_raw(lua_State *L)
{
    size_t len = 0;
    const char *msg = luaL_checklstring(L, 1, &len);
    fwrite(msg, 1, len, stdout);
    fflush(stdout);
    return 0;
}

/* tool.stdout_json(json) / tool.stderr_json(json): write JSON text with DEL
 * and the C1 controls escaped as the same JSON value
 * (hl_json_fwrite_terminal_safe, the rewrite agent / MCP output gets).
 * json.encode escapes only C0, so a manifest string or a plugin result
 * holding U+009B reached the terminal as a raw CSI through `hull manifest`,
 * `hull modules list --json`, `hull plugins --json` and `hull analyze --json`
 * (audit 50). Every json.encode result a tool writes goes through these;
 * the _raw writers are for bytes that are not JSON (a generation bundle). */
static int tool_write_json(lua_State *L, FILE *f)
{
    size_t len = 0;
    const char *msg = luaL_checklstring(L, 1, &len);
    hl_json_fwrite_terminal_safe(f, msg, len);
    fflush(f);
    return 0;
}

static int l_tool_stdout_json(lua_State *L) { return tool_write_json(L, stdout); }
static int l_tool_stderr_json(lua_State *L) { return tool_write_json(L, stderr); }

/* ── tool.extract_manifest_js(path) → JSON string | nil ────────────── *
 *
 * Used by build.lua / manifest.lua / inspect.lua to read
 * app.manifest({...}) out of a JS entry point. Thin Lua wrapper around
 * hl_manifest_extract_js_from_file (which owns the transient HlJS
 * lifecycle so runtime/lua doesn't need to include runtime/js.h).
 *
 * Returns nil if the app didn't declare a manifest. Raises a Lua error
 * if hull was built without HL_ENABLE_JS, or if the runtime / load
 * fails. */
static int l_tool_extract_manifest_js(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    /* An optional pipeline generation (a bundle string): the child loads
     * the entry with its overlay installed (hull build of an app with
     * pipeline work - a TypeScript entry runs only from it). */
    size_t gen_len = 0;
    const char *gen = luaL_optlstring(L, 2, NULL, &gen_len);
    HlToolUnveilCtx *uctx = get_unveil_ctx(L);
    if (uctx && hl_tool_unveil_check(uctx, path, 'r') != 0)
        return luaL_error(L, "tool.extract_manifest_js: %s: not readable in "
                          "the tool sandbox", path);

    char  *json = NULL;
    size_t json_len = 0;
    char  *err  = NULL;

    /* The extraction runs in a re-exec'd child (#427), so it needs a path to
     * this binary. hl_release_io_self_path handles Linux/macOS; on cosmo it
     * cannot, and __hull_exe (argv[0], set by hull_tool) is the only route. */
    const char *hull_exe = NULL;
    lua_getglobal(L, "__hull_exe");
    if (lua_isstring(L, -1)) hull_exe = lua_tostring(L, -1);

    int gen_fd = -1;
    if (gen) {
        gen_fd = hl_generation_fd((const uint8_t *)gen, gen_len);
        if (gen_fd < 0)
            return luaL_error(L, "tool.extract_manifest_js: cannot hand over "
                              "the pipeline generation: %s", strerror(errno));
    }
    int rc = hl_manifest_extract_js_with_generation(path, hull_exe, gen_fd,
                                                    &json, &json_len, &err);
    if (gen_fd >= 0) close(gen_fd);
    lua_pop(L, 1);   /* __hull_exe - popped only after the call, which borrows it */
    if (rc != 0) {
        /* The message carries the app's own error text: escaped, as the
         * Lua extraction's is (audit 32). */
        char buf[256];
        snprintf(buf, sizeof(buf), "tool.extract_manifest_js: %s",
                 err ? err : "unknown error");
        free(err);
        tool_push_escaped(L, buf, strlen(buf));
        return lua_error(L);
    }
    free(err); /* defensive - should be NULL on success */

    if (!json) {
        lua_pushnil(L);
        return 1;
    }

    lua_pushlstring(L, json, json_len);
    free(json);
    return 1;
}

/* ── tool.extract_manifest_lua(path [, generation]) → json|nil, err|nil ─ *
 *
 * Runs the Lua app's top level in a fresh, sandboxed runtime - never this
 * tool VM - and returns its manifest as JSON (nil when none was declared),
 * plus the error its top level raised, if any. A manifest declared before
 * that error still comes back; the caller decides whether the error counts.
 * An optional pipeline generation (a bundle string) is installed as the
 * loaders' overlay for the extraction only, so the entry and the modules it
 * requires are the ones that will run, as extract_manifest_js's child sees
 * them (audit 49: the manifest was read from the shadowed source).
 * See hl_lua_extract_manifest_json. */
static int l_tool_extract_manifest_lua(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    size_t gen_len = 0;
    const char *gen = luaL_optlstring(L, 2, NULL, &gen_len);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);
    if (ctx && hl_tool_unveil_check(ctx, path, 'r') != 0) {
        lua_pushnil(L);
        lua_pushfstring(L, "%s: not readable in the tool sandbox", path);
        return 2;
    }
    if (gen) {
        char gerr[256];
        if (hl_vfs_overlay_active()) {
            lua_pushnil(L);
            lua_pushstring(L, "a pipeline generation is already installed");
            return 2;
        }
        if (hl_generation_install((const uint8_t *)gen, gen_len, gerr,
                                  sizeof gerr) != 0) {
            lua_pushnil(L);
            lua_pushfstring(L, "pipeline generation refused: %s", gerr);
            return 2;
        }
    }
    HlLua *lua = get_hl_lua_from_L(L);
    char *json = NULL, *err = NULL;
    size_t json_len = 0;
    (void)hl_lua_extract_manifest_json(path, lua ? lua->base.platform_vfs : NULL,
                                       &json, &json_len, &err);
    if (gen) hl_vfs_overlay_reset();
    if (json) lua_pushlstring(L, json, json_len); else lua_pushnil(L);
    /* err is the app's top-level error message: every caller prints it, so
     * it comes back escaped (audit 32: an ESC / OSC 52 sequence in it reached
     * the terminal under hull build / manifest / check / modules / deploy). */
    if (err) tool_push_escaped(L, err, strlen(err)); else lua_pushnil(L);
    free(json);
    free(err);
    return 2;
}

/* ── tool.extract_platform(dir) → bool ─────────────────────────────── */

static int l_tool_extract_platform(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    int rc = dir ? hl_build_extract_platform(dir) : -1;
    lua_pushboolean(L, rc == 0);
    return 1;
}

/* ── tool.extract_feature_runtime(dir, rt) → bool ──────────────────── */

static int l_tool_extract_feature_runtime(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    const char *rt  = luaL_checkstring(L, 2);
    int rc = dir ? hl_build_extract_feature_runtime(dir, rt) : -1;
    lua_pushboolean(L, rc == 0);
    return 1;
}

/* ── tool.extract_feature_http(dir) → bool ─────────────────────────── */

static int l_tool_extract_feature_http(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    int rc = dir ? hl_build_extract_feature_http(dir) : -1;
    lua_pushboolean(L, rc == 0);
    return 1;
}

/* ── tool.extract_feature_http_rt(dir, rt) → bool ──────────────────── */

static int l_tool_extract_feature_http_rt(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    const char *rt  = luaL_checkstring(L, 2);
    int rc = dir ? hl_build_extract_feature_http_rt(dir, rt) : -1;
    lua_pushboolean(L, rc == 0);
    return 1;
}

/* ── tool.extract_feature_tui_rt(dir, rt) → bool ───────────────────── */

static int l_tool_extract_feature_tui_rt(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    const char *rt  = luaL_checkstring(L, 2);
    int rc = dir ? hl_build_extract_feature_tui_rt(dir, rt) : -1;
    lua_pushboolean(L, rc == 0);
    return 1;
}

/* ── tool.extract_feature_wasm(dir) / _wasm_rt(dir, rt) → bool ──────── */

static int l_tool_extract_feature_wasm(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    int rc = dir ? hl_build_extract_feature_wasm(dir) : -1;
    lua_pushboolean(L, rc == 0);
    return 1;
}

static int l_tool_extract_feature_wasm_rt(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    const char *rt  = luaL_checkstring(L, 2);
    int rc = dir ? hl_build_extract_feature_wasm_rt(dir, rt) : -1;
    lua_pushboolean(L, rc == 0);
    return 1;
}

static int l_tool_extract_feature_sqlite_rt(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    const char *rt  = luaL_checkstring(L, 2);
    int rc = dir ? hl_build_extract_feature_sqlite_rt(dir, rt) : -1;
    lua_pushboolean(L, rc == 0);
    return 1;
}

static int l_tool_extract_feature_sqlite(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    int rc = dir ? hl_build_extract_feature_sqlite(dir) : -1;
    lua_pushboolean(L, rc == 0);
    return 1;
}

static int l_tool_extract_feature_tls(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    int rc = dir ? hl_build_extract_feature_tls(dir) : -1;
    lua_pushboolean(L, rc == 0);
    return 1;
}

static int l_tool_extract_feature_keel(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    int rc = dir ? hl_build_extract_feature_keel(dir) : -1;
    lua_pushboolean(L, rc == 0);
    return 1;
}

/* ── tool.extract_feature_image(dir) / _image_rt(dir, rt) → bool ────── */

static int l_tool_extract_feature_image(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    int rc = dir ? hl_build_extract_feature_image(dir) : -1;
    lua_pushboolean(L, rc == 0);
    return 1;
}

static int l_tool_extract_feature_image_rt(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    const char *rt  = luaL_checkstring(L, 2);
    int rc = dir ? hl_build_extract_feature_image_rt(dir, rt) : -1;
    lua_pushboolean(L, rc == 0);
    return 1;
}

/* ── tool.extract_platform_cosmo(dir) → bool ───────────────────────── */
/*
 * Extract both arch-specific archives and set up the .aarch64/ directory
 * layout that cosmocc expects:
 *   dir/libhull_platform.a          ← x86_64
 *   dir/.aarch64/libhull_platform.a ← aarch64
 */

/* Create / truncate @p path and write [data, data + len): 0 / -1. A symlink
 * at @p path is not followed (as tool.write_file), and a short write
 * removes the file. */
static int tool_write_nofollow(const char *path, const void *data, size_t len)
{
#ifdef O_NOFOLLOW
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
#else
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
#endif
    if (fd < 0) return -1;
    const unsigned char *p = (const unsigned char *)data;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        off += (size_t)w;
    }
    int ok = close(fd) == 0 && off == len;
    if (!ok) unlink(path);
    return ok ? 0 : -1;
}

static int l_tool_extract_platform_cosmo(lua_State *L)
{
    const char *dir = tool_out_path(L, 1);
    if (!dir) {
        lua_pushboolean(L, 0);
        return 1;
    }

    const HlEmbeddedPlatform *platforms = NULL;
    int count = hl_build_get_platforms(&platforms);
    if (count < 2 || !platforms) {
        lua_pushboolean(L, 0);
        return 1;
    }

    /* Extract x86_64 as dir/libhull_platform.a */
    char path[1024];
    snprintf(path, sizeof(path), "%s/libhull_platform.a", dir);
    const HlEmbeddedPlatform *x86 = NULL;
    const HlEmbeddedPlatform *arm = NULL;

    for (int i = 0; i < count; i++) {
        if (strstr(platforms[i].arch, "x86_64"))
            x86 = &platforms[i];
        else if (strstr(platforms[i].arch, "aarch64"))
            arm = &platforms[i];
    }

    if (!x86 || !arm) {
        lua_pushboolean(L, 0);
        return 1;
    }

    /* Write x86_64 archive */
    if (tool_write_nofollow(path, x86->data, x86->len) != 0) {
        lua_pushboolean(L, 0);
        return 1;
    }

    /* Create .aarch64/ subdir. Raw mkdir (single component; the parent `dir` is
     * hull's own build tempdir, already created) - consistent with the raw fopen
     * writes above, and unlike hl_tool_mkdir it doesn't component-walk, which on
     * cosmo/Windows would try to mkdir the "C:" drive prefix of a drive-colon
     * path and fail. EEXIST is fine (re-extract). */
    char aarch64_dir[1024];
    snprintf(aarch64_dir, sizeof(aarch64_dir), "%s/.aarch64", dir);
    if (mkdir(aarch64_dir, 0755) != 0 && errno != EEXIST) {
        lua_pushboolean(L, 0);
        return 1;
    }

    /* Write aarch64 archive */
    snprintf(path, sizeof(path), "%s/.aarch64/libhull_platform.a", dir);
    if (tool_write_nofollow(path, arm->data, arm->len) != 0) {
        lua_pushboolean(L, 0);
        return 1;
    }

    lua_pushboolean(L, 1);
    return 1;
}

/* ── tool.platform_archs() → table | nil ───────────────────────────── */

static int l_tool_platform_archs(lua_State *L)
{
    const HlEmbeddedPlatform *platforms = NULL;
    int count = hl_build_get_platforms(&platforms);
    if (count == 0 || !platforms) {
        lua_pushnil(L);
        return 1;
    }

    lua_newtable(L);
    for (int i = 0; i < count; i++) {
        lua_pushstring(L, platforms[i].arch);
        lua_rawseti(L, -2, i + 1);
    }
    return 1;
}

/* ── Compiler vtable Lua bindings ──────────────────────────────── */

#define TOOL_COMPILER_KEY "__hull_compiler"

static int l_compiler_name(lua_State *L) {
    lua_getfield(L, LUA_REGISTRYINDEX, TOOL_COMPILER_KEY);
    HlCompiler *c = (HlCompiler *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    if (!c) { lua_pushnil(L); return 1; }
    lua_pushstring(L, hl_compiler_name(c));
    return 1;
}

static int l_compiler_is_available(lua_State *L) {
    lua_getfield(L, LUA_REGISTRYINDEX, TOOL_COMPILER_KEY);
    HlCompiler *c = (HlCompiler *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    lua_pushboolean(L, c && hl_compiler_is_available(c));
    return 1;
}

static int l_compiler_version(lua_State *L) {
    lua_getfield(L, LUA_REGISTRYINDEX, TOOL_COMPILER_KEY);
    HlCompiler *c = (HlCompiler *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    if (!c) { lua_pushnil(L); return 1; }
    char *v = hl_compiler_version(c);
    if (v) { lua_pushstring(L, v); free(v); }
    else   { lua_pushnil(L); }
    return 1;
}

static int l_compiler_compile(lua_State *L) {
    const char *src = luaL_checkstring(L, 1);
    const char *obj = tool_out_path(L, 2);
    const char *inc = lua_isstring(L, 3) ? lua_tostring(L, 3) : NULL;
    lua_getfield(L, LUA_REGISTRYINDEX, TOOL_COMPILER_KEY);
    HlCompiler *c = (HlCompiler *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    if (!c || !obj) { lua_pushboolean(L, 0); return 1; }
    lua_pushboolean(L, hl_compiler_compile(c, src, obj, inc) == 0);
    return 1;
}

/*
 * tool.emit_app_registry(entries, format, arch [, elf_osabi, elf_flags
 *                        [, out_path]]) → string|true|nil
 *
 * Serialize hl_app_entries[] directly as a relocatable object (the
 * compiler-free build path). entries is an array of { name = "...",
 * data = "<bytes>" }; format ∈ "elf"|"macho"|"coff"; arch ∈
 * "x86_64"|"aarch64". Returns the object bytes as a Lua string, or, with
 * out_path, writes them to that file and returns true; nil + message on
 * error. hull build passes out_path: a returned string is a second copy of
 * every embedded byte in the tool VM's 64 MB heap, which held a build to
 * ~30 MB of embedded files. See docs/compiler_free_build.md.
 */
static int l_emit_app_registry(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    const char *fmt  = luaL_checkstring(L, 2);
    const char *arch = luaL_checkstring(L, 3);
    int osabi = (int)luaL_optinteger(L, 4, 0);
    int flags = (int)luaL_optinteger(L, 5, 0);
    const char *out_path = luaL_optstring(L, 6, NULL);
    if (out_path) {
        HlToolUnveilCtx *uctx = get_unveil_ctx(L);
        if (uctx && (hl_tool_unveil_check(uctx, out_path, 'w') != 0 ||
                     hl_tool_unveil_check(uctx, out_path, 'c') != 0)) {
            lua_pushnil(L);
            lua_pushstring(L, "path not allowed");
            return 2;
        }
    }

    HlObjTarget tgt;
    if      (strcmp(fmt, "elf")   == 0) tgt.format = HL_OBJ_ELF;
    else if (strcmp(fmt, "macho") == 0) tgt.format = HL_OBJ_MACHO;
    else if (strcmp(fmt, "coff")  == 0) tgt.format = HL_OBJ_COFF;
    else { lua_pushnil(L); lua_pushfstring(L, "unknown object format '%s'", fmt); return 2; }
    if      (strcmp(arch, "x86_64")  == 0) tgt.arch = HL_OBJ_X86_64;
    else if (strcmp(arch, "aarch64") == 0) tgt.arch = HL_OBJ_AARCH64;
    else { lua_pushnil(L); lua_pushfstring(L, "unknown object arch '%s'", arch); return 2; }
    tgt.elf_osabi = (unsigned char)osabi;
    tgt.elf_flags = (unsigned int)flags;

    size_t n = (size_t)luaL_len(L, 1);

    /* The marshalling loop below pushes 3 values per entry (entry table, name,
     * data) and KEEPS them on the Lua stack so the borrowed name/data pointers
     * stay alive through the emit. That is 3*n slots - far past the LUA_MINSTACK
     * (20) a C function starts with. The Lua C API REQUIRES growing the stack
     * before pushing beyond that; without it, entry ~7 (3*7 > 20) writes past
     * the stack top - undefined behaviour that corrupts memory and crashed with
     * a SIGSEGV on x86_64 while silently "working" on arm64 (a real app has
     * dozens of embedded files). Grow it up front, with an overflow-safe bound. */
    if (n > (size_t)(INT_MAX - LUA_MINSTACK) / 3) {
        lua_pushnil(L);
        lua_pushfstring(L, "too many app_registry entries (%d)", (int)n);
        return 2;
    }
    if (n && !lua_checkstack(L, (int)(3 * n) + LUA_MINSTACK)) {
        lua_pushnil(L);
        lua_pushstring(L, "cannot grow the Lua stack for app_registry entries");
        return 2;
    }

    /* Lua-owned (a userdata on the stack): the loop below reads fields and
     * can raise, which leaked a calloc'd array. */
    HlEmitEntry *ents = NULL;
    if (n) {
        if (n > SIZE_MAX / sizeof(*ents)) {
            lua_pushnil(L); lua_pushstring(L, "out of memory"); return 2;
        }
        ents = (HlEmitEntry *)lua_newuserdatauv(L, n * sizeof(*ents), 0);
    }
    /* Borrow name/data pointers from the Lua strings kept on the stack (grown
     * above); they stay valid until the C function returns, which is after the
     * emit call completes. */
    for (size_t i = 0; i < n; i++) {
        lua_rawgeti(L, 1, (lua_Integer)(i + 1));      /* entry table */
        lua_getfield(L, -1, "name");
        lua_getfield(L, -2, "data");
        size_t dlen = 0;
        const char *name = lua_tostring(L, -2);
        const char *data = lua_tolstring(L, -1, &dlen);
        if (!name) {
            lua_pushnil(L); lua_pushfstring(L, "entry %d missing name", (int)(i + 1));
            return 2;
        }
        ents[i].name = name;
        ents[i].data = (const unsigned char *)(data ? data : "");
        ents[i].len  = (unsigned int)dlen;
        /* Keep name+data+entry on the stack so the pointers stay alive. */
    }

    unsigned char *obj = NULL; size_t objlen = 0;
    int rc = hl_obj_emit_app_registry(&tgt, ents, n, &obj, &objlen);
    if (rc != 0 || !obj) {
        free(obj);
        lua_pushnil(L); lua_pushstring(L, "object emit failed"); return 2;
    }
    if (out_path) {
        FILE *f = tool_open_output(out_path);
        int bad = !f || fwrite(obj, 1, objlen, f) != objlen;
        if (f && fclose(f) != 0) bad = 1;
        free(obj);
        if (bad) {
            if (f) unlink(out_path);
            lua_pushnil(L);
            lua_pushfstring(L, "cannot write %s", out_path);
            return 2;
        }
        lua_pushboolean(L, 1);
        return 1;
    }
    int pushed = hl_lua_pushlstring_safe(L, obj, objlen);
    free(obj);
    if (pushed != 0)
        return luaL_error(L, "tool.emit_app_registry: out of memory");
    return 1;
}

/*
 * tool.write_app_registry_c(path, entries) → true | nil, message
 *
 * Write the C source of hl_app_entries[] for the C-compiler build path:
 * one `static const unsigned char` array per entry, then the sorted entry
 * table. entries is the list tool.emit_app_registry takes ({ name, data },
 * already sorted by name and free of duplicates). The source is streamed to
 * the file here; building it as Lua strings held ~24 bytes of tool-VM heap
 * per embedded byte, so a build past ~2 MiB of embedded files ran out of the
 * tool VM's 64 MB (a `--with` feature or cosmo build). Each array carries
 * its length explicitly, so an empty file is `{ 0 }` with length 0, not an
 * empty initializer.
 */
static int reg_c_escape_name(FILE *f, const char *name, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)name[i];
        int rc;
        if (ch == '"')       rc = fputs("\\\"", f);
        else if (ch == '\\') rc = fputs("\\\\", f);
        else if (ch < 32 || ch == '?' || ch == 127)
            rc = fprintf(f, "\\%03o", ch);
        else
            rc = fputc(ch, f);
        if (rc < 0) return -1;
    }
    return 0;
}

static int l_tool_write_app_registry_c(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);
    if (ctx && (hl_tool_unveil_check(ctx, path, 'w') != 0 ||
                hl_tool_unveil_check(ctx, path, 'c') != 0)) {
        lua_pushnil(L);
        lua_pushstring(L, "path not allowed");
        return 2;
    }
    lua_Integer n = luaL_len(L, 2);
    if (n < 0 || (unsigned long long)n > UINT_MAX) {
        lua_pushnil(L);
        lua_pushstring(L, "too many app_registry entries");
        return 2;
    }

    /* Validate every entry before the file is created, so a bad entry
     * neither raises with the file open nor leaves half a source behind. */
    for (lua_Integer i = 1; i <= n; i++) {
        lua_rawgeti(L, 2, i);
        if (!lua_istable(L, -1)) {
            lua_pushnil(L);
            lua_pushfstring(L, "entry %d is not a table", (int)i);
            return 2;
        }
        int tn = lua_getfield(L, -1, "name");
        int td = lua_getfield(L, -2, "data");
        size_t dlen = 0;
        if (tn != LUA_TSTRING || td != LUA_TSTRING) {
            lua_pushnil(L);
            lua_pushfstring(L, "entry %d needs a string name and data", (int)i);
            return 2;
        }
        lua_tolstring(L, -1, &dlen);
        if (dlen > UINT_MAX) {
            lua_pushnil(L);
            lua_pushfstring(L, "entry %d is larger than 4 GiB", (int)i);
            return 2;
        }
        lua_pop(L, 3);
    }

    FILE *f = tool_open_output(path);
    if (!f) {
        lua_pushnil(L);
        lua_pushfstring(L, "cannot open %s for writing", path);
        return 2;
    }
    static const char hexd[] = "0123456789abcdef";
    int bad = fputs("/* Auto-generated unified app registry by hull build - do not edit */\n\n", f) < 0;

    /* One array per entry: "  0x00, 0x01, ..." twelve bytes to a line. */
    for (lua_Integer i = 1; i <= n && !bad; i++) {
        lua_rawgeti(L, 2, i);
        lua_getfield(L, -1, "data");
        size_t dlen = 0;
        const unsigned char *d = (const unsigned char *)lua_tolstring(L, -1, &dlen);
        bad = fprintf(f, "static const unsigned char hl_app_e%lld[] = {\n",
                      (long long)i) < 0;
        if (dlen == 0 && !bad) bad = fputs("  0\n", f) < 0;
        char line[12 * 6 + 4];
        for (size_t off = 0; off < dlen && !bad; off += 12) {
            size_t k = 0, end = off + 12 < dlen ? off + 12 : dlen;
            line[k++] = ' '; line[k++] = ' ';
            for (size_t j = off; j < end; j++) {
                line[k++] = '0'; line[k++] = 'x';
                line[k++] = hexd[d[j] >> 4]; line[k++] = hexd[d[j] & 15];
                line[k++] = ',';
                if (j + 1 < end) line[k++] = ' ';
            }
            line[k++] = '\n';
            bad = fwrite(line, 1, k, f) != k;
        }
        if (!bad) bad = fputs("};\n\n", f) < 0;
        lua_pop(L, 2);
    }

    if (!bad) bad = fputs("#include \"entry.h\"\nconst HlEntry hl_app_entries[] = {\n", f) < 0;
    for (lua_Integer i = 1; i <= n && !bad; i++) {
        lua_rawgeti(L, 2, i);
        lua_getfield(L, -1, "name");
        lua_getfield(L, -2, "data");
        size_t nlen = 0, dlen = 0;
        const char *name = lua_tolstring(L, -2, &nlen);
        lua_tolstring(L, -1, &dlen);
        bad = fputs("    { \"", f) < 0 ||
              reg_c_escape_name(f, name, nlen) != 0 ||
              fprintf(f, "\", hl_app_e%lld, %lluu },\n", (long long)i,
                      (unsigned long long)dlen) < 0;
        lua_pop(L, 3);
    }
    if (!bad) bad = fputs("    { 0, 0, 0 }\n};\n", f) < 0;
    if (fclose(f) != 0) bad = 1;
    if (bad) {
        unlink(path);
        lua_pushnil(L);
        lua_pushfstring(L, "write to %s failed", path);
        return 2;
    }
    lua_pushboolean(L, 1);
    return 1;
}

/*
 * tool.bundled_object(kind) → string|nil
 *
 * Return the bytes of a pre-compiled bundled object embedded in this hull
 * (kind ∈ "app_main" | "app_feature_registry_lua" | "app_feature_registry_js"),
 * or nil when this build embedded none. Used by the --no-compiler build path.
 */
static int l_tool_bundled_object(lua_State *L) {
    const char *kind = luaL_checkstring(L, 1);
    const unsigned char *data = NULL; size_t len = 0;
    if (hl_bundled_object(kind, &data, &len) != 0) { lua_pushnil(L); return 1; }
    lua_pushlstring(L, (const char *)data, len);
    return 1;
}

/* ── tool.linker.* (the link-only vtable) ──────────────────────────── */
#define TOOL_LINKER_KEY "__hull_linker"

static int l_linker_name(lua_State *L) {
    lua_getfield(L, LUA_REGISTRYINDEX, TOOL_LINKER_KEY);
    HlLinker *l = (HlLinker *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    if (!l) { lua_pushnil(L); return 1; }
    lua_pushstring(L, hl_linker_name(l));
    return 1;
}

static int l_linker_is_available(lua_State *L) {
    lua_getfield(L, LUA_REGISTRYINDEX, TOOL_LINKER_KEY);
    HlLinker *l = (HlLinker *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    lua_pushboolean(L, l && hl_linker_is_available(l));
    return 1;
}

static int l_linker_link(lua_State *L) {
    lua_settop(L, 5);   /* the lists below go on the stack after the optional args */
    const char *output = tool_out_path(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    luaL_checktype(L, 3, LUA_TTABLE);
    lua_getfield(L, LUA_REGISTRYINDEX, TOOL_LINKER_KEY);
    HlLinker *l = (HlLinker *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    if (!l || !output) { lua_pushboolean(L, 0); return 1; }

    /* Lua-owned lists of strings the tables hold (as tool.spawn's argv): a
     * converted number was popped from under its pointer, a nil cut the
     * list short, a raise leaked the malloc'd arrays, and a negative length
     * wrote objs[-1]. */
    const char **objs = tool_string_list(L, 2, "tool.linker_link");
    const char **libs = tool_string_list(L, 3, "tool.linker_link");

    /* Optional 4th arg: cross target triple ("x86_64-linux-gnu"); 5th: target
     * format ("elf"/"macho"/"coff"). Both feed the zig backend (--target= +
     * the format-correct GC flag). Strings borrowed from the Lua stack, valid
     * across the link call. A NULL tgt (no triple + no fmt) = native default. */
    const char *triple = lua_tostring(L, 4);
    const char *fmts   = lua_tostring(L, 5);
    HlObjFormat fmt = HL_OBJ_ELF;
    if (fmts) {
        if      (strcmp(fmts, "macho") == 0) fmt = HL_OBJ_MACHO;
        else if (strcmp(fmts, "coff")  == 0) fmt = HL_OBJ_COFF;
    }
    HlLinkTarget tgt = { fmt, triple };
    int rc = hl_linker_link(l, output, objs, libs,
                            ((triple && *triple) || fmts) ? &tgt : NULL);
    lua_pushboolean(L, rc == 0);
    return 1;
}

void hl_lua_tool_expose_linker(lua_State *L, HlLinker *linker)
{
    if (!linker || !L) return;

    lua_pushlightuserdata(L, linker);
    lua_setfield(L, LUA_REGISTRYINDEX, TOOL_LINKER_KEY);

    lua_getglobal(L, "tool");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }

    lua_newtable(L);
    lua_pushcfunction(L, l_linker_name);          lua_setfield(L, -2, "name");
    lua_pushcfunction(L, l_linker_is_available);  lua_setfield(L, -2, "is_available");
    lua_pushcfunction(L, l_linker_link);          lua_setfield(L, -2, "link");
    lua_setfield(L, -2, "linker");
    lua_pop(L, 1);
}

void hl_lua_tool_expose_compiler(lua_State *L, HlCompiler *compiler)
{
    if (!compiler || !L) return;

    lua_pushlightuserdata(L, compiler);
    lua_setfield(L, LUA_REGISTRYINDEX, TOOL_COMPILER_KEY);

    lua_getglobal(L, "tool");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }

    lua_newtable(L);
    lua_pushcfunction(L, l_compiler_name);         lua_setfield(L, -2, "name");
    lua_pushcfunction(L, l_compiler_is_available);  lua_setfield(L, -2, "is_available");
    lua_pushcfunction(L, l_compiler_version);       lua_setfield(L, -2, "version");
    lua_pushcfunction(L, l_compiler_compile);       lua_setfield(L, -2, "compile");
    lua_setfield(L, -2, "compiler");
    lua_pop(L, 1);
}


/* ── tool.find_tool(name) → path|nil ──────────────────────────────
 *
 * Resolve a Hull-managed tool's executable path using the same
 * 4-step lookup order as `hl_tools_lookup_path()`:
 *   1. $HOME/.hull/tools/<name>
 *   2. dirname(hull_exe)/<name>
 *   3. $PATH lookup
 * Returns nil if not found. Used by build.lua to locate `wamrc`.
 */
static int l_tool_find_tool(lua_State *L)
{
    const char *name = luaL_checkstring(L, 1);
    /* Pull the hull binary path from the global `__hull_exe`, which
     * runtime/lua/runtime.c sets at tool-mode init. */
    const char *hull_exe = NULL;
    lua_getglobal(L, "__hull_exe");
    if (lua_isstring(L, -1)) hull_exe = lua_tostring(L, -1);
    char out[PATH_MAX];
    int rc = hl_tools_lookup_path(name, hull_exe, out, sizeof(out));
    lua_pop(L, 1);
    if (rc != 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushstring(L, out);
    return 1;
}

/* ── tool.cosmocc_identity([cc]) → status, detail, qualified_version ──
 *
 * Which cosmocc tree is `cc` - by default the driver tool.compiler runs
 * (include/hull/cosmocc_identity.h)? status is
 * "qualified", "reference" or "unqualified"; detail names the tree and what
 * was found; qualified_version is the cosmocc this hull qualifies. build.lua
 * warns (never refuses) when a cosmo app is linked with anything but the
 * qualified one. Reads only what the tool sandbox allows.
 */
static int cosmocc_may_read(const char *path, void *ud)
{
    return hl_tool_unveil_check((HlToolUnveilCtx *)ud, path, 'r') == 0 ? 0 : -1;
}

static int l_tool_cosmocc_identity(lua_State *L)
{
    const char *cc = luaL_optstring(L, 1, NULL);
    if (!cc) {
        lua_getfield(L, LUA_REGISTRYINDEX, TOOL_COMPILER_KEY);
        HlCompiler *c = (HlCompiler *)lua_touserdata(L, -1);
        lua_pop(L, 1);
        cc = c ? hl_compiler_system_path(c) : NULL;
        if (!cc) { lua_pushnil(L); return 1; }
    }
    HlToolUnveilCtx *uctx = get_unveil_ctx(L);
    char detail[PATH_MAX + 128];
    HlCosmoccStatus st = hl_cosmocc_identify(cc, NULL, NULL,
                                             uctx ? cosmocc_may_read : NULL, uctx,
                                             detail, sizeof detail);
    lua_pushstring(L, st == HL_COSMOCC_QUALIFIED ? "qualified"
                    : st == HL_COSMOCC_REFERENCE ? "reference" : "unqualified");
    lua_pushstring(L, detail);
    lua_pushstring(L, hl_cosmocc_policy()->version);
    return 3;
}

/* ── tool.hull_cache_dir([kind]) → "<path>/" | nil, err ──
 *
 * Resolve `$HOME/.hull/cache/[<kind>/]`, creating the directories on
 * demand. With no argument returns the cache root; with a name like
 * "compute-aot" returns the subdir for that cache kind. Returns the
 * path WITH a trailing slash, ready for concatenation.
 *
 * Used by the AOT cache (build.lua → aot_cache.lua), the bytecode
 * cache (C-side), and future cache consumers. Honors the same
 * HULL_NO_CACHE / HULL_NO_<KIND>_CACHE env vars as
 * `hl_hull_cache_disabled` - but the disable check is the caller's
 * responsibility (we just resolve the path).
 *
 * Returns nil + error string on failure (no $HOME / mkdir failed /
 * invalid kind).
 */
static int l_tool_hull_cache_dir(lua_State *L)
{
    const char *kind = luaL_optstring(L, 1, NULL);
    char out[PATH_MAX];
    int rc = kind
        ? hl_hull_cache_subdir(kind, out, sizeof(out))
        : hl_hull_cache_dir(out, sizeof(out));
    if (rc != 0) {
        lua_pushnil(L);
        lua_pushstring(L,
            "cache dir unavailable (HOME unset or mkdir failed)");
        return 2;
    }
    lua_pushstring(L, out);
    return 1;
}

/* ── tool.self_path() → the running hull binary's absolute path | nil ──
 *
 * What the build plugin runner spawns (hull.buildctx.plugin): __hull_exe is
 * argv[0], which may be relative or a bare name found on PATH. */
static int l_tool_self_path(lua_State *L)
{
    char out[PATH_MAX];
    if (hl_release_io_self_path(out, sizeof out) != 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushstring(L, out);
    return 1;
}

/* ── tool.platform_cache_dir() → "$HOME/.hull/platform" | nil ──
 *
 * Where `hull flavor install` stores fetched per-flavor platform libs.
 * Returns the path (not guaranteed to exist) so `hull build --flavor` can
 * look for a cached lib there; nil when HOME is unset. */
static int l_tool_platform_cache_dir(lua_State *L)
{
    const char *home = hl_host_home();
    if (!home || !*home) { lua_pushnil(L); return 1; }
    char out[PATH_MAX];
    int n = snprintf(out, sizeof(out), "%s/.hull/platform", home);
    if (n <= 0 || (size_t)n >= (int)sizeof(out)) { lua_pushnil(L); return 1; }
    lua_pushstring(L, out);
    return 1;
}

/* ── tool.feature_cache_dir() → "$HOME/.hull/feature" | nil ──
 *
 * Where `hull feature install` stores fetched per-feature libs
 * (libhull_feature-<name>-<arch>.a). Returns the path (not guaranteed to exist)
 * so `hull build` can look for a composed feature lib there; nil when HOME is
 * unset. Re-verify a cache-sourced lib with tool.platform_verify(dir, asset),
 * which is generic over the cache dir. */
static int l_tool_feature_cache_dir(lua_State *L)
{
    const char *home = hl_host_home();
    if (!home || !*home) { lua_pushnil(L); return 1; }
    char out[PATH_MAX];
    int n = snprintf(out, sizeof(out), "%s/.hull/feature", home);
    if (n <= 0 || (size_t)n >= (int)sizeof(out)) { lua_pushnil(L); return 1; }
    lua_pushstring(L, out);
    return 1;
}

/* ── tool.platform_verify(dir, asset) → boolean ──
 *
 * Offline re-verify of an installed platform lib against the signed manifest
 * `hull flavor install` cached in `dir`, anchored on the EMBEDDED release
 * pubkey (not the writable dir). `hull build --flavor` calls this before
 * linking a lib pulled from ~/.hull/platform, closing the install->build
 * TOCTOU. Returns true iff the lib matches its signed digest. */
static int l_tool_platform_verify(lua_State *L)
{
    const char *dir   = luaL_checkstring(L, 1);
    const char *asset = luaL_checkstring(L, 2);
    const char *file  = luaL_optstring(L, 3, NULL);   /* the copy to hash */
    /* And the cached manifest must be THIS hull's release (audit 9): the
     * install fetched from that tag, so another signed release's manifest
     * and asset in its place is refused. A hull that is not a release
     * build installs nothing and so verifies nothing from the cache. */
    char tag[64];
    if (hl_release_io_self_tag(tag, sizeof tag) != 0) {
        fprintf(stderr, "hull build: this hull (%s) is not a release build, so "
                        "a library cached by `hull feature|flavor install` "
                        "cannot be checked against its release; build the "
                        "library from source instead\n", HL_VERSION);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pushboolean(L, hl_release_io_verify_local_asset_release(dir, asset, file, tag) == 0);
    return 1;
}

/* ── tool.bundle_verify(bundle_dir, member[, copy]) → true | nil, err ──
 *
 * Offline re-verify of ONE file of an installed tool bundle (the musl
 * platform archives a --target=*-musl build links) - the install->build
 * TOCTOU that tool.platform_verify closes for flavor / feature libs. The
 * bundle's extracted files carry no signature of their own; the release
 * signed the .tar. So: `hull tools install` keeps the signed manifest and
 * the asset's name in the bundle directory (.hull-bundle.*); here the
 * manifest signature is checked against the EMBEDDED release pubkey, the
 * tar is read back from the content-addressed tools store and must hash to
 * the signed digest, and `member` on disk (or `copy`, a copy of it the build
 * already made - verify what will be linked) must be byte-identical to that
 * member of the tar. */
static int bundle_read_small(const char *path, char *buf, size_t cap, size_t *out_len)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (size_t)st.st_size >= cap) {
        close(fd);
        return -1;
    }
    size_t got = 0;
    while (got < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (got != (size_t)st.st_size) return -1;
    buf[got] = '\0';
    *out_len = got;
    return 0;
}

typedef struct {
    const char          *want;
    const unsigned char *data;
    size_t               size;
    int                  found;
} BundleMemberFind;

static int bundle_member_cb(const HlTarEntry *e, void *ctx)
{
    BundleMemberFind *f = (BundleMemberFind *)ctx;
    if (e->is_dir || strcmp(e->name, f->want) != 0) return 0;
    f->data = e->data;
    f->size = e->size;
    f->found = 1;
    return 1;
}

static int l_tool_bundle_verify(lua_State *L)
{
    const char *dir    = luaL_checkstring(L, 1);
    const char *member = luaL_checkstring(L, 2);
    const char *copy   = luaL_optstring(L, 3, NULL);   /* the copy to hash */
    const char *why = NULL;

    static char manifest[1 << 20];   /* the release manifest: a few KB */
    char asset[256], sig[512], path[PATH_MAX];
    size_t mlen = 0, alen = 0, slen = 0;
    char expected[65];
    uint8_t *tar = NULL;
    size_t tar_len = 0;
    HlBlobStore *store = NULL;

    if ((size_t)snprintf(path, sizeof path, "%s/.hull-bundle-asset", dir) >= sizeof path ||
        bundle_read_small(path, asset, sizeof asset, &alen) != 0) {
        why = "no install record (.hull-bundle-asset) - reinstall the bundle";
        goto out;
    }
    while (alen > 0 && (asset[alen - 1] == '\n' || asset[alen - 1] == '\r'))
        asset[--alen] = '\0';
    if (alen == 0 || strchr(asset, '/') || strchr(asset, '\\')) {
        why = "malformed install record";
        goto out;
    }
    if ((size_t)snprintf(path, sizeof path, "%s/.hull-bundle.sha256", dir) >= sizeof path ||
        bundle_read_small(path, manifest, sizeof manifest, &mlen) != 0) {
        why = "no cached signed manifest - reinstall the bundle";
        goto out;
    }
    if (hl_release_pubkey_configured()) {
        if ((size_t)snprintf(path, sizeof path, "%s/.hull-bundle.sha256.sig", dir) >= sizeof path ||
            bundle_read_small(path, sig, sizeof sig, &slen) != 0 ||
            hl_release_verify_manifest_sig(manifest, mlen, sig, slen, NULL) != 0) {
            why = "the cached manifest's release signature does not verify";
            goto out;
        }
    }
    /* And the cached manifest must be THIS hull's release (audit 17, as
     * tool.platform_verify since audit 9): the install fetched from that
     * tag, so another signed release's manifest + bundle in its place is
     * refused. A hull that is not a release build verifies nothing from
     * the cache. A bundle installed before the install recorded the
     * release's hull.version (.hull-bundle.version) is reinstalled once. */
    {
        char tag[64];
        if (hl_release_io_self_tag(tag, sizeof tag) != 0) {
            why = "this hull is not a release build, so an installed bundle "
                  "cannot be checked against its release";
            goto out;
        }
        if (hl_release_io_check_cached_release(dir, ".hull-bundle.sha256",
                                               manifest, mlen, tag) != 0) {
            why = "the cached manifest is not this hull's release - reinstall "
                  "the bundle";
            goto out;
        }
    }
    if (hl_release_io_find_checksum(manifest, mlen, asset, expected) != 0) {
        why = "the bundle is not in its signed manifest";
        goto out;
    }

    {
        const HlCacheKind *tools_kind = hl_cache_find("tools");
        char root[PATH_MAX];
        if (!tools_kind || hl_cache_resolve_path(tools_kind, root, sizeof root) != 0 ||
            hl_blob_store_open(&store, NULL, root, /*shard_depth=*/1, 0) != 0) {
            why = "cannot open the tools store";
            goto out;
        }
        /* Content-addressed: the bytes must hash to the SIGNED digest. */
        if (hl_blob_store_get_verified(store, expected, 0, &tar, &tar_len) != 0) {
            why = "the signed bundle archive is missing from the tools store "
                  "or damaged - reinstall the bundle";
            goto out;
        }
    }

    {
        BundleMemberFind f = { member, NULL, 0, 0 };
        if (hl_tar_parse(tar, tar_len, bundle_member_cb, &f) < 0 || !f.found) {
            why = "the file is not part of the signed bundle";
            goto out;
        }
        if (copy) {
            if ((size_t)snprintf(path, sizeof path, "%s", copy) >= sizeof path) {
                why = "path too long";
                goto out;
            }
        } else if ((size_t)snprintf(path, sizeof path, "%s/%s", dir, member) >= sizeof path) {
            why = "path too long";
            goto out;
        }
        int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st;
        if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
            (uint64_t)st.st_size != (uint64_t)f.size) {
            if (fd >= 0) close(fd);
            why = "the installed file differs from the signed bundle";
            goto out;
        }
        uint8_t want_h[32], have_h[32];
        HlSha256Ctx hc;
        hl_cap_crypto_sha256_init(&hc);
        unsigned char chunk[65536];
        size_t total = 0;
        for (;;) {
            ssize_t n = read(fd, chunk, sizeof chunk);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            hl_cap_crypto_sha256_update(&hc, chunk, (size_t)n);
            total += (size_t)n;
        }
        close(fd);
        hl_cap_crypto_sha256_final(&hc, have_h);
        if (total != f.size ||
            hl_cap_crypto_sha256(f.data ? (const void *)f.data : "", f.size, want_h) != 0 ||
            memcmp(want_h, have_h, 32) != 0) {
            why = "the installed file differs from the signed bundle";
            goto out;
        }
    }

out:
    free(tar);
    if (store) hl_blob_store_close(store);
    if (why) {
        lua_pushnil(L);
        lua_pushstring(L, why);
        return 2;
    }
    lua_pushboolean(L, 1);
    return 1;
}

/* ── tool.hull_cache_disabled([kind]) → boolean ──
 *
 * Mirrors the C-side `hl_hull_cache_disabled` so Lua callers don't
 * have to re-implement env-name composition. Pass nil for `kind` to
 * check only the global HULL_NO_CACHE switch.
 */
static int l_tool_hull_cache_disabled(lua_State *L)
{
    const char *kind = luaL_optstring(L, 1, NULL);
    lua_pushboolean(L, hl_hull_cache_disabled(kind) != 0);
    return 1;
}

/* ── tool.cache_override() → string | nil
 *
 * Returns the current `HULL_CACHE_DIR` env value, or nil when
 * unset / empty. Tool mode doesn't expose `os.getenv`, so disclosure
 * surfaces (hull inspect, future hull doctor lua tooling) need
 * this dedicated binding to surface the override status. */
static int l_tool_cache_override(lua_State *L)
{
    const char *v = getenv("HULL_CACHE_DIR");
    if (v && *v) lua_pushstring(L, v);
    else         lua_pushnil(L);
    return 1;
}

/* ── tool.cache_kinds() → list of cache-kind tables.
 *
 * Each entry: { name, description, is_runtime, path, env_var,
 *               disabled }.
 *
 *   env_var   - the granular opt-out env var ("HULL_NO_<X>_CACHE")
 *               or empty string for system stores (tools - no
 *               opt-out because it isn't a cache).
 *   disabled  - true if either HULL_NO_CACHE or env_var is set
 *               truthy in the current process.
 *
 * Single source of truth: adding a new entry to REGISTRY[] in
 * cache_registry.c automatically picks up disclosure here. */
static int l_tool_cache_kinds(lua_State *L)
{
    int global_off = hl_hull_cache_disabled(NULL);

    lua_newtable(L);
    int idx = 1;
    for (const HlCacheKind *k = hl_cache_registry(); k->name; k++) {
        lua_newtable(L);
        lua_pushstring(L, k->name);
        lua_setfield(L, -2, "name");
        lua_pushstring(L, k->description);
        lua_setfield(L, -2, "description");
        lua_pushboolean(L, k->is_runtime);
        lua_setfield(L, -2, "is_runtime");

        char path[PATH_MAX];
        if (hl_cache_resolve_path(k, path, sizeof(path)) == 0)
            lua_pushstring(L, path);
        else
            lua_pushstring(L, "");
        lua_setfield(L, -2, "path");

        /* Surface the env-var name via the canonical composer in
         * cache_dir.h. NULL env_kind → system store (no per-cache
         * opt-out applies; emit empty string). */
        if (k->env_kind) {
            char env_name[64];
            if (hl_hull_cache_env_name(k->env_kind,
                                       env_name, sizeof(env_name)) == 0) {
                lua_pushstring(L, env_name);
            } else {
                lua_pushstring(L, "");
            }
        } else {
            lua_pushstring(L, "");
        }
        lua_setfield(L, -2, "env_var");

        int per_kind_off = k->env_kind
            ? hl_hull_cache_disabled(k->env_kind) : 0;
        lua_pushboolean(L, global_off || per_kind_off);
        lua_setfield(L, -2, "disabled");

        lua_rawseti(L, -2, idx++);
    }
    return 1;
}

/* ── tool.blob_store_* - keyed CAS-style cache for tool-mode ──────
 *
 * Backed by hull/blob_store in keyed mode (see
 * hl_blob_store_put_keyed). The compute AOT cache uses this from
 * stdlib/cli/lua/hull/aot_cache.lua; future template-AST cache and
 * any other tool-side cache should reuse it.
 *
 * Stores are memoized per-process by kind so repeat lookups don't
 * re-resolve $HOME/.hull/blobs/runtime/<kind>/ on every call. */

#define HL_TOOL_MAX_STORES 8

typedef struct {
    char         kind[32];
    HlBlobStore *store;
} ToolStoreEntry;

static ToolStoreEntry g_tool_stores[HL_TOOL_MAX_STORES];
static int            g_tool_store_count = 0;

/* Resolve (and memoize) the blob store for `kind`. Returns NULL on
 * error (HOME unset, mkdir failed, invalid kind). */
static HlBlobStore *tool_store_for(const char *kind)
{
    if (!kind) return NULL;
    for (int i = 0; i < g_tool_store_count; i++) {
        if (strcmp(g_tool_stores[i].kind, kind) == 0)
            return g_tool_stores[i].store;
    }
    if (g_tool_store_count >= HL_TOOL_MAX_STORES) return NULL;

    char root[PATH_MAX];
    if (hl_hull_cache_subdir(kind, root, sizeof(root)) != 0) return NULL;
    size_t rl = strlen(root);
    if (rl > 1 && root[rl - 1] == '/') root[rl - 1] = '\0';

    HlBlobStore *s = NULL;
    if (hl_blob_store_open(&s, NULL, root, /*shard_depth=*/1, 0) != 0)
        return NULL;

    int slot = g_tool_store_count++;
    snprintf(g_tool_stores[slot].kind, sizeof(g_tool_stores[slot].kind),
             "%s", kind);
    g_tool_stores[slot].store = s;
    return s;
}

/* tool.blob_store_exists(kind, key) → boolean */
static int l_tool_blob_store_exists(lua_State *L)
{
    const char *kind = luaL_checkstring(L, 1);
    const char *key  = luaL_checkstring(L, 2);
    HlBlobStore *s = tool_store_for(kind);
    if (!s) { lua_pushboolean(L, 0); return 1; }
    lua_pushboolean(L, hl_blob_store_exists(s, key) == 1);
    return 1;
}

/* tool.blob_store_get_to(kind, key, dest_path) → bool
 *
 * If a cache entry exists for `key`, copy its bytes to `dest_path`
 * (creating it). Returns true on success, false on miss or copy
 * failure. The destination is unveil-checked via the tool sandbox
 * ('w'); source path is internal so the check is skipped. */
static int l_tool_blob_store_get_to(lua_State *L)
{
    const char *kind     = luaL_checkstring(L, 1);
    const char *key      = luaL_checkstring(L, 2);
    const char *dest     = luaL_checkstring(L, 3);
    HlBlobStore *s = tool_store_for(kind);
    if (!s) { lua_pushboolean(L, 0); return 1; }

    /* Sealed (HMAC, cache_common.c): the AOT cache holds native code a
     * build embeds, in a directory every sandboxed app can write - an
     * unauthenticated entry under a known .wasm's key was embedded into the
     * next app built from it as a "cache hit". Sealed under the TOOL key,
     * which no app runtime loads: with the runtime key (which every app
     * process holds) an app could still forge one. */
    uint8_t *bytes = NULL;
    size_t   len   = 0;
    if (hl_tool_cache_get_sealed(s, kind, key, &bytes, &len) != 0) {
        lua_pushboolean(L, 0);
        return 1;
    }

    HlToolUnveilCtx *ctx = get_unveil_ctx(L);
    if (ctx && hl_tool_unveil_check(ctx, dest, 'w') != 0) {
        free(bytes);
        lua_pushboolean(L, 0);
        return 1;
    }

    int ok = tool_write_nofollow(dest, bytes, len) == 0;
    free(bytes);
    lua_pushboolean(L, ok);
    return 1;
}

/* tool.blob_store_put_from(kind, key, src_path) → bool
 *
 * Read `src_path` and store its bytes under `key`. Source path is
 * unveil-checked ('r'). Returns true on success. */
static int l_tool_blob_store_put_from(lua_State *L)
{
    const char *kind = luaL_checkstring(L, 1);
    const char *key  = luaL_checkstring(L, 2);
    const char *src  = luaL_checkstring(L, 3);
    HlBlobStore *s = tool_store_for(kind);
    if (!s) { lua_pushboolean(L, 0); return 1; }

    HlToolUnveilCtx *ctx = get_unveil_ctx(L);
    if (ctx && hl_tool_unveil_check(ctx, src, 'r') != 0) {
        lua_pushboolean(L, 0);
        return 1;
    }

    FILE *in = fopen(src, "rb");
    if (!in) { lua_pushboolean(L, 0); return 1; }
    if (fseek(in, 0, SEEK_END) != 0) {
        fclose(in); lua_pushboolean(L, 0); return 1;
    }
    long sz = ftell(in);
    if (sz < 0 || sz > 256 * 1024 * 1024) {  /* 256 MB sanity cap */
        fclose(in); lua_pushboolean(L, 0); return 1;
    }
    rewind(in);

    uint8_t *bytes = (uint8_t *)malloc((size_t)sz > 0 ? (size_t)sz : 1);
    if (!bytes) { fclose(in); lua_pushboolean(L, 0); return 1; }
    size_t got = (sz > 0) ? fread(bytes, 1, (size_t)sz, in) : 0;
    fclose(in);
    if (got != (size_t)sz) {
        free(bytes); lua_pushboolean(L, 0); return 1;
    }

    int ok = hl_tool_cache_put_sealed(s, kind, key, bytes, (size_t)sz) == 0;   /* see get_to */
    free(bytes);
    lua_pushboolean(L, ok);
    return 1;
}

/* ── tool.platform_name() → "darwin-arm64" | "linux-x86_64" | ... ──
 *
 * Returns the running hull's platform identifier, matching the
 * arch-name format used in the embedded signed platform manifest
 * and in `hl_release_io_platform()`. Used by build.lua to look up
 * the expected SHA-256 for THIS arch when cross-checking the
 * libhull_platform.a it's about to embed in an app.
 *
 * Returns "cosmo" for cosmocc binaries (the manifest stores per-arch
 * entries under "cosmo-x86_64" / "cosmo-aarch64"; cosmo build.lua
 * code path checks BOTH explicitly, doesn't use this generic name).
 */
static int l_tool_platform_name(lua_State *L)
{
    lua_pushstring(L, hl_release_io_platform());
    return 1;
}

/* ── Host facts for the tool VM ────────────────────────────────────
 *
 * tool.platform_name() above answers "what BUILD is this hull?" and returns
 * "cosmo" for every cosmo binary regardless of where it runs. The build tools
 * additionally need "what HOST am I running on?", because that is what decides
 * the produced artifact's name and how a runnable command is spelled. A cosmo
 * hull is the same bytes on Linux, macOS and Windows, so this cannot be a
 * build-time constant - it comes from the shared runtime detector in
 * src/hull/shared/host.c, which is also what `hull doctor` consults, so the
 * two surfaces can never disagree.
 */

/* tool.host_os() → "windows" | "darwin" | "linux" | "posix" */
static int l_tool_host_os(lua_State *L)
{
    lua_pushstring(L, hl_host_os());
    return 1;
}

/* tool.exe_suffix() → ".com" on Windows, "" elsewhere.
 *
 * The suffix a produced executable needs to be launchable on THIS host.
 * Windows will not execute an extensionless file; ".com" is the APE
 * convention (and how install.ps1 names hull itself). */
static int l_tool_exe_suffix(lua_State *L)
{
    lua_pushstring(L, hl_host_exe_suffix());
    return 1;
}

/* tool.render_exec(path) → the host-correct "run this" spelling.
 *
 * "./app" on POSIX, ".\app.com" on Windows. Neither PowerShell nor a POSIX
 * shell searches the current directory, so a bare relative name is never a
 * valid instruction; this is the ONE renderer every user-facing "now run it"
 * string goes through. */
static int l_tool_render_exec(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    char out[PATH_MAX];
    if (hl_host_render_exec(path, out, sizeof(out)) != 0) {
        lua_pushstring(L, path);   /* degrade to the raw path, never nil */
        return 1;
    }
    lua_pushstring(L, out);
    return 1;
}

/* tool.log_app_phase(on) - bracket execution of USER application code.
 *
 * `hull build` runs the app entry's top level to capture app.manifest(); the
 * app's own log.info output is an artifact of that mechanism, not build
 * output. Marking the window lets the CLI log policy suppress it by default
 * and label it `[build-eval]` under --verbose, instead of it appearing
 * unexplained in the middle of a build. See include/hull/shared/cli_log.h. */
static int l_tool_log_app_phase(lua_State *L)
{
    hl_cli_log_set_app_phase(lua_toboolean(L, 1));
    return 0;
}

/* ── tool.platform_sig_get() → table | nil ────────────────────────
 *
 * Returns the embedded signed platform manifest as a Lua table:
 *
 *   { manifest = "<text bytes>", signature = "<hex+nl bytes>" }
 *
 * or nil when no signed blob is embedded (local dev builds, opt-out
 * builds, anything that hasn't run sign-platform-manifest in CI).
 *
 * Used by build.lua to:
 *   - Detect whether the running hull was built with platform-sig
 *     wired through, so it can decide whether to enforce or
 *     opt-out at app-build time.
 *   - Pass the raw bytes verbatim into package.sig.platform's new
 *     embedded fields (additive - doesn't replace today's developer-
 *     signed JSON shape).
 */
static int l_tool_platform_sig_get(lua_State *L)
{
    const unsigned char *manifest = NULL, *signature = NULL;
    size_t manifest_len = 0, sig_len = 0;
    if (hl_embedded_platform_sig(&manifest, &manifest_len,
                                 &signature, &sig_len) != 0 ||
        manifest_len == 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 2);
    lua_pushlstring(L, (const char *)manifest, manifest_len);
    lua_setfield(L, -2, "manifest");
    lua_pushlstring(L, (const char *)signature, sig_len);
    lua_setfield(L, -2, "signature");
    return 1;
}

/* ── tool.platform_sig_arch_hash(arch_name) → hex_string | nil ───
 *
 * Look up the expected SHA-256 hex of the libhull_platform.a for
 * a given arch in the embedded signed manifest. Returns nil if the
 * arch isn't in the manifest (older release manifest predates the
 * arch) OR no embedded blob is present.
 *
 * build.lua uses this to cross-check the actual SHA-256 of the .a
 * it's about to embed in an app against what the release pipeline
 * signed for that arch. Mismatch → hard reject (unless
 * --no-verify-platform).
 */
static int l_tool_platform_sig_arch_hash(lua_State *L)
{
    const char *arch = luaL_checkstring(L, 1);
    const unsigned char *manifest = NULL;
    size_t manifest_len = 0;
    if (hl_embedded_platform_sig(&manifest, &manifest_len,
                                 NULL, NULL) != 0 ||
        manifest_len == 0) {
        lua_pushnil(L);
        return 1;
    }
    char hex[65];
    if (hl_platform_sig_extract_for_arch((const char *)manifest,
                                         manifest_len, arch, hex) != 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushstring(L, hex);
    return 1;
}

/* ── tool.platform_pubkey() → hex_string | nil ────────────────────
 *
 * Returns the build-time-pinned gethull.dev platform Ed25519 public
 * key as 64 lowercase hex chars, or nil when the running hull was
 * compiled with the all-zeros placeholder (dev hull / fork without
 * platform-sig wired). verify.lua uses this to verify the
 * package.sig.platform.gethull layer signed by gethull.dev at
 * release time.
 *
 * Placeholder detection delegates to
 * `hl_platform_pubkey_is_placeholder()` so this binding and
 * signature.c §5b always agree on what "no pinned key" means.
 */
static int l_tool_platform_pubkey(lua_State *L)
{
    if (hl_platform_pubkey_is_placeholder()) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushstring(L, HL_PLATFORM_PUBKEY_HEX);
    return 1;
}

/* ── tool.sha256_file(path) → hex_string | nil, err ───────────────
 *
 * SHA-256 a file by STREAMING it through the incremental crypto API.
 * Hashing a large archive (e.g. the ~127 MB DuckDB feature lib, or the
 * wgpu GPU lib) must never materialize the file as a Lua string: that
 * would blow the tool VM's 64 MB sandbox allocator ("not enough
 * memory"). build.lua uses this to record composed feature archives in
 * package.sig.gethull.composed (issue #114). Only the 64-char hex
 * result crosses into Lua.
 */
static int l_tool_sha256_file(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    HlToolUnveilCtx *uctx = get_unveil_ctx(L);
    if (uctx && hl_tool_unveil_check(uctx, path, 'r') != 0) {
        lua_pushnil(L);
        lua_pushstring(L, "outside the tool sandbox");
        return 2;
    }
    /* Regular files only, opened O_NONBLOCK as tool.read_file opens them: a
     * FIFO planted in an app tree (types/hull/x.d.ts) held fopen for ever,
     * hanging `hull types --check` (audit 47). */
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    FILE *f = NULL;
    if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode))
        f = fdopen(fd, "rb");
    if (!f) {
        if (fd >= 0) close(fd);
        lua_pushnil(L);
        lua_pushstring(L, "cannot open file");
        return 2;
    }
    HlSha256Ctx ctx;
    hl_cap_crypto_sha256_init(&ctx);
    unsigned char buf[16384];   /* modest stack chunk; hashing is I/O-bound */
    size_t n;
    int err = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (hl_cap_crypto_sha256_update(&ctx, buf, n) != 0) { err = 1; break; }
    }
    if (!err && ferror(f)) err = 1;
    fclose(f);
    uint8_t digest[32];
    if (err || hl_cap_crypto_sha256_final(&ctx, digest) != 0) {
        lua_pushnil(L);
        lua_pushstring(L, "hash failed");
        return 2;
    }
    char hex[65];
    hl_hex_encode(digest, 32, hex, sizeof(hex));
    lua_pushstring(L, hex);
    return 1;
}

/* ── JS source-frontend dispatcher (language-neutral; always present) ─────── */
#ifdef HL_FRONTEND_JS
static int frontend_lang_is_js(lua_State *L, int idx) { return strcmp(luaL_checkstring(L, idx), "javascript") == 0; }
static int frontend_push_json(lua_State *L, char *out, size_t len)
{
    if (!out) { lua_pushnil(L); lua_pushstring(L, "frontend bridge produced no result"); return 2; }
    lua_pushlstring(L, out, len);
    free(out);
    return 1;
}
#endif
static int l_tool_frontend_available(lua_State *L)
{
#ifdef HL_FRONTEND_JS
    lua_pushboolean(L, frontend_lang_is_js(L, 1) && hl_js_gen_available());
#else
    (void)luaL_checkstring(L, 1);
    lua_pushboolean(L, 0);
#endif
    return 1;
}
static int l_tool_frontend_open(lua_State *L)
{
#ifdef HL_FRONTEND_JS
    if (!frontend_lang_is_js(L, 1)) { lua_pushnil(L); lua_pushstring(L, "unknown frontend language"); return 2; }
    int64_t t = hl_js_gen_open();
    if (t <= 0) { lua_pushnil(L); lua_pushstring(L, "frontend session open failed"); return 2; }
    lua_pushinteger(L, (lua_Integer)t);
    return 1;
#else
    (void)luaL_checkstring(L, 1);
    lua_pushnil(L); lua_pushstring(L, "javascript frontend engine not available");
    return 2;
#endif
}
static int l_tool_frontend_analyze(lua_State *L)
{
#ifdef HL_FRONTEND_JS
    if (!frontend_lang_is_js(L, 1)) return luaL_error(L, "unknown frontend language");
    int64_t token = (int64_t)luaL_checkinteger(L, 2);
    const char *path = luaL_optstring(L, 3, NULL);
    size_t slen = 0; const char *src = luaL_checklstring(L, 4, &slen);
    const char *lang = luaL_optstring(L, 5, "js");
    if (strcmp(lang, "js") != 0 && strcmp(lang, "ts") != 0)
        return luaL_argerror(L, 5, "expected \"js\" or \"ts\"");
    char *out = NULL; size_t olen = 0;
    hl_js_gen_analyze(token, (const uint8_t *)src, slen, path, lang, &out, &olen);
    return frontend_push_json(L, out, olen);
#else
    return luaL_error(L, "javascript frontend engine not available");
#endif
}
static int l_tool_frontend_declaration_semantics(lua_State *L)
{
#ifdef HL_FRONTEND_JS
    if (!frontend_lang_is_js(L, 1)) return luaL_error(L, "unknown frontend language");
    int64_t token = (int64_t)luaL_checkinteger(L, 2);
    int64_t decl_id = (int64_t)luaL_checkinteger(L, 3);
    char *out = NULL; size_t olen = 0;
    hl_js_gen_declaration_semantics(token, decl_id, &out, &olen);
    return frontend_push_json(L, out, olen);
#else
    return luaL_error(L, "javascript frontend engine not available");
#endif
}
static int l_tool_frontend_scope(lua_State *L)
{
#ifdef HL_FRONTEND_JS
    if (!frontend_lang_is_js(L, 1)) return luaL_error(L, "unknown frontend language");
    int64_t token = (int64_t)luaL_checkinteger(L, 2);
    int64_t unit_id = (int64_t)luaL_checkinteger(L, 3);
    char *out = NULL; size_t olen = 0;
    hl_js_gen_scope(token, unit_id, &out, &olen);
    return frontend_push_json(L, out, olen);
#else
    return luaL_error(L, "javascript frontend engine not available");
#endif
}
static int l_tool_frontend_type_erasure(lua_State *L)
{
#ifdef HL_FRONTEND_JS
    if (!frontend_lang_is_js(L, 1)) return luaL_error(L, "unknown frontend language");
    int64_t token = (int64_t)luaL_checkinteger(L, 2);
    int64_t unit_id = (int64_t)luaL_checkinteger(L, 3);
    char *out = NULL; size_t olen = 0;
    hl_js_gen_type_erasure(token, unit_id, &out, &olen);
    return frontend_push_json(L, out, olen);
#else
    return luaL_error(L, "javascript frontend engine not available");
#endif
}
static int l_tool_frontend_erased_source(lua_State *L)
{
#ifdef HL_FRONTEND_JS
    if (!frontend_lang_is_js(L, 1)) return luaL_error(L, "unknown frontend language");
    int64_t token = (int64_t)luaL_checkinteger(L, 2);
    int64_t unit_id = (int64_t)luaL_checkinteger(L, 3);
    char *out = NULL; size_t olen = 0;
    hl_js_gen_erased_source(token, unit_id, &out, &olen);
    return frontend_push_json(L, out, olen);
#else
    return luaL_error(L, "javascript frontend engine not available");
#endif
}
static int l_tool_frontend_close(lua_State *L)
{
#ifdef HL_FRONTEND_JS
    if (frontend_lang_is_js(L, 1)) hl_js_gen_close((int64_t)luaL_checkinteger(L, 2));
#else
    (void)luaL_checkstring(L, 1);
#endif
    return 0;
}

/* ── tool.gpu_shaders_check({paths}) → compiled | nil, err ─────────
 *
 * hull build's check of the shaders it embeds (audit convergence §7.3): a
 * built binary compiles only these, so they are checked here - the size
 * cap and the WGSL pre-check always, and a test compile when this hull has
 * a GPU backend and the host an adapter. Returns true when the test
 * compile ran, false when only the pre-check did; nil plus a message
 * naming the file on the first failure. An element may also be a table
 * { name = ..., data = ... }: a shader the build pipeline generated, checked
 * from its bytes (audit 49).
 */
static int l_tool_gpu_shaders_check(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_Integer n = luaL_len(L, 1);
    if (n < 0 || n > 4096)
        return luaL_error(L, "gpu_shaders_check: too many shaders");
    HlToolUnveilCtx *uctx = get_unveil_ctx(L);
    size_t count = (size_t)n;
    char  **bufs = calloc(count ? count : 1, sizeof *bufs);
    size_t *lens = calloc(count ? count : 1, sizeof *lens);
    const char **paths = calloc(count ? count : 1, sizeof *paths);
    const char *err = NULL;
    size_t err_i = 0;
    if (!bufs || !lens || !paths) { err = "out of memory"; goto done; }
    /* Every path first (lua_tostring may run no metamethod on a string). */
    for (size_t i = 0; i < count; i++) {
        lua_rawgeti(L, 1, (lua_Integer)i + 1);
        if (lua_type(L, -1) == LUA_TTABLE) {
            /* A generated shader: its bytes, copied as a file read would
             * (HL_GPU_WGSL_MAX_BYTES + 1 at most, which reads as too large). */
            lua_pushliteral(L, "name");
            lua_rawget(L, -2);
            paths[i] = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : NULL;
            lua_pop(L, 1);   /* the element keeps the string alive */
            size_t dlen = 0;
            const char *d = NULL;
            lua_pushliteral(L, "data");
            lua_rawget(L, -2);
            if (lua_type(L, -1) == LUA_TSTRING) d = lua_tolstring(L, -1, &dlen);
            if (d) {
                if (dlen > HL_GPU_WGSL_MAX_BYTES + 1) dlen = HL_GPU_WGSL_MAX_BYTES + 1;
                bufs[i] = malloc(dlen ? dlen : 1);
                if (bufs[i]) { memcpy(bufs[i], d, dlen); lens[i] = dlen; }
            }
            lua_pop(L, 2);
            if (!paths[i] || !d) { err = "not a shader"; err_i = i; goto done; }
            if (!bufs[i]) { err = "out of memory"; err_i = i; goto done; }
            continue;
        }
        paths[i] = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : NULL;
        lua_pop(L, 1);   /* the table keeps the string alive */
        if (!paths[i]) { err = "not a path"; err_i = i; goto done; }
    }
    for (size_t i = 0; i < count; i++) {
        if (bufs[i]) continue;   /* generated: already read */
        if (uctx && hl_tool_unveil_check(uctx, paths[i], 'r') != 0) {
            err = "outside the tool sandbox"; err_i = i; goto done;
        }
        FILE *f = fopen(paths[i], "rb");
        if (!f) { err = "cannot open file"; err_i = i; goto done; }
        size_t cap = HL_GPU_WGSL_MAX_BYTES + 1;
        bufs[i] = malloc(cap);
        size_t got = bufs[i] ? fread(bufs[i], 1, cap, f) : 0;
        int ferr = !bufs[i] || ferror(f);
        fclose(f);
        if (ferr) { err = "cannot read file"; err_i = i; goto done; }
        lens[i] = got;   /* HL_GPU_WGSL_MAX_BYTES + 1 reads as too large */
    }
    {
        const HlGpuBackend *be = NULL;
        size_t nfeat = 0;
        const HlGpuBackend *const *feats = hl_gpu_feature_backends(&nfeat);
        if (nfeat > 0 && feats) be = feats[0];
#ifdef HL_ENABLE_GPU
        if (!be) be = &hl_gpu_backend_wgpu;
#endif
        int compiled = 0;
        size_t bad = 0;
        const char *why = NULL;
        if (hl_gpu_shaders_build_check(be, (const char *const *)bufs, lens,
                                       count, &bad, &why, &compiled) != 0) {
            err = why ? why : "refused";
            err_i = bad;
            goto done;
        }
        for (size_t i = 0; i < count; i++) free(bufs[i]);
        free(bufs); free(lens); free(paths);
        lua_pushboolean(L, compiled);
        return 1;
    }
done:
    if (bufs) for (size_t i = 0; i < count; i++) free(bufs[i]);
    free(bufs); free(lens);
    {
        const char *p = (paths && err_i < count && paths[err_i])
                        ? paths[err_i] : "?";
        lua_pushnil(L);
        lua_pushfstring(L, "%s: %s", p, err);
    }
    free(paths);
    return 2;
}

static const luaL_Reg tool_funcs[] = {
    { "gpu_shaders_check",           l_tool_gpu_shaders_check },
    { "frontend_available",          l_tool_frontend_available },
    { "frontend_open",               l_tool_frontend_open },
    { "frontend_analyze",            l_tool_frontend_analyze },
    { "frontend_declaration_semantics", l_tool_frontend_declaration_semantics },
    { "frontend_scope",              l_tool_frontend_scope },
    { "frontend_type_erasure",       l_tool_frontend_type_erasure },
    { "frontend_erased_source",      l_tool_frontend_erased_source },
    { "frontend_close",              l_tool_frontend_close },
    { "spawn",                       l_tool_spawn },
    { "sha256_file",                 l_tool_sha256_file },
    { "emit_app_registry",           l_emit_app_registry },
    { "write_app_registry_c",        l_tool_write_app_registry_c },
    { "bundled_object",              l_tool_bundled_object },
    { "spawn_read",                  l_tool_spawn_read },
    { "find_files",                  l_tool_find_files },
    { "find_tool",                   l_tool_find_tool },
    { "cosmocc_identity",            l_tool_cosmocc_identity },
    { "hull_cache_dir",              l_tool_hull_cache_dir },
    { "self_path",                   l_tool_self_path },
    { "platform_cache_dir",          l_tool_platform_cache_dir },
    { "feature_cache_dir",           l_tool_feature_cache_dir },
    { "platform_verify",             l_tool_platform_verify },
    { "hull_cache_disabled",         l_tool_hull_cache_disabled },
    { "cache_kinds",                 l_tool_cache_kinds },
    { "cache_override",              l_tool_cache_override },
    { "blob_store_exists",           l_tool_blob_store_exists },
    { "blob_store_get_to",           l_tool_blob_store_get_to },
    { "blob_store_put_from",         l_tool_blob_store_put_from },
    { "platform_name",               l_tool_platform_name },
    { "host_os",                     l_tool_host_os },
    { "exe_suffix",                  l_tool_exe_suffix },
    { "render_exec",                 l_tool_render_exec },
    { "log_app_phase",               l_tool_log_app_phase },
    { "bundle_verify",               l_tool_bundle_verify },
    { "platform_sig_get",            l_tool_platform_sig_get },
    { "platform_sig_arch_hash",      l_tool_platform_sig_arch_hash },
    { "platform_pubkey",             l_tool_platform_pubkey },
    { "copy",                   l_tool_copy },
    { "rename",                 l_tool_rename },
    { "remove_file",            l_tool_remove_file },
    { "mkdir",                  l_tool_mkdir },
    { "rmdir",                  l_tool_rmdir },
    { "tmpdir",                 l_tool_tmpdir },
    { "exit",                   l_tool_exit },
    { "read_file",              l_tool_read_file },
    { "write_file",             l_tool_write_file },
    { "file_exists",            l_tool_file_exists },
    { "app_entry_ts",           l_tool_app_entry_ts },
    { "path_kind",              l_tool_path_kind },
    { "is_symlink",             l_tool_is_symlink },
    { "realpath",               l_tool_realpath },
    { "file_mtime",             l_tool_file_mtime },
    { "stderr",                 l_tool_stderr },
    { "stderr_raw",             l_tool_stderr_raw },
    { "escape",                 l_tool_escape },
    { "stdout",                 l_tool_stdout },
    { "stdout_raw",             l_tool_stdout_raw },
    { "stdout_is_tty",          l_tool_stdout_is_tty },
    { "stdout_json",            l_tool_stdout_json },
    { "stderr_json",            l_tool_stderr_json },
    { "dev_sidecar_mac",        l_tool_dev_sidecar_mac },
    { "extract_manifest_js",    l_tool_extract_manifest_js },
    { "extract_manifest_lua",   l_tool_extract_manifest_lua },
    { "extract_platform",       l_tool_extract_platform },
    { "extract_feature_runtime", l_tool_extract_feature_runtime },
    { "extract_feature_http",   l_tool_extract_feature_http },
    { "extract_feature_http_rt", l_tool_extract_feature_http_rt },
    { "extract_feature_tui_rt", l_tool_extract_feature_tui_rt },
    { "extract_feature_wasm",   l_tool_extract_feature_wasm },
    { "extract_feature_wasm_rt", l_tool_extract_feature_wasm_rt },
    { "extract_feature_sqlite_rt", l_tool_extract_feature_sqlite_rt },
    { "extract_feature_sqlite", l_tool_extract_feature_sqlite },
    { "extract_feature_tls",    l_tool_extract_feature_tls },
    { "extract_feature_keel",   l_tool_extract_feature_keel },
    { "extract_feature_image",  l_tool_extract_feature_image },
    { "extract_feature_image_rt", l_tool_extract_feature_image_rt },
    { "extract_platform_cosmo", l_tool_extract_platform_cosmo },
    { "platform_archs",         l_tool_platform_archs },
    /* Orchestration entries (modules_resolve, doctor_json, agent_*,
     * dev_*, migrate_status, modules_available) are added by
     * hl_lua_tool_register_orchestration after this base table is
     * installed - see src/hull/tool_orchestration.c. */
    { NULL, NULL }
};

/* hull.buildctx._plugin.spawn in the tool VM: the plugin's executable and
 * entry are checked against the tool sandbox's grants first (execute, read),
 * as every other tool spawn is. */
static int l_tool_plugin_spawn(lua_State *L)
{
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);
    const char *exe = luaL_checkstring(L, 1);
    const char *entry = luaL_checkstring(L, 2);
    if (ctx && (hl_tool_unveil_check(ctx, exe, 'x') != 0 ||
                hl_tool_unveil_check(ctx, entry, 'r') != 0)) {
        lua_pushnil(L);
        lua_pushliteral(L, "permission");
        return 2;
    }
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
    return lua_gettop(L);
}

/* hull.buildctx._fs.open / _store.open in the tool VM: the root is checked
 * against the tool sandbox's grants (upvalue 2: the permission, "r" or "w")
 * before the binding (upvalue 1) opens anything under it (audit 49). */
static int l_tool_root_open(lua_State *L)
{
    HlToolUnveilCtx *ctx = get_unveil_ctx(L);
    const char *root = luaL_checkstring(L, 1);
    const char *perm = lua_tostring(L, lua_upvalueindex(2));
    if (ctx && hl_tool_unveil_check(ctx, root, perm[0]) != 0) {
        lua_pushnil(L);
        lua_pushliteral(L, "permission");
        return 2;
    }
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
    return lua_gettop(L);
}

static void wrap_root_open(lua_State *L, const char *perm)
{
    lua_getfield(L, -1, "open");
    lua_pushstring(L, perm);
    lua_pushcclosure(L, l_tool_root_open, 2);
    lua_setfield(L, -2, "open");
}

void hl_lua_tool_register(lua_State *L, HlToolUnveilCtx *ctx)
{
    /* Store unveil context in registry */
    if (ctx)
        lua_pushlightuserdata(L, ctx);
    else
        lua_pushnil(L);
    lua_setfield(L, LUA_REGISTRYINDEX, TOOL_UNVEIL_KEY);

    /* Register tool table */
    luaL_newlib(L, tool_funcs);
    lua_setglobal(L, "tool");

    /* The BuildContext host's native pieces (hull.buildctx.action / plugin /
     * registry require them): tool VM only. */
    luaL_requiref(L, "hull.buildctx._fs", luaopen_hull_buildctx_fs, 0);
    wrap_root_open(L, "r");
    luaL_requiref(L, "hull.buildctx._store", luaopen_hull_buildctx_store, 0);
    wrap_root_open(L, "w");
    luaL_requiref(L, "hull.buildctx._plugin", luaopen_hull_buildctx_plugin, 0);
    lua_getfield(L, -1, "spawn");
    lua_pushcclosure(L, l_tool_plugin_spawn, 1);
    lua_setfield(L, -2, "spawn");
    lua_pop(L, 3);
}

#endif /* HL_ENABLE_LUA */
