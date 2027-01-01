/*
 * js_bindings.c - Request/Response bridge to QuickJS
 *
 * Marshals Keel's KlHttpRequest/KlHttpResponse to JS objects and back.
 * This file contains ONLY data marshaling - all enforcement logic
 * lives in hl_cap_* functions.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/runtime/js.h"
#include "../../utils/url.h"
#include "hull/reqctx.h"
#include "hull/limits/core.h"
#include "hull/cap/body.h"
#include "hull/utils/compress.h"
#include "mod_buffer.h"  /* js_get_buffer + HlBufferView (for res.bytes) */
#include "internal.h"  /* hl_js_request_install_multipart */
#include "quickjs.h"

_Static_assert(sizeof(JSValue) <= sizeof(((HlReqCtx *)0)->js_val_bytes),
               "JSValue too large for HlReqCtx.js_val_bytes");

#include <keel/http_request.h>
#include <keel/http_response.h>
#include <keel/http_router.h>
#include <keel/http_connection.h>  /* kl_http_conn_peer_addr */
#include "hull/cap/conn_limit.h"   /* hl_conn_peer_ip */
#include <keel/sockaddr.h>         /* KlSockAddr, kl_sockaddr_format_ip */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ── Request object ─────────────────────────────────────────────────── */

/* req.header(name) - case-insensitive header lookup.
 * Since headers are already stored lowercase, this lowercases the
 * input name and looks it up in req.headers. */
static JSValue js_req_header(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    if (argc < 1) return JS_UNDEFINED;
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name) return JS_EXCEPTION;   /* the conversion threw: report it */

    /* Lowercase the lookup key - reject names that exceed buffer */
    size_t len = strlen(name);
    char lower[256];
    if (len >= sizeof(lower)) {
        JS_FreeCString(ctx, name);
        return JS_UNDEFINED;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        lower[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c;
    }
    lower[len] = '\0';
    JS_FreeCString(ctx, name);

    JSValue headers = JS_GetPropertyStr(ctx, this_val, "headers");
    if (JS_IsUndefined(headers) || JS_IsNull(headers))
        return JS_UNDEFINED;

    JSValue val = JS_GetPropertyStr(ctx, headers, lower);
    JS_FreeValue(ctx, headers);
    return val;
}

/* Numeric client IP from the connection's peer address, "" on failure.
 * Sibling copy in src/hull/runtime/lua/bindings.c (request_peer_ip). See there
 * for the rationale; best-effort, absent when unavailable. */
/* Strict UTF-8 (no overlongs, surrogates or code points past U+10FFFF): the
 * bytes JS_NewStringLen decodes without replacing anything. */
static int body_is_utf8(const unsigned char *s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        unsigned char c = s[i];
        size_t n;
        uint32_t cp;
        if (c < 0x80) { i++; continue; }
        if (c >= 0xC2 && c <= 0xDF) { n = 1; cp = c & 0x1F; }
        else if (c >= 0xE0 && c <= 0xEF) { n = 2; cp = c & 0x0F; }
        else if (c >= 0xF0 && c <= 0xF4) { n = 3; cp = c & 0x07; }
        else return 0;
        if (len - i - 1 < n) return 0;
        for (size_t k = 1; k <= n; k++) {
            if ((s[i + k] & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (s[i + k] & 0x3F);
        }
        if ((n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000)
            || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return 0;
        i += n + 1;
    }
    return 1;
}

static void hl_request_peer_ip_js(KlHttpRequest *req, char *buf, size_t buflen)
{
    buf[0] = '\0';
    KlHttpConn *conn = kl_http_request_conn(req);
    if (!conn) return;
    /* KlHttpConn is opaque in Keel 3.x; peer address via the accessor + IP-only
     * format (matches the previous getpeername path). NULL when unavailable. */
    const KlSockAddr *pa = kl_http_conn_peer_addr(conn);
    if (!pa) return;
    if (kl_sockaddr_format_ip(pa, buf, buflen) < 0) { buf[0] = '\0'; return; }
    /* A dual-stack listener (-b ::) reports an IPv4 peer IPv4-mapped, which
     * Keel formats "::ffff:7f00:1": the stdlib's per-client keys and
     * prefixes read that as an IPv6 /64 shared by every IPv4 client. The
     * app sees the IPv4 address, as on an IPv4 listener. */
    char v4[INET_ADDRSTRLEN];
    const char *bare = hl_conn_peer_ip(buf, v4, sizeof v4);
    if (bare != buf) snprintf(buf, buflen, "%s", bare);
}

/*
 * Build a JS object representing the HTTP request:
 *   {
 *     method:  "GET",
 *     path:    "/invoices/42",
 *     params:  { id: "42" },
 *     query:   { limit: "10" },
 *     headers: { "content-type": "application/json" },
 *     body:    "..." or parsed object,
 *     ctx:     {}
 *   }
 *
 * Every property is defined, not set: a set runs an inherited setter (one an
 * app put on Object.prototype), and app code run while `req` is built - with
 * the connection active - could start an op there (audit 8 H1).
 */
/* Test seam: the @p n-th value hl_js_make_request makes (1-based) fails as
 * an allocation failure would; 0 = off. */
static int req_fail_at, req_made;

void hl_js_make_request_fail_for_test(int n)
{
    req_fail_at = n;
    req_made = 0;
}

static JSValue req_val(JSContext *ctx, JSValue v)
{
    if (req_fail_at && ++req_made == req_fail_at) {
        req_fail_at = 0;
        JS_FreeValue(ctx, v);
        return JS_ThrowOutOfMemory(ctx);
    }
    return v;
}

/* Define @p v on @p target, noting in @p bad a value that could not be made
 * (an exception) or a define that failed: the request is then not handed to
 * app code (audit 44: nothing was checked, and a property held an
 * exception). @p v is consumed either way. */
static void req_def(JSContext *ctx, JSValueConst target, const char *name,
                    JSValue v, int *bad)
{
    if (JS_IsException(v)) { *bad = 1; return; }
    if (*bad) { JS_FreeValue(ctx, v); return; }
    if (JS_DefinePropertyValueStr(ctx, target, name, v, JS_PROP_C_W_E) < 0)
        *bad = 1;
}

static void req_def_atom(JSContext *ctx, JSValueConst target, JSAtom name,
                         JSValue v, int *bad)
{
    if (JS_IsException(v)) { *bad = 1; return; }
    if (*bad) { JS_FreeValue(ctx, v); return; }
    if (JS_DefinePropertyValue(ctx, target, name, v, JS_PROP_C_W_E) < 0)
        *bad = 1;
}

/* JS_EXCEPTION (with the exception pending) when any value could not be
 * made: the caller answers 500 and runs no handler. */
JSValue hl_js_make_request(JSContext *ctx, KlHttpRequest *req, struct HlReqLife *life)
{
    JSValue obj = req_val(ctx, JS_NewObject(ctx));
    if (JS_IsException(obj)) return obj;
    int bad = 0;

    /* method (Keel stores as string).  Read directly from the request
     * fields: Keel 3.x has no sealed request snapshot (KEEL_SEAL_REQUEST
     * is gone, docs/security.md §4e).  See
     * vendor/keel/include/keel/http_request.h. */
    const char *m = req->method;
    if (m)
        req_def(ctx, obj, "method",
                          req_val(ctx, JS_NewStringLen(ctx, m, req->method_len)), &bad);
    else
        req_def(ctx, obj, "method", req_val(ctx, JS_NewString(ctx, "GET")), &bad);

    /* path */
    const char *p = req->path;
    if (p)
        req_def(ctx, obj, "path",
                          req_val(ctx, JS_NewStringLen(ctx, p, req->path_len)), &bad);
    else
        req_def(ctx, obj, "path", req_val(ctx, JS_NewString(ctx, "/")), &bad);

    /* query string → object. Query, params and headers have no prototype:
     * the client's names are their only keys, so `req.headers.constructor`
     * or `req.query.toString` is undefined unless it was sent, and a lookup
     * by a chosen name (`req.header("hasOwnProperty")`) does not find an
     * inherited function. */
    JSValue query_obj = req_val(ctx, JS_NewObjectProto(ctx, JS_NULL));
    const char *q = req->query;
    size_t q_len = req->query_len;
#ifdef HL_ENABLE_WEB_HANDLER
    /* A decoded map loses repeated fields, order and percent escapes. */
    JSValue raw = JS_NewStringLen(ctx, q ? q : "", q ? q_len : 0);
    if (JS_IsException(raw) ||
        JS_DefinePropertyValueStr(ctx, obj, "rawQuery", raw, 0) < 0)
        bad = 1;
#endif
    if (q && q_len > 0) {
        /* Parse query string: key=val&key2=val2 */
        char qbuf[HL_QUERY_BUF_SIZE];
        size_t qlen = q_len < sizeof(qbuf) - 1
                      ? q_len : sizeof(qbuf) - 1;
        memcpy(qbuf, q, qlen);
        qbuf[qlen] = '\0';

        char *saveptr = NULL;
        char *pair = strtok_r(qbuf, "&", &saveptr);
        while (pair) {
            char *eq = strchr(pair, '=');
            size_t klen, vlen;
            char *val;
            if (eq) {
                *eq = '\0';
                klen = (size_t)(eq - pair);
                val  = eq + 1;
                vlen = strlen(val);
            } else {
                klen = strlen(pair);
                val  = "";
                vlen = 0;
            }
            /* In place, form rules (utils/url.h): never fails here, since the
             * value only shrinks and its NUL slot is already there. */
            long kdec = hl_url_decode(pair, klen, pair, klen + 1, HL_URL_FORM);
            if (vlen > 0)
                vlen = (size_t)hl_url_decode(val, vlen, val, vlen + 1,
                                             HL_URL_FORM);
            /* The key by its decoded LENGTH: as a C string, "admin%00x"
             * became the key "admin", and a proxy or WAF and the app
             * disagreed about which parameter was sent.
             * Defined, not set (also params and headers below): the keys
             * are the client's, and a set ran any Object.prototype setter
             * with them - and dropped a "__proto__" key. */
            JSAtom katom = JS_NewAtomLen(ctx, pair,
                                         kdec >= 0 ? (size_t)kdec : 0);
            if (katom != JS_ATOM_NULL) {
                req_def_atom(ctx, query_obj, katom,
                             req_val(ctx, JS_NewStringLen(ctx, val, vlen)), &bad);
                JS_FreeAtom(ctx, katom);
            }
            pair = strtok_r(NULL, "&", &saveptr);
        }
    }
    req_def(ctx, obj, "query", query_obj, &bad);

    /* params - route params from Keel (e.g. :id → params.id) */
    JSValue params_obj = req_val(ctx, JS_NewObjectProto(ctx, JS_NULL));
    int n_params = req->num_params;
    for (int i = 0; i < n_params; i++) {
        KlHttpParam param = req->params[i];
        char name[HL_PARAM_NAME_MAX];
        size_t nlen = param.name_len < HL_PARAM_NAME_MAX - 1
                      ? param.name_len : HL_PARAM_NAME_MAX - 1;
        memcpy(name, param.name, nlen);
        name[nlen] = '\0';
        req_def(ctx, params_obj, name,
            req_val(ctx, JS_NewStringLen(ctx, param.value, param.value_len)), &bad);
    }
    req_def(ctx, obj, "params", params_obj, &bad);

    /* headers → object (names lowercased for case-insensitive lookup) */
    JSValue headers_obj = req_val(ctx, JS_NewObjectProto(ctx, JS_NULL));
    int n_headers = req->num_headers;
    for (int i = 0; i < n_headers; i++) {
        /* KlHttpRequest is a concrete struct in Keel 3.x; headers[] is read
         * directly (the sealed-request accessor layer was removed in Keel
         * v2.8.0). See docs/security.md § 4e. */
        if (req->headers[i].name && req->headers[i].value) {
            char name_buf[256];
            size_t nlen = req->headers[i].name_len;
            if (nlen >= sizeof(name_buf)) continue; /* skip oversized names */
            for (size_t j = 0; j < nlen; j++) {
                unsigned char c = (unsigned char)req->headers[i].name[j];
                name_buf[j] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c;
            }
            name_buf[nlen] = '\0';
            req_def(ctx, headers_obj, name_buf,
                              req_val(ctx, JS_NewStringLen(ctx, req->headers[i].value, req->headers[i].value_len)), &bad);
        }
    }
    req_def(ctx, obj, "headers", headers_obj, &bad);

    /* remote_addr: numeric peer IP from the socket, absent when unavailable.
     * The un-spoofable client address; IP-gating middleware uses it as the
     * trusted source and consults X-Forwarded-For only under trust_proxy. */
    {
        char peer[INET6_ADDRSTRLEN];
        hl_request_peer_ip_js(req, peer, sizeof peer);
        if (peer[0])
            req_def(ctx, obj, "remote_addr", req_val(ctx, JS_NewString(ctx, peer)), &bad);
    }

    /* body - extract from buffer reader if available. Streaming-multipart
     * routes have a wrapper reader (not a KlHttpBufReader), so body = null
     * and the handler iterates via req.multipart() (installed below). */
    int is_multipart_stream =
        req->body_reader != NULL &&
        hl_cap_multipart_inner(req->body_reader) != NULL;
#ifdef HL_ENABLE_WEB_REQUEST_STREAM
    int is_raw_stream = req->body_reader != NULL &&
        hl_cap_raw_stream_state(req->body_reader) >= 0;
#else
    int is_raw_stream = 0;
#endif
    if (req->body_reader && !is_multipart_stream && !is_raw_stream) {
        const char *data;
        size_t len = hl_cap_body_data(req->body_reader, &data);
        if (len > 0) {
            req_def(ctx, obj, "body",
                              req_val(ctx, JS_NewStringLen(ctx, data, len)), &bad);
            /* req.body decodes the bytes as UTF-8, replacing every invalid
             * sequence with U+FFFD, so two binary bodies could read as the
             * same text (the idempotency fingerprint matched across them;
             * audit 24). Such a body is also handed over as its bytes. */
            if (!body_is_utf8((const unsigned char *)data, len))
                req_def(ctx, obj, "bodyBytes",
                    req_val(ctx, JS_NewArrayBufferCopy(ctx, (const uint8_t *)data, len)), &bad);
        } else
            req_def(ctx, obj, "body", req_val(ctx, JS_NewString(ctx, "")), &bad);
    } else {
        req_def(ctx, obj, "body", JS_NULL, &bad);
    }

    /* req.multipart() - only installed for streaming-multipart routes.
     * Defined in mod_request.c. */
    if (is_multipart_stream && !bad &&
        hl_js_request_install_multipart(ctx, obj, req->body_reader, life,
                                        kl_http_request_conn(req), req) != 0)
        bad = 1;
#ifdef HL_ENABLE_WEB_REQUEST_STREAM
    if (is_raw_stream && !bad &&
        hl_js_request_install_raw_chunks(ctx, obj, req->body_reader, life,
                                         kl_http_request_conn(req), req) != 0)
        bad = 1;
#endif

    /* ctx - per-request context object (middleware → handler).
     * If req->ctx carries a native JS ref, retrieve it directly;
     * if it carries a JSON string (from test dispatch), parse it;
     * otherwise start with an empty object. */
    if (req->ctx) {
        HlReqCtx *rctx = (HlReqCtx *)req->ctx;
        if (rctx->kind == HL_REQCTX_JS_VAL) {
            /* Native JS object - reconstruct JSValue from stored bytes */
            JSValue val;
            memcpy(&val, rctx->js_val_bytes, sizeof(val));
            req_def(ctx, obj, "ctx", JS_DupValue(ctx, val), &bad);
        } else if (rctx->kind == HL_REQCTX_JSON) {
            /* JSON string (from test dispatch) - parse it */
            JSValue parsed = JS_ParseJSON(ctx, rctx->json.data,
                                          rctx->json.len, "<ctx>");
            if (JS_IsException(parsed)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                req_def(ctx, obj, "ctx", req_val(ctx, JS_NewObject(ctx)), &bad);
            } else {
                req_def(ctx, obj, "ctx", parsed, &bad);
            }
        } else {
            req_def(ctx, obj, "ctx", req_val(ctx, JS_NewObject(ctx)), &bad);
        }
    } else {
        req_def(ctx, obj, "ctx", req_val(ctx, JS_NewObject(ctx)), &bad);
    }

    /* req.header(name) - convenience method for case-insensitive lookup */
    req_def(ctx, obj, "header",
                      req_val(ctx, JS_NewCFunction(ctx, js_req_header, "header", 1)), &bad);

    if (bad) {
        JS_FreeValue(ctx, obj);
        if (!JS_HasException(ctx)) JS_ThrowOutOfMemory(ctx);
        return JS_EXCEPTION;
    }
    return obj;
}
