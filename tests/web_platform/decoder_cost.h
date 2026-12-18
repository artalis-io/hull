/* Included by codec_cost.c only. SPDX-License-Identifier: AGPL-3.0-or-later */
#include <time.h>
#define HL_RUNTIME_JS_INTERNAL_H
static int refuse;
static int hl_js_budget_charge(JSContext *ctx, uint64_t units)
{
    if (!refuse || !units) return 0;
    JS_ThrowRangeError(ctx, "injected budget refusal");
    return -1;
}
#define memcpy measure_copy
#include "text_decoder.c"
#undef memcpy

static JSValue evaluate(JSContext *ctx, const char *expr)
{
    JSValue v = JS_Eval(ctx, expr, strlen(expr), "decoder probe", JS_EVAL_TYPE_GLOBAL);
    assert(!JS_IsException(v));
    return v;
}

static size_t probe(const char *name, const char *expr, size_t fault, int deny)
{
    JSRuntime *rt = JS_NewRuntime();
    JS_SetMemoryLimit(rt, 64 * 1024 * 1024);
    JSContext *ctx = JS_NewContext(rt);
    assert(ctx && hl_js_install_text_decoder(ctx) == 0);
    JSValue d = evaluate(ctx, "new TextDecoder()");
    JSValue fn = JS_GetPropertyStr(ctx, d, "decode");
    JSValue args[] = {evaluate(ctx, expr), evaluate(ctx, "({stream:true})")};
    JS_RunGC(rt);
    JS_SetGCThreshold(rt, 0);
    size_t initial = peak = JS_GetMallocSize(rt);
    allocs = requested = resizes = copies = copied = calls = shrink = 0;
    nth = fault ? fault : SIZE_MAX;
    refuse = deny;
    clock_t start = clock();
    JSValue result = JS_Call(ctx, fn, d, 2, args);
    clock_t elapsed = clock() - start;
    nth = refuse = 0;
    assert(JS_IsException(result) == JS_HasException(ctx));
    if (fault && fault == shrink) {
        /* string_buffer_end tolerates failure to shrink. Verify every byte. */
        const char *unit = !strcmp(name, "multibyte") ? "€" : "�";
        size_t len;
        const char *text = JS_ToCStringLen(ctx, &len, result);
        assert(text && len == (!strcmp(name, "multibyte") ? 4095 : 12288));
        for (size_t i = 0; i < len; i += 3) assert(!memcmp(text + i, unit, 3));
        JS_FreeCString(ctx, text);
        JS_FreeValue(ctx, result);
    } else if (fault || deny) {
        assert(JS_IsException(result));
        JS_FreeValue(ctx, JS_GetException(ctx));
        JSValue retry = JS_Call(ctx, fn, d, 0, NULL);
        assert(JS_IsString(retry));
        const char *text = JS_ToCString(ctx, retry);
        assert(text && !*text);
        JS_FreeCString(ctx, text);
        JS_FreeValue(ctx, retry);
    } else {
        assert(JS_IsString(result));
        printf("%s,%zu,%zu,%zu,%zu,%zu,%zu,%.3f,", name, allocs, resizes, requested,
               copies, copied, peak - initial, elapsed * 1e6 / CLOCKS_PER_SEC);
        JS_FreeValue(ctx, result);
        JS_RunGC(rt);
        printf("%lld,", (long long)JS_GetMallocSize(rt) - (long long)initial);
        start = clock();
        for (int i = 0; i < 100; ++i) {
            JSValue next = JS_Call(ctx, fn, d, 2, args);
            assert(JS_IsString(next));
            JS_FreeValue(ctx, next);
        }
        printf("%.3f\n", (clock() - start) * 1e4 / CLOCKS_PER_SEC);
    }
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, d);
    JS_RunGC(rt);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    return calls;
}

int main(void)
{
    puts("input,allocs,resizes,requested,copies,copied,peak_delta,first_us,retained_delta,mean_us");
    const char *names[] = {"ascii", "multibyte", "malformed", "single", "pending"};
    const char *sources[] = {"new Uint8Array(4096).fill(65)",
        "Uint8Array.from({length:4095},(_,i)=>[226,130,172][i%3])",
        "new Uint8Array(4096).fill(255)", "Uint8Array.of(65)", "Uint8Array.of(240,159,146)"};
    for (int i = 0; i < 5; ++i) {
        size_t count = probe(names[i], sources[i], 0, 0);
        probe(names[i], sources[i], 0, 1);
        for (size_t j = 1; j <= count; ++j) probe(names[i], sources[i], j, 0);
        fprintf(stderr, "%s: %zu allocation refusals, one budget refusal\n", names[i], count);
    }
    return 0;
}
