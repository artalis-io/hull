/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "readable_stream_boot.h"

static JSValue hl_js_stream_owner_tag(JSContext *ctx, JSValueConst self,
                                      int argc, JSValueConst *args)
{
    (void)self; (void)argc; (void)args;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    return JS_NewBigInt64(ctx, js && js->rt ? (int64_t)JS_GetJobTag(js->rt) : 0);
}

static JSValue hl_js_stream_owner_failed(JSContext *ctx, JSValueConst self,
                                         int argc, JSValueConst *args)
{
    (void)self;
    int64_t tag = 0;
    if (argc < 1 || JS_ToBigInt64(ctx, &tag, args[0]) != 0)
        return JS_ThrowTypeError(ctx, "Stream owner tag required");
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    return JS_NewBool(ctx, hl_js_run_tag_failed(js, (uint64_t)tag));
}

static int hl_js_install_readable_stream(JSContext *ctx)
{
    JSValue init = JS_Eval(ctx, (const char *)readable_stream_boot,
                             sizeof readable_stream_boot - 1,
                             "<ReadableStream>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init)) return -1;
    JSValue tag = JS_NewCFunction(ctx, hl_js_stream_owner_tag,
                                  "streamOwnerTag", 0);
    JSValue failed = JS_NewCFunction(ctx, hl_js_stream_owner_failed,
                                     "streamOwnerFailed", 1);
    JSValue args[2] = { tag, failed };
    JSValue result = JS_IsException(tag) || JS_IsException(failed)
                       ? JS_EXCEPTION : JS_Call(ctx, init, JS_UNDEFINED, 2, args);
    JS_FreeValue(ctx, tag);
    JS_FreeValue(ctx, failed);
    JS_FreeValue(ctx, init);
    int threw = JS_IsException(result);
    JS_FreeValue(ctx, result);
    return threw ? -1 : 0;
}
