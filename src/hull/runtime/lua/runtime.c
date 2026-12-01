/*
 * lua_runtime.c - Lua 5.4 runtime for Hull
 *
 * Initializes Lua with sandboxing: no io, no os, no loadfile/dofile/load,
 * custom allocator with memory limits, and hull.* module registration.
 *
 * This file holds VM lifecycle + sandbox + custom allocator + the
 * runtime-vtable wrappers. Request dispatch, middleware, route wiring,
 * timers, WebSockets, and SSE live in the sibling .c files split out
 * from this TU (see internal.h).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/shared/stdin_secret.h"   /* ctx.stdin:read_secret (gap 4) */
#include "hull/shared/main_signal.h"
#include "hull/utils/secure_zero.h"
#include "internal.h"
#include "hull/shared/dispatch_meter.h"   /* excluded waits */

#include "hull/vfs.h"
#include "hull/utils/alloc.h"
#include "hull/runtime/cache_common.h"   /* hl_runtime_cache_seal_prepare */
#include "hull/http_feature.h"  /* hl_http_ws_registry_free (HTTP-feature seam) */
#include "hull/shared/async_backend.h"
#include "hull/shared/async.h"   /* hl_async_teardown_run */
#include "hull/manifest.h"
#include "hull/cap/tool.h"
#include "hull/runtime/tool.h"
#include "hull/tool_orchestration.h"
#include "hull/runtime/test.h"
#include "hull/cap/ws.h"
#include "hull/cap/db_registry.h"   /* hl_db_registry_guard_stale_txns */
#include "hull/cap/db_budget.h"
#include "hull/shared/work_charge.h"   /* hl_work_bytes_units */
#include "hull/shared/term_escape.h"   /* hl_term_fwrite_escaped (audit 33) */
#include "hull/shared/main_signal.h"   /* app.main's interrupt (gap 7) */
#include "hull/cap/vm_thread.h"           /* the interrupt run on the VM thread */

#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"

#include <keel/keel.h>
#include <keel/http_body_reader_multipart.h>
#include <keel/websocket_server.h>

#include <sh_arena.h>

#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

/* Forward declaration for hull async cont (defined in lua/async.c) */
extern int luaopen_hull_hull(lua_State *L);

/* ── Protected entry setup ───────────────────────────────────────────
 * Every event-loop entry (a request, an SSE stream, a ws callback, a timer)
 * makes a coroutine and builds its arguments - allocations, some sized by
 * the remote peer (the request, a ws message). Done straight on the main
 * state, or on the not-yet-running coroutine, an allocation failure had no
 * protected call to unwind to anywhere: Lua aborted the whole process. Here
 * all of it runs inside one lua_pcall on the main state, and the handler and
 * its arguments are then moved onto the coroutine. */

typedef struct {
    const char    *table;    /* registry table holding the handlers */
    int            id;
    HlLuaPushArgs  push;
    void          *ud;
    lua_State     *co;
    int            ref;
    int            nargs;
} HlLuaEntryCtx;

static int entry_prepare_k(lua_State *L)
{
    HlLuaEntryCtx *e = (HlLuaEntryCtx *)lua_touserdata(L, 1);
    lua_settop(L, 0);
    lua_State *co = lua_newthread(L);
    e->ref = luaL_ref(L, LUA_REGISTRYINDEX);
    e->co = co;
    if (!lua_checkstack(co, 16))
        return luaL_error(L, "not enough memory");
    lua_getfield(L, LUA_REGISTRYINDEX, e->table);
    if (!lua_istable(L, -1))
        return luaL_error(L, "no %s table", e->table);
    lua_rawgeti(L, -1, e->id);
    lua_remove(L, -2);
    if (!lua_isfunction(L, -1))
        return luaL_error(L, "handler %d is not a function", e->id);
    e->nargs = e->push ? e->push(L, e->ud) : 0;
    if (e->nargs > 15)
        return luaL_error(L, "too many handler arguments");
    return 1 + e->nargs;
}

lua_State *hl_lua_entry_prepare(HlLua *lua, const char *table, int handler_id,
                                HlLuaPushArgs push, void *ud,
                                int *thread_ref, int *nargs)
{
    lua_State *M = lua->L;
    HlLuaEntryCtx e = { table, handler_id, push, ud, NULL, LUA_NOREF, 0 };
    *thread_ref = LUA_NOREF;
    *nargs = 0;
    if (!lua_checkstack(M, 20)) {
        log_error("[hull:c] cannot start a handler: out of memory");
        return NULL;
    }
    int base = lua_gettop(M);
    lua_pushcfunction(M, entry_prepare_k);
    lua_pushlightuserdata(M, &e);
    if (lua_pcall(M, 1, LUA_MULTRET, 0) != LUA_OK) {
        char ebuf[256];
        log_error("[hull:c] cannot start a handler: %s",
                  hl_lua_error_text(lua, M, -1, ebuf, sizeof ebuf));
        lua_settop(M, base);
        if (e.ref != LUA_NOREF) luaL_unref(M, LUA_REGISTRYINDEX, e.ref);
        return NULL;
    }
    lua_xmove(M, e.co, lua_gettop(M) - base);   /* handler, then its args */
    *thread_ref = e.ref;
    *nargs = e.nargs;
    return e.co;
}

/* ── Error values ───────────────────────────────────────────────────── */

static int error_text_k(lua_State *L)
{
    luaL_tolstring(L, 1, NULL);
    return 1;
}

void hl_lua_number_text(lua_State *L, int idx, char *buf, size_t size)
{
    if (!buf || size == 0) return;
    if (lua_isinteger(L, idx)) {
        snprintf(buf, size, "%lld", (long long)lua_tointeger(L, idx));
        return;
    }
    snprintf(buf, size, "%.14g", (double)lua_tonumber(L, idx));
    /* A float that looks like an integer reads "2.0", as Lua writes it. */
    size_t n = strlen(buf);
    if (buf[strspn(buf, "-0123456789")] == '\0' && n + 2 < size) {
        buf[n] = '.';
        buf[n + 1] = '0';
        buf[n + 2] = '\0';
    }
}

const char *hl_lua_error_text(HlLua *lua, lua_State *from, int idx,
                              char *buf, size_t size)
{
    if (!buf || size == 0) return "";
    if (!from) {
        snprintf(buf, size, "(unknown)");
        return buf;
    }
    idx = lua_absindex(from, idx);
    int t = lua_type(from, idx);
    if (t == LUA_TSTRING) {
        snprintf(buf, size, "%s", lua_tostring(from, idx));
        return buf;
    }
    if (t == LUA_TNUMBER) {
        /* Formatted here, as Lua's tostring would: lua_tostring converts a
         * number in place, an allocation that can raise LUA_ERRMEM, and most
         * callers read the error outside any protected call (audit 51). */
        hl_lua_number_text(from, idx, buf, size);
        return buf;
    }
    /* Anything else goes through tostring, so an error object with
     * __tostring (hull.gather's aggregate) reads as its message. On the main
     * state and protected: `from` may be a coroutine that died with this
     * error, and __tostring may itself raise. */
    lua_State *M = lua ? lua->L : NULL;
    if (!M || !lua_checkstack(M, 2) || !lua_checkstack(from, 1)) {
        snprintf(buf, size, "(%s error value)", lua_typename(from, t));
        return buf;
    }
    lua_pushcfunction(M, error_text_k);
    lua_pushvalue(from, idx);
    if (from != M) lua_xmove(from, M, 1);
    if (lua_pcall(M, 1, 1, 0) == LUA_OK && lua_type(M, -1) == LUA_TSTRING)
        snprintf(buf, size, "%s", lua_tostring(M, -1));
    else
        snprintf(buf, size, "(%s error value)", lua_typename(from, t));
    lua_pop(M, 1);
    return buf;
}

/* ── Custom allocator with memory limit ─────────────────────────────── */

static void *hl_lua_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    HlLua *lua = (HlLua *)ud;

    if (nsize == 0) {
        /* Free - osize is the real block size here */
        if (lua->mem_used >= osize)
            lua->mem_used -= osize;
        else
            lua->mem_used = 0;
        hl_alloc_free(lua->base.alloc, ptr, osize);
        return NULL;
    }

    /* When ptr is NULL (new allocation), Lua passes a type-hint enum
     * (0–8) in osize, not a real size. Use 0 for tracking. */
    size_t effective_osize = (ptr == NULL) ? 0 : osize;

    /* Check Lua sub-limit first */
    if (nsize > effective_osize) {
        size_t delta = nsize - effective_osize;
        if (lua->mem_limit > 0 && lua->mem_used + delta > lua->mem_limit)
            return NULL; /* allocation refused */
    }

    /* Route through tracking allocator.
     * When ptr is NULL, use malloc to avoid confusing the tracker. */
    void *new_ptr;
    if (ptr == NULL)
        new_ptr = hl_alloc_malloc(lua->base.alloc, nsize);
    else
        new_ptr = hl_alloc_realloc(lua->base.alloc, ptr, osize, nsize);

    if (new_ptr) {
        if (nsize > effective_osize)
            lua->mem_used += nsize - effective_osize;
        else if (lua->mem_used >= effective_osize - nsize)
            lua->mem_used -= effective_osize - nsize;
        else
            lua->mem_used = 0;
    }
    return new_ptr;
}

/* ── Sandbox: remove dangerous globals ──────────────────────────────── */

static void hl_lua_sandbox(lua_State *L)
{
    /* Remove dangerous globals.
     *
     * `package` and `debug` are never opened via luaL_requiref above,
     * so these are normally absent. Nil-ing them defensively makes the
     * W^X intent explicit and survives any future change that opens
     * additional libraries (e.g. via luaL_openlibs). The `package`
     * library is the channel for `package.loadlib` / `package.cpath`
     * which would allow loading native code from disk; `debug` exposes
     * introspection APIs that can subvert sandboxing. */
    static const char *blocked[] = {
        "io", "os", "loadfile", "dofile", "load",
        "package", "debug",
    };

    for (size_t i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++) {
        lua_pushnil(L);
        lua_setglobal(L, blocked[i]);
    }
}

/* ── Print helper (mirrors console polyfill in JS) ──────────────────── */

/* The tool VM's print (cfg->sandbox == 0): stderr, with control bytes
 * escaped (hl_term_fwrite_escaped - LF / tab kept). The CLI plugins print
 * file names, manifest strings and package.sig fields from the tree they
 * work on through it, and raw an ESC / OSC sequence there rewrote the
 * terminal or set the clipboard (audit 33). */
static int hl_lua_print(lua_State *L)
{
    int n = lua_gettop(L);
    for (int i = 1; i <= n; i++) {
        if (i > 1)
            fputc('\t', stderr);
        size_t len = 0;
        const char *s = luaL_tolstring(L, i, &len);
        if (s)
            hl_term_fwrite_escaped(stderr, s, len);
        lua_pop(L, 1); /* pop the string from luaL_tolstring */
    }
    fputc('\n', stderr);
    return 0;
}

/* App VMs' print (audit 29): one log record, as log.info and JS
 * console.log write. The raw stderr print above wrote app text unescaped -
 * a CR / LF / ESC forged log or terminal lines - and charged nothing, so a
 * loop of huge prints was free. Each argument is charged 1 unit per 8
 * bytes before it is written; CR / LF and the other controls but tab go
 * out escaped (the installed log callbacks escape every record the same
 * way, hl_log_escape_line), tabs still separate the arguments. The tool VM
 * keeps the raw print: the CLI plugins write their output through it. */
static int hl_lua_app_print(lua_State *L)
{
    lua_Debug ar;
    const char *src = "lua";
    int line = 0;
    if (lua_getstack(L, 1, &ar) && lua_getinfo(L, "Sl", &ar)) {
        src = ar.short_src;
        line = ar.currentline;
    }
    const char *tag = "[app]";
    if (strncmp(src, "hull.", 5) == 0 || strncmp(src, "vendor.", 7) == 0)
        tag = "[hull:lua]";

    /* Convert every argument in place first: the buffer below may not see
     * an unbalanced stack between its operations. */
    int n = lua_gettop(L);
    /* One log record (audit 41): a timestamp, the escape pass and an
     * unbuffered stderr write, whatever its size - charged before. */
    lua_hlwork(L, HL_WORK_LOG_CALL_UNITS + HL_WORK_LOG_RECORD_UNITS, 0);
    for (int i = 1; i <= n; i++) {
        size_t len = 0;
        luaL_tolstring(L, i, &len);
        lua_replace(L, i);
        uint64_t u = HL_WORK_LOG_ARG_UNITS + hl_work_bytes_units((uint64_t)len);
        lua_hlwork(L, u > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)u, 0);
    }

    luaL_Buffer b;
    luaL_buffinit(L, &b);
    for (int i = 1; i <= n; i++) {
        size_t len = 0;
        const char *s = lua_tolstring(L, i, &len);
        if (i > 1)
            luaL_addchar(&b, '\t');
        for (size_t k = 0; k < len; k++) {
            unsigned char c = (unsigned char)s[k];
            if (c == '\n') {
                luaL_addlstring(&b, "\\n", 2);
            } else if (c == '\r') {
                luaL_addlstring(&b, "\\r", 2);
            } else if ((c < 0x20 && c != '\t') || c == 0x7f) {
                char hex[5];
                snprintf(hex, sizeof hex, "\\x%02x", c);
                luaL_addlstring(&b, hex, 4);
            } else {
                luaL_addchar(&b, (char)c);
            }
        }
    }
    luaL_pushresult(&b);
    log_log(LOG_INFO, src, line, "%s %s", tag, lua_tostring(L, -1));
    lua_pop(L, 1);
    return 0;
}

/* ── Public API ─────────────────────────────────────────────────────── */

/* General lua_State -> HlLua accessor (registry "__hull_lua", set in
 * hl_lua_init below). Lives here - always linked in every flavor - because
 * consumers outside the HTTP web bindings (mod_tool.c's manifest extraction) need
 * it; it previously sat in the HTTP-gated bindings.c and broke the pure-compute
 * link. Declared in internal.h. */
HlLua *get_hl_lua_from_L(lua_State *L)
{
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_lua");
    HlLua *hlua = lua_isuserdata(L, -1)
                  ? (HlLua *)lua_touserdata(L, -1) : NULL;
    lua_pop(L, 1);
    return hlua;
}

int hl_lua_init(HlLua *lua, const HlLuaConfig *cfg)
{
    if (!lua || !cfg)
        return -1;

    /* Zero everything after the caller-set base (base is the first member;
     * copying it out and back would put its 64 KiB policy span on the
     * stack). */
    /* The tool VM's unveil context is caller-set too (tool.c). Zeroed with the
     * rest, every tool binding saw NULL and skipped its path check: tool mode
     * had no userspace sandbox at all on the hosts without a kernel one. */
    HlToolUnveilCtx *tool_unveil_ctx = lua->tool_unveil_ctx;
    memset((char *)lua + sizeof(lua->base), 0, sizeof(*lua) - sizeof(lua->base));
    lua->tool_unveil_ctx = cfg->sandbox ? NULL : tool_unveil_ctx;   /* tool VM only */
    lua->mem_limit = cfg->max_heap_bytes;
#ifdef HL_ENABLE_DB
    hl_db_note_heap_limit(cfg->max_heap_bytes);   /* SQLITE_LIMIT_LENGTH */
#endif
    lua->max_instructions = cfg->max_instructions;
    /* The run watchdog (cap/run_watchdog.h): app VMs only - the tool VM
     * (hull build spawning compilers) has no wall-clock limit. Set before
     * the budget is installed, which hands the flag to Lua. */
    lua->budget.watch = &lua->run_watch;
    lua->run_watch_on = cfg->sandbox ? 1 : 0;
    /* Nor does it measure binding calls (the dispatcher, budget.c): its one
     * long run is `hull build` itself. */
    lua->budget.meter_off = cfg->sandbox ? 0 : 1;

    /* Create Lua state with custom allocator */
    lua->L = lua_newstate(hl_lua_alloc, lua);
    if (!lua->L)
        return -1;

    if (cfg->sandbox) {
        /* Open safe standard libraries only */
        luaL_requiref(lua->L, "_G", luaopen_base, 1);
        lua_pop(lua->L, 1);
        luaL_requiref(lua->L, LUA_TABLIBNAME, luaopen_table, 1);
        lua_pop(lua->L, 1);
        luaL_requiref(lua->L, LUA_STRLIBNAME, luaopen_string, 1);
        lua_pop(lua->L, 1);
        luaL_requiref(lua->L, LUA_MATHLIBNAME, luaopen_math, 1);
        lua_pop(lua->L, 1);
        luaL_requiref(lua->L, LUA_UTF8LIBNAME, luaopen_utf8, 1);
        lua_pop(lua->L, 1);
        luaL_requiref(lua->L, LUA_COLIBNAME, luaopen_coroutine, 1);
        lua_pop(lua->L, 1);
        hl_lua_guard_coroutine_lib(lua->L);   /* see async.c */

        /* Apply sandbox - remove io, os, loadfile, dofile, load */
        hl_lua_sandbox(lua->L);
    } else {
        /* Tool mode: safe libs + hull.tool (no raw os/io) */
        luaL_requiref(lua->L, "_G", luaopen_base, 1);
        lua_pop(lua->L, 1);
        luaL_requiref(lua->L, LUA_TABLIBNAME, luaopen_table, 1);
        lua_pop(lua->L, 1);
        luaL_requiref(lua->L, LUA_STRLIBNAME, luaopen_string, 1);
        lua_pop(lua->L, 1);
        luaL_requiref(lua->L, LUA_MATHLIBNAME, luaopen_math, 1);
        lua_pop(lua->L, 1);
        luaL_requiref(lua->L, LUA_UTF8LIBNAME, luaopen_utf8, 1);
        lua_pop(lua->L, 1);
        luaL_requiref(lua->L, LUA_COLIBNAME, luaopen_coroutine, 1);
        lua_pop(lua->L, 1);
        /* No source loading from script (audit 10): load / loadfile /
         * dofile read and compiled any file - bytecode included - past the
         * unveil allowlist. The plugins never call them; app code reaches
         * the tool through tool.extract_manifest_*, which runs it in a
         * fresh sandboxed runtime. */
        static const char *const no_load[] = { "load", "loadfile", "dofile" };
        for (size_t i = 0; i < sizeof no_load / sizeof no_load[0]; i++) {
            lua_pushnil(lua->L);
            lua_setglobal(lua->L, no_load[i]);
        }
        hl_lua_tool_register(lua->L, lua->tool_unveil_ctx);
        /* Marks the tool VM: only it loads the CLI plugins (mod_fs.c). In
         * the registry, which script cannot reach. */
        lua_pushboolean(lua->L, 1);
        lua_setfield(lua->L, LUA_REGISTRYINDEX, HL_LUA_TOOL_VM_KEY);
        hl_lua_tool_register_orchestration(lua->L);
    }

    /* The instruction budget: after the base library (it replaces pcall
     * and xpcall), before anything runs. */
    hl_lua_budget_install(lua->L, &lua->budget);

    /* Replace print: a log record in an app VM (audit 29), escaped stderr
     * in the tool VM (the CLI plugins write their output through it;
     * audit 33). After the budget, so the app VM's print goes through the
     * binding dispatcher (the tool VM's meter is off: pushed raw). */
    hl_lua_pushcfunction(lua->L, cfg->sandbox ? hl_lua_app_print
                                              : hl_lua_print);
    lua_setglobal(lua->L, "print");
    /* Before any sandbox (see header): the app runtime's caches, and the
     * tool VM's AOT cache. */
    hl_runtime_cache_seal_prepare();
    HL_LUA_ARM(lua, lua->L);

    /* Store HlLua pointer in registry for C functions to access */
    lua_pushlightuserdata(lua->L, (void *)lua);
    lua_setfield(lua->L, LUA_REGISTRYINDEX, "__hull_lua");

    /* Register worker VM init hooks (e.g. db.* for worker.dispatch).
     * Must happen before modules are registered since module init may
     * trigger worker VM creation. */
#ifdef HL_ENABLE_DB
    if (lua->base.db_registry)
        hl_lua_worker_db_init();
#endif

    /* Register hull.* C modules */
    if (hl_lua_register_modules(lua) != 0) {
        hl_lua_free(lua);
        return -1;
    }

    /* Register Lua stdlib (embedded modules + custom require) */
    if (hl_lua_register_stdlib(lua) != 0) {
        hl_lua_free(lua);
        return -1;
    }

    /* Per-request scratch arena */
    lua->scratch = hl_arena_create(lua->base.alloc, HL_SCRATCH_SIZE);
    if (!lua->scratch) {
        hl_lua_free(lua);
        return -1;
    }

    lua->udf_runtime_alive = 1;

    return 0;
}

/* luaL_loadfilex's text path, from one read the signed-file gate checked:
 * a UTF-8 BOM and a leading "#" line are skipped as there (the line's
 * newline is kept, so line numbers match). Pushes the chunk or an error
 * message; returns a LUA_* status. */
static int lua_load_entry_checked(lua_State *L, const char *load_name,
                                  const char *filename)
{
    FILE *f = fopen(load_name, "rb");
    if (!f) {
        lua_pushfstring(L, "cannot open %s", load_name);
        return LUA_ERRFILE;
    }
    long size = -1;
    if (fseek(f, 0, SEEK_END) == 0) {
        size = ftell(f);
        if (fseek(f, 0, SEEK_SET) != 0) size = -1;
    }
    if (size < 0 || size > HL_MODULE_MAX_SIZE) {
        fclose(f);
        lua_pushfstring(L, "cannot read %s", load_name);
        return LUA_ERRFILE;
    }
    char *buf = malloc((size_t)size + 1);
    size_t n = buf ? fread(buf, 1, (size_t)size, f) : 0;
    int bad = !buf || ferror(f) || n != (size_t)size;
    fclose(f);
    if (bad) {
        free(buf);
        lua_pushfstring(L, "cannot read %s", load_name);
        return LUA_ERRFILE;
    }
    const char *base = strrchr(filename, '/');
    base = base ? base + 1 : filename;
    if (hl_vfs_disk_gate_check(base, buf, n) != 0) {
        free(buf);
        lua_pushfstring(L, "%s is not the signed file (--verify-sig)", filename);
        return LUA_ERRFILE;
    }
    const char *p = buf;
    size_t len = n;
    if (len >= 3 && memcmp(p, "\xEF\xBB\xBF", 3) == 0) { p += 3; len -= 3; }
    if (len > 0 && p[0] == '#') {
        while (len > 0 && p[0] != '\n') { p++; len--; }
    }
    char chunk[4096 + 2];
    snprintf(chunk, sizeof chunk, "@%s", load_name);
    int rc = luaL_loadbufferx(L, p, len, chunk, "t");
    free(buf);
    return rc;
}

static int lua_load_app_impl(HlLua *lua, const char *filename)
{
    if (!lua || !lua->L || !filename)
        return -1;

    /* Extract app directory from filename */
    size_t fn_len = strlen(filename);
    char *app_dir = hl_alloc_malloc(lua->base.alloc, fn_len + 1);
    if (!app_dir)
        return -1;
    memcpy(app_dir, filename, fn_len + 1);
    char *last_slash = strrchr(app_dir, '/');
    if (last_slash)
        *last_slash = '\0';
    else {
        hl_alloc_free(lua->base.alloc, app_dir, fn_len + 1);
        app_dir = hl_alloc_malloc(lua->base.alloc, 2);
        if (!app_dir)
            return -1;
        app_dir[0] = '.';
        app_dir[1] = '\0';
        fn_len = 1;
    }
    lua->app_dir = app_dir;
    lua->app_dir_size = fn_len + 1;

    /* Set module context so requires from app entry point resolve correctly */
    lua_pushstring(lua->L, filename);
    lua_setfield(lua->L, LUA_REGISTRYINDEX, "__hull_current_module");

    /* Try embedded VFS entry first (hull build binaries).
     * Convert filename to VFS name: basename without .lua, prepended with ./
     * e.g. "app.lua" → "./app", "/path/to/app.lua" → "./app" */
    lua_getfield(lua->L, LUA_REGISTRYINDEX, "__hull_modules");
    if (lua_istable(lua->L, -1)) {
        const char *base = strrchr(filename, '/');
        base = base ? base + 1 : filename;
        char vfs_name[256];
        size_t blen = strlen(base);
        if (blen >= 4 && strcmp(base + blen - 4, ".lua") == 0)
            blen -= 4;
        if (blen + 3 <= sizeof(vfs_name)) {
            vfs_name[0] = '.';
            vfs_name[1] = '/';
            memcpy(vfs_name + 2, base, blen);
            vfs_name[2 + blen] = '\0';

            lua_getfield(lua->L, -1, vfs_name);
            if (!lua_isnil(lua->L, -1)) {
                lua_remove(lua->L, -2); /* remove __hull_modules */
                /* The entry's own requires resolve against its embedded
                 * key ("./app"), as a nested module's do: against the
                 * absolute entry path they missed every embedded module and
                 * were read from disk instead (audit 17, now refused). */
                lua_pushstring(lua->L, vfs_name);
                lua_setfield(lua->L, LUA_REGISTRYINDEX, "__hull_current_module");
                if (lua_pcall(lua->L, 0, 0, 0) != LUA_OK) {
                    hl_lua_dump_error(lua);
                    return -1;
                }
                sh_arena_reset(lua->scratch);
                return 0;
            }
            lua_pop(lua->L, 1); /* pop nil */
        }
    }
    lua_pop(lua->L, 1); /* pop __hull_modules (or non-table) */

    /* A built binary runs only its embedded entry: a miss is an error, never
     * a file read from disk (a symlink planted beside the binary ran as the
     * app; audit 40). The disk load is for development, when the app VFS is
     * empty (hl_vfs_embedded). */
    if (hl_vfs_embedded(lua->base.app_vfs)) {
        log_error("[hull:c] %s is not this binary's embedded entry - a built "
                  "binary loads no app code from disk", filename);
        return -1;
    }

    /* Load and execute from filesystem (development mode). Text only: an
     * entry file holding bytecode is refused (luaL_dofile accepts both). */
    /* An entry file named "hull.*" would get the chunkname "@hull.*", which is
     * how the stdlib is recognised (hl_lua_source_is_stdlib): load it by an
     * explicit "./" path instead, which names the same file. */
    char entry_path[4096];
    const char *load_name = filename;
    if (strncmp(filename, "hull.", 5) == 0) {
        int n = snprintf(entry_path, sizeof entry_path, "./%s", filename);
        if (n < 0 || (size_t)n >= sizeof entry_path) {
            log_error("[hull:c] entry path too long: %s", filename);
            return -1;
        }
        load_name = entry_path;
    }
    int load_rc;
    const char *ebase = strrchr(filename, '/');
    ebase = ebase ? ebase + 1 : filename;
    const HlEntry *ov = hl_vfs_overlay_find(ebase);
    if (ov) {
        /* The pipeline generation's entry shadows the file (shared/
         * generation.h): its checked bytes run under the file's name, and
         * the file is never read. */
        char chunk[4096 + 2];
        snprintf(chunk, sizeof chunk, "@%s", load_name);
        load_rc = luaL_loadbufferx(lua->L, (const char *)ov->data, ov->len,
                                   chunk, "t");
    } else if (hl_vfs_disk_gate_armed()) {
        /* --verify-sig: run the bytes that were signed - read once, checked,
         * loaded from memory (the startup check hashed the file; a reload by
         * name could see another one). */
        load_rc = lua_load_entry_checked(lua->L, load_name, filename);
    } else {
        load_rc = luaL_loadfilex(lua->L, load_name, "t");
    }
    if (load_rc != LUA_OK ||
        lua_pcall(lua->L, 0, LUA_MULTRET, 0) != LUA_OK) {
        hl_lua_dump_error(lua);
        return -1;
    }

    /* Reset scratch arena - startup module loads no longer needed */
    sh_arena_reset(lua->scratch);

    return 0;
}

int hl_lua_load_app(HlLua *lua, const char *filename)
{
    int rc = lua_load_app_impl(lua, filename);
    /* The top level has run: app.manifest() is closed (audit 44). */
    if (lua) lua->base.manifest_closed = 1;
    return rc;
}

/* Free an HlLuaRoute and everything it owns. Lives here, not in
 * routes.c: routes.c is in the composed HTTP bridge archive, while
 * the teardown that calls this is in the always-linked runtime. */
void hl_lua_route_destroy(HlLua *lua, HlLuaRoute *route)
{
    if (!route) return;
    if (route->multipart_config)
        hl_alloc_free(lua->base.alloc, route->multipart_config,
                      sizeof(KlHttpMultipartConfig));
    if (route->method)
        hl_alloc_free(lua->base.alloc, route->method, strlen(route->method) + 1);
    if (route->pattern)
        hl_alloc_free(lua->base.alloc, route->pattern, strlen(route->pattern) + 1);
    hl_alloc_free(lua->base.alloc, route, sizeof(HlLuaRoute));
}

void hl_lua_arm_entry(HlLua *lua)
{
    if (lua && lua->L) HL_LUA_ARM(lua, lua->L);
}

void hl_lua_free(HlLua *lua)
{
    if (!lua)
        return;
#ifdef HL_ENABLE_DB
    hl_db_budget_unbind(&lua->budget);   /* bound by every arm */
#endif

    /* The header snapshots of entries that never answered (audit 12: the
     * list was file-static and outlived every runtime). */
    hl_res_base_clear(&lua->res_bases);

    /* Spawned tasks that never got their loop turn. */
    hl_lua_tasks_free(lua);

    /* Cancel and free tracked timers - via async backend vtable. */
    {
        const HlAsyncBackend *be = hl_async_backend();
        for (size_t i = 0; i < lua->timer_count; i++) {
            HlLuaTimer *t = (HlLuaTimer *)lua->timers[i];
            if (t->timer_id > 0 && lua->base.async_ctx)
                be->timer_cancel(lua->base.async_ctx, (uint64_t)t->timer_id);
            hl_alloc_free(lua->base.alloc, t, sizeof(HlLuaTimer));
        }
    }
    if (lua->timers) {
        hl_alloc_free(lua->base.alloc, lua->timers,
                      lua->timer_cap * sizeof(void *));
        lua->timers = NULL;
        lua->timer_count = 0;
        lua->timer_cap = 0;
    }

    /* Free tracked route allocations (and per-route multipart configs
     * stashed by hl_lua_wire_routes_server). */
    for (size_t i = 0; i < lua->route_count; i++) {
        hl_lua_route_destroy(lua, (HlLuaRoute *)lua->routes[i]);
    }
    if (lua->routes) {
        hl_alloc_free(lua->base.alloc, lua->routes,
                      lua->route_cap * sizeof(void *));
        lua->routes = NULL;
        lua->route_count = 0;
        lua->route_cap = 0;
    }

    /* Free tracked WS route allocations */
    for (size_t i = 0; i < lua->ws_route_count; i++)
        hl_alloc_free(lua->base.alloc, lua->ws_routes[i],
                      sizeof(HlLuaWsRoute));
    if (lua->ws_routes) {
        hl_alloc_free(lua->base.alloc, lua->ws_routes,
                      lua->ws_route_cap * sizeof(void *));
        lua->ws_routes = NULL;
        lua->ws_route_count = 0;
        lua->ws_route_cap = 0;
    }

    /* Free tracked WS config allocations */
    for (size_t i = 0; i < lua->ws_cfg_count; i++)
        hl_alloc_free(lua->base.alloc, lua->ws_cfgs[i],
                      sizeof(KlWsServerConfig));
    if (lua->ws_cfgs) {
        hl_alloc_free(lua->base.alloc, lua->ws_cfgs,
                      lua->ws_cfg_cap * sizeof(void *));
        lua->ws_cfgs = NULL;
        lua->ws_cfg_count = 0;
        lua->ws_cfg_cap = 0;
    }

    /* Free tracked SSE route allocations */
    for (size_t i = 0; i < lua->sse_route_count; i++)
        hl_alloc_free(lua->base.alloc, lua->sse_routes[i],
                      sizeof(HlLuaSseRoute));
    if (lua->sse_routes) {
        hl_alloc_free(lua->base.alloc, lua->sse_routes,
                      lua->sse_route_cap * sizeof(void *));
        lua->sse_routes = NULL;
        lua->sse_route_count = 0;
        lua->sse_route_cap = 0;
    }

    /* Free WebSocket registry - HTTP-only; CLI builds never create one. */
#ifdef HL_ENABLE_HTTP_SERVER
    if (lua->base.ws_registry) {
        /* The finalizers lua_close runs below may still hold a conn: it
         * must read as closed, not reach the node freed here (audit 44). */
        hl_lua_ws_conns_release(lua);
        hl_http_ws_registry_free(lua->base.ws_registry);
        hl_alloc_free(lua->base.alloc, lua->base.ws_registry,
                      sizeof(HlWsRegistry));
        lua->base.ws_registry = NULL;
    }
#endif

    /* Mark runtime as dead before lua_close so UDF destroy callbacks
     * (fired by sqlite3_close) don't call luaL_unref on a dead state */
    lua->udf_runtime_alive = 0;

    /* The __gc finalizers lua_close runs are app code: they get one run's
     * budget and deadline, armed afresh (an earlier trip would otherwise
     * stop them all, and with the watch disarmed first a looping finalizer
     * under no instruction limit hung teardown for good; audit 22). The
     * watch is disarmed only after the close - the watchdog must be done
     * with it before its storage goes - as the worker VM does (audit 15). */
    if (lua->L) {
        /* Finalizers run at teardown: no wait or task may start (audit 29;
         * stop_async set it already on the serve paths, as hl_js_free sets
         * it itself). */
        lua->base.shutting_down = 1;
        HL_LUA_ARM(lua, lua->L);
        lua_close(lua->L);
        lua->L = NULL;
#ifdef HL_ENABLE_DB
        hl_db_budget_unbind(&lua->budget);   /* bound by that arm */
#endif
    }
    hl_run_watch_disarm(&lua->run_watch);
    if (lua->app_dir) {
        hl_alloc_free_const(lua->base.alloc, lua->app_dir, lua->app_dir_size);
        lua->app_dir = NULL;
        lua->app_dir_size = 0;
    }
    hl_arena_free(lua->base.alloc, lua->scratch);
    lua->scratch = NULL;
}

/* lua_pcall body: the state's traceback under the message at arg 1. */
static int dump_traceback_k(lua_State *L)
{
    const char *msg = lua_touserdata(L, 1);
    luaL_traceback(L, L, msg, 1);
    return 1;
}

void hl_lua_dump_error(HlLua *lua)
{
    if (!lua || !lua->L)
        return;

    /* Read without converting in place, and the traceback built under
     * lua_pcall: this runs outside any protected call, and an app top level
     * that raised error(42) aborted the process when the conversion or the
     * traceback's buffer ran out of memory (audit 51). */
    char ebuf[512];
    const char *msg = hl_lua_error_text(lua, lua->L, -1, ebuf, sizeof ebuf);
    log_error("[hull:c] lua error: %s", msg);

    if (lua_checkstack(lua->L, 3)) {
        lua_pushcfunction(lua->L, dump_traceback_k);
        lua_pushlightuserdata(lua->L, ebuf);
        if (lua_pcall(lua->L, 1, 1, 0) == LUA_OK &&
            lua_type(lua->L, -1) == LUA_TSTRING)
            log_error("[hull:c] %s", lua_tostring(lua->L, -1));
        lua_pop(lua->L, 1); /* pop traceback (or the error building it) */
    }
    lua_pop(lua->L, 1); /* pop original error message */
}

/* ── Vtable adapters ───────────────────────────────────────────────── */

static int vt_lua_init(HlRuntime *rt, const void *config)
{
    return hl_lua_init((HlLua *)rt, (const HlLuaConfig *)config);
}

static int vt_lua_load_app(HlRuntime *rt, const char *filename)
{
    return hl_lua_load_app((HlLua *)rt, filename);
}

#ifdef HL_ENABLE_HTTP_SERVER
static int vt_lua_wire_routes_server(HlRuntime *rt, KlHttpServer *server,
                                      void *(*alloc_fn)(size_t))
{
    return hl_lua_wire_routes_server((HlLua *)rt, server, alloc_fn);
}
#else
/* CLI-only build placeholder (see vt_js equivalent). */
static int vt_lua_wire_routes_server(HlRuntime *rt, KlHttpServer *server,
                                      void *(*alloc_fn)(size_t))
{
    (void)rt; (void)server; (void)alloc_fn;
    return -1;
}
#endif

static int vt_lua_extract_manifest(HlRuntime *rt, HlManifest *out)
{
    HlLua *lua = (HlLua *)rt;
    /* Protected: this runs on the main state with no protected frame and no
     * panic handler, so an out-of-memory raise part-way aborted the process
     * (audit 51). -2: the extraction raised (logged, `out` zeroed). */
    return hl_manifest_extract_lua_protected(lua->L, out, lua->base.alloc);
}

/* The declared manifest as JSON - for --verify-sig's policy check - made in
 * C from the stored table (manifest_json.c), exactly as the build makes the
 * JSON it signs. The Lua json.encode used before is app-replaceable. */
static int vt_lua_manifest_json(HlRuntime *rt, char **out, size_t *out_len)
{
    HlLua *lua = (HlLua *)rt;
    lua_State *L = lua->L;
    *out = NULL;
    *out_len = 0;
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_manifest");
    int has = lua_istable(L, -1);
    lua_pop(L, 1);
    if (!has) return 0;
    return hl_lua_manifest_json(L, out, out_len);
}

/* Walk __hull_route_defs in the Lua registry, calling cb for each entry. */
static void vt_lua_enumerate_routes(HlRuntime *rt, HlRouteCb cb, void *user)
{
    if (!cb) return;
    HlLua *lua = (HlLua *)rt;
    lua_State *L = lua->L;
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_route_defs");
    if (!lua_isnil(L, -1)) {
        int count = (int)luaL_len(L, -1);
        for (int i = 1; i <= count; i++) {
            lua_rawgeti(L, -1, i);
            lua_getfield(L, -1, "method");
            const char *method = lua_tostring(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, -1, "pattern");
            const char *pattern = lua_tostring(L, -1);
            lua_pop(L, 1);
            cb(user, method, pattern);
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
}

/* Walk __hull_middleware (pre) + __hull_post_middleware (post). */
static void vt_lua_enumerate_middleware(HlRuntime *rt, HlMiddlewareCb cb, void *user)
{
    if (!cb) return;
    HlLua *lua = (HlLua *)rt;
    lua_State *L = lua->L;

    static const struct { const char *key; const char *phase; } phases[] = {
        { "__hull_middleware",      "pre"  },
        { "__hull_post_middleware", "post" },
    };
    for (size_t p = 0; p < sizeof(phases)/sizeof(phases[0]); p++) {
        lua_getfield(L, LUA_REGISTRYINDEX, phases[p].key);
        if (!lua_isnil(L, -1)) {
            int count = (int)luaL_len(L, -1);
            for (int i = 1; i <= count; i++) {
                lua_rawgeti(L, -1, i);
                lua_getfield(L, -1, "method");
                const char *method = lua_tostring(L, -1);
                lua_pop(L, 1);
                lua_getfield(L, -1, "pattern");
                const char *pattern = lua_tostring(L, -1);
                lua_pop(L, 1);
                cb(user, method, pattern, phases[p].phase);
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    }
}

#ifdef HL_ENABLE_HTTP_SERVER
static int vt_lua_has_main(HlRuntime *rt);

static int vt_lua_test_setup(HlRuntime *rt, KlHttpRouter *router)
{
    HlLua *lua = (HlLua *)rt;
    /* A CLI app (app.main, no routes) has nothing to wire: its tests use
     * test.run_main. Routes, when there are any, are wired as before. */
    lua_getfield(lua->L, LUA_REGISTRYINDEX, "__hull_route_defs");
    int routes = lua_istable(lua->L, -1) && lua_rawlen(lua->L, -1) > 0;
    lua_pop(lua->L, 1);
    if (routes || !vt_lua_has_main(rt)) {
        if (hl_lua_wire_routes(lua, router) != 0)
            return -1;
    }
    hl_lua_test_register(lua->L, router, lua);
    return 0;
}
#else
static int vt_lua_test_setup(HlRuntime *rt, KlHttpRouter *router)
{
    (void)rt; (void)router;
    return -1;
}
#endif

static int vt_lua_run_test_file(HlRuntime *rt, const char *file_path,
                                HlTestCaseResult *results, int max_results,
                                int *file_total, int *file_passed, int *file_failed,
                                const char **load_err)
{
#ifdef HL_ENABLE_HTTP_SERVER
    HlLua *lua = (HlLua *)rt;
    hl_lua_test_clear(lua->L);
    /* Loading a test file runs its top level: an entry of its own (budget
     * and wall-clock deadline), not the tail of the last file's last case. */
    HL_LUA_ARM(lua, lua->L);
    /* A test file is app code. Under a relative app directory named "hull.*"
     * (`hull test hull.evil`) its path - and so luaL_loadfilex's chunkname,
     * "@hull.evil/tests/test_x.lua" - started "hull.", which is how the
     * stdlib is recognised (hl_lua_source_is_stdlib): the file read _hull_*
     * tables and required hull._template (audit 42). Load it by an explicit
     * "./" path, which names the same file, as the entry loader does. */
    char test_path[4096];
    const char *load_name = file_path;
    if (strncmp(file_path, "hull.", 5) == 0) {
        int n = snprintf(test_path, sizeof test_path, "./%s", file_path);
        if (n < 0 || (size_t)n >= sizeof test_path) {
            if (load_err) *load_err = "test file path too long";
            return -1;
        }
        load_name = test_path;
    }
    if (luaL_loadfilex(lua->L, load_name, "t") != LUA_OK ||   /* text only */
        lua_pcall(lua->L, 0, LUA_MULTRET, 0) != LUA_OK) {
        /* Copied out, never converted in place: a test file's top level
         * that raised error(42) is read outside any protected call (audit
         * 51), and the popped string is not ours to hand out. */
        static _Thread_local char lerr[1024];
        const char *err = hl_lua_error_text(lua, lua->L, -1, lerr, sizeof lerr);
        if (load_err) *load_err = err;
        lua_pop(lua->L, 1);
        return -1;
    }
    /* hl_lua_test_run unconditionally writes to file_total/passed/failed.
     * The shared runner always passes non-NULL pointers; cppcheck CTU
     * traces it via the vtable so the deref is provably safe. */
    hl_lua_test_run(lua->L, file_total, file_passed, file_failed,
                    NULL, results, max_results);
    return 0;
#else
    (void)rt; (void)file_path; (void)results; (void)max_results;
    (void)file_total; (void)file_passed; (void)file_failed;
    if (load_err) *load_err = "test runner unavailable on HTTP=0 builds";
    return -1;
#endif
}

static void vt_lua_destroy(HlRuntime *rt)
{
    hl_lua_free((HlLua *)rt);
}

/* ── CLI mode (app.main) ───────────────────────────────────────────────
 *
 * Methods that get pushed onto ctx.stdin / ctx.stdout / ctx.stderr.
 * They capture the stream identifier (0/1/2) as an upvalue and call
 * the corresponding libc FILE*. Methods accept `self` as the first
 * argument (so callers can use `ctx.stdout:write(s)`) but ignore it.
 */

static FILE *cli_stream(lua_State *L)
{
    int s = (int)lua_tointeger(L, lua_upvalueindex(1));
    switch (s) {
    case 0: return stdin;
    case 1: return stdout;
    case 2: return stderr;
    default: return NULL;
    }
}

/* stdin is the user's time, not the run's work: every read app.main's
 * ctx.stdin does is excluded from the binding dispatcher's measured charge
 * (shared/dispatch_meter.h). Only the stdio call is bracketed - nothing in
 * it raises, so the bracket always closes. */
static size_t cli_fread(void *buf, size_t sz, size_t n, FILE *f)
{
    uint64_t mx = hl_meter_exclude_begin();
    size_t r = fread(buf, sz, n, f);
    hl_meter_exclude_end(mx);
    return r;
}

static int cli_fgetc(FILE *f)
{
    uint64_t mx = hl_meter_exclude_begin();
    int c = fgetc(f);
    hl_meter_exclude_end(mx);
    return c;
}

static int cli_stdin_read(lua_State *L)
{
    FILE *f = cli_stream(L);
    if (!f) return luaL_error(L, "invalid stream");

    /* A blocking read with no deadline: fine for a CLI, whose app.main
     * holds nothing else up, but a ctx kept past main and read from a
     * request handler, a timer or a task held the event loop until the
     * terminal or the pipe answered (audit 41). Only app.main's own runs
     * may read. */
    HlLua *lua = get_hl_lua_from_L(L);
    if (!lua || !lua->cli_main_co || lua->active_co != lua->cli_main_co)
        return luaL_error(L, "ctx.stdin:read() is only available in app.main's "
                             "own code (it blocks the event loop)");
    lua_hlwork(L, HL_WORK_CLI_FLUSH_UNITS, 0);

    /* Accept "*l" (line, no newline), "*a" (all), or a positive integer
     * count of bytes. Default (no arg) → "*l". */
    const char *fmt = "*l";
    lua_Integer nbytes = 0;
    int want_bytes = 0;

    int top = lua_gettop(L);
    if (top >= 2 && !lua_isnil(L, 2)) {
        if (lua_isnumber(L, 2)) {
            nbytes = lua_tointeger(L, 2);
            if (nbytes < 0) return luaL_error(L, "read: negative byte count");
            want_bytes = 1;
        } else {
            fmt = luaL_checkstring(L, 2);
        }
    }

    if (want_bytes) {
        if (nbytes == 0) { lua_pushliteral(L, ""); return 1; }
        luaL_Buffer b;
        char *buf = luaL_buffinitsize(L, &b, (size_t)nbytes);
        size_t n = cli_fread(buf, 1, (size_t)nbytes, f);
        luaL_pushresultsize(&b, n);
        if (n == 0 && feof(f)) {
            lua_pop(L, 1);
            lua_pushnil(L);
        }
        return 1;
    }

    if (strcmp(fmt, "*a") == 0 || strcmp(fmt, "a") == 0) {
        luaL_Buffer b;
        luaL_buffinit(L, &b);
        char chunk[4096];
        size_t n;
        while ((n = cli_fread(chunk, 1, sizeof(chunk), f)) > 0)
            luaL_addlstring(&b, chunk, n);
        luaL_pushresult(&b);
        return 1;
    }

    if (strcmp(fmt, "*l") == 0 || strcmp(fmt, "l") == 0) {
        luaL_Buffer b;
        luaL_buffinit(L, &b);
        int got = 0;
        for (;;) {
            int c = cli_fgetc(f);
            if (c == EOF) break;
            got = 1;
            if (c == '\n') break;
            char ch = (char)c;
            luaL_addlstring(&b, &ch, 1);
        }
        luaL_pushresult(&b);
        if (!got) { lua_pop(L, 1); lua_pushnil(L); }
        return 1;
    }

    return luaL_error(L, "read: unsupported format '%s' (use '*l', '*a', or n bytes)", fmt);
}

/* ctx.stdin:read_secret(prompt?) (platform gap 4): one line with echo off
 * when stdin is a terminal (the prompt on stderr), as getpass reads a
 * password; from a pipe, one line as read() takes it, no prompt. nil at end
 * of input. Raises when a SIGINT / SIGTERM arrives while it waits - echo is
 * back on by then - and past HL_STDIN_SECRET_MAX bytes. The line is copied
 * into a string and the buffer scrubbed. */
static int cli_secret_stopped(void *ud)
{
    return hl_main_signal_count() != *(const int *)ud;
}

/* lua_pcall body: the line as a string (its allocation may raise). */
static int cli_secret_push_k(lua_State *L)
{
    const char *buf = lua_touserdata(L, 1);
    lua_pushlstring(L, buf, (size_t)lua_tointeger(L, 2));
    return 1;
}

static int cli_stdin_read_secret(lua_State *L)
{
    HlLua *lua = get_hl_lua_from_L(L);
    if (!lua || !lua->cli_main_co || lua->active_co != lua->cli_main_co)
        return luaL_error(L, "ctx.stdin:read_secret() is only available in "
                             "app.main's own code (it blocks the event loop)");
    const char *prompt = luaL_optstring(L, 2, NULL);
    /* The prompt is written as cli_writer_write writes (audit 50: a floor
     * only, whatever its length). */
    uint64_t u = HL_WORK_CLI_FLUSH_UNITS +
                 (prompt ? hl_work_bytes_units((uint64_t)strlen(prompt)) : 0);
    lua_hlwork(L, u > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)u, 0);
    /* A VM box, so a raise below frees it with the VM (malloc leaked it). */
    char *buf = lua_newuserdatauv(L, HL_STDIN_SECRET_MAX, 0);
    int start = hl_main_signal_count();
    size_t n = 0;
    int rc = hl_stdin_read_secret(prompt, buf, HL_STDIN_SECRET_MAX, &n,
                                  cli_secret_stopped, &start);
    /* The string is made under a pcall, so the buffer is scrubbed before an
     * out-of-memory raise leaves it to the collector (audit 50). */
    int prc = LUA_OK;
    if (rc == HL_STDIN_SECRET_OK) {
        lua_pushcfunction(L, cli_secret_push_k);
        lua_pushlightuserdata(L, buf);
        lua_pushinteger(L, (lua_Integer)n);
        prc = lua_pcall(L, 2, 1, 0);
    }
    hl_secure_zero(buf, HL_STDIN_SECRET_MAX);
    if (prc != LUA_OK) return lua_error(L);
    switch (rc) {
    case HL_STDIN_SECRET_OK:          return 1;
    case HL_STDIN_SECRET_EOF:         lua_pushnil(L); return 1;
    case HL_STDIN_SECRET_INTERRUPTED: return luaL_error(L, "ctx.stdin:read_secret: interrupted");
    case HL_STDIN_SECRET_TOO_LONG:    return luaL_error(L, "ctx.stdin:read_secret: "
                                                        "line longer than %d bytes",
                                                        HL_STDIN_SECRET_MAX);
    default:                          return luaL_error(L, "ctx.stdin:read_secret: "
                                                        "read failed");
    }
}

static int cli_writer_write(lua_State *L)
{
    FILE *f = cli_stream(L);
    if (!f) return luaL_error(L, "invalid stream");
    int top = lua_gettop(L);
    for (int i = 2; i <= top; i++) {  /* arg 1 is self */
        size_t n = 0;
        const char *s = luaL_checklstring(L, i, &n);
        /* Charged before the copy (audit 41: uncharged, 1 MiB writes into
         * a pipe ran ~400 s on a 10M budget, and a ctx kept past app.main
         * reaches request handlers). */
        uint64_t u = HL_WORK_CALL_UNITS + hl_work_bytes_units((uint64_t)n);
        lua_hlwork(L, u > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)u, 0);
        if (n && fwrite(s, 1, n, f) != n)
            return luaL_error(L, "write failed");
    }
    return 0;
}

static int cli_writer_flush(lua_State *L)
{
    FILE *f = cli_stream(L);
    lua_hlwork(L, HL_WORK_CLI_FLUSH_UNITS, 0);   /* a write syscall (audit 41) */
    if (f) fflush(f);
    return 0;
}

static int cli_stdin_close(lua_State *L)
{
    /* No-op: closing stdin should not propagate to other readers. */
    (void)L;
    return 0;
}

/* Build a stream table with the given methods, capturing `stream_id`
 * as an upvalue. Leaves the table on top of the Lua stack. */
static void cli_push_stream(lua_State *L, int stream_id,
                             const luaL_Reg *methods)
{
    lua_newtable(L);
    for (const luaL_Reg *m = methods; m->name; m++) {
        lua_pushinteger(L, stream_id);
        hl_lua_pushcclosure(L, m->func, 1);
        lua_setfield(L, -2, m->name);
    }
}

static const luaL_Reg cli_stdin_methods[]  = {
    { "read",  cli_stdin_read  },
    { "read_secret", cli_stdin_read_secret },
    { "close", cli_stdin_close },
    { NULL, NULL }
};
static const luaL_Reg cli_writer_methods[] = {
    { "write", cli_writer_write },
    { "flush", cli_writer_flush },
    { NULL, NULL }
};

/* ── test.run_main's streams (runtime/lua/mod_test.c) ──────────────────
 *
 * The same methods over a capture table instead of the process's stdio:
 * upvalue 1 is the stream id (0/1/2), upvalue 2 the capture table
 * { out = {chunks}, err = {chunks}, input = "...", pos = n } that
 * hl_lua_test_run_main reads back. Writes are charged as the stdio
 * writers' are; the chunks live on the VM heap, under its limit. The table
 * is reachable only through these closures' upvalues (no debug library). */
static int cli_cap_write(lua_State *L)
{
    int s = (int)lua_tointeger(L, lua_upvalueindex(1));
    int top = lua_gettop(L);
    for (int i = 2; i <= top; i++) {  /* arg 1 is self */
        size_t n = 0;
        (void)luaL_checklstring(L, i, &n);
        uint64_t u = HL_WORK_CALL_UNITS + hl_work_bytes_units((uint64_t)n);
        lua_hlwork(L, u > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)u, 0);
        if (n == 0) continue;
        lua_pushstring(L, s == 2 ? "err" : "out");
        lua_rawget(L, lua_upvalueindex(2));
        if (!lua_istable(L, -1)) return luaL_error(L, "invalid stream");
        lua_pushvalue(L, i);
        lua_rawseti(L, -2, (lua_Integer)lua_rawlen(L, -2) + 1);
        lua_pop(L, 1);
    }
    return 0;
}

static int cli_cap_flush(lua_State *L)
{
    lua_hlwork(L, HL_WORK_CLI_FLUSH_UNITS, 0);
    return 0;
}

static int cli_cap_read(lua_State *L)
{
    /* As cli_stdin_read: only app.main's own runs read. */
    HlLua *lua = get_hl_lua_from_L(L);
    if (!lua || !lua->cli_main_co || lua->active_co != lua->cli_main_co)
        return luaL_error(L, "ctx.stdin:read() is only available in app.main's "
                             "own code (it blocks the event loop)");
    lua_hlwork(L, HL_WORK_CLI_FLUSH_UNITS, 0);

    const char *fmt = "*l";
    lua_Integer nbytes = 0;
    int want_bytes = 0;
    if (lua_gettop(L) >= 2 && !lua_isnil(L, 2)) {
        if (lua_isnumber(L, 2)) {
            nbytes = lua_tointeger(L, 2);
            if (nbytes < 0) return luaL_error(L, "read: negative byte count");
            want_bytes = 1;
        } else {
            fmt = luaL_checkstring(L, 2);
        }
    }

    int cap = lua_upvalueindex(2);
    lua_pushliteral(L, "input");
    lua_rawget(L, cap);
    size_t len = 0;
    const char *in = lua_type(L, -1) == LUA_TSTRING ? lua_tolstring(L, -1, &len)
                                                     : NULL;
    lua_pushliteral(L, "pos");
    lua_rawget(L, cap);
    lua_Integer pos = lua_tointeger(L, -1);
    lua_pop(L, 1);
    if (!in) { in = ""; len = 0; }
    if (pos < 0 || (size_t)pos > len) pos = (lua_Integer)len;
    size_t avail = len - (size_t)pos;
    const char *p = in + pos;

    size_t take;
    int got;
    size_t skip = 0;   /* the newline a line read consumes */
    if (want_bytes) {
        if (nbytes == 0) { lua_pushliteral(L, ""); return 1; }
        take = (uint64_t)nbytes < (uint64_t)avail ? (size_t)nbytes : avail;
        got = take > 0;
    } else if (strcmp(fmt, "*a") == 0 || strcmp(fmt, "a") == 0) {
        take = avail;
        got = 1;                       /* "*a" at EOF is "", as stdio's */
    } else if (strcmp(fmt, "*l") == 0 || strcmp(fmt, "l") == 0) {
        const char *nl = avail ? memchr(p, '\n', avail) : NULL;
        take = nl ? (size_t)(nl - p) : avail;
        skip = nl ? 1 : 0;
        got = avail > 0;
    } else {
        return luaL_error(L, "read: unsupported format '%s' (use '*l', '*a', "
                             "or n bytes)", fmt);
    }

    if (!got) lua_pushnil(L);
    else lua_pushlstring(L, p, take);
    lua_pushliteral(L, "pos");
    lua_pushinteger(L, pos + (lua_Integer)(take + skip));
    lua_rawset(L, cap);
    return 1;
}

/* test.run_main's read_secret: opts.stdin is no terminal, so one line as
 * read() takes it, the prompt ignored - what the real one does from a pipe. */
static int cli_cap_read_secret(lua_State *L)
{
    lua_settop(L, 1);
    return cli_cap_read(L);
}

static const luaL_Reg cli_cap_stdin_methods[] = {
    { "read",  cli_cap_read    },
    { "read_secret", cli_cap_read_secret },
    { "close", cli_stdin_close },
    { NULL, NULL }
};
static const luaL_Reg cli_cap_writer_methods[] = {
    { "write", cli_cap_write },
    { "flush", cli_cap_flush },
    { NULL, NULL }
};

/* As cli_push_stream, over the capture table at absolute index @p cap. */
static void cli_push_cap_stream(lua_State *L, int stream_id, int cap,
                                const luaL_Reg *methods)
{
    lua_newtable(L);
    for (const luaL_Reg *m = methods; m->name; m++) {
        lua_pushinteger(L, stream_id);
        lua_pushvalue(L, cap);
        hl_lua_pushcclosure(L, m->func, 2);
        lua_setfield(L, -2, m->name);
    }
}

static int vt_lua_has_main(HlRuntime *rt)
{
    if (!rt) return 0;
    HlLua *lua = (HlLua *)rt;
    if (!lua->L) return 0;
    lua_getfield(lua->L, LUA_REGISTRYINDEX, "__hull_main");
    int has = !lua_isnil(lua->L, -1);
    lua_pop(lua->L, 1);
    return has;
}

/* True iff any route/middleware/timer/ws/sse handler has been
 * registered. Matches the set of registry keys populated by the
 * app.get/use/every/ws/sse registration helpers in mod_app.c. */
static int vt_lua_has_server_handlers(HlRuntime *rt)
{
    if (!rt) return 0;
    HlLua *lua = (HlLua *)rt;
    if (!lua->L) return 0;
    static const char *keys[] = {
        "__hull_route_defs", "__hull_middleware", "__hull_post_middleware",
        "__hull_timer_defs", "__hull_ws_defs", "__hull_sse_defs",
        NULL
    };
    for (int i = 0; keys[i]; i++) {
        lua_getfield(lua->L, LUA_REGISTRYINDEX, keys[i]);
        int present = lua_istable(lua->L, -1) && luaL_len(lua->L, -1) > 0;
        lua_pop(lua->L, 1);
        if (present) return 1;
    }
    return 0;
}

/* One app.main invocation: the real runner's (vt_lua_run_main) or a test's
 * (hl_lua_test_run_main, test.run_main). The two differ only in where ctx's
 * streams and env come from, where the runner's own messages go, and how the
 * loop is driven while main waits. */
typedef struct HlLuaMainRun {
    /* The real runner: argv, the env allowlist (values from getenv). */
    int                argc;
    char             **argv;
    const char *const *env;
    /* test.run_main: ctx's args, the capture table and the env table are
     * these absolute indices of @c from's stack (0 = absent); the loop runs
     * until main ends or @c timeout_ms passes (0 = no bound). */
    int                test;
    int                args_idx, cap_idx, env_idx;
    uint32_t           timeout_ms;
    int64_t            case_used;   /* the calling case's count so far */
    lua_State         *from;        /* the resumer */
    /* out (test): instructions main's stretches used in all, whether the
     * wait was given up (timed out / over budget), and the message the real
     * runner would have printed (main's error, a non-numeric return). */
    int64_t            used;
    int                gave_up;     /* 1 timed out, 2 over the case's budget */
    char               msg[512];
} HlLuaMainRun;

/* A message the real runner prints on stderr; a test's run keeps it for
 * its captured stderr. */
static void main_report(HlLuaMainRun *r, const char *prefix, const char *arg)
{
    if (r && r->test) {
        snprintf(r->msg, sizeof r->msg, "%s%s", prefix, arg);
        return;
    }
    hl_eprintf_line("%s%s", prefix, arg);
}

/* Coerce the value on top of `co`'s stack to an exit code in [0..255]. */
static int lua_coerce_exit_code(lua_State *co, HlLuaMainRun *r)
{
    int t = lua_type(co, -1);
    if (t == LUA_TNONE || t == LUA_TNIL) return 0;
    if (t == LUA_TNUMBER) {
        if (lua_isinteger(co, -1)) {
            lua_Integer i = lua_tointeger(co, -1);
            if (i < 0) i = 0;
            if (i > 255) i = i & 0xff;
            return (int)i;
        }
        /* A float: NaN, an infinity or a value past int's range made the
         * cast undefined behaviour. Clamped like the integer case. */
        lua_Number d = lua_tonumber(co, -1);
        if (!(d > 0)) return 0;             /* negative, zero or NaN */
        if (d >= 2147483647.0) return 255;  /* huge or +inf */
        return ((int)d) & 0xff;
    }
    const char *s = lua_tostring(co, -1);
    main_report(r, "[hull:main] non-numeric return: ",
                s ? s : "(unprintable)");
    return 1;
}

/* lua_pcall body: hull._running (how many hull.async tasks are live) into
 * the lua_Integer whose address is arg 1. Read raw and protected: done
 * unprotected on the main state, an app that replaced the `hull` global
 * with a table whose __index raises reached lua_atpanic and aborted
 * instead of exiting with main's code. Read from the real table, not the
 * global, which the app can replace. */
static int run_main_running_k(lua_State *L)
{
    lua_Integer *out = (lua_Integer *)lua_touserdata(L, 1);
    /* The real hull table (the `hull` global is app code's read-only view
     * of it since audit 43): registry._LOADED["hull.hull"]. */
    lua_getfield(L, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);
    if (!lua_istable(L, -1)) return 0;
    lua_pushliteral(L, "hull.hull");
    lua_rawget(L, -2);
    if (lua_istable(L, -1)) {
        lua_pushliteral(L, "_running");
        lua_rawget(L, -2);
        if (lua_isinteger(L, -1)) *out = lua_tointeger(L, -1);
    }
    return 0;
}

/* ── app.main's interrupt (shared/main_signal.h, platform gap 7) ─────────
 *
 * ctx.interrupted()      -> nil, or "SIGINT" / "SIGTERM" once one arrived
 * ctx.on_interrupt(fn)   -> register ONE callback, fn(name); nil clears it
 *
 * The signal is delivered on the loop thread as a run of its own
 * (vt_lua_main_interrupt): the callback runs in a fresh coroutine with the
 * budget, deadline and stale-transaction guard a hull._task gets, and may
 * wait (hull.sleep, http.fetch) like any entry. Main itself is not woken:
 * a main parked on a long hull.sleep sees the interrupt at its next
 * ctx.interrupted() poll, so poll between short waits. Either call marks
 * main as registered, which is what earns it the grace - a main that never
 * asked is ended at once. */
static int cli_interrupted(lua_State *L)
{
    HlLua *lua = get_hl_lua_from_L(L);
    if (!lua) return luaL_error(L, "ctx.interrupted(): no runtime");
    lua->main_sig_watched = 1;
    if (lua->main_sig) lua_pushstring(L, hl_main_signal_name(lua->main_sig));
    else lua_pushnil(L);
    return 1;
}

static int cli_on_interrupt(lua_State *L)
{
    HlLua *lua = get_hl_lua_from_L(L);
    if (!lua) return luaL_error(L, "ctx.on_interrupt(): no runtime");
    /* ctx.on_interrupt(fn) and ctx:on_interrupt(fn) both work. */
    int a = lua_istable(L, 1) ? 2 : 1;
    if (!lua_isnoneornil(L, a) && !lua_isfunction(L, a))
        return luaL_argerror(L, a, "function or nil expected");
    if (lua->main_sig_ref != LUA_NOREF) {
        luaL_unref(L, LUA_REGISTRYINDEX, lua->main_sig_ref);
        lua->main_sig_ref = LUA_NOREF;
    }
    if (lua_isfunction(L, a)) {
        lua_pushvalue(L, a);
        lua->main_sig_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    }
    lua->main_sig_watched = 1;
    return 0;
}

static const luaL_Reg cli_signal_methods[] = {
    { "interrupted",  cli_interrupted  },
    { "on_interrupt", cli_on_interrupt },
    { NULL, NULL }
};

/* The callback's coroutine, under lua_pcall (lua_newthread and luaL_ref
 * allocate, and this runs from a loop callback with no handler above). */
typedef struct {
    int         fn_ref;
    const char *name;
    int         co_ref;
    lua_State  *co;
} HlLuaSigPrep;

static int main_sig_prepare_k(lua_State *L)
{
    HlLuaSigPrep *p = (HlLuaSigPrep *)lua_touserdata(L, 1);
    lua_State *co = lua_newthread(L);
    p->co_ref = luaL_ref(L, LUA_REGISTRYINDEX);   /* pops the thread */
    p->co = co;
    if (!lua_checkstack(co, 2))
        return luaL_error(L, "not enough memory");
    lua_rawgeti(co, LUA_REGISTRYINDEX, p->fn_ref);
    lua_pushstring(co, p->name);
    return 0;
}

static int vt_lua_main_interrupt_impl(HlRuntime *rt, int sig);
typedef struct { HlRuntime *rt; int sig; int handled; } lua_main_interrupt_vmt_args;
static void vt_lua_main_interrupt_vmt_job(void *ud)
{
    lua_main_interrupt_vmt_args *a = (lua_main_interrupt_vmt_args *)ud;
    a->handled = vt_lua_main_interrupt_impl(a->rt, a->sig);
}

/* HlRuntimeVtable.main_interrupt: the runtime's half of the design above. */
static int vt_lua_main_interrupt(HlRuntime *rt, int sig)
{
    HlVmThread *vmt = rt ? rt->vm_thread : NULL;
    if (vmt && !hl_vmt_on_vm_thread(vmt)) {
        lua_main_interrupt_vmt_args a = { rt, sig, 0 };
        (void)hl_vmt_run(vmt, vt_lua_main_interrupt_vmt_job, &a, NULL, NULL);
        return a.handled;
    }
    return vt_lua_main_interrupt_impl(rt, sig);
}

static int vt_lua_main_interrupt_impl(HlRuntime *rt, int sig)
{
    HlLua *lua = (HlLua *)rt;
    if (!lua || !lua->L || !lua->cli_main_co) return 0;
    lua_State *L = lua->L;
    lua->main_sig = sig;
    int handled = lua->main_sig_watched;
    if (lua->main_sig_ref == LUA_NOREF) return handled;

    HlLuaSigPrep prep = { lua->main_sig_ref, hl_main_signal_name(sig), LUA_NOREF, NULL };
    if (!lua_checkstack(L, 3)) {
        log_error("[hull:main] interrupt handler: out of stack");
        return handled;
    }
    lua_pushcfunction(L, main_sig_prepare_k);
    lua_pushlightuserdata(L, &prep);
    if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
        lua_pop(L, 1);
        if (prep.co_ref != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, prep.co_ref);
        log_error("[hull:main] interrupt handler: out of memory");
        return handled;
    }
    lua_State *co = prep.co;

    /* A run of its own, as hull._task's fire (async.c): nothing of main's
     * stretch is active, and what this clobbers is put back after. */
    lua_State      *save_co         = lua->active_co;
    int             save_thread_ref = lua->active_thread_ref;
    KlHttpConn     *save_conn       = lua->active_conn;
    KlHttpRequest  *save_req        = lua->active_req;
    void           *save_timer      = lua->active_timer;
    struct HlReqLife *save_oc_life = lua->active_life;
    void          (*save_oc)(struct HlLua *, void *) = lua->active_on_complete;
    void           *save_oc_ctx     = lua->active_on_complete_ctx;
    HlLuaBudget     save_budget     = lua->budget;
    uint64_t        save_deadline   = hl_run_watch_save(&lua->run_watch);
#ifdef HL_ENABLE_DB
    HlDbBudgetBinding save_db_budget = hl_db_budget_current();
#endif
    lua->active_co              = co;
    lua->active_thread_ref      = prep.co_ref;
    lua->active_conn            = NULL;
    lua->active_req             = NULL;
    lua->active_timer           = NULL;
    lua->active_on_complete     = NULL;
    lua->active_life            = NULL;
    lua->active_on_complete_ctx = NULL;

    hl_db_registry_guard_stale_txns(lua->base.db_registry);
    HL_LUA_ARM(lua, co);
    int nres = 0;
    int st = lua_resume(co, L, 1, &nres);
    st = hl_lua_resume_status(co, L, st);
    hl_db_registry_guard_stale_txns(lua->base.db_registry);

    if (st == LUA_OK) {
        luaL_unref(L, LUA_REGISTRYINDEX, prep.co_ref);
    } else if (st == LUA_YIELD) {
        /* Parked on a Hull op: hl_lua_async_resume owns the ref now. */
    } else {
        char ebuf[512];
        log_error("[hull:main] interrupt handler error: %s",
                  hl_lua_error_text(lua, co, -1, ebuf, sizeof(ebuf)));
        luaL_unref(L, LUA_REGISTRYINDEX, prep.co_ref);
    }

    lua->active_co              = save_co;
    lua->active_thread_ref      = save_thread_ref;
    lua->active_conn            = save_conn;
    lua->active_req             = save_req;
    lua->active_timer           = save_timer;
    lua->active_on_complete     = save_oc;
    lua->active_life            = save_oc_life;
    lua->active_on_complete_ctx = save_oc_ctx;
    lua->budget                 = save_budget;
    hl_run_watch_restore(&lua->run_watch, save_deadline);
#ifdef HL_ENABLE_DB
    hl_db_budget_restore(save_db_budget);
#endif
    return 1;
}

/* main's coroutine, main itself and its ctx table, under lua_pcall
 * (lua_main_run, audit 9 L2). Arguments: the HlLuaMainPrep, then - for
 * test.run_main - the args table, the capture table and the env table
 * (nils for the real runner). Returns main and ctx. */
typedef struct {
    const HlLuaMainRun *r;
    lua_State          *co;
    int                 ref;
} HlLuaMainPrep;

static int main_prepare_k(lua_State *L)
{
    HlLuaMainPrep *p = (HlLuaMainPrep *)lua_touserdata(L, 1);
    const HlLuaMainRun *r = p->r;
    lua_settop(L, 4);                   /* 2 args, 3 capture, 4 env */
    lua_State *co = lua_newthread(L);
    p->ref = luaL_ref(L, LUA_REGISTRYINDEX);
    p->co = co;
    if (!lua_checkstack(co, 4))
        return luaL_error(L, "not enough memory");
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_main");
    if (!lua_isfunction(L, -1))
        return luaL_error(L, "app.main is not a function");

    lua_newtable(L);                    /* ctx */

    lua_newtable(L);
    if (r->test) {
        /* Checked by hl_lua_test_run_main: a sequence of strings. */
        if (lua_istable(L, 2)) {
            lua_Integer n = (lua_Integer)lua_rawlen(L, 2);
            for (lua_Integer i = 1; i <= n; i++) {
                lua_rawgeti(L, 2, i);
                lua_rawseti(L, -2, i);
            }
        }
    } else {
        for (int i = 0; i < r->argc; i++) {
            lua_pushstring(L, r->argv[i] ? r->argv[i] : "");
            lua_rawseti(L, -2, i + 1);
        }
    }
    lua_setfield(L, -2, "args");

    lua_newtable(L);
    if (r->test) {
        /* Checked by hl_lua_test_run_main: names the manifest allows,
         * string values. A test's ctx.env is exactly opts.env. */
        if (lua_istable(L, 4)) {
            lua_pushnil(L);
            while (lua_next(L, 4) != 0) {
                lua_pushvalue(L, -2);
                lua_insert(L, -2);
                lua_rawset(L, -4);
            }
        }
    } else if (r->env) {
        for (int i = 0; r->env[i]; i++) {
            const char *name = r->env[i];
            const char *val = getenv(name);
            if (val) {
                lua_pushstring(L, val);
                lua_setfield(L, -2, name);
            }
        }
    }
    lua_setfield(L, -2, "env");

    if (r->test && lua_istable(L, 3)) {
        cli_push_cap_stream(L, 0, 3, cli_cap_stdin_methods);
        lua_setfield(L, -2, "stdin");
        cli_push_cap_stream(L, 1, 3, cli_cap_writer_methods);
        lua_setfield(L, -2, "stdout");
        cli_push_cap_stream(L, 2, 3, cli_cap_writer_methods);
        lua_setfield(L, -2, "stderr");
    } else {
        cli_push_stream(L, 0, cli_stdin_methods);   lua_setfield(L, -2, "stdin");
        cli_push_stream(L, 1, cli_writer_methods);  lua_setfield(L, -2, "stdout");
        cli_push_stream(L, 2, cli_writer_methods);  lua_setfield(L, -2, "stderr");
    }
    for (const luaL_Reg *m = cli_signal_methods; m->name; m++) {
        hl_lua_pushcfunction(L, m->func);
        lua_setfield(L, -2, m->name);
    }
    return 2;
}

/* test.run_main's wait (run_until's predicate): each of main's resumes
 * re-arms the budget, so what a stretch used is taken off the budget here,
 * between ticks, and added up; the wait ends when main has, when the case's
 * budget is spent, or when the run's time bound passes. */
typedef struct {
    HlLua        *lua;
    lua_State    *co;
    HlLuaMainRun *r;
    uint64_t      deadline;    /* backend->monotonic_ms(); 0 = none */
    int           expired;     /* the wake timer at `deadline` fired */
} HlLuaMainWait;

/* A timer at the wait's deadline: the loop's tick is up to 100 ms, so a
 * shorter timeout went unnoticed while main finished within the tick
 * (audit 45). */
static void main_test_wait_expired(void *user)
{
    ((HlLuaMainWait *)user)->expired = 1;
}

/* Add what main's last stretch used to r->used, and start counting anew. */
static void main_test_take_used(HlLua *lua, HlLuaMainRun *r)
{
    int64_t u = lua->budget.used;
    r->used = u > INT64_MAX - r->used ? INT64_MAX : r->used + u;
    lua->budget.used = 0;
}

static int main_test_wait_done(void *user)
{
    HlLuaMainWait *w = (HlLuaMainWait *)user;
    HlLua *lua = w->lua;
    main_test_take_used(lua, w->r);
    if (lua->cli_main_co != w->co) return 1;            /* main ended */
    int64_t limit = lua->max_instructions;
    if (limit > 0 && (w->r->used >= limit - w->r->case_used ||
                      w->r->used > INT64_MAX - w->r->case_used)) {
        w->r->gave_up = 2;
        return 1;
    }
    if (w->expired ||
        (w->deadline && hl_async_backend()->monotonic_ms() >= w->deadline)) {
        w->r->gave_up = 1;
        return 1;
    }
    return 0;
}

/* Run app.main once (the real runner, or test.run_main). The exit code in
 * *exit_code_out; 0 when main returned, -1 when it could not start, raised,
 * or (test) was given up. */
static int lua_main_run(HlLua *lua, HlLuaMainRun *r, int *exit_code_out)
{
    lua_State *L = lua->L;
    lua_State *from = r->from ? r->from : L;
    *exit_code_out = 1;

    /* Wrap main in a coroutine so async ops (compute.async, gpu.async,
     * http.fetch, hull.sleep) can yield via the existing infrastructure.
     * The same machinery the HTTP dispatch uses applies here - only the
     * "what to do when the coroutine finally terminates" differs.
     *
     * The coroutine, main and its ctx table are made under one lua_pcall
     * (audit 9 L2), as hl_lua_entry_prepare does for the other entries:
     * built straight onto the not-yet-running coroutine, a memory error had
     * no handler and Lua aborted the process. */
    HlLuaMainPrep prep = { r, NULL, LUA_NOREF };
    if (!lua_checkstack(from, 6))
        return -1;
    lua->main_sig         = 0;
    lua->main_sig_ref     = LUA_NOREF;
    lua->main_sig_watched = 0;
    int base = lua_gettop(from);
    lua_pushcfunction(from, main_prepare_k);
    lua_pushlightuserdata(from, &prep);
    if (r->args_idx) lua_pushvalue(from, r->args_idx); else lua_pushnil(from);
    if (r->cap_idx)  lua_pushvalue(from, r->cap_idx);  else lua_pushnil(from);
    if (r->env_idx)  lua_pushvalue(from, r->env_idx);  else lua_pushnil(from);
    if (lua_pcall(from, 4, 2, 0) != LUA_OK) {
        char ebuf[256];
        main_report(r, "[hull:main] cannot start main: ",
                    hl_lua_error_text(lua, from, -1, ebuf, sizeof ebuf));
        lua_settop(from, base);
        if (prep.ref != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, prep.ref);
        return -1;
    }
    lua_State *co = prep.co;
    int co_ref = prep.ref;
    lua_xmove(from, co, 2);  /* co: [main_fn, ctx] */

    /* Set active state so async ops see the right coroutine/conn. */
    lua_State *saved_co       = lua->active_co;
    KlHttpConn   *saved_conn      = lua->active_conn;
    int       saved_thread_ref = lua->active_thread_ref;

    lua->active_co         = co;
    lua->active_conn       = NULL;       /* detached - no HTTP conn */
    lua->active_thread_ref = co_ref;
    /* Set before the first resume, so the continuation of main's first wait
     * knows it is main's (hl_lua_async_cont_create): its ref is ours. */
    lua->cli_main_co       = co;

    /* First resume: main runs until it returns or yields. Its own run of
     * the instruction budget (budget.c), apart from load time. */
    hl_db_registry_guard_stale_txns(lua->base.db_registry);  /* audit 9 L1: an entry */
    HL_LUA_ARM_KIND(lua, co, HL_RUN_MAIN);   /* app.main's own deadline */
    int nres = 0;
    int status = lua_resume(co, from, 1, &nres);
    status = hl_lua_resume_status(co, from, status);
    hl_db_registry_guard_stale_txns(lua->base.db_registry);  /* audit 9 L1: any open txn is stale now */
    if (r->test)
        main_test_take_used(lua, r);

    if (status == LUA_YIELD) {
        /* Main yielded - async op in flight. cli_main_co (set above) tells
         * hl_lua_async_resume to stop the loop when it eventually
         * completes; enter the event loop. Its continuation captured the
         * coroutine and its ref, and hl_lua_async_resume makes it active
         * again for each resume: while it waits, nothing of main's run is
         * active, as for every other parked entry (audit 50: a middleware
         * dispatched during the wait saw active_co == cli_main_co, passed
         * ctx.stdin:read()'s "app.main's own code" gate and held the loop). */
        lua->active_co         = NULL;
        lua->active_conn       = NULL;
        lua->active_thread_ref = LUA_NOREF;
        if (!lua->base.async_ctx) {
            main_report(r, "[hull:main] ", "internal: no event loop available");
            if (r->test) {
                /* Kept referenced: its continuation may still name it. */
                hl_lua_async_abandon(co);
            } else {
                luaL_unref(L, LUA_REGISTRYINDEX, co_ref);
            }
            lua->active_co         = saved_co;
            lua->active_conn       = saved_conn;
            lua->active_thread_ref = saved_thread_ref;
            lua->cli_main_co       = NULL;
            return -1;
        }

        /* Drive the event loop via the async backend vtable. On HTTP=1
         * builds this is a wrap around KlHttpServer's KlEventCtx (same loop
         * the HTTP server uses); on HTTP=0 it's the poll backend's
         * standalone loop. hl_lua_async_resume calls backend->stop when
         * main terminates, which returns us here. A test's wait is bounded
         * (main_test_wait_done). */
        lua->cli_main_status = LUA_YIELD;
        int srv_rc;
        if (r->test) {
            const HlAsyncBackend *be = hl_async_backend();
            HlLuaMainWait w = { lua, co, r, 0, 0 };
            uint64_t wake = 0;
            if (r->timeout_ms) {
                w.deadline = be->monotonic_ms() + r->timeout_ms;
                wake = be->timer_add(lua->base.async_ctx, r->timeout_ms,
                                     main_test_wait_expired, &w);
            }
            srv_rc = be->run_until(lua->base.async_ctx, main_test_wait_done, &w);
            if (wake) be->timer_cancel(lua->base.async_ctx, wake);
            main_test_take_used(lua, r);   /* the last stretch */
            if (lua->cli_main_co == co) {
                /* Given up while main still waits. It cannot be resumed
                 * now: abandoned, so its op's completion (a later tick, or
                 * the teardown's cancel) ends it without running it. Its
                 * registry ref goes to that continuation - which still
                 * names the coroutine - and is released with it (audit 45:
                 * kept until the VM ended). */
                if (!r->gave_up) r->gave_up = 1;
                hl_lua_async_abandon_owned(co);
                lua->active_co         = saved_co;
                lua->active_conn       = saved_conn;
                lua->active_thread_ref = saved_thread_ref;
                lua->cli_main_co       = NULL;
                if (lua->main_sig_ref != LUA_NOREF) {
                    luaL_unref(L, LUA_REGISTRYINDEX, lua->main_sig_ref);
                    lua->main_sig_ref = LUA_NOREF;
                }
                return -1;
            }
        } else {
            srv_rc = hl_async_backend()->run(lua->base.async_ctx);
        }
        if (srv_rc < 0)
            main_report(r, "[hull:main] ", "event loop error");

        /* After run() returns, the coroutine status reflects main's
         * terminal state. */
        status = lua->cli_main_status != LUA_YIELD ? lua->cli_main_status
                                                   : lua_status(co);
        nres   = lua_gettop(co);
    }

    /* `co`'s stack now holds main's return value (LUA_OK) or an error
     * message (LUA_ERRRUN etc.) - either way, the top of the stack is
     * what we read. Unless an interrupt ended main (shared/main_signal.h):
     * then main is still parked, nothing on its stack is a result, and the
     * exit status is 128 + the signal. A test's main sees no signal. */
    int rc;
    int ended = r->test ? 0 : hl_main_signal_ended();
    if (ended && status == LUA_YIELD) {
        rc = 128 + ended;
        status = LUA_ERRRUN;   /* not main's own return: the caller reads rc */
    } else if (status == LUA_OK) {
        rc = lua_coerce_exit_code(co, r);
    } else {
        char ebuf[512];
        main_report(r, "[hull:main] error: ",
                    hl_lua_error_text(lua, co, -1, ebuf, sizeof(ebuf)));
        rc = 1;
    }

    /* Restore active state and release the coroutine. */
    lua->active_co         = saved_co;
    lua->active_conn       = saved_conn;
    lua->active_thread_ref = saved_thread_ref;
    lua->cli_main_co       = NULL;
    luaL_unref(L, LUA_REGISTRYINDEX, co_ref);
    if (lua->main_sig_ref != LUA_NOREF) {
        luaL_unref(L, LUA_REGISTRYINDEX, lua->main_sig_ref);
        lua->main_sig_ref = LUA_NOREF;
    }

    /* Tasks started with hull.async and never joined are abandoned when the
     * process ends here - it does unless main returned 0 and routes are
     * registered, in which case the serve loop keeps them running. Say so
     * rather than letting their work vanish silently. (A test's VM lives
     * on, so its tasks are not abandoned.) */
    if (!r->test && (rc != 0 || !vt_lua_has_server_handlers((HlRuntime *)lua))) {
        lua_Integer n = 0;
        if (lua_checkstack(L, 2)) {
            lua_pushcfunction(L, run_main_running_k);
            lua_pushlightuserdata(L, &n);
            if (lua_pcall(L, 1, 0, 0) != LUA_OK)
                lua_pop(L, 1);
        }
        if (n > 0)
            log_warn("[hull:async] app.main returned with %lld task(s) still "
                     "running; they were abandoned (join them with task:wait, "
                     "hull.gather or hull.map)", (long long)n);
    }

    *exit_code_out = rc;
    return (status == LUA_OK) ? 0 : -1;
}

static int vt_lua_run_main(HlRuntime *rt, KlHttpServer *server,
                            int argc, char **argv,
                            const char *const *env_allowlist,
                            int *exit_code_out)
{
    if (exit_code_out) *exit_code_out = 1;
    if (!rt || !exit_code_out) return -1;
    HlLua *lua = (HlLua *)rt;

    /* CLI mode bypasses wire_routes_server, so the server pointer
     * normally set there isn't wired. Set it now so async ops
     * (hull.sleep, compute.async, gpu.async, http.fetch) can find it. */
    if (server) lua->server = server;

    HlLuaMainRun r = {0};
    r.argc = argc;
    r.argv = argv;
    r.env  = env_allowlist;
    r.from = lua->L;
    return lua_main_run(lua, &r, exit_code_out);
}

/* ── test.run_main(args?, opts?) ───────────────────────────────────────
 *
 * Runs the loaded app's app.main once, inside the calling test case, and
 * returns { code = n, stdout = "...", stderr = "..." }. ctx.args is @p args
 * (strings), ctx.stdin reads opts.stdin, ctx.stdout / ctx.stderr are
 * captured (the process's own streams are not touched), and ctx.env is
 * exactly opts.env, whose names must be in the manifest's `env` list - the
 * test cannot widen it. main's waits (hull.sleep, http.fetch, db.async,
 * compute.async) are driven on the test's event loop until main ends, at
 * most opts.timeout_ms (default HL_TEST_MAIN_TIMEOUT_MS, and never past the
 * case's own deadline); a main given up then raises. A raised error is code
 * 1 with the runner's message on the captured stderr, as the real runner
 * prints it. As test.get's request, main runs on the case's time: the
 * case's instruction count is kept and charged with main's, its deadline
 * put back, and the stale-transaction guard held off while the case has a
 * transaction open (main can then not wait: every wait is refused inside a
 * transaction). Each call is a fresh invocation of the same loaded app. */
#define HL_TEST_MAIN_TIMEOUT_MS  10000u
#define HL_TEST_MAIN_MAX_ARGS    1024

static int test_main_result_k(lua_State *L)
{
    /* 1: capture table, 2: code, 3: runner message or nil */
    lua_newtable(L);
    lua_pushvalue(L, 2);
    lua_setfield(L, -2, "code");
    static const char *const keys[2] = { "out", "err" };
    static const char *const names[2] = { "stdout", "stderr" };
    for (int k = 0; k < 2; k++) {
        /* The chunk table goes BELOW the buffer: luaL_Buffer owns the top
         * of the stack from buffinit to pushresult (its box sits there once
         * it grows past LUAL_BUFFERSIZE), so nothing may be pushed or
         * removed under it in between but the value being added. Pushed
         * after buffinit, the table was taken for the box and the box freed
         * under the buffer (audit 45). */
        lua_pushstring(L, keys[k]);
        lua_rawget(L, 1);
        int t = lua_gettop(L);
        luaL_Buffer b;
        luaL_buffinit(L, &b);
        if (lua_istable(L, t)) {
            lua_Integer n = (lua_Integer)lua_rawlen(L, t);
            for (lua_Integer i = 1; i <= n; i++) {
                lua_rawgeti(L, t, i);
                luaL_addvalue(&b);
            }
        }
        if (k == 1 && lua_isstring(L, 3)) {
            lua_pushvalue(L, 3);
            luaL_addvalue(&b);
            luaL_addchar(&b, '\n');
        }
        luaL_pushresult(&b);
        lua_remove(L, t);
        lua_setfield(L, -2, names[k]);
    }
    return 1;
}

int hl_lua_test_run_main(lua_State *L)
{
    HlLua *lua = get_hl_lua_from_L(L);
    if (!lua) return luaL_error(L, "test module not initialized");
    if (!vt_lua_has_main((HlRuntime *)lua))
        return luaL_error(L, "test.run_main: the app did not register app.main");
    if (lua->cli_main_co || lua->test_main_running)
        return luaL_error(L, "test.run_main: app.main is already running");

    lua_settop(L, 2);
    /* 1: args, 2: opts, 3: capture, 4: env */
    if (!lua_isnil(L, 1)) {
        luaL_checktype(L, 1, LUA_TTABLE);
        lua_Integer n = (lua_Integer)lua_rawlen(L, 1);
        if (n > HL_TEST_MAIN_MAX_ARGS)
            return luaL_error(L, "test.run_main: more than %d args",
                              HL_TEST_MAIN_MAX_ARGS);
        for (lua_Integer i = 1; i <= n; i++) {
            if (lua_rawgeti(L, 1, i) != LUA_TSTRING)
                return luaL_error(L, "test.run_main: args[%d] is not a string",
                                  (int)i);
            lua_pop(L, 1);
        }
    }
    if (!lua_isnil(L, 2)) luaL_checktype(L, 2, LUA_TTABLE);

    lua_newtable(L);                    /* 3: capture */
    lua_newtable(L); lua_setfield(L, 3, "out");
    lua_newtable(L); lua_setfield(L, 3, "err");
    lua_pushinteger(L, 0); lua_setfield(L, 3, "pos");
    lua_pushnil(L);                     /* 4: env */

    uint32_t timeout_ms = HL_TEST_MAIN_TIMEOUT_MS;
    if (lua_istable(L, 2)) {
        lua_pushliteral(L, "stdin");
        lua_rawget(L, 2);
        if (lua_type(L, -1) == LUA_TSTRING) lua_setfield(L, 3, "input");
        else if (!lua_isnil(L, -1))
            return luaL_error(L, "test.run_main: opts.stdin must be a string");
        else lua_pop(L, 1);

        lua_pushliteral(L, "timeout_ms");
        lua_rawget(L, 2);
        if (!lua_isnil(L, -1)) {
            if (!lua_isinteger(L, -1) || lua_tointeger(L, -1) <= 0 ||
                lua_tointeger(L, -1) > 24 * 3600 * 1000)
                return luaL_error(L, "test.run_main: opts.timeout_ms must be "
                                     "a positive integer");
            timeout_ms = (uint32_t)lua_tointeger(L, -1);
        }
        lua_pop(L, 1);

        lua_pushliteral(L, "env");
        lua_rawget(L, 2);
        if (lua_istable(L, -1)) {
            lua_replace(L, 4);
            lua_pushnil(L);
            while (lua_next(L, 4) != 0) {
                if (lua_type(L, -2) != LUA_TSTRING || lua_type(L, -1) != LUA_TSTRING)
                    return luaL_error(L, "test.run_main: opts.env maps names "
                                         "to strings");
                const char *name = lua_tostring(L, -2);
                int allowed = 0;
                const char *const *al = lua->base.test_env_allow;
                for (int i = 0; al && al[i]; i++)
                    if (strcmp(al[i], name) == 0) { allowed = 1; break; }
                if (!allowed)
                    return luaL_error(L, "test.run_main: env '%s' is not in the "
                                         "manifest's env list", name);
                lua_pop(L, 1);
            }
        } else if (!lua_isnil(L, -1)) {
            return luaL_error(L, "test.run_main: opts.env must be a table");
        } else {
            lua_pop(L, 1);
        }
    }

    /* Never past the case's own deadline (cap/run_watchdog.h). */
    int64_t left = hl_run_deadline_left_ms();
    if (left >= 0 && (uint64_t)left < timeout_ms)
        timeout_ms = left > 0 ? (uint32_t)left : 1;

    /* main runs inside this case, as test.get's request does (audit 10). */
    HlLuaBudget saved_budget = lua->budget;
    uint64_t saved_deadline = hl_run_watch_save(&lua->run_watch);
    lua_State     *saved_co    = lua->active_co;
    int            saved_ref   = lua->active_thread_ref;
    KlHttpConn    *saved_conn  = lua->active_conn;
    KlHttpRequest *saved_req   = lua->active_req;
    void          *saved_timer = lua->active_timer;
    struct HlReqLife *saved_oc_life = lua->active_life;
    void (*saved_oc)(struct HlLua *, void *) = lua->active_on_complete;
    void          *saved_oc_ctx = lua->active_on_complete_ctx;
    int            saved_kind  = lua->run_kind;
    lua->active_req             = NULL;
    lua->active_timer           = NULL;
    lua->active_on_complete     = NULL;
    lua->active_life            = NULL;
    lua->active_on_complete_ctx = NULL;
    int hold = hl_db_registry_open_txn(lua->base.db_registry) != NULL;
    if (hold) hl_db_registry_guard_hold(1);

    HlLuaMainRun r = {0};
    r.test       = 1;
    r.args_idx   = lua_isnil(L, 1) ? 0 : 1;
    r.cap_idx    = 3;
    r.env_idx    = lua_isnil(L, 4) ? 0 : 4;
    r.timeout_ms = timeout_ms;
    r.case_used  = saved_budget.used;
    r.from       = L;
    /* Every arm while main runs adds the run before it to r.used and holds
     * the new one to what the case has left (HlLuaBudget.sink; audit 45:
     * each stretch got a fresh budget and a 10-minute deadline, and a second
     * stretch in one tick lost the first one's count). */
    lua->budget.used          = 0;
    lua->budget.sink          = &r.used;
    lua->budget.sink_cap      = saved_budget.limit > 0
                                ? saved_budget.limit - saved_budget.used : 0;
    if (saved_budget.limit > 0 && lua->budget.sink_cap < 1)
        lua->budget.sink_cap = 1;
    lua->budget.sink_deadline = saved_deadline;
    /* Main's time is accounted through r.used (its own runs' charges): the
     * binding call around it must not measure it again (audit 45: a CPU
     * loop that passed in the case tripped through test.run_main). */
    uint64_t mt0 = hl_meter_ticks();
    uint64_t mx0 = hl_meter_excluded;
    int code = 1;
    lua->test_main_running = 1;
    (void)lua_main_run(lua, &r, &code);
    lua->test_main_running = 0;
    if (hl_meter_exclude_depth == 0) {
        uint64_t el = hl_meter_ticks() - mt0;
        if (hl_meter_excluded - mx0 < el) hl_meter_excluded = mx0 + el;
    }
    lua->budget.sink = NULL;

    if (hold) hl_db_registry_guard_hold(-1);
    lua->active_co              = saved_co;
    lua->active_thread_ref      = saved_ref;
    lua->active_conn            = saved_conn;
    lua->active_req             = saved_req;
    lua->active_timer           = saved_timer;
    lua->active_on_complete     = saved_oc;
    lua->active_life            = saved_oc_life;
    lua->active_on_complete_ctx = saved_oc_ctx;
    lua->run_kind               = saved_kind;
    int nested_tripped = lua->budget.tripped;
    int nested_timed_out = lua->budget.timed_out;
    /* r.used: what main's stretches used in all (lua_main_run). */
    int64_t nested = r.used;
    /* The charge meter only goes forward (HlLuaBudget.charged): keep what
     * main charged, and the meter's live state. */
    uint64_t     live_charged = lua->budget.charged;
    HlMeterState live_meter   = lua->budget.meter;
    lua->budget = saved_budget;
    lua->budget.charged = live_charged;
    lua->budget.meter   = live_meter;
    lua->budget.used = nested > INT64_MAX - saved_budget.used
                       ? INT64_MAX : saved_budget.used + nested;
    if (nested_tripped ||
        (lua->budget.limit > 0 && lua->budget.used >= lua->budget.limit))
        lua->budget.tripped = 1;
    if (nested_timed_out)
        lua->budget.timed_out = 1;
    hl_run_watch_restore(&lua->run_watch, saved_deadline);
    if (hl_run_watch_stopped(&lua->run_watch) && !lua->budget.tripped) {
        lua->budget.tripped = 1;
        lua->budget.timed_out = 1;
    }
    if (r.gave_up == 2) lua->budget.tripped = 1;
    if (lua->budget.tripped)
        return hl_lua_budget_raise(L);
    if (r.gave_up)
        return luaL_error(L, "test.run_main: app.main did not finish within "
                             "%d ms", (int)timeout_ms);

    if (!lua_checkstack(L, 8)) return luaL_error(L, "not enough memory");
    lua_settop(L, 3);
    lua_pushcfunction(L, test_main_result_k);
    lua_pushvalue(L, 3);
    lua_pushinteger(L, code);
    if (r.msg[0]) lua_pushstring(L, r.msg); else lua_pushnil(L);
    lua_call(L, 3, 1);
    return 1;
}

#ifdef HL_ENABLE_HTTP_SERVER
/* Only serve.c calls it, and only with the HTTP server built in: a
 * pure-compute build links neither hl_lua_request_done nor its weak stub. */
static void vt_lua_request_done(HlRuntime *rt, const KlHttpRequest *req)
{
    hl_lua_request_done((HlLua *)rt, req);
}
#endif

/* Teardown step one (HlRuntimeVtable.stop_async): the loop is still alive. */
static void vt_lua_stop_async(HlRuntime *rt)
{
    rt->shutting_down = 1;
    hl_async_teardown_run(&rt->async_live, rt->async_ctx);
    /* The Keel server goes next: nothing may reach its loop through the
     * runtime after this (a __gc's ws.connect, http_server.stats; audit 16). */
    ((HlLua *)rt)->server = NULL;
}

static struct HlRunWatch *vt_lua_run_watch(HlRuntime *rt)
{
    return &((HlLua *)rt)->run_watch;
}

static const char *const hl_lua_test_file_patterns[] = { "test_*.lua", NULL };

const HlRuntimeVtable hl_lua_vtable = {
    .init                = vt_lua_init,
    .load_app            = vt_lua_load_app,
    .wire_routes_server  = vt_lua_wire_routes_server,
    .extract_manifest    = vt_lua_extract_manifest,
    .manifest_json       = vt_lua_manifest_json,
    .enumerate_routes    = vt_lua_enumerate_routes,
    .enumerate_middleware= vt_lua_enumerate_middleware,
    .test_setup          = vt_lua_test_setup,
    .run_test_file       = vt_lua_run_test_file,
    .destroy             = vt_lua_destroy,
    .name                = "Lua",
    .kind                = HL_RT_LUA,
    .test_file_patterns  = hl_lua_test_file_patterns,
    .has_main            = vt_lua_has_main,
    .has_server_handlers = vt_lua_has_server_handlers,
    .run_main            = vt_lua_run_main,
    .main_interrupt      = vt_lua_main_interrupt,
#ifdef HL_ENABLE_HTTP_SERVER
    .request_done        = vt_lua_request_done,
#endif
    .stop_async          = vt_lua_stop_async,
    .run_watch           = vt_lua_run_watch,
};
