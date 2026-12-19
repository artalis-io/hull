/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Called after Blob boot and before private internals are removed. */
#include "file_boot.h"

static int hl_js_install_file(JSContext *ctx)
{
    JSValue result = JS_Eval(ctx, (const char *)file_boot,
                             sizeof file_boot - 1, "<File>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(result)) return -1;
    JS_FreeValue(ctx, result);
    return 0;
}
