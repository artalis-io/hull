/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Long-lived source must not retain discarded derived signals. */
#include "internal.h"
#include "hull/stdlib_feature.h"
#include "hull/vfs.h"
#include <stdio.h>
#include <string.h>

static int evaluate(JSContext *ctx, const char *source)
{
    JSValue result = JS_Eval(ctx, source, strlen(source), "<abort-ownership>",
                             JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(result)) {
        JS_FreeValue(ctx, result);
        return 0;
    }
    JSValue error = JS_GetException(ctx);
    const char *message = JS_ToCString(ctx, error);
    fprintf(stderr, "%s\n", message ? message : "evaluation failed");
    JS_FreeCString(ctx, message);
    JS_FreeValue(ctx, error);
    return 1;
}

int main(void)
{
    fprintf(stderr, "abort_signal_audit50.discarded_children_collect\n");
    HlJS js = {0};
    HlJSConfig cfg = HL_JS_CONFIG_DEFAULT;
    HlVfs vfs = {0};
    void *owned = NULL;
    hl_platform_vfs_init(&vfs, &owned);
    js.base.platform_vfs = &vfs;
    if (hl_js_init(&js, &cfg)) return 2;
    hl_js_run_tag_new(&js);
    int failed = evaluate(js.ctx,
        "if ('WeakRef' in globalThis || 'FinalizationRegistry' in globalThis)"
        "  throw Error('abort_signal_audit50.discarded_children_collect: private GC intrinsics escaped');"
        "globalThis.root = new AbortController();"
        "globalThis.live = AbortSignal.any([root.signal]);"
        "globalThis.otherRoot = new AbortController();"
        "globalThis.nested = AbortSignal.any([live]);"
        "globalThis.multi = AbortSignal.any([root.signal, otherRoot.signal]);"
        "globalThis.delivered = 0; globalThis.nestedReady = false;"
        "live.addEventListener('abort', () => {"
        "  delivered++; nestedReady = nested.aborted; });"
        "nested.addEventListener('abort', () => { delivered++; });"
        "multi.addEventListener('abort', () => { delivered++; });"
        "for (let i = 0; i < 20000; i++) AbortSignal.any([root.signal]);");
    JSMemoryUsage held = {0}, released = {0};
    if (!failed) {
        JS_RunGC(js.rt);
        JS_ComputeMemoryUsage(js.rt, &held);
        failed = evaluate(js.ctx,
            "root.abort('stop');"
            "otherRoot.abort('later');"
            "if (!live.aborted || live.reason !== 'stop' ||"
            "    !nested.aborted || nested.reason !== 'stop' ||"
            "    !multi.aborted || multi.reason !== 'stop' ||"
            "    !nestedReady || delivered !== 3)"
            "  throw Error('abort_signal_audit50.discarded_children_collect: live dependents did not abort exactly once');");
        JS_RunGC(js.rt);
        JS_ComputeMemoryUsage(js.rt, &released);
        long long delta = (long long)held.memory_used_size -
                          (long long)released.memory_used_size;
        fprintf(stderr, "retained-before-abort=%lld bytes\n", delta);
        if (delta > 3 * 1024 * 1024) {
            fprintf(stderr, "abort_signal_audit50.discarded_children_collect: discarded dependents remained strongly owned\n");
            failed = 1;
        }
    }
    hl_js_free(&js);
    hl_platform_vfs_dispose(owned);
    return failed;
}
