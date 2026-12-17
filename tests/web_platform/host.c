/* Single-use test VM for reviewed, hash-pinned classic scripts only.
 * No application, OS sandbox, network loop or module imports needed.
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#include "internal.h"
#include "hull/stdlib_feature.h"
#include "hull/vfs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    JSValue pending[128];
    size_t count;
    int overflow;
} Rejections;

static void track(JSContext *ctx, JSValueConst promise, JSValueConst reason,
                  JS_BOOL handled, void *opaque)
{
    (void)reason;
    Rejections *r = opaque;
    if (!handled) {
        if (r->count == sizeof(r->pending) / sizeof(r->pending[0])) r->overflow = 1;
        else r->pending[r->count++] = JS_DupValue(ctx, promise);
        return;
    }
    for (size_t i = 0; i < r->count; i++) {
        if (JS_VALUE_GET_PTR(r->pending[i]) == JS_VALUE_GET_PTR(promise)) {
            JS_FreeValue(ctx, r->pending[i]);
            r->pending[i] = r->pending[--r->count];
            break;
        }
    }
}

static int evaluate(JSContext *ctx, const char *src, const char *name, int print_result)
{
    JSValue v = JS_Eval(ctx, src, strlen(src), name, JS_EVAL_TYPE_GLOBAL);
    int failed = JS_IsException(v);
    if (failed) v = JS_GetException(ctx);
    if (failed || print_result) {
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            fprintf(failed ? stderr : stdout, "%s\n", s);
            JS_FreeCString(ctx, s);
        } else failed = 1;
    }
    JS_FreeValue(ctx, v);
    return failed;
}

static int script(JSContext *ctx, const char *path)
{
    const size_t limit = 1024 * 1024;
    FILE *f = fopen(path, "rb");
    if (!f) return 1;
    char *buf = malloc(limit + 1);
    size_t n = buf ? fread(buf, 1, limit + 1, f) : 0;
    int failed = !n || n > limit || ferror(f) || memchr(buf, 0, n);
    fclose(f);
    if (!failed) {
        buf[n] = 0;
        failed = evaluate(ctx, buf, path, 0);
    }
    free(buf);
    return failed;
}

/* A/B with identical registration and settlement sites, no transport or WPT. */
static int signal_probe(HlJS *js, int abandon)
{
    hl_js_run_tag_new(js);
    uint64_t first = js->entry_tag;
    if (evaluate(js->ctx, "var hit=0,resolve, p=new Promise(r=>resolve=r);"
                 "p.then(()=>hit++);", "register", 0)) return 1;
    if (abandon) hl_js_run_tag_abandon(js, first);
    hl_js_run_tag_new(js);
    if (evaluate(js->ctx, "resolve('client_gone')", "settle", 0)) return 1;
    JSValue global = JS_GetGlobalObject(js->ctx);
    JSValue promise = JS_GetPropertyStr(js->ctx, global, "p");
    int settled = JS_PromiseState(js->ctx, promise) == JS_PROMISE_FULFILLED;
    JS_FreeValue(js->ctx, promise);
    JS_FreeValue(js->ctx, global);
    if (!settled) return 1;
    uint64_t tag = 0;
    if (!JS_GetPendingJobTag(js->rt, &tag) || tag != first ||
        first == js->entry_tag || hl_js_run_tag_failed(js, tag) != abandon) return 1;
    int count = hl_js_run_jobs(js);
    if (count != 1 - abandon || JS_IsJobPending(js->rt)) return 1;
    return evaluate(js->ctx,
        "JSON.stringify({hit,settled:true})", "observe", 1);
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    HlJS js = {0};
    HlJSConfig cfg = HL_JS_CONFIG_DEFAULT;
    HlVfs vfs = {0};
    void *owned = NULL;
    hl_platform_vfs_init(&vfs, &owned);
    js.base.platform_vfs = &vfs;
    if (hl_js_init(&js, &cfg)) {
        hl_platform_vfs_dispose(owned);
        return 2;
    }
    Rejections r = {0};
    JS_SetHostPromiseRejectionTracker(js.rt, track, &r);
    int rc = 0;
    if (!strcmp(argv[1], "--abandon") || !strcmp(argv[1], "--live")) {
        rc = signal_probe(&js, !strcmp(argv[1], "--abandon"));
    } else {
        hl_js_run_tag_new(&js);
        rc = evaluate(js.ctx, "globalThis.self=globalThis", "shell", 0);
        for (int i = 1; !rc && i < argc; i++)
            if (script(js.ctx, argv[i])) rc = 3;
        hl_js_run_jobs(&js);
        if (evaluate(js.ctx, "JSON.stringify(__webResult)", "results", 1) && !rc)
            rc = 2;
        if (js.budget_tripped || JS_IsJobPending(js.rt)) rc = 2;
    }
    JS_SetHostPromiseRejectionTracker(js.rt, NULL, NULL);
    if (r.count) {
        fprintf(stderr, "Unhandled promises: %zu\n", r.count);
        rc = 4;
    }
    if (r.overflow) rc = 2;
    while (r.count) JS_FreeValue(js.ctx, r.pending[--r.count]);
    hl_js_free(&js);
    hl_platform_vfs_dispose(owned);
    return rc;
}
