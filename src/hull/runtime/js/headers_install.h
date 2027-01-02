/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Private install hook. Called before intrinsic hardening and before app code. */
#include "headers_boot.h"
#ifdef HL_ENABLE_FETCH
#include "fetch_boot.h"
#ifdef HL_ENABLE_FETCH_FORM_DATA
#include "fetch_form_data_boot.h"
#endif
#ifdef HL_ENABLE_WEB_HANDLER
#include "web_handler_boot.h"

/* Weak table values can keep another unreachable graph alive for a GC
 * pass. QuickJS bases the next threshold on that inflated live size.
 * Check growth between requests, while the new route owns no body yet.
 * Use Hull's charged collector, with no change to the VM heap limit. */
static JSValue hl_js_web_checkpoint(JSContext *ctx, JSValueConst self,
                                     int argc, JSValueConst *args)
{
    (void)self;
    (void)argc;
    (void)args;
    HlJS *js = JS_GetContextOpaque(ctx);
    size_t used = JS_GetMallocSize(js->rt);
    if (!js->web_gc_baseline || used < js->web_gc_baseline)
        js->web_gc_baseline = used;
    if (used - js->web_gc_baseline >= 1024u * 1024u) {
        if (hl_js_gc_for_retry(ctx) || hl_js_gc_for_retry(ctx))
            return JS_EXCEPTION;
        js->web_gc_baseline = JS_GetMallocSize(js->rt);
    }
    return JS_UNDEFINED;
}
#endif
#include "hull/cap/crypto.h"

static JSValue hl_js_form_boundary(JSContext *ctx, JSValueConst self,
                                   int argc, JSValueConst *args)
{
    (void)self;
    (void)argc;
    (void)args;
    uint8_t bytes[16];
    char boundary[32];
    const char *hex = "0123456789abcdef";
    if (hl_cap_crypto_random(bytes, sizeof bytes) != 0)
        return JS_ThrowInternalError(ctx, "Multipart boundary unavailable");
    for (size_t i = 0; i < sizeof bytes; ++i) {
        boundary[2*i] = hex[bytes[i] >> 4];
        boundary[2*i+1] = hex[bytes[i] & 15];
    }
    return JS_NewStringLen(ctx, boundary, sizeof boundary);
}
#endif

static int hl_js_install_headers(JSContext *ctx, JSValueConst readable_ops)
{
    JSValue result = JS_Eval(ctx, (const char *)headers_boot,
                             sizeof headers_boot - 1, "<Headers>",
                             JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(result)) return -1;
#ifdef HL_ENABLE_FETCH
    JSValue init = JS_Eval(ctx, (const char *)fetch_boot, sizeof fetch_boot - 1,
                           "<Fetch>", JS_EVAL_TYPE_GLOBAL);
    JSValue boundary = JS_IsException(init) ? JS_EXCEPTION :
        JS_NewCFunction(ctx, hl_js_form_boundary, "formBoundary", 0);
    JSValue form_reader = JS_UNDEFINED;
#ifdef HL_ENABLE_FETCH_FORM_DATA
    if (!JS_IsException(boundary))
        form_reader = JS_Eval(ctx, (const char *)fetch_form_data_boot,
                              sizeof fetch_form_data_boot - 1,
                              "<FetchFormData>", JS_EVAL_TYPE_GLOBAL);
#endif
    JSValue args[] = { result, readable_ops, boundary, form_reader,
#ifdef HL_ENABLE_RESPONSE_REDIRECT
        JS_TRUE
#else
        JS_FALSE
#endif
    };
    JSValue installed = JS_IsException(boundary) || JS_IsException(form_reader)
        ? JS_EXCEPTION :
        JS_Call(ctx, init, JS_UNDEFINED, 5, args);
    JS_FreeValue(ctx, form_reader);
    JS_FreeValue(ctx, boundary);
    JS_FreeValue(ctx, init);
    JS_FreeValue(ctx, result);
    if (JS_IsException(installed)) return -1;
#ifdef HL_ENABLE_WEB_HANDLER
    JSValue adapter = JS_Eval(ctx, (const char *)web_handler_boot,
                              sizeof web_handler_boot - 1, "<WebHandler>",
                              JS_EVAL_TYPE_GLOBAL);
    JSValue checkpoint = JS_IsException(adapter) ? JS_EXCEPTION :
        JS_NewCFunction(ctx, hl_js_web_checkpoint, "webCheckpoint", 0);
    JSValue handler_args[] = { installed, checkpoint };
    JSValue ready = JS_IsException(checkpoint) ? JS_EXCEPTION :
        JS_Call(ctx, adapter, JS_UNDEFINED, 2, handler_args);
    JS_FreeValue(ctx, checkpoint);
    JS_FreeValue(ctx, adapter);
    JS_FreeValue(ctx, installed);
    if (JS_IsException(ready)) return -1;
    JS_FreeValue(ctx, ready);
#else
    JS_FreeValue(ctx, installed);
#endif
#else
    (void)readable_ops;
    JS_FreeValue(ctx, result);
#endif
    return 0;
}
