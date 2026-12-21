/*
 * res_stream.h - a streamed response body (res.stream(),
 * docs/design/gateway_server_gaps.md D1): the transport half, shared by both
 * runtimes. No script runtime here.
 *
 * State machine, one terminal transition each:
 *   OPEN -> ENDED      hl_res_stream_end (clean end; Keel's terminating chunk)
 *   OPEN -> FAILED     hl_res_stream_fail, or a Keel ERROR on a write
 *                      (stream_error: Keel closes with no clean end, so the
 *                      client sees a truncated body)
 *   OPEN -> CANCELLED  hl_res_stream_retire (the client went away; Keel is
 *                      tearing the connection down, so nothing here touches
 *                      the response again), or a Keel CLOSED on a write
 *
 * Writes are bounded: every write goes through
 * kl_http_response_stream_try_writev, admitted whole or not at all, in
 * pieces no larger than the stream capacity; on WOULD_BLOCK the write parks
 * on Keel's writable edge and continues from the refused piece when it
 * fires. At most one write is in progress; the caller's bytes are a copy
 * the stream owns until the write is done (the binding makes it, after its
 * last app code, and holds it on the VM's off-heap total).
 *
 * Capture: a response with no HTTP/1.1 write target that the caller allows
 * to capture (the in-process `hull test` dispatch) collects the bytes and
 * sets them as the body at the clean end; nothing parks.
 *
 * Event-loop thread only, as every Keel response call.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_CAP_RES_STREAM_H
#define HL_CAP_RES_STREAM_H

#include <stddef.h>

struct KlHttpResponse;

typedef enum {
    HL_RS_OPEN = 0,
    HL_RS_ENDED,
    HL_RS_FAILED,
    HL_RS_CANCELLED,
} HlRsState;

/* Outcome of hl_res_stream_write and of a parked write's completion. */
typedef enum {
    HL_RS_W_DONE   = 0,    /* every byte accepted by Keel */
    HL_RS_W_PARKED = 1,    /* waiting on the writable edge; the callback reports the end */
    HL_RS_W_BUSY   = -1,   /* another write is in progress: refused, buffer NOT taken */
    HL_RS_W_CLOSED = -2,   /* the stream is not open (any terminal), or it ended now */
} HlRsWrite;

typedef struct HlResStream HlResStream;

/* A parked write finished: result is HL_RS_W_DONE or HL_RS_W_CLOSED. Called
 * from Keel's writable edge (a progress point of the loop, never from
 * inside a write), or from hl_res_stream_retire / _fail for a write cut
 * short. The callback must not free the stream. */
typedef void (*HlRsWriteDoneFn)(HlResStream *s, HlRsWrite result, void *ud);

struct HlResStream {
    struct KlHttpResponse *res;   /* NULL once terminal */
    HlRsState state;
    int       capture;            /* no transport: bytes collected in cap */
    char     *cap;
    size_t    cap_len, cap_size;
    /* The write in progress (owned). */
    char     *wbuf;
    size_t    wlen, woff;
    int       writing;
    HlRsWriteDoneFn on_done;
    void     *on_done_ud;
    int       test_parked;        /* HL_RES_STREAM_TEST_HOOKS only: a write parked */
};

/* Begin the stream: the head goes out now (status + the headers already on
 * res). 0 on success; -1 when the response cannot stream (no HTTP/1.1
 * write target and capture not allowed, or the head was already sent /
 * a stream begun); -2 on allocation failure. capture_ok: fall back to
 * collecting the bytes when there is no write target. */
int hl_res_stream_begin(HlResStream *s, struct KlHttpResponse *res, int status,
                        int capture_ok);

/* An option header of res.stream(), copied off the VM. */
typedef struct {
    const char *name;
    size_t      nl;
    const char *value;   /* NUL-terminated */
    size_t      vl;
} HlResStreamHdr;

/* Add the option headers to res, right before the head: called once every
 * step of the open that can fail is done, so a refused res.stream() leaves
 * res as it was (D1a). Cannot fail: the caller validated each header and
 * checked the room for all of them, in bytes and against Keel's field bound
 * (hl_res_header_count_fits); one holding CR or LF is dropped with a WARN, as
 * res.header drops it. */
void hl_res_stream_add_headers(struct KlHttpResponse *res,
                               const HlResStreamHdr *h, size_t n);

#ifdef HL_RES_STREAM_TEST_HOOKS
/* Test builds only: 1 when HULL_TEST_STREAM_FAIL names @p what. */
int hl_res_stream_test_hook(const char *what);
#endif

/* Write buf[0..len) (malloc'd; the stream frees it, except on BUSY, when
 * the caller keeps it). DONE, PARKED (on_done reports the end), BUSY or
 * CLOSED. A Keel ERROR moves the stream to FAILED and reports CLOSED. */
HlRsWrite hl_res_stream_write(HlResStream *s, char *buf, size_t len,
                              HlRsWriteDoneFn on_done, void *ud);

/* Clean end: 1 if this call ended it, 0 if it was already terminal, -1
 * while a write is in progress (refused). In capture mode the bytes become
 * the body. */
int hl_res_stream_end(HlResStream *s);

/* Fail an OPEN stream: Keel closes the connection without a clean end. A
 * parked write is cut short (on_done(CLOSED)). No-op once terminal. */
void hl_res_stream_fail(HlResStream *s);

/* The client went away: CANCELLED, the response pointer dropped (Keel is
 * releasing it), buffers freed, a parked write cut short. No Keel call is
 * made. No-op once terminal. */
void hl_res_stream_retire(HlResStream *s);

/* Free what the stream still owns (buffers). Safe in any state; the stream
 * must not be used after. */
void hl_res_stream_release(HlResStream *s);

/* The size of one piece admitted to Keel, for a stream capacity `cap`:
 * small enough that its chunk framing fits the capacity. */
size_t hl_res_stream_piece(size_t cap);

#endif /* HL_CAP_RES_STREAM_H */
