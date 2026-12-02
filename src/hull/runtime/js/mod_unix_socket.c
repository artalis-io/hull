/*
 * mod_unix_socket.c - hull:net:unix-socket module: one request / response exchange over a
 * Unix-domain socket the manifest's net.unixSocket.paths declares (cap/unix_sock.h)
 *
 *   import { unixSocket } from "hull:net:unix-socket";
 *   const r = await unixSocket.exchange("/run/hs-tp-watch/svc-a/whole.sock",
 *                                 { request: "", maxBytes: 65536, timeoutMs: 3000 });
 *   // r = { text, bytes }: the answer as UTF-8 text (invalid sequences as
 *   //     U+FFFD) and as an ArrayBuffer
 *
 * The twin of runtime/lua/mod_unix_socket.c. Connects, writes `request` (a string,
 * sent as UTF-8, or an ArrayBuffer / typed array; after a non-empty one the
 * write side is shut so the peer reads EOF), reads until the peer closes,
 * closes. A failed exchange rejects with an Error whose `code` is
 * "connect_failed", "timeout", "too_large" or "io_error". A path no entry
 * admits, or one that runs through a symbolic link, throws coded denied
 * (with an own `path`); too many exchanges in flight throws coded busy; a
 * call that may not wait here throws coded wait_refused.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "mod_buffer.h"
#include "mod_unix_socket.h"
#include "internal.h"   /* hl_js_export_frozen, hl_js_async_gate, hl_js_op_suspend */
#include "refusal.h"
#include "hull/cap/unix_sock.h"
#include "hull/cap/run_watchdog.h"    /* hl_run_deadline_clamp_ms */
#include "hull/shared/async.h"
#include "hull/shared/offheap.h"
#include "hull/shared/work_charge.h"
#include "hull/net_backend.h"
#ifdef HL_ENABLE_DB
#include "db_wait.h"    /* hl_js_db_refuse_wait */
#endif

#include <stdlib.h>
#include <string.h>

/* Throw an Error with own `code` (and `path` when given). JS_EXCEPTION. */
static JSValue throw_coded(JSContext *ctx, const char *code, const char *path,
                           const char *msg)
{
    JS_ThrowTypeError(ctx, "%s", msg);
    if (path) {
        JSValue e = JS_GetException(ctx);
        JSValue p = JS_NewString(ctx, path);
        if (JS_IsException(p))
            JS_FreeValue(ctx, JS_GetException(ctx));
        else
            JS_DefinePropertyValueStr(ctx, e, "path", p,
                                      JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
        JS_Throw(ctx, e);
    }
    return hl_js_refusal_tag(ctx, code);
}

/* The exchange's outcome as the promise's value: { text, bytes }, or an
 * Error coded with the failure. */
// cppcheck-suppress constParameterCallback
static JSValue unix_push(JSContext *ctx, void *driver)
{
    const HlUnixExchange *x = driver;
    int st = hl_unix_exchange_status(x);
    if (!x || st != HL_UNIX_X_OK)
        return throw_coded(ctx, hl_unix_x_code(st == HL_UNIX_X_OK ? HL_UNIX_X_IO : st),
                           NULL, hl_unix_exchange_message(x));
    size_t len = 0;
    const uint8_t *p = hl_unix_exchange_data(x, &len);
    /* The answer is charged on the way in, 1 unit per 8 bytes. */
    if (hl_js_budget_charge(ctx, hl_work_bytes_units((uint64_t)len))) return JS_EXCEPTION;
    JSValue res = JS_NewObject(ctx);
    JSValue text = JS_NewStringLen(ctx, (const char *)p, len);
    JSValue ab = JS_NewArrayBufferCopy(ctx, p, len);
    if (JS_IsException(res) || JS_IsException(text) || JS_IsException(ab)) {
        JS_FreeValue(ctx, res);
        JS_FreeValue(ctx, text);
        JS_FreeValue(ctx, ab);
        return JS_EXCEPTION;
    }
    JS_DefinePropertyValueStr(ctx, res, "text", text, JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, res, "bytes", ab, JS_PROP_C_W_E);
    return res;
}

/* opts.<key> as an integer in [1, @p max]; *out keeps its default when
 * absent. 0, or -1 with an exception pending. */
static int opt_int(JSContext *ctx, JSValueConst opts, const char *key,
                   uint32_t max, uint32_t *out)
{
    JSValue v = JS_GetPropertyStr(ctx, opts, key);
    if (JS_IsException(v)) return -1;
    if (JS_IsUndefined(v) || JS_IsNull(v)) return 0;
    double d = 0;
    if (!JS_IsNumber(v) || JS_ToFloat64(ctx, &d, v) != 0 || d != (double)(int64_t)d ||
        d < 1 || d > (double)max) {
        JS_FreeValue(ctx, v);
        JS_ThrowRangeError(ctx, "unixSocket.exchange: %s must be an integer between 1 "
                           "and %u", key, (unsigned)max);
        return -1;
    }
    JS_FreeValue(ctx, v);
    *out = (uint32_t)d;
    return 0;
}

/* Read opts, copying the request at once (a view's buffer could be detached
 * or resized by later app code). 0, or -1 with an exception pending. */
static int read_opts(JSContext *ctx, JSValueConst opts, uint8_t **req, size_t *req_len,
                     uint32_t *max_bytes, uint32_t *timeout_ms)
{
    *req = NULL;
    *req_len = 0;
    if (JS_IsUndefined(opts) || JS_IsNull(opts)) return 0;
    if (!JS_IsObject(opts) || JS_IsArray(ctx, opts) != 0 || JS_IsFunction(ctx, opts)) {
        JS_ThrowTypeError(ctx, "unixSocket.exchange: options must be an object "
                          "({ request, maxBytes, timeoutMs })");
        return -1;
    }
    JSPropertyEnum *tab = NULL;
    uint32_t np = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &np, opts,
                               JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK) < 0)
        return -1;
    int bad = 0;
    for (uint32_t i = 0; i < np; i++) {
        const char *k = JS_AtomToCString(ctx, tab[i].atom);
        if (!k || (strcmp(k, "request") != 0 && strcmp(k, "maxBytes") != 0 &&
                   strcmp(k, "timeoutMs") != 0)) bad = 1;
        if (k) JS_FreeCString(ctx, k);
    }
    JS_FreePropertyEnum(ctx, tab, np);
    if (bad) {
        JS_ThrowTypeError(ctx, "unixSocket.exchange: unknown option (request, maxBytes, "
                          "timeoutMs)");
        return -1;
    }
    if (opt_int(ctx, opts, "maxBytes", HL_UNIX_MAX_BYTES_CEIL, max_bytes) != 0) return -1;
    if (opt_int(ctx, opts, "timeoutMs", HL_UNIX_TIMEOUT_MAX_MS, timeout_ms) != 0) return -1;
    /* The request last: no app code runs between its copy and the call. */
    JSValue v = JS_GetPropertyStr(ctx, opts, "request");
    if (JS_IsException(v)) return -1;
    int rc = 0;
    if (JS_IsUndefined(v) || JS_IsNull(v)) {
        /* none */
    } else if (JS_IsString(v)) {
        size_t sl = 0;
        const char *str = JS_ToCStringLen(ctx, &sl, v);   /* UTF-8 */
        if (!str) { rc = -1; goto done; }
        if (sl > HL_UNIX_REQUEST_MAX) {
            JS_FreeCString(ctx, str);
            JS_ThrowRangeError(ctx, "unixSocket.exchange: request is longer than %u bytes",
                               (unsigned)HL_UNIX_REQUEST_MAX);
            rc = -1;
            goto done;
        }
        *req = js_malloc(ctx, sl ? sl : 1);
        if (*req) { memcpy(*req, str, sl); *req_len = sl; } else rc = -1;
        JS_FreeCString(ctx, str);
    } else {
        size_t bl = 0;
        const uint8_t *p = hl_js_bytes_view(ctx, &bl, v);
        if (!p) {
            JS_ThrowTypeError(ctx, "unixSocket.exchange: request must be a string, an "
                              "ArrayBuffer or a typed array");
            rc = -1;
            goto done;
        }
        if (bl > HL_UNIX_REQUEST_MAX) {
            JS_ThrowRangeError(ctx, "unixSocket.exchange: request is longer than %u bytes",
                               (unsigned)HL_UNIX_REQUEST_MAX);
            rc = -1;
            goto done;
        }
        *req = js_malloc(ctx, bl ? bl : 1);   /* no app code since the view */
        if (*req) { if (bl) memcpy(*req, p, bl); *req_len = bl; } else rc = -1;
    }
done:
    JS_FreeValue(ctx, v);
    return rc;
}

/* unixSocket.exchange(path, opts?) -> Promise<{ text, bytes }> */
static JSValue js_unix_exchange(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)this_val;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (argc < 1 || !JS_IsString(argv[0]))
        return JS_ThrowTypeError(ctx, "unixSocket.exchange(path, opts?): path must be a string");
    uint8_t *req = NULL;
    size_t req_len = 0;
    uint32_t max_bytes = HL_UNIX_DEFAULT_MAX_BYTES;
    uint32_t timeout_ms = HL_UNIX_DEFAULT_TIMEOUT_MS;
    if (read_opts(ctx, argc > 1 ? argv[1] : JS_UNDEFINED, &req, &req_len,
                  &max_bytes, &timeout_ms) != 0)
        return JS_EXCEPTION;
    /* A string's conversion runs no app code. */
    size_t path_len = 0;
    const char *path = JS_ToCStringLen(ctx, &path_len, argv[0]);
    if (!path) { js_free(ctx, req); return JS_EXCEPTION; }
    if (strlen(path) != path_len) {
        js_free(ctx, req);
        JS_FreeCString(ctx, path);
        return throw_coded(ctx, HL_REFUSAL_DENIED, NULL, "unixSocket.exchange: the path holds a NUL");
    }

    JSValue ret = JS_EXCEPTION;
    HlAsyncCtx *actx = NULL;
    /* The floor (socket, connect, the loop's watcher and timer) and the
     * request's bytes, before anything is dialled. */
    if (hl_js_budget_charge(ctx, HL_WORK_UNIX_EXCHANGE_UNITS +
                                 hl_work_bytes_units((uint64_t)req_len)))
        goto out;

    const HlUnixSockSet *set = js ? js->base.unix_sockets : NULL;
    char dial[HL_UNIX_PATH_MAX];
    int i = set ? hl_unix_sock_find(set, path, dial) : -1;
    if (i < 0 || !hl_unix_sock_path_ok(set, i, dial)) {
        char msg[HL_UNIX_PATH_MAX + 128];
        snprintf(msg, sizeof msg, i == -2
                 ? "unixSocket.exchange: '%s' resolves to a path longer than a socket path can be"
                 : i < 0 ? "unixSocket.exchange: '%s' is not declared in the manifest's net.unixSocket.paths"
                         : "unixSocket.exchange: '%s' runs through a symbolic link or is not a socket",
                 path);
        throw_coded(ctx, HL_REFUSAL_DENIED, path, msg);
        goto out;
    }
    if (!js->base.async_ctx) {
        JS_ThrowTypeError(ctx, "unixSocket.exchange: no event loop");
        goto out;
    }
    /* Admission: the in-flight cap, then the request copy and the answer's
     * buffer held on the VM's off-heap total under its heap limit. */
    if (js->base.unix_inflight >= HL_UNIX_MAX_INFLIGHT) {
        hl_js_refuse(ctx, HL_REFUSAL_BUSY,
                     JS_ThrowRangeError(ctx, "unixSocket.exchange: too many exchanges in "
                                        "flight (at most %d per VM)", HL_UNIX_MAX_INFLIGHT));
        goto out;
    }
    if (hl_js_async_gate(ctx, js, "unixSocket.exchange") != 0) goto out;
#ifdef HL_ENABLE_DB
    if (hl_js_db_refuse_wait(ctx, "unixSocket.exchange") != 0) goto out;
#endif
    HlOffheapHold hold = {0};
    if (hl_offheap_take(&hold, &js->wasm_buf_bytes, js->max_heap_bytes,
                        req_len + max_bytes) != 0) {
        hl_js_refuse(ctx, HL_REFUSAL_BUSY,
                     JS_ThrowRangeError(ctx, "unixSocket.exchange: the exchange would take "
                                        "the VM's off-heap copies past its heap limit"));
        goto out;
    }
    /* The deadline, clamped to what is left of the run's. Nothing has
     * started yet, so a spent run rejects as a timeout like any other. */
    uint64_t ms = hl_run_deadline_clamp_ms(timeout_ms);
    if (ms == 0) ms = 1;   /* the exchange's own timer reports it */

    actx = hl_async_ctx_create(js->server, js->base.net_ctx, js->base.alloc);
    if (!actx) {
        hl_offheap_drop(&hold);
        JS_ThrowInternalError(ctx, "unixSocket.exchange: out of memory");
        goto out;
    }
    actx->hold = hold;                          /* given back when the ctx goes */
    actx->inflight = &js->base.unix_inflight;
    js->base.unix_inflight++;
    JSValue fns[2];
    JSValue promise = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(promise)) { hl_async_ctx_free(actx); goto out; }
    extern HlAsyncCont *hl_js_async_cont_create(HlJS *js,
        JSValue resolve, JSValue reject, HlAllocator *alloc,
        JSValue (*push_result)(JSContext *, void *));
    HlAsyncCont *cont = hl_js_async_cont_create(js, fns[0], fns[1], js->base.alloc,
                                                unix_push);
    if (!cont) {
        JS_FreeValue(ctx, fns[0]);
        JS_FreeValue(ctx, fns[1]);
        JS_FreeValue(ctx, promise);
        hl_async_ctx_free(actx);
        if (!JS_HasException(ctx)) JS_ThrowInternalError(ctx, "unixSocket.exchange: out of memory");
        goto out;
    }
    actx->cont = cont;
    actx->detached = (hl_js_cont_suspend_conn(cont) == NULL);
    char why[192];
    if (hl_unix_op_start(actx, js->base.async_ctx, dial, req, req_len, max_bytes,
                         (uint32_t)ms, why, sizeof why) != 0) {
        actx->cont->destroy(actx->cont);   /* never armed: frees resolve / reject */
        actx->cont = NULL;
        hl_async_ctx_free(actx);
        JS_FreeValue(ctx, promise);
        JS_ThrowTypeError(ctx, "%s", why);
        goto out;
    }
    if (!actx->detached) {
        if (hl_js_op_suspend(js, (HlSuspendOp *)&actx->op) < 0) {
            actx->cont->destroy(actx->cont);
            actx->cont = NULL;
            hl_async_ctx_cancel(actx);     /* frees the exchange: the socket closes */
            JS_FreeValue(ctx, promise);
            JS_ThrowInternalError(ctx, "unixSocket.exchange: failed to suspend");
            goto out;
        }
    } else {
        /* No request holds it: a teardown cancels it, and the exchange's
         * free closes the socket. */
        hl_async_ctx_track(actx, &js->base.async_live);
    }
    ret = promise;
out:
    JS_FreeCString(ctx, path);
    js_free(ctx, req);
    return ret;
}

static int js_unix_module_init(JSContext *ctx, JSModuleDef *m)
{
    if (hl_js_check_module_declared(ctx, "hull/net/unix-socket", "hull:net:unix-socket") != 0) return -1;
    JSValue unix_obj = JS_NewObject(ctx);
    if (JS_IsException(unix_obj)) return -1;
    JS_SetPropertyStr(ctx, unix_obj, "exchange",
                      JS_NewCFunction(ctx, js_unix_exchange, "exchange", 2));
    hl_js_export_frozen(ctx, m, "unixSocket", unix_obj);
    return 0;
}

int hl_js_init_unix_socket_module(JSContext *ctx, HlJS *js)
{
    (void)js;
    JSModuleDef *m = JS_NewCModule(ctx, "hull:net:unix-socket", js_unix_module_init);
    if (!m) return -1;
    JS_AddModuleExport(ctx, m, "unixSocket");
    return 0;
}
