/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Native-backed CryptoKey bytes must return their VM reservation after GC. */
#include "internal.h"
#include "hull/stdlib_feature.h"
#include "hull/shared/async_backend.h"
#include "hull/shared/req_life.h"
#include "hull/vfs.h"
#include <stdio.h>
#include <string.h>

static int evaluate(JSContext *ctx, const char *source)
{
    JSValue result = JS_Eval(ctx, source, strlen(source), "<subtle-lifetime>",
                             JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(result)) {
        JS_FreeValue(ctx, result);
        return 0;
    }
    JSValue error = JS_GetException(ctx);
    const char *message = JS_ToCString(ctx, error);
    fprintf(stderr, "%s\n", message ? message : "evaluation failed");
    if (message) JS_FreeCString(ctx, message);
    JS_FreeValue(ctx, error);
    return 1;
}

static int drain(JSRuntime *rt)
{
    int jobs = 0;
    while (JS_IsJobPending(rt) && jobs++ < 128) {
        JSContext *ctx = NULL;
        if (JS_ExecutePendingJob(rt, &ctx) < 0) {
            if (ctx) {
                JSValue error = JS_GetException(ctx);
                JS_FreeValue(ctx, error);
            }
            return -1;
        }
    }
    return JS_IsJobPending(rt) ? -1 : 0;
}

extern JSValue hl_js_web_crypto_submit(JSContext *, JSValueConst,
                                       int, JSValueConst *);

/* A worker may already own the op when the network suspension refuses.
 * That failure must discard its unarmed continuation without committing
 * a hangup or restoring authority after the worker finishes. */
static int suspension_refusal(HlJS *js)
{
    const HlAsyncBackend *be = hl_async_backend();
    HlAsyncBackendCtx *loop = NULL;
    HlAsyncBackendPool *pool = NULL;
    if (be->init(&loop, NULL) != 0) return 1;
    if (be->pool_create(&pool, loop, 1, 4) != 0) {
        be->free(loop);
        return 1;
    }
    js->base.async_ctx = loop;
    js->base.thread_pool = pool;
    int conn = 0;
    HlReqLife *life = hl_req_life_new();
    if (!life) { be->pool_free(pool); be->free(loop); return 1; }
    hl_req_life_bind(life, &conn);
    js->active_conn = (void *)&conn;
    js->active_life = life;
    JSValue args[7] = {JS_NewInt32(js->ctx, 1),
                       JS_NewArrayBufferCopy(js->ctx, (const uint8_t *)"x", 1),
                       JS_UNDEFINED, JS_UNDEFINED, JS_UNDEFINED,
                       JS_NewInt32(js->ctx, 0), JS_NewInt32(js->ctx, 0)};
    JSValue result = hl_js_web_crypto_submit(js->ctx, JS_UNDEFINED, 7, args);
    for (int i = 0; i < 7; i++) JS_FreeValue(js->ctx, args[i]);
    int failed = !JS_IsException(result) || js->web_crypto_inflight != 1 ||
                 !life->live ||
                 life->terminal != HL_REQ_ACTIVE || life->attached != 0 ||
                 life->owner != HL_OWNER_FREE || js->last_async_cont != NULL;
    JS_FreeValue(js->ctx, result);
    if (JS_HasException(js->ctx))
        JS_FreeValue(js->ctx, JS_GetException(js->ctx));
    js->active_conn = NULL;
    js->active_life = NULL;
    for (int i = 0; i < 1000 && js->web_crypto_inflight; i++) be->tick(loop, 1);
    if (js->web_crypto_inflight || js->wasm_buf_bytes || js->async_result_bytes)
        failed = 1;
    be->pool_free(pool);
    js->base.thread_pool = NULL;
    js->base.async_ctx = NULL;
    be->free(loop);
    hl_req_life_end(life);
    if (failed) fprintf(stderr, "unarmed crypto suspension changed request life or leaked a reservation\n");
    return failed;
}

int main(void)
{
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
    js.web_crypto_allowed = 1;
    hl_js_run_tag_new(&js);
    int failed = evaluate(js.ctx,
        "globalThis.keys = []; globalThis.bad = false;"
        "for (let i=0; i<16; i++)"
        " crypto.subtle.importKey('raw', new Uint8Array(65536),"
        " {name:'HMAC', hash:'SHA-256'}, false, ['sign'])"
        " .then(k => keys.push(k), () => { bad = true; });");
    if (!failed) failed = drain(js.rt) != 0;
    if (!failed && (js.web_crypto_key_bytes != 1024 * 1024 ||
                    evaluate(js.ctx, "if (bad || keys.length !== 16)"
                            " throw Error('key import failed');")))
        failed = 1;
    if (!failed) failed = evaluate(js.ctx,
        "globalThis.refused = false;"
        "crypto.subtle.importKey('raw', new Uint8Array([1]),"
        " {name:'HMAC', hash:'SHA-256'}, false, ['sign'])"
        " .then(() => { bad = true; }, e => { refused = e instanceof RangeError; });");
    if (!failed) failed = drain(js.rt) != 0;
    if (!failed) failed = evaluate(js.ctx,
        "if (!refused || bad) throw Error('retained key budget not enforced');"
        "keys = [];");
    if (!failed) {
        JS_RunGC(js.rt);
        JS_RunGC(js.rt);
        if (js.web_crypto_key_bytes != 0) {
            fprintf(stderr, "retained key bytes after GC: %zu\n",
                    js.web_crypto_key_bytes);
            failed = 1;
        }
    }
    if (!failed) failed = evaluate(js.ctx,
        "crypto.subtle.importKey('raw', new Uint8Array(65536),"
        " {name:'HMAC', hash:'SHA-256'}, false, ['sign'])"
        " .then(k => keys.push(k), () => { bad = true; });");
    if (!failed) failed = drain(js.rt) != 0;
    if (!failed && (js.web_crypto_key_bytes != 65536 ||
                    evaluate(js.ctx, "if (bad || keys.length !== 1)"
                            " throw Error('key budget did not recover');")))
        failed = 1;
    /* A retained standard CryptoKey must not carry a previous request's
     * native crypto authority into a later, denied request. */
    js.web_crypto_allowed = 0;
    if (!failed) failed = evaluate(js.ctx,
        "globalThis.denied = 0;"
        "crypto.subtle.sign('HMAC', keys[0], new Uint8Array([1]))"
        " .then(() => { bad = true; }, e => { if (e instanceof TypeError) denied++; });"
        "crypto.subtle.exportKey('raw', keys[0])"
        " .then(() => { bad = true; }, e => { if (e instanceof TypeError) denied++; });");
    if (!failed) failed = drain(js.rt) != 0;
    if (!failed) failed = evaluate(js.ctx,
        "if (bad || denied !== 2) throw Error('retained key restored authority');");
    js.web_crypto_allowed = 1;
    /* A VM heap OOM during native-backed key import must leave the existing
     * key reservation intact and allow a later small import to succeed. */
    if (!failed) failed = evaluate(js.ctx,
        "globalThis.oomBytes = new Uint8Array(65536);");
    if (!failed) {
        JSMemoryUsage usage;
        JS_ComputeMemoryUsage(js.rt, &usage);
        JS_SetMemoryLimit(js.rt, (size_t)usage.malloc_size + 32768);
        failed = evaluate(js.ctx,
            "globalThis.oomFailed = false;"
            "crypto.subtle.importKey('raw', oomBytes,"
            " {name:'HMAC', hash:'SHA-256'}, false, ['sign'])"
            " .then(() => { bad = true; },"
            " e => { oomFailed = /out of memory/i.test(String(e)); });");
        JS_SetMemoryLimit(js.rt, (size_t)usage.malloc_limit);
    }
    if (!failed) failed = drain(js.rt) != 0;
    if (!failed && (js.web_crypto_key_bytes != 65536 ||
                    evaluate(js.ctx, "if (!oomFailed || bad)"
                            " throw Error('key OOM was not cleaned up');")))
        failed = 1;
    if (!failed) failed = evaluate(js.ctx,
        "crypto.subtle.importKey('raw', new Uint8Array([1]),"
        " {name:'HMAC', hash:'SHA-256'}, false, ['sign'])"
        " .then(k => keys.push(k), () => { bad = true; });");
    if (!failed) failed = drain(js.rt) != 0;
    if (!failed && (js.web_crypto_key_bytes != 65537 ||
                    evaluate(js.ctx, "if (bad || keys.length !== 2)"
                            " throw Error('key OOM did not recover');")))
        failed = 1;
    /* Force the native secret allocation to fail after the JS snapshot.
     * The next import must succeed, proving the one-shot fault was reached. */
    if (!failed) {
        js.web_crypto_secret_fault_observed_for_test = 0;
        js.web_crypto_secret_fault_stage_for_test = 1;
        failed = evaluate(js.ctx,
            "globalThis.nativeOomFailed = false;"
            "crypto.subtle.importKey('raw', new Uint8Array([2]),"
            " {name:'HMAC', hash:'SHA-256'}, false, ['sign'])"
            " .then(() => { bad = true; },"
            " e => { nativeOomFailed = /out of memory/i.test(String(e)); });");
    }
    if (!failed) failed = drain(js.rt) != 0;
    if (!failed && (js.web_crypto_secret_fault_observed_for_test != 1 ||
                    js.web_crypto_key_bytes != 65537 ||
                    evaluate(js.ctx, "if (!nativeOomFailed || bad)"
                            " throw Error('native key OOM was not cleaned up');")))
        failed = 1;
    if (!failed) failed = evaluate(js.ctx,
        "crypto.subtle.importKey('raw', new Uint8Array([3]),"
        " {name:'HMAC', hash:'SHA-256'}, false, ['sign'])"
        " .then(k => keys.push(k), () => { bad = true; });");
    if (!failed) failed = drain(js.rt) != 0;
    if (!failed && (js.web_crypto_key_bytes != 65538 ||
                    evaluate(js.ctx, "if (bad || keys.length !== 3)"
                            " throw Error('native key OOM did not recover');")))
        failed = 1;
    /* A failure after copying native secret bytes must zero and release that
     * buffer and undo its key reservation before Promise rejection. */
    if (!failed) {
        js.web_crypto_secret_fault_observed_for_test = 0;
        js.web_crypto_secret_fault_stage_for_test = 2;
        failed = evaluate(js.ctx,
            "globalThis.wrapOomFailed = false;"
            "crypto.subtle.importKey('raw', new Uint8Array([4]),"
            " {name:'HMAC', hash:'SHA-256'}, false, ['sign'])"
            " .then(() => { bad = true; },"
            " e => { wrapOomFailed = /out of memory/i.test(String(e)); });");
    }
    if (!failed) failed = drain(js.rt) != 0;
    if (!failed && (js.web_crypto_secret_fault_observed_for_test != 2 ||
                    js.web_crypto_key_bytes != 65538 ||
                    evaluate(js.ctx, "if (!wrapOomFailed || bad)"
                            " throw Error('wrapped key OOM was not cleaned up');")))
        failed = 1;
    if (!failed) failed = evaluate(js.ctx,
        "crypto.subtle.importKey('raw', new Uint8Array([5]),"
        " {name:'HMAC', hash:'SHA-256'}, false, ['sign'])"
        " .then(k => keys.push(k), () => { bad = true; });");
    if (!failed) failed = drain(js.rt) != 0;
    if (!failed && (js.web_crypto_key_bytes != 65539 ||
                    evaluate(js.ctx, "if (bad || keys.length !== 4)"
                            " throw Error('wrapped key OOM did not recover');")))
        failed = 1;
    js.web_crypto_secret_fault_stage_for_test = 0;
    if (!failed) failed = suspension_refusal(&js);
    hl_js_free(&js);
    hl_platform_vfs_dispose(owned);
    return failed;
}
