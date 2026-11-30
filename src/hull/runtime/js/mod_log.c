/*
 * mod_log.c - hull:log module (structured logging)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "mod_buffer.h"
#include "log.h"
#include "internal.h"   /* hl_js_export_frozen (audit 18) */
#include "hull/shared/work_charge.h"   /* hl_work_bytes_units */
#include "hull/shared/log_record.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

/* Write each argument as one log record: converted (a toString / valueOf
 * that throws fails the call - it was skipped and the call returned with
 * the exception pending), charged 1 unit per 8 bytes before the write (log
 * output was free), and with CR and LF written as the two characters \r
 * and \n, so app text cannot start a forged log line (audit 24). Shared by
 * hull:log and the console polyfill. Returns 0, or -1 with an exception
 * pending. */
int hl_js_log_args(JSContext *ctx, int level, const char *file,
                   const char *tag, int argc, JSValueConst *argv)
{
    /* The call, then every argument is a record of its own (audit 41: the
     * bytes alone were charged, so log.info("") - a timestamp, an escape
     * pass and an unbuffered stderr write - was free, and an 8-argument
     * console.log loop ran ~590 s per budget). */
    if (hl_js_budget_charge(ctx, HL_WORK_LOG_CALL_UNITS) < 0) return -1;
    for (int i = 0; i < argc; i++) {
        size_t len = 0;
        const char *str = JS_ToCStringLen(ctx, &len, argv[i]);
        if (!str) return -1;
        if (hl_js_budget_charge(ctx, hl_work_log_record_units(len)) < 0) {
            JS_FreeCString(ctx, str);
            return -1;
        }
        size_t extra = 0;
        for (size_t k = 0; k < len; k++)
            if (str[k] == '\r' || str[k] == '\n') extra++;
        if (extra == 0) {
            log_log(level, file, 0, "%s %s", tag, str);
            JS_FreeCString(ctx, str);
            continue;
        }
        char *esc = (len > SIZE_MAX - extra - 1) ? NULL
                  : js_malloc(ctx, len + extra + 1);
        if (!esc) {
            JS_FreeCString(ctx, str);
            if (!JS_HasException(ctx)) JS_ThrowOutOfMemory(ctx);
            return -1;
        }
        size_t o = 0;
        for (size_t k = 0; k < len; k++) {
            char c = str[k];
            if (c == '\r' || c == '\n') {
                esc[o++] = '\\';
                esc[o++] = c == '\r' ? 'r' : 'n';
            } else {
                esc[o++] = c;
            }
        }
        esc[o] = '\0';
        log_log(level, file, 0, "%s %s", tag, esc);
        js_free(ctx, esc);
        JS_FreeCString(ctx, str);
    }
    return 0;
}

/* ── log.record ──────────────────────────────────────────────────────
 *
 * The value is read without running app code: only a plain object (the
 * class of `{}`, so also a class instance or Object.create(null)) or an
 * array (the class of `[]`) is walked - a Proxy, a Date, a Map, a typed
 * array, a function is refused - and only through OWN data properties
 * (JS_GetOwnProperty runs no getter; an accessor is refused). No toJSON,
 * no Symbol.toPrimitive. Object keys keep their own order (enumerable string
 * keys); an `undefined` property is left out and an `undefined` element or a
 * hole is null, as JSON.stringify writes them; a BigInt is written as its
 * decimal digits; NaN / Infinity are null. A symbol is refused. A QuickJS
 * failure (out of memory, the budget's interrupt) is left pending and
 * propagated unchanged.
 */
typedef struct {
    HlLogRec  r;
    JSClassID object, array;
    void     *path[HL_LOG_RECORD_MAX_DEPTH + 2];
} JrCtx;

static void jr_value(JSContext *ctx, JSValueConst v, JrCtx *c, int depth);

/* An own data property (JS_UNDEFINED when absent). 0, or the error set. */
static int jr_own(JSContext *ctx, JSValueConst obj, JSAtom a, JSValue *out,
                  JrCtx *c)
{
    JSPropertyDescriptor d;
    *out = JS_UNDEFINED;
    int has = JS_GetOwnProperty(ctx, &d, obj, a);
    if (has < 0) return hl_logrec_fail(&c->r, HL_LOGREC_E_EXC);
    if (!has) return 0;
    JS_FreeValue(ctx, d.getter);
    JS_FreeValue(ctx, d.setter);
    if (d.flags & JS_PROP_GETSET) {
        JS_FreeValue(ctx, d.value);
        return hl_logrec_fail(&c->r, HL_LOGREC_E_ACCESSOR);
    }
    *out = d.value;
    return 0;
}

static void jr_array(JSContext *ctx, JSValueConst v, JrCtx *c, int depth)
{
    HlLogRec *r = &c->r;
    JSValue lv;
    JSAtom la = JS_NewAtom(ctx, "length");
    if (la == JS_ATOM_NULL) { hl_logrec_fail(r, HL_LOGREC_E_EXC); return; }
    int rc = jr_own(ctx, v, la, &lv, c);
    JS_FreeAtom(ctx, la);
    if (rc) return;
    double d = 0;
    if (!JS_IsNumber(lv) || JS_ToFloat64(ctx, &d, lv) != 0 || d < 0) {
        JS_FreeValue(ctx, lv);
        hl_logrec_fail(r, HL_LOGREC_E_TYPE);
        return;
    }
    JS_FreeValue(ctx, lv);
    /* Every element is an item: refuse a length past what is left before
     * walking it (a sparse array of length 2^32 - 1 holds no elements). */
    if (d > (double)(HL_LOG_RECORD_MAX_ITEMS - r->items)) {
        hl_logrec_fail(r, HL_LOGREC_E_SIZE);
        return;
    }
    uint32_t n = (uint32_t)d;
    hl_logrec_put(r, "[", 1);
    for (uint32_t i = 0; i < n && !r->err; i++) {
        if (i > 0) hl_logrec_put(r, ",", 1);
        JSAtom a = JS_NewAtomUInt32(ctx, i);
        if (a == JS_ATOM_NULL) { hl_logrec_fail(r, HL_LOGREC_E_EXC); break; }
        JSValue e;
        rc = jr_own(ctx, v, a, &e, c);
        JS_FreeAtom(ctx, a);
        if (rc) break;
        jr_value(ctx, e, c, depth + 1);   /* a hole / undefined: null */
        JS_FreeValue(ctx, e);
    }
    hl_logrec_put(r, "]", 1);
}

static void jr_object(JSContext *ctx, JSValueConst v, JrCtx *c, int depth)
{
    HlLogRec *r = &c->r;
    JSPropertyEnum *tab = NULL;
    uint32_t n = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &n, v,
                               JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) {
        hl_logrec_fail(r, HL_LOGREC_E_EXC);
        return;
    }
    if (n > HL_LOG_RECORD_MAX_ITEMS - r->items) {
        JS_FreePropertyEnum(ctx, tab, n);
        hl_logrec_fail(r, HL_LOGREC_E_SIZE);
        return;
    }
    int first = 1;
    hl_logrec_put(r, "{", 1);
    for (uint32_t i = 0; i < n && !r->err; i++) {
        if (hl_logrec_item(r) != 0) break;      /* the key */
        JSValue e;
        if (jr_own(ctx, v, tab[i].atom, &e, c)) break;
        if (JS_IsUndefined(e)) continue;          /* left out */
        size_t kl = 0;
        const char *k = JS_AtomToCStringLen(ctx, &kl, tab[i].atom);
        if (!k) {
            JS_FreeValue(ctx, e);
            hl_logrec_fail(r, HL_LOGREC_E_EXC);
            break;
        }
        if (!first) hl_logrec_put(r, ",", 1);
        first = 0;
        hl_logrec_string(r, k, kl);
        JS_FreeCString(ctx, k);
        hl_logrec_put(r, ":", 1);
        jr_value(ctx, e, c, depth + 1);
        JS_FreeValue(ctx, e);
    }
    JS_FreePropertyEnum(ctx, tab, n);
    hl_logrec_put(r, "}", 1);
}

static void jr_value(JSContext *ctx, JSValueConst v, JrCtx *c, int depth)
{
    HlLogRec *r = &c->r;
    if (r->err || hl_logrec_item(r) != 0) return;
    if (JS_IsNull(v) || JS_IsUndefined(v)) {
        hl_logrec_put(r, "null", 4);
        return;
    }
    if (JS_IsBool(v)) {
        if (JS_ToBool(ctx, v)) hl_logrec_put(r, "true", 4);
        else                   hl_logrec_put(r, "false", 5);
        return;
    }
    if (JS_IsNumber(v)) {
        double d = 0;
        if (JS_ToFloat64(ctx, &d, v) != 0) {    /* a number: no app code */
            hl_logrec_fail(r, HL_LOGREC_E_EXC);
            return;
        }
        if (!isfinite(d)) { hl_logrec_put(r, "null", 4); return; }
        /* QuickJS's own Number -> String: the shortest text that reads
         * back, as JSON.stringify writes it (-0 as 0). */
        size_t n = 0;
        const char *s = JS_ToCStringLen(ctx, &n, v);
        if (!s) { hl_logrec_fail(r, HL_LOGREC_E_EXC); return; }
        hl_logrec_put(r, s, n);
        JS_FreeCString(ctx, s);
        return;
    }
    if (JS_IsBigInt(ctx, v) || JS_IsString(v)) {
        /* A primitive: its conversion runs no app code. A string's lone
         * surrogate comes out as bytes that are not UTF-8: �. */
        size_t n = 0;
        const char *s = JS_ToCStringLen(ctx, &n, v);
        if (!s) { hl_logrec_fail(r, HL_LOGREC_E_EXC); return; }
        if (JS_IsString(v)) hl_logrec_string(r, s, n);
        else                hl_logrec_put(r, s, n);
        JS_FreeCString(ctx, s);
        return;
    }
    if (!JS_IsObject(v)) {                       /* a symbol */
        hl_logrec_fail(r, HL_LOGREC_E_TYPE);
        return;
    }
    JSClassID id = JS_GetClassID(v);
    if (id != c->array && id != c->object) {     /* Proxy, Date, function, ... */
        hl_logrec_fail(r, HL_LOGREC_E_TYPE);
        return;
    }
    if (depth >= HL_LOG_RECORD_MAX_DEPTH) {
        hl_logrec_fail(r, HL_LOGREC_E_DEPTH);
        return;
    }
    void *self = JS_VALUE_GET_PTR(v);
    for (int i = 0; i < depth; i++)
        if (c->path[i] == self) {
            hl_logrec_fail(r, HL_LOGREC_E_CYCLE);
            return;
        }
    c->path[depth] = self;
    if (id == c->array) jr_array(ctx, v, c, depth);
    else                jr_object(ctx, v, c, depth);
}

static JSValue js_log_record(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)this_val;
    /* The call and the record, before anything is walked; the size-dependent
     * part once the size is known, before the write. */
    if (hl_js_budget_charge(ctx, HL_WORK_LOG_CALL_UNITS +
                                 HL_WORK_LOG_RECORD_UNITS) < 0)
        return JS_EXCEPTION;
    JrCtx *c = js_mallocz(ctx, sizeof *c);
    if (!c) return JS_EXCEPTION;
    char *buf = js_malloc(ctx, HL_LOG_RECORD_MAX_BYTES + 1);
    if (!buf) { js_free(ctx, c); return JS_EXCEPTION; }
    hl_logrec_init(&c->r, buf, HL_LOG_RECORD_MAX_BYTES);

    JSValue o = JS_NewObject(ctx), a = JS_NewArray(ctx);
    if (JS_IsException(o) || JS_IsException(a)) {
        hl_logrec_fail(&c->r, HL_LOGREC_E_EXC);
    } else {
        c->object = JS_GetClassID(o);
        c->array = JS_GetClassID(a);
    }
    JS_FreeValue(ctx, o);
    JS_FreeValue(ctx, a);

    JSValueConst v = argc > 0 ? argv[0] : JS_UNDEFINED;
    if (!c->r.err) {
        if (!JS_IsObject(v) || JS_GetClassID(v) != c->object)
            hl_logrec_fail(&c->r, HL_LOGREC_E_SHAPE);
        else
            jr_value(ctx, v, c, 0);
    }

    JSValue ret = JS_UNDEFINED;
    int err = c->r.err;
    if (err == HL_LOGREC_E_EXC) {
        if (!JS_HasException(ctx)) JS_ThrowOutOfMemory(ctx);
        ret = JS_EXCEPTION;
    } else if (err == HL_LOGREC_E_SIZE) {
        ret = JS_ThrowRangeError(ctx, "log.record: %s",
                                 hl_logrec_strerror(err));
    } else if (err) {
        ret = JS_ThrowTypeError(ctx, "log.record: %s",
                                hl_logrec_strerror(err));
    } else if (hl_js_budget_charge(ctx, c->r.len / 8 + c->r.items) < 0) {
        ret = JS_EXCEPTION;
    } else if (hl_log_record_emit(c->r.buf, c->r.len) != 0) {
        ret = JS_ThrowOutOfMemory(ctx);
    }
    js_free(ctx, buf);
    js_free(ctx, c);
    return ret;
}

static JSValue js_log_level(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv, int magic)
{
    (void)this_val;
    static const int levels[] = { LOG_INFO, LOG_WARN, LOG_ERROR, LOG_DEBUG };
    int level = (magic >= 0 && magic < 4) ? levels[magic] : LOG_INFO;

    /* Detect stdlib vs app: hull:* modules -> [hull:js], else [app] */
    const char *tag = "[app]";
    const char *mod = NULL;
    JSAtom mod_atom = JS_GetScriptOrModuleName(ctx, 1);
    if (mod_atom != JS_ATOM_NULL) {
        mod = JS_AtomToCString(ctx, mod_atom);
        JS_FreeAtom(ctx, mod_atom);
    }
    if (hl_js_name_is_stdlib(mod))
        tag = "[hull:js]";

    int rc = hl_js_log_args(ctx, level, mod ? mod : "js", tag, argc, argv);
    if (mod) JS_FreeCString(ctx, mod);
    return rc < 0 ? JS_EXCEPTION : JS_UNDEFINED;
}

static int js_log_module_init(JSContext *ctx, JSModuleDef *m)
{
    if (hl_js_check_module_declared(ctx, "hull/log", "hull:log") != 0) return -1;

    JSValue log = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, log, "info",
        JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_log_level,
                             "info", 1, JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(ctx, log, "warn",
        JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_log_level,
                             "warn", 1, JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(ctx, log, "error",
        JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_log_level,
                             "error", 1, JS_CFUNC_generic_magic, 2));
    JS_SetPropertyStr(ctx, log, "debug",
        JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_log_level,
                             "debug", 1, JS_CFUNC_generic_magic, 3));
    JS_SetPropertyStr(ctx, log, "record",
        JS_NewCFunction2(ctx, js_log_record, "record", 1,
                         JS_CFUNC_generic, 0));
    hl_js_export_frozen(ctx, m, "log", log);
    return 0;
}

int hl_js_init_log_module(JSContext *ctx, HlJS *js)
{
    (void)js;
    JSModuleDef *m = JS_NewCModule(ctx, "hull:log", js_log_module_init);
    if (!m)
        return -1;
    JS_AddModuleExport(ctx, m, "log");
    return 0;
}
