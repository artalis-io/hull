/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "structured_clone_boot.h"

/* Private boot helpers. Match actual QuickJS classes without invoking proxy
 * traps or consulting application-controlled constructor or toStringTag. */
static JSValue hl_js_clone_class(JSContext *ctx, JSValueConst self,
                                 int argc, JSValueConst *args)
{
    (void)self;
    return JS_NewUint32(ctx, argc ? JS_GetClassID(args[0]) : 0);
}

static JSValue hl_js_clone_detach(JSContext *ctx, JSValueConst self,
                                  int argc, JSValueConst *args)
{
    (void)self;
    for (int i = 0; i < argc; ++i) JS_DetachArrayBuffer(ctx, args[i]);
    return JS_UNDEFINED;
}

static int hl_js_install_structured_clone(JSContext *ctx)
{
    JSValue init = JS_Eval(ctx, (const char *)structured_clone_boot,
                           sizeof structured_clone_boot - 1,
                           "<structuredClone>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init)) return -1;
    JSValue args[2];
    args[0] = JS_NewCFunction(ctx, hl_js_clone_class, "cloneClass", 1);
    args[1] = JS_IsException(args[0]) ? JS_EXCEPTION :
        JS_NewCFunction(ctx, hl_js_clone_detach, "cloneDetach", 1);
    JSValue result = JS_IsException(args[1]) ? JS_EXCEPTION :
        JS_Call(ctx, init, JS_UNDEFINED, 2, args);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, init);
    if (JS_IsException(result)) return -1;
    JS_FreeValue(ctx, result);
    return 0;
}
