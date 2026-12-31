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
    /* Only the boot closure receives WeakRef. Never expose collector
     * observation or finalization callbacks to application code. */
    if (JS_AddIntrinsicWeakRef(ctx) != 0) return -1;
    JSValue global = JS_GetGlobalObject(ctx);
    if (JS_IsException(global)) return -1;
    JSValue weak_ref = JS_GetPropertyStr(ctx, global, "WeakRef");
    JSAtom weak_atom = JS_NewAtom(ctx, "WeakRef");
    JSAtom final_atom = JS_NewAtom(ctx, "FinalizationRegistry");
    if (weak_atom == JS_ATOM_NULL || final_atom == JS_ATOM_NULL) {
        JS_FreeAtom(ctx, weak_atom);
        JS_FreeAtom(ctx, final_atom);
        JS_FreeValue(ctx, weak_ref);
        JS_FreeValue(ctx, global);
        return -1;
    }
    int removed_weak = JS_DeleteProperty(ctx, global, weak_atom, 0);
    int removed_final = JS_DeleteProperty(ctx, global, final_atom, 0);
    JS_FreeAtom(ctx, weak_atom);
    JS_FreeAtom(ctx, final_atom);
    JS_FreeValue(ctx, global);
    if (!JS_IsFunction(ctx, weak_ref) || removed_weak != 1 ||
        removed_final != 1) {
        JS_FreeValue(ctx, weak_ref);
        return -1;
    }
    JSValue init = JS_Eval(ctx, (const char *)abort_signal_boot,
                             sizeof abort_signal_boot - 1,
                             "<AbortSignal>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init)) {
        JS_FreeValue(ctx, weak_ref);
        return -1;
    }
    JSValue fn = JS_NewCFunction(ctx, hl_js_abort_schedule, "scheduleTimeout", 2);
    JSValue args[3] = { fn, trusted_factory, weak_ref };
    JSValue result = JS_IsException(fn) ? JS_EXCEPTION
                       : JS_Call(ctx, init, JS_UNDEFINED, 3, args);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, weak_ref);
    JS_FreeValue(ctx, init);
    if (JS_IsException(result)) return -1;
    JS_FreeValue(ctx, result);
    return 0;
}
