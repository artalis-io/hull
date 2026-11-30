/*
 * manifest_js.c - Extract HlManifest from the manifest app.manifest() stored
 * (HlJS.manifest; globalThis.__hull_manifest is a read-only view of it)
 *
 * Split from manifest.c as part of architectural roadmap item G.
 * Compiles to an empty translation unit when HL_ENABLE_JS is not set.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/manifest.h"
#include "hull/cap/exec_child.h"         /* the child manifest's rules */
#include "hull/shared/state_dir.h"   /* hl_state_dir_name_valid */
#include "hull/utils/alloc.h"
#include "manifest_internal.h"
#include "log.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HL_ENABLE_JS

#include "quickjs.h"
#include "hull/runtime/js.h"   /* HlJS.manifest */

/* As JS_ToCString, but NULL (nothing to free) when the string holds a NUL
 * byte - see manifest_lua.c's mstr. */
static const char *mjs_str(JSContext *ctx, JSValueConst v)
{
    size_t n = 0;
    const char *s = JS_ToCStringLen(ctx, &n, v);
    if (s && strlen(s) != n) { JS_FreeCString(ctx, s); return NULL; }
    if (!s) JS_FreeValue(ctx, JS_GetException(ctx));
    return s;
}

/* The manifest app.manifest() stored (HlJS.manifest, a frozen plain-data
 * copy held in C), or undefined. Never a global: an app could define
 * globalThis.__hull_manifest itself - a Proxy showing this extractor one
 * policy and the JSON encoder below another. */
static JSValue mjs_stored(JSContext *ctx)
{
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->manifest) return JS_UNDEFINED;
    return JS_DupValue(ctx, *(JSValue *)js->manifest);
}

/* An OWN data property of @p obj, or undefined: never inherited (a field
 * declared as an array was read through Array.prototype, so
 * `fs: []` + `Array.prototype.write = ["."]` widened fs.write), never a
 * getter. */
static JSValue mjs_own_atom(JSContext *ctx, JSValueConst obj, JSAtom a)
{
    if (!JS_IsObject(obj)) return JS_UNDEFINED;
    JSPropertyDescriptor d;
    int has = JS_GetOwnProperty(ctx, &d, obj, a);
    if (has < 0) { JS_FreeValue(ctx, JS_GetException(ctx)); return JS_UNDEFINED; }
    if (!has) return JS_UNDEFINED;
    JS_FreeValue(ctx, d.getter);
    JS_FreeValue(ctx, d.setter);
    if (d.flags & JS_PROP_GETSET) { JS_FreeValue(ctx, d.value); return JS_UNDEFINED; }
    return d.value;
}

static JSValue mjs_own(JSContext *ctx, JSValueConst obj, const char *name)
{
    JSAtom a = JS_NewAtom(ctx, name);
    if (a == JS_ATOM_NULL) { JS_FreeValue(ctx, JS_GetException(ctx)); return JS_UNDEFINED; }
    JSValue v = mjs_own_atom(ctx, obj, a);
    JS_FreeAtom(ctx, a);
    return v;
}

/* A `wasm` limit: a number of at least 1, capped at @p max; anything else
 * (absent, an array, a string, an object, 0, a negative number, NaN) is
 * absent - 0, the default. Never converted through ToPrimitive: an array
 * reached the app-replaceable Array.prototype.valueOf, which picked the
 * enforced number while the signed JSON showed the array, and `{}` left an
 * exception pending; -1 was cast to unsigned and enforced as the maximum
 * (audit 7 c_core L1). */
static int64_t mjs_wasm_limit(JSContext *ctx, JSValueConst wasm,
                              const char *name, int64_t max)
{
    JSValue v = mjs_own(ctx, wasm, name);
    int64_t out = 0;
    if (JS_IsNumber(v)) {
        double d = 0;
        JS_ToFloat64(ctx, &d, v);   /* a number: runs no app code */
        if (d >= 1)                 /* false for NaN */
            out = d >= (double)max ? max : (int64_t)d;
    }
    JS_FreeValue(ctx, v);
    return out;
}

/* A count that may be 0 (perIpConcurrency / perIpConnections): a whole
 * number >= 0, clamped to @p ceil. The ceiling is compared while the value
 * is still a double (C audit L10): `(int64_t)d` of 1e300 or Infinity is
 * undefined, and the equality test that followed it dropped the value.
 * Returns 1 and sets *out when the value is taken. */
static int mjs_count_limit(double d, uint32_t ceil, uint32_t *out)
{
    if (!(d >= 0)) return 0;                    /* negative, NaN */
    if (d >= (double)ceil) { *out = ceil; return 1; }
    if (d != (double)(int64_t)d) return 0;      /* in range: a defined cast */
    *out = (uint32_t)d;
    return 1;
}

/* A plain object (not an array, not null): where the manifest expects an
 * object, an array is treated as absent. */
static int mjs_is_obj(JSContext *ctx, JSValueConst v)
{
    return JS_IsObject(v) && JS_IsArray(ctx, v) == 0;
}

/* An own array's length (0 when it is not an array). */
static int32_t mjs_len(JSContext *ctx, JSValueConst arr)
{
    JSValue len_val = mjs_own(ctx, arr, "length");
    int32_t len = 0;
    if (JS_ToInt32(ctx, &len, len_val) != 0) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        len = 0;
    }
    JS_FreeValue(ctx, len_val);
    return len < 0 ? 0 : len;
}

/* An own array element (undefined for a hole). */
static JSValue mjs_elem(JSContext *ctx, JSValueConst arr, uint32_t i)
{
    JSAtom a = JS_NewAtomUInt32(ctx, i);
    if (a == JS_ATOM_NULL) { JS_FreeValue(ctx, JS_GetException(ctx)); return JS_UNDEFINED; }
    JSValue v = mjs_own_atom(ctx, arr, a);
    JS_FreeAtom(ctx, a);
    return v;
}

/* Read a string array from a JS object property into a C array.
 * Strings are copied via hl_manifest_strdup; JS strings are freed immediately.
 * Returns number of strings read (capped at max). */
static int read_js_string_array(JSContext *ctx, JSValueConst obj,
                                 const char *field,
                                 const char **out, int max,
                                 HlAllocator *alloc)
{
    int count = 0;
    if (!mjs_is_obj(ctx, obj)) return 0;
    JSValue arr = mjs_own(ctx, obj, field);
    if (JS_IsArray(ctx, arr) != 1) {
        JS_FreeValue(ctx, arr);
        return 0;
    }

    int32_t len = mjs_len(ctx, arr);

    for (int32_t i = 0; i < len && count < max; i++) {
        JSValue elem = mjs_elem(ctx, arr, (uint32_t)i);
        if (JS_IsString(elem)) {
            const char *s = mjs_str(ctx, elem);
            if (s) {
                const char *copy = hl_manifest_strdup(alloc, s);
                JS_FreeCString(ctx, s);
                if (copy)
                    out[count++] = copy;
            }
        }
        JS_FreeValue(ctx, elem);
    }

    JS_FreeValue(ctx, arr);
    return count;
}

/* `ports` of an ssh grant: integers 1..65535, anything else skipped - as the
 * Lua parser's read_port_array (a string "22" is not a port: the grant is
 * checked against the integer the binding takes). Own elements only. */
static int read_js_port_array(JSContext *ctx, JSValueConst obj, int *out)
{
    int n = 0;
    if (!mjs_is_obj(ctx, obj)) return 0;
    JSValue arr = mjs_own(ctx, obj, "ports");
    if (JS_IsArray(ctx, arr) != 1) {
        JS_FreeValue(ctx, arr);
        return 0;
    }
    int32_t len = mjs_len(ctx, arr);
    for (int32_t i = 0; i < len && n < HL_MANIFEST_MAX_NET_PORTS; i++) {
        JSValue elem = mjs_elem(ctx, arr, (uint32_t)i);
        if (JS_IsNumber(elem)) {
            double d = 0;
            JS_ToFloat64(ctx, &d, elem);   /* a number: runs no app code */
            if (d >= 1 && d <= 65535 && d == (double)(int)d)
                out[n++] = (int)d;
        }
        JS_FreeValue(ctx, elem);
    }
    JS_FreeValue(ctx, arr);
    return n;
}

/* ── exec: { name: { path, argv, ... } } (docs/design/exec_broker.md §3) ──
 *
 * The twin of manifest_lua.c's lx_exec: every key checked against what the
 * section takes (both the camelCase and the snake_case spelling), own data
 * properties only, commands and env pairs encoded sorted so both runtimes
 * produce the same bytes. Rules are hl_exec_policy_validate's. */

/* Each row: the accepted spellings of one key (NULL-terminated pairs). */
static const char *const MX_CMD_KEYS[] = {
    "path", "argv", "timeoutMs", "timeout_ms", "stdoutMax", "stdout_max",
    "stderrMax", "stderr_max", "env", "concurrency", "host", "manifest",
    "stdinMax", "stdin_max", "sha256", "stream", "idleMs", "idle_ms", NULL };
/* The v0.26.0 spellings of host's fields, refused since 0.28.0: pairs of
 * (removed key, replacement), named in the error. */
static const char *const MX_CMD_REMOVED[] = {
    "fs", "host", "unixSockets", "host.unixSockets",
    "unix_sockets", "host.unix_sockets", NULL };
static const char *const MX_HOST_KEYS[] = { "read", "write", "unixSockets",
                                            "unix_sockets", NULL };
static const char *const MX_SLOT_KEYS[] = {
    "enum", "prefix", "suffix", "chars", "min", "max", "repeat", "allowDash",
    "allow_dash", NULL };
static const char *const MX_FS_KEYS[] = { "read", "write", NULL };
static const char *const MX_REPEAT_KEYS[] = { "min", "max", NULL };

static int mx_key_in(const char *k, const char *const *list)
{
    for (int i = 0; list[i]; i++)
        if (strcmp(k, list[i]) == 0) return 1;
    return 0;
}

static int mx_cmp_cstr(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* The own keys of @p obj (strings and symbols); NULL on error, *n = 0. */
static JSPropertyEnum *mx_own_keys(JSContext *ctx, JSValueConst obj, uint32_t *n)
{
    JSPropertyEnum *tab = NULL;
    *n = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, n, obj,
                               JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK) < 0) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        *n = 0;
        return NULL;
    }
    return tab;
}

/* A removed key's replacement (@p removed: pairs), or NULL. */
static const char *mx_key_removed(const char *k, const char *const *removed)
{
    for (size_t i = 0; removed && removed[i]; i += 2)
        if (strcmp(k, removed[i]) == 0) return removed[i + 1];
    return NULL;
}

/* mx_keys, and a key @p removed names (pairs, may be NULL) is refused
 * naming its replacement. */
static int mx_keys_ex(JSContext *ctx, JSValueConst obj, const char *const *allowed,
                      const char *const *removed, HlExecBuf *b, const char *where)
{
    uint32_t n;
    JSPropertyEnum *tab = mx_own_keys(ctx, obj, &n);
    int rc = 0;
    for (uint32_t i = 0; i < n && rc == 0; i++) {
        const char *k = JS_AtomToCString(ctx, tab[i].atom);
        if (!k) JS_FreeValue(ctx, JS_GetException(ctx));
        const char *repl = k ? mx_key_removed(k, removed) : NULL;
        if (repl) {
            hl_exec_b_fail(b, "%s.%s: removed in 0.28.0, use %s.%s", where, k, where,
                           repl);
            rc = -1;
        } else if (!k || !mx_key_in(k, allowed)) {
            hl_exec_b_fail(b, "%s: unknown key '%s'", where, k ? k : "(symbol)");
            rc = -1;
        }
        if (k) JS_FreeCString(ctx, k);
    }
    if (tab) JS_FreePropertyEnum(ctx, tab, n);
    return rc;
}

static int mx_keys(JSContext *ctx, JSValueConst obj, const char *const *allowed,
                   HlExecBuf *b, const char *where)
{
    return mx_keys_ex(ctx, obj, allowed, NULL, b, where);
}

/* An own property under either spelling (@p alt may be NULL). A null counts
 * as absent, and giving both spellings is refused (when @p b is set): one
 * spelling read, the other signed and shown by hull inspect (audit 53). */
static JSValue mx_own2(JSContext *ctx, JSValueConst obj, const char *key,
                        const char *alt, HlExecBuf *b, const char *where)
{
    JSValue v = mjs_own(ctx, obj, key);
    if (!alt) return v;
    JSValue w = mjs_own(ctx, obj, alt);
    int has_v = !JS_IsUndefined(v) && !JS_IsNull(v);
    int has_w = !JS_IsUndefined(w) && !JS_IsNull(w);
    if (has_v && has_w && b)
        hl_exec_b_fail(b, "%s: %s and %s both given; keep %s", where, key, alt, key);
    if (has_v) { JS_FreeValue(ctx, w); return v; }
    JS_FreeValue(ctx, v);
    return w;
}

/* An integer field: -1 absent, -2 negative or past 2^32 (refused later). */
static int64_t mx_int(JSContext *ctx, JSValueConst obj, const char *key,
                      const char *alt, HlExecBuf *b, const char *where)
{
    JSValue v = mx_own2(ctx, obj, key, alt, b, where);
    int64_t out = -1;
    if (JS_IsNumber(v)) {
        double d = 0;
        JS_ToFloat64(ctx, &d, v);   /* a number: runs no app code */
        if (!(d == d))                              /* NaN */
            hl_exec_b_fail(b, "%s: %s must be an integer", where, key);
        /* A stream command's totals are u64 (exec_stream.md §3); any other
         * field past its own range is refused by validation. */
        else if (d < 0 || d > 9007199254740991.0)   /* out of range: refused */
            out = -2;
        else if (d != (double)(int64_t)d)           /* in range: a defined cast */
            hl_exec_b_fail(b, "%s: %s must be an integer", where, key);
        else
            out = (int64_t)d;
    } else if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
        hl_exec_b_fail(b, "%s: %s must be an integer", where, key);
    }
    JS_FreeValue(ctx, v);
    return out;
}

static int mx_bool(JSContext *ctx, JSValueConst obj, const char *key,
                   const char *alt, HlExecBuf *b, const char *where)
{
    JSValue v = mx_own2(ctx, obj, key, alt, b, where);
    int out = 0;
    if (JS_IsBool(v)) out = JS_ToBool(ctx, v);
    else if (!JS_IsUndefined(v) && !JS_IsNull(v))
        hl_exec_b_fail(b, "%s: %s must be a boolean", where, key);
    JS_FreeValue(ctx, v);
    return out;
}

/* A string field as a C string to JS_FreeCString (NULL when absent). */
static const char *mx_str(JSContext *ctx, JSValueConst obj, const char *key,
                          size_t *len, HlExecBuf *b, const char *where)
{
    JSValue v = mjs_own(ctx, obj, key);
    const char *s = NULL;
    *len = 0;
    if (JS_IsString(v)) {
        s = JS_ToCStringLen(ctx, len, v);
        if (!s) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            hl_exec_b_fail(b, "exec: out of memory");
        }
    } else if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
        hl_exec_b_fail(b, "%s: %s must be a string", where, key);
    }
    JS_FreeValue(ctx, v);
    return s;
}

static void mx_str_list(JSContext *ctx, JSValueConst obj, const char *key,
                        HlExecBuf *b, const char *where)
{
    size_t mark = hl_exec_b_count_begin(b);
    size_t n = 0;
    JSValue arr = mjs_own(ctx, obj, key);
    if (JS_IsArray(ctx, arr) > 0) {
        int32_t len = mjs_len(ctx, arr);
        for (int32_t i = 0; i < len && !b->failed; i++) {
            JSValue e = mjs_elem(ctx, arr, (uint32_t)i);
            if (JS_IsString(e)) {
                size_t sl;
                const char *sv = JS_ToCStringLen(ctx, &sl, e);
                if (sv) { hl_exec_b_str(b, sv, sl); JS_FreeCString(ctx, sv); n++; }
                else { JS_FreeValue(ctx, JS_GetException(ctx));
                       hl_exec_b_fail(b, "exec: out of memory"); }
            } else {
                hl_exec_b_fail(b, "%s: %s[%d] must be a string", where, key, (int)i);
            }
            JS_FreeValue(ctx, e);
        }
    } else if (!JS_IsUndefined(arr) && !JS_IsNull(arr)) {
        hl_exec_b_fail(b, "%s: %s must be an array of strings", where, key);
    }
    JS_FreeValue(ctx, arr);
    hl_exec_b_count_end(b, mark, n);
}

/* Sorted own string keys of @p obj as C strings (each to JS_FreeCString).
 * Returns the count, or -1 (b failed) past @p max. */
static int mx_sorted_keys(JSContext *ctx, JSValueConst obj, const char **out,
                          int max, HlExecBuf *b, const char *where)
{
    uint32_t n;
    JSPropertyEnum *tab = mx_own_keys(ctx, obj, &n);
    int k = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (k >= max) {
            hl_exec_b_fail(b, "%s has more than %d entries", where, max);
            break;
        }
        const char *s = JS_AtomToCString(ctx, tab[i].atom);
        if (!s) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            hl_exec_b_fail(b, "%s: a key is not a string", where);
            break;
        }
        out[k++] = s;
    }
    if (tab) JS_FreePropertyEnum(ctx, tab, n);
    qsort(out, (size_t)k, sizeof out[0], mx_cmp_cstr);
    return k;
}

static void mx_slot(JSContext *ctx, JSValueConst t, HlExecBuf *b, const char *where)
{
    if (mx_keys(ctx, t, MX_SLOT_KEYS, b, where) != 0) return;
    int64_t min = mx_int(ctx, t, "min", NULL, b, where);
    int64_t max = mx_int(ctx, t, "max", NULL, b, where);
    int dash = mx_bool(ctx, t, "allowDash", "allow_dash", b, where);
    int repeat = 0;
    int64_t rmin = -1, rmax = -1;
    JSValue r = mjs_own(ctx, t, "repeat");
    if (mjs_is_obj(ctx, r)) {
        char rw[256];
        snprintf(rw, sizeof rw, "%s.repeat", where);
        if (mx_keys(ctx, r, MX_REPEAT_KEYS, b, rw) == 0) {
            repeat = 1;
            rmin = mx_int(ctx, r, "min", NULL, b, rw);
            rmax = mx_int(ctx, r, "max", NULL, b, rw);
        }
    } else if (!JS_IsUndefined(r) && !JS_IsNull(r)) {
        hl_exec_b_fail(b, "%s: repeat must be an object { min, max }", where);
    }
    JS_FreeValue(ctx, r);
    size_t pl, sl, cl;
    const char *pre = mx_str(ctx, t, "prefix", &pl, b, where);
    const char *suf = mx_str(ctx, t, "suffix", &sl, b, where);
    const char *chars = mx_str(ctx, t, "chars", &cl, b, where);
    hl_exec_b_slot(b, dash, min, max, repeat, rmin, rmax, pre, pl, suf, sl,
                   chars, cl);
    if (pre) JS_FreeCString(ctx, pre);
    if (suf) JS_FreeCString(ctx, suf);
    if (chars) JS_FreeCString(ctx, chars);
    mx_str_list(ctx, t, "enum", b, where);
}

/* manifest.fs.<list>: each entry checked as a command's app grant; written
 * only when @p write >= 0 (the first pass only checks). */
static size_t mx_child_list(JSContext *ctx, JSValueConst fs, const char *list,
                            const char *cmd, HlExecBuf *b, int write)
{
    size_t n = 0;
    JSValue arr = mjs_own(ctx, fs, list);
    if (JS_IsArray(ctx, arr) > 0) {
        int32_t len = mjs_len(ctx, arr);
        for (int32_t i = 0; i < len && !b->failed; i++) {
            JSValue e = mjs_elem(ctx, arr, (uint32_t)i);
            size_t sl = 0;
            const char *sv = JS_IsString(e) ? JS_ToCStringLen(ctx, &sl, e) : NULL;
            if (JS_IsString(e) && !sv) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                hl_exec_b_fail(b, "exec: out of memory");
            } else if (!sv) {
                hl_exec_b_fail(b, "exec.%s.manifest.fs.%s[%d] must be a string",
                               cmd, list, (int)i + 1);
            } else if (hl_exec_child_grant_entry(b, cmd, list, (unsigned)i + 1, sv,
                                                 sl) == 0 && write >= 0) {
                hl_exec_b_str(b, sv, sl);
            }
            if (sv) JS_FreeCString(ctx, sv);
            JS_FreeValue(ctx, e);
            n++;
        }
    } else if (!JS_IsUndefined(arr) && !JS_IsNull(arr)) {
        hl_exec_b_fail(b, "exec.%s.manifest.fs.%s must be an array of strings",
                       cmd, list);
    }
    JS_FreeValue(ctx, arr);
    return n;
}

/* manifest: { fs: { read, write } }: a strict subset of the app manifest,
 * appended after the argv only when it grants something (§3). */
static void mx_child_manifest(JSContext *ctx, JSValueConst t, const char *cmd,
                              HlExecBuf *b)
{
    if (b->failed) return;
    JSValue m = mjs_own(ctx, t, "manifest");
    if (JS_IsUndefined(m) || JS_IsNull(m)) { JS_FreeValue(ctx, m); return; }
    if (!mjs_is_obj(ctx, m)) {
        hl_exec_b_fail(b, "exec.%s.manifest must be an object (a subset of the app "
                       "manifest)", cmd);
        JS_FreeValue(ctx, m);
        return;
    }
    uint32_t nk;
    JSPropertyEnum *tab = mx_own_keys(ctx, m, &nk);
    for (uint32_t i = 0; i < nk && !b->failed; i++) {
        const char *k = JS_AtomToCString(ctx, tab[i].atom);
        if (!k) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            hl_exec_b_fail(b, "exec.%s.manifest: a key is not a string", cmd);
        } else {
            (void)hl_exec_child_key(b, cmd, k);
            JS_FreeCString(ctx, k);
        }
    }
    if (tab) JS_FreePropertyEnum(ctx, tab, nk);
    JSValue fs = b->failed ? JS_UNDEFINED : mjs_own(ctx, m, "fs");
    if (!JS_IsUndefined(fs) && !JS_IsNull(fs)) {
        char fw[128];
        snprintf(fw, sizeof fw, "exec.%s.manifest.fs", cmd);
        if (!mjs_is_obj(ctx, fs)) {
            hl_exec_b_fail(b, "exec.%s.manifest.fs must be an object { read, write }",
                           cmd);
        } else if (mx_keys(ctx, fs, MX_FS_KEYS, b, fw) == 0) {
            size_t nr = mx_child_list(ctx, fs, "read", cmd, b, -1);
            size_t nw = mx_child_list(ctx, fs, "write", cmd, b, -1);
            if (!b->failed && nr + nw > 0) {
                hl_exec_b_app_fs(b);
                size_t mark = hl_exec_b_count_begin(b);
                hl_exec_b_count_end(b, mark, mx_child_list(ctx, fs, "read", cmd, b, 0));
                mark = hl_exec_b_count_begin(b);
                hl_exec_b_count_end(b, mark, mx_child_list(ctx, fs, "write", cmd, b, 1));
            }
        }
    }
    JS_FreeValue(ctx, fs);
    JS_FreeValue(ctx, m);
}

static void mx_cmd(JSContext *ctx, JSValueConst t, const char *name, HlExecBuf *b)
{
    char where[96];
    snprintf(where, sizeof where, "exec.%s", name);
    if (mx_keys_ex(ctx, t, MX_CMD_KEYS, MX_CMD_REMOVED, b, where) != 0) return;
    size_t pl;
    const char *path = mx_str(ctx, t, "path", &pl, b, where);
    if (!path && !b->failed) {
        hl_exec_b_fail(b, "%s: path is required", where);
        return;
    }
    int64_t timeout = mx_int(ctx, t, "timeoutMs", "timeout_ms", b, where);
    int64_t so = mx_int(ctx, t, "stdoutMax", "stdout_max", b, where);
    int64_t se = mx_int(ctx, t, "stderrMax", "stderr_max", b, where);
    int64_t conc = mx_int(ctx, t, "concurrency", NULL, b, where);
    /* host: { read, write, unixSockets } */
    JSValue host = mjs_own(ctx, t, "host");
    int host_obj = mjs_is_obj(ctx, host);
    if (!host_obj && !JS_IsUndefined(host) && !JS_IsNull(host))
        hl_exec_b_fail(b, "%s: host must be an object { read, write, unixSockets }",
                       where);
    else if (host_obj) {
        char hw[192];
        snprintf(hw, sizeof hw, "%s.host", where);
        (void)mx_keys(ctx, host, MX_HOST_KEYS, b, hw);
    }
    int unix_sockets = host_obj
        ? mx_bool(ctx, host, "unixSockets", "unix_sockets", b, where) : 0;
    int64_t stdin_max = mx_int(ctx, t, "stdinMax", "stdin_max", b, where);
    size_t hl;
    const char *pin = mx_str(ctx, t, "sha256", &hl, b, where);
    /* stream: true - exec.stream may run it (docs/design/exec_stream.md §3). */
    int stream = mx_bool(ctx, t, "stream", NULL, b, where);
    int64_t idle = mx_int(ctx, t, "idleMs", "idle_ms", b, where);
    if (stream)
        hl_exec_b_cmd_stream(b, name, strlen(name), path, pl, timeout, so, se, conc,
                             unix_sockets, stdin_max, pin, hl);
    else
        hl_exec_b_cmd(b, name, strlen(name), path, pl, timeout, so, se, conc,
                      unix_sockets, stdin_max, pin, hl);
    if (idle != -1 && idle != 0 && !stream && !b->failed)   /* 0 = none */
        hl_exec_b_fail(b, "%s: idleMs needs stream: true", where);
    hl_exec_b_stream_idle(b, idle);   /* ends a stream silent for idleMs */
    if (pin) JS_FreeCString(ctx, pin);
    if (path) JS_FreeCString(ctx, path);

    /* env: { NAME: "value" }, sorted by name */
    size_t mark = hl_exec_b_count_begin(b);
    int n_env = 0;
    JSValue env = mjs_own(ctx, t, "env");
    if (mjs_is_obj(ctx, env)) {
        const char *keys[HL_EXEC_MAX_ENV + 1];
        char ew[192];
        snprintf(ew, sizeof ew, "%s.env", where);
        n_env = mx_sorted_keys(ctx, env, keys, HL_EXEC_MAX_ENV + 1, b, ew);
        for (int i = 0; i < n_env; i++) {
            if (!b->failed) {
                JSValue v = mjs_own(ctx, env, keys[i]);
                if (!JS_IsString(v)) {
                    hl_exec_b_fail(b, "%s: env maps names to literal strings", where);
                } else {
                    size_t vl;
                    const char *vs = JS_ToCStringLen(ctx, &vl, v);
                    if (!vs) {
                        JS_FreeValue(ctx, JS_GetException(ctx));
                        hl_exec_b_fail(b, "exec: out of memory");
                    } else {
                        hl_exec_b_str(b, keys[i], strlen(keys[i]));
                        hl_exec_b_str(b, vs, vl);
                        JS_FreeCString(ctx, vs);
                    }
                }
                JS_FreeValue(ctx, v);
            }
            JS_FreeCString(ctx, keys[i]);
        }
    } else if (!JS_IsUndefined(env) && !JS_IsNull(env)) {
        hl_exec_b_fail(b, "%s: env must be an object", where);
    }
    JS_FreeValue(ctx, env);
    hl_exec_b_count_end(b, mark, n_env < 0 ? 0 : (size_t)n_env);

    /* The host grants: absolute paths (host.read / host.write). */
    JSValue fs = JS_DupValue(ctx, host);
    if (mjs_is_obj(ctx, fs)) {
        char fw[192];
        snprintf(fw, sizeof fw, "%s.host", where);
        mx_str_list(ctx, fs, "read", b, fw);
        mx_str_list(ctx, fs, "write", b, fw);
    } else {
        hl_exec_b_count_end(b, hl_exec_b_count_begin(b), 0);
        hl_exec_b_count_end(b, hl_exec_b_count_begin(b), 0);
    }
    JS_FreeValue(ctx, fs);
    JS_FreeValue(ctx, host);

    /* argv: ["fixed", { slot }, ...] */
    mark = hl_exec_b_count_begin(b);
    size_t n_argv = 0;
    JSValue argv = mjs_own(ctx, t, "argv");
    if (JS_IsArray(ctx, argv) > 0) {
        int32_t len = mjs_len(ctx, argv);
        for (int32_t i = 0; i < len && !b->failed; i++) {
            JSValue e = mjs_elem(ctx, argv, (uint32_t)i);
            char aw[192];
            snprintf(aw, sizeof aw, "%s.argv[%d]", where, (int)i);
            if (JS_IsString(e)) {
                size_t sl;
                const char *sv = JS_ToCStringLen(ctx, &sl, e);
                if (sv) { hl_exec_b_fixed(b, sv, sl); JS_FreeCString(ctx, sv); n_argv++; }
                else { JS_FreeValue(ctx, JS_GetException(ctx));
                       hl_exec_b_fail(b, "exec: out of memory"); }
            } else if (mjs_is_obj(ctx, e)) {
                mx_slot(ctx, e, b, aw);
                n_argv++;
            } else {
                hl_exec_b_fail(b, "%s: an argv entry is a string or a slot object", aw);
            }
            JS_FreeValue(ctx, e);
        }
    } else if (!JS_IsUndefined(argv) && !JS_IsNull(argv)) {
        hl_exec_b_fail(b, "%s: argv must be an array", where);
    }
    JS_FreeValue(ctx, argv);
    hl_exec_b_count_end(b, mark, n_argv);
    mx_child_manifest(ctx, t, name, b);
}

static void mx_exec(JSContext *ctx, JSValueConst manifest, HlManifest *out,
                    HlAllocator *alloc)
{
    JSValue ex = mjs_own(ctx, manifest, "exec");
    if (JS_IsUndefined(ex)) { JS_FreeValue(ctx, ex); return; }
    out->exec_declared = 1;
    HlExecBuf *b = &out->exec;
    hl_exec_b_init(b, alloc);
    if (!mjs_is_obj(ctx, ex)) {
        hl_exec_b_fail(b, "exec must be an object of named commands");
    } else {
        const char *names[HL_EXEC_MAX_COMMANDS + 1];
        int n = mx_sorted_keys(ctx, ex, names, HL_EXEC_MAX_COMMANDS + 1, b, "exec");
        for (int i = 0; i < n; i++) {
            if (!b->failed) {
                if (!hl_exec_name_valid(names[i], strlen(names[i]))) {
                    hl_exec_b_fail(b, "exec: '%s' is not a command name: [a-z0-9] "
                                   "then up to 63 of [a-z0-9-]", names[i]);
                } else {
                    JSValue c = mjs_own(ctx, ex, names[i]);
                    if (mjs_is_obj(ctx, c)) mx_cmd(ctx, c, names[i], b);
                    else hl_exec_b_fail(b, "exec.%s must be an object", names[i]);
                    JS_FreeValue(ctx, c);
                }
            }
            JS_FreeCString(ctx, names[i]);
        }
    }
    JS_FreeValue(ctx, ex);
    if (hl_exec_b_finish(b) != 0) {
        log_error("[manifest] %s", b->err);
        out->exec_invalid = 1;   /* the entry point refuses to start */
    }
}

int hl_manifest_extract_js(JSContext *ctx, HlManifest *out, HlAllocator *alloc)
{
    if (!ctx || !out)
        return -1;

    memset(out, 0, sizeof(*out));
    out->alloc = alloc;

    JSValue manifest = mjs_stored(ctx);

    if (JS_IsUndefined(manifest) || JS_IsNull(manifest)) {
        JS_FreeValue(ctx, manifest);
        return -1; /* no manifest declared */
    }
    if (!mjs_is_obj(ctx, manifest)) {   /* app.manifest refuses one too */
        JS_FreeValue(ctx, manifest);
        return -1;
    }

    out->present = 1;

    /* fs = { read: [...], write: [...] } */
    JSValue fs = mjs_own(ctx, manifest, "fs");
    if (mjs_is_obj(ctx, fs)) {
        out->fs_read_count = read_js_string_array(ctx, fs, "read",
                                                    out->fs_read,
                                                    HL_MANIFEST_MAX_PATHS, alloc);
        out->fs_write_count = read_js_string_array(ctx, fs, "write",
                                                     out->fs_write,
                                                     HL_MANIFEST_MAX_PATHS, alloc);
    }
    JS_FreeValue(ctx, fs);

    /* env = [...] */
    out->env_count = read_js_string_array(ctx, manifest, "env",
                                            out->env,
                                            HL_MANIFEST_MAX_ENVS, alloc);

    /* secrets = [...]: names a "$VAR" may read, not env.get */
    out->secrets_count = read_js_string_array(ctx, manifest, "secrets",
                                                out->secrets,
                                                HL_MANIFEST_MAX_SECRETS, alloc);

    /* hosts = [...] */
    out->hosts_count = read_js_string_array(ctx, manifest, "hosts",
                                              out->hosts,
                                              HL_MANIFEST_MAX_HOSTS, alloc);

    /* csp = "policy-string" or false */
    JSValue csp_val = mjs_own(ctx, manifest, "csp");
    if (JS_IsString(csp_val)) {
        const char *csp_str = mjs_str(ctx, csp_val);
        if (csp_str && hl_manifest_csp_is_valid(csp_str)) {
            out->csp = hl_manifest_strdup(alloc, csp_str);
            out->csp_set = 1;
        }
        if (csp_str) JS_FreeCString(ctx, csp_str);
    } else if (JS_IsBool(csp_val) && !JS_ToBool(ctx, csp_val)) {
        out->csp = NULL;
        out->csp_set = 1;  /* explicitly disabled */
    }
    JS_FreeValue(ctx, csp_val);

    /* cors = { origins: [...], methods: "...", headers: "...",
     *          credentials: true, maxAge: 86400 } */
    JSValue cors_val = mjs_own(ctx, manifest, "cors");
    if (mjs_is_obj(ctx, cors_val)) {
        out->cors_set = 1;
        out->cors_origin_count = read_js_string_array(ctx, cors_val, "origins",
                                                        out->cors_origins,
                                                        HL_MANIFEST_MAX_CORS_ORIGINS,
                                                        alloc);

        JSValue methods_val = mjs_own(ctx, cors_val, "methods");
        if (JS_IsString(methods_val)) {
            const char *s = mjs_str(ctx, methods_val);
            if (s) {
                out->cors_methods = hl_manifest_strdup(alloc, s);
                JS_FreeCString(ctx, s);
            }
        }
        JS_FreeValue(ctx, methods_val);

        JSValue headers_val = mjs_own(ctx, cors_val, "headers");
        if (JS_IsString(headers_val)) {
            const char *s = mjs_str(ctx, headers_val);
            if (s) {
                out->cors_headers = hl_manifest_strdup(alloc, s);
                JS_FreeCString(ctx, s);
            }
        }
        JS_FreeValue(ctx, headers_val);

        JSValue creds_val = mjs_own(ctx, cors_val, "credentials");
        if (JS_IsBool(creds_val))
            out->cors_credentials = JS_ToBool(ctx, creds_val);
        JS_FreeValue(ctx, creds_val);

        JSValue age_val = mjs_own(ctx, cors_val, "maxAge");
        if (JS_IsNumber(age_val)) {
            int32_t age = 0;
            JS_ToInt32(ctx, &age, age_val);
            out->cors_max_age = age;
        }
        JS_FreeValue(ctx, age_val);
    }
    JS_FreeValue(ctx, cors_val);

    /* wasm: { heap, stack, gas, timeoutMs, maxInput, maxOutput } */
    JSValue wasm_val = mjs_own(ctx, manifest, "wasm");
    if (mjs_is_obj(ctx, wasm_val)) {
        const int64_t u32 = (int64_t)UINT32_MAX;
        out->wasm_heap       = (uint32_t)mjs_wasm_limit(ctx, wasm_val, "heap", u32);
        out->wasm_stack      = (uint32_t)mjs_wasm_limit(ctx, wasm_val, "stack", u32);
        out->wasm_gas        = mjs_wasm_limit(ctx, wasm_val, "gas", INT64_MAX / 2);
        out->wasm_timeout_ms = (uint32_t)mjs_wasm_limit(ctx, wasm_val, "timeoutMs", u32);
        out->wasm_max_input  = (uint32_t)mjs_wasm_limit(ctx, wasm_val, "maxInput", u32);
        out->wasm_max_output = (uint32_t)mjs_wasm_limit(ctx, wasm_val, "maxOutput", u32);
    }
    JS_FreeValue(ctx, wasm_val);

    /* http: { timeoutMs }: the app-wide outbound HTTP timeout. As for wasm,
     * a number of at least 1 (capped); anything else is absent. The bindings
     * clamp it to each path's ceiling (hull/limits/http.h). */
    JSValue http_val = mjs_own(ctx, manifest, "http");
    if (mjs_is_obj(ctx, http_val)) {
        out->http_timeout_ms = (uint32_t)mjs_wasm_limit(ctx, http_val, "timeoutMs",
                                                        (int64_t)INT32_MAX);
        /* http.unixSockets: the sockets an http+unix:// URL may dial (#1228).
         * The Lua spelling unix_sockets is taken too, as exec's host takes
         * both; both at once, anything but an array, a non-string entry or
         * more than the cap marks the list invalid (refused at load). */
        JSValue us_c = mjs_own(ctx, http_val, "unixSockets");
        JSValue us_s = mjs_own(ctx, http_val, "unix_sockets");
        int has_c = !JS_IsUndefined(us_c), has_s = !JS_IsUndefined(us_s);
        if (has_c && has_s) {
            out->http_unix_invalid = 1;
        } else if (has_c || has_s) {
            JSValueConst arr = has_c ? us_c : us_s;
            int32_t n = JS_IsArray(ctx, arr) == 1 ? mjs_len(ctx, arr) : -1;
            if (n < 0 || n > HL_MANIFEST_MAX_HTTP_UNIX) out->http_unix_invalid = 1;
            for (int32_t i = 0; !out->http_unix_invalid && i < n; i++) {
                JSValue elem = mjs_elem(ctx, arr, (uint32_t)i);
                const char *str = JS_IsString(elem) ? mjs_str(ctx, elem) : NULL;
                const char *copy = str ? hl_manifest_strdup(alloc, str) : NULL;
                if (str) JS_FreeCString(ctx, str);
                if (copy) out->http_unix_sockets[out->http_unix_socket_count++] = copy;
                else out->http_unix_invalid = 1;
                JS_FreeValue(ctx, elem);
            }
        }
        JS_FreeValue(ctx, us_c);
        JS_FreeValue(ctx, us_s);
    }
    JS_FreeValue(ctx, http_val);

    /* net: { unixSocket: { paths: [...] } }: the sockets unixSocket.exchange
     * may dial (hull/net/unix-socket). The Lua spelling unix_socket is taken
     * too; both at once, anything but objects holding an array of at most the
     * cap of strings marks it invalid (refused at load). */
    JSValue net_val = mjs_own(ctx, manifest, "net");
    JSValue unix_val = JS_UNDEFINED;
    if (mjs_is_obj(ctx, net_val)) {
        JSValue us_c = mjs_own(ctx, net_val, "unixSocket");
        JSValue us_s = mjs_own(ctx, net_val, "unix_socket");
        if (!JS_IsUndefined(us_c) && !JS_IsUndefined(us_s)) {
            out->unix_socket_invalid = 1;
            JS_FreeValue(ctx, us_s);
            unix_val = us_c;
        } else {
            unix_val = JS_IsUndefined(us_c) ? us_s : us_c;
        }
    }
    JS_FreeValue(ctx, net_val);
    if (mjs_is_obj(ctx, unix_val)) {
        JSValue arr = mjs_own(ctx, unix_val, "paths");
        if (!JS_IsUndefined(arr)) {
            int32_t n = JS_IsArray(ctx, arr) == 1 ? mjs_len(ctx, arr) : -1;
            if (n < 0 || n > HL_MANIFEST_MAX_UNIX_SOCKETS) out->unix_socket_invalid = 1;
            for (int32_t i = 0; !out->unix_socket_invalid && i < n; i++) {
                JSValue elem = mjs_elem(ctx, arr, (uint32_t)i);
                const char *str = JS_IsString(elem) ? mjs_str(ctx, elem) : NULL;
                const char *copy = str ? hl_manifest_strdup(alloc, str) : NULL;
                if (str) JS_FreeCString(ctx, str);
                if (copy) out->unix_socket_paths[out->unix_socket_path_count++] = copy;
                else out->unix_socket_invalid = 1;
                JS_FreeValue(ctx, elem);
            }
        }
        JS_FreeValue(ctx, arr);
    } else if (!JS_IsUndefined(unix_val) && !JS_IsNull(unix_val)) {
        out->unix_socket_invalid = 1;
    }
    JS_FreeValue(ctx, unix_val);

    /* limits: { vmThread, vmThreadGraceMs, vmThreadCeilingMs, requestMs,
     * callbackMs }: --vm-thread from the manifest, and the app's run
     * deadlines (cap/run_watchdog.h). The numbers as for wasm (at least 1,
     * capped to a day); anything else is absent. */
    JSValue lim_val = mjs_own(ctx, manifest, "limits");
    if (mjs_is_obj(ctx, lim_val)) {
        JSValue vt = mjs_own(ctx, lim_val, "vmThread");
        if (JS_IsBool(vt))
            out->vm_thread = JS_ToBool(ctx, vt);
        JS_FreeValue(ctx, vt);
        out->vm_thread_grace_ms = (uint32_t)mjs_wasm_limit(
            ctx, lim_val, "vmThreadGraceMs", (int64_t)86400000);
        out->vm_thread_ceiling_ms = (uint32_t)mjs_wasm_limit(
            ctx, lim_val, "vmThreadCeilingMs", (int64_t)86400000);
        out->limits_request_ms = (uint32_t)mjs_wasm_limit(
            ctx, lim_val, "requestMs", (int64_t)86400000);
        out->limits_callback_ms = (uint32_t)mjs_wasm_limit(
            ctx, lim_val, "callbackMs", (int64_t)86400000);
        /* Input ceilings and request concurrency: jsonMaxDepth, jsonMaxKeys,
         * regexpMaxSource, normalizeMaxInput, perIpConcurrency, perIpConnections,
         * trustedProxies: [...], routeConcurrency: { [pattern]: N }
         * (hull/limits/input.h). Numbers as for wasm; perIpConcurrency / perIpConnections also
         * takes 0 (cap off). */
        out->limits.json_max_depth = (uint32_t)mjs_wasm_limit(ctx, lim_val,
            "jsonMaxDepth", (int64_t)HL_INPUT_JSON_MAX_DEPTH_CEIL);
        out->limits.json_max_keys = (uint32_t)mjs_wasm_limit(ctx, lim_val,
            "jsonMaxKeys", (int64_t)HL_INPUT_JSON_MAX_KEYS_CEIL);
        out->limits.regexp_max_source = (uint32_t)mjs_wasm_limit(ctx, lim_val,
            "regexpMaxSource", (int64_t)HL_INPUT_REGEXP_MAX_SOURCE_CEIL);
        out->limits.normalize_max_input = (uint32_t)mjs_wasm_limit(ctx, lim_val,
            "normalizeMaxInput", (int64_t)HL_INPUT_NORMALIZE_MAX_INPUT_CEIL);
        JSValue pip = mjs_own(ctx, lim_val, "perIpConcurrency");
        if (JS_IsNumber(pip)) {
            double d = -1;
            JS_ToFloat64(ctx, &d, pip);   /* a number: runs no app code */
            if (mjs_count_limit(d, HL_REQ_PER_IP_CEIL, &out->limits.per_ip))
                out->limits.per_ip_set = 1;
        }
        JS_FreeValue(ctx, pip);
        JSValue pic = mjs_own(ctx, lim_val, "perIpConnections");
        if (JS_IsNumber(pic)) {
            double d = -1;
            JS_ToFloat64(ctx, &d, pic);   /* a number: runs no app code */
            if (mjs_count_limit(d, HL_REQ_PER_IP_CEIL,
                                &out->limits.per_ip_conn))
                out->limits.per_ip_conn_set = 1;
        }
        JS_FreeValue(ctx, pic);
        out->limits.trusted_proxy_count = read_js_string_array(ctx, lim_val,
            "trustedProxies", out->limits.trusted_proxies,
            HL_MANIFEST_MAX_TRUSTED_PROXIES, alloc);
        JSValue rc = mjs_own(ctx, lim_val, "routeConcurrency");
        if (mjs_is_obj(ctx, rc)) {
            JSPropertyEnum *props = NULL;
            uint32_t prop_count = 0;
            if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, rc,
                                        JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                for (uint32_t i = 0; i < prop_count; i++) {
                    if (out->limits.route_count < HL_MANIFEST_MAX_ROUTE_LIMITS) {
                        size_t nlen = 0;
                        const char *name = JS_AtomToCStringLen(ctx, &nlen, props[i].atom);
                        JSValue vv = mjs_own_atom(ctx, rc, props[i].atom);
                        double d = 0;
                        if (name && !memchr(name, '\0', nlen) && name[0] == '/' &&
                            JS_IsNumber(vv)) {
                            JS_ToFloat64(ctx, &d, vv);
                            if (d >= 1) {
                                const char *copy = hl_manifest_strdup(alloc, name);
                                if (copy) {
                                    int n = out->limits.route_count++;
                                    out->limits.route_patterns[n] = copy;
                                    out->limits.route_max[n] =
                                        d >= (double)HL_REQ_PER_IP_CEIL
                                            ? HL_REQ_PER_IP_CEIL : (uint32_t)d;
                                }
                            }
                        }
                        if (name) JS_FreeCString(ctx, name);
                        JS_FreeValue(ctx, vv);
                    }
                    JS_FreeAtom(ctx, props[i].atom);
                }
                js_free(ctx, props);
            } else {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
        }
        JS_FreeValue(ctx, rc);
    }
    JS_FreeValue(ctx, lim_val);

    /* gpu: true  OR  gpu: { devices: [0, 1] } */
    JSValue gpu_val = mjs_own(ctx, manifest, "gpu");
    if (mjs_is_obj(ctx, gpu_val)) {
        out->gpu = 1;
        /* gpu.dynamicShaders: true - runtime WGSL source in a built binary
         * (audit convergence §7.3). Only the boolean true opts in. */
        JSValue dyn = mjs_own(ctx, gpu_val, "dynamicShaders");
        out->gpu_dynamic_shaders = JS_IsBool(dyn) && JS_ToBool(ctx, dyn);
        JS_FreeValue(ctx, dyn);
        JSValue devs = mjs_own(ctx, gpu_val, "devices");
        if (JS_IsArray(ctx, devs) == 1) {
            int32_t len = mjs_len(ctx, devs);
            int listed = 0;
            for (int32_t i = 0; i < len && out->gpu_device_count < HL_GPU_MAX_DEVICES; i++) {
                JSValue elem = mjs_elem(ctx, devs, (uint32_t)i);
                /* Every element counts as listed, whatever its type (audit
                 * 24: only numbers did, so ["0"] listed nothing and meant
                 * every device); a non-number is ignored like a bad index. */
                listed++;
                if (!JS_IsNumber(elem)) {
                    log_warn("[manifest] gpu.devices[%d] - expected an "
                             "integer 0..%d, ignored", (int)i,
                             HL_GPU_MAX_DEVICES - 1);
                } else {
                    /* A device index is an integer 0..HL_GPU_MAX_DEVICES-1:
                     * the sandbox builds /dev/dri/renderD<128 + d> from it,
                     * which overflowed for a huge one (audit 23). */
                    double d = -1;
                    if (JS_ToFloat64(ctx, &d, elem) == 0 && d >= 0 &&
                        d < HL_GPU_MAX_DEVICES && d == (double)(int)d)
                        out->gpu_devices[out->gpu_device_count++] = (int)d;
                    else
                        log_warn("[manifest] gpu.devices[%d] - expected an "
                                 "integer 0..%d, ignored", (int)i,
                                 HL_GPU_MAX_DEVICES - 1);
                }
                JS_FreeValue(ctx, elem);
            }
            /* Every listed device ignored: an empty list means "all devices",
             * so fail closed instead of widening to every device. */
            if (listed > 0 && out->gpu_device_count == 0) {
                log_warn("[manifest] gpu.devices lists no valid device - gpu disabled");
                out->gpu = 0;
                out->gpu_devices_invalid = 1;
            }
        } else if (!JS_IsUndefined(devs)) {
            /* devices: "0" or 0: a restriction that is not a list must not
             * read as "no restriction" (audit 24). */
            log_warn("[manifest] gpu.devices must be an array of device "
                     "indices - gpu disabled");
            out->gpu = 0;
            out->gpu_devices_invalid = 1;
        }
        JS_FreeValue(ctx, devs);
    } else if (JS_IsBool(gpu_val)) {
        out->gpu = JS_ToBool(ctx, gpu_val);
    }
    JS_FreeValue(ctx, gpu_val);

    /* compute: true */
    JSValue compute_val = mjs_own(ctx, manifest, "compute");
    if (JS_IsBool(compute_val))
        out->compute = JS_ToBool(ctx, compute_val);
    JS_FreeValue(ctx, compute_val);

    /* tui: true */
    JSValue tui_val = mjs_own(ctx, manifest, "tui");
    if (JS_IsBool(tui_val))
        out->tui = JS_ToBool(ctx, tui_val);
    JS_FreeValue(ctx, tui_val);

    mx_exec(ctx, manifest, out, alloc);

    /* state: { name: "hsctl" } - the per-user state directory
     * (shared/state_dir.h); an unusable name fails the extraction, as in
     * manifest_lua.c. */
    JSValue state_val = mjs_own(ctx, manifest, "state");
    if (JS_IsObject(state_val)) {
        JSValue name_val = mjs_own(ctx, state_val, "name");
        const char *sname = JS_IsString(name_val) ? mjs_str(ctx, name_val) : NULL;
        int ok = hl_state_dir_name_valid(sname);
        if (ok) out->state_name = hl_manifest_strdup(alloc, sname);
        if (sname) JS_FreeCString(ctx, sname);
        JS_FreeValue(ctx, name_val);
        JS_FreeValue(ctx, state_val);
        if (!ok) {
            log_error("[manifest] state.name must be a directory name: [a-z0-9] "
                      "then up to 63 of [a-z0-9._-], no \"..\"");
            out->state_invalid = 1;   /* the entry point refuses to start */
        }
    } else if (!JS_IsUndefined(state_val) && !JS_IsNull(state_val)) {
        JS_FreeValue(ctx, state_val);
        log_error("[manifest] state must be an object: state: { name: \"...\" }");
        out->state_invalid = 1;
    } else {
        JS_FreeValue(ctx, state_val);
    }

    /* modules: ["hull/crypto@1", "hull/db@1", ...] - an array of
     * canonical spec strings. The local variable / imported identifier
     * is a plain JS binding (the user chooses the name); the manifest
     * only declares which canonical modules are in scope.
     *
     * For back-compat we also accept the legacy object form when the
     * value is a non-array object (`{ crypto: "hull/crypto@1" }`) -
     * keys are ignored as cosmetic labels.
     *
     * Presence of `modules` (array OR object, even empty) sets
     * `modules_declared = 1`. */
    JSValue modules_val = mjs_own(ctx, manifest, "modules");

    if (JS_IsArray(ctx, modules_val) == 1) {
        out->modules_declared = 1;
        int32_t len = mjs_len(ctx, modules_val);
        if (len > HL_MANIFEST_MAX_MODULES)
            log_warn("[manifest] modules array exceeds "
                     "HL_MANIFEST_MAX_MODULES (%d), truncated",
                     HL_MANIFEST_MAX_MODULES);
        for (int32_t i = 0;
             i < len && out->modules_count < HL_MANIFEST_MAX_MODULES;
             i++) {
            JSValue elem = mjs_elem(ctx, modules_val, (uint32_t)i);
            if (JS_IsString(elem)) {
                const char *spec = mjs_str(ctx, elem);
                if (spec) {
                    /* Trailing '?' marks the module optional (skip, not error,
                     * when its build cap is absent); sits after the major. */
                    size_t speclen = strlen(spec);
                    int optional = (speclen > 0 && spec[speclen - 1] == '?');
                    const char *at = strchr(spec, '@');
                    if (at && at != spec) {
                        char *end = NULL;
                        long v = strtol(at + 1, &end, 10);
                        int end_ok = (*end == '\0') ||
                                     (optional && end[0] == '?' && end[1] == '\0');
                        if (end != at + 1 && end_ok &&
                            v >= 1 && v <= 255) {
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
                        } else {
                            log_warn("[manifest] modules[%d] = %s - invalid "
                                     "major version, ignored", (int)i, spec);
                        }
                    } else {
                        log_warn("[manifest] modules[%d] = %s - expected "
                                 "\"vendor/name@version\", ignored",
                                 (int)i, spec);
                    }
                    JS_FreeCString(ctx, spec);
                }
            }
            JS_FreeValue(ctx, elem);
        }
    } else if (mjs_is_obj(ctx, modules_val)) {
        out->modules_declared = 1;
        JSPropertyEnum *props = NULL;
        uint32_t prop_count = 0;
        if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, modules_val,
                                    JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
            for (uint32_t i = 0; i < prop_count; i++) {
                if (out->modules_count >= HL_MANIFEST_MAX_MODULES) {
                    log_warn("[manifest] modules object exceeds HL_MANIFEST_MAX_MODULES (%d), truncated",
                             HL_MANIFEST_MAX_MODULES);
                    for (uint32_t j = i; j < prop_count; j++)
                        JS_FreeAtom(ctx, props[j].atom);
                    break;
                }
                const char *alias = JS_AtomToCString(ctx, props[i].atom);
                JSValue v_val = mjs_own_atom(ctx, modules_val, props[i].atom);
                if (alias && JS_IsString(v_val)) {
                    const char *spec = mjs_str(ctx, v_val);
                    if (spec) {
                        size_t speclen = strlen(spec);
                        int optional = (speclen > 0 && spec[speclen - 1] == '?');
                        const char *at = strchr(spec, '@');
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
                        JS_FreeCString(ctx, spec);
                    }
                }
                if (alias) JS_FreeCString(ctx, alias);
                JS_FreeValue(ctx, v_val);
                JS_FreeAtom(ctx, props[i].atom);
            }
            js_free(ctx, props);
        }
    }
    JS_FreeValue(ctx, modules_val);

    /* databases: { named: { cache: "./cache.db", primary: "$DATABASE_URL" },
     *              dynamic: { hosts: [...], schemes: [...] } }
     * named: name -> DSN string (a "$VAR"/"${VAR}" value is an env ref resolved
     *   at open; a value that merely contains '$' is literal).
     * dynamic: the db.open(dsn) allowlist. Mirror of the Lua parser. */
    JSValue db_val = mjs_own(ctx, manifest, "databases");
    if (mjs_is_obj(ctx, db_val)) {
        out->databases.declared = 1;

        JSValue named = mjs_own(ctx, db_val, "named");
        if (mjs_is_obj(ctx, named)) {
            JSPropertyEnum *props = NULL;
            uint32_t prop_count = 0;
            if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, named,
                                        JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                for (uint32_t i = 0; i < prop_count; i++) {
                    if (out->databases.named_count >= HL_MANIFEST_MAX_DATABASES) {
                        log_warn("[manifest] databases.named exceeds "
                                 "HL_MANIFEST_MAX_DATABASES (%d), truncated",
                                 HL_MANIFEST_MAX_DATABASES);
                        for (uint32_t j = i; j < prop_count; j++)
                            JS_FreeAtom(ctx, props[j].atom);
                        break;
                    }
                    size_t name_len = 0;
                    const char *name = JS_AtomToCStringLen(ctx, &name_len, props[i].atom);
                    if (name && memchr(name, '\0', name_len)) {   /* "a\0b" is not "a" */
                        JS_FreeCString(ctx, name);
                        name = NULL;
                    }
                    JSValue v_val = mjs_own_atom(ctx, named, props[i].atom);
                    const char *dsn_copy = NULL;
                    int session_control = 0;
                    /* { dsn: "...", sessionControl: true } (session_control
                     * is accepted too): own data properties only, as every
                     * manifest read. Replaced by its DSN below. */
                    if (mjs_is_obj(ctx, v_val)) {
                        JSValue sc = mjs_own(ctx, v_val, "sessionControl");
                        if (JS_IsUndefined(sc)) {
                            JS_FreeValue(ctx, sc);
                            sc = mjs_own(ctx, v_val, "session_control");
                        }
                        if (JS_IsBool(sc))
                            session_control = JS_ToBool(ctx, sc);
                        else if (!JS_IsUndefined(sc) && !JS_IsNull(sc))
                            log_warn("[manifest] databases.named.%s.sessionControl: "
                                     "expected a boolean, ignored", name ? name : "?");
                        JS_FreeValue(ctx, sc);
                        JSValue d = mjs_own(ctx, v_val, "dsn");
                        JS_FreeValue(ctx, v_val);
                        v_val = d;
                    }
                    if (JS_IsString(v_val)) {
                        const char *s = mjs_str(ctx, v_val);
                        if (s) { dsn_copy = hl_manifest_strdup(alloc, s);
                                 JS_FreeCString(ctx, s); }
                    }
                    if (name && name[0] && dsn_copy && dsn_copy[0]) {
                        const char *ncopy = hl_manifest_strdup(alloc, name);
                        if (ncopy) {
                            out->databases.named[out->databases.named_count].name = ncopy;
                            out->databases.named[out->databases.named_count].dsn  = dsn_copy;
                            out->databases.named[out->databases.named_count].session_control =
                                session_control;
                            out->databases.named_count++;
                        }
                    } else {
                        log_warn("[manifest] databases.named.%s: expected a DSN "
                                 "string, ignored", name ? name : "?");
                    }
                    if (name) JS_FreeCString(ctx, name);
                    JS_FreeValue(ctx, v_val);
                    JS_FreeAtom(ctx, props[i].atom);
                }
                js_free(ctx, props);
            }
        }
        JS_FreeValue(ctx, named);

        JSValue dyn = mjs_own(ctx, db_val, "dynamic");
        if (mjs_is_obj(ctx, dyn)) {
            out->databases.dynamic.declared = 1;
            out->databases.dynamic.host_count =
                read_js_string_array(ctx, dyn, "hosts",
                                     out->databases.dynamic.hosts,
                                     HL_MANIFEST_MAX_DB_HOSTS, alloc);
            out->databases.dynamic.scheme_count =
                read_js_string_array(ctx, dyn, "schemes",
                                     out->databases.dynamic.schemes,
                                     HL_MANIFEST_MAX_DB_SCHEMES, alloc);
        }
        JS_FreeValue(ctx, dyn);

        JSValue internal = mjs_own(ctx, db_val, "internal");
        if (JS_IsString(internal)) {
            const char *s = mjs_str(ctx, internal);
            if (s && s[0])
                out->databases.internal = hl_manifest_strdup(alloc, s);
            if (s) JS_FreeCString(ctx, s);
        } else if (!JS_IsUndefined(internal) && !JS_IsNull(internal)) {
            log_warn("[manifest] databases.internal: expected a DSN string");
        }
        JS_FreeValue(ctx, internal);

        if (out->databases.named_count == 0 && !out->databases.dynamic.declared
            && !out->databases.internal)
            log_warn("[manifest] databases has no `named` or `dynamic` entry; "
                     "named connections now go under databases.named = {...}");
    }
    JS_FreeValue(ctx, db_val);

    /* kv: { dynamic: { hosts: [...], schemes: [...] } }
     * The kv.open({backend:"valkey", dsn}) allowlist (mirror of databases.dynamic
     * and the Lua parser). Every KV scheme is a network scheme gated by hosts. */
    JSValue kv_val = mjs_own(ctx, manifest, "kv");
    if (mjs_is_obj(ctx, kv_val)) {
        out->kv.declared = 1;
        JSValue kdyn = mjs_own(ctx, kv_val, "dynamic");
        if (mjs_is_obj(ctx, kdyn)) {
            out->kv.dynamic.declared = 1;
            out->kv.dynamic.host_count =
                read_js_string_array(ctx, kdyn, "hosts",
                                     out->kv.dynamic.hosts,
                                     HL_MANIFEST_MAX_DB_HOSTS, alloc);
            out->kv.dynamic.scheme_count =
                read_js_string_array(ctx, kdyn, "schemes",
                                     out->kv.dynamic.schemes,
                                     HL_MANIFEST_MAX_DB_SCHEMES, alloc);
        }
        JS_FreeValue(ctx, kdyn);
    }
    JS_FreeValue(ctx, kv_val);

    /* ssh: { connect: { hosts: [...], ports: [...], users: [...] },
     *       tunnel:  { hosts: [...], ports: [...] } }
     * The mirror of the Lua parser: the only manifest key that grants
     * outbound stream authority, granted to the SSH stdlib (HlManifestSsh).
     * `tunnel` is a separate grant - which relay may be dialled - with no
     * users; absent, no tunnel is permitted. */
    JSValue ssh_val = mjs_own(ctx, manifest, "ssh");
    if (mjs_is_obj(ctx, ssh_val)) {
        out->ssh.declared = 1;
        JSValue sconn = mjs_own(ctx, ssh_val, "connect");
        if (mjs_is_obj(ctx, sconn)) {
            out->ssh.connect.declared = 1;
            out->ssh.connect.host_count =
                read_js_string_array(ctx, sconn, "hosts", out->ssh.connect.hosts,
                                     HL_MANIFEST_MAX_NET_HOSTS, alloc);
            out->ssh.user_count =
                read_js_string_array(ctx, sconn, "users", out->ssh.users,
                                     HL_MANIFEST_MAX_SSH_USERS, alloc);
            out->ssh.connect.port_count =
                read_js_port_array(ctx, sconn, out->ssh.connect.ports);
        }
        JS_FreeValue(ctx, sconn);
        JSValue stun = mjs_own(ctx, ssh_val, "tunnel");
        if (mjs_is_obj(ctx, stun)) {
            out->ssh.tunnel.declared = 1;
            out->ssh.tunnel.host_count =
                read_js_string_array(ctx, stun, "hosts", out->ssh.tunnel.hosts,
                                     HL_MANIFEST_MAX_NET_HOSTS, alloc);
            out->ssh.tunnel.port_count =
                read_js_port_array(ctx, stun, out->ssh.tunnel.ports);
        }
        JS_FreeValue(ctx, stun);
    }
    JS_FreeValue(ctx, ssh_val);

    /* allowDynamicCode: true - opt-in to JIT / runtime codegen.
     * Rejected by hl_sandbox_apply unless --no-sandbox.
     * Also accept the snake_case form for parity with the Lua manifest. */
    JSValue adc_val = mjs_own(ctx, manifest, "allowDynamicCode");
    if (JS_IsUndefined(adc_val)) {
        JS_FreeValue(ctx, adc_val);
        adc_val = mjs_own(ctx, manifest, "allow_dynamic_code");
    }
    if (JS_IsBool(adc_val))
        out->allow_dynamic_code = JS_ToBool(ctx, adc_val);
    JS_FreeValue(ctx, adc_val);
    if (out->allow_dynamic_code)
        log_warn("[manifest] allowDynamicCode=true - kernel sandbox "
                 "will fail closed unless --no-sandbox is set");

    /* allowDynamicLibraries: true - opt-in to dlopen() of native libs. */
    JSValue adl_val = mjs_own(ctx, manifest, "allowDynamicLibraries");
    if (JS_IsUndefined(adl_val)) {
        JS_FreeValue(ctx, adl_val);
        adl_val = mjs_own(ctx, manifest, "allow_dynamic_libraries");
    }
    if (JS_IsBool(adl_val))
        out->allow_dynamic_libraries = JS_ToBool(ctx, adl_val);
    JS_FreeValue(ctx, adl_val);
    if (out->allow_dynamic_libraries)
        log_warn("[manifest] allowDynamicLibraries=true - kernel sandbox "
                 "will fail closed unless --no-sandbox is set");

    JS_FreeValue(ctx, manifest);
    return 0;
}


/* ── hl_manifest_json_js ─────────────────────────────────────────────── */

typedef struct { char *p; size_t len, cap; int oom; } MjBuf;

static void mj_put(MjBuf *b, const char *s, size_t n)
{
    if (b->oom) return;
    if (n > SIZE_MAX / 2 - b->len) { b->oom = 1; return; }
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->len + n + 1) cap *= 2;
        char *np = realloc(b->p, cap);
        if (!np) { b->oom = 1; return; }
        b->p = np;
        b->cap = cap;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void mj_str(MjBuf *b, const char *s, size_t n)
{
    mj_put(b, "\"", 1);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        char esc[8];
        if (c == '"' || c == '\\') {
            esc[0] = '\\'; esc[1] = (char)c;
            mj_put(b, esc, 2);
        } else if (c < 0x20) {
            snprintf(esc, sizeof esc, "\\u%04x", c);
            mj_put(b, esc, 6);
        } else {
            mj_put(b, (const char *)&s[i], 1);
        }
    }
    mj_put(b, "\"", 1);
}

/* Encode @p v. Objects and arrays are walked through their OWN properties
 * (JS_GetOwnProperty: no getter runs, nothing is inherited); only data
 * properties holding JSON values are accepted. */
static int mj_value(JSContext *ctx, MjBuf *b, JSValueConst v, int depth)
{
    if (depth > 32) return -1;
    if (JS_IsNull(v))  { mj_put(b, "null", 4); return 0; }
    if (JS_IsBool(v))  {
        if (JS_ToBool(ctx, v)) mj_put(b, "true", 4); else mj_put(b, "false", 5);
        return 0;
    }
    if (JS_IsNumber(v)) {
        double d = 0;
        if (JS_ToFloat64(ctx, &d, v) != 0 || d != d || d - d != 0) return -1;
        size_t n = 0;
        const char *s = JS_ToCStringLen(ctx, &n, v);   /* a primitive: no user code */
        if (!s) { JS_FreeValue(ctx, JS_GetException(ctx)); return -1; }
        mj_put(b, s, n);
        JS_FreeCString(ctx, s);
        return 0;
    }
    if (JS_IsString(v)) {
        size_t n = 0;
        const char *s = JS_ToCStringLen(ctx, &n, v);
        if (!s) { JS_FreeValue(ctx, JS_GetException(ctx)); return -1; }
        mj_str(b, s, n);
        JS_FreeCString(ctx, s);
        return 0;
    }
    if (!JS_IsObject(v) || JS_IsFunction(ctx, v)) return -1;

    int is_arr = JS_IsArray(ctx, v);
    if (is_arr < 0) { JS_FreeValue(ctx, JS_GetException(ctx)); return -1; }
    JSPropertyEnum *tab = NULL;
    uint32_t n = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &n, v,
                               JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return -1;
    }
    int rc = 0, first = 1;
    mj_put(b, is_arr ? "[" : "{", 1);
    for (uint32_t i = 0; i < n && rc == 0; i++) {
        JSPropertyDescriptor d;
        int has = JS_GetOwnProperty(ctx, &d, v, tab[i].atom);
        if (has < 0) { JS_FreeValue(ctx, JS_GetException(ctx)); rc = -1; break; }
        if (!has) continue;
        if (d.flags & JS_PROP_GETSET) {
            rc = -1;                       /* an accessor is not data */
        } else {
            if (!first) mj_put(b, ",", 1);
            first = 0;
            if (!is_arr) {
                /* Length-exact: a key with a NUL ("hosts\0") was cut at
                 * the NUL and encoded as a second "hosts" (L3). */
                size_t kl = 0;
                const char *k = JS_AtomToCStringLen(ctx, &kl, tab[i].atom);
                if (!k) { JS_FreeValue(ctx, JS_GetException(ctx)); rc = -1; }
                else {
                    if (memchr(k, '\0', kl)) rc = -1;
                    else { mj_str(b, k, kl); mj_put(b, ":", 1); }
                    JS_FreeCString(ctx, k);
                }
            }
            if (rc == 0) rc = mj_value(ctx, b, d.value, depth + 1);
        }
        JS_FreeValue(ctx, d.value);
        JS_FreeValue(ctx, d.getter);
        JS_FreeValue(ctx, d.setter);
    }
    for (uint32_t i = 0; i < n; i++) JS_FreeAtom(ctx, tab[i].atom);
    js_free(ctx, tab);
    mj_put(b, is_arr ? "]" : "}", 1);
    return rc;
}

int hl_manifest_json_js(JSContext *ctx, char **out, size_t *out_len)
{
    *out = NULL;
    *out_len = 0;
    /* The same C-held value the extractor reads (mjs_stored). */
    JSValue m = mjs_stored(ctx);
    if (JS_IsUndefined(m)) return 0;
    if (!mjs_is_obj(ctx, m)) { JS_FreeValue(ctx, m); return -1; }
    MjBuf b = {0};
    int rc = mj_value(ctx, &b, m, 0);
    JS_FreeValue(ctx, m);
    if (rc != 0 || b.oom || !b.p) { free(b.p); return -1; }
    *out = b.p;
    *out_len = b.len;
    return 0;
}

#endif /* HL_ENABLE_JS */
