/* SPDX-License-Identifier: AGPL-3.0-or-later
 * One VM, retained application target, multiple request runs. */
#include "internal.h"
#include "hull/stdlib_feature.h"
#include "hull/vfs.h"
#include <stdio.h>
#include <string.h>

static int evaluate(JSContext *ctx, const char *source)
{
    JSValue result = JS_Eval(ctx, source, strlen(source), "<event-lifetime>", JS_EVAL_TYPE_GLOBAL);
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
    HlJS js = {0};
    HlJSConfig cfg = HL_JS_CONFIG_DEFAULT;
    HlVfs vfs = {0};
    void *owned = NULL;
    hl_platform_vfs_init(&vfs, &owned);
    js.base.platform_vfs = &vfs;
    if (hl_js_init(&js, &cfg)) return 2;
    HlJsEventOwner *initial = js.event_owners;
    hl_js_run_tag_new(&js);
    int failed = evaluate(js.ctx,
        "const target = new EventTarget(); let calls = 0;"
        "function listener() { calls++; }"
        "target.addEventListener('test', listener);"
        "target.addEventListener('again', listener);");
    hl_js_run_tag_abandon(&js, JS_GetJobTag(js.rt));
    /* Cross the failed-tag sweep threshold with no pending application jobs. */
    for (int i = 0; i < 256; i++) {
        hl_js_run_tag_new(&js);
        hl_js_run_tag_abandon(&js, JS_GetJobTag(js.rt));
    }
    JS_RunGC(js.rt);
    hl_js_run_tag_new(&js);
    if (!failed) failed = evaluate(js.ctx,
        "target.dispatchEvent(new Event('test'));"
        "if (calls) throw Error('abandoned listener revived after sweep');"
        "target.addEventListener('again', listener, {once:true});"
        "target.dispatchEvent(new Event('again'));"
        "target.dispatchEvent(new Event('again'));"
        "if (calls !== 1) throw Error('stale registration shadowed new listener');");
    if (!failed) failed = evaluate(js.ctx,
        "for (let i = 0; i < 512; i++) {"
        "  const tmp = new EventTarget();"
        "  tmp.addEventListener('x', () => tmp);"
        "  target.addEventListener('remove', listener);"
        "  target.removeEventListener('remove', listener);"
        "}");
    JS_RunGC(js.rt);
    if (js.event_owners != initial) {
        int count = 0;
        for (HlJsEventOwner *o = js.event_owners; o; o = o->next) count++;
        fprintf(stderr, "%d owners\n",count);
        fprintf(stderr, "listener owner survived release and GC\n");
        failed = 1;
    }
    hl_js_free(&js);
    hl_platform_vfs_dispose(owned);
    return failed;
}
