/*
 * mod_time.c - hull:time module (timestamps, date formatting)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "mod_buffer.h"
#include "hull/shared/work_charge.h"   /* HL_WORK_CALL_UNITS (audit 40) */
#include "hull/cap/time.h"
#include "internal.h"   /* hl_js_export_frozen (audit 18) */

static JSValue js_time_now(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewInt64(ctx, hl_cap_time_now());
}

static JSValue js_time_now_ms(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewInt64(ctx, hl_cap_time_now_ms());
}

static JSValue js_time_clock(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewInt64(ctx, hl_cap_time_clock());
}

static JSValue js_time_date(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    char buf[16];
    if (hl_js_budget_charge(ctx, HL_WORK_CALL_UNITS))   /* audit 40 */
        return JS_EXCEPTION;
    if (hl_cap_time_date(buf, sizeof(buf)) != 0)
        return JS_ThrowInternalError(ctx, "time.date() failed");
    return JS_NewString(ctx, buf);
}

static JSValue js_time_datetime(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    char buf[32];
    if (hl_js_budget_charge(ctx, HL_WORK_CALL_UNITS))   /* audit 40 */
        return JS_EXCEPTION;
    if (hl_cap_time_datetime(buf, sizeof(buf)) != 0)
        return JS_ThrowInternalError(ctx, "time.datetime() failed");
    return JS_NewString(ctx, buf);
}

static int js_time_module_init(JSContext *ctx, JSModuleDef *m)
{
    if (hl_js_check_module_declared(ctx, "hull/time", "hull:time") != 0) return -1;

    JSValue time_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, time_obj, "now",
                      JS_NewCFunction(ctx, js_time_now, "now", 0));
    JS_SetPropertyStr(ctx, time_obj, "nowMs",
                      JS_NewCFunction(ctx, js_time_now_ms, "nowMs", 0));
    JS_SetPropertyStr(ctx, time_obj, "clock",
                      JS_NewCFunction(ctx, js_time_clock, "clock", 0));
    JS_SetPropertyStr(ctx, time_obj, "date",
                      JS_NewCFunction(ctx, js_time_date, "date", 0));
    JS_SetPropertyStr(ctx, time_obj, "datetime",
                      JS_NewCFunction(ctx, js_time_datetime, "datetime", 0));
    hl_js_export_frozen(ctx, m, "time", time_obj);
    return 0;
}

int hl_js_init_time_module(JSContext *ctx, HlJS *js)
{
    (void)js;
    JSModuleDef *m = JS_NewCModule(ctx, "hull:time", js_time_module_init);
    if (!m)
        return -1;
    JS_AddModuleExport(ctx, m, "time");
    return 0;
}

#ifdef HL_ENABLE_WEB_PERFORMANCE
#include "web_performance_boot.h"
static JSValue web_performance_check(JSContext *ctx, JSValueConst self,
                           int argc, JSValueConst *argv)
{
    (void)self; (void)argc; (void)argv;
    HlJS *js = JS_GetContextOpaque(ctx);
    if (!js || !js->web_performance_allowed)
        return JS_ThrowTypeError(ctx, "Requires hull/time@1");
    return JS_UNDEFINED;
}
#include "hull/shared/async_backend.h"
static JSValue web_clock(JSContext *ctx, JSValueConst self,
                         int argc, JSValueConst *argv)
{
    (void)self; (void)argc; (void)argv;
    return JS_NewFloat64(ctx, (double)hl_async_backend()->monotonic_ms());
}

int hl_js_install_web_performance(JSContext *ctx)
{
    JSValue init = JS_Eval(ctx, (const char *)web_performance_boot,
                           sizeof web_performance_boot - 1, "<web_performance>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init)) return -1;
    JSValue args[] = {
        JS_NewCFunction(ctx, web_performance_check, "admit", 0),
        JS_NewCFunction(ctx, web_clock, "web_clock", 1),
    };
    int count = (int)(sizeof args / sizeof args[0]);
    int bad = 0;
    for (int i = 0; i < count; ++i) bad |= JS_IsException(args[i]);
    JSValue result = bad ? JS_EXCEPTION : JS_Call(ctx, init, JS_UNDEFINED, count, args);
    for (int i = 0; i < count; ++i) JS_FreeValue(ctx, args[i]);
    JS_FreeValue(ctx, init);
    if (JS_IsException(result)) return -1;
    JS_FreeValue(ctx, result);
    return 0;
}
#endif
