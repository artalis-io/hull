/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Test-only microprobe. Compile instead of qjs_quickjs.o. Count explicit
 * memory operations in quickjs.c, outside the JS input creation phase. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HL_ENABLE_TEXT_ENCODER
static size_t peak;
#endif
static size_t allocs, requested, resizes, copies, copied;
static void *measure_copy(void *dst, const void *src, size_t n)
{
    copies++;
    copied += n;
    return memcpy(dst, src, n);
}
static void *measure_move(void *dst, const void *src, size_t n)
{
    copies++;
    copied += n;
    return memmove(dst, src, n);
}

#undef memcpy
#undef memmove
#define memcpy measure_copy
#define memmove measure_move
#ifdef HL_ENABLE_TEXT_DECODER
static size_t nth, calls, shrink;
#endif
#include "measured_quickjs.c"
#undef memcpy
#undef memmove

#ifdef HL_ENABLE_TEXT_DECODER
#include "decoder_cost.h"
#elif defined(HL_ENABLE_TEXT_ENCODER)
#include "encoder_cost.h"
#else
int main(void)
{
    JSRuntime *rt = JS_NewRuntime();
    assert(rt);
    JS_SetMemoryLimit(rt, 64 * 1024 * 1024);
    JSContext *ctx = JS_NewContext(rt);
    assert(ctx);
    const char *units[] = {"A", "\\u00e9", "\\u20ac", "\\ud83d\\ude00", "\\ud800"};
    const size_t widths[] = {1, 2, 3, 4, 3};
    const int sizes[] = {0, 16, 4096, 1048576};
    puts("atom,repetitions,utf8_bytes,js_malloc_rt,js_realloc_rt,requested,copy_calls,copy_bytes");
    for (size_t i = 0; i < sizeof(units)/sizeof(*units); ++i) {
        for (size_t j = 0; j < sizeof(sizes)/sizeof(*sizes); ++j) {
            char expr[80];
            snprintf(expr, sizeof(expr), "'%s'.repeat(%d)", units[i], sizes[j]);
            JSValue src = JS_Eval(ctx, expr, strlen(expr), "cost", JS_EVAL_TYPE_GLOBAL);
            assert(JS_IsString(src));
            allocs = requested = resizes = copies = copied = 0;
            JSValue scalar = js_string_toWellFormed(ctx, src, 0, NULL);
            assert(JS_IsString(scalar));
            size_t len;
            const char *p = JS_ToCStringLen(ctx, &len, scalar);
            assert(p && len == widths[i] * sizes[j]);
            printf("%s,%d,%zu,%zu,%zu,%zu,%zu,%zu\n",
                   units[i], sizes[j], len, allocs, resizes, requested, copies, copied);
            JS_FreeCString(ctx, p);
            JS_FreeValue(ctx, scalar);
            JS_FreeValue(ctx, src);
        }
    }
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    return 0;
}
#endif
