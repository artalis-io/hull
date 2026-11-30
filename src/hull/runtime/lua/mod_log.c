/* mod_log.c - hull.log module: structured logging
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "mod_buffer.h"

#include "hull/shared/work_charge.h"   /* hl_work_bytes_units */
#include "hull/shared/log_record.h"
#include "log.h"
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ════════════════════════════════════════════════════════════════════
 * hull.log module
 *
 * log.info(msg)
 * log.warn(msg)
 * log.error(msg)
 * log.debug(msg)
 * log.record(tbl)   one bare JSON line (include/hull/shared/log_record.h)
 * ════════════════════════════════════════════════════════════════════ */

static int lua_log_level(lua_State *L, int level)
{
    /* Extract Lua caller's source location */
    lua_Debug ar;
    const char *src = "lua";
    int line = 0;
    if (lua_getstack(L, 1, &ar) && lua_getinfo(L, "Sl", &ar)) {
        src = ar.short_src;
        line = ar.currentline;
    }

    /* Detect stdlib vs app: embedded modules have "hull." or "vendor." source */
    const char *tag = "[app]";
    if (strncmp(src, "hull.", 5) == 0 || strncmp(src, "vendor.", 7) == 0)
        tag = "[hull:lua]";

    int n = lua_gettop(L);
    /* The call (the caller lookup above), then every argument is a record
     * of its own (audit 41: the bytes alone were charged, so log.info("")
     * - a timestamp, an escape pass and an unbuffered stderr write - was
     * free, and a loop of it ran ~40 s per budget). */
    lua_hlwork(L, HL_WORK_LOG_CALL_UNITS, 0);
    for (int i = 1; i <= n; i++) {
        size_t len = 0;
        const char *s = luaL_tolstring(L, i, &len);
        if (!s) {
            lua_pop(L, 1);
            continue;
        }
        /* Charged before the write (audit 24): log_log formats and writes
         * the whole message in this one call. */
        uint64_t u = hl_work_log_record_units(len);
        lua_hlwork(L, u > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)u, 0);
        /* CR / LF go out as the two characters \r / \n (audit 24, as the
         * JS runtime): a message holding a newline wrote a second log line
         * of the app's choosing - a forged "[hull:lua]" record. */
        if (memchr(s, '\n', len) || memchr(s, '\r', len)) {
            luaL_Buffer b;
            luaL_buffinit(L, &b);
            for (size_t k = 0; k < len; k++) {
                if (s[k] == '\n')
                    luaL_addlstring(&b, "\\n", 2);
                else if (s[k] == '\r')
                    luaL_addlstring(&b, "\\r", 2);
                else
                    luaL_addchar(&b, s[k]);
            }
            luaL_pushresult(&b);
            s = lua_tostring(L, -1);
            log_log(level, src, line, "%s %s", tag, s);
            lua_pop(L, 2);   /* the escaped copy and luaL_tolstring's */
            continue;
        }
        log_log(level, src, line, "%s %s", tag, s);
        lua_pop(L, 1);
    }
    return 0;
}


/* ── log.record ──────────────────────────────────────────────────────
 *
 * The value is read with raw accessors only (lua_next / lua_rawget /
 * lua_rawgeti / lua_rawlen): no metamethod, no Lua code. Everything the walk
 * allocates is on the Lua stack (the output buffer and the key arrays are
 * userdata), so an error raised anywhere - a memory error, a stack overflow
 * - leaks nothing. A table that is empty, or has [1] and keys exactly 1..#t,
 * is an array (nested; at the top an empty table is `{}`); any other table
 * is an object whose keys must all be strings, written sorted. A function,
 * userdata or thread is refused.
 */
typedef struct {
    HlLogRec    r;
    const void *path[HL_LOG_RECORD_MAX_DEPTH + 2];
} LrCtx;

typedef struct {
    const char *s;
    size_t      len;
    lua_Integer slot;
} LrKey;

static int lr_key_cmp(const void *a, const void *b)
{
    const LrKey *x = (const LrKey *)a, *y = (const LrKey *)b;
    size_t n = x->len < y->len ? x->len : y->len;
    int c = memcmp(x->s, y->s, n);
    if (c) return c;
    return (x->len > y->len) - (x->len < y->len);
}

static void lr_value(lua_State *L, int idx, LrCtx *c, int depth);

/* @p top: the record itself (must be an object). */
static void lr_table(lua_State *L, int idx, LrCtx *c, int depth, int top)
{
    HlLogRec *r = &c->r;
    if (depth >= HL_LOG_RECORD_MAX_DEPTH) {
        hl_logrec_fail(r, HL_LOGREC_E_DEPTH);
        return;
    }
    idx = lua_absindex(L, idx);
    const void *self = lua_topointer(L, idx);
    for (int i = 0; i < depth; i++)
        if (c->path[i] == self) {
            hl_logrec_fail(r, HL_LOGREC_E_CYCLE);
            return;
        }
    c->path[depth] = self;
    luaL_checkstack(L, 8, "log.record: record nests too deep");

    /* Count the keys (each one an item, so the walk is bounded). */
    lua_Integer n = 0;
    int all_num = 1, all_str = 1;
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        lua_pop(L, 1);
        if (hl_logrec_item(r) != 0) {
            lua_pop(L, 1);
            return;
        }
        int kt = lua_type(L, -1);
        if (kt != LUA_TNUMBER) all_num = 0;
        if (kt != LUA_TSTRING) all_str = 0;
        n++;
    }
    lua_rawgeti(L, idx, 1);
    int has_first = !lua_isnil(L, -1);
    lua_pop(L, 1);

    if (n == 0) {
        hl_logrec_put(r, top ? "{}" : "[]", 2);
        return;
    }
    if (has_first && all_num && (lua_Unsigned)n == lua_rawlen(L, idx)) {
        if (top) {
            hl_logrec_fail(r, HL_LOGREC_E_SHAPE);
            return;
        }
        hl_logrec_put(r, "[", 1);
        for (lua_Integer i = 1; i <= n && !r->err; i++) {
            if (i > 1) hl_logrec_put(r, ",", 1);
            lua_rawgeti(L, idx, i);
            lr_value(L, -1, c, depth + 1);
            lua_pop(L, 1);
        }
        hl_logrec_put(r, "]", 1);
        return;
    }
    if (!all_str) {
        hl_logrec_fail(r, HL_LOGREC_E_KEY);
        return;
    }
    if (n > INT_MAX || (lua_Unsigned)n > SIZE_MAX / sizeof(LrKey)) {
        hl_logrec_fail(r, HL_LOGREC_E_SIZE);
        return;
    }
    /* The keys, kept alive in a table, their texts sorted. */
    lua_createtable(L, (int)n, 0);
    int keep = lua_gettop(L);
    LrKey *keys = (LrKey *)lua_newuserdatauv(L, (size_t)n * sizeof *keys, 0);
    lua_Integer k = 0;
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        lua_pop(L, 1);
        if (k == n || lua_type(L, -1) != LUA_TSTRING) {   /* cannot happen */
            lua_settop(L, keep - 1);
            hl_logrec_fail(r, HL_LOGREC_E_KEY);
            return;
        }
        k++;
        lua_pushvalue(L, -1);
        lua_rawseti(L, keep, k);
        size_t kl = 0;
        const char *ks = lua_tolstring(L, -1, &kl);   /* a string: no copy */
        keys[k - 1].s = ks;
        keys[k - 1].len = kl;
        keys[k - 1].slot = k;
    }
    qsort(keys, (size_t)k, sizeof *keys, lr_key_cmp);
    hl_logrec_put(r, "{", 1);
    for (lua_Integer i = 0; i < k && !r->err; i++) {
        if (i > 0) hl_logrec_put(r, ",", 1);
        hl_logrec_string(r, keys[i].s, keys[i].len);
        hl_logrec_put(r, ":", 1);
        lua_rawgeti(L, keep, keys[i].slot);
        lua_rawget(L, idx);
        lr_value(L, -1, c, depth + 1);
        lua_pop(L, 1);
    }
    hl_logrec_put(r, "}", 1);
    lua_settop(L, keep - 1);
}

static void lr_value(lua_State *L, int idx, LrCtx *c, int depth)
{
    HlLogRec *r = &c->r;
    if (r->err || hl_logrec_item(r) != 0) return;
    switch (lua_type(L, idx)) {
    case LUA_TNIL:
        hl_logrec_put(r, "null", 4);
        break;
    case LUA_TBOOLEAN:
        if (lua_toboolean(L, idx)) hl_logrec_put(r, "true", 4);
        else                       hl_logrec_put(r, "false", 5);
        break;
    case LUA_TNUMBER:
        if (lua_isinteger(L, idx))
            hl_logrec_int(r, (int64_t)lua_tointeger(L, idx));
        else
            hl_logrec_double(r, (double)lua_tonumber(L, idx));
        break;
    case LUA_TSTRING: {
        size_t n = 0;
        const char *s = lua_tolstring(L, idx, &n);
        hl_logrec_string(r, s, n);
        break;
    }
    case LUA_TTABLE:
        lr_table(L, idx, c, depth, 0);
        break;
    default:   /* function, userdata, thread */
        hl_logrec_fail(r, HL_LOGREC_E_TYPE);
        break;
    }
}

static int lua_log_record(lua_State *L)
{
    /* The call and the record, before anything is walked; the size-dependent
     * part once the size is known, before the write. */
    lua_hlwork(L, HL_WORK_LOG_CALL_UNITS + HL_WORK_LOG_RECORD_UNITS, 0);
    if (lua_type(L, 1) != LUA_TTABLE)
        return luaL_error(L, "log.record: %s",
                          hl_logrec_strerror(HL_LOGREC_E_SHAPE));
    lua_settop(L, 1);
    char *buf = (char *)lua_newuserdatauv(L, HL_LOG_RECORD_MAX_BYTES + 1, 0);
    LrCtx *c = (LrCtx *)lua_newuserdatauv(L, sizeof *c, 0);
    memset(c, 0, sizeof *c);
    hl_logrec_init(&c->r, buf, HL_LOG_RECORD_MAX_BYTES);
    if (hl_logrec_item(&c->r) == 0)
        lr_table(L, 1, c, 0, 1);
    if (c->r.err)
        return luaL_error(L, "log.record: %s", hl_logrec_strerror(c->r.err));
    lua_hlwork(L, (size_t)(c->r.len / 8 + c->r.items), 0);
    if (hl_log_record_emit(c->r.buf, c->r.len) != 0)
        return luaL_error(L, "log.record: out of memory");
    return 0;
}

static int lua_log_info(lua_State *L)  { return lua_log_level(L, LOG_INFO); }
static int lua_log_warn(lua_State *L)  { return lua_log_level(L, LOG_WARN); }
static int lua_log_error(lua_State *L) { return lua_log_level(L, LOG_ERROR); }
static int lua_log_debug(lua_State *L) { return lua_log_level(L, LOG_DEBUG); }

static const luaL_Reg log_funcs[] = {
    {"info",  lua_log_info},
    {"warn",  lua_log_warn},
    {"error", lua_log_error},
    {"debug", lua_log_debug},
    {"record", lua_log_record},
    {NULL, NULL}
};

int luaopen_hull_log(lua_State *L)
{
    hl_lua_newlib(L, log_funcs);
    return 1;
}
