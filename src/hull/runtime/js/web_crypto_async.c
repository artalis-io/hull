/* Web Crypto's bounded worker operations. All JS values stay on the VM
 * thread; pool workers see only copied bytes and native crypto primitives. */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HL_ENABLE_WEB_SUBTLE_CRYPTO

#include "internal.h"
#include "db_wait.h"
#include "hull/cap/crypto.h"
#include "hull/shared/async.h"
#include "hull/shared/async_backend.h"
#include "hull/shared/offheap.h"
#include "hull/net_backend.h"
#include "hull/utils/secure_zero.h"
#include "hull/shared/work_charge.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define WEB_CRYPTO_MAX_DATA ((size_t)4 * 1024 * 1024)
#define WEB_CRYPTO_MAX_SMALL ((size_t)65536)
#define WEB_CRYPTO_MAX_INFLIGHT 2

enum {
    WEB_SHA256 = 1, WEB_SHA512, WEB_HMAC, WEB_VERIFY,
    WEB_SEAL, WEB_OPEN, WEB_PBKDF2, WEB_HKDF
};

typedef struct {
    HlAsyncTeardown track;
    HlAsyncCtx *ctx;
    HlJS *js;  /* event-loop callbacks only; never dereferenced by a worker */
    atomic_int cancelled;
    int kind, error, verify;
    int iterations;
    uint8_t *input[4];
    size_t len[4];
    uint8_t *output;
    size_t out_len;
    HlOffheapHold input_hold;
    HlOffheapShared result_hold;
} WebCryptoOp;

static void web_crypto_op_free(void *driver)
{
    WebCryptoOp *op = driver;
    if (!op) return;
    hl_async_teardown_unlink(&op->track);
    for (int i = 0; i < 4; i++) {
        if (op->input[i]) {
            hl_secure_zero(op->input[i], op->len[i] ? op->len[i] : 1);
            free(op->input[i]);
        }
    }
    if (op->output) {
        hl_secure_zero(op->output, op->out_len ? op->out_len : 1);
        free(op->output);
    }
    hl_offheap_drop(&op->input_hold);
    hl_offheap_shared_drop(&op->result_hold);
    free(op);
}

/* Cancellation drops the JS continuation once. The worker's buffers, ctx,
 * slot and budget holds stay alive until done_fn / cancel_fn terminates. */
static void web_crypto_cancel_cont(WebCryptoOp *op)
{
    atomic_store(&op->cancelled, 1);
    HlAsyncCtx *ctx = op->ctx;
    if (ctx && ctx->cont) {
        /* cancel() commits request abandonment and can run this op's
         * owner-linked teardown again. Transfer ownership before calling
         * back so that reentrant teardown sees no continuation to free. */
        HlAsyncCont *cont = ctx->cont;
        ctx->cont = NULL;
        cont->cancel(cont);
        cont->destroy(cont);
    }
}

static void web_crypto_net_cancel(KlAsyncOp *ignored, void *ud)
{
    (void)ignored;
    HlAsyncCtx *ctx = ud;
    web_crypto_cancel_cont((WebCryptoOp *)ctx->driver);
}

static void web_crypto_teardown(HlAsyncTeardown *track, HlAsyncBackendCtx *loop)
{
    (void)loop;
    WebCryptoOp *op = (WebCryptoOp *)((char *)track - offsetof(WebCryptoOp, track));
    HlAsyncCtx *ctx = op->ctx;
    if (ctx && !ctx->detached && ctx->cont)
        hl_net_op_cancel(ctx->net_ctx, (HlSuspendOp *)&ctx->op);
    web_crypto_cancel_cont(op);
}

/* All of these functions run only on a pool worker. Native primitives do not
 * receive a JS pointer, an HlJS, an allocator or an HTTP request. */
static int web_crypto_pbkdf2(WebCryptoOp *op)
{
    static const uint8_t empty = 0;
    const uint8_t *key = op->len[1] ? op->input[1] : &empty;
    size_t key_len = op->len[1], salt_len = op->len[0];
    uint8_t normalized[32] = {0};
    uint8_t *message = malloc(salt_len + 4);
    if (!message) return -1;
    if (key_len > 64) {
        if (hl_cap_crypto_sha256(key, key_len, normalized) != 0) {
            free(message);
            return -1;
        }
        key = normalized;
        key_len = 32;
    }
    if (salt_len) memcpy(message, op->input[0], salt_len);
    int rc = 0;
    size_t blocks = (op->out_len + 31) / 32;
    for (size_t block = 0; block < blocks && rc == 0; block++) {
        if (atomic_load(&op->cancelled)) { rc = -1; break; }
        uint32_t number = (uint32_t)block + 1;
        message[salt_len] = (uint8_t)(number >> 24);
        message[salt_len + 1] = (uint8_t)(number >> 16);
        message[salt_len + 2] = (uint8_t)(number >> 8);
        message[salt_len + 3] = (uint8_t)number;
        uint8_t u[32] = {0}, t[32] = {0};
        rc = hl_cap_crypto_hmac_sha256(key, key_len, message, salt_len + 4, u);
        if (rc == 0) {
            memcpy(t, u, 32);
            for (int i = 1; i < op->iterations && rc == 0; i++) {
                if ((i & 1023) == 0 && atomic_load(&op->cancelled)) { rc = -1; break; }
                rc = hl_cap_crypto_hmac_sha256(key, key_len, u, 32, u);
                if (rc == 0)
                    for (int j = 0; j < 32; j++) t[j] ^= u[j];
            }
            size_t remaining = op->out_len - block * 32;
            if (rc == 0) memcpy(op->output + block * 32, t,
                                remaining < 32 ? remaining : 32);
        }
        hl_secure_zero(u, sizeof u);
        hl_secure_zero(t, sizeof t);
    }
    hl_secure_zero(normalized, sizeof normalized);
    hl_secure_zero(message, salt_len + 4);
    free(message);
    return rc;
}

static int web_crypto_hkdf(WebCryptoOp *op)
{
    uint8_t zero_salt[32] = {0}, prk[32] = {0}, prev[32] = {0};
    const uint8_t *salt = op->len[0] ? op->input[0] : zero_salt;
    size_t salt_len = op->len[0] ? op->len[0] : 32;
    static const uint8_t empty = 0;
    const uint8_t *ikm = op->len[1] ? op->input[1] : &empty;
    int rc = hl_cap_crypto_hmac_sha256(salt, salt_len, ikm,
                                       op->len[1], prk);
    size_t info_len = op->len[2];
    uint8_t *message = malloc(32 + info_len + 1);
    if (!message) rc = -1;
    for (size_t offset = 0, block = 1; rc == 0 && offset < op->out_len; block++) {
        if (atomic_load(&op->cancelled)) { rc = -1; break; }
        size_t prev_len = block == 1 ? 0 : 32;
        if (prev_len) memcpy(message, prev, 32);
        if (info_len) memcpy(message + prev_len, op->input[2], info_len);
        message[prev_len + info_len] = (uint8_t)block;
        rc = hl_cap_crypto_hmac_sha256(prk, 32, message,
                                        prev_len + info_len + 1, prev);
        size_t take = op->out_len - offset;
        if (take > 32) take = 32;
        if (rc == 0) memcpy(op->output + offset, prev, take);
        offset += take;
    }
    if (message) {
        hl_secure_zero(message, 32 + info_len + 1);
        free(message);
    }
    hl_secure_zero(prev, sizeof prev);
    hl_secure_zero(prk, sizeof prk);
    hl_secure_zero(zero_salt, sizeof zero_salt);
    return rc;
}

static void web_crypto_work(void *ud)
{
    WebCryptoOp *op = ud;
    if (atomic_load(&op->cancelled)) return;
    int rc = -1;
    static const uint8_t empty = 0;
    const uint8_t *data = op->len[0] ? op->input[0] : &empty;
    const uint8_t *key = op->len[1] ? op->input[1] : &empty;
    switch (op->kind) {
    case WEB_SHA256: rc = hl_cap_crypto_sha256(data, op->len[0], op->output); break;
    case WEB_SHA512: rc = hl_cap_crypto_sha512(data, op->len[0], op->output); break;
    case WEB_HMAC: rc = hl_cap_crypto_hmac_sha256(key, op->len[1], data,
                                                  op->len[0], op->output); break;
    case WEB_VERIFY:
        op->verify = op->len[2] == 32 &&
            hl_cap_crypto_hmac_sha256_verify(key, op->len[1], data,
                                              op->len[0], op->input[2]) == 0;
        rc = 0;
        break;
    case WEB_SEAL:
        rc = hl_cap_crypto_aes256gcm_seal(op->output, op->output + op->len[0],
                                          key, op->input[2], op->input[3],
                                          op->len[3], data, op->len[0]);
        break;
    case WEB_OPEN:
        rc = hl_cap_crypto_aes256gcm_open(op->output, key, op->input[2],
                                          op->input[3], op->len[3], data,
                                          op->len[0] - 16, data + op->len[0] - 16);
        break;
    case WEB_PBKDF2: rc = web_crypto_pbkdf2(op); break;
    case WEB_HKDF: rc = web_crypto_hkdf(op); break;
    }
    op->error = rc != 0;
}

static void web_crypto_done(void *ud)
{
    WebCryptoOp *op = ud;
    hl_async_teardown_unlink(&op->track);
    HlAsyncCtx *ctx = op->ctx;
    if (op->js->base.shutting_down)
        web_crypto_cancel_cont(op);
    /* The worker has terminated. Release admission before resolving the
     * Promise: its microtasks may submit another operation immediately. */
    if (ctx->inflight) {
        if (*ctx->inflight > 0) (*ctx->inflight)--;
        ctx->inflight = NULL;
    }
    if (atomic_load(&op->cancelled)) {
        web_crypto_op_free(op);
        hl_async_ctx_free(ctx);
    } else if (ctx->detached) {
        hl_async_ctx_resume_detached(ctx);
    } else {
        hl_net_op_complete(ctx->net_ctx, (HlSuspendOp *)&ctx->op);
    }
}

static void web_crypto_unrun(void *ud)
{
    WebCryptoOp *op = ud;
    hl_async_teardown_unlink(&op->track);
    hl_async_ctx_drop_unrun(op->ctx);
    web_crypto_op_free(op);
}

static JSValue web_crypto_operation_error(JSContext *ctx, const char *message)
{
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, global, "DOMException");
    JSValue args[] = {JS_NewString(ctx, message), JS_NewString(ctx, "OperationError")};
    JSValue error = JS_CallConstructor(ctx, ctor, 2, args);
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, global);
    if (JS_IsException(error)) return JS_EXCEPTION;
    return JS_Throw(ctx, error);
}

static JSValue web_crypto_push(JSContext *ctx, void *driver)
{
    WebCryptoOp *op = driver;
    if (op->error) return web_crypto_operation_error(ctx, "Cryptographic operation failed");
    if (op->kind == WEB_VERIFY) return JS_NewBool(ctx, op->verify);
    return JS_NewArrayBufferCopy(ctx, op->output, op->out_len);
}

static int web_crypto_copy_input(JSContext *ctx, HlJS *js, WebCryptoOp *op,
                                 JSValueConst value, int index, size_t limit)
{
    if (JS_IsUndefined(value)) return 0;
    size_t len = 0;
    uint8_t *bytes = JS_GetArrayBuffer(ctx, &len, value);
    if (!bytes) return -1;
    if (len > limit) {
        web_crypto_operation_error(ctx, "Input exceeds Web Crypto limit");
        return -1;
    }
    op->len[index] = len;
    if (len == 0) return 0;
    if (hl_offheap_take(&op->input_hold, &js->wasm_buf_bytes,
                        js->max_heap_bytes, len) != 0) {
        web_crypto_operation_error(ctx, "Web Crypto input budget exhausted");
        return -1;
    }
    op->input[index] = malloc(len);
    if (!op->input[index]) {
        JS_ThrowOutOfMemory(ctx);
        return -1;
    }
    memcpy(op->input[index], bytes, len);
    return 0;
}

JSValue hl_js_web_crypto_submit(JSContext *ctx, JSValueConst self,
                                 int argc, JSValueConst *argv)
{
    (void)self;
    HlJS *js = JS_GetContextOpaque(ctx);
    if (!js || !js->web_crypto_allowed)
        return JS_ThrowTypeError(ctx, "Requires hull/crypto@1");
    if (!js->base.async_ctx || !js->base.thread_pool || js->base.shutting_down)
        return JS_ThrowTypeError(ctx, "Web Crypto requires a running worker pool");
    if (hl_js_async_gate(ctx, js, "crypto.subtle") != 0 ||
        hl_js_db_refuse_wait(ctx, "crypto.subtle")) return JS_EXCEPTION;
    if (js->web_crypto_inflight >= WEB_CRYPTO_MAX_INFLIGHT)
        return web_crypto_operation_error(ctx, "Web Crypto worker capacity exhausted");
    int32_t kind = 0, param = 0, out_param = 0;
    if (argc < 7 || JS_ToInt32(ctx, &kind, argv[0]) < 0 ||
        JS_ToInt32(ctx, &param, argv[5]) < 0 ||
        JS_ToInt32(ctx, &out_param, argv[6]) < 0) return JS_EXCEPTION;
    if (kind < WEB_SHA256 || kind > WEB_HKDF)
        return JS_ThrowTypeError(ctx, "Invalid Web Crypto operation");
    WebCryptoOp *op = calloc(1, sizeof *op);
    if (!op) return JS_ThrowOutOfMemory(ctx);
    atomic_init(&op->cancelled, 0);
    op->kind = kind;
    op->js = js;
    op->iterations = param;
    size_t limits[4] = {WEB_CRYPTO_MAX_DATA, WEB_CRYPTO_MAX_SMALL,
                        WEB_CRYPTO_MAX_SMALL, WEB_CRYPTO_MAX_SMALL};
    for (int i = 0; i < 4; i++) {
        if (web_crypto_copy_input(ctx, js, op, argv[1+i], i, limits[i]) != 0)
            goto fail;
    }
    switch (kind) {
    case WEB_SHA256: op->out_len = 32; break;
    case WEB_SHA512: op->out_len = 64; break;
    case WEB_HMAC: op->out_len = 32; break;
    case WEB_VERIFY: op->out_len = 0; break;
    case WEB_SEAL:
        if (op->len[1] != 32 || op->len[2] != 12 ||
            op->len[0] > WEB_CRYPTO_MAX_DATA - 16) goto limit;
        op->out_len = op->len[0] + 16;
        break;
    case WEB_OPEN:
        if (op->len[1] != 32 || op->len[2] != 12 || op->len[0] < 16) goto limit;
        op->out_len = op->len[0] - 16;
        break;
    case WEB_PBKDF2: {
        size_t blocks = out_param > 0 ? ((size_t)out_param + 31) / 32 : 0;
        if (out_param < 1 || out_param > 8192 || param < 1 ||
            param > 1000000 || blocks > (size_t)1000000 / (size_t)param ||
            op->len[0] > WEB_CRYPTO_MAX_SMALL) goto limit;
        op->out_len = (size_t)out_param;
        break;
    }
    case WEB_HKDF:
        if (out_param < 1 || out_param > 8160) goto limit;
        op->out_len = (size_t)out_param;
        break;
    }
    uint64_t units = kind == WEB_PBKDF2
        ? (uint64_t)param * ((op->out_len + 31) / 32) * 128
        : (uint64_t)op->len[0] + op->len[1] + op->len[2] + op->len[3] +
          (uint64_t)op->out_len;
    if (hl_js_budget_charge(ctx, hl_work_js_crypto_units(units)) < 0)
        goto fail;
    hl_offheap_shared_init(&op->result_hold, &js->async_result_bytes,
                           js->max_heap_bytes);
    if (hl_offheap_shared_take(&op->result_hold, op->out_len) != 0) {
        web_crypto_operation_error(ctx, "Web Crypto result budget exhausted");
        goto fail;
    }
    op->output = malloc(op->out_len ? op->out_len : 1);
    if (!op->output) { JS_ThrowOutOfMemory(ctx); goto fail; }
    HlAsyncCtx *actx = hl_async_ctx_create(js->server, js->base.net_ctx,
                                            js->base.alloc);
    if (!actx) { JS_ThrowOutOfMemory(ctx); goto fail; }
    JSValue functions[2];
    JSValue promise = JS_NewPromiseCapability(ctx, functions);
    if (JS_IsException(promise)) { hl_async_ctx_free(actx); goto fail; }
    extern HlAsyncCont *hl_js_async_cont_create(HlJS *, JSValue, JSValue,
                                                 HlAllocator *, JSValue (*)(JSContext *, void *));
    HlAsyncCont *cont = hl_js_async_cont_create(js, functions[0], functions[1],
                                                 js->base.alloc, web_crypto_push);
    if (!cont) {
        JS_FreeValue(ctx, functions[0]);
        JS_FreeValue(ctx, functions[1]);
        JS_FreeValue(ctx, promise);
        hl_async_ctx_free(actx);
        goto fail;
    }
    actx->cont = cont;
    actx->driver = op;
    actx->free_driver = web_crypto_op_free;
    actx->op.on_cancel = web_crypto_net_cancel;
    actx->detached = hl_js_cont_suspend_conn(cont) == NULL;
    op->ctx = actx;
    op->track.stop = web_crypto_teardown;
    const HlAsyncBackend *backend = hl_async_backend();
    if (backend->pool_submit(js->base.thread_pool, web_crypto_work,
                             web_crypto_done, web_crypto_unrun, op) != 0) {
        actx->cont->destroy(actx->cont);
        hl_async_ctx_free(actx);
        JS_FreeValue(ctx, promise);
        web_crypto_operation_error(ctx, "Web Crypto worker queue full");
        goto fail;
    }
    js->web_crypto_inflight++;
    actx->inflight = &js->web_crypto_inflight;
    if (!actx->detached &&
        hl_js_op_suspend(js, (HlSuspendOp *)&actx->op) < 0) {
        /* Submission succeeded but the connection was never suspended.
         * cancel() treats a wired continuation as a disconnected request;
         * destroy() alone releases the still-unarmed promise references.
         * Keep the worker-owned op and its charges until its done callback. */
        atomic_store(&op->cancelled, 1);
        actx->cont->destroy(actx->cont);
        actx->cont = NULL;
        JS_FreeValue(ctx, promise);
        return JS_ThrowTypeError(ctx, "Cannot suspend request for Web Crypto");
    }
    hl_js_teardown_link(js, &op->track);
    return promise;
limit:
    web_crypto_operation_error(ctx, "Unsupported or excessive Web Crypto parameters");
fail:
    web_crypto_op_free(op);
    return JS_EXCEPTION;
}

#endif /* HL_ENABLE_WEB_SUBTLE_CRYPTO */
