/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Private boot hook, before application code and intrinsic hardening. */
#include "blob_boot.h"
#include "hull/shared/work_charge.h"
#ifdef HL_ENABLE_FILE
#include "file_install.h"
#endif
#ifdef HL_ENABLE_FORM_DATA
#include "form_data_install.h"
#endif

static JSValue hl_js_blob_charge(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    (void)this_val;
    int64_t n;
    if (argc != 1 || JS_ToInt64(ctx, &n, argv[0]) < 0) return JS_EXCEPTION;
    if (n < 0 || n > 4 * 1024 * 1024)
        return JS_ThrowRangeError(ctx, "Blob exceeds byte limit");
    if (hl_js_budget_charge(ctx, hl_work_bytes_units((uint64_t)n)) < 0)
        return JS_EXCEPTION;
    return JS_UNDEFINED;
}

static int hl_js_install_blob(JSContext *ctx)
{
    JSValue global = JS_GetGlobalObject(ctx);
    if (JS_IsException(global)) return -1;
    JSValue fn = JS_NewCFunction(ctx, hl_js_blob_charge, "__hullBlobCharge", 1);
    if (JS_IsException(fn) || JS_SetPropertyStr(ctx, global, "__hullBlobCharge", fn) < 0) {
        JS_FreeValue(ctx, global);
        return -1;
    }
    JS_FreeValue(ctx, global);
    JSValue result = JS_Eval(ctx, (const char *)blob_boot,
                             sizeof blob_boot - 1, "<Blob>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(result)) return -1;
    JS_FreeValue(ctx, result);
#ifdef HL_ENABLE_FILE
    if (hl_js_install_file(ctx) != 0) return -1;
#endif
#ifdef HL_ENABLE_FORM_DATA
    if (hl_js_install_form_data(ctx) != 0) return -1;
#endif
    return 0;
}

static int hl_js_remove_blob_internal(JSContext *ctx)
{
    JSValue global = JS_GetGlobalObject(ctx);
    if (JS_IsException(global)) return -1;
    JSAtom internal = JS_NewAtom(ctx, "__hullBlobInternal");
    if (internal == JS_ATOM_NULL) { JS_FreeValue(ctx, global); return -1; }
    int deleted = JS_DeleteProperty(ctx, global, internal, 0);
    JS_FreeAtom(ctx, internal);
    JS_FreeValue(ctx, global);
    return deleted < 0 ? -1 : 0;
}
