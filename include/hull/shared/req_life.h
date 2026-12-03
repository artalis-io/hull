/*
 * shared/req_life.h - is the request a script object points into still live?
 *
 * A `res` object and an SSE stream object hold raw pointers into one request:
 * its KlHttpResponse, its connection's write path. A script can keep either
 * past the request - stash a stream for fan-out, keep `res` in a closure a
 * timer runs - and once the request is over those pointers name a response
 * that was sent, or a connection that was closed and freed.
 *
 * Each such object takes a reference to one HlReqLife for its request. The
 * runtime ends the life when the request's script work is over (the handler
 * returned or failed, its async continuation completed or was cancelled
 * because the client went away), and every later method call on the object
 * finds it dead and fails closed instead of touching the request.
 *
 * Single-threaded: lives are created, ended and released on the event-loop
 * thread only. Header-only so both runtimes share it without build plumbing.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_SHARED_REQ_LIFE_H
#define HL_SHARED_REQ_LIFE_H

#include "hull/shared/lifecycle_stats.h"
#include "hull/shared/req_owner.h"

#include <stdlib.h>

typedef struct HlReqLife {
    int live;   /* 1 until hl_req_life_end */
    int refs;   /* the request's own ref + one per object holding it */
    /* Who has the request's connection (req_owner.h). A new life is FREE:
     * it is made inside the frame that dispatches the request. */
    HlReqOwner owner;
    /* The JS runtime's counts (0 elsewhere). `attached`: the request's async
     * ops in flight, each until its resume is over; only one has the
     * connection (owner), the others run detached and still belong to the
     * request. `parked`: a multipart read waiting for more body. The two
     * cannot share a connection: each overwrites the state the other relies
     * on. */
    int attached;
    int parked;
    /* The parked read's own note that it took the connection (OP), so a run
     * that ends can take it back (read_left); NULL when no read has it. */
    int *read_holds;
    /* Unregisters that read and frees it (read_left: the run ended and left
     * it parked); with read_holds, and cleared with it. NULL elsewhere. */
    void (*read_drop)(void *ctx);
    void *read_ctx;
    /* A body read the run left parked was dropped (hl_js_drop_left_read):
     * Keel was reading the body for it, so the frame that answers must tell
     * Keel the response is ready (kl_http_request_send_response). */
    int read_dropped;
    /* 1 for a request test.get dispatches (HlRuntime.test_dispatching),
     * whose response lives on its caller's stack and is gone when the call
     * returns (an HTTP/2 stream's request has no connection either, so the
     * connection does not tell). Its handler may not wait: a continuation would resume after
     * that and write through the freed response (audit 45). */
    int no_conn;
} HlReqLife;

/* A new live record, holding the request's reference. NULL on OOM. */
static inline HlReqLife *hl_req_life_new(void)
{
    HlReqLife *l = (HlReqLife *)malloc(sizeof *l);
    if (!l) return NULL;
    HL_LC_ADD(lives, 1);
    HL_LC_ADD(lives_made, 1);
    l->live = 1;
    l->refs = 1;
    l->owner = HL_OWNER_FREE;
    HL_OWNER_NOTE(&l->owner, "new");
    l->attached = 0;
    l->parked = 0;
    l->read_holds = NULL;
    l->read_drop = NULL;
    l->read_ctx = NULL;
    l->read_dropped = 0;
    l->no_conn = 0;
    return l;
}

static inline void hl_req_life_retain(HlReqLife *l)
{
    if (l) l->refs++;
}

static inline void hl_req_life_release(HlReqLife *l)
{
    if (l && --l->refs == 0) {
        HL_OWNER_NOTE(&l->owner, "freed");
        HL_LC_ADD(lives, -1);
        if (l->live) HL_LC_ADD(lives_ended, 1);   /* freed without a kill: counted here */
        free(l);
    }
}

/* Every holder now sees the request dead. Idempotent, keeps references:
 * any of several holders may learn first that the request is over. */
static inline void hl_req_life_kill(HlReqLife *l)
{
    if (l && l->live) { l->live = 0; HL_LC_ADD(lives_ended, 1); }
}

/* The request's script work is over: kill, and drop the request's own
 * reference. Call exactly once per hl_req_life_new. */
static inline void hl_req_life_end(HlReqLife *l)
{
    hl_req_life_kill(l);
    hl_req_life_release(l);
}

/* NULL (no life tracked) counts as live, for objects made outside a request
 * (the in-process test harness). */
static inline int hl_req_life_live(const HlReqLife *l)
{
    return !l || l->live;
}

#endif /* HL_SHARED_REQ_LIFE_H */
