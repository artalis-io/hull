/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "abort_signal_boot.h"

static JSValue hl_js_abort_schedule(JSContext *ctx, JSValueConst self,
                                    int argc, JSValueConst *args)
{
    (void)self;
    if (argc < 2 || !JS_IsNumber(args[0]) || !JS_IsFunction(ctx, args[1]))
        return JS_ThrowTypeError(ctx, "Invalid AbortSignal timeout");
    int64_t delay = 0;
    if (JS_ToInt64(ctx, &delay, args[0]) != 0) return JS_EXCEPTION;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.async_ctx || js->base.shutting_down)
        return JS_ThrowTypeError(ctx, "AbortSignal.timeout requires an active event loop");
    if (hl_js_async_gate(ctx, js, "AbortSignal.timeout") != 0)
        return JS_EXCEPTION;
    if (hl_js_task_schedule_abort_timeout(js, args[1], (uint64_t)delay) != 0)
        return JS_ThrowInternalError(ctx, "AbortSignal timeout capacity or allocation refused");
    return JS_UNDEFINED;
}

static int hl_js_install_abort_signal(JSContext *ctx, JSValueConst trusted_factory)
{
    JSValue init = JS_Eval(ctx, (const char *)abort_signal_boot,
                             sizeof abort_signal_boot - 1,
                             "<AbortSignal>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init)) return -1;
    JSValue fn = JS_NewCFunction(ctx, hl_js_abort_schedule, "scheduleTimeout", 2);
    JSValue args[2] = { fn, trusted_factory };
    JSValue result = JS_IsException(fn) ? JS_EXCEPTION
                       : JS_Call(ctx, init, JS_UNDEFINED, 2, args);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, init);
    if (JS_IsException(result)) return -1;
    JS_FreeValue(ctx, result);
    return 0;
}
