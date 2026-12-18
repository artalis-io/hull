/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Included only by the instrumented QuickJS microprobe. Real binding code,
 * isolated charge seam, no application entry or Hull dispatch meter. */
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
#include "text_encoder.c"
#undef memcpy

static JSValue evaluate(JSContext *ctx, const char *expr)
{
    JSValue v = JS_Eval(ctx, expr, strlen(expr), "cost", JS_EVAL_TYPE_GLOBAL);
    assert(!JS_IsException(v));
    return v;
}

int main(void)
{
    JSRuntime *rt = JS_NewRuntime();
    JS_SetMemoryLimit(rt, 64 * 1024 * 1024);
    JSContext *ctx = JS_NewContext(rt);
    assert(ctx && hl_js_install_text_encoder(ctx) == 0);
    JSValue e = evaluate(ctx, "new TextEncoder()");
    const char *modes[] = {"conversion", "encode", "encodeInto", "tiny"};
    const char *units[] = {"A", "\\u00e9", "\\u20ac", "\\ud83d\\ude00", "\\ud800", "rope_A"};
    const int widths[] = {1,2,3,4,3,1};
    puts("atom,repetitions,mode,allocs,resizes,requested,copies,copied,peak_delta,mean_us");
    for (int i=0; i<6; ++i) for (int m=0; m<4; ++m) {
        char expr[96];
        const int n = 1048576;
        snprintf(expr,sizeof expr,"'%s'.repeat(%d)",units[i],n);
        if (i==5) snprintf(expr,sizeof expr,"'A'.repeat(%d)+'A'.repeat(%d)",n/2,n/2);
        JSValue src = evaluate(ctx,expr);
        if (i==5) assert(JS_VALUE_GET_TAG(src)==JS_TAG_STRING_ROPE);
        JSValue fn = JS_GetPropertyStr(ctx,e,m==1?"encode":"encodeInto");
        int capacity = m==3 ? 3 : n*widths[i];
        snprintf(expr,sizeof expr,"new Uint8Array(%d)",capacity);
        JSValue dst = evaluate(ctx,expr);
        JSValue args[] = {src,dst};
        size_t initial = peak = JS_GetMallocSize(rt);
        allocs=requested=resizes=copies=copied=0;
        clock_t start=clock();
        for (int k=0;k<10;++k) {
            JSValue result;
            if (m==0) {
                result=js_string_toWellFormed(ctx,src,0,NULL);
                size_t len;
                const char *p=JS_ToCStringLen(ctx,&len,result);
                assert(p && len==(size_t)capacity);
                JS_FreeCString(ctx,p);
            } else {
                result=JS_Call(ctx,fn,e,m==1?1:2,args);
                assert(!JS_IsException(result));
            }
            if (!k) printf("%s,%d,%s,%zu,%zu,%zu,%zu,%zu,%zu,",units[i],n,modes[m],
                           allocs,resizes,requested,copies,copied,peak-initial);
            JS_FreeValue(ctx,result);
        }
        printf("%.3f\n", (double)(clock()-start)*1e5/CLOCKS_PER_SEC);
        JS_FreeValue(ctx,dst);
        JS_FreeValue(ctx,fn);
        JS_FreeValue(ctx,src);
    }
    refuse=1;
    JSValue ok=evaluate(ctx,"(()=>{const a=new Uint8Array(64).fill(17);"
        "try{new TextEncoder().encodeInto('x'.repeat(32),a)}"
        "catch(e){return e instanceof RangeError && a.every(b=>b===17)}})()");
    assert(JS_ToBool(ctx,ok)==1);
    JS_FreeValue(ctx,ok);
    refuse=0;
    JSValue args[] = {evaluate(ctx,"'\\u20ac'.repeat(65536)"),
                      evaluate(ctx,"new Uint8Array(196608).fill(17)")};
    JSValue fn=JS_GetPropertyStr(ctx,e,"encodeInto");
    JS_SetMemoryLimit(rt,JS_GetMallocSize(rt)+8192);
    JSValue failed=JS_Call(ctx,fn,e,2,args);
    JS_SetMemoryLimit(rt,64*1024*1024);
    assert(JS_IsException(failed));
    JS_FreeValue(ctx,JS_GetException(ctx));
    size_t off,bytes,stride;
    JSValue backing=JS_GetTypedArrayBuffer(ctx,args[1],&off,&bytes,&stride);
    uint8_t *p=JS_GetArrayBuffer(ctx,&bytes,backing);
    assert(p && bytes==196608);
    for (size_t j=0;j<bytes;++j) assert(p[j]==17);
    JS_FreeValue(ctx,backing);
    JS_FreeValue(ctx,fn);
    JS_FreeValue(ctx,args[1]);
    JS_FreeValue(ctx,args[0]);
    JS_FreeValue(ctx,e);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    return 0;
}
