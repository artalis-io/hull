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

#include <stdint.h>
#include <stdlib.h>

/* A request's terminal (docs/design/gateway_server_gaps.md §3): the end of
 * its EXECUTION, not of its response. Exactly one commit, read as
 * req.state. */
enum {
    HL_REQ_ACTIVE    = 0,
    HL_REQ_COMPLETED = 1,   /* the run ended normally */
    HL_REQ_ABORTED   = 2,   /* the client hung up before the response was committed */
    HL_REQ_FAILED    = 3,   /* the run failed (error, budget, held transaction, teardown) */
};

/* The abort notification's stage (D2): armed until commit; then scheduled
 * (an entry is queued) or done (it ran, or nobody watched). */
enum {
    HL_REQ_NOTIFY_ARMED     = 0,
    HL_REQ_NOTIFY_SCHEDULED = 1,
    HL_REQ_NOTIFY_DONE      = 2,
};

typedef struct HlReqLife HlReqLife;

struct HlReqLife {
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
    /* §3: the terminal (HL_REQ_*), set once by hl_req_life_commit; its
     * reason ("client_gone" for an abort, else NULL), a static string. */
    int terminal;
    const char *reason;
    /* D2: the abort notification's stage (HL_REQ_NOTIFY_*), and whether
     * anyone watches (a stored onabort / on_abort, or a promise read): an
     * entry is scheduled at an abort only then. */
    int notify;
    int watched;
    /* The runtime's commit hook, called once, inside the commit, with the
     * terminal just set (no app code may run in it: it can be inside Keel's
     * on_cancel). It retires what the request owns and, on an abort,
     * schedules the notification. NULL = none (embedders, tests). */
    void (*on_commit)(HlReqLife *l, void *ud);
    void *on_commit_ud;
    /* The JS run tag of the request's run (0 = none): failed at an abort so
     * none of its code runs again. */
    uint64_t run_tag;
    /* The runtime's signal record (JS) / its on_abort callback's registry
     * slot (Lua, 0 = none): req.signal's storage, cleared by the runtime. */
    void *rt_sig;
    int rt_ref;
};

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
    l->terminal = HL_REQ_ACTIVE;
    l->reason = NULL;
    l->notify = HL_REQ_NOTIFY_ARMED;
    l->watched = 0;
    l->on_commit = NULL;
    l->on_commit_ud = NULL;
    l->run_tag = 0;
    l->rt_sig = NULL;
    l->rt_ref = 0;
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

/* §3: commit the request's terminal, once - whichever commits first wins,
 * the others are no-ops. Then the runtime's hook. 1 = committed now. */
static inline int hl_req_life_commit(HlReqLife *l, int terminal, const char *reason)
{
    if (!l || l->terminal != HL_REQ_ACTIVE || terminal == HL_REQ_ACTIVE) return 0;
    l->terminal = terminal;
    l->reason = terminal == HL_REQ_ABORTED ? reason : NULL;
    void (*fn)(HlReqLife *, void *) = l->on_commit;
    l->on_commit = NULL;
    if (fn) fn(l, l->on_commit_ud);
    return 1;
}

/* req.state's string for @p l (NULL counts as completed: an object made
 * outside a request). */
static inline const char *hl_req_life_state(const HlReqLife *l)
{
    switch (l ? l->terminal : HL_REQ_COMPLETED) {
    case HL_REQ_ACTIVE:    return "active";
    case HL_REQ_ABORTED:   return "aborted";
    case HL_REQ_FAILED:    return "failed";
    default:               return "completed";
    }
}

/* Every holder now sees the request dead. Idempotent, keeps references:
 * any of several holders may learn first that the request is over. A life
 * killed with no terminal committed is FAILED: whatever ended it (a path
 * that did not commit) ended its execution, and it must never read active
 * for ever. */
static inline void hl_req_life_kill(HlReqLife *l)
{
    if (!l) return;
    if (l->terminal == HL_REQ_ACTIVE) (void)hl_req_life_commit(l, HL_REQ_FAILED, NULL);
    if (!l->live) return;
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
