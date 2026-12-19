/*
 * agent/validate.c - `hull agent validate <file>`: parse one Lua/JS
 * file in isolation, emit syntax + basic sandbox-violation findings.
 *
 * Cheap iterative feedback that doesn't require restarting `hull dev`.
 * For full semantic validation (capability use vs manifest), use
 * `hull agent capabilities`.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "internal.h"
#include "limits.h"

#ifdef HL_ENABLE_LUA
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
#endif
#ifdef HL_ENABLE_JS
#include <quickjs.h>
#endif
#ifdef HL_FRONTEND_JS
#include "hull/frontend/js_generation.h"
#include "../utils/base64.h"
#include <sh_arena.h>
#endif

#include <sh_json.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Patterns that indicate a sandbox-violation attempt. The C runtime
 * rejects these at execution time; surfacing them at validate time
 * gives a faster signal. Each pattern is a substring match (not a
 * regex) - keep it simple.
 *
 * L-5 fix: named struct (`BadPattern`) shared between Lua/JS tables.
 * The previous code declared two anonymous-struct types with identical
 * layouts and cast through `(void *)` to a third anonymous-struct
 * type for iteration - strict-aliasing UB. */
typedef struct {
    const char *needle;
    const char *severity;
    const char *what;
} BadPattern;

static const BadPattern LUA_BAD_PATTERNS[] = {
    { "loadstring(",  "high",   "loadstring is removed in the Lua sandbox" },
    { "loadfile(",    "high",   "loadfile is removed in the Lua sandbox" },
    { "dofile(",      "high",   "dofile is removed in the Lua sandbox" },
    { "io.",          "medium", "io library is not available in the sandbox; use fs.*" },
    { "os.execute",   "high",   "os.execute is not available; use tool.* in build mode" },
    { "debug.",       "medium", "debug library is not loaded" },
    { "rawset(_G",    "medium", "writing to _G pollutes globals; use locals" },
    { NULL, NULL, NULL }
};

static const BadPattern JS_BAD_PATTERNS[] = {
    { "eval(",                 "high",   "eval is removed in the QuickJS sandbox" },
    { "new Function(",         "high",   "Function constructor is removed in the sandbox" },
    { "Object.prototype.",     "medium", "modifying Object.prototype pollutes globals" },
    { "Array.prototype.",      "medium", "modifying Array.prototype pollutes globals" },
    { "globalThis.",           "low",    "writing to globalThis is discouraged" },
    { NULL, NULL, NULL }
};

/* Walk substring patterns and emit findings. */
static void scan_patterns(ShJsonWriter *w, const char *content, size_t len,
                          int is_lua)
{
    /* Build a NUL-terminated copy for strstr scanning. */
    char *buf = malloc(len + 1);
    if (!buf) return;
    memcpy(buf, content, len);
    buf[len] = '\0';

    const BadPattern *p = is_lua ? LUA_BAD_PATTERNS : JS_BAD_PATTERNS;
    for (; p->needle; p++) {
        const char *hit = strstr(buf, p->needle);
        if (!hit) continue;
        /* Compute line number */
        int line = 1;
        for (const char *c = buf; c < hit; c++)
            if (*c == '\n') line++;
        sh_json_write_object_start(w);
        sh_json_write_kv_string(w, "severity", p->severity);
        sh_json_write_kv_string(w, "pattern",  p->needle);
        sh_json_write_kv_string(w, "message",  p->what);
        sh_json_write_kv_int(w, "line", line);
        sh_json_write_object_end(w);
    }

    free(buf);
}

#ifdef HL_ENABLE_LUA
static int validate_lua(const char *path, const char *content, size_t len,
                        ShJsonBuf *out)
{
    ShJsonWriter w;
    sh_json_writer_init(&w, sh_json_buf_write, out);
    sh_json_write_object_start(&w);
    sh_json_write_kv_string(&w, "file", path);
    sh_json_write_kv_string(&w, "runtime", "lua");

    /* Pure parse - no execution. luaL_loadbuffer with no environment
     * binding is the same path the runtime uses for app load. */
    lua_State *L = luaL_newstate();
    if (!L) {
        sh_json_write_kv_bool(&w, "ok", false);
        sh_json_write_kv_string(&w, "error", "out of memory creating Lua state");
        sh_json_write_object_end(&w);
        return 0;
    }
    /* "@" marks a FILE chunkname so a parse error reads "path:line:" and
     * keeps the file name when the path is long (see mod_fs.c). */
    char chunkbuf[1024];
    const char *chunkname = path;
    int cn = snprintf(chunkbuf, sizeof chunkbuf, "@%s", path);
    if (cn > 0 && (size_t)cn < sizeof chunkbuf)
        chunkname = chunkbuf;
    /* Text only: "bt" loaded precompiled bytecode from an arbitrary file
     * (QuickJS / Lua do not verify bytecode). */
    int rc = luaL_loadbufferx(L, content, len, chunkname, "t");
    int ok = (rc == LUA_OK);
    sh_json_write_kv_bool(&w, "ok", ok);
    if (!ok) {
        const char *err = lua_tostring(L, -1);
        sh_json_write_kv_string(&w, "error", err ? err : "parse error");
    }

    sh_json_write_key(&w, "findings");
    sh_json_write_array_start(&w);
    scan_patterns(&w, content, len, /* is_lua */ 1);
    sh_json_write_array_end(&w);

    lua_close(L);
    sh_json_write_object_end(&w);
    return 0;
}
#endif

#ifdef HL_ENABLE_JS
/* QuickJS resolves every imported module even for a compile-only eval (its
 * __JS_EvalInternal calls js_resolve_module), and with no loader each import
 * failed "could not load module" - so every file with an import (every app)
 * failed validation. The file is checked in isolation: each import resolves
 * to an empty module. Names are matched only when a module is linked, which
 * a compile-only check never does, so `import { app } from "hull:app"` and
 * `./lib/a.js` both pass whatever they export. */
static int stub_module_init(JSContext *ctx, JSModuleDef *m)
{
    (void)ctx; (void)m;
    return 0;
}

static JSModuleDef *stub_module_loader(JSContext *ctx, const char *name,
                                       void *opaque)
{
    (void)opaque;
    return JS_NewCModule(ctx, name, stub_module_init);
}

/* Compile @p content as an ES module without running it, and write "ok"
 * (plus "error") and "findings" into the open object @p w. */
static void js_compile_check(ShJsonWriter *w, const char *path,
                             const char *content, size_t len)
{
    /* JS_Eval with EVAL_FLAG_COMPILE_ONLY - parses but doesn't execute. */
    JSRuntime *rt = JS_NewRuntime();
    if (rt) JS_SetModuleLoaderFunc(rt, NULL, stub_module_loader, NULL);
    JSContext *ctx = rt ? JS_NewContext(rt) : NULL;
    if (!ctx) {
        if (rt) JS_FreeRuntime(rt);
        sh_json_write_kv_bool(w, "ok", false);
        sh_json_write_kv_string(w, "error", "out of memory creating JS runtime");
        return;
    }
    JSValue v = JS_Eval(ctx, content, len, path,
                        JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    int ok = !JS_IsException(v);
    sh_json_write_kv_bool(w, "ok", ok);
    if (!ok) {
        JSValue exc = JS_GetException(ctx);
        const char *err = JS_ToCString(ctx, exc);
        sh_json_write_kv_string(w, "error", err ? err : "parse error");
        if (err) JS_FreeCString(ctx, err);
        JS_FreeValue(ctx, exc);
    }
    JS_FreeValue(ctx, v);

    sh_json_write_key(w, "findings");
    sh_json_write_array_start(w);
    scan_patterns(w, content, len, /* is_lua */ 0);
    sh_json_write_array_end(w);

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
}

static int validate_js(const char *path, const char *content, size_t len,
                       ShJsonBuf *out)
{
    ShJsonWriter w;
    sh_json_writer_init(&w, sh_json_buf_write, out);
    sh_json_write_object_start(&w);
    sh_json_write_kv_string(&w, "file", path);
    sh_json_write_kv_string(&w, "runtime", "js");
    js_compile_check(&w, path, content, len);
    sh_json_write_object_end(&w);
    return 0;
}

#ifdef HL_FRONTEND_JS
/* "ok": false with @p msg and an empty findings list. */
static void ts_fail(ShJsonWriter *w, const char *msg)
{
    sh_json_write_kv_bool(w, "ok", false);
    sh_json_write_kv_string(w, "error", msg);
    sh_json_write_key(w, "findings");
    sh_json_write_array_start(w);
    sh_json_write_array_end(w);
}

/* "path:line:col: code: message" for a frontend diagnostic. */
static void ts_diag_message(const char *path, const ShJsonValue *d,
                            char *buf, size_t cap)
{
    const ShJsonValue *r = sh_json_get(d, "range");
    const char *code = sh_json_as_string(sh_json_get(d, "code"), "ts.error");
    const char *msg  = sh_json_as_string(sh_json_get(d, "message"), "error");
    if (r && sh_json_type(r) == SH_JSON_OBJECT)
        snprintf(buf, cap, "%s:%d:%d: %s: %s", path,
                 sh_json_as_int(sh_json_get(r, "line"), 0),
                 sh_json_as_int(sh_json_get(r, "col"), 0), code, msg);
    else
        snprintf(buf, cap, "%s: %s: %s", path, code, msg);
}

/* TypeScript: the frontend `hull agent inspect` and the ts-erase build step
 * use erases the type syntax (byte offsets, lines and columns unchanged),
 * and the erased JavaScript is compile-checked and pattern-scanned as a .js
 * file is. A construct the erasure refuses (an enum, a namespace) or a
 * parse error fails the file with its position. Nothing is run. */
static int validate_ts(const char *path, const char *content, size_t len,
                       ShJsonBuf *out)
{
    ShJsonWriter w;
    sh_json_writer_init(&w, sh_json_buf_write, out);
    sh_json_write_object_start(&w);
    sh_json_write_kv_string(&w, "file", path);
    sh_json_write_kv_string(&w, "runtime", "ts");

    char *aj = NULL, *ej = NULL;
    size_t alen = 0, elen = 0;
    uint8_t *erased = NULL;
    SHArena *arena = NULL;
    char msg[1024];
    int64_t token = hl_js_gen_open();
    if (token <= 0) { ts_fail(&w, "cannot start the TypeScript frontend"); goto done; }

    (void)hl_js_gen_analyze(token, (const uint8_t *)content, len, path, "ts", &aj, &alen);
    arena = sh_arena_create(len * HL_AGENT_ARENA_SLOPPY_FACTOR + HL_AGENT_ARENA_SLOPPY_SLACK + (1 << 16));
    ShJsonValue *a = NULL;
    if (!aj || !arena || sh_json_parse(aj, alen, arena, &a) != SH_JSON_OK || !a) {
        ts_fail(&w, "the TypeScript frontend gave no result"); goto done;
    }
    int unit = sh_json_as_int(sh_json_get(a, "unit_id"), -1);
    if (unit < 0) {
        const ShJsonValue *d = sh_json_array_get(sh_json_get(a, "diagnostics"), 0);
        if (d) ts_diag_message(path, d, msg, sizeof msg);
        else   snprintf(msg, sizeof msg, "%s: the TypeScript frontend refused the file", path);
        ts_fail(&w, msg); goto done;
    }

    (void)hl_js_gen_erased_source(token, unit, &ej, &elen);
    ShJsonValue *e = NULL;
    if (!ej || sh_json_parse(ej, elen, arena, &e) != SH_JSON_OK || !e) {
        ts_fail(&w, "the TypeScript erasure gave no result"); goto done;
    }
    if (!sh_json_as_bool(sh_json_get(e, "ok"), false)) {
        const ShJsonValue *err = sh_json_get(e, "error");
        if (err && sh_json_type(err) == SH_JSON_OBJECT) ts_diag_message(path, err, msg, sizeof msg);
        else snprintf(msg, sizeof msg, "%s: the TypeScript erasure failed", path);
        ts_fail(&w, msg); goto done;
    }
    const ShJsonValue *refusals = sh_json_get(e, "refusals");
    if (sh_json_array_len(refusals) > 0) {
        ts_diag_message(path, sh_json_array_get(refusals, 0), msg, sizeof msg);
        ts_fail(&w, msg); goto done;
    }
    const ShJsonValue *b = sh_json_get(e, "bytes");
    const char *b64 = sh_json_as_string(b, NULL);
    size_t b64len = sh_json_string_len(b);
    size_t cap = b64len / 4 * 3 + 3, n = 0;
    erased = b64 ? malloc(cap + 1) : NULL;
    if (!erased || hl_base64_decode(b64, b64len, erased, cap, &n, 0) != 0) {
        ts_fail(&w, "the TypeScript erasure gave no source"); goto done;
    }
    erased[n] = '\0';
    js_compile_check(&w, path, (const char *)erased, n);

done:
    sh_json_write_object_end(&w);
    free(erased);
    if (arena) sh_arena_free(arena);
    free(aj);
    free(ej);
    if (token > 0) hl_js_gen_close(token);
    return 0;
}
#endif /* HL_FRONTEND_JS */
#endif

int hl_agent_validate(const char *file_path, ShJsonBuf *out)
{
    if (!file_path)
        return hl_agent_write_error(out, "file path required");

    /* Read file: a regular file only, opened without blocking - a planted
     * FIFO hung `hull agent validate` and the single-threaded MCP server
     * (audit 50). */
    FILE *f = hl_agent_open_sidecar(file_path);
    if (!f) return hl_agent_write_error(out, "cannot open file");
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return hl_agent_write_error(out, "seek failed"); }
    long n = ftell(f);
    if (n < 0 || n > HL_AGENT_VALIDATE_MAX_FILE) {
        fclose(f);
        return hl_agent_write_error(out, "file too large (max 4 MiB)");
    }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return hl_agent_write_error(out, "seek failed"); }
    char *content = malloc((size_t)n + 1);
    if (!content) { fclose(f); return hl_agent_write_error(out, "out of memory"); }
    size_t got = fread(content, 1, (size_t)n, f);
    int read_err = ferror(f);
    fclose(f);
    if (read_err || got != (size_t)n) {
        free(content);
        return hl_agent_write_error(out, "read failed");
    }
    content[got] = '\0';

    /* Pick validator by extension */
    size_t plen = strlen(file_path);
    int is_lua = (plen > 4 && strcmp(file_path + plen - 4, ".lua") == 0);
    int is_js  = (plen > 3 && strcmp(file_path + plen - 3, ".js") == 0);
    int is_ts  = (plen > 3 && strcmp(file_path + plen - 3, ".ts") == 0) ||
                 (plen > 4 && strcmp(file_path + plen - 4, ".mts") == 0);

#ifdef HL_ENABLE_LUA
    if (is_lua) {
        int rc = validate_lua(file_path, content, got, out);
        free(content);
        return rc;
    }
#endif
#ifdef HL_ENABLE_JS
    if (is_js) {
        int rc = validate_js(file_path, content, got, out);
        free(content);
        return rc;
    }
#endif

#if defined(HL_ENABLE_JS) && defined(HL_FRONTEND_JS)
    if (is_ts) {
        int rc = validate_ts(file_path, content, got, out);
        free(content);
        return rc;
    }
#endif

    free(content);
    if (is_ts)
        return hl_agent_write_error(out,
            "TypeScript needs the JavaScript frontend, which this hull build does not have");
    (void)is_lua; (void)is_js;
    return hl_agent_write_error(out,
        "unsupported file extension (expected .lua, .js, .ts or .mts)");
}
