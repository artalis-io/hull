/*
 * manifest_lua.c - Extract HlManifest from Lua registry __hull_manifest
 *
 * Split from manifest.c as part of architectural roadmap item G.
 * Compiles to an empty translation unit when HL_ENABLE_LUA is not set.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/manifest.h"
#include "hull/cap/exec_child.h"         /* the child manifest's rules */
#include "hull/shared/state_dir.h"   /* hl_state_dir_name_valid */
#include "hull/utils/alloc.h"
#include "manifest_internal.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HL_ENABLE_LUA

#include "lua.h"
#include "lauxlib.h"

/* A manifest string, or NULL when it holds a NUL byte: copied with
 * strdup, "api.example.com\0.x" became "api.example.com" - a grant that is
 * not the one `hull verify` / `hull inspect` show. Treated as absent. */
static const char *mstr(lua_State *L, int idx)
{
    size_t n = 0;
    const char *s = lua_tolstring(L, idx, &n);
    return (s && strlen(s) == n) ? s : NULL;
}

/* Read a string array from a Lua table field into a C array.
 * Strings are copied via hl_manifest_strdup; *count (the field's count in the
 * manifest, set to 0 first) is raised as each copy is stored, capped at max.
 * Counted as it goes because the copy can raise part-way: lua_tolstring of a
 * number element allocates (LUA_ERRMEM), and the callers that run the
 * extraction under lua_pcall free what the manifest records. A count returned
 * at the end was never written, so every string copied before the raise
 * leaked (audit 50). A failed copy is skipped, as before. */
static void read_string_array(lua_State *L, int table_idx,
                              const char *field,
                              const char **out, int *count, int max,
                              HlAllocator *alloc)
{
    *count = 0;
    lua_getfield(L, table_idx, field);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return;
    }

    int arr_idx = lua_gettop(L);
    lua_Integer len = luaL_len(L, arr_idx);
    for (lua_Integer i = 1; i <= len && *count < max; i++) {
        lua_rawgeti(L, arr_idx, i);
        if (lua_isstring(L, -1)) {
            const char *copy = hl_manifest_strdup(alloc, mstr(L, -1));
            if (copy)
                out[(*count)++] = copy;
        }
        lua_pop(L, 1);
    }

    lua_pop(L, 1); /* pop array table */
}

/* Read a `ports = { ... }` array into a C int array. Returns how many were
 * accepted (capped at HL_MANIFEST_MAX_NET_PORTS).
 *
 * Ports are read as INTEGERS rather than strings: a port is a number, and
 * accepting "22" would invite "22 " and ":22" behind it. Anything that is not
 * an integer in 1..65535 is SKIPPED rather than clamped, so a typo narrows
 * the grant instead of silently widening it.
 *
 * Shared by ssh.connect and ssh.tunnel - two grants that must read a port
 * list the same way, which is the whole reason this is a function. */
/* A `wasm` limit field of the table at @p idx: an integer of at least 1,
 * capped at @p max, else 0 (absent - the default). */
static lua_Integer lua_wasm_limit(lua_State *L, int idx, const char *name,
                                  lua_Integer max)
{
    lua_getfield(L, idx, name);
    lua_Integer v = lua_isinteger(L, -1) ? lua_tointeger(L, -1) : 0;
    lua_pop(L, 1);
    return v < 1 ? 0 : v > max ? max : v;
}

static int read_port_array(lua_State *L, int table_idx, int *out)
{
    int n = 0;
    lua_getfield(L, table_idx, "ports");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return 0;
    }
    int arr_idx = lua_gettop(L);
    lua_Integer len = luaL_len(L, arr_idx);
    for (lua_Integer i = 1; i <= len && n < HL_MANIFEST_MAX_NET_PORTS; i++) {
        lua_rawgeti(L, arr_idx, i);
        if (lua_isinteger(L, -1)) {
            lua_Integer v = lua_tointeger(L, -1);
            if (v >= 1 && v <= 65535)
                out[n++] = (int)v;
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1); /* pop array table */
    return n;
}

/* ── exec = { name = { path, argv, ... } } (docs/design/exec_broker.md §3) ──
 *
 * Every key is checked against what the section takes, so a typo
 * (`timeout = 5000`) refuses the app instead of leaving a default in force.
 * The builder (cap/exec.h) writes straight into out->exec, so a raise
 * part-way is freed with the manifest; the rules themselves are all in
 * hl_exec_policy_validate. Commands and env pairs are encoded sorted, so
 * the same section gives the same bytes in both runtimes. */

static const char *const EXEC_CMD_KEYS[] = {
    "path", "argv", "timeout_ms", "stdout_max", "stderr_max", "env",
    "concurrency", "host", "manifest", "stdin_max", "sha256", "stream", "idle_ms",
    NULL };
/* The v0.26.0 spellings of host's fields, refused since 0.28.0: pairs of
 * (removed key, replacement), named in the error. */
static const char *const EXEC_CMD_REMOVED[] = {
    "fs", "host", "unix_sockets", "host.unix_sockets", NULL };
static const char *const EXEC_HOST_KEYS[] = { "read", "write", "unix_sockets", NULL };
static const char *const EXEC_SLOT_KEYS[] = {
    "enum", "prefix", "suffix", "chars", "min", "max", "repeat",
    "allow_dash", NULL };
static const char *const EXEC_FS_KEYS[] = { "read", "write", NULL };
static const char *const EXEC_REPEAT_KEYS[] = { "min", "max", NULL };

static int exec_key_in(const char *k, const char *const *list)
{
    for (int i = 0; list[i]; i++)
        if (strcmp(k, list[i]) == 0) return 1;
    return 0;
}

/* A removed key's replacement (@p removed: pairs), or NULL. */
static const char *exec_key_removed(const char *k, const char *const *removed)
{
    for (size_t i = 0; removed && removed[i]; i += 2)
        if (strcmp(k, removed[i]) == 0) return removed[i + 1];
    return NULL;
}

/* Fail on a key of the table at @p t that @p allowed does not name; a key
 * @p removed names (pairs, may be NULL) is refused naming its replacement. */
static int lx_keys_ex(lua_State *L, int t, const char *const *allowed,
                      const char *const *removed, HlExecBuf *b, const char *where)
{
    lua_pushnil(L);
    while (lua_next(L, t)) {
        lua_pop(L, 1);
        const char *rep = lua_type(L, -1) == LUA_TSTRING
            ? exec_key_removed(lua_tostring(L, -1), removed) : NULL;
        if (rep) {
            hl_exec_b_fail(b, "%s.%s: removed in 0.28.0, use %s.%s", where,
                           lua_tostring(L, -1), where, rep);
            lua_pop(L, 1);
            return -1;
        }
        if (lua_type(L, -1) != LUA_TSTRING || !exec_key_in(lua_tostring(L, -1), allowed)) {
            hl_exec_b_fail(b, "%s: unknown key '%s'", where,
                           lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1)
                                                          : "(not a string)");
            lua_pop(L, 1);
            return -1;
        }
    }
    return 0;
}

static int lx_keys(lua_State *L, int t, const char *const *allowed,
                   HlExecBuf *b, const char *where)
{
    return lx_keys_ex(L, t, allowed, NULL, b, where);
}

/* An integer field: -1 absent, -2 negative (refused by validation). */
static int64_t lx_int(lua_State *L, int t, const char *key, HlExecBuf *b,
                      const char *where)
{
    lua_getfield(L, t, key);
    int64_t v = -1;
    if (lua_isinteger(L, -1)) {
        lua_Integer x = lua_tointeger(L, -1);
        v = x < 0 ? -2 : (int64_t)x;
    } else if (!lua_isnil(L, -1)) {
        hl_exec_b_fail(b, "%s: %s must be an integer", where, key);
    }
    lua_pop(L, 1);
    return v;
}

/* A string field pushed on the stack (NULL and nothing pushed when absent). */
static const char *lx_str(lua_State *L, int t, const char *key, size_t *len,
                          HlExecBuf *b, const char *where)
{
    lua_getfield(L, t, key);
    if (lua_type(L, -1) == LUA_TSTRING)
        return lua_tolstring(L, -1, len);
    if (!lua_isnil(L, -1))
        hl_exec_b_fail(b, "%s: %s must be a string", where, key);
    lua_pop(L, 1);
    *len = 0;
    return NULL;
}

static int lx_bool(lua_State *L, int t, const char *key, HlExecBuf *b,
                   const char *where)
{
    lua_getfield(L, t, key);
    int v = 0;
    if (lua_isboolean(L, -1)) v = lua_toboolean(L, -1);
    else if (!lua_isnil(L, -1))
        hl_exec_b_fail(b, "%s: %s must be a boolean", where, key);
    lua_pop(L, 1);
    return v;
}

/* A sequence of strings at field @p key (absent = empty). */
static void lx_str_list(lua_State *L, int t, const char *key, HlExecBuf *b,
                        const char *where)
{
    size_t mark = hl_exec_b_count_begin(b);
    size_t n = 0;
    lua_getfield(L, t, key);
    if (lua_istable(L, -1)) {
        int a = lua_gettop(L);
        lua_Integer len = (lua_Integer)lua_rawlen(L, a);
        for (lua_Integer i = 1; i <= len && !b->failed; i++) {
            lua_rawgeti(L, a, i);
            if (lua_type(L, -1) == LUA_TSTRING) {
                size_t sl;
                const char *sv = lua_tolstring(L, -1, &sl);
                hl_exec_b_str(b, sv, sl);
                n++;
            } else {
                hl_exec_b_fail(b, "%s: %s[%lld] must be a string", where, key,
                               (long long)i);
            }
            lua_pop(L, 1);
        }
    } else if (!lua_isnil(L, -1)) {
        hl_exec_b_fail(b, "%s: %s must be a list of strings", where, key);
    }
    lua_pop(L, 1);
    hl_exec_b_count_end(b, mark, n);
}

static int cmp_cstr(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void lx_slot(lua_State *L, int t, HlExecBuf *b, const char *where)
{
    if (lx_keys(L, t, EXEC_SLOT_KEYS, b, where) != 0) return;
    int64_t min = lx_int(L, t, "min", b, where);
    int64_t max = lx_int(L, t, "max", b, where);
    int dash = lx_bool(L, t, "allow_dash", b, where);
    int repeat = 0;
    int64_t rmin = -1, rmax = -1;
    lua_getfield(L, t, "repeat");
    if (lua_istable(L, -1)) {
        int r = lua_gettop(L);
        char rw[256];
        snprintf(rw, sizeof rw, "%s.repeat", where);
        if (lx_keys(L, r, EXEC_REPEAT_KEYS, b, rw) == 0) {
            repeat = 1;
            rmin = lx_int(L, r, "min", b, rw);
            rmax = lx_int(L, r, "max", b, rw);
        }
    } else if (!lua_isnil(L, -1)) {
        hl_exec_b_fail(b, "%s: repeat must be a table { min = M, max = N }", where);
    }
    lua_pop(L, 1);
    int base = lua_gettop(L);
    size_t pl, sl, cl;
    const char *pre = lx_str(L, t, "prefix", &pl, b, where);
    const char *suf = lx_str(L, t, "suffix", &sl, b, where);
    const char *chars = lx_str(L, t, "chars", &cl, b, where);
    hl_exec_b_slot(b, dash, min, max, repeat, rmin, rmax, pre, pl, suf, sl,
                   chars, cl);
    lua_settop(L, base);
    lx_str_list(L, t, "enum", b, where);
}

/* manifest.fs.<list>: each entry checked as a command's app grant. */
static size_t lx_child_list(lua_State *L, int fs, const char *list, const char *cmd,
                            HlExecBuf *b, int write)
{
    size_t n = 0;
    lua_getfield(L, fs, list);
    if (lua_istable(L, -1)) {
        int a = lua_gettop(L);
        lua_Integer len = (lua_Integer)lua_rawlen(L, a);
        for (lua_Integer i = 1; i <= len && !b->failed; i++) {
            lua_rawgeti(L, a, i);
            size_t sl;
            const char *sv = lua_type(L, -1) == LUA_TSTRING ? lua_tolstring(L, -1, &sl)
                                                           : NULL;
            if (!sv)
                hl_exec_b_fail(b, "exec.%s.manifest.fs.%s[%lld] must be a string",
                               cmd, list, (long long)i);
            else if (hl_exec_child_grant_entry(b, cmd, list, (unsigned)i, sv, sl) == 0 &&
                     write >= 0)
                hl_exec_b_str(b, sv, sl);
            n++;
            lua_pop(L, 1);
        }
    } else if (!lua_isnil(L, -1)) {
        hl_exec_b_fail(b, "exec.%s.manifest.fs.%s must be a list of strings", cmd, list);
    }
    lua_pop(L, 1);
    return n;
}

/* manifest = { fs = { read, write } }: a strict subset of the app manifest,
 * appended after the argv only when it grants something, so a v0.26.0
 * command encodes to the same bytes (§3). */
static void lx_child_manifest(lua_State *L, int t, const char *cmd, HlExecBuf *b)
{
    if (b->failed) return;
    int base = lua_gettop(L);
    lua_getfield(L, t, "manifest");
    int m = lua_gettop(L);
    if (lua_isnil(L, m)) { lua_settop(L, base); return; }
    if (!lua_istable(L, m)) {
        hl_exec_b_fail(b, "exec.%s.manifest must be a table (a subset of the app "
                       "manifest)", cmd);
        lua_settop(L, base);
        return;
    }
    lua_pushnil(L);
    while (lua_next(L, m)) {
        lua_pop(L, 1);
        if (lua_type(L, -1) != LUA_TSTRING) {
            hl_exec_b_fail(b, "exec.%s.manifest: a key is not a string", cmd);
            lua_settop(L, base);
            return;
        }
        if (hl_exec_child_key(b, cmd, lua_tostring(L, -1)) != 0) {
            lua_settop(L, base);
            return;
        }
    }
    lua_getfield(L, m, "fs");
    int fs = lua_gettop(L);
    if (lua_isnil(L, fs)) { lua_settop(L, base); return; }
    if (!lua_istable(L, fs)) {
        hl_exec_b_fail(b, "exec.%s.manifest.fs must be a table { read, write }", cmd);
        lua_settop(L, base);
        return;
    }
    char fw[128];
    snprintf(fw, sizeof fw, "exec.%s.manifest.fs", cmd);
    if (lx_keys(L, fs, EXEC_FS_KEYS, b, fw) != 0) { lua_settop(L, base); return; }
    /* Checked first, written only when there is something to write. */
    size_t nr = lx_child_list(L, fs, "read", cmd, b, -1);
    size_t nw = lx_child_list(L, fs, "write", cmd, b, -1);
    if (!b->failed && nr + nw > 0) {
        hl_exec_b_app_fs(b);
        size_t mark = hl_exec_b_count_begin(b);
        hl_exec_b_count_end(b, mark, lx_child_list(L, fs, "read", cmd, b, 0));
        mark = hl_exec_b_count_begin(b);
        hl_exec_b_count_end(b, mark, lx_child_list(L, fs, "write", cmd, b, 1));
    }
    lua_settop(L, base);
}

static void lx_cmd(lua_State *L, int t, const char *name, HlExecBuf *b)
{
    char where[96];
    snprintf(where, sizeof where, "exec.%s", name);
    if (lx_keys_ex(L, t, EXEC_CMD_KEYS, EXEC_CMD_REMOVED, b, where) != 0) return;
    int base = lua_gettop(L);
    size_t pl;
    const char *path = lx_str(L, t, "path", &pl, b, where);
    if (!path && !b->failed) {
        hl_exec_b_fail(b, "%s: path is required", where);
        return;
    }
    int64_t timeout = lx_int(L, t, "timeout_ms", b, where);
    int64_t so = lx_int(L, t, "stdout_max", b, where);
    int64_t se = lx_int(L, t, "stderr_max", b, where);
    int64_t conc = lx_int(L, t, "concurrency", b, where);
    /* host = { read, write, unix_sockets } */
    int hb = lua_gettop(L);
    lua_getfield(L, t, "host");
    int host = lua_gettop(L);
    if (!lua_isnil(L, host) && !lua_istable(L, host))
        hl_exec_b_fail(b, "%s: host must be a table { read, write, unix_sockets }", where);
    else if (lua_istable(L, host)) {
        char hw[192];
        snprintf(hw, sizeof hw, "%s.host", where);
        (void)lx_keys(L, host, EXEC_HOST_KEYS, b, hw);
    }
    int unix_sockets = lua_istable(L, host) ? lx_bool(L, host, "unix_sockets", b, where)
                                            : 0;
    lua_settop(L, hb);
    int64_t stdin_max = lx_int(L, t, "stdin_max", b, where);
    size_t hl;
    const char *pin = lx_str(L, t, "sha256", &hl, b, where);
    /* stream = true: exec.stream may run it, with its own limits
     * (docs/design/exec_stream.md §3). */
    int stream = lx_bool(L, t, "stream", b, where);
    int64_t idle = lx_int(L, t, "idle_ms", b, where);
    if (stream)
        hl_exec_b_cmd_stream(b, name, strlen(name), path, pl, timeout, so, se, conc,
                             unix_sockets, stdin_max, pin, hl);
    else
        hl_exec_b_cmd(b, name, strlen(name), path, pl, timeout, so, se, conc,
                      unix_sockets, stdin_max, pin, hl);
    if (idle != -1 && idle != 0 && !stream && !b->failed)   /* 0 = none */
        hl_exec_b_fail(b, "%s: idle_ms needs stream = true", where);
    hl_exec_b_stream_idle(b, idle);   /* ends a stream silent for idle_ms */
    lua_settop(L, base);

    /* env = { NAME = "value" }, sorted by name */
    size_t mark = hl_exec_b_count_begin(b);
    size_t n_env = 0;
    lua_getfield(L, t, "env");
    if (lua_istable(L, -1)) {
        int e = lua_gettop(L);
        const char *keys[HL_EXEC_MAX_ENV + 1];
        lua_pushnil(L);
        while (lua_next(L, e)) {
            if (lua_type(L, -2) != LUA_TSTRING || lua_type(L, -1) != LUA_TSTRING) {
                hl_exec_b_fail(b, "%s: env maps names to literal strings", where);
            } else if (n_env > HL_EXEC_MAX_ENV) {
                hl_exec_b_fail(b, "%s: env has more than %d entries", where,
                               HL_EXEC_MAX_ENV);
            } else {
                keys[n_env++] = lua_tostring(L, -2);   /* anchored by the table */
            }
            lua_pop(L, 1);
        }
        if (!b->failed) {
            qsort(keys, n_env, sizeof keys[0], cmp_cstr);
            for (size_t i = 0; i < n_env; i++) {
                size_t kl = 0, vl = 0;
                lua_getfield(L, e, keys[i]);
                const char *v = lua_tolstring(L, -1, &vl);
                const char *k = keys[i];
                kl = strlen(k);
                hl_exec_b_str(b, k, kl);
                hl_exec_b_str(b, v, vl);
                lua_pop(L, 1);
            }
        }
    } else if (!lua_isnil(L, -1)) {
        hl_exec_b_fail(b, "%s: env must be a table", where);
    }
    lua_pop(L, 1);
    hl_exec_b_count_end(b, mark, n_env);

    /* The host grants: absolute paths (host.read / host.write). */
    lua_getfield(L, t, "host");
    int fs = lua_gettop(L);
    if (lua_istable(L, fs)) {
        char fw[192];
        snprintf(fw, sizeof fw, "%s.host", where);
        lx_str_list(L, fs, "read", b, fw);
        lx_str_list(L, fs, "write", b, fw);
    } else {
        hl_exec_b_count_end(b, hl_exec_b_count_begin(b), 0);
        hl_exec_b_count_end(b, hl_exec_b_count_begin(b), 0);
    }
    lua_pop(L, 1);

    /* argv = { "fixed", { slot }, ... } */
    mark = hl_exec_b_count_begin(b);
    size_t n_argv = 0;
    lua_getfield(L, t, "argv");
    if (lua_istable(L, -1)) {
        int a = lua_gettop(L);
        lua_Integer len = (lua_Integer)lua_rawlen(L, a);
        for (lua_Integer i = 1; i <= len && !b->failed; i++) {
            lua_rawgeti(L, a, i);
            char aw[192];
            snprintf(aw, sizeof aw, "%s.argv[%lld]", where, (long long)i);
            if (lua_type(L, -1) == LUA_TSTRING) {
                size_t sl;
                const char *sv = lua_tolstring(L, -1, &sl);
                hl_exec_b_fixed(b, sv, sl);
                n_argv++;
            } else if (lua_istable(L, -1)) {
                lx_slot(L, lua_gettop(L), b, aw);
                n_argv++;
            } else {
                hl_exec_b_fail(b, "%s: an argv entry is a string or a slot table", aw);
            }
            lua_pop(L, 1);
        }
    } else if (!lua_isnil(L, -1)) {
        hl_exec_b_fail(b, "%s: argv must be a list", where);
    }
    lua_pop(L, 1);
    hl_exec_b_count_end(b, mark, n_argv);
    lx_child_manifest(L, t, name, b);
}

static void lx_exec(lua_State *L, int manifest_idx, HlManifest *out,
                    HlAllocator *alloc)
{
    lua_getfield(L, manifest_idx, "exec");
    if (lua_isnil(L, -1)) { lua_pop(L, 1); return; }
    out->exec_declared = 1;
    HlExecBuf *b = &out->exec;
    hl_exec_b_init(b, alloc);
    if (!lua_istable(L, -1)) {
        hl_exec_b_fail(b, "exec must be a table of named commands");
    } else {
        int e = lua_gettop(L);
        const char *names[HL_EXEC_MAX_COMMANDS + 1];
        size_t n = 0;
        lua_pushnil(L);
        while (lua_next(L, e)) {
            if (lua_type(L, -2) != LUA_TSTRING) {
                hl_exec_b_fail(b, "exec: a command name must be a string");
            } else if (!lua_istable(L, -1)) {
                hl_exec_b_fail(b, "exec.%s must be a table", lua_tostring(L, -2));
            } else if (n > HL_EXEC_MAX_COMMANDS) {
                hl_exec_b_fail(b, "exec: more than %d commands", HL_EXEC_MAX_COMMANDS);
            } else {
                names[n++] = lua_tostring(L, -2);   /* anchored by the table */
            }
            lua_pop(L, 1);
        }
        if (!b->failed) {
            qsort(names, n, sizeof names[0], cmp_cstr);
            for (size_t i = 0; i < n && !b->failed; i++) {
                size_t nl = strlen(names[i]);
                if (!hl_exec_name_valid(names[i], nl)) {
                    hl_exec_b_fail(b, "exec: '%s' is not a command name: [a-z0-9] "
                                   "then up to 63 of [a-z0-9-]", names[i]);
                    break;
                }
                lua_getfield(L, e, names[i]);
                lx_cmd(L, lua_gettop(L), names[i], b);
                lua_pop(L, 1);
            }
        }
    }
    lua_pop(L, 1);
    if (hl_exec_b_finish(b) != 0) {
        log_error("[manifest] %s", b->err);
        out->exec_invalid = 1;   /* the entry point refuses to start */
    }
}

int hl_manifest_extract_lua(lua_State *L, HlManifest *out, HlAllocator *alloc)
{
    if (!L || !out)
        return -1;

    memset(out, 0, sizeof(*out));
    out->alloc = alloc;

    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_manifest");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return -1; /* no manifest declared */
    }

    int manifest_idx = lua_gettop(L);
    out->present = 1;

    /* fs = { read = {...}, write = {...} } */
    lua_getfield(L, manifest_idx, "fs");
    if (lua_istable(L, -1)) {
        int fs_idx = lua_gettop(L);
        read_string_array(L, fs_idx, "read", out->fs_read,
                      &out->fs_read_count, HL_MANIFEST_MAX_PATHS, alloc);
        read_string_array(L, fs_idx, "write", out->fs_write,
                      &out->fs_write_count, HL_MANIFEST_MAX_PATHS, alloc);
    }
    lua_pop(L, 1); /* pop fs */

    /* env = {"PORT", "DATABASE_URL", ...} */
    read_string_array(L, manifest_idx, "env", out->env,
                      &out->env_count, HL_MANIFEST_MAX_ENVS, alloc);

    /* secrets = {"DATABASE_URL", ...}: names a "$VAR" may read, not env.get */
    read_string_array(L, manifest_idx, "secrets", out->secrets,
                      &out->secrets_count, HL_MANIFEST_MAX_SECRETS, alloc);

    /* hosts = {"api.stripe.com", ...} */
    read_string_array(L, manifest_idx, "hosts", out->hosts,
                      &out->hosts_count, HL_MANIFEST_MAX_HOSTS, alloc);

    /* csp = "policy-string" or false */
    lua_getfield(L, manifest_idx, "csp");
    if (lua_isstring(L, -1)) {
        /* A NUL byte (mstr NULL) is an invalid policy, not "disabled":
         * hl_manifest_csp_is_valid(NULL) means "no policy string". */
        const char *csp_str = mstr(L, -1);
        if (csp_str && hl_manifest_csp_is_valid(csp_str)) {
            out->csp = hl_manifest_strdup(alloc, csp_str);
            out->csp_set = 1;
        }
        /* invalid → csp_set stays 0, falls back to default */
    } else if (lua_isboolean(L, -1) && !lua_toboolean(L, -1)) {
        out->csp = NULL;
        out->csp_set = 1;  /* explicitly disabled */
    }
    lua_pop(L, 1);

    /* cors = { origins = {...}, methods = "...", headers = "...",
     *          credentials = true, max_age = 86400 } */
    lua_getfield(L, manifest_idx, "cors");
    if (lua_istable(L, -1)) {
        int cors_idx = lua_gettop(L);
        out->cors_set = 1;
        read_string_array(L, cors_idx, "origins", out->cors_origins,
                      &out->cors_origin_count, HL_MANIFEST_MAX_CORS_ORIGINS, alloc);
        lua_getfield(L, cors_idx, "methods");
        if (lua_isstring(L, -1))
            out->cors_methods = hl_manifest_strdup(alloc, mstr(L, -1));
        lua_pop(L, 1);

        lua_getfield(L, cors_idx, "headers");
        if (lua_isstring(L, -1))
            out->cors_headers = hl_manifest_strdup(alloc, mstr(L, -1));
        lua_pop(L, 1);

        lua_getfield(L, cors_idx, "credentials");
        if (lua_isboolean(L, -1))
            out->cors_credentials = lua_toboolean(L, -1);
        lua_pop(L, 1);

        lua_getfield(L, cors_idx, "max_age");
        if (lua_isinteger(L, -1))
            out->cors_max_age = (int)lua_tointeger(L, -1);
        lua_pop(L, 1);
    }
    lua_pop(L, 1); /* pop cors */

    /* wasm = { heap = N, stack = N, gas = N, timeout_ms = N, max_input = N,
     *          max_output = N } */
    lua_getfield(L, manifest_idx, "wasm");
    if (lua_istable(L, -1)) {
        int wasm_idx = lua_gettop(L);
        /* As manifest_js.c: an integer of at least 1, capped; anything else
         * (0, a negative - once cast to unsigned and enforced as the
         * maximum) is absent (audit 7 c_core L1). */
        const lua_Integer u32 = (lua_Integer)UINT32_MAX;
        out->wasm_heap       = (uint32_t)lua_wasm_limit(L, wasm_idx, "heap", u32);
        out->wasm_stack      = (uint32_t)lua_wasm_limit(L, wasm_idx, "stack", u32);
        out->wasm_gas        = lua_wasm_limit(L, wasm_idx, "gas", LUA_MAXINTEGER / 2);
        out->wasm_timeout_ms = (uint32_t)lua_wasm_limit(L, wasm_idx, "timeout_ms", u32);
        out->wasm_max_input  = (uint32_t)lua_wasm_limit(L, wasm_idx, "max_input", u32);
        out->wasm_max_output = (uint32_t)lua_wasm_limit(L, wasm_idx, "max_output", u32);
    }
    lua_pop(L, 1); /* pop wasm */

    /* http = { timeout_ms = N }: the app-wide outbound HTTP timeout. As for
     * wasm, an integer of at least 1 (capped); anything else is absent. The
     * bindings clamp it to each path's ceiling (hull/limits/http.h). */
    lua_getfield(L, manifest_idx, "http");
    if (lua_istable(L, -1)) {
        int http_idx = lua_gettop(L);
        out->http_timeout_ms = (uint32_t)lua_wasm_limit(L, http_idx,
                                                        "timeout_ms",
                                                        (lua_Integer)INT32_MAX);
        /* http.unix_sockets: the sockets an http+unix:// URL may dial (#1228).
         * Anything but a list of at most the cap of strings (a number is not
         * taken as a path) marks it invalid: refused at load, not shortened. */
        lua_getfield(L, http_idx, "unix_sockets");
        if (lua_istable(L, -1)) {
            int us = lua_gettop(L);
            lua_Integer n = (lua_Integer)lua_rawlen(L, us);
            if (n > HL_MANIFEST_MAX_HTTP_UNIX) out->http_unix_invalid = 1;
            for (lua_Integer i = 1; !out->http_unix_invalid && i <= n; i++) {
                lua_rawgeti(L, us, i);
                const char *copy = lua_type(L, -1) == LUA_TSTRING
                    ? hl_manifest_strdup(alloc, mstr(L, -1)) : NULL;
                if (copy) out->http_unix_sockets[out->http_unix_socket_count++] = copy;
                else out->http_unix_invalid = 1;
                lua_pop(L, 1);
            }
        } else if (!lua_isnil(L, -1)) {
            out->http_unix_invalid = 1;
        }
        lua_pop(L, 1); /* pop unix_sockets */
    }
    lua_pop(L, 1); /* pop http */

    /* net = { unix_socket = { paths = { ... } } }: the sockets
     * unixSocket.exchange may dial (hull/net/unix-socket). Anything but tables
     * holding a list of at most the cap of strings marks it invalid: refused
     * at load, not shortened. Other net.* keys are not read here. */
    lua_getfield(L, manifest_idx, "net");
    if (lua_istable(L, -1)) {
        lua_getfield(L, -1, "unix_socket");
        if (lua_istable(L, -1)) lua_getfield(L, -1, "paths");
        else if (!lua_isnil(L, -1)) { out->unix_socket_invalid = 1; lua_pushnil(L); }
        else lua_pushnil(L);
        if (lua_istable(L, -1)) {
            int us = lua_gettop(L);
            lua_Integer n = (lua_Integer)lua_rawlen(L, us);
            if (n > HL_MANIFEST_MAX_UNIX_SOCKETS) out->unix_socket_invalid = 1;
            for (lua_Integer i = 1; !out->unix_socket_invalid && i <= n; i++) {
                lua_rawgeti(L, us, i);
                const char *copy = lua_type(L, -1) == LUA_TSTRING
                    ? hl_manifest_strdup(alloc, mstr(L, -1)) : NULL;
                if (copy) out->unix_socket_paths[out->unix_socket_path_count++] = copy;
                else out->unix_socket_invalid = 1;
                lua_pop(L, 1);
            }
        } else if (!lua_isnil(L, -1)) {
            out->unix_socket_invalid = 1;
        }
        lua_pop(L, 2); /* pop paths, unix_socket */
    }
    lua_pop(L, 1); /* pop net */

    /* limits = { vm_thread = true, vm_thread_grace_ms = N,
     *            vm_thread_ceiling_ms = N, request_ms = N, callback_ms = N }:
     * --vm-thread from the manifest, and the app's run deadlines
     * (cap/run_watchdog.h). The numbers as for wasm: an integer of at least
     * 1 (capped to a day); anything else is absent. */
    lua_getfield(L, manifest_idx, "limits");
    if (lua_istable(L, -1)) {
        int lim_idx = lua_gettop(L);
        lua_getfield(L, lim_idx, "vm_thread");
        if (lua_isboolean(L, -1))
            out->vm_thread = lua_toboolean(L, -1);
        lua_pop(L, 1);
        out->vm_thread_grace_ms = (uint32_t)lua_wasm_limit(
            L, lim_idx, "vm_thread_grace_ms", (lua_Integer)86400000);
        out->vm_thread_ceiling_ms = (uint32_t)lua_wasm_limit(
            L, lim_idx, "vm_thread_ceiling_ms", (lua_Integer)86400000);
        out->limits_request_ms = (uint32_t)lua_wasm_limit(
            L, lim_idx, "request_ms", (lua_Integer)86400000);
        out->limits_callback_ms = (uint32_t)lua_wasm_limit(
            L, lim_idx, "callback_ms", (lua_Integer)86400000);
        /* Input ceilings and request concurrency: json_max_depth,
         * json_max_keys, regexp_max_source, normalize_max_input,
         * per_ip_concurrency, per_ip_connections, trusted_proxies = {...},
         * route_concurrency = { [pat] = N } (hull/limits/input.h). Numbers as
         * for wasm; per_ip_concurrency / per_ip_connections also take 0 (cap off). */
        out->limits.json_max_depth = (uint32_t)lua_wasm_limit(L, lim_idx,
            "json_max_depth", (lua_Integer)HL_INPUT_JSON_MAX_DEPTH_CEIL);
        out->limits.json_max_keys = (uint32_t)lua_wasm_limit(L, lim_idx,
            "json_max_keys", (lua_Integer)HL_INPUT_JSON_MAX_KEYS_CEIL);
        out->limits.regexp_max_source = (uint32_t)lua_wasm_limit(L, lim_idx,
            "regexp_max_source", (lua_Integer)HL_INPUT_REGEXP_MAX_SOURCE_CEIL);
        out->limits.normalize_max_input = (uint32_t)lua_wasm_limit(L, lim_idx,
            "normalize_max_input", (lua_Integer)HL_INPUT_NORMALIZE_MAX_INPUT_CEIL);
        lua_getfield(L, lim_idx, "per_ip_concurrency");
        if (lua_isinteger(L, -1) && lua_tointeger(L, -1) >= 0) {
            lua_Integer v = lua_tointeger(L, -1);
            out->limits.per_ip_set = 1;
            out->limits.per_ip = (uint32_t)(v > (lua_Integer)HL_REQ_PER_IP_CEIL
                                            ? (lua_Integer)HL_REQ_PER_IP_CEIL : v);
        }
        lua_pop(L, 1);
        lua_getfield(L, lim_idx, "per_ip_connections");
        if (lua_isinteger(L, -1) && lua_tointeger(L, -1) >= 0) {
            lua_Integer v = lua_tointeger(L, -1);
            out->limits.per_ip_conn_set = 1;
            out->limits.per_ip_conn = (uint32_t)(v > (lua_Integer)HL_REQ_PER_IP_CEIL
                                                 ? (lua_Integer)HL_REQ_PER_IP_CEIL : v);
        }
        lua_pop(L, 1);
        read_string_array(L, lim_idx, "trusted_proxies",
                          out->limits.trusted_proxies,
                          &out->limits.trusted_proxy_count,
                          HL_MANIFEST_MAX_TRUSTED_PROXIES, alloc);
        lua_getfield(L, lim_idx, "route_concurrency");
        if (lua_istable(L, -1)) {
            int rc_idx = lua_gettop(L);
            lua_pushnil(L);
            while (lua_next(L, rc_idx) != 0) {
                if (lua_type(L, -2) == LUA_TSTRING && lua_isinteger(L, -1) &&
                    lua_tointeger(L, -1) >= 1 &&
                    out->limits.route_count < HL_MANIFEST_MAX_ROUTE_LIMITS) {
                    const char *pat = mstr(L, -2);
                    lua_Integer v = lua_tointeger(L, -1);
                    const char *copy = (pat && pat[0] == '/')
                                       ? hl_manifest_strdup(alloc, pat) : NULL;
                    if (copy) {
                        int n = out->limits.route_count++;
                        out->limits.route_patterns[n] = copy;
                        out->limits.route_max[n] = (uint32_t)(
                            v > (lua_Integer)HL_REQ_PER_IP_CEIL
                                ? (lua_Integer)HL_REQ_PER_IP_CEIL : v);
                    }
                }
                lua_pop(L, 1);   /* pop value, keep key for lua_next */
            }
        }
        lua_pop(L, 1); /* pop route_concurrency */
    }
    lua_pop(L, 1); /* pop limits */

    /* gpu = true  OR  gpu = { devices = {0, 1} } */
    lua_getfield(L, manifest_idx, "gpu");
    if (lua_istable(L, -1)) {
        out->gpu = 1;
        /* gpu.dynamic_shaders = true: runtime WGSL source in a built binary
         * (audit convergence §7.3). Only the boolean true opts in. */
        lua_getfield(L, -1, "dynamic_shaders");
        out->gpu_dynamic_shaders = lua_type(L, -1) == LUA_TBOOLEAN &&
                                   lua_toboolean(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, -1, "devices");
        if (lua_istable(L, -1)) {
            int len = (int)luaL_len(L, -1);
            int listed = 0;
            for (int i = 1; i <= len && out->gpu_device_count < HL_GPU_MAX_DEVICES; i++) {
                lua_rawgeti(L, -1, i);
                /* Every entry counts as listed, whatever its type (audit 24:
                 * only integers did, so { "0" } or { 0.5 } listed nothing and
                 * meant every device). */
                if (!lua_isnil(L, -1)) listed++;
                if (lua_isinteger(L, -1)) {
                    /* A device index is 0..HL_GPU_MAX_DEVICES-1: the sandbox
                     * builds /dev/dri/renderD<128 + d> from it, which
                     * overflowed for a huge one (audit 23). */
                    lua_Integer d = lua_tointeger(L, -1);
                    if (d >= 0 && d < HL_GPU_MAX_DEVICES)
                        out->gpu_devices[out->gpu_device_count++] = (int)d;
                    else
                        log_warn("[manifest] gpu.devices[%d] = %lld - expected "
                                 "0..%d, ignored", i, (long long)d,
                                 HL_GPU_MAX_DEVICES - 1);
                } else if (!lua_isnil(L, -1)) {
                    log_warn("[manifest] gpu.devices[%d] is a %s - expected an "
                             "integer 0..%d, ignored", i, luaL_typename(L, -1),
                             HL_GPU_MAX_DEVICES - 1);
                }
                lua_pop(L, 1);
            }
            /* A table with no array part ({ x = 0 }) lists something too. */
            if (len == 0) {
                lua_pushnil(L);
                if (lua_next(L, -2)) {
                    lua_pop(L, 2);
                    listed = 1;
                }
            }
            /* Every listed device ignored: an empty list means "all devices",
             * so fail closed instead of widening to every device. */
            if (listed > 0 && out->gpu_device_count == 0) {
                log_warn("[manifest] gpu.devices lists no valid device - gpu disabled");
                out->gpu = 0;
                out->gpu_devices_invalid = 1;
            }
        } else if (!lua_isnil(L, -1)) {
            /* devices = "0" or 0: a restriction that is not a list must not
             * read as "no restriction" (audit 24). */
            log_warn("[manifest] gpu.devices must be a list of device "
                     "indices - gpu disabled");
            out->gpu = 0;
            out->gpu_devices_invalid = 1;
        }
        lua_pop(L, 1); /* pop devices */
    } else {
        out->gpu = lua_toboolean(L, -1);
    }
    lua_pop(L, 1);

    /* compute = true */
    lua_getfield(L, manifest_idx, "compute");
    out->compute = lua_toboolean(L, -1);
    lua_pop(L, 1);

    /* tui = true */
    lua_getfield(L, manifest_idx, "tui");
    out->tui = lua_toboolean(L, -1);
    lua_pop(L, 1);

    /* state = { name = "hsctl" }: the per-user state directory
     * (shared/state_dir.h). A name Hull does not take fails the extraction:
     * the "@state/" grants that depend on it would otherwise fail later with
     * a less specific message. */
    lua_getfield(L, manifest_idx, "state");
    if (lua_istable(L, -1)) {
        lua_getfield(L, -1, "name");
        const char *sname = lua_isstring(L, -1) ? mstr(L, -1) : NULL;
        if (!hl_state_dir_name_valid(sname)) {
            log_error("[manifest] state.name must be a directory name: [a-z0-9] "
                      "then up to 63 of [a-z0-9._-], no \"..\"");
            out->state_invalid = 1;   /* the entry point refuses to start */
        } else {
            out->state_name = hl_manifest_strdup(alloc, sname);
        }
        lua_pop(L, 1);
    } else if (!lua_isnil(L, -1)) {
        log_error("[manifest] state must be a table: state = { name = \"...\" }");
        out->state_invalid = 1;
    }
    lua_pop(L, 1);

    lx_exec(L, manifest_idx, out, alloc);

    /* modules = { crypto = "1", fs = "1", ["hull/http"] = "1" }
     *
     * Strict format: key is the module name (short alias or full
     * canonical), value is a version-string parsed as the API major.
     * Other shapes (array, boolean, number) are rejected silently here
     * and surface as resolver errors later. The presence of the key -
     * even with an empty table - sets `modules_declared = 1`. */
    lua_getfield(L, manifest_idx, "modules");
    if (lua_istable(L, -1)) {
        int modules_idx = lua_gettop(L);
        out->modules_declared = 1;

        /* Syntax: `modules = { "<vendor>/<name>@<major>", ... }` - a
         * Lua sequence of canonical spec strings. The local-variable
         * name in `require()` is the user-facing alias (a plain Lua
         * convention); the manifest only declares which canonical
         * modules are in scope.
         *
         * We iterate as a sequence first (the supported form). For
         * back-compat we also accept the legacy table-keyed form
         * `{ crypto = "hull/crypto@1" }` if the sequence is empty -
         * keys are then ignored as cosmetic labels. */
        lua_Integer seq_len = luaL_len(L, modules_idx);
        if (seq_len > 0) {
            for (lua_Integer i = 1; i <= seq_len; i++) {
                if (out->modules_count >= HL_MANIFEST_MAX_MODULES) {
                    log_warn("[manifest] modules array exceeds "
                             "HL_MANIFEST_MAX_MODULES (%d), truncated",
                             HL_MANIFEST_MAX_MODULES);
                    break;
                }
                lua_rawgeti(L, modules_idx, i);
                const char *spec = lua_type(L, -1) == LUA_TSTRING ? mstr(L, -1) : NULL;
                if (lua_type(L, -1) == LUA_TSTRING && !spec) {
                    /* A NUL byte: app.manifest refuses it, so only a
                     * manifest set some other way reaches here. */
                    log_warn("[manifest] modules[%lld] holds a NUL byte, ignored",
                             (long long)i);
                } else if (spec) {
                    /* Trailing '?' marks the module optional (skip, not error,
                     * when its build cap is absent). It sits after the major,
                     * so the name length (before '@') is unaffected. */
                    size_t speclen = strlen(spec);
                    int optional = (speclen > 0 && spec[speclen - 1] == '?');
                    const char *at   = strchr(spec, '@');
                    if (!at || at == spec) {
                        log_warn("[manifest] modules[%lld] = %s - expected "
                                 "\"vendor/name@version\", ignored",
                                 (long long)i, spec);
                    } else {
                        char *end = NULL;
                        long v = strtol(at + 1, &end, 10);
                        int end_ok = (*end == '\0') ||
                                     (optional && end[0] == '?' && end[1] == '\0');
                        if (end == at + 1 || !end_ok ||
                            v < 1 || v > 255) {
                            log_warn("[manifest] modules[%lld] = %s - "
                                     "invalid major version, ignored",
                                     (long long)i, spec);
                        } else {
                            size_t nlen = (size_t)(at - spec);
                            char *namebuf = hl_alloc_malloc(alloc, nlen + 1);
                            if (namebuf) {
                                memcpy(namebuf, spec, nlen);
                                namebuf[nlen] = '\0';
                                out->modules[out->modules_count].name      = namebuf;
                                out->modules[out->modules_count].api_major = (uint8_t)v;
                                out->modules[out->modules_count].optional  = (uint8_t)optional;
                                out->modules_count++;
                            }
                        }
                    }
                }
                lua_pop(L, 1);
            }
        } else {
            /* Fall back to keyed form (legacy). Iterate string keys. */
            int truncated_warned = 0;
            lua_pushnil(L);
            while (lua_next(L, modules_idx) != 0) {
                if (lua_type(L, -2) == LUA_TSTRING &&
                    lua_type(L, -1) == LUA_TSTRING) {
                    if (out->modules_count >= HL_MANIFEST_MAX_MODULES) {
                        if (!truncated_warned) {
                            log_warn("[manifest] modules object exceeds "
                                     "HL_MANIFEST_MAX_MODULES (%d), truncated",
                                     HL_MANIFEST_MAX_MODULES);
                            truncated_warned = 1;
                        }
                        lua_pop(L, 1);
                        continue;
                    }
                    const char *alias = mstr(L, -2);
                    const char *spec  = mstr(L, -1);
                    if (!alias || !spec) {
                        log_warn("[manifest] a modules entry holds a NUL byte, ignored");
                        lua_pop(L, 1);
                        continue;
                    }
                    size_t speclen = strlen(spec);
                    int optional = (speclen > 0 && spec[speclen - 1] == '?');
                    const char *at    = strchr(spec, '@');
                    if (!at || at == spec) {
                        log_warn("[manifest] modules.%s = %s - expected "
                                 "\"vendor/name@version\", ignored",
                                 alias, spec);
                    } else {
                        char *end = NULL;
                        long v = strtol(at + 1, &end, 10);
                        int end_ok = (*end == '\0') ||
                                     (optional && end[0] == '?' && end[1] == '\0');
                        if (end == at + 1 || !end_ok ||
                            v < 1 || v > 255) {
                            log_warn("[manifest] modules.%s = %s - invalid "
                                     "major version, ignored", alias, spec);
                        } else {
                            size_t nlen = (size_t)(at - spec);
                            char *namebuf = hl_alloc_malloc(alloc, nlen + 1);
                            if (namebuf) {
                                memcpy(namebuf, spec, nlen);
                                namebuf[nlen] = '\0';
                                out->modules[out->modules_count].name      = namebuf;
                                out->modules[out->modules_count].api_major = (uint8_t)v;
                                out->modules[out->modules_count].optional  = (uint8_t)optional;
                                out->modules_count++;
                            }
                        }
                    }
                }
                lua_pop(L, 1);
            }
        }
    }
    lua_pop(L, 1); /* pop modules */

    /* databases = { named = { cache = "./cache.db", primary = "$DATABASE_URL" },
     *               dynamic = { hosts = {...}, schemes = {...} } }
     * named: name -> DSN string (a "$VAR"/"${VAR}" value is an env ref resolved
     *   at connection-open time; a value that merely contains '$' is literal).
     * dynamic: the db.open(dsn) allowlist. Opened lazily; "default" is the
     *   stdlib target. */
    lua_getfield(L, manifest_idx, "databases");
    if (lua_istable(L, -1)) {
        int db_idx = lua_gettop(L);
        out->databases.declared = 1;

        lua_getfield(L, db_idx, "named");
        if (lua_istable(L, -1)) {
            int named_idx = lua_gettop(L);
            int truncated = 0;
            lua_pushnil(L);
            while (lua_next(L, named_idx) != 0) {
                /* A table entry: { dsn = "...", session_control = true }.
                 * Read with raw accessors (no metamethods) and replaced on
                 * the stack by its DSN string, so the rest is shared. */
                int session_control = 0;
                if (lua_type(L, -2) == LUA_TSTRING && lua_type(L, -1) == LUA_TTABLE) {
                    int t = lua_gettop(L);
                    lua_pushliteral(L, "session_control");
                    lua_rawget(L, t);
                    if (lua_type(L, -1) == LUA_TBOOLEAN)
                        session_control = lua_toboolean(L, -1);
                    else if (!lua_isnil(L, -1))
                        log_warn("[manifest] databases.named.%s.session_control: "
                                 "expected a boolean, ignored",
                                 mstr(L, -3) ? mstr(L, -3) : "?");
                    lua_pop(L, 1);
                    lua_pushliteral(L, "dsn");
                    lua_rawget(L, t);
                    lua_remove(L, t);   /* the DSN (or a non-string) in its place */
                }
                if (lua_type(L, -2) != LUA_TSTRING ||
                    lua_type(L, -1) != LUA_TSTRING) {
                    if (lua_type(L, -2) == LUA_TSTRING)
                        log_warn("[manifest] databases.named.%s: expected a DSN "
                                 "string or { dsn = ..., session_control = ... }, "
                                 "ignored", mstr(L, -2) ? mstr(L, -2) : "?");
                    lua_pop(L, 1);
                    continue;
                }
                if (out->databases.named_count >= HL_MANIFEST_MAX_DATABASES) {
                    if (!truncated) {
                        log_warn("[manifest] databases.named exceeds "
                                 "HL_MANIFEST_MAX_DATABASES (%d), truncated",
                                 HL_MANIFEST_MAX_DATABASES);
                        truncated = 1;
                    }
                    lua_pop(L, 1);
                    continue;
                }
                const char *name = mstr(L, -2);
                const char *dsn  = mstr(L, -1);
                if (name && name[0] && dsn && dsn[0]) {
                    const char *ncopy = hl_manifest_strdup(alloc, name);
                    const char *dcopy = hl_manifest_strdup(alloc, dsn);
                    if (ncopy && dcopy) {
                        out->databases.named[out->databases.named_count].name = ncopy;
                        out->databases.named[out->databases.named_count].dsn  = dcopy;
                        out->databases.named[out->databases.named_count].session_control =
                            session_control;
                        out->databases.named_count++;
                    } else {
                        /* One copy failed: the other is in no count. */
                        hl_manifest_str_free(alloc, &ncopy);
                        hl_manifest_str_free(alloc, &dcopy);
                    }
                } else {
                    log_warn("[manifest] databases.named.%s: expected a DSN "
                             "string, ignored", name ? name : "?");
                }
                lua_pop(L, 1);   /* pop value, keep key for lua_next */
            }
        }
        lua_pop(L, 1); /* pop named */

        lua_getfield(L, db_idx, "dynamic");
        if (lua_istable(L, -1)) {
            int dyn_idx = lua_gettop(L);
            out->databases.dynamic.declared = 1;
            read_string_array(L, dyn_idx, "hosts", out->databases.dynamic.hosts,
                      &out->databases.dynamic.host_count, HL_MANIFEST_MAX_DB_HOSTS, alloc);
            read_string_array(L, dyn_idx, "schemes", out->databases.dynamic.schemes,
                      &out->databases.dynamic.scheme_count, HL_MANIFEST_MAX_DB_SCHEMES, alloc);
        }
        lua_pop(L, 1); /* pop dynamic */

        lua_getfield(L, db_idx, "internal");
        if (lua_type(L, -1) == LUA_TSTRING && lua_rawlen(L, -1) > 0)
            out->databases.internal = hl_manifest_strdup(alloc, mstr(L, -1));
        else if (!lua_isnil(L, -1))
            log_warn("[manifest] databases.internal: expected a DSN string");
        lua_pop(L, 1); /* pop internal */

        if (out->databases.named_count == 0 && !out->databases.dynamic.declared
            && !out->databases.internal)
            log_warn("[manifest] databases has no `named` or `dynamic` entry; "
                     "named connections now go under databases.named = {...}");
    }
    lua_pop(L, 1); /* pop databases */

    /* kv = { dynamic = { hosts = {...}, schemes = {...} } }
     * The kv.open{backend="valkey", dsn=...} allowlist (mirrors
     * databases.dynamic). Every KV scheme is a network scheme gated by hosts. */
    lua_getfield(L, manifest_idx, "kv");
    if (lua_istable(L, -1)) {
        int kv_idx = lua_gettop(L);
        out->kv.declared = 1;
        lua_getfield(L, kv_idx, "dynamic");
        if (lua_istable(L, -1)) {
            int dyn_idx = lua_gettop(L);
            out->kv.dynamic.declared = 1;
            read_string_array(L, dyn_idx, "hosts", out->kv.dynamic.hosts,
                      &out->kv.dynamic.host_count, HL_MANIFEST_MAX_DB_HOSTS, alloc);
            read_string_array(L, dyn_idx, "schemes", out->kv.dynamic.schemes,
                      &out->kv.dynamic.scheme_count, HL_MANIFEST_MAX_DB_SCHEMES, alloc);
        }
        lua_pop(L, 1); /* pop dynamic */
    }
    lua_pop(L, 1); /* pop kv */

    /* ssh = { connect = { hosts = {...}, ports = {...}, users = {...} },
     *         tunnel  = { hosts = {...}, ports = {...} } }
     *
     * The ONLY manifest key that grants outbound stream authority, and it
     * grants it to the SSH stdlib rather than to the app (see HlManifestSsh).
     * See read_port_array above for how `ports` is read. */
    lua_getfield(L, manifest_idx, "ssh");
    if (lua_istable(L, -1)) {
        int ssh_idx = lua_gettop(L);
        out->ssh.declared = 1;
        lua_getfield(L, ssh_idx, "connect");
        if (lua_istable(L, -1)) {
            int c_idx = lua_gettop(L);
            out->ssh.connect.declared = 1;
            read_string_array(L, c_idx, "hosts", out->ssh.connect.hosts,
                      &out->ssh.connect.host_count, HL_MANIFEST_MAX_NET_HOSTS, out->alloc);
            read_string_array(L, c_idx, "users", out->ssh.users,
                      &out->ssh.user_count, HL_MANIFEST_MAX_SSH_USERS, out->alloc);
            out->ssh.connect.port_count =
                read_port_array(L, c_idx, out->ssh.connect.ports);
        }
        lua_pop(L, 1); /* pop connect */

        /* ssh.tunnel = { hosts = {...}, ports = {...} }
         *
         * A SEPARATE grant, not a section of connect, because it answers a
         * different question: connect says which machine may be reached and
         * as whom, tunnel says which relay may be dialled to get there. No
         * `users` here - the login belongs to the target, and the relay never
         * sees it. Absent means no tunnel is permitted at all. */
        lua_getfield(L, ssh_idx, "tunnel");
        if (lua_istable(L, -1)) {
            int t_idx = lua_gettop(L);
            out->ssh.tunnel.declared = 1;
            read_string_array(L, t_idx, "hosts", out->ssh.tunnel.hosts,
                      &out->ssh.tunnel.host_count, HL_MANIFEST_MAX_NET_HOSTS, out->alloc);
            out->ssh.tunnel.port_count =
                read_port_array(L, t_idx, out->ssh.tunnel.ports);
        }
        lua_pop(L, 1); /* pop tunnel */
    }
    lua_pop(L, 1); /* pop ssh */

    /* allow_dynamic_code = true - opt-in to JIT / runtime codegen.
     * Rejected by hl_sandbox_apply unless --no-sandbox. */
    lua_getfield(L, manifest_idx, "allow_dynamic_code");
    out->allow_dynamic_code = lua_toboolean(L, -1);
    lua_pop(L, 1);
    if (out->allow_dynamic_code)
        log_warn("[manifest] allow_dynamic_code=true - kernel sandbox "
                 "will fail closed unless --no-sandbox is set");

    /* allow_dynamic_libraries = true - opt-in to dlopen() of native libs.
     * Rejected by hl_sandbox_apply unless --no-sandbox. */
    lua_getfield(L, manifest_idx, "allow_dynamic_libraries");
    out->allow_dynamic_libraries = lua_toboolean(L, -1);
    lua_pop(L, 1);
    if (out->allow_dynamic_libraries)
        log_warn("[manifest] allow_dynamic_libraries=true - kernel sandbox "
                 "will fail closed unless --no-sandbox is set");

    lua_pop(L, 1); /* pop manifest table */
    return 0;
}

/* hl_manifest_extract_lua under lua_pcall. The extraction can raise part-way
 * (lua_tolstring of a number element converts it in place, an allocation;
 * lua_getfield interns its key), and two callers ran it with no protected
 * frame: a binding (hull.db._internal_conn, every call until the manifest is
 * wired) leaked every string copied before the raise on the base allocator,
 * and the runtime's extract_manifest - on the main state, with no panic
 * handler - aborted the process at startup (audit 51). */
typedef struct {
    HlManifest  *m;
    HlAllocator *a;
    int          rc;
} ManifestExtractCall;

static int manifest_extract_k(lua_State *L)
{
    ManifestExtractCall *c = lua_touserdata(L, 1);
    c->rc = hl_manifest_extract_lua(L, c->m, c->a);
    return 0;
}

int hl_manifest_extract_lua_protected(lua_State *L, HlManifest *out,
                                      HlAllocator *alloc)
{
    if (!L || !out)
        return -1;
    memset(out, 0, sizeof(*out));
    if (!lua_checkstack(L, 2)) {
        log_error("[hull:c] manifest extraction failed: not enough memory");
        return -2;
    }
    ManifestExtractCall c = { out, alloc, -1 };
    lua_pushcfunction(L, manifest_extract_k);
    lua_pushlightuserdata(L, &c);
    int st = lua_pcall(L, 1, 0, 0);
    if (st == LUA_OK)
        return c.rc;
    /* Read as a string only: lua_tostring would convert a number in place. */
    const char *e = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : NULL;
    log_error("[hull:c] manifest extraction failed: %s",
              e ? e : st == LUA_ERRMEM ? "not enough memory" : "error");
    lua_pop(L, 1);
    /* What the extraction recorded before it raised (the fields after the
     * raise are still zero). */
    if (out->alloc)
        hl_manifest_free(out);
    memset(out, 0, sizeof(*out));
    return -2;
}

#endif /* HL_ENABLE_LUA */
