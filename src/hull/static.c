/*
 * static.c - Static file serving middleware for Hull
 *
 * Serves files from the /static/ prefix. Build mode uses embedded entries
 * via kl_http_response_body_borrow (zero-copy pointer to the binary's data
 * segment); dev mode reads from the filesystem into a heap buffer and
 * uses kl_http_response_body_copy. The previous dev-mode implementation used
 * kl_http_response_file() which dispatched to sendfile(2) - on macOS that's
 * classified as network-outbound by Seatbelt and broke under the
 * default-deny profile for any app without a manifest.hosts allowlist.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/static.h"
#include "hull/cap/fs_resolve.h"
#include "hull/vfs.h"

#include <keel/http_request.h>
#include <keel/http_response.h>

#include "hull/shared/res_headers.h"  /* hl_res_header_remove */
#include "log.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Upper bound on a dev-mode static file we will buffer into memory.
 * Production builds embed static assets in the binary, so this cap
 * only governs `hull dev` and is well above any realistic CSS/JS/
 * image asset. Files larger than this return 0 so the route lookup
 * continues (route handlers can still stream big files explicitly). */
#define HL_STATIC_DEV_MAX_BYTES (16 * 1024 * 1024)

/* ── MIME type lookup ─────────────────────────────────────────────── */

typedef struct {
    const char *ext;
    size_t      ext_len;
    const char *mime;
} MimeEntry;

static const MimeEntry mime_table[] = {
    { ".html",  5, "text/html; charset=utf-8" },
    { ".css",   4, "text/css" },
    { ".js",    3, "application/javascript" },
    { ".json",  5, "application/json" },
    { ".txt",   4, "text/plain; charset=utf-8" },
    { ".xml",   4, "application/xml" },
    { ".svg",   4, "image/svg+xml" },
    { ".png",   4, "image/png" },
    { ".jpg",   4, "image/jpeg" },
    { ".jpeg",  5, "image/jpeg" },
    { ".gif",   4, "image/gif" },
    { ".webp",  5, "image/webp" },
    { ".ico",   4, "image/x-icon" },
    { ".woff",  5, "font/woff" },
    { ".woff2", 6, "font/woff2" },
    { ".ttf",   4, "font/ttf" },
    { ".pdf",   4, "application/pdf" },
    { ".mp4",   4, "video/mp4" },
    { ".webm",  5, "video/webm" },
    { ".map",   4, "application/json" },
    { NULL, 0, NULL },
};

const char *hl_static_mime_type(const char *path, size_t path_len)
{
    /* Find last '.' in path */
    const char *dot = NULL;
    for (size_t i = path_len; i > 0; i--) {
        if (path[i - 1] == '.') {
            dot = path + i - 1;
            break;
        }
        if (path[i - 1] == '/')
            break;
    }
    if (!dot)
        return "application/octet-stream";

    size_t ext_len = path_len - (size_t)(dot - path);

    for (const MimeEntry *m = mime_table; m->ext; m++) {
        if (m->ext_len == ext_len &&
            strncasecmp(dot, m->ext, ext_len) == 0)
            return m->mime;
    }
    return "application/octet-stream";
}

/* ── Path safety ──────────────────────────────────────────────────── */

static int path_is_safe(const char *rel, size_t len)
{
    /* Reject null bytes */
    if (memchr(rel, '\0', len) != NULL)
        return 0;

    /* A backslash is a separator on Windows (a cosmo APE, which has no kernel
     * sandbox there), so "..\..\data.db" climbed out of static/ past the
     * '/'-only checks below; ':' would name a drive ("C:x") or an NTFS stream
     * ("f.css::$DATA"). Neither belongs in a static asset name on any host. */
    if (memchr(rel, '\\', len) != NULL || memchr(rel, ':', len) != NULL)
        return 0;

    /* Reject ".." anywhere in path */
    for (size_t i = 0; i + 1 < len; i++) {
        if (rel[i] == '.' && rel[i + 1] == '.') {
            /* Must be bounded by / or at start/end */
            int left  = (i == 0 || rel[i - 1] == '/');
            int right = (i + 2 >= len || rel[i + 2] == '/');
            if (left && right)
                return 0;
        }
    }

    /* Reject leading / (absolute path escape) */
    if (len > 0 && rel[0] == '/')
        return 0;

    return 1;
}

/* ── ETag helpers ─────────────────────────────────────────────────── */

/* FNV-1a 64 of an embedded entry, computed once per entry (the data is
 * static for the process; serving runs on the event-loop thread). */
static uint64_t embedded_hash(const unsigned char *data, size_t len)
{
    static struct { const void *p; uint64_t h; } cache[512];
    size_t slot = ((uintptr_t)data >> 4) % (sizeof cache / sizeof cache[0]);
    for (int probe = 0; probe < 8; probe++) {
        size_t k = (slot + (size_t)probe) % (sizeof cache / sizeof cache[0]);
        if (cache[k].p == data) return cache[k].h;
        if (!cache[k].p) { slot = k; break; }
    }
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) { h ^= data[i]; h *= 1099511628211ULL; }
    cache[slot].p = data;
    cache[slot].h = h;
    return h;
}

/* The length alone: a same-length change after a redeploy was served as a
 * stale 304. Length and content hash now. */
static int format_etag_embedded(char *buf, size_t cap,
                                const unsigned char *data, size_t content_len)
{
    return snprintf(buf, cap, "W/\"%zx-%llx\"", content_len,
                    (unsigned long long)embedded_hash(data, content_len));
}

/* Headers every static response carries: no sniffing a text/plain or
 * image into HTML, and an SVG (which runs script when opened directly)
 * sandboxed. */
static int static_safety_headers(KlHttpResponse *res, const char *mime)
{
    if (kl_http_response_header(res, "X-Content-Type-Options", "nosniff") != 0)
        return -1;
    if (mime && strncmp(mime, "image/svg+xml", 13) == 0 &&
        kl_http_response_header(res, "Content-Security-Policy",
                                "default-src 'none'; style-src 'unsafe-inline'; sandbox") != 0)
        return -1;
    return 0;
}

/* A static answer's head: 200, its Content-Type and the safety headers. A
 * header Keel refuses (KL_HTTP_RESPONSE_MAX_HEADERS: an earlier middleware
 * filled the response) answers 500 instead: an SVG without its sandbox, or
 * a file the browser may sniff, is not served. -1 then; the 500 is set. */
static int static_head(KlHttpResponse *res, const char *mime)
{
    kl_http_response_status(res, 200);
    if (kl_http_response_header(res, "Content-Type", mime) != 0 ||
        static_safety_headers(res, mime) != 0) {
        log_warn("[hull] static: the response cannot take its safety headers "
                 "(at most %d header fields); answered 500",
                 (int)KL_HTTP_RESPONSE_MAX_HEADERS);
        /* The file's Content-Type is an application line, which Keel keeps
         * over the error's own text/plain: drop it first. */
        hl_res_header_remove(res, "Content-Type");
        (void)kl_http_response_error(res, 500, "Internal Server Error");
        return -1;
    }
    return 0;
}

static int format_etag_file(char *buf, size_t cap, time_t mtime, off_t size)
{
    return snprintf(buf, cap, "W/\"%lx-%llx\"",
                    (unsigned long)mtime, (unsigned long long)size);
}

static int etag_matches(const KlHttpRequest *req, const char *etag, size_t etag_len)
{
    size_t inm_len = 0;
    const char *inm = kl_http_request_header_len(req, "If-None-Match", &inm_len);
    if (!inm || inm_len != etag_len)
        return 0;
    return memcmp(inm, etag, etag_len) == 0;
}

/* ── Middleware entry point ────────────────────────────────────────── */

int hl_static_middleware(KlHttpRequest *req, KlHttpResponse *res, void *user_data)
{
    const HlStaticCtx *ctx = (const HlStaticCtx *)user_data;

    /* Accept GET or HEAD. Keel's pattern matcher routes HEAD to
     * GET-registered middleware (per RFC 7230 §4.3.2); Keel itself
     * drops the response body on HEAD so we can respond identically
     * to a GET without special-casing here. */
    const char *m = req->method;
    size_t      mlen = req->method_len;
    int is_get  = mlen == 3 && memcmp(m, "GET",  3) == 0;
    int is_head = mlen == 4 && memcmp(m, "HEAD", 4) == 0;
    if (!is_get && !is_head)
        return 0;

    /* Must start with /static/ (8 chars minimum + at least 1 char filename) */
    const char *path = req->path;
    size_t      plen = req->path_len;
    if (plen < 9 || memcmp(path, "/static/", 8) != 0)
        return 0;

    const char *rel = path + 8;
    size_t rel_len = plen - 8;

    /* Reject unsafe paths */
    if (!path_is_safe(rel, rel_len))
        return 0;

    const char *mime = hl_static_mime_type(rel, rel_len);

    /* Build the full VFS entry name: "static/" + rel */
    char full_name[4096];
    if (7 + rel_len >= sizeof(full_name))
        return 0;
    memcpy(full_name, "static/", 7);
    memcpy(full_name + 7, rel, rel_len);
    full_name[7 + rel_len] = '\0';

    /* ── Try embedded entries (build mode) ────────────────────────── */
    const HlEntry *e = hl_vfs_find(ctx->vfs, full_name);
    if (e) {
        /* ETag check */
        char etag[64];
        int elen = format_etag_embedded(etag, sizeof(etag), e->data, e->len);
        if (elen > 0 && etag_matches(req, etag, (size_t)elen)) {
            kl_http_response_status(res, 304);
            kl_http_response_header(res, "ETag", etag);
            kl_http_response_body_borrow(res, NULL, 0);
            return 1;
        }

        if (static_head(res, mime) != 0) return 1;
        kl_http_response_header(res, "Cache-Control", "public, max-age=86400");
        if (elen > 0)
            kl_http_response_header(res, "ETag", etag);
        kl_http_response_body_borrow(res, (const char *)e->data, e->len);
        return 1;
    }

    /* ── Try stdlib platform VFS (stdlib-shipped widget assets) ──────
     * Same lookup key as the app VFS; the registry stores stdlib
     * assets under `static/hull/<module>/<file>` so the path matches
     * directly. App-shipped assets at the same path won above because
     * the app VFS was consulted first (override semantics). */
    if (ctx->stdlib_vfs) {
        const HlEntry *se = hl_vfs_find(ctx->stdlib_vfs, full_name);
        if (se) {
            char etag[64];
            int elen = format_etag_embedded(etag, sizeof(etag), se->data, se->len);
            if (elen > 0 && etag_matches(req, etag, (size_t)elen)) {
                kl_http_response_status(res, 304);
                kl_http_response_header(res, "ETag", etag);
                kl_http_response_body_borrow(res, NULL, 0);
                return 1;
            }

            if (static_head(res, mime) != 0) return 1;
            /* Stdlib assets are version-pinned by the hull binary's
             * identity; aggressive caching is safe. */
            kl_http_response_header(res, "Cache-Control", "public, max-age=86400");
            if (elen > 0)
                kl_http_response_header(res, "ETag", etag);
            kl_http_response_body_borrow(res, (const char *)se->data, se->len);
            return 1;
        }
    }

    /* ── Try filesystem (dev mode) ────────────────────────────────── */
    /* Development only: a built binary (its app files embedded) serves what it
     * was built with, not whatever lies under <cwd>/static when it runs. */
    if (hl_vfs_embedded(ctx->vfs))
        return 0;

    /* A pipeline generation entry shadows the file (shared/generation.h):
     * its checked bytes are served, the file unread. */
    const HlEntry *ov = hl_vfs_overlay_find(full_name);
    if (ov) {
        char etag[64];
        int elen = format_etag_embedded(etag, sizeof(etag), ov->data, ov->len);
        if (elen > 0 && etag_matches(req, etag, (size_t)elen)) {
            kl_http_response_status(res, 304);
            kl_http_response_header(res, "ETag", etag);
            kl_http_response_body_borrow(res, NULL, 0);
            return 1;
        }
        if (static_head(res, mime) != 0) return 1;
        kl_http_response_header(res, "Cache-Control", "no-cache");
        if (elen > 0)
            kl_http_response_header(res, "ETag", etag);
        kl_http_response_body_borrow(res, (const char *)ov->data, ov->len);
        return 1;
    }
    {
        if (!ctx->vfs || !ctx->vfs->root_dir)
            return 0;

        /* Resolved beneath static/, descriptor-relative: static/ itself must
         * be a real directory (not a symlink), and below it a symlink is
         * followed only within static/ (one escaping it is re-rooted there).
         * O_NOFOLLOW on the leaf alone let an intermediate link
         * (static/x -> ..) serve data.db and .env. The leaf is opened
         * non-blocking and must be a regular file (a FIFO named like an
         * asset hung the event loop). */
        const char *ferr = NULL;
        int root_fd = hl_fs_open_base(ctx->vfs->root_dir, &ferr);
        if (root_fd < 0)
            return 0;
        int sdir = hl_fs_open_at_ex(root_fd, "static", HL_FS_OPEN_DIR,
                                    HL_FS_SYMLINK_REFUSE, 0, &ferr);
        close(root_fd);
        if (sdir < 0)
            return 0;
        int fd = hl_fs_open_at(sdir, full_name + 7, HL_FS_OPEN_READ, 0, &ferr);
        close(sdir);
        if (fd < 0)
            return 0;

        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            close(fd);
            return 0;
        }

        char etag[64];
        int elen = format_etag_file(etag, sizeof(etag), st.st_mtime, st.st_size);

        /* Read the file into a heap buffer and hand it to Keel via
         * kl_http_response_body_copy(). The previous implementation passed
         * the fd to kl_http_response_file() which dispatched to sendfile(2).
         * On macOS, sendfile() to an already-accepted inbound socket
         * is classified by Seatbelt as network-outbound - so an app
         * with no manifest.hosts (which leaves network-outbound off by
         * design) silently failed: headers went out via write() but
         * the body never appeared on the wire. read() + copy avoids
         * the sendfile classification entirely. Production builds use
         * the embedded VFS via kl_http_response_body_borrow() above, so
         * this cost is dev-mode only. */
        if (st.st_size <= 0 || st.st_size > HL_STATIC_DEV_MAX_BYTES) {
            close(fd);
            return 0;
        }
        char *buf = malloc((size_t)st.st_size);
        if (!buf) {
            close(fd);
            return 0;
        }
        ssize_t got = 0;
        while (got < st.st_size) {
            ssize_t r = read(fd, buf + got, (size_t)(st.st_size - got));
            if (r < 0) { free(buf); close(fd); return 0; }
            if (r == 0) break;
            got += r;
        }
        close(fd);
        if (got != st.st_size) { free(buf); return 0; }

        /* --verify-sig: only a signed static file, as signed. */
        if (hl_vfs_disk_gate_check(full_name, buf, (size_t)got) != 0) {
            free(buf);
            return 0;
        }

        /* ETag check - after the gate: a 304 for a file the signature does
         * not cover told the client its cached copy was still good (audit
         * 15). */
        if (elen > 0 && etag_matches(req, etag, (size_t)elen)) {
            free(buf);
            kl_http_response_status(res, 304);
            kl_http_response_header(res, "ETag", etag);
            kl_http_response_body_borrow(res, NULL, 0);
            return 1;
        }

        if (static_head(res, mime) != 0) { free(buf); return 1; }
        kl_http_response_header(res, "Cache-Control", "no-cache");
        if (elen > 0)
            kl_http_response_header(res, "ETag", etag);
        kl_http_response_body_copy(res, buf, (size_t)st.st_size);
        free(buf);  /* Keel made its own copy */
        return 1;
    }

    return 0;
}
