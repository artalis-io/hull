/*
 * bindings_response.c - the res.* response helpers, extracted from bindings.c.
 *
 * Moved out (#114) so the core js_bindings.o holds ZERO Keel-response / compress
 * references (kl_http_response_*, hl_maybe_compress): those live only here, on the
 * HTTP side of the seam, composed into the `http` feature alongside
 * http_register.c.
 * Sibling of the Lua bindings_response.c.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "log.h"
#include "hull/keel_calls.h"
#include "hull/runtime/js.h"      /* HlJS, KlHttpResponse, hl_js_make_response */
#include "res_stream.h"
#include "hull/shared/req_life.h"
#include "hull/net_life.h"         /* hl_life_response: Keel's authority contract */
#include "hull/cap/body.h"
#include <stdlib.h>
#include "hull/utils/compress.h"  /* hl_maybe_compress */
#include "hull/http_feature.h"    /* hl_js_http_error_response (seam strong) */
#include "mod_buffer.h"           /* js_get_buffer + HlBufferView (res.bytes) */
#include "internal.h"             /* hl_js_budget_charge */
#include "hull/shared/res_headers.h" /* header cap, has / re-encode helpers */
#include "quickjs.h"

#include <keel/http_response.h>
#include <keel/http_connection.h>  /* kl_http_conn_response (finalize seam) */
#include <keel/http_request.h>     /* kl_http_request_send_response (finalize seam) */

#include <string.h>

/* ── Response object ────────────────────────────────────────────────── */

/*
 * Response is a JS object with C function methods that write to
 * KlHttpResponse. The KlHttpResponse pointer is stored as opaque data.
 *
 * Methods:
 *   res.status(code)        → set status (chainable)
 *   res.header(name, val)   → add header (chainable)
 *   res.json(data, code?)   → send JSON response
 *   res.html(str)           → send HTML response
 *   res.text(str)           → send text response
 *   res.redirect(url, code) → HTTP redirect
 */

/* The object's opaque: the response (owned by the connection, not by JS) and
 * the life of the request it belongs to (shared/req_life.h). Used after its
 * request is over - stashed, or kept in a closure a timer runs - it fails
 * closed instead of writing into a response that was already sent, on a
 * connection that may be gone. */
typedef struct {
    KlHttpResponse *res;     /* compared only: reached through hl_life_response */
    int             gzip_ok; /* its request's Accept-Encoding, read when made */
    KlHttpRequest  *req;     /* used only through the request's authority */
    int             multipart;
    HlReqLife      *life;    /* NULL: not tracked (always live) */
    int             streamed;
} HlJsResBox;

/* The header lines each in-flight script entry's response started with
 * (res_headers.h, audits 11 / 12): its error answer keeps them. The list is
 * the runtime's own (HlJS.res_bases), freed with it. Event-loop thread only. */
void hl_js_res_entry_begin(HlJS *js, KlHttpResponse *res, const void *conn)
{
    if (js) hl_res_base_begin(&js->res_bases, res, conn);
}

void hl_js_res_answered(HlJS *js, KlHttpResponse *res)
{
    if (js) hl_res_base_forget(&js->res_bases, res);
}

/* The class id, for the finalizer (which has no context to look it up in). */
static JSClassID g_response_class_id;

static void hl_response_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    HlJsResBox *box = (HlJsResBox *)JS_GetOpaque(val, g_response_class_id);
    if (!box) return;
    hl_req_life_release(box->life);
    free(box);
}

static const JSClassDef hl_response_class = {
    "HlResponse",
    .finalizer = hl_response_finalizer,
};

/* NULL - with a TypeError pending - once the response's request is over, or
 * for a receiver that is not a response. Every method checks the NULL and
 * returns JS_EXCEPTION (which with nothing thrown reached the app as `null`,
 * or as a stale error left pending earlier). */
static KlHttpResponse *get_response_box(JSContext *ctx, JSValueConst this_val,
                                        int *gzip_out,
                                        HlJsResBox **box_out)
{
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    HlJsResBox *box = (HlJsResBox *)JS_GetOpaque(this_val,
                                                 (JSClassID)js->response_class_id);
    if (!box || !box->res) {
        JS_ThrowTypeError(ctx, "res: not a response object");
        return NULL;
    }
    if (!hl_req_life_live(box->life)) {
        JS_ThrowTypeError(ctx, "res: the request this response belongs to has finished");
        return NULL;
    }
    if (box->streamed) {
        JS_ThrowTypeError(ctx, "res: the response is streamed (write through the stream object)");
        return NULL;
    }
    /* Keel's authority contract (net_life.h): inside a frame of the request,
     * or through its pending suspension's token - fetched again for every
     * call. A request waiting for its body has neither. */
    KlHttpResponse *res = hl_life_response(js->base.net_ctx, box->life, js->frame_conn, box->res);
    if (!res) {
        JS_ThrowTypeError(ctx, "res: this response can be written only from its "
                               "request's own code or while that request waits "
                               "on an operation, not while it waits for its body");
        return NULL;
    }
    if (gzip_out) *gzip_out = box->gzip_ok;
    if (box_out) *box_out = box;
    return res;
}

static KlHttpResponse *get_response(JSContext *ctx, JSValueConst this_val)
{
    return get_response_box(ctx, this_val, NULL, NULL);
}

/* Resolve the response again after the method's argument conversions, which
 * run app code (toString, valueOf, toJSON, getters), and before its first
 * write: Keel's contract has the pointer fetched again after anything that
 * could end the request's suspension (net_life.h). On failure @p cleanup
 * runs and the method returns the pending exception. */
#define RES_AGAIN(cleanup)                                    \
    do {                                                      \
        res = get_response(ctx, this_val);                    \
        if (!res) { cleanup; return JS_EXCEPTION; }           \
    } while (0)

/* Room for one more "Name: value\r\n" in the response's headers, charged
 * (audit 9 M1, the twin of Lua's res_header_room). Keel's header buffer is
 * outside the script heap, so neither the heap limit nor the interrupt
 * handler saw it grow: a loop of res.header grew it to all of memory. -1
 * with an exception pending past HL_RES_HEADER_BYTES_MAX, or when the
 * charge tripped the budget. Every header counts - the app's and the ones
 * Hull adds (Content-Type, the default CSP, Location). */
static int res_header_room(JSContext *ctx, KlHttpResponse *res,
                           const char *what, size_t name_len,
                           size_t value_len)
{
    /* The bytes it copies, at the allocation rate (Lua: lua_hlcharge). */
    if (hl_js_budget_charge(ctx, ((uint64_t)name_len + value_len) / 64))
        return -1;
    if (!hl_res_header_fits(res, name_len, value_len)) {
        JS_ThrowRangeError(ctx, "%s: the response's headers would exceed %d bytes",
                           what, (int)HL_RES_HEADER_BYTES_MAX);
        return -1;
    }
    return 0;
}

/* kl_http_response_header. Keel's KL_HTTP_RESPONSE_MAX_HEADERS bound
 * throws: a header that is silently missing (a CSP, a Content-Type) fails
 * open. Every other refusal (a CR or LF in the value, a framing field,
 * Content-Encoding over a compressed body, a response already sent) is
 * dropped with a WARN, as before Keel 4.0. 0, or -1 with an exception
 * pending. */
static int res_header_add(JSContext *ctx, KlHttpResponse *res,
                          const char *what, const char *name,
                          const char *value)
{
    if (kl_http_response_header(res, name, value) == 0) return 0;
    if (hl_res_header_value_has_crlf(value) || !hl_res_header_at_field_limit(res)) {
        log_warn("[hull] %s: a header was dropped - " HL_RES_HEADER_DROPPED_WHY,
                 what);
        return 0;
    }
    JS_ThrowRangeError(ctx, "%s: the response cannot take this header (it holds "
                       "the most header fields a response may carry, %d)", what, (int)KL_HTTP_RESPONSE_MAX_HEADERS);
    return -1;
}

/* Add a header Hull itself sets, under the same cap as res.header. */
static int res_set_header(JSContext *ctx, KlHttpResponse *res,
                          const char *what, const char *name,
                          const char *value)
{
    if (res_header_room(ctx, res, what, strlen(name), strlen(value)))
        return -1;
    return res_header_add(ctx, res, what, name, value);
}

/* The Content-Type res.json / html / text set. An app's
 * res.header("Content-Type", ...) wins (as the CSP does), and there is only
 * ever one (audit 9) - but a Content-Type an earlier body call added is
 * Hull's own and is replaced: res.html then res.json kept text/html for the
 * JSON (audit 10). */
static int res_default_content_type(JSContext *ctx, KlHttpResponse *res,
                                    const char *what,
                                    const char *value)
{
    /* Read from the response, not this object (audit 11): a middleware's
     * res.html and the handler's res.json are two objects, one response. */
    if (!hl_res_content_type_prepare(res))
        return 0;
    if (res_set_header(ctx, res, what, "Content-Type", value))
        return -1;
    return 0;
}

/* A body set by res.json / html / text is copied out of the heap and may be
 * gzipped, inside one call (audit 9 M2): charged BEFORE the work at a unit
 * per 8 bytes, Lua's rate (res_charge_body), so a loop of them is bounded by
 * the instruction limit. -1 with the uncatchable interrupt pending. */
static int res_charge_body(JSContext *ctx, size_t len)
{
    return hl_js_budget_charge(ctx, (uint64_t)len / 8);
}

/* res.status(code) */
static JSValue js_res_status(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    KlHttpResponse *res = get_response(ctx, this_val);
    if (!res)
        return JS_EXCEPTION;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "res.status requires (code)");

    int32_t code;
    if (JS_ToInt32(ctx, &code, argv[0]))
        return JS_EXCEPTION;
    RES_AGAIN((void)0);

    kl_http_response_status(res, code);
    return JS_DupValue(ctx, this_val); /* chainable */
}

/* res.header(name, value) */
/* Add an app header (res.header, and res.stream's headers option): the
 * name a token, the value with no NUL, under the header cap, an app
 * Content-Type replacing Hull's default. 0, or -1 with an exception
 * pending. */
static int res_add_app_header(JSContext *ctx, KlHttpResponse *res,
                              const char *what,
                              const char *name, size_t name_len,
                              const char *value, size_t value_len)
{
    /* Keel takes C strings (strlen): a NUL in the name cut it short after
     * the Content-Type check below had looked at all of it (audit 12). A
     * name must be a token; a value may not hold a NUL. */
    if (!hl_res_header_name_valid(name, name_len)) {
        JS_ThrowTypeError(ctx, "%s: the name is not a valid header name (a token: "
                          "letters, digits and !#$%%&'*+-.^_`|~)", what);
        return -1;
    }
    if (!hl_res_header_value_valid(value, value_len)) {
        JS_ThrowTypeError(ctx, "%s: the value contains a NUL", what);
        return -1;
    }
    /* After the conversions (app code): the cap is checked against the
     * buffer as it is now. */
    if (res_header_room(ctx, res, what, name_len, value_len))
        return -1;
    /* The app's Content-Type replaces one an earlier body call added
     * (audit 10): one header, the app's. */
    if (hl_res_is_content_type(name, name_len))
        hl_res_drop_default_content_type(res);

    /* Keel's field bound throws, any other refusal (a CR or LF in the value:
     * the header-injection guard) is dropped with a WARN. An app
     * Content-Type spelled like Hull's default goes out as "content-type"
     * (audit 11). */
    return res_header_add(ctx, res, what,
                          hl_res_app_header_name(name, name_len, value), value);
}

static JSValue js_res_header(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    KlHttpResponse *res = get_response_box(ctx, this_val, NULL, NULL);
    if (!res)
        return JS_EXCEPTION;
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "res.header requires (name, value)");

    size_t name_len = 0, value_len = 0;
    const char *name = JS_ToCStringLen(ctx, &name_len, argv[0]);
    const char *value = name ? JS_ToCStringLen(ctx, &value_len, argv[1]) : NULL;
    if (!name || !value) {   /* a conversion threw: report it */
        if (name) JS_FreeCString(ctx, name);
        return JS_EXCEPTION;
    }
    /* After the conversions (app code): resolved again before the write. */
    RES_AGAIN((JS_FreeCString(ctx, value), JS_FreeCString(ctx, name)));
    int rc = res_add_app_header(ctx, res, "res.header", name, name_len,
                                value, value_len);
    JS_FreeCString(ctx, value);
    JS_FreeCString(ctx, name);
    if (rc != 0) return JS_EXCEPTION;
    return JS_DupValue(ctx, this_val); /* chainable */
}

/* res.stream({ status, headers }): begin a streamed response (runtime/js/
 * res_stream.c). status 200-599, not 204 / 304; headers an object of string
 * values, own enumerable properties only, added as res.header adds them.
 *
 * A refused call changes nothing (D1a): every option is read and validated
 * first (a getter is app code), then the refusals are checked, and only
 * then are the headers added and the head sent. Once the head was
 * attempted the response is the stream's: res's other body calls refuse. */
typedef struct { char *name; char *value; size_t nl, vl; } HlStreamHdr;

static void stream_hdrs_free(HlStreamHdr *h, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) { free(h[i].name); free(h[i].value); }
    free(h);
}

static JSValue js_res_stream(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    HlJsResBox *box = NULL;
    KlHttpResponse *res = get_response_box(ctx, this_val, NULL, &box);
    if (!res) return JS_EXCEPTION;
    int status = 200;
    HlStreamHdr *hdrs = NULL;
    uint32_t nh = 0;
    size_t hbytes_n = 0, hbytes_v = 0;
    JSValueConst opts = argc >= 1 ? argv[0] : JS_UNDEFINED;
    if (!JS_IsUndefined(opts) && !JS_IsNull(opts) && !JS_IsObject(opts))
        return JS_ThrowTypeError(ctx, "res.stream: options must be an object");
    if (JS_IsObject(opts)) {
        JSValue sv = JS_GetPropertyStr(ctx, opts, "status");
        if (JS_IsException(sv)) return JS_EXCEPTION;
        if (!JS_IsUndefined(sv)) {
            double d = 0;
            /* The range first: casting an out-of-range double is undefined. */
            if (!JS_IsNumber(sv) || JS_ToFloat64(ctx, &d, sv) != 0 ||
                !(d >= 200 && d <= 599) || d != (double)(int)d ||
                d == 204 || d == 304) {
                JS_FreeValue(ctx, sv);
                return JS_ThrowRangeError(ctx, "res.stream: status must be an "
                                          "integer 200-599 other than 204 and 304");
            }
            status = (int)d;
        }
        JS_FreeValue(ctx, sv);
        JSValue hv = JS_GetPropertyStr(ctx, opts, "headers");
        if (JS_IsException(hv)) return JS_EXCEPTION;
        if (!JS_IsUndefined(hv) && !JS_IsNull(hv)) {
            if (!JS_IsObject(hv)) {
                JS_FreeValue(ctx, hv);
                return JS_ThrowTypeError(ctx, "res.stream: headers must be an object");
            }
            JSPropertyEnum *props = NULL;
            uint32_t count = 0;
            if (JS_GetOwnPropertyNames(ctx, &props, &count, hv,
                                       JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) {
                JS_FreeValue(ctx, hv);
                return JS_EXCEPTION;
            }
            hdrs = count ? calloc(count, sizeof *hdrs) : NULL;
            int failed = count && !hdrs;
            if (failed) JS_ThrowOutOfMemory(ctx);
            for (uint32_t i = 0; i < count && !failed; i++) {
                JSValue v = JS_GetProperty(ctx, hv, props[i].atom);
                if (JS_IsException(v)) { failed = 1; break; }
                if (!JS_IsString(v)) {
                    JS_FreeValue(ctx, v);
                    JS_ThrowTypeError(ctx, "res.stream: header values must be strings");
                    failed = 1;
                    break;
                }
                size_t vl = 0;
                const char *n = JS_AtomToCString(ctx, props[i].atom);
                const char *val = n ? JS_ToCStringLen(ctx, &vl, v) : NULL;
                JS_FreeValue(ctx, v);
                if (!n || !val) {
                    if (n) JS_FreeCString(ctx, n);
                    failed = 1;
                    break;
                }
                size_t nl = strlen(n);
                if (!hl_res_header_name_valid(n, nl) || !hl_res_header_value_valid(val, vl)) {
                    JS_ThrowTypeError(ctx, !hl_res_header_name_valid(n, nl)
                        ? "res.stream: a header name is not a valid header name"
                        : "res.stream: a header value contains a NUL");
                    failed = 1;
                } else {
                    hdrs[nh].name = malloc(nl + 1);
                    hdrs[nh].value = malloc(vl + 1);
                    if (!hdrs[nh].name || !hdrs[nh].value) {
                        free(hdrs[nh].name); free(hdrs[nh].value);
                        hdrs[nh].name = hdrs[nh].value = NULL;
                        JS_ThrowOutOfMemory(ctx);
                        failed = 1;
                    } else {
                        memcpy(hdrs[nh].name, n, nl + 1);
                        memcpy(hdrs[nh].value, val, vl);
                        hdrs[nh].value[vl] = 0;
                        hdrs[nh].nl = nl; hdrs[nh].vl = vl;
                        hbytes_n += nl; hbytes_v += vl + (nh ? 4 : 0);
                        nh++;
                    }
                }
                JS_FreeCString(ctx, val);
                JS_FreeCString(ctx, n);
            }
            JS_FreePropertyEnum(ctx, props, count);
            JS_FreeValue(ctx, hv);
            if (failed) { stream_hdrs_free(hdrs, nh); return JS_EXCEPTION; }
        }
    }
    /* Re-read after the option getters (app code), then every refusal before
     * anything changes; the headers' room as a whole. No app code below. */
    res = get_response_box(ctx, this_val, NULL, &box);
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!res || hl_js_res_stream_precheck(ctx, js, res, box->req, box->life,
                                          box->multipart) != 0 ||
        (nh && res_header_room(ctx, res, "res.stream", hbytes_n, hbytes_v) != 0)) {
        stream_hdrs_free(hdrs, nh);
        return JS_EXCEPTION;
    }
    /* Keel's field bound, before the connection is held (D1a): the option
     * headers go on after it, where a refusal could not be undone. */
    if (!hl_res_header_count_fits(res, nh)) {
        stream_hdrs_free(hdrs, nh);
        return JS_ThrowRangeError(ctx, "res.stream: the response cannot take %u "
                                  "more headers (a response carries at most %d)",
                                  (unsigned)nh, (int)KL_HTTP_RESPONSE_MAX_HEADERS);
    }
    /* The open adds them once every refusal is behind it (D1a: a refused
     * call changes nothing, not even its headers). */
    HlResStreamHdr *rh = NULL;
    if (nh) {
        rh = calloc(nh, sizeof *rh);
        if (!rh) {
            stream_hdrs_free(hdrs, nh);
            return JS_ThrowOutOfMemory(ctx);
        }
        for (uint32_t i = 0; i < nh; i++) {
            rh[i].name = hdrs[i].name;   rh[i].nl = hdrs[i].nl;
            rh[i].value = hdrs[i].value; rh[i].vl = hdrs[i].vl;
        }
    }
    int attempted = 0;
    JSValue st = hl_js_res_stream_open(ctx, js, res, box->req, box->life,
                                       box->multipart, status, rh, nh, &attempted);
    free(rh);
    stream_hdrs_free(hdrs, nh);
    if (!JS_IsException(st) || attempted) box->streamed = 1;
    return st;
}

/* res.json(data, code?) */
static JSValue js_res_json(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    int gzip_ok = 0;
    KlHttpResponse *res = get_response_box(ctx, this_val, &gzip_ok, NULL);
    if (!res)
        return JS_EXCEPTION;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "res.json requires (data, code?)");

    /* Optional status code. A conversion that throws propagates before
     * anything is written: it used to send the body with the old status
     * and leave the exception pending (audit 8 L1). */
    if (argc >= 2) {
        int32_t code;
        if (JS_ToInt32(ctx, &code, argv[1]))
            return JS_EXCEPTION;
        RES_AGAIN((void)0);
        kl_http_response_status(res, code);
    }

    /* JSON.stringify the data */
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue json_obj = JS_GetPropertyStr(ctx, global, "JSON");
    JSValue stringify = JS_GetPropertyStr(ctx, json_obj, "stringify");

    JSValue result = JS_Call(ctx, stringify, json_obj, 1, (JSValue *)argv);
    JS_FreeValue(ctx, stringify);
    JS_FreeValue(ctx, json_obj);
    JS_FreeValue(ctx, global);

    /* A stringify that threw (a cycle, a BigInt, a throwing toJSON) or a
     * failed conversion propagates: it used to return undefined with the
     * exception still pending, and the response went out without a body. */
    if (JS_IsException(result))
        return JS_EXCEPTION;
    size_t json_len = 0;
    const char *json_str = JS_ToCStringLen(ctx, &json_len, result);
    JS_FreeValue(ctx, result);
    if (!json_str)
        return JS_EXCEPTION;

    HlJS *js_rt = (HlJS *)JS_GetContextOpaque(ctx);
    RES_AGAIN(JS_FreeCString(ctx, json_str));
    if (res_charge_body(ctx, json_len) ||
        res_default_content_type(ctx, res, "res.json", "application/json")) {
        JS_FreeCString(ctx, json_str);
        return JS_EXCEPTION;
    }
    hl_res_body_reencode(res);
    /* A failed body copy leaves the response with no body: raise rather
     * than let it go out as a 200 with nothing in it. Compressed for the
     * response's own request: the active one may be another's - a `res`
     * stashed by one request and answered from another's handler was
     * encoded for the wrong client's Accept-Encoding (audit 8 L2). */
    int rc = hl_maybe_compress_ae(gzip_ok, res,
                                  js_rt ? js_rt->base.compress : NULL,
                                  json_str, json_len);
    JS_FreeCString(ctx, json_str);
    if (rc != 0)
        return JS_ThrowInternalError(ctx, "res.json: out of memory");
    return JS_UNDEFINED;
}

/* res.html(string) */
static JSValue js_res_html(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    int gzip_ok = 0;
    KlHttpResponse *res = get_response_box(ctx, this_val, &gzip_ok, NULL);
    if (!res)
        return JS_EXCEPTION;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "res.html requires (string)");

    /* Length-exact: strlen cut the body at an embedded NUL (L5). */
    size_t html_len = 0;
    const char *html = JS_ToCStringLen(ctx, &html_len, argv[0]);
    if (!html)
        return JS_EXCEPTION;   /* a throwing toString: it was left pending */
    HlJS *js_rt = (HlJS *)JS_GetContextOpaque(ctx);
    RES_AGAIN(JS_FreeCString(ctx, html));
    if (res_charge_body(ctx, html_len) ||
        res_default_content_type(ctx, res, "res.html",
                                 "text/html; charset=utf-8")) {
        JS_FreeCString(ctx, html);
        return JS_EXCEPTION;
    }
    /* Skip the default CSP if middleware already wrote one - two
     * CSP headers cause browsers to enforce the strict intersection
     * (typically blocking the page's own scripts). The app-supplied
     * one wins. */
    if (js_rt && js_rt->base.csp_policy &&
        !hl_res_header_has(res, "Content-Security-Policy") &&
        res_set_header(ctx, res, "res.html", "Content-Security-Policy",
                       js_rt->base.csp_policy)) {
        JS_FreeCString(ctx, html);
        return JS_EXCEPTION;
    }
    hl_res_body_reencode(res);
    int rc = hl_maybe_compress_ae(gzip_ok, res,   /* its own request (L2) */
                                  js_rt ? js_rt->base.compress : NULL,
                                  html, html_len);
    JS_FreeCString(ctx, html);
    if (rc != 0)
        return JS_ThrowInternalError(ctx, "res.html: out of memory");
    return JS_UNDEFINED;
}

/* res.text(string) */
static JSValue js_res_text(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    int gzip_ok = 0;
    KlHttpResponse *res = get_response_box(ctx, this_val, &gzip_ok, NULL);
    if (!res)
        return JS_EXCEPTION;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "res.text requires (string)");

    size_t text_len = 0;
    const char *text = JS_ToCStringLen(ctx, &text_len, argv[0]);   /* L5 */
    if (!text)
        return JS_EXCEPTION;
    HlJS *js_rt = (HlJS *)JS_GetContextOpaque(ctx);
    RES_AGAIN(JS_FreeCString(ctx, text));
    if (res_charge_body(ctx, text_len) ||
        res_default_content_type(ctx, res, "res.text",
                                 "text/plain; charset=utf-8")) {
        JS_FreeCString(ctx, text);
        return JS_EXCEPTION;
    }
    hl_res_body_reencode(res);
    int rc = hl_maybe_compress_ae(gzip_ok, res,   /* its own request (L2) */
                                  js_rt ? js_rt->base.compress : NULL,
                                  text, text_len);
    JS_FreeCString(ctx, text);
    if (rc != 0)
        return JS_ThrowInternalError(ctx, "res.text: out of memory");
    return JS_UNDEFINED;
}

/* res.bytes(buf) - binary-safe response primitive.
 *
 * Accepts an ArrayBuffer, TypedArray, or string. Does NOT set
 * Content-Type (caller's responsibility - binary content can be
 * anything) and does NOT route through hl_maybe_compress (avoids
 * gzipping already-compressed payloads + keeps the response bytes
 * identical to a downstream SHA / ETag check). The body is copied
 * into a response-owned buffer so the JS value can be GC'd safely. */
static JSValue js_res_bytes(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    KlHttpResponse *res = get_response_box(ctx, this_val, NULL, NULL);
    if (!res)
        return JS_EXCEPTION;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "res.bytes requires (buffer)");

    HlBufferView view = {0};
    const char *str = NULL;
    int needs_free = 0;
    if (!js_get_buffer(ctx, argv[0], &view, &str, &needs_free))
        return JS_ThrowTypeError(ctx,
            "res.bytes: expected ArrayBuffer, TypedArray, or string");

    /* A view of off-heap memory (a MappedBuffer, a WasmBuffer, an image) can
     * be any size, and the copy goes onto Keel's allocator, which has no
     * limit by default: refused past the VM heap limit, as fs.read and
     * blob.get refuse a read (audit 21). Lua's res:bytes takes a Lua string,
     * on the heap already. */
    RES_AGAIN(if (needs_free && str) JS_FreeCString(ctx, str));
    HlJS *bjs = (HlJS *)JS_GetContextOpaque(ctx);
    if (bjs && bjs->max_heap_bytes &&
        (uint64_t)view.len > (uint64_t)bjs->max_heap_bytes) {
        if (needs_free && str) JS_FreeCString(ctx, str);
        return JS_ThrowRangeError(ctx, "res.bytes: a body of %zu bytes is "
                                  "larger than the VM heap limit", view.len);
    }
    /* The copy, charged before it (audit 9 M2), at res.json / html /
     * text's rate of a unit per 8 bytes (audit 23: it was a unit per 64,
     * so res.bytes was the cheap way to copy a body). */
    if (res_charge_body(ctx, view.len)) {
        if (needs_free && str) JS_FreeCString(ctx, str);
        return JS_EXCEPTION;
    }
    /* The headers an earlier res.json / html / text left describe that
     * body, not these bytes (audit 10): its gzip's Content-Encoding and
     * Vary, and the Content-Type Hull chose for it. An app-set Content-Type
     * stays. */
    hl_res_body_reencode(res);
    hl_res_drop_default_content_type(res);
    int rc = kl_http_response_body_copy(res, (const char *)view.data, view.len);
    if (needs_free && str) JS_FreeCString(ctx, str);
    if (rc != 0)
        return JS_ThrowInternalError(ctx, "res.bytes: out of memory");
    return JS_UNDEFINED;
}

/* res.redirect(url, code?) */
static JSValue js_res_redirect(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    KlHttpResponse *res = get_response(ctx, this_val);
    if (!res)
        return JS_EXCEPTION;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "res.redirect requires (url, code?)");

    /* A conversion that throws propagates (audit 8 L1): a failed code was
     * ignored, and a failed url returned undefined with nothing sent and
     * the exception left pending. */
    int32_t code = 302; /* default */
    if (argc >= 2 && JS_ToInt32(ctx, &code, argv[1]))
        return JS_EXCEPTION;

    const char *url = JS_ToCString(ctx, argv[0]);
    if (!url)
        return JS_EXCEPTION;
    RES_AGAIN(JS_FreeCString(ctx, url));
    if (res_set_header(ctx, res, "res.redirect", "Location", url)) {
        JS_FreeCString(ctx, url);
        return JS_EXCEPTION;
    }
    kl_http_response_status(res, code);
    kl_http_response_body_borrow(res, "", 0);
    JS_FreeCString(ctx, url);

    return JS_UNDEFINED;
}

/* ── Response class registration ────────────────────────────────────── */

static int hl_js_ensure_response_class(HlJS *js)
{
    if (js->response_class_registered)
        return 0;

    /* One id for the process (JS_NewClassID assigns only once), the class
     * registered in each runtime: a fresh id per runtime overwrote the global
     * the finalizer reads, so an older runtime's finalizer compared against
     * the wrong id and leaked its boxes (and their life references). */
    JS_NewClassID(&g_response_class_id);
    JSClassID class_id = g_response_class_id;
    js->response_class_id = (uint32_t)class_id;

    JSRuntime *rt = JS_GetRuntime(js->ctx);
    if (JS_NewClass(rt, class_id, &hl_response_class) < 0)
        return -1;

    /* Create prototype with methods - defined, not set: the class is
     * registered on the first request, and a set ran any setter an app put
     * on Object.prototype, with that request's connection active (audit 8
     * H1). */
    JSValue proto = JS_NewObject(js->ctx);
    JS_DefinePropertyValueStr(js->ctx, proto, "status",
                      JS_NewCFunction(js->ctx, js_res_status, "status", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(js->ctx, proto, "header",
                      JS_NewCFunction(js->ctx, js_res_header, "header", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(js->ctx, proto, "json",
                      JS_NewCFunction(js->ctx, js_res_json, "json", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(js->ctx, proto, "html",
                      JS_NewCFunction(js->ctx, js_res_html, "html", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(js->ctx, proto, "text",
                      JS_NewCFunction(js->ctx, js_res_text, "text", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(js->ctx, proto, "bytes",
                      JS_NewCFunction(js->ctx, js_res_bytes, "bytes", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(js->ctx, proto, "redirect",
                      JS_NewCFunction(js->ctx, js_res_redirect, "redirect", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(js->ctx, proto, "stream",
                      JS_NewCFunction(js->ctx, js_res_stream, "stream", 1), JS_PROP_C_W_E);

    hl_js_set_class_proto_frozen(js->ctx, class_id, proto);
    js->response_class_registered = 1;

    return 0;
}

/* ── Public: create JS request/response objects ─────────────────────── */

JSValue hl_js_make_response_life(HlJS *js, KlHttpRequest *req,
                                 KlHttpResponse *res, HlReqLife *life)
{
    if (hl_js_ensure_response_class(js) != 0)
        return JS_ThrowInternalError(js->ctx, "failed to register Response class");

    JSValue obj = JS_NewObjectClass(js->ctx, (int)js->response_class_id);
    if (JS_IsException(obj)) return obj;
    HlJsResBox *box = (HlJsResBox *)malloc(sizeof *box);
    if (!box) {
        JS_FreeValue(js->ctx, obj);
        return JS_ThrowOutOfMemory(js->ctx);
    }
    box->res = res;
    box->gzip_ok = hl_req_accepts_gzip(req);   /* made in the request's frame */
    box->req = req;
    box->multipart = req && req->body_reader &&
                     hl_cap_multipart_inner(req->body_reader) != NULL;
    box->life = life;
    box->streamed = 0;
    hl_req_life_retain(life);
    JS_SetOpaque(obj, box);
    return obj;
}

JSValue hl_js_make_response(HlJS *js, KlHttpResponse *res)
{
    return hl_js_make_response_life(js, NULL, res, NULL);
}

/* ── HTTP-feature seam: 500-error response ──────────────────────────── */
/* Strong override for the JS runtime. Extracted from js/dispatch.c +
 * js/async.c so those core objects hold no kl_http_response_* refs. */
static void js_error_response(struct HlJS *js, struct KlHttpResponse *res,
                              int limit);

void hl_js_http_error_response(struct HlJS *js, struct KlHttpResponse *res)
{
    js_error_response(js, res, js && hl_js_run_hit_limit(js));
}

static void js_error_response(struct HlJS *js, struct KlHttpResponse *res,
                              int limit)
{
    /* A committed stream cannot be replaced with a generated error page. */
    if (res && res->body_mode == KL_HTTP_BODY_STREAM && res->headers_sent) {
        if (!res->stream_ended) res->stream_error = 1;
        if (js) hl_res_base_forget(&js->res_bases, res);
        return;
    }
    /* Whatever the handler set is dropped: its Set-Cookie / Location, a
     * second Content-Type (audit 10). The headers earlier middleware set
     * stay (audit 11). */
    /* A run stopped by its deadline (cap/run_watchdog.h, audit convergence
     * §6.2) is answered 503 naming the limit: the server gave the request
     * its time and it was not enough, which is not a bug in the request. */
    static const char limit_body[] =
        "Service Unavailable: the request exceeded its time limit";
    if (js && limit)
        hl_res_base_error_reset(&js->res_bases, res, 503, limit_body,
                                sizeof limit_body - 1);
    else if (js)
        hl_res_base_error_reset(&js->res_bases, res, 500,
                                "Internal Server Error", 21);
    else
        hl_res_error_reset(res, 500, "Internal Server Error", 21);
}

/* Strong overrides: finalize + send a resumed request's response. Keeps ALL
 * kl_http_* refs (incl. kl_http_request_send_response from the heavy
 * http_server_core object) out of the base runtime's js_async.o; see
 * include/hull/http_feature.h. */
void hl_js_http_resume_send(struct HlJS *js, struct KlHttpConn *conn,
                            struct KlHttpRequest *req)
{
    KlHttpResponse *res = kl_http_conn_response(conn);
    hl_js_res_answered(js, res);   /* answered: its kept headers go */
    if (res && res->body_mode == KL_HTTP_BODY_STREAM)
        kl_http_response_end_stream(res);
    (void)hl_kl_send_response_logged(req, "js resume");
}

void hl_js_http_resume_error_limit(struct HlJS *js, struct KlHttpConn *conn,
                                   struct KlHttpRequest *req, int limit)
{
    js_error_response(js, kl_http_conn_response(conn), limit);
    (void)hl_kl_send_response_logged(req, "js resume (limit)");
}

void hl_js_http_resume_error(struct HlJS *js, struct KlHttpConn *conn,
                             struct KlHttpRequest *req)
{
    KlHttpResponse *res = kl_http_conn_response(conn);
    hl_js_http_error_response(js, res);
    if (res && res->stream_error) return;
    (void)hl_kl_send_response_logged(req, "js resume (error)");
}
