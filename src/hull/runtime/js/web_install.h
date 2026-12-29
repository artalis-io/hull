/* Private host hook for the synchronous Web bindings. SPDX-License-Identifier: AGPL-3.0-or-later */
#include "web_boot.h"
#include "hull/shared/work_charge.h"
#include "hull/shared/utf8_decoder.h"

static JSValue web_decode(JSContext *ctx, JSValueConst self, int argc, JSValueConst *args)
{
    (void)self;
    (void)argc;
    size_t n;
    const char *s = JS_ToCStringLen(ctx, &n, args[0]);
    if (!s) return JS_EXCEPTION;
    JSValue result = JS_EXCEPTION;
    if (n > 3 * 65536) {
        JS_ThrowRangeError(ctx, "URL component too large");
    } else if (!hl_js_budget_charge(ctx, hl_work_bytes_units(8 + 8 * n))) {
        uint8_t *bytes = js_malloc(ctx, 4 * n + 1);
        if (bytes) {
            size_t len = 0;
            for (size_t i = 0; i < n; i++) {
                if (s[i] == '%' && n - i >= 3) {
                    const char *digits = "0123456789ABCDEFabcdef";
                    const char *a = s[i+1] ? strchr(digits, s[i+1]) : NULL;
                    const char *b = s[i+2] ? strchr(digits, s[i+2]) : NULL;
                    if (a && b) {
                        int hi = (int)(a - digits), lo = (int)(b - digits);
                        bytes[len++] = (uint8_t)((hi >= 16 ? hi - 6 : hi) * 16 +
                                                (lo >= 16 ? lo - 6 : lo));
                        i += 2;
                        continue;
                    }
                }
                bytes[len++] = (uint8_t)s[i];
            }
            HlDecoded r = hl_utf8_decode(bytes, len, bytes+n, false, false, true, false);
            result = JS_NewStringLen(ctx, (char *)bytes+n, r.written);
            js_free(ctx, bytes);
        }
    }
    JS_FreeCString(ctx, s);
    return result;
}

static int install_web(JSContext *ctx)
{
    JSValue init = JS_Eval(ctx, (const char *)web_boot, sizeof web_boot - 1,
                           "<Web>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init)) return -1;
    JSValue fn = JS_NewCFunction(ctx, web_decode, "decode", 1);
    JSValue ret = JS_IsException(fn) ? JS_EXCEPTION : JS_Call(ctx, init, JS_UNDEFINED, 1, &fn);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, init);
    if (JS_IsException(ret)) return -1;
    JS_FreeValue(ctx, ret);
    return 0;
}
