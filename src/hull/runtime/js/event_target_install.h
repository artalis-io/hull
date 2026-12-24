/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "event_target_boot.h"

static int hl_js_install_event_target(JSContext *ctx)
{
    JSValue result = JS_Eval(ctx, (const char *)event_target_boot,
                             sizeof event_target_boot - 1,
                             "<EventTarget>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(result)) return -1;
    JS_FreeValue(ctx, result);
    return 0;
}
