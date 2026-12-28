/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "queuing_strategies_boot.h"

static int hl_js_install_queuing_strategies(JSContext *ctx)
{
    JSValue result = JS_Eval(ctx, (const char *)queuing_strategies_boot,
                             sizeof queuing_strategies_boot - 1,
                             "<QueuingStrategies>", JS_EVAL_TYPE_GLOBAL);
    int threw = JS_IsException(result);
    JS_FreeValue(ctx, result);
    return threw ? -1 : 0;
}
