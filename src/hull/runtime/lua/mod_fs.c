/* mod_fs.c - hull.fs module + custom require() and stdlib registration
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "mod_buffer.h"
#include "internal.h"   /* hl_lua_source_is_stdlib */
#include "hull/utils/alloc.h"
#include "hull/cap/fs.h"
#include "hull/cap/fs_resolve.h"  /* descriptor-relative virtual-root module read */
#include "hull/limits/core.h"
#include "hull/shared/work_charge.h"   /* hl_work_bytes_units */
#include "hull/module_registry.h"
#include "hull/module_resolver.h"
#include "hull/utils/path_normalize.h"
#include "hull/runtime/lua_bytecode_cache.h"
#include "hull/vfs.h"

#include "log.h"
#include "protected.h"   /* pushes that cannot leak the C buffer */

#include <sh_arena.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>  /* close */

/* ════════════════════════════════════════════════════════════════════
 * hull.fs module - filesystem capabilities
 *
 * fs.read(path)        -> string | nil, err  (binary-safe)
 * fs.write(path, bytes) -> true | nil, err
 * fs.mmap(path)        -> MappedBuffer userdata
 *
 * All three go through hl_cap_fs_* which enforces manifest fs_read /
 * fs_write allowlists. Paths are relative to the app's base_dir;
 * absolute paths and `..` traversal are rejected at the cap layer.
 * ════════════════════════════════════════════════════════════════════ */

/* The run's budget as the fs capability's charge function (@p ud is the
 * lua_State): each directory entry fs.list reads (audit 37) and every step a
 * path resolution takes (audit 38), charged as the cap does the work, never
 * raising inside it (a longjmp there would leak held descriptors); the
 * binding raises the trip after, once the cap has returned. */
int hl_lua_fs_charge(void *ud, uint64_t units)
{
    return hl_lua_budget_charge((lua_State *)ud,
                                units > INT64_MAX ? INT64_MAX : (int64_t)units);
}

/* One capability call under the run's charge scope; no Lua API in between,
 * so nothing can longjmp past hl_fs_charge_end. */
#define LUA_FS_CHARGED(L, tripped, call) do {                              \
        HlFsChargeScope cs_ = hl_fs_charge_begin(hl_lua_fs_charge, (L));    \
        call;                                                               \
        (tripped) = hl_fs_charge_end(cs_) || hl_lua_budget_tripped(L);      \
    } while (0)

/* fs.read(path) - returns the whole file contents as a binary-safe
 * Lua string, or (nil, err). Two-pass: first call hl_cap_fs_read
 * with buf=NULL to learn the size, then allocate + read. */
static int lua_fs_read(lua_State *L)
{
    HlLua *lua = get_hl_lua(L);
    if (!lua || !lua->base.fs_cfg) {
        lua_pushnil(L);
        lua_pushstring(L, "fs.read: not available (declare fs.read in manifest)");
        return 2;
    }
    const char *path = luaL_checkstring(L, 1);

    /* Both reads resolve the path (policy select, the walk, the open) and
     * are charged for it as they go (audit 38): an empty or missing file
     * cost nothing, a deep one 26 directory opens a call, for 0 units. */
    const char *err_msg = NULL;
    int64_t size;
    int tripped;
    LUA_FS_CHARGED(L, tripped,
        size = hl_cap_fs_read(lua->base.fs_cfg, path, NULL, 0, &err_msg));
    if (tripped) return hl_lua_budget_raise(L);
    if (size < 0) {
        lua_pushnil(L);
        lua_pushstring(L, err_msg ? err_msg : "read_failed");
        return 2;
    }
    if (size == 0) {
        lua_pushlstring(L, "", 0);
        return 1;
    }

    /* A file the heap could never hold is refused before anything is
     * allocated, and the read is charged before it runs (audit 15): the
     * buffer came from lua->base.alloc - the server's allocator, which no
     * VM limit covers - and a whole-file read counted as one instruction. */
    if (lua->mem_limit && (uint64_t)size > (uint64_t)lua->mem_limit) {
        lua_pushnil(L);
        lua_pushstring(L, "file_too_large");
        return 2;
    }
    lua_hlwork(L, (size_t)hl_work_bytes_units((uint64_t)size), 0);

    /* Read into VM memory: a luaL_Buffer box is a Lua allocation, so the
     * heap limit covers it (a memory error raises; nothing leaks). */
    luaL_Buffer b;
    char *buf = luaL_buffinitsize(L, &b, (size_t)size);
    int64_t got;
    LUA_FS_CHARGED(L, tripped,
        got = hl_cap_fs_read(lua->base.fs_cfg, path, buf, (size_t)size, &err_msg));
    if (tripped) return hl_lua_budget_raise(L);
    if (got < 0) {
        lua_pushnil(L);
        lua_pushstring(L, err_msg ? err_msg : "read_failed");
        return 2;
    }
    luaL_pushresultsize(&b, (size_t)got);
    return 1;
}

/* The optional opts table of fs.write: { mode = "600" } and / or
 * { private = true } (= "600"). Raises on a bad option; returns the mode,
 * 0 for none. Reads the fields before anything else of the call is done,
 * so an __index on opts runs before the write and never during it. */
static mode_t lua_fs_write_opts(lua_State *L, int idx)
{
    if (lua_isnoneornil(L, idx))
        return 0;
    luaL_checktype(L, idx, LUA_TTABLE);
    mode_t mode = 0, priv = 0;
    const char *err = NULL;
    lua_getfield(L, idx, "mode");
    int mt = lua_type(L, -1);
    if (mt == LUA_TNUMBER) {
        return (mode_t)luaL_error(L, "fs.write: mode must be an octal string "
                                  "such as \"600\", not a number (600 would "
                                  "be decimal)");
    } else if (mt == LUA_TSTRING) {
        size_t n;
        const char *s = lua_tolstring(L, -1, &n);
        if (!hl_fs_parse_mode_string(s, n, &mode, &err))
            return (mode_t)luaL_error(L, "fs.write: %s", err);
    } else if (mt != LUA_TNIL) {
        return (mode_t)luaL_error(L, "fs.write: mode must be an octal string "
                                  "such as \"600\"");
    }
    lua_pop(L, 1);
    lua_getfield(L, idx, "private");
    int pt = lua_type(L, -1);
    if (pt == LUA_TBOOLEAN) {
        if (lua_toboolean(L, -1)) priv = 0600;
    } else if (pt != LUA_TNIL) {
        return (mode_t)luaL_error(L, "fs.write: private must be a boolean");
    }
    lua_pop(L, 1);
    if (priv && mode && mode != priv) {
        char msg[128];
        snprintf(msg, sizeof msg, "fs.write: private = true and mode = \"%03o\" "
                 "disagree (private means \"600\")", (unsigned)mode);
        return (mode_t)luaL_error(L, "%s", msg);
    }
    return mode ? mode : priv;
}

/* fs.write(path, bytes [, opts]) - writes bytes to path (binary-safe).
 * Creates parent dirs as needed. opts.mode (an octal string within 0666) /
 * opts.private (= "600") set the file's permission bits; without them a new
 * file is 0644 under the umask and a replaced file keeps its bits. Returns
 * true or (nil, err). */
static int lua_fs_write(lua_State *L)
{
    HlLua *lua = get_hl_lua(L);
    if (!lua || !lua->base.fs_cfg) {
        lua_pushnil(L);
        lua_pushstring(L, "fs.write: not available (declare fs.write in manifest)");
        return 2;
    }
    const char *path = luaL_checkstring(L, 1);
    size_t len;
    const char *bytes = luaL_checklstring(L, 2, &len);
    mode_t mode = lua_fs_write_opts(L, 3);
    /* Charged BEFORE the write (audit 10): one call writes up to the whole
     * heap and counted as one instruction. One unit per 8 bytes, as blob.put;
     * lua_hlwork raises at once when the run is over, with nothing written.
     * Plus a floor for the fsyncs and rename every write does whatever its
     * size (audit 37: an empty write was free); the resolutions - the temp
     * file's create, every directory walked or made - are charged by the
     * resolver as it goes (audit 38). */
    lua_hlwork(L, (size_t)(HL_WORK_FS_WRITE_UNITS + hl_work_bytes_units(len)), 0);

    const char *err_msg = NULL;
    int rc, tripped;
    LUA_FS_CHARGED(L, tripped,
        rc = hl_cap_fs_write_mode(lua->base.fs_cfg, path, bytes, len, 0, mode,
                                  &err_msg));
    if (tripped) return hl_lua_budget_raise(L);
    if (rc != 0) {
        lua_pushnil(L);
        lua_pushstring(L, err_msg ? err_msg : "write_failed");
        return 2;
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int lua_fs_mmap(lua_State *L)
{
    HlLua *lua = get_hl_lua(L);
    if (!lua || !lua->base.fs_cfg)
        return luaL_error(L, "fs.mmap: not available (declare fs_read in manifest)");

    const char *path = luaL_checkstring(L, 1);

    /* Optional second arg { offset = N, length = M } selects a windowed,
     * page-aligned mapping (mapped-spans). A bare path stays whole-file. */
    const char *err_msg = NULL;
    HlMappedBuffer *buf;
    int window = lua_type(L, 2) == LUA_TTABLE;
    lua_Integer off = 0, length = 0;
    if (window) {
        lua_getfield(L, 2, "offset");
        off = luaL_optinteger(L, -1, 0);
        lua_pop(L, 1);
        lua_getfield(L, 2, "length");
        if (lua_isnil(L, -1)) {
            lua_pop(L, 1);
            return luaL_error(L, "fs.mmap: window requires a length");
        }
        length = lua_tointeger(L, -1);
        lua_pop(L, 1);
        if (off < 0 || length <= 0)
            return luaL_error(L, "fs.mmap: offset must be >= 0 and length > 0");
    }
    /* The map and guard registration, whatever the size (audit 37); the
     * open's resolution is charged by the resolver (audit 38). */
    lua_hlwork(L, HL_WORK_FS_MMAP_UNITS, 0);
    /* Every mapping takes one of the SIGBUS guard's slots until its buffer is
     * freed, and a full table refuses the mapping (audit 20). A buffer the
     * app dropped without close() is a small userdata the collector is in no
     * hurry to free, so a run of them filled the table for the whole
     * process: collect once and retry (audit 21). */
    for (int attempt = 0; ; attempt++) {
        err_msg = NULL;
        int tripped;
        LUA_FS_CHARGED(L, tripped,
            buf = window
                ? hl_cap_fs_mmap_window(lua->base.fs_cfg, path,
                                        (uint64_t)off, (uint64_t)length,
                                        lua->base.alloc, &err_msg)
                : hl_cap_fs_mmap(lua->base.fs_cfg, path,
                                 lua->base.alloc, &err_msg));
        if (tripped) {
            if (buf) hl_cap_fs_munmap(buf);
            return hl_lua_budget_raise(L);
        }
        if (buf || attempt > 0 || !err_msg ||
            strcmp(err_msg, "too_many_mappings") != 0)
            break;
        lua_gc(L, LUA_GCCOLLECT);
    }
    if (!buf) {
        lua_pushnil(L);
        lua_pushstring(L, err_msg ? err_msg : "mmap failed");
        return 2;
    }

    /* The userdata made protected: made plain, running out of memory raised
     * past the mapping just created, and the mapping and its struct leaked. */
    if (hl_lua_push_slot_safe(L, HL_MMAP_MT, buf) != 0) {
        hl_cap_fs_munmap(buf);
        return luaL_error(L, "fs.mmap: out of memory");
    }
    return 1;
}

/* Map the node-type enum to its stable string label (Lua/JS parity). */
static const char *fs_node_type_name(HlFsNodeType t)
{
    switch (t) {
    case HL_FS_NODE_FILE:    return "file";
    case HL_FS_NODE_DIR:     return "dir";
    case HL_FS_NODE_SYMLINK: return "symlink";
    default:                 return "other";   /* FIFO, socket, device, ... */
    }
}

/* fs.stat(path) -> { type, size, mode, mtime, uid, gid } | nil | (nil, err).
 * Present -> a metadata table. Absent -> a single nil (subsumes `exists`).
 * Error   -> (nil, err) with a stable token. lstat semantics: a terminal
 * symlink is reported as type "symlink", never followed. */
static int lua_fs_stat(lua_State *L)
{
    HlLua *lua = get_hl_lua(L);
    if (!lua || !lua->base.fs_cfg) {
        lua_pushnil(L);
        lua_pushstring(L, "fs.stat: not available (declare fs.read in manifest)");
        return 2;
    }
    const char *path = luaL_checkstring(L, 1);
    /* The policy select and the fstatat (audit 37); the walk to the parent
     * directory is charged by the resolver, step by step (audit 38). */
    lua_hlwork(L, HL_WORK_FS_STAT_UNITS, 0);

    const char *err = NULL;
    HlFsStatInfo info;
    int rc, tripped;
    LUA_FS_CHARGED(L, tripped,
        rc = hl_cap_fs_stat(lua->base.fs_cfg, path, &info, &err));
    if (tripped) return hl_lua_budget_raise(L);
    if (rc == 1) { lua_pushnil(L); return 1; }        /* absent (not an error) */
    if (rc != 0) {
        lua_pushnil(L);
        lua_pushstring(L, err ? err : "stat_failed");
        return 2;
    }
    lua_createtable(L, 0, 6);
    lua_pushstring(L, fs_node_type_name(info.type)); lua_setfield(L, -2, "type");
    lua_pushinteger(L, (lua_Integer)info.size);      lua_setfield(L, -2, "size");
    lua_pushinteger(L, (lua_Integer)info.mode);      lua_setfield(L, -2, "mode");
    lua_pushinteger(L, (lua_Integer)info.mtime);     lua_setfield(L, -2, "mtime");
    lua_pushinteger(L, (lua_Integer)info.uid);       lua_setfield(L, -2, "uid");
    lua_pushinteger(L, (lua_Integer)info.gid);       lua_setfield(L, -2, "gid");
    return 1;
}

/* fs.list(dir) -> array of { name, type, size } | (nil, err). Deterministic
 * byte-order (unsigned-byte lexicographic, shorter first). An empty directory
 * yields an empty array; a missing/denied directory yields (nil, err). */
/* A __gc-guarded owner for the C list result, so the C-heap array + names are
 * freed even if a Lua allocator OOM longjmps out of the table-building loop below
 * (the array outlives several Lua allocations that can each raise). Mirrors how the
 * MappedBuffer userdata ties a C resource to Lua GC. */
#define HL_FS_LIST_GUARD_MT "hull.fs.list.guard"

typedef struct {
    HlFsDirEntry *entries;
    size_t        count;
    HlAllocator  *alloc;
} HlFsListGuard;

static int lua_fs_list_guard_gc(lua_State *L)
{
    HlFsListGuard *g = luaL_checkudata(L, 1, HL_FS_LIST_GUARD_MT);
    if (g && g->entries) {
        hl_cap_fs_list_free(g->entries, g->count, g->alloc);
        g->entries = NULL;   /* idempotent: a later collection is a no-op */
    }
    return 0;
}

static void lua_register_fs_list_guard(lua_State *L)
{
    luaL_newmetatable(L, HL_FS_LIST_GUARD_MT);
    lua_pushcfunction(L, lua_fs_list_guard_gc);
    lua_setfield(L, -2, "__gc");
    lua_pop(L, 1);
}

static int lua_fs_list(lua_State *L)
{
    HlLua *lua = get_hl_lua(L);
    if (!lua || !lua->base.fs_cfg) {
        lua_pushnil(L);
        lua_pushstring(L, "fs.list: not available (declare fs.read in manifest)");
        return 2;
    }
    const char *path = luaL_checkstring(L, 1);
    lua_hlwork(L, HL_WORK_FS_LIST_UNITS, 0);   /* the open (audit 37) */

    /* Create the __gc guard FIRST, while it owns nothing: if this allocation OOMs,
     * there is no C result yet to leak. Only after the cap call fills `entries`
     * (with NO intervening Lua allocation) do we hand ownership to the guard, so
     * there is no window in which a Lua longjmp could strand the C array. */
    HlFsListGuard *g = (HlFsListGuard *)lua_newuserdatauv(L, sizeof(HlFsListGuard), 0);
    g->entries = NULL; g->count = 0; g->alloc = NULL;
    luaL_setmetatable(L, HL_FS_LIST_GUARD_MT);

    const char *err = NULL;
    HlFsDirEntry *entries = NULL;
    size_t count = 0;
    int rc = hl_cap_fs_list_ex(lua->base.fs_cfg, path, &entries, &count,
                               lua->base.alloc, hl_lua_fs_charge, L, &err);
    if (rc != 0 && hl_lua_budget_tripped(L))
        return hl_lua_budget_raise(L);   /* the guard owns nothing yet */
    if (rc != 0) {
        lua_pushnil(L);
        lua_pushstring(L, err ? err : "list_failed");
        return 2;   /* guard owns nothing; its __gc is a no-op */
    }
    g->entries = entries; g->count = count; g->alloc = lua->base.alloc;  /* now owned */

    /* count is bounded by HL_FS_LIST_MAX_ENTRIES (fits int). Any raise below is now
     * covered by the guard's __gc. */
    lua_createtable(L, (int)count, 0);
    for (size_t i = 0; i < count; i++) {
        lua_createtable(L, 0, 3);
        lua_pushstring(L, entries[i].name);
        lua_setfield(L, -2, "name");
        lua_pushstring(L, fs_node_type_name(entries[i].type));
        lua_setfield(L, -2, "type");
        lua_pushinteger(L, (lua_Integer)entries[i].size);
        lua_setfield(L, -2, "size");
        lua_rawseti(L, -2, (lua_Integer)(i + 1));
    }

    /* Success: free promptly and neutralize the guard (its __gc becomes a no-op).
     * The result table is on top; the guard sits below and is discarded on return. */
    hl_cap_fs_list_free(g->entries, g->count, g->alloc);
    g->entries = NULL;
    return 1;
}

static HlMappedBuffer *check_mmap(lua_State *L, int idx)
{
    HlMappedBuffer **pp = luaL_checkudata(L, idx, HL_MMAP_MT);
    if (!pp || !*pp) {
        luaL_error(L, "invalid mapped buffer");
        return NULL; /* unreachable - satisfies static analysis */
    }
    return *pp;
}

static int lua_mmap_len(lua_State *L)
{
    HlMappedBuffer *buf = check_mmap(L, 1);
    lua_pushinteger(L, buf->closed ? 0 : (lua_Integer)buf->len);
    return 1;
}

static int lua_mmap_close(lua_State *L)
{
    HlMappedBuffer **pp = luaL_checkudata(L, 1, HL_MMAP_MT);
    if (pp && *pp) {
        hl_cap_fs_munmap(*pp);
        *pp = NULL;
    }
    return 0;
}

static int lua_mmap_gc(lua_State *L)
{
    return lua_mmap_close(L);
}

static int lua_mmap_tostring(lua_State *L)
{
    HlMappedBuffer **pp = luaL_checkudata(L, 1, HL_MMAP_MT);
    if (pp && *pp && !(*pp)->closed)
        lua_pushfstring(L, "MappedBuffer(%d bytes)", (int)(*pp)->len);
    else
        lua_pushliteral(L, "MappedBuffer(closed)");
    return 1;
}

static void lua_register_mmap_metatable(lua_State *L)
{
    static const luaL_Reg mmap_methods[] = {
        {"len",   lua_mmap_len},
        {"close", lua_mmap_close},
        {NULL, NULL}
    };

    luaL_newmetatable(L, HL_MMAP_MT);

    /* __index = methods table */
    hl_lua_newlib(L, mmap_methods);
    lua_setfield(L, -2, "__index");

    /* __gc for automatic cleanup */
    lua_pushcfunction(L, lua_mmap_gc);
    lua_setfield(L, -2, "__gc");

    /* __close for Lua 5.4 to-be-closed variables */
    hl_lua_pushcfunction(L, lua_mmap_close);
    lua_setfield(L, -2, "__close");

    /* __tostring */
    lua_pushcfunction(L, lua_mmap_tostring);
    lua_setfield(L, -2, "__tostring");

    /* __len */
    lua_pushcfunction(L, lua_mmap_len);
    lua_setfield(L, -2, "__len");

    /* App code gets no handle on it (it could take __gc) (audit 17). */
    lua_pushliteral(L, "locked");
    lua_setfield(L, -2, "__metatable");

    lua_pop(L, 1); /* pop metatable */
}

static const luaL_Reg fs_funcs[] = {
    {"read",  lua_fs_read},
    {"write", lua_fs_write},
    {"stat",  lua_fs_stat},
    {"list",  lua_fs_list},
    {"mmap",  lua_fs_mmap},
    {NULL, NULL}
};

int luaopen_hull_fs(lua_State *L)
{
    lua_register_mmap_metatable(L);
    lua_register_fs_list_guard(L);
    hl_lua_newlib(L, fs_funcs);
    return 1;
}

/* ════════════════════════════════════════════════════════════════════
 * Custom require() - module loader with embedded + filesystem fallback
 *
 * Replaces Lua's package.require with a minimal custom version.
 * Search order:
 *   1. Cache (registry "__hull_loaded")
 *   2. Embedded modules (registry "__hull_modules")
 *   3. Filesystem (dev mode - relative requires from app_dir)
 *   4. Error
 *
 * Module namespaces:
 *   hull.*   - Hull stdlib wrappers (e.g. require('hull.json'))
 *   vendor.* - Vendored third-party libs (e.g. require('vendor.json'))
 *   ./path   - Relative to requiring module (filesystem or embedded app)
 *   ../path  - Relative to requiring module (parent traversal)
 * ════════════════════════════════════════════════════════════════════ */

/* ── Path normalization helper ────────────────────────────────────── */

/* normalize_path moved to src/hull/path_normalize.c so the JS module
 * loader can share the same implementation - see the path_normalize.h
 * header for the contract. Local alias kept for call-site readability. */
#define normalize_path(p)  hl_path_normalize(p)

/* ── Resolve relative module path ─────────────────────────────────── */

/*
 * Resolve a relative require path (starting with ./ or ../) against
 * the caller's module path and app_dir.
 *
 * Returns 0 on success with `out` filled with the filesystem path.
 * Returns -1 on error (path too long, escapes app_dir, etc.).
 */
static int resolve_module_path(lua_State *L, const char *name,
                               const char *app_dir,
                               char *out, size_t out_size)
{
    /* Get the caller's module path from registry */
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_current_module");
    const char *caller = lua_tostring(L, -1);

    char caller_dir[HL_MODULE_PATH_MAX];
    if (caller) {
        /* Extract directory from caller path */
        const char *last_slash = strrchr(caller, '/');
        if (last_slash) {
            size_t dir_len = (size_t)(last_slash - caller);
            if (dir_len >= sizeof(caller_dir)) {
                lua_pop(L, 1);
                return -1;
            }
            memcpy(caller_dir, caller, dir_len);
            caller_dir[dir_len] = '\0';
        } else {
            /* No slash - caller is in the root */
            caller_dir[0] = '.';
            caller_dir[1] = '\0';
        }
    } else {
        /* No caller context - use app_dir as base */
        if (strlen(app_dir) >= sizeof(caller_dir)) {
            lua_pop(L, 1);
            return -1;
        }
        strncpy(caller_dir, app_dir, sizeof(caller_dir) - 1);
        caller_dir[sizeof(caller_dir) - 1] = '\0';
    }
    lua_pop(L, 1); /* pop __hull_current_module */

    /* Build joined path: caller_dir / name [.lua] */
    const char *ext = "";
    size_t name_len = strlen(name);
    int has_lua = (name_len >= 4 && strcmp(name + name_len - 4, ".lua") == 0);
    int has_json = (name_len >= 5 && strcmp(name + name_len - 5, ".json") == 0);
    if (!has_lua && !has_json)
        ext = ".lua";

    char joined[HL_MODULE_PATH_MAX];
    int n = snprintf(joined, sizeof(joined), "%s/%s%s",
                     caller_dir, name, ext);
    if (n < 0 || (size_t)n >= sizeof(joined))
        return -1;

    /* Normalize (collapse . and .. segments) */
    if (normalize_path(joined) != 0)
        return -1;

    /* Security: verify the resolved path starts with app_dir.
     * Build canonical: app_dir prefix must match. */
    size_t app_dir_len = strlen(app_dir);
    /* Strip trailing slash from app_dir for comparison */
    while (app_dir_len > 0 && app_dir[app_dir_len - 1] == '/')
        app_dir_len--;

    /* For "." app_dir, any path without leading .. is valid
     * (normalize_path already rejects escaping past root) */
    if (!(app_dir_len == 1 && app_dir[0] == '.')) {
        if (strncmp(joined, app_dir, app_dir_len) != 0 ||
            (joined[app_dir_len] != '/' && joined[app_dir_len] != '\0'))
            return -1; /* escapes above app_dir */
    }

    if (strlen(joined) >= out_size)
        return -1;
    memcpy(out, joined, strlen(joined) + 1);

    return 0;
}

/*
 * Resolve a RELATIVE require ("./x", "../x") to its canonical embedded-VFS key:
 * the name joined to the requiring module's directory (__hull_current_module)
 * with `.`/`..` collapsed, no extension - e.g. "./../models/user" required from
 * "./routes/users" resolves to "./models/user". This is the SAME normalization
 * the filesystem fallback (resolve_module_path) applies, so a nested relative
 * require resolves in a BUILT binary (modules embedded in __hull_modules under
 * their canonical keys) exactly as it does in dev (modules on disk). Without it
 * the VFS lookup used the literal name and missed on any require needing `..`
 * collapse, so a built modular app failed at runtime with "module not found".
 * A non-relative name is copied through unchanged. Returns 0 on success (out
 * set), -1 on error (too long, or `..` escaping the app root - fail closed).
 */
static int resolve_module_key(lua_State *L, const char *name,
                              char *out, size_t out_size)
{
    if (name[0] != '.') {
        if (strlen(name) >= out_size) return -1;
        memcpy(out, name, strlen(name) + 1);
        return 0;
    }

    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_current_module");
    const char *caller = lua_tostring(L, -1);
    char caller_dir[HL_MODULE_PATH_MAX];
    if (caller) {
        const char *last_slash = strrchr(caller, '/');
        if (last_slash) {
            size_t dir_len = (size_t)(last_slash - caller);
            if (dir_len >= sizeof(caller_dir)) { lua_pop(L, 1); return -1; }
            memcpy(caller_dir, caller, dir_len);
            caller_dir[dir_len] = '\0';
        } else {
            caller_dir[0] = '.'; caller_dir[1] = '\0';
        }
    } else {
        caller_dir[0] = '.'; caller_dir[1] = '\0';
    }
    lua_pop(L, 1); /* pop __hull_current_module */

    char joined[HL_MODULE_PATH_MAX];
    int n = snprintf(joined, sizeof(joined), "%s/%s", caller_dir, name);
    if (n < 0 || (size_t)n >= sizeof(joined)) return -1;
    if (normalize_path(joined) != 0) return -1; /* escapes root -> fail closed */
    /* Embedded module keys are app-root-relative with a leading "./"
     * (e.g. "./routes/users"); normalize_path drops the "." segments, so re-add
     * the prefix to match the __hull_modules keys exactly. */
    int m = snprintf(out, out_size, "./%s", joined);
    if (m < 0 || (size_t)m >= out_size) return -1;
    return 0;
}

/* ── Execute and cache a loaded module chunk ──────────────────────── */

/*
 * Execute a loaded chunk, save/restore __hull_current_module context,
 * cache the result, and leave the module value on the stack.
 * `module_path` is the canonical path used for context and cache key.
 * Returns 1 (number of Lua return values) on success.
 * On error, calls lua_error (does not return).
 */
/* `cache_key` is where the result is cached (NULL = module_path). */
static int execute_and_cache_module_as(lua_State *L, const char *module_path,
                                       const char *cache_key)
{
    /* Save current module context */
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_current_module");
    /* Stack: ... chunk, saved_module */

    /* Set new module context */
    lua_pushstring(L, module_path);
    lua_setfield(L, LUA_REGISTRYINDEX, "__hull_current_module");

    /* Execute chunk (it's below saved_module on the stack) */
    lua_pushvalue(L, -2); /* copy chunk to top */
    if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
        /* Restore context before propagating error */
        lua_pushvalue(L, -2); /* push saved_module (now at -3) */
        lua_setfield(L, LUA_REGISTRYINDEX, "__hull_current_module");
        lua_remove(L, -2); /* remove saved_module */
        lua_remove(L, -2); /* remove original chunk */
        return lua_error(L);
    }
    /* Stack: ... chunk, saved_module, result */

    /* Restore previous module context */
    lua_pushvalue(L, -2); /* push saved_module */
    lua_setfield(L, LUA_REGISTRYINDEX, "__hull_current_module");
    lua_remove(L, -2); /* remove saved_module */
    /* Stack: ... chunk, result */

    /* If chunk returned nil, store true as sentinel */
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_pushboolean(L, 1);
    }

    /* Cache the result in __hull_loaded */
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_loaded");
    lua_pushvalue(L, -2);  /* push module result */
    lua_setfield(L, -2, cache_key ? cache_key : module_path);
    lua_pop(L, 1); /* pop __hull_loaded */

    /* Remove original chunk, leaving just the result */
    lua_remove(L, -2);
    return 1;
}

static int execute_and_cache_module(lua_State *L, const char *module_path)
{
    return execute_and_cache_module_as(L, module_path, NULL);
}

/* The __hull_loaded key for a module read from the filesystem: its path
 * with a "file:" prefix. Unprefixed, an app run from its own directory
 * resolved require("./hull.json") to "hull.json" - the key the runtime
 * preloads the stdlib json module under - so the cache handed back that
 * module and the declaration gate never ran. */
static const char *fs_cache_key(char *buf, size_t cap, const char *path)
{
    int n = snprintf(buf, cap, "file:%s", path);
    return (n > 0 && (size_t)n < cap) ? buf : NULL;
}

/* ── Main require() implementation ────────────────────────────────── */

/* 1 in the tool VM (HL_LUA_TOOL_VM_KEY, set by hl_lua_init). */
static int is_tool_vm(lua_State *L)
{
    lua_getfield(L, LUA_REGISTRYINDEX, HL_LUA_TOOL_VM_KEY);
    int tool = lua_toboolean(L, -1);
    lua_pop(L, 1);
    return tool;
}

/* 1 when the Lua function calling require() is stdlib code. */
static int require_caller_is_stdlib(lua_State *L)
{
    lua_Debug ar;
    return lua_getstack(L, 1, &ar) &&
           lua_getinfo(L, "S", &ar) &&
           hl_lua_source_is_stdlib(ar.source);
}

/* 1 when stdlib code called `require` by that name: `require("hull._x")` in a
 * hull.* chunk. A stdlib frame alone is not enough. A stdlib helper that calls
 * a function the app handed it (retry.run's retry_on, hull.map's fn) would
 * lend that function its identity, so an app could pass `require` itself, with
 * the internal name as the value, and have the helper load it. Naming the
 * call shuts that out, as the _hull_* guard does for conn.exec. A tail call
 * keeps the caller's frame in Lua 5.4, so `return require(...)` still names
 * it; pcall(require, ...) does not, which is why the stdlib calls it inside a
 * function of its own there. */
static int require_named_by_stdlib(lua_State *L)
{
    lua_Debug self;
    if (lua_getstack(L, 0, &self) == 0 || lua_getinfo(L, "n", &self) == 0)
        return 0;
    if (!self.name || strcmp(self.name, "require") != 0 || !self.namewhat ||
        (strcmp(self.namewhat, "global") != 0 &&
         strcmp(self.namewhat, "local") != 0 &&
         strcmp(self.namewhat, "upvalue") != 0))
        return 0;
    return require_caller_is_stdlib(L);
}

/* 1 when an untrusted require is the app's own import: anything but stdlib
 * code calling `require` by name. That includes a require with NO Lua frame
 * above it - `coroutine.wrap(require)("hull.db")`, require as a coroutine's
 * body - which was taken for the runtime's own preload and neither tracked
 * nor refused, so an app loaded any first-party module with an empty
 * modules list (audit 33). pcall / xpcall / table.sort / string.gsub put a C
 * frame there and a metamethod the frame that triggered it, neither of them
 * stdlib; and a stdlib helper calling a function the app handed it (hull.map's
 * fn, retry's retry_on) does not name `require`. The runtime's own requires
 * go through hl_lua_require_trusted, which skips this. */
static int require_is_app_import(lua_State *L)
{
    return !require_named_by_stdlib(L);
}

/* 1 when @p name is a first-party module the app has not declared and the
 * caller is app code, i.e. a cache hit the declaration gate would refuse. */
static int cached_but_undeclared(lua_State *L, HlLua *lua, const char *name)
{
    if (!lua || !lua->base.module_set)
        return 0;
    const HlModuleSpec *spec = hl_module_registry_find_runtime(name, '.');
    if (!spec || hl_module_set_contains_spec(lua->base.module_set, spec))
        return 0;
    return require_is_app_import(L);
}

/* trusted: the runtime's own C code asking for a module it uses (hull.map
 * loading hull._async). Its caller frame is a C function, which the caller
 * checks below rightly treat as app code, so it skips them. Script never
 * reaches this entry: the `require` global is the untrusted one. */
static int require_impl(lua_State *L, int trusted)
{
    const char *name = luaL_checkstring(L, 1);
    HlLua *lua = get_hl_lua(L);

    /* 0. A segment starting with '_' (hull._template, hull.kv._native,
     * hull.db._internal_conn, ...) is the stdlib's own plumbing: it bypasses
     * the declaration gate, hull._template compiles strings into code, and
     * hull.db._internal_conn is the connection to databases.internal. Only
     * stdlib code may require one - from the first line of the app on, not
     * only once the module set is wired: these names are not in the
     * registry, so the import tracker never sees a top-level require of one,
     * and an app took them that way before the gate existed. */
    if (!trusted && lua && strncmp(name, "hull.", 5) == 0 &&
        strstr(name, "._") && !require_named_by_stdlib(L))
        return luaL_error(L, "module '%s' is internal to the Hull stdlib", name);

    /* 0b. Names outside the registry that the stdlib ships anyway. vendor.*
     * (the json encoder the runtime uses internally) is stdlib-only; and a
     * hull.* sub-module (hull.ssh.transport, ...) is gated by the nearest
     * registered parent it belongs to (hull/ssh). Both fell through the gate,
     * which only knows registry names: the 16 hull.ssh.* modules loaded with
     * no hull/ssh declaration, and require("vendor.json") handed app code the
     * shared encoder with no manifest trace at all. */
    if (!trusted && lua && !require_named_by_stdlib(L)) {
        if (strncmp(name, "vendor.", 7) == 0)
            return luaL_error(L, "module '%s' is internal to the Hull stdlib", name);
        if (strncmp(name, "hull.", 5) == 0 &&
            !hl_module_registry_find_runtime(name, '.')) {
            char parent[256];
            size_t nl = strlen(name);
            const HlModuleSpec *pspec = NULL;
            if (nl < sizeof parent) {
                memcpy(parent, name, nl + 1);
                char *dot;
                while (!pspec && (dot = strrchr(parent, '.')) != NULL &&
                       dot > parent + 4) {
                    *dot = '\0';
                    pspec = hl_module_registry_find_runtime(parent, '.');
                }
            }
            /* Neither a registry module nor part of one: nothing an app may
             * load. Open, this let app code reach any stdlib chunk the
             * registry does not list - the CLI plugins among them, whose
             * stdlib identity lent itself to app input. The tool VM, which
             * runs only Hull's own CLI code (app manifests are extracted in a
             * VM of their own), loads its plugins by these names. */
            if (!pspec) {
                if (!is_tool_vm(L))
                    return luaL_error(L,
                        "module '%s' is not a Hull module an app can require "
                        "(see `hull modules available`)", name);
            } else if (lua->base.module_set) {
                if (!hl_module_set_contains_spec(lua->base.module_set, pspec))
                    return luaL_error(L,
                        "module '%s' is part of '%s', which is not declared "
                        "in app.manifest (add \"%s@%d\" to modules)",
                        name, pspec->name, pspec->name, pspec->api_major);
            } else {
                hl_import_tracker_record(&lua->base, pspec->name);
            }
        }
    }

    /* 1. Check cache (registry "__hull_loaded"). A cached first-party module
     * is NOT returned to app code that has not declared it: the runtime
     * preloads hull.json for itself, and a stdlib module may have loaded
     * another as a dependency, so "cached" does not mean "admitted". Such a
     * require falls through to the gate below, which refuses it. Stdlib
     * callers keep the cache: their dependencies are admitted with them. */
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_loaded");
    lua_getfield(L, -1, name);
    if (!lua_isnil(L, -1) && (trusted || !cached_but_undeclared(L, lua, name))) {
        /* Before the manifest is wired, a hit is still an import the app
         * made: record it, as the miss path does. hull.json is always
         * cached (the runtime preloads it), so a top-of-file
         * require("hull.json") was never checked against the manifest. */
        if (!trusted && lua && !lua->base.module_set) {
            const HlModuleSpec *spec = hl_module_registry_find_runtime(name, '.');
            if (spec && require_is_app_import(L))
                hl_import_tracker_record(&lua->base, spec->name);
        }
        lua_remove(L, -2); /* remove __hull_loaded table */
        return 1;          /* return cached module */
    }
    lua_pop(L, 2); /* pop cached value (or nil) + __hull_loaded */

    /* 2. Capability-aware gate. If the runtime has a resolved module
     * set wired AND the requested name maps to a known first-party
     * module that is not admitted, refuse here with a clear message
     * rather than letting the lookup fall through to "module not
     * found". Names that aren't in the registry (user code, app
     * helpers) fall through unchanged.
     *
     * If module_set isn't wired yet (top-of-file require running
     * before app.manifest()), record the canonical name in the
     * runtime's import tracker. serve.c will validate the tracker
     * against the resolved set after manifest extraction so silent
     * bypass of undeclared imports can't slip through. */
    if (lua) {
        const HlModuleSpec *spec =
            hl_module_registry_find_runtime(name, '.');
        if (spec) {
            if (lua->base.module_set) {
                if (!hl_module_set_contains_spec(lua->base.module_set, spec)) {
                    /* Optional module the build lacks ("hull/gpu@1?"): return
                     * nil so the app can fall back, instead of erroring. */
                    if (hl_module_set_optional_absent_spec(lua->base.module_set,
                                                           spec)) {
                        lua_pushnil(L);
                        return 1;
                    }
                    char deps_buf[128];
                    hl_module_registry_format_deps(spec, deps_buf, sizeof(deps_buf));
                    char deps_part[160] = {0};
                    if (deps_buf[0])
                        snprintf(deps_part, sizeof(deps_part),
                                 " (also needs: %s)", deps_buf);

                    return luaL_error(L,
                        "module '%s' is not declared in app.manifest. "
                        "Add \"%s@%d\" to the modules array%s. "
                        "See `hull modules available` for the full list.",
                        name, spec->name, (int)spec->api_major, deps_part);
                }
            } else if (!trusted && require_is_app_import(L)) {
                /* Track every import but two: the runtime's own (trusted:
                 * the hull.json preload, hull.map loading hull._async), and
                 * stdlib modules requiring their dependencies by name
                 * (middleware/session -> hull.crypto), which auto-admit
                 * covers. A require with no Lua caller frame at all is the
                 * app's (coroutine.wrap(require)): it used to be taken for
                 * the preload and skipped (audit 33). */
                hl_import_tracker_record(&lua->base, spec->name);
            }
        }
    }

    /* 3. Native modules: check Lua's standard loaded table.
     *
     * Each hull.X C module is registered at runtime init via
     * luaL_requiref, which populates LUA_LOADED_TABLE
     * (registry["_LOADED"][name]). The Hull-custom require() doesn't
     * normally consult that table, but for native modules it is the
     * right answer - they are not in __hull_modules (which only holds
     * VFS-embedded .lua files). The `package` global itself is
     * sandboxed out, but the registry table still backs it. */
    lua_getfield(L, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);
    if (lua_istable(L, -1)) {
        lua_getfield(L, -1, name);
        if (!lua_isnil(L, -1)) {
            /* Stack: loaded, module - cache in __hull_loaded too. */
            lua_getfield(L, LUA_REGISTRYINDEX, "__hull_loaded");
            lua_pushvalue(L, -2);
            lua_setfield(L, -2, name);
            lua_pop(L, 1);            /* pop __hull_loaded */
            lua_remove(L, -2);         /* remove loaded */
            return 1;                  /* module on top */
        }
        lua_pop(L, 1); /* pop nil */
    }
    lua_pop(L, 1); /* pop _LOADED */

    /* 4. Look up in embedded modules table (registry "__hull_modules").
     *
     * Embedded modules are keyed by their canonical app-root-relative path. A
     * relative require must be resolved against the requiring module FIRST (the
     * same normalization the filesystem fallback applies) so a nested
     * `require("./../models/user")` from "./routes/users" looks up the
     * canonical "./models/user" key, not the literal string. `mkey` holds the
     * resolved key for a relative name (falls back to the literal on error, so
     * a `..`-escaping name simply misses and fails closed). */
    char mkey[HL_MODULE_PATH_MAX];
    const char *vkey = name;
    if (name[0] == '.' && resolve_module_key(L, name, mkey, sizeof(mkey)) == 0)
        vkey = mkey;

    /* Canonical-key cache: the module may already be loaded under its canonical
     * key from a DIFFERENT literal require string (the top-of-function cache is
     * keyed by the literal name). Check here so a repeated relative require
     * returns the SAME instance and does not re-execute - matching normal
     * runtime loading and keeping require cycles well-behaved. */
    if (vkey != name) {
        lua_getfield(L, LUA_REGISTRYINDEX, "__hull_loaded");
        lua_getfield(L, -1, vkey);
        if (!lua_isnil(L, -1)) {
            /* also cache under the literal name for a faster next hit */
            lua_getfield(L, LUA_REGISTRYINDEX, "__hull_loaded");
            lua_pushvalue(L, -2);
            lua_setfield(L, -2, name);
            lua_pop(L, 1);            /* pop __hull_loaded (2nd) */
            lua_remove(L, -2);         /* remove __hull_loaded (1st) */
            return 1;                  /* cached module on top */
        }
        lua_pop(L, 2); /* pop nil + __hull_loaded */
    }

    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_modules");
    lua_getfield(L, -1, vkey);
    if (!lua_isnil(L, -1)) {
        lua_remove(L, -2); /* remove __hull_modules table */

        /* JSON embedded module → decode raw string with the runtime's
         * cached json.decode. Uses the __hull_json_internal stash so
         * the decode works even when the app doesn't declare
         * hull/json@1 (the user wrote `require("./locales/en.json")`,
         * which is data loading, not stdlib use). */
        size_t nlen = strlen(vkey);
        if (vkey[0] == '.' && vkey[1] == '/' &&
            nlen >= 5 && strcmp(vkey + nlen - 5, ".json") == 0) {
            lua_getfield(L, LUA_REGISTRYINDEX, "__hull_json_internal");
            lua_getfield(L, -1, "decode");
            lua_remove(L, -2); /* remove json table */
            lua_pushvalue(L, -2); /* push the JSON string */
            lua_remove(L, -3); /* remove original string */
            if (lua_pcall(L, 1, 1, 0) != LUA_OK)
                return lua_error(L);

            /* Cache in __hull_loaded under BOTH the canonical key and the
             * literal require string, so a later identical require hits the
             * top-of-function cache (which is keyed by the literal name). */
            lua_getfield(L, LUA_REGISTRYINDEX, "__hull_loaded");
            lua_pushvalue(L, -2);
            lua_setfield(L, -2, vkey);
            if (vkey != name) {
                lua_pushvalue(L, -2);
                lua_setfield(L, -2, name);
            }
            lua_pop(L, 1); /* pop __hull_loaded */
            return 1;
        }

        /* Execute under the CANONICAL key so this module's own relative
         * requires resolve against its true app-root-relative path. */
        return execute_and_cache_module(L, vkey);
    }
    lua_pop(L, 2); /* pop nil + __hull_modules */

    /* 5. Filesystem fallback (dev mode - relative requires). Development
     * only: a built binary runs the modules it was built with, not one
     * planted beside it in its working directory (audit 17). */
    if (lua && lua->app_dir && !hl_vfs_embedded(lua->base.app_vfs) &&
        (name[0] == '.' || strchr(name, '/') != NULL)) {

        char path[HL_MODULE_PATH_MAX];
        if (resolve_module_path(L, name, lua->app_dir,
                                path, sizeof(path)) == 0) {

            /* Check cache by resolved canonical path */
            char ckeybuf[HL_MODULE_PATH_MAX + 8];
            const char *ckey = fs_cache_key(ckeybuf, sizeof ckeybuf, path);
            if (!ckey) return luaL_error(L, "module path too long: %s", path);
            lua_getfield(L, LUA_REGISTRYINDEX, "__hull_loaded");
            lua_getfield(L, -1, ckey);
            if (!lua_isnil(L, -1)) {
                lua_remove(L, -2); /* remove __hull_loaded */
                return 1;
            }
            lua_pop(L, 2); /* pop nil + __hull_loaded */

            /* Read the module through the descriptor-relative virtual-root
             * resolver instead of reopening a reconstructed host path (which
             * would follow a module symlink out of the app root, and reintroduce
             * a resolve->check->open TOCTOU). Open the app root as a directory
             * fd and resolve the app-relative module path beneath it with
             * contained-follow semantics: an in-root symlink is followed, a
             * symlink whose target is absolute or escapes the root is clamped to
             * the root (re-rooted), so it can never read a host object outside
             * the app. `path` is the app root + the normalized (no-"..")
             * relative module path; derive that relative tail. */
            const char *root_dir = lua->app_dir;
            const char *relpath = path;
            if (!(root_dir[0] == '.' && root_dir[1] == '\0')) {
                size_t adl = strlen(root_dir);
                while (adl > 0 && root_dir[adl - 1] == '/') adl--;
                relpath = path + adl;
                while (*relpath == '/') relpath++;
            }
            /* A pipeline generation entry shadows the file: its checked
             * bytes load under the file's name, and the file is not read
             * (shared/generation.h). */
            const HlEntry *ov = hl_vfs_overlay_find(relpath);
            FILE *f = NULL;
            const char *fserr = NULL;
            int root_fd = ov ? -1 : hl_fs_open_base(root_dir, &fserr);
            if (root_fd >= 0) {
                int mfd = hl_fs_open_at(root_fd, relpath, HL_FS_OPEN_READ,
                                        0, &fserr);
                close(root_fd);
                if (mfd >= 0) {
                    f = fdopen(mfd, "rb");
                    if (!f) close(mfd);
                }
            }
            if (ov || f) {
                /* Save arena position - buffer is only needed until
                 * luaL_loadbuffer copies it into Lua bytecode. */
                size_t arena_saved = lua->scratch->used;
                const char *buf;
                size_t nread;
                if (ov) {
                    buf = (const char *)ov->data;
                    nread = ov->len;
                } else {
                    if (fseek(f, 0, SEEK_END) != 0) {
                        fclose(f);
                        return luaL_error(L, "seek failed: %s", path);
                    }
                    long size = ftell(f);
                    if (size < 0 || size > HL_MODULE_MAX_SIZE) {
                        fclose(f);
                        return luaL_error(L, "module too large: %s", path);
                    }
                    if (fseek(f, 0, SEEK_SET) != 0) {
                        fclose(f);
                        return luaL_error(L, "seek failed: %s", path);
                    }

                    char *dbuf = sh_arena_alloc(lua->scratch, (size_t)size);
                    if (!dbuf) {
                        fclose(f);
                        return luaL_error(L, "out of memory loading: %s", path);
                    }

                    nread = fread(dbuf, 1, (size_t)size, f);
                    int read_err = ferror(f);
                    fclose(f);

                    if (read_err || nread != (size_t)size) {
                        lua->scratch->used = arena_saved;
                        return luaL_error(L, "read error: %s", path);
                    }

                    /* Under --verify-sig only a signed module, with the bytes
                     * that were signed, may load (a planted ./plugin.lua that
                     * signed code requires under pcall, or one swapped after
                     * the startup check). */
                    if (hl_vfs_disk_gate_check(relpath, dbuf, nread) != 0) {
                        lua->scratch->used = arena_saved;
                        return luaL_error(L, "module %s is not a signed file "
                                          "(--verify-sig)", relpath);
                    }
                    buf = dbuf;
                }

                /* JSON file → decode with the runtime's cached
                 * json.decode (registry stash, no manifest gate). */
                size_t path_len = strlen(path);
                if (path_len >= 5 &&
                    strcmp(path + path_len - 5, ".json") == 0) {
                    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_json_internal");
                    lua_getfield(L, -1, "decode");
                    lua_remove(L, -2); /* remove json table */
                    /* Protected (audit 26): a LUA_ERRMEM longjmp out of
                     * a plain push left the arena advanced. */
                    int pushed = hl_lua_pushlstring_safe(L, buf, nread);
                    lua->scratch->used = arena_saved;
                    if (pushed != 0)
                        return luaL_error(L, "out of memory loading: %s", path);
                    if (lua_pcall(L, 1, 1, 0) != LUA_OK)
                        return lua_error(L);

                    /* Cache in __hull_loaded */
                    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_loaded");
                    lua_pushvalue(L, -2);
                    lua_setfield(L, -2, ckey);
                    lua_pop(L, 1); /* pop __hull_loaded */
                    return 1;
                }

                /* Compile the chunk - copies data into Lua bytecode.
                 * The leading "@" marks the chunkname as a FILE name. Lua
                 * then renders errors as "path:line:" and, when the name is
                 * longer than LUA_IDSIZE, luaO_chunkid truncates from the
                 * FRONT ("...tail") so the file name survives. A bare name
                 * is rendered [string "..."] and truncated from the BACK,
                 * which drops the file name on any long path - e.g. under a
                 * macOS $TMPDIR. Falls back to the bare path if it does not
                 * fit, which is only ever the status quo. */
                char chunkbuf[HL_MODULE_PATH_MAX + 1];
                /* Text only: an app file holding bytecode is refused. */
                int load_ok = luaL_loadbufferx(
                    L, buf, nread,
                    hl_lua_app_chunkname(chunkbuf, sizeof chunkbuf, path),
                    "t") == LUA_OK;

                /* Reclaim file buffer - Lua owns the bytecode now */
                lua->scratch->used = arena_saved;

                if (!load_ok)
                    return lua_error(L); /* propagate compile error */

                return execute_and_cache_module_as(L, path, ckey);
            }
        }
    }

    /* Final fall-through. If the user wrote `require("hull.something")`
     * and we got here, it's a real typo (the known-module gate above
     * already short-circuited admitted modules). Probe the registry for
     * a near-match and surface "did you mean?" if anything is close. */
    if (strncmp(name, "hull.", 5) == 0) {
        char short_name[64];
        size_t i = 0;
        const char *src = name + 5;
        while (*src && i + 1 < sizeof(short_name)) {
            short_name[i++] = (*src == '.') ? '/' : *src;
            src++;
        }
        short_name[i] = '\0';
        const HlModuleSpec *guess = hl_module_registry_suggest(short_name);
        if (guess) {
            /* Convert the suggested canonical name back to require()
             * syntax: hull/web/middleware/session → hull.web.middleware.session */
            char hint[128];
            const char *g = guess->name;
            size_t hpos = 0;
            while (*g && hpos + 1 < sizeof(hint)) {
                hint[hpos++] = (*g == '/') ? '.' : *g;
                g++;
            }
            hint[hpos] = '\0';
            return luaL_error(L,
                "module not found: %s - did you mean require(\"%s\")?",
                name, hint);
        }
    }

    return luaL_error(L, "module not found: %s", name);
}

/* The `require` global. A stdlib module (any hull.* name: embedded Lua
 * modules and native ones alike) goes to app code as a read-only view
 * (readonly_view.c, audit 43): the module table is shared with the stdlib,
 * which calls through it at call time - totp's `sealbox.seal(keyring(), ...)`
 * - so an app assigning `sealbox.seal` had totp hand its function the
 * keyring. Stdlib code requiring by name keeps the real table. The caller is
 * judged before the lookup runs app-visible code (a module's top level). */
static int hl_lua_require(lua_State *L)
{
    const char *name = luaL_checkstring(L, 1);
    int app_view = strncmp(name, "hull.", 5) == 0 && !require_named_by_stdlib(L);
    int n = require_impl(L, 0);
    if (app_view && n == 1 && lua_type(L, -1) == LUA_TTABLE) {
        hl_lua_push_readonly(L, -1);
        lua_remove(L, -2);
    }
    return n;
}

int hl_lua_require_trusted(lua_State *L) { return require_impl(L, 1); }

/* ── The stdlib's own environment ──────────────────────────────────────
 * The `_hull_*` guard trusts a query whose caller is a stdlib chunk. The
 * stdlib built that SQL with globals the app shares and can replace: with
 * `table.concat` (or string.format, or a method through the string
 * metatable) swapped for its own, an app had a stdlib frame submit SQL it
 * chose - `jobs.events()` read _hull_sessions. Stdlib chunks now run in an
 * environment of their own: copies, taken at startup, of the base functions
 * and the standard libraries, with anything else read through to _G. And
 * string methods resolve through a private copy of the string library,
 * behind a locked string metatable. An app's changes to its globals no
 * longer reach stdlib code. */

static void copy_table_into(lua_State *L, int src, int dst)
{
    src = lua_absindex(L, src);
    dst = lua_absindex(L, dst);
    lua_pushnil(L);
    while (lua_next(L, src)) {
        lua_pushvalue(L, -2);
        lua_insert(L, -2);
        lua_rawset(L, dst);
    }
}

/* Leaves the environment table on the stack. */
static void build_stdlib_env(lua_State *L)
{
    lua_newtable(L);                                   /* env */
    int env = lua_gettop(L);

    /* Base functions (pcall here is the budget's, require is Hull's). */
    lua_pushglobaltable(L);
    lua_pushnil(L);
    while (lua_next(L, -2)) {
        if (lua_type(L, -1) == LUA_TFUNCTION && lua_type(L, -2) == LUA_TSTRING) {
            lua_pushvalue(L, -2);
            lua_insert(L, -2);
            lua_rawset(L, env);
        } else {
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);                                     /* _G */

    /* Libraries: a private copy each. */
    static const char *const libs[] = {
        "table", "math", "utf8", "coroutine", "string", NULL
    };
    for (int i = 0; libs[i]; i++) {
        lua_getglobal(L, libs[i]);
        if (!lua_istable(L, -1)) { lua_pop(L, 1); continue; }
        lua_newtable(L);
        copy_table_into(L, -2, -1);
        lua_setfield(L, env, libs[i]);
        lua_pop(L, 1);
    }

    /* String methods ("x"):rep(...) through the private copy, behind a
     * locked metatable (getmetatable("") returns a string, so the table
     * the methods come from is out of the app's reach). */
    lua_pushliteral(L, "");
    if (lua_getmetatable(L, -1)) {
        lua_getfield(L, env, "string");
        lua_setfield(L, -2, "__index");
        lua_pushliteral(L, "locked");
        lua_setfield(L, -2, "__metatable");
        lua_pop(L, 1);                                 /* metatable */
    }
    lua_pop(L, 1);                                     /* "" */

    /* The real `hull` table (hull.sleep, hull._spawn, hull.async, the task
     * count hull._async keeps in hull._running). App code's `hull` global
     * is a read-only view of it (hl_lua_register_stdlib), and this binding
     * is the stdlib's own: an app replacing `hull.async` / `hull._spawn` had
     * the stdlib's task closures and their arguments handed to its function
     * (audit 43). */
    lua_getglobal(L, "hull");
    lua_setfield(L, env, "hull");

    /* Anything else (app, _G itself) reads and writes through. `app` is the
     * app's own intrinsic: the stdlib registers routes on it, which the app
     * controls anyway. */
    lua_newtable(L);
    lua_pushglobaltable(L);
    lua_setfield(L, -2, "__index");
    lua_pushglobaltable(L);
    lua_setfield(L, -2, "__newindex");
    lua_setmetatable(L, env);
}

/* The name a platform VFS entry is loaded under in this VM, or NULL when the
 * VM does not load it. A colon marks a JS module (hull:foo) or a context doc
 * (context:bar); static/ and templates/ are stdlib-shipped assets the
 * template engine and static server read from the VFS. A "cli/" entry is a
 * CLI plugin (stdlib/cli/lua: hull.build, hull.project.*, ...): only the tool
 * VM loads it, under the name without the prefix. In an app VM it was a
 * stdlib chunk app code could require - and one that requires a module name
 * it is handed (hull.project.registry.load) lent the stdlib's identity to
 * the app, past the internal-module rule. */
static const char *stdlib_entry_module(int tool_vm, const char *name)
{
    if (strchr(name, ':')) return NULL;
    if (strncmp(name, "static/", 7) == 0) return NULL;
    if (strncmp(name, "templates/", 10) == 0) return NULL;
    if (strncmp(name, "cli/", 4) == 0)
        return tool_vm ? name + 4 : NULL;
    return name;
}

int hl_lua_register_stdlib(HlLua *lua)
{
    if (!lua || !lua->L)
        return -1;

    lua_State *L = lua->L;
    int tool_vm = is_tool_vm(L);

    /* Create __hull_loaded cache table */
    lua_newtable(L);
    lua_setfield(L, LUA_REGISTRYINDEX, "__hull_loaded");

    /* hull._readonly (stdlib-only: the leading underscore) for the stdlib
     * functions that return their own module (audit 43). */
    luaL_requiref(L, "hull._readonly", luaopen_hull_readonly, 0);
    lua_pop(L, 1);

    /* Create __hull_modules table and populate with compiled chunks.
     * Iterates the platform VFS entries, skipping the ones this VM does not
     * load (stdlib_entry_module) - adding a new .lua file requires no C
     * changes. */
    lua_newtable(L);

    if (lua->base.platform_vfs) {
        for (size_t i = 0; i < lua->base.platform_vfs->count; i++) {
            const HlEntry *e = &lua->base.platform_vfs->entries[i];
            const char *mod = stdlib_entry_module(tool_vm, e->name);
            if (!mod) continue;
            char chunk[HL_MODULE_PATH_MAX + 1];
            if (hl_lua_load_cached(L, (const char *)e->data, e->len,
                                   hl_lua_chunkname(chunk, sizeof chunk,
                                                    mod)) != LUA_OK) {
                log_error("[hull:c] failed to load stdlib module '%s': %s",
                          mod, lua_tostring(L, -1));
                lua_pop(L, 2); /* pop error + modules table */
                return -1;
            }
            lua_setfield(L, -2, mod);
        }
    }

    /* Load embedded app modules (if any - skip non-Lua entries) */
    if (lua->base.app_vfs) {
        for (size_t i = 0; i < lua->base.app_vfs->count; i++) {
            const HlEntry *e = &lua->base.app_vfs->entries[i];
            size_t nlen = strlen(e->name);
            /* Skip JS modules (.js) and non-module entries (templates/, static/, migrations/) */
            if (nlen >= 3 && strcmp(e->name + nlen - 3, ".js") == 0)
                continue;
            if (e->name[0] != '.')
                continue;  /* module entries start with "./" */
            if (nlen >= 5 && strcmp(e->name + nlen - 5, ".json") == 0) {
                /* JSON data - store as raw string, decoded on first require() */
                lua_pushlstring(L, (const char *)e->data, e->len);
            } else {
                char chunk[HL_MODULE_PATH_MAX + 1];
                if (hl_lua_load_cached(L, (const char *)e->data, e->len,
                                       hl_lua_chunkname(chunk, sizeof chunk,
                                                        e->name)) != LUA_OK) {
                    log_error("[hull:c] failed to load app module '%s': %s",
                              e->name, lua_tostring(L, -1));
                    lua_pop(L, 2); /* pop error + modules table */
                    return -1;
                }
            }
            lua_setfield(L, -2, e->name);
        }
    }

    /* Register require as a global function */
    hl_lua_pushcfunction(L, hl_lua_require);
    lua_setglobal(L, "require");

    /* Give every stdlib chunk the stdlib's own environment (above): a main
     * chunk's first upvalue is its _ENV. */
    if (lua->base.platform_vfs) {
        int mods = lua_gettop(L);
        build_stdlib_env(L);
        int env = lua_gettop(L);
        for (size_t i = 0; i < lua->base.platform_vfs->count; i++) {
            const char *mod = stdlib_entry_module(
                tool_vm, lua->base.platform_vfs->entries[i].name);
            if (!mod) continue;
            if (lua_getfield(L, mods, mod) == LUA_TFUNCTION) {
                lua_pushvalue(L, env);
                if (!lua_setupvalue(L, -2, 1))
                    lua_pop(L, 1);
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1);                                 /* env */

        /* App code's `hull` global: a view of the table the stdlib env
         * holds (build_stdlib_env, audit 43). */
        if (lua_getglobal(L, "hull") == LUA_TTABLE) {
            hl_lua_push_readonly(L, -1);
            lua_setglobal(L, "hull");
        }
        lua_pop(L, 1);
    }

    lua_setfield(L, LUA_REGISTRYINDEX, "__hull_modules");

    /* Pre-load hull.json into the Lua registry under
     * __hull_json_internal for runtime-internal use (request-context
     * JSON decoding, embedded .json file decoding, test harness JSON
     * marshalling). User code must declare "hull/json@1" and call
     * require("hull.json") explicitly - log and json are no longer
     * intrinsic as of v0.1.0 release. The internal stash bypasses
     * the manifest gate because it's not user-callable. */
    if (lua->base.platform_vfs) {
        /* The trusted entry: the untrusted global would track (or, once
         * the module set is wired, refuse) this frameless require. */
        lua_pushcfunction(L, hl_lua_require_trusted);
        lua_pushstring(L, "hull.json");
        if (lua_pcall(L, 1, 1, 0) != LUA_OK) {
            log_error("[hull:c] failed to pre-load json: %s",
                      lua_tostring(L, -1));
            lua_pop(L, 1);
            return -1;
        }
        lua_setfield(L, LUA_REGISTRYINDEX, "__hull_json_internal");
    }

    return 0;
}
