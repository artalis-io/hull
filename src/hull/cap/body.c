/*
 * hull_cap_body.c - Body reader factory and extraction for Hull runtimes
 *
 * Wraps Keel's kl_http_body_reader_buffer with a 1 MB limit.
 * Both JS and Lua bindings use hl_cap_body_data() to extract
 * the buffered body after on_complete fires.
 *
 * Also provides hl_cap_multipart_factory - a streaming wrapper around
 * Keel's kl_http_body_reader_multipart that holds a parked-handler slot.
 * Used by routes registered with kl_http_server_route_streaming so the
 * handler can yield on NEED_DATA and be resumed by on_data callbacks.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/cap/body.h"
#include "hull/limits/core.h"
#include <keel/http_body_reader_multipart.h>
#include <keel/http_request.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The server body limit (--body-max-size), set once at server start before
 * the loop accepts a connection (hl_cap_multipart_set_body_limit). */
static size_t g_mp_body_limit = HL_BODY_MAX_SIZE;

/* A buffered route takes at most the smaller of HL_BODY_MAX_SIZE and the
 * server body limit. Keel's own limit is not enough: Hull raises it for
 * multipart routes (serve.c), and a buffered route must stay under the
 * operator's --body-max-size whatever another route needs. */
KlHttpBodyReader *hl_cap_body_factory(KlAllocator *alloc, const KlHttpRequest *req,
                                  void *user_data)
{
    (void)user_data;
    size_t cap = g_mp_body_limit < (size_t)HL_BODY_MAX_SIZE
                     ? g_mp_body_limit : (size_t)HL_BODY_MAX_SIZE;
    return kl_http_body_reader_buffer(alloc, req, (void *)cap);
}

typedef struct {
    KlHttpBodyReader base;
    KlAllocator     *alloc;
} HlRefuseReader;

static int refuse_on_data(KlHttpBodyReader *self, const char *data, size_t len)
{
    (void)self; (void)data;
    return len > 0 ? -1 : 0;
}

static void refuse_on_complete(KlHttpBodyReader *self)
{
    (void)self;
}

static void refuse_on_error(KlHttpBodyReader *self)
{
    (void)self;
}

static void refuse_destroy(KlHttpBodyReader *self)
{
    HlRefuseReader *r = (HlRefuseReader *)self;
    kl_free(r->alloc, r, sizeof(*r));
}

KlHttpBodyReader *hl_cap_body_refuse_factory(KlAllocator *alloc,
                                             const KlHttpRequest *req,
                                             void *user_data)
{
    (void)req; (void)user_data;
    HlRefuseReader *r = kl_malloc(alloc, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->base.on_data     = refuse_on_data;
    r->base.on_complete = refuse_on_complete;
    r->base.on_error    = refuse_on_error;
    r->base.destroy     = refuse_destroy;
    r->alloc            = alloc;
    return &r->base;
}

size_t hl_cap_body_data(const KlHttpBodyReader *reader, const char **out_data)
{
    if (!out_data)
        return 0;
    if (!reader) {
        *out_data = NULL;
        return 0;
    }
    const KlHttpBufReader *br = (const KlHttpBufReader *)reader;
    *out_data = br->data;
    return br->len;
}

/* ── Streaming multipart wrapper ─────────────────────────────────── */

/*
 * Wrapper struct: holds the inner Keel multipart reader plus a
 * single-shot parked-handler callback. The wrapper IS a KlHttpBodyReader
 * (so Keel can pump on_data into it); the inner reader is owned by
 * the wrapper and freed on destroy.
 */
typedef struct {
    KlHttpBodyReader        base;
    KlAllocator        *alloc;
    KlHttpBodyReader       *inner;       /* kl_http_body_reader_multipart */
    HlMultipartResumeFn on_resume;   /* parked handler - NULL = none */
    void               *resume_ctx;  /* opaque ctx for on_resume */
    int                 stream_ended;
    int                 errored;
} HlMultipartWrapper;

static void mp_fire_park(HlMultipartWrapper *w, HlMultipartResumeReason reason)
{
    /* Single-shot: clear the registration BEFORE invoking so the
     * handler can re-park from inside the resume callback. */
    HlMultipartResumeFn fn = w->on_resume;
    void *ctx = w->resume_ctx;
    if (!fn) return;
    w->on_resume = NULL;
    w->resume_ctx = NULL;
    fn(ctx, reason);
}

static int mp_wrap_on_data(KlHttpBodyReader *self, const char *data, size_t len)
{
    HlMultipartWrapper *w = (HlMultipartWrapper *)self;
    int rc = w->inner->on_data(w->inner, data, len);
    if (rc < 0) {
        w->errored = 1;
        mp_fire_park(w, HL_MP_RESUME_ERROR);
        return rc;
    }
    /* Resume the handler - it can pull whatever fresh events the new
     * bytes made available. */
    mp_fire_park(w, HL_MP_RESUME_DATA);
    return 0;
}

static void mp_wrap_on_complete(KlHttpBodyReader *self)
{
    HlMultipartWrapper *w = (HlMultipartWrapper *)self;
    w->inner->on_complete(w->inner);
    w->stream_ended = 1;
    mp_fire_park(w, HL_MP_RESUME_DONE);
}

static void mp_wrap_on_error(KlHttpBodyReader *self)
{
    HlMultipartWrapper *w = (HlMultipartWrapper *)self;
    w->inner->on_error(w->inner);
    w->errored = 1;
    mp_fire_park(w, HL_MP_RESUME_ERROR);
}

static void mp_wrap_destroy(KlHttpBodyReader *self)
{
    HlMultipartWrapper *w = (HlMultipartWrapper *)self;
    /* A park still outstanding: Keel is releasing (or resetting) the
     * connection without the body ever finishing. Fired with CANCEL so the
     * parked continuation is released - left alone it, its promise, its
     * owner and the request life leaked, and the life stayed live. */
    mp_fire_park(w, HL_MP_RESUME_CANCEL);
    if (w->inner) w->inner->destroy(w->inner);
    kl_free(w->alloc, w, sizeof(*w));
}

/* Set by the in-process test harness around its factory call (one
 * thread, the harness's own dispatch). */
static int g_mp_whole_body_feed = 0;

void hl_cap_multipart_set_body_limit(size_t limit)
{
    g_mp_body_limit = limit > 0 ? limit : HL_BODY_MAX_SIZE;
}

static size_t mp_add_sat(size_t a, size_t b)
{
    return a > SIZE_MAX - b ? SIZE_MAX : a + b;
}

static size_t g_mp_max_route_total;

void hl_cap_multipart_note_route(const KlHttpMultipartConfig *cfg)
{
    KlHttpMultipartConfig eff;
    hl_cap_multipart_effective_config(cfg, &eff);
    if (eff.max_total_size > g_mp_max_route_total)
        g_mp_max_route_total = eff.max_total_size;
}

size_t hl_cap_multipart_max_route_total(void)
{
    return g_mp_max_route_total;
}

void hl_cap_multipart_effective_config(const KlHttpMultipartConfig *in,
                                       KlHttpMultipartConfig *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (in) *out = *in;
    if (out->max_headers_size == 0)
        out->max_headers_size = HL_MP_DEFAULT_MAX_HEADERS;
    int input_unset = out->max_input_buffer == 0;
    if (input_unset)
        out->max_input_buffer = HL_MP_DEFAULT_MAX_INPUT;
    if (out->max_parts <= 0)
        out->max_parts = HL_MP_DEFAULT_MAX_PARTS;
    if (out->max_total_size == 0) {
        /* The server body limit, but never below what one part of the
         * route's own max_part_size needs: a route that says it takes a
         * 64 MB file must not be cut off at the 1 MB default. */
        size_t total = g_mp_body_limit;
        if (out->max_part_size > 0) {
            size_t one = mp_add_sat(mp_add_sat(out->max_part_size,
                                               out->max_headers_size),
                                    HL_MP_FRAMING_SLACK);
            if (one > total) total = one;
        }
        out->max_total_size = total;
    }
    /* The in-process test harness hands the whole body over in one
     * on_data before the handler runs, so nothing drains the input in
     * between: an unset input cap there is the body cap, as a live
     * server's (fed per read, drained by the handler) effectively is. */
    if (input_unset && g_mp_whole_body_feed &&
        out->max_total_size > out->max_input_buffer)
        out->max_input_buffer = out->max_total_size;
}

void hl_cap_multipart_set_whole_body_feed(int on)
{
    g_mp_whole_body_feed = on ? 1 : 0;
}

KlHttpBodyReader *hl_cap_multipart_factory(KlAllocator *alloc,
                                       const KlHttpRequest *req,
                                       void *user_data)
{
    if (!alloc || !req) return NULL;

    /* Keel copies the config into the reader, so a stack copy with the
     * defaults filled in is enough (audit 34). */
    KlHttpMultipartConfig cfg;
    hl_cap_multipart_effective_config((const KlHttpMultipartConfig *)user_data,
                                      &cfg);
    KlHttpBodyReader *inner = kl_http_body_reader_multipart(alloc, req, &cfg);
    if (!inner) return NULL;

    HlMultipartWrapper *w = kl_malloc(alloc, sizeof(*w));
    if (!w) {
        inner->destroy(inner);
        return NULL;
    }
    memset(w, 0, sizeof(*w));

    w->base.on_data     = mp_wrap_on_data;
    w->base.on_complete = mp_wrap_on_complete;
    w->base.on_error    = mp_wrap_on_error;
    w->base.destroy     = mp_wrap_destroy;
    w->alloc            = alloc;
    w->inner            = inner;

    return &w->base;
}

KlHttpBodyReader *hl_cap_multipart_inner(KlHttpBodyReader *wrapper)
{
    if (!wrapper || wrapper->on_data != mp_wrap_on_data) return NULL;
    return ((HlMultipartWrapper *)wrapper)->inner;
}

int hl_cap_multipart_state(KlHttpBodyReader *wrapper)
{
    if (!wrapper || wrapper->on_data != mp_wrap_on_data) return -1;
    HlMultipartWrapper *w = (HlMultipartWrapper *)wrapper;
    if (w->errored) return 2;
    if (w->stream_ended) return 1;
    return 0;
}

int hl_cap_multipart_park(KlHttpBodyReader *wrapper,
                          HlMultipartResumeFn on_resume,
                          void *ctx)
{
    if (!wrapper || wrapper->on_data != mp_wrap_on_data) return -1;
    HlMultipartWrapper *w = (HlMultipartWrapper *)wrapper;

    /* If the stream is already done or errored, fire immediately -
     * the caller's "wait for more data" assumption can't be satisfied. */
    if (on_resume) {
        /* One park at a time: a second would overwrite the first, whose
         * continuation then never settled (and leaked). */
        if (w->on_resume)    return -2;
        if (w->errored)      { on_resume(ctx, HL_MP_RESUME_ERROR); return 0; }
        if (w->stream_ended) { on_resume(ctx, HL_MP_RESUME_DONE);  return 0; }
    }
    w->on_resume  = on_resume;
    w->resume_ctx = ctx;
    return 0;
}

#ifdef HL_ENABLE_WEB_REQUEST_STREAM
/* One outstanding transport chunk. The cap bounds memory even if a future
 * Keel backend presents a larger read than its current socket read buffer. */
#define HL_RAW_STREAM_CHUNK_MAX (256u * 1024u)

typedef struct {
    KlHttpBodyReader base;
    KlAllocator *alloc;
    const KlHttpRequest *req;
    char *chunk;
    size_t len;
    HlMultipartResumeFn on_resume;
    void *resume_ctx;
    int ended;
    int errored;
} HlRawStreamReader;

static void raw_fire(HlRawStreamReader *r, HlMultipartResumeReason reason)
{
    HlMultipartResumeFn fn = r->on_resume;
    void *ctx = r->resume_ctx;
    r->on_resume = NULL;
    r->resume_ctx = NULL;
    if (fn) fn(ctx, reason);
}

static int raw_on_data(KlHttpBodyReader *base, const char *data, size_t len)
{
    HlRawStreamReader *r = (HlRawStreamReader *)base;
    if (r->chunk || r->ended || r->errored || len > HL_RAW_STREAM_CHUNK_MAX) {
        r->errored = 1;
        raw_fire(r, HL_MP_RESUME_ERROR);
        return -1;
    }
    if (!len) return 0;
    r->chunk = kl_malloc(r->alloc, len);
    if (!r->chunk) {
        r->errored = 1;
        raw_fire(r, HL_MP_RESUME_ERROR);
        return -1;
    }
    memcpy(r->chunk, data, len);
    r->len = len;
    kl_http_request_pause_body(r->req);
    raw_fire(r, HL_MP_RESUME_DATA);
    return 0;
}

static void raw_on_complete(KlHttpBodyReader *base)
{
    HlRawStreamReader *r = (HlRawStreamReader *)base;
    r->ended = 1;
    raw_fire(r, HL_MP_RESUME_DONE);
}

static void raw_on_error(KlHttpBodyReader *base)
{
    HlRawStreamReader *r = (HlRawStreamReader *)base;
    r->errored = 1;
    raw_fire(r, HL_MP_RESUME_ERROR);
}

static void raw_destroy(KlHttpBodyReader *base)
{
    HlRawStreamReader *r = (HlRawStreamReader *)base;
    raw_fire(r, HL_MP_RESUME_CANCEL);
    if (r->chunk) kl_free(r->alloc, r->chunk, r->len);
    kl_free(r->alloc, r, sizeof(*r));
}

KlHttpBodyReader *hl_cap_raw_stream_factory(KlAllocator *alloc,
                                             const KlHttpRequest *req,
                                             void *user_data)
{
    (void)user_data;
    if (!alloc || !req) return NULL;
    HlRawStreamReader *r = kl_malloc(alloc, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->base.on_data = raw_on_data;
    r->base.on_complete = raw_on_complete;
    r->base.on_error = raw_on_error;
    r->base.destroy = raw_destroy;
    r->alloc = alloc;
    r->req = req;
    return &r->base;
}

static HlRawStreamReader *raw_reader(KlHttpBodyReader *base)
{
    return base && base->on_data == raw_on_data ? (HlRawStreamReader *)base : NULL;
}

int hl_cap_raw_stream_state(KlHttpBodyReader *base)
{
    HlRawStreamReader *r = raw_reader(base);
    if (!r) return -1;
    if (r->errored) return 2;
    return r->ended ? 1 : 0;
}

int hl_cap_raw_stream_peek(KlHttpBodyReader *base,
                            const char **data, size_t *len)
{
    HlRawStreamReader *r = raw_reader(base);
    if (!r || !data || !len) return -1;
    *data = r->chunk;
    *len = r->len;
    return r->chunk ? 1 : 0;
}

int hl_cap_raw_stream_consume(KlHttpBodyReader *base)
{
    HlRawStreamReader *r = raw_reader(base);
    if (!r || !r->chunk) return -1;
    kl_free(r->alloc, r->chunk, r->len);
    r->chunk = NULL;
    r->len = 0;
    if (!r->errored && !r->ended) kl_http_request_resume_body(r->req);
    return 0;
}

int hl_cap_raw_stream_cancel(KlHttpBodyReader *base)
{
    HlRawStreamReader *r = raw_reader(base);
    if (!r) return -1;
    if (r->on_resume) return -2;
    kl_http_request_pause_body(r->req);
    if (r->chunk) kl_free(r->alloc, r->chunk, r->len);
    r->chunk = NULL;
    r->len = 0;
    r->ended = 1;
    /* The caller must first drop its parked continuation. Calling it from
     * here would reenter the JS run while cancel() is still on its stack. */
    return 0;
}

int hl_cap_raw_stream_park(KlHttpBodyReader *base,
                            HlMultipartResumeFn on_resume, void *ctx)
{
    HlRawStreamReader *r = raw_reader(base);
    if (!r) return -1;
    if (on_resume) {
        if (r->on_resume) return -2;
        if (r->chunk) { on_resume(ctx, HL_MP_RESUME_DATA); return 0; }
        if (r->errored) { on_resume(ctx, HL_MP_RESUME_ERROR); return 0; }
        if (r->ended) { on_resume(ctx, HL_MP_RESUME_DONE); return 0; }
    }
    r->on_resume = on_resume;
    r->resume_ctx = ctx;
    return 0;
}
#endif
