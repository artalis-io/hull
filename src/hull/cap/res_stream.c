/*
 * res_stream.c - a streamed response body (res_stream.h).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/cap/res_stream.h"

#include <keel/http_response.h>

#include <stdlib.h>
#include <string.h>

size_t hl_res_stream_piece(size_t cap)
{
    /* A chunk is framed as hex size + CRLF + bytes + CRLF: 20 bytes of
     * framing at most for any size_t. Keep a margin. */
    if (cap > 64) return cap - 32;
    return cap > 2 ? cap / 2 : 1;
}

int hl_res_stream_begin(HlResStream *s, KlHttpResponse *res, int status,
                        int capture_ok)
{
    if (!s || !res) return -1;
    memset(s, 0, sizeof *s);
    KlHttpResponseWriteFn wfn = NULL;
    void *wctx = NULL;
    if (kl_http_response_begin_stream(res, status, &wfn, &wctx) == 0) {
        s->res = res;
        s->state = HL_RS_OPEN;
        return 0;
    }
    if (!capture_ok) return -1;
    /* No HTTP/1.1 write target (the in-process test dispatch): collect. */
    kl_http_response_status(res, status);
    s->res = res;
    s->capture = 1;
    s->state = HL_RS_OPEN;
    return 0;
}

static void write_clear(HlResStream *s)
{
    free(s->wbuf);
    s->wbuf = NULL;
    s->wlen = s->woff = 0;
    s->writing = 0;
}

static int cap_append(HlResStream *s, const char *p, size_t n)
{
    if (n == 0) return 0;
    if (n > ((size_t)-1) / 2 - s->cap_len) return -1;
    if (s->cap_len + n > s->cap_size) {
        size_t want = s->cap_size ? s->cap_size : 1024;
        while (want < s->cap_len + n) want *= 2;
        char *nb = realloc(s->cap, want);
        if (!nb) return -1;
        s->cap = nb;
        s->cap_size = want;
    }
    memcpy(s->cap + s->cap_len, p, n);
    s->cap_len += n;
    return 0;
}

static void fail_now(HlResStream *s)
{
    if (s->res && !s->capture) {
        (void)kl_http_response_stream_on_writable(s->res, NULL, NULL);
        s->res->stream_error = 1;   /* Keel closes without a clean end */
    }
    s->res = NULL;
    s->state = HL_RS_FAILED;
}

/* Admit the in-progress write's remaining bytes, piece by piece. DONE,
 * PARKED or CLOSED (the stream became terminal). */
static void on_edge(void *ctx);

static HlRsWrite pump(HlResStream *s)
{
    size_t piece = hl_res_stream_piece(kl_http_response_stream_capacity(s->res));
    while (s->woff < s->wlen) {
        size_t n = s->wlen - s->woff;
        if (n > piece) n = piece;
        KlHttpStreamStatus st =
            kl_http_response_stream_try_write(s->res, s->wbuf + s->woff, n);
        switch (st) {
        case KL_HTTP_STREAM_ACCEPTED:
            s->woff += n;
            break;
        case KL_HTTP_STREAM_WOULD_BLOCK:
            (void)kl_http_response_stream_on_writable(s->res, on_edge, s);
            return HL_RS_W_PARKED;
        case KL_HTTP_STREAM_CLOSED:
            /* The response is gone or was reset: the client went away. */
            s->res = NULL;
            s->state = HL_RS_CANCELLED;
            return HL_RS_W_CLOSED;
        case KL_HTTP_STREAM_TOO_LARGE:   /* cannot happen: pieces fit */
        case KL_HTTP_STREAM_ERROR:
        default:
            fail_now(s);
            return HL_RS_W_CLOSED;
        }
    }
    return HL_RS_W_DONE;
}

static void on_edge(void *ctx)
{
    HlResStream *s = (HlResStream *)ctx;
    if (!s->writing || s->state != HL_RS_OPEN || !s->res) return;
    HlRsWrite r = pump(s);
    if (r == HL_RS_W_PARKED) return;
    HlRsWriteDoneFn fn = s->on_done;
    if (fn) {
        void *ud = s->on_done_ud; /* snapshot before write_clear */
        write_clear(s);
        fn(s, r, ud);
    } else write_clear(s);
}

HlRsWrite hl_res_stream_write(HlResStream *s, char *buf, size_t len,
                              HlRsWriteDoneFn on_done, void *ud)
{
    if (!s) return HL_RS_W_CLOSED;
    if (s->writing) return HL_RS_W_BUSY;
    if (s->state != HL_RS_OPEN || !s->res) {
        free(buf);
        return HL_RS_W_CLOSED;
    }
    if (s->capture) {
        int rc = cap_append(s, buf, len);
        free(buf);
        if (rc != 0) {
            s->res = NULL;
            s->state = HL_RS_FAILED;
            return HL_RS_W_CLOSED;
        }
        return HL_RS_W_DONE;
    }
    s->wbuf = buf;
    s->wlen = len;
    s->woff = 0;
    s->writing = 1;
    s->on_done = on_done;
    s->on_done_ud = ud;
    HlRsWrite r = pump(s);
    if (r != HL_RS_W_PARKED) write_clear(s);
    return r;
}

int hl_res_stream_end(HlResStream *s)
{
    if (!s || s->state != HL_RS_OPEN) return 0;
    if (s->writing) return -1;
    KlHttpResponse *res = s->res;
    if (s->capture) {
        int rc = kl_http_response_body_copy(res, s->cap ? s->cap : "", s->cap_len);
        free(s->cap);
        s->cap = NULL;
        s->cap_len = s->cap_size = 0;
        s->res = NULL;
        s->state = rc == 0 ? HL_RS_ENDED : HL_RS_FAILED;
        return 1;
    }
    if (kl_http_response_end_stream(res) != 0) {
        fail_now(s);
        return 1;
    }
    s->res = NULL;
    s->state = HL_RS_ENDED;
    return 1;
}

/* Cut a parked write short: its callback learns the stream closed. */
static void cut_write(HlResStream *s)
{
    if (!s->writing) return;
    HlRsWriteDoneFn fn = s->on_done;
    if (fn) {
        void *ud = s->on_done_ud; /* snapshot before write_clear */
        write_clear(s);
        fn(s, HL_RS_W_CLOSED, ud);
    } else write_clear(s);
}

void hl_res_stream_fail(HlResStream *s)
{
    if (!s || s->state != HL_RS_OPEN) return;
    if (s->capture) {
        s->res = NULL;
        s->state = HL_RS_FAILED;
    } else {
        fail_now(s);
    }
    cut_write(s);
}

void hl_res_stream_retire(HlResStream *s)
{
    if (!s || s->state != HL_RS_OPEN) return;
    /* No Keel call: the connection is being torn down (Keel's on_cancel
     * contract), and the writable edge never fires after it. */
    s->res = NULL;
    s->state = HL_RS_CANCELLED;
    cut_write(s);
}

void hl_res_stream_release(HlResStream *s)
{
    if (!s) return;
    write_clear(s);
    free(s->cap);
    s->cap = NULL;
    s->cap_len = s->cap_size = 0;
}
