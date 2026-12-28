/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "dom_exception_boot.h"

static int hl_js_install_dom_exception(JSContext *ctx)
{
    JSValue init = JS_Eval(ctx, (const char *)dom_exception_boot,
                           sizeof dom_exception_boot - 1,
                           "<DOMException>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init)) return -1;
    JSValue result = JS_Call(ctx, init, JS_UNDEFINED, 0, NULL);
    JS_FreeValue(ctx, init);
    if (JS_IsException(result)) return -1;
    JS_FreeValue(ctx, result);
    return 0;
}
