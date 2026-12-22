/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "form_data_boot.h"

static int hl_js_install_form_data(JSContext *ctx)
{
    JSValue result = JS_Eval(ctx, (const char *)form_data_boot,
                             sizeof form_data_boot - 1,
                             "<FormData>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(result)) return -1;
    JS_FreeValue(ctx, result);
    return 0;
}
