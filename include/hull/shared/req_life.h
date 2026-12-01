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

#include <stdlib.h>

typedef struct HlReqLife {
    int live;   /* 1 until hl_req_life_end */
    int refs;   /* the request's own ref + one per object holding it */
    /* What currently holds the request's connection (the JS runtime keeps
     * these; 0 elsewhere). `attached` counts the request's async ops in
     * flight - each until its resume is over; `held` is 1 while one of them
     * (or the runtime's hold op) has the connection suspended in Keel, which
     * only one op at a time can do, so the others run detached and still
     * belong to the request; a multipart read parked for more body sets it
     * reading. The two cannot share a connection: each overwrites the state
     * the other relies on. */
    int attached;
    int held;
    int parked;
    /* 1 for a request test.get dispatches (HlRuntime.test_dispatching),
     * whose response lives on its caller's stack and is gone when the call
     * returns (an HTTP/2 stream's request has no connection either, so the
     * connection does not tell). Its handler may not wait: a continuation would resume after
     * that and write through the freed response (audit 45). */
    int no_conn;
    /* 1 once the response is committed while the run may still execute: a
     * streamed response closed early (res.stream(), docs/design/
     * gateway_server_gaps.md §3). The connection is released then; the run
     * goes on detached, so an op it makes later suspends nothing and a
     * resume must not end the life for want of a holder. */
    int responded;
    /* The request's open streamed response (the runtime's own record, NULL
     * when none): its holder keeps the connection suspended while the run
     * waits on anything else. */
    void *stream;
    /* Called once, when the life is first killed (live 1 -> 0), and then
     * cleared: a streamed response retires (its parked write is cut short)
     * when the client went away and the holder was another op. It must not
     * run app code or call into Keel's response. */
    void (*on_kill)(void *ud);
    void *on_kill_ud;
} HlReqLife;

/* A new live record, holding the request's reference. NULL on OOM. */
static inline HlReqLife *hl_req_life_new(void)
{
    HlReqLife *l = (HlReqLife *)malloc(sizeof *l);
    if (!l) return NULL;
    l->live = 1;
    l->refs = 1;
    l->attached = 0;
    l->held = 0;
    l->parked = 0;
    l->no_conn = 0;
    l->responded = 0;
    l->stream = NULL;
    l->on_kill = NULL;
    l->on_kill_ud = NULL;
    return l;
}

static inline void hl_req_life_retain(HlReqLife *l)
{
    if (l) l->refs++;
}

static inline void hl_req_life_release(HlReqLife *l)
{
    if (l && --l->refs == 0) free(l);
}

/* Every holder now sees the request dead. Idempotent, keeps references:
 * any of several holders may learn first that the request is over. */
static inline void hl_req_life_kill(HlReqLife *l)
{
    if (!l || !l->live) return;
    l->live = 0;
    void (*fn)(void *) = l->on_kill;
    l->on_kill = NULL;
    if (fn) fn(l->on_kill_ud);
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
