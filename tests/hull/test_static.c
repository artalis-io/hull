/*
 * test_static.c - Tests for static file serving middleware
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "utest.h"
#include "hull/static.h"
#include "hull/vfs.h"

#include <keel/allocator.h>
#include <keel/http_request.h>
#include <keel/http_response.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test_tmpdir.h"

/* ── MIME type detection ──────────────────────────────────────────── */

UTEST(static_serve, mime_html)
{
    const char *m = hl_static_mime_type("index.html", 10);
    ASSERT_STREQ("text/html; charset=utf-8", m);
}

UTEST(static_serve, mime_css)
{
    const char *m = hl_static_mime_type("style.css", 9);
    ASSERT_STREQ("text/css", m);
}

UTEST(static_serve, mime_js)
{
    const char *m = hl_static_mime_type("app.js", 6);
    ASSERT_STREQ("application/javascript", m);
}

UTEST(static_serve, mime_json)
{
    const char *m = hl_static_mime_type("data.json", 9);
    ASSERT_STREQ("application/json", m);
}

UTEST(static_serve, mime_png)
{
    const char *m = hl_static_mime_type("logo.png", 8);
    ASSERT_STREQ("image/png", m);
}

UTEST(static_serve, mime_jpg)
{
    const char *m = hl_static_mime_type("photo.jpg", 9);
    ASSERT_STREQ("image/jpeg", m);
}

UTEST(static_serve, mime_svg)
{
    const char *m = hl_static_mime_type("icon.svg", 8);
    ASSERT_STREQ("image/svg+xml", m);
}

UTEST(static_serve, mime_woff2)
{
    const char *m = hl_static_mime_type("font.woff2", 10);
    ASSERT_STREQ("font/woff2", m);
}

UTEST(static_serve, mime_unknown)
{
    const char *m = hl_static_mime_type("file.xyz", 8);
    ASSERT_STREQ("application/octet-stream", m);
}

UTEST(static_serve, mime_no_extension)
{
    const char *m = hl_static_mime_type("Makefile", 8);
    ASSERT_STREQ("application/octet-stream", m);
}

UTEST(static_serve, mime_nested_path)
{
    const char *m = hl_static_mime_type("js/vendor/app.min.js", 20);
    ASSERT_STREQ("application/javascript", m);
}

UTEST(static_serve, mime_case_insensitive)
{
    const char *m = hl_static_mime_type("STYLE.CSS", 9);
    ASSERT_STREQ("text/css", m);
}

/* ── Path traversal rejection ─────────────────────────────────────── */

static KlHttpRequest make_request(const char *method, const char *path)
{
    KlHttpRequest req;
    memset(&req, 0, sizeof(req));
    req.method = method;
    req.method_len = strlen(method);
    req.path = path;
    req.path_len = strlen(path);
    return req;
}

UTEST(static_serve, path_traversal_dotdot)
{
    /* Path with .. should not match any file */
    static const HlEntry entries[] = {
        { "static/secret.txt", (const unsigned char *)"secret", 6 },
        { NULL, NULL, 0 },
    };
    HlVfs vfs;
    hl_vfs_init(&vfs, entries, NULL);
    HlStaticCtx ctx = { .vfs = &vfs };

    KlHttpRequest req = make_request("GET", "/static/../etc/passwd");
    KlHttpResponse res;
    memset(&res, 0, sizeof(res));

    int rc = hl_static_middleware(&req, &res, &ctx);
    ASSERT_EQ(0, rc);
}

/* '\' is a separator on Windows and ':' names a drive or an NTFS stream, so
 * neither may appear in a static path - refused before any lookup, even one
 * that would match (the VFS here holds such names on purpose). */
UTEST(static_serve, path_with_backslash_or_colon_refused)
{
    static const HlEntry entries[] = {
        { "static/a\\b.txt", (const unsigned char *)"x", 1 },
        { "static/f.css:s", (const unsigned char *)"x", 1 },
        { NULL, NULL, 0 },
    };
    HlVfs vfs;
    hl_vfs_init(&vfs, entries, NULL);
    HlStaticCtx ctx = { .vfs = &vfs };
    KlHttpResponse res;

    KlHttpRequest req = make_request("GET", "/static/a\\b.txt");
    memset(&res, 0, sizeof(res));
    EXPECT_EQ(0, hl_static_middleware(&req, &res, &ctx));

    req = make_request("GET", "/static/f.css:s");
    memset(&res, 0, sizeof(res));
    EXPECT_EQ(0, hl_static_middleware(&req, &res, &ctx));
}

UTEST(static_serve, path_traversal_middle)
{
    /* Path with /../ in the middle should be rejected */
    static const HlEntry entries[] = {
        { "static/secret.txt", (const unsigned char *)"secret", 6 },
        { NULL, NULL, 0 },
    };
    HlVfs vfs;
    hl_vfs_init(&vfs, entries, NULL);
    HlStaticCtx ctx = { .vfs = &vfs };

    KlHttpRequest req = make_request("GET", "/static/sub/../secret.txt");
    KlHttpResponse res;
    memset(&res, 0, sizeof(res));

    int rc = hl_static_middleware(&req, &res, &ctx);
    ASSERT_EQ(0, rc);
}

/* ── Embedded lookup ──────────────────────────────────────────────── */

UTEST(static_serve, embedded_found)
{
    static const unsigned char css_data[] = "body { color: red; }";
    static const HlEntry entries[] = {
        { "static/style.css", css_data, sizeof(css_data) - 1 },
        { NULL, NULL, 0 },
    };

    HlVfs vfs;
    hl_vfs_init(&vfs, entries, NULL);

    KlAllocator alloc = kl_allocator_default();
    HlStaticCtx ctx = { .vfs = &vfs };

    KlHttpRequest req = make_request("GET", "/static/style.css");
    KlHttpResponse res;
    memset(&res, 0, sizeof(res));
    kl_http_response_init(&res, &alloc);

    int rc = hl_static_middleware(&req, &res, &ctx);
    ASSERT_EQ(1, rc);
    ASSERT_EQ(200, res.status);
    ASSERT_EQ((int)KL_HTTP_BODY_BUFFER, (int)res.body_mode);
    ASSERT_EQ(sizeof(css_data) - 1, res.body_len);
    ASSERT_EQ(0, memcmp(res.body, "body { color: red; }", res.body_len));

    kl_http_response_free(&res);
}

/* Does @p res's header block contain @p needle? */
static int static_hdr_has(const KlHttpResponse *res, const char *needle)
{
    size_t n = strlen(needle);
    if (!res->hdr_buf || res->hdr_len < n) return 0;
    for (size_t i = 0; i + n <= res->hdr_len; i++)
        if (memcmp(res->hdr_buf + i, needle, n) == 0) return 1;
    return 0;
}

/* Keel 4.0 refuses a response's 65th header field
 * (KL_HTTP_RESPONSE_MAX_HEADERS). The static middleware runs after the
 * app's middleware, and ignored the refusal: an SVG went out without its
 * sandbox CSP (and any file without nosniff). It answers 500 now. */
UTEST(static_serve, safety_headers_that_do_not_fit_answer_500)
{
    static const unsigned char svg[] = "<svg/>";
    static const HlEntry entries[] = {
        { "static/icon.svg", svg, sizeof(svg) - 1 },
        { NULL, NULL, 0 },
    };
    HlVfs vfs;
    hl_vfs_init(&vfs, entries, NULL);
    KlAllocator alloc = kl_allocator_default();
    HlStaticCtx ctx = { .vfs = &vfs };

    /* 61: Content-Type, nosniff and the CSP just fit. 62: the CSP does not,
     * 63: nosniff does not, 64: the Content-Type does not. */
    for (int fill = KL_HTTP_RESPONSE_MAX_HEADERS - 3; fill <= KL_HTTP_RESPONSE_MAX_HEADERS; fill++) {
        KlHttpRequest req = make_request("GET", "/static/icon.svg");
        KlHttpResponse res;
        memset(&res, 0, sizeof(res));
        kl_http_response_init(&res, &alloc);
        for (int i = 0; i < fill; i++) {
            char name[16];
            snprintf(name, sizeof name, "X-H%d", i);
            ASSERT_EQ(0, kl_http_response_header(&res, name, "v"));
        }
        ASSERT_EQ(1, hl_static_middleware(&req, &res, &ctx));
        int svg_type = static_hdr_has(&res, "Content-Type: image/svg+xml");
        if (fill == KL_HTTP_RESPONSE_MAX_HEADERS - 3) {
            EXPECT_EQ(200, res.status);
            EXPECT_TRUE(svg_type);
            EXPECT_TRUE(static_hdr_has(&res, "sandbox"));
        } else {
            EXPECT_EQ(500, res.status);
            EXPECT_NE((size_t)sizeof(svg) - 1, res.body_len);
            /* Never labelled as the file: the 500 is text/plain. */
            EXPECT_FALSE(svg_type);
            EXPECT_TRUE(static_hdr_has(&res, "text/plain"));
        }
        kl_http_response_free(&res);
    }
}

UTEST(static_serve, embedded_not_found)
{
    static const unsigned char css_data[] = "body {}";
    static const HlEntry entries[] = {
        { "static/style.css", css_data, sizeof(css_data) - 1 },
        { NULL, NULL, 0 },
    };

    HlVfs vfs;
    hl_vfs_init(&vfs, entries, NULL);

    KlAllocator alloc = kl_allocator_default();
    HlStaticCtx ctx = { .vfs = &vfs };

    KlHttpRequest req = make_request("GET", "/static/missing.css");
    KlHttpResponse res;
    memset(&res, 0, sizeof(res));
    kl_http_response_init(&res, &alloc);

    int rc = hl_static_middleware(&req, &res, &ctx);
    ASSERT_EQ(0, rc);

    kl_http_response_free(&res);
}

UTEST(static_serve, non_static_path)
{
    static const HlEntry empty[] = { { NULL, NULL, 0 } };
    HlVfs vfs;
    hl_vfs_init(&vfs, empty, NULL);
    HlStaticCtx ctx = { .vfs = &vfs };

    KlHttpRequest req = make_request("GET", "/api/users");
    KlHttpResponse res;
    memset(&res, 0, sizeof(res));

    int rc = hl_static_middleware(&req, &res, &ctx);
    ASSERT_EQ(0, rc);
}

UTEST(static_serve, post_method_skipped)
{
    static const unsigned char data[] = "x";
    static const HlEntry entries[] = {
        { "static/style.css", data, 1 },
        { NULL, NULL, 0 },
    };
    HlVfs vfs;
    hl_vfs_init(&vfs, entries, NULL);
    HlStaticCtx ctx = { .vfs = &vfs };

    KlHttpRequest req = make_request("POST", "/static/style.css");
    KlHttpResponse res;
    memset(&res, 0, sizeof(res));

    int rc = hl_static_middleware(&req, &res, &ctx);
    ASSERT_EQ(0, rc);
}

UTEST(static_serve, head_serves_same_as_get)
{
    /* Regression: pre-fix, the middleware strict-checked req->method
     * for literal "GET" and returned 0 for HEAD. But Keel's pattern
     * matcher routes HEAD to GET-registered middleware (RFC 7230
     * §4.3.2), so HEAD requests reached our middleware and got
     * silently dropped to 404. The fix accepts both GET and HEAD;
     * Keel itself strips the body on the HEAD path so headers are
     * the same. */
    static const unsigned char css[] = ".x{}";
    static const HlEntry entries[] = {
        { "static/style.css", css, sizeof(css) - 1 },
        { NULL, NULL, 0 },
    };
    HlVfs vfs;
    hl_vfs_init(&vfs, entries, NULL);

    KlAllocator alloc = kl_allocator_default();
    HlStaticCtx ctx = { .vfs = &vfs };

    KlHttpRequest req = make_request("HEAD", "/static/style.css");
    KlHttpResponse res;
    memset(&res, 0, sizeof(res));
    kl_http_response_init(&res, &alloc);

    int rc = hl_static_middleware(&req, &res, &ctx);
    ASSERT_EQ(1, rc);
    ASSERT_EQ(200, res.status);

    kl_http_response_free(&res);
}

/* ── Platform VFS fallback (stdlib-shipped widget assets) ─────────── */

UTEST(static_serve, stdlib_fallback_hit)
{
    /* App VFS empty; stdlib VFS holds a widget's CSS. The middleware
     * should serve from stdlib when the app has nothing at that path. */
    static const HlEntry app_entries[] = { { NULL, NULL, 0 } };
    static const unsigned char css[] = ".toast { display: none; }";
    static const HlEntry stdlib_entries[] = {
        { "static/hull/htmx/toast/toast.css", css, sizeof(css) - 1 },
        { NULL, NULL, 0 },
    };
    HlVfs app_vfs, stdlib_vfs;
    hl_vfs_init(&app_vfs, app_entries, NULL);
    hl_vfs_init(&stdlib_vfs, stdlib_entries, NULL);

    KlAllocator alloc = kl_allocator_default();
    HlStaticCtx ctx = { .vfs = &app_vfs, .stdlib_vfs = &stdlib_vfs };

    KlHttpRequest req = make_request("GET", "/static/hull/htmx/toast/toast.css");
    KlHttpResponse res;
    memset(&res, 0, sizeof(res));
    kl_http_response_init(&res, &alloc);

    int rc = hl_static_middleware(&req, &res, &ctx);
    ASSERT_EQ(1, rc);
    ASSERT_EQ(200, res.status);
    ASSERT_EQ(sizeof(css) - 1, res.body_len);
    ASSERT_EQ(0, memcmp(res.body, css, res.body_len));

    kl_http_response_free(&res);
}

UTEST(static_serve, app_shadows_stdlib)
{
    /* Both VFS have the same path. App wins (override semantics). */
    static const unsigned char app_css[] = ".app-version{}";
    static const unsigned char stdlib_css[] = ".stdlib-version{}";
    static const HlEntry app_entries[] = {
        { "static/hull/htmx/toast/toast.css", app_css, sizeof(app_css) - 1 },
        { NULL, NULL, 0 },
    };
    static const HlEntry stdlib_entries[] = {
        { "static/hull/htmx/toast/toast.css", stdlib_css, sizeof(stdlib_css) - 1 },
        { NULL, NULL, 0 },
    };
    HlVfs app_vfs, stdlib_vfs;
    hl_vfs_init(&app_vfs, app_entries, NULL);
    hl_vfs_init(&stdlib_vfs, stdlib_entries, NULL);

    KlAllocator alloc = kl_allocator_default();
    HlStaticCtx ctx = { .vfs = &app_vfs, .stdlib_vfs = &stdlib_vfs };

    KlHttpRequest req = make_request("GET", "/static/hull/htmx/toast/toast.css");
    KlHttpResponse res;
    memset(&res, 0, sizeof(res));
    kl_http_response_init(&res, &alloc);

    int rc = hl_static_middleware(&req, &res, &ctx);
    ASSERT_EQ(1, rc);
    ASSERT_EQ(200, res.status);
    ASSERT_EQ(sizeof(app_css) - 1, res.body_len);
    ASSERT_EQ(0, memcmp(res.body, app_css, res.body_len));

    kl_http_response_free(&res);
}

UTEST(static_serve, stdlib_miss_returns_zero)
{
    /* Neither VFS has the requested path: pass through (return 0)
     * so the route lookup continues. */
    static const unsigned char css[] = ".x{}";
    static const HlEntry app_entries[] = { { NULL, NULL, 0 } };
    static const HlEntry stdlib_entries[] = {
        { "static/hull/htmx/toast/toast.css", css, sizeof(css) - 1 },
        { NULL, NULL, 0 },
    };
    HlVfs app_vfs, stdlib_vfs;
    hl_vfs_init(&app_vfs, app_entries, NULL);
    hl_vfs_init(&stdlib_vfs, stdlib_entries, NULL);

    HlStaticCtx ctx = { .vfs = &app_vfs, .stdlib_vfs = &stdlib_vfs };

    KlHttpRequest req = make_request("GET", "/static/hull/htmx/missing.css");
    KlHttpResponse res;
    memset(&res, 0, sizeof(res));

    int rc = hl_static_middleware(&req, &res, &ctx);
    ASSERT_EQ(0, rc);
}

UTEST(static_serve, stdlib_vfs_null_is_safe)
{
    /* HlStaticCtx with NULL stdlib_vfs must not crash; it should
     * behave exactly like the legacy single-VFS context. */
    static const unsigned char css[] = ".app{}";
    static const HlEntry entries[] = {
        { "static/style.css", css, sizeof(css) - 1 },
        { NULL, NULL, 0 },
    };
    HlVfs vfs;
    hl_vfs_init(&vfs, entries, NULL);

    KlAllocator alloc = kl_allocator_default();
    HlStaticCtx ctx = { .vfs = &vfs, .stdlib_vfs = NULL };

    KlHttpRequest req = make_request("GET", "/static/style.css");
    KlHttpResponse res;
    memset(&res, 0, sizeof(res));
    kl_http_response_init(&res, &alloc);

    int rc = hl_static_middleware(&req, &res, &ctx);
    ASSERT_EQ(1, rc);
    ASSERT_EQ(200, res.status);
    ASSERT_EQ(sizeof(css) - 1, res.body_len);

    kl_http_response_free(&res);
}

/* ── --verify-sig disk gate vs the dev ETag (audit 15) ───────────── */

/* A stand-in digest: the gate only compares what it computes with what was
 * armed, so a constant digest makes "signed" / "not signed" a choice of the
 * armed value. */
static int const_digest(const void *data, size_t len, uint8_t out[32])
{
    (void)data; (void)len;
    memset(out, 0x11, 32);
    return 0;
}

static int static_304_under_gate(uint8_t signed_byte, int *status)
{
    char dir[HL_TEST_PATH_MAX], sdir[HL_TEST_PATH_MAX + 16];
    char file[HL_TEST_PATH_MAX + 32], etag[64];
    if (!hl_test_mkdtemp(dir, sizeof dir, "hull_static_gate")) return -2;
    snprintf(sdir, sizeof sdir, "%s/static", dir);
    snprintf(file, sizeof file, "%s/static/a.css", dir);
    if (mkdir(sdir, 0755) != 0) return -2;
    FILE *f = fopen(file, "wb");
    if (!f) return -2;
    fputs("body{}", f);
    fclose(f);
    struct stat st;
    if (stat(file, &st) != 0) return -2;
    snprintf(etag, sizeof etag, "W/\"%lx-%llx\"",
             (unsigned long)st.st_mtime, (unsigned long long)st.st_size);

    static const char *const names[] = { "static/a.css" };
    uint8_t digests[1][32];
    memset(digests[0], signed_byte, 32);
    hl_vfs_disk_gate_arm(names, (const uint8_t (*)[32])digests, 1, const_digest);

    static const HlEntry none[] = { { NULL, NULL, 0 } };
    HlVfs vfs;
    hl_vfs_init(&vfs, none, dir);
    KlAllocator alloc = kl_allocator_default();
    HlStaticCtx ctx = { .vfs = &vfs };
    KlHttpRequest req = make_request("GET", "/static/a.css");
    req.headers[0].name = "If-None-Match";
    req.headers[0].name_len = strlen("If-None-Match");
    req.headers[0].value = etag;
    req.headers[0].value_len = strlen(etag);
    req.num_headers = 1;
    KlHttpResponse res;
    memset(&res, 0, sizeof(res));
    kl_http_response_init(&res, &alloc);

    int rc = hl_static_middleware(&req, &res, &ctx);
    *status = res.status;
    kl_http_response_free(&res);
    hl_vfs_disk_gate_reset();
    remove(file);
    rmdir(sdir);
    rmdir(dir);
    return rc;
}

UTEST(static_serve, dev_etag_304_only_after_the_disk_gate)
{
    int status = 0;
    /* Not signed with these bytes: refused, never a 304 that would keep
     * the client's copy alive. */
    int rc = static_304_under_gate(0x22, &status);
    if (rc == -2) { UTEST_SKIP("cannot create a temp app dir"); }
    EXPECT_EQ(0, rc);
    /* Signed: the conditional request is answered 304 as before. */
    rc = static_304_under_gate(0x11, &status);
    EXPECT_EQ(1, rc);
    EXPECT_EQ(304, status);
}

UTEST_MAIN()
