/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Supply the asynchronous Keel client boundary only to cap/http_stream.c. */
#include "internal.h"
#include "hull/cap/http.h"
#include "hull/manifest.h"
#include "hull/module_registry.h"
#include "hull/module_resolver.h"
#include "hull/shared/async_backend.h"
#include "hull/stdlib_feature.h"
#include "hull/vfs.h"
#include <keel/http_client.h>
#include <keel/http_server.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

struct KlHttpClient {
    KlHttpClientStreamCfg stream;
    KlHttpClientDoneFn done;
    void *user;
    uint64_t timer;
    size_t size, offset;
    int stall, sent;
    char data[];
};

static const HlAsyncBackend *backend;
static HlAsyncBackendCtx *loop;
static int before_headers;
static int starts, live, cancels, pauses, resumes;

static void deliver(void *arg)
{
    KlHttpClient *c = arg;
    c->timer = 0;
    if (!c->sent) {
        KlHttpClientHeader headers[] = {{"X-Test", "fixture"}, {"Set-Cookie", "a=b"}};
        c->sent = 1;
        if (c->stream.on_headers(201, headers, 2, c->stream.user_data)) abort();
    }
    if (c->stall) return;
    while (c->offset < c->size) {
        size_t n = c->size - c->offset;
        if (n > 8192) n = 8192;
        int rc = c->stream.on_body(c->data + c->offset, n, c->stream.user_data);
        c->offset += n;
        if (rc == KL_HTTP_CLIENT_BODY_PAUSE) {
            pauses++;
            return;
        }
        if (rc != KL_HTTP_CLIENT_BODY_CONTINUE) abort();
    }
    c->done(c, c->user);
}

KlHttpClient *kl_http_client_start_s(KlEventCtx *ev, KlAllocator *alloc,
    const KlHttpClientConfig *cfg, const char *method, const char *url,
    const KlHttpClientHeader *headers, int count, const char *body, size_t len,
    const KlHttpClientStreamCfg *stream, KlHttpClientDoneFn done, void *user)
{
    (void)ev;
    (void)alloc;
    (void)cfg;
    starts++;
    if (strncmp(url, "http://example.test/", 20) || strchr(url, '#')) abort();
    if (strstr(url, "/form")) {
        int found = 0;
        for (int i = 0; i < count; i++)
            if (!strcasecmp(headers[i].name, "content-type") &&
                strstr(headers[i].value, "multipart/form-data; boundary=")) found++;
        if (found != 1) abort();
    }
    if (len && strcmp(method, "POST")) abort();
    KlHttpClient *c = calloc(1, sizeof(*c) + len);
    if (!c) abort();
    live++;
    c->stream = *stream;
    c->done = done;
    c->user = user;
    c->stall = strstr(url, "/stall") != NULL;
    c->size = len;
    if (len) memcpy(c->data, body, len);
    c->timer = backend->timer_add(loop, strstr(url, "/late") ? 50 : 1, deliver, c);
    if (!c->timer) abort();
    return c;
}

int kl_http_client_resume(KlHttpClient *c)
{
    resumes++;
    if (c->timer) abort();
    c->timer = backend->timer_add(loop, 1, deliver, c);
    return c->timer ? 0 : -1;
}

void kl_http_client_cancel(KlHttpClient *c)
{
    if (!c->sent) before_headers++;
    cancels++;
    if (c->timer) backend->timer_cancel(loop, c->timer);
    c->timer = 0;
}

void kl_http_client_free(KlHttpClient *c)
{
    if (c->timer) abort();
    live--;
    free(c);
}

int kl_http_client_error(const KlHttpClient *c) { (void)c; return 0; }
KlError kl_http_client_last_error(const KlHttpClient *c) { (void)c; abort(); }
const KlHttpClientResponse *kl_http_client_response(const KlHttpClient *c)
{
    (void)c;
    abort();
}

int main(int argc, char **argv)
{
    int limit = 0;
    if (argc == 2 && !strcmp(argv[1], "heap")) limit = 8;
    else if (argc == 2 && !strcmp(argv[1], "slots")) limit = 64;
    else if (argc != 1) return 2;
    static HlManifest manifest;
    static KlHttpServer server;
    manifest.modules[0].name = "hull/http-client";
    manifest.modules[0].api_major = 1;
    manifest.modules_count = manifest.modules_declared = 1;
    manifest.hosts[manifest.hosts_count++] = "example.test";
    HlResolvedModuleSet set = {0};
    char err[256] = {0};
    if (hl_module_resolver_resolve_caps(&manifest, &set, hl_module_build_caps(),
                                         err, sizeof err)) {
        fprintf(stderr, "%s\n", err);
        return 2;
    }
    const char *hosts[] = {"example.test"};
    HlHttpConfig http = {.allowed_hosts = hosts, .count = 1};
    const char *path = limit ? "tests/web_platform/fetch_limits.js"
                             : "tests/web_platform/fetch_native.js";
    FILE *f = fopen(path, "rb");
    char src[16384];
    if (!f) return 2;
    size_t n = fread(src, 1, sizeof src, f);
    if (!n || n == sizeof src || ferror(f)) return 2;
    fclose(f);
    src[n] = 0;

    HlJS js = {0};
    HlJSConfig cfg = HL_JS_CONFIG_DEFAULT;
    if (limit) cfg.max_heap_bytes = (size_t)limit * 1024 * 1024;
    HlVfs vfs = {0};
    void *owned = NULL;
    backend = hl_async_backend();
    if (backend->init(&loop, NULL)) return 2;
    hl_platform_vfs_init(&vfs, &owned);
    js.base.platform_vfs = &vfs;
    js.base.async_ctx = loop;
    if (hl_js_init(&js, &cfg)) return 2;
    js.base.module_set = &set;
    js.base.http_cfg = &http;
    js.server = &server;
    hl_js_run_tag_new(&js);
    JSValue feature_global = JS_GetGlobalObject(js.ctx);
#ifdef HL_ENABLE_FETCH_FORM_DATA
    JS_SetPropertyStr(js.ctx, feature_global, "formDataReaderExpected", JS_TRUE);
#else
    JS_SetPropertyStr(js.ctx, feature_global, "formDataReaderExpected", JS_FALSE);
#endif
    JS_FreeValue(js.ctx, feature_global);
    if (limit) {
        JSValue global = JS_GetGlobalObject(js.ctx);
        JS_SetPropertyStr(js.ctx, global, "limit", JS_NewInt32(js.ctx, limit));
        JS_FreeValue(js.ctx, global);
    }
    JSValue p = JS_Eval(js.ctx, src, n, path, JS_EVAL_TYPE_GLOBAL);
    hl_js_run_jobs(&js);
    for (int i = 0; i < 300 && !JS_IsException(p) &&
         (JS_PromiseState(js.ctx, p) == JS_PROMISE_PENDING || (!limit && live)); i++) {
        backend->tick(loop, 10);
        hl_js_run_jobs(&js);
    }
    int failed = JS_IsException(p) || JS_PromiseState(js.ctx, p) != JS_PROMISE_FULFILLED;
    if (failed) {
        JSValue e = JS_IsException(p) ? JS_GetException(js.ctx) : JS_PromiseResult(js.ctx, p);
        const char *s = JS_ToCString(js.ctx, e);
        fprintf(stderr, "Fetch failed or timed out (%s)\n", s ? s : "?");
        JS_FreeCString(js.ctx, s);
        JS_FreeValue(js.ctx, e);
    }
    printf("starts=%d live=%d inflight=%d cancels=%d pauses=%d resumes=%d\n",
           starts, live, js.base.http_inflight, cancels, pauses, resumes);
    if (limit) {
        failed |= starts != 2 * limit + 4 + (limit == 64) || live != 3 ||
                  js.base.http_inflight != 3 || cancels != 2 * limit + 1 ||
                  js.wasm_buf_bytes != 3u * 1024 * 1024 || !js.base.async_live;
    } else {
        failed |= before_headers != 1 || starts != 7 || live || js.base.http_inflight || cancels != 4 ||
                  !pauses || pauses != resumes;
    }
    hl_js_vtable.stop_async(&js.base);
    printf("stopped live=%d inflight=%d held=%zu cancels=%d\n",
           live, js.base.http_inflight, js.wasm_buf_bytes, cancels);
    failed |= live || js.base.http_inflight || js.wasm_buf_bytes ||
              js.base.async_live != NULL || (limit && cancels != 2 * limit + 4);
    JS_FreeValue(js.ctx, p);
    hl_js_free(&js);
    backend->free(loop);
    hl_platform_vfs_dispose(owned);
    return failed;
}
