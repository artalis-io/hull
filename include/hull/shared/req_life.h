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

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* A copy of the pending suspension's identity (Keel's KlAsyncToken, which
 * net/keel.c checks is this size). A value, not a pointer: a stale one is
 * harmless - Keel answers it with nothing. */
typedef struct { uint64_t w[3]; } HlSuspTok;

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
    /* Keel 4.0 ("Three authorities", keel/async.h): outside a frame of the
     * request, its storage - the response included - may be used only
     * through the connection its pending suspension's token names, fetched
     * again on every use. `conn` keys the request for the net backend, which
     * records each suspension's token here (hl_req_life_note_suspend); it is
     * a key and is never dereferenced. Linked while live. */
    const void *conn;
    int bound;      /* hl_req_life_bind ran: every request life is bound when made */
    HlSuspTok tok;
    int has_tok;
    struct HlReqLife *reg_next, *reg_prev;
    /* A stream may adopt the request's existing holder. The holder owns the
     * suspended connection until its terminal release or cancellation. */
    void *holder;
    void *stream;
    void (*stream_gone)(void *stream);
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

/* The live lives that name a connection (single-threaded: the loop thread,
 * or the VM thread holding the baton). One list for the process. */
__attribute__((weak)) HlReqLife *hl_req_lives_;

static inline void hl_req_life_unlink_(HlReqLife *l)
{
    if (!l->conn) return;
    if (l->reg_prev) l->reg_prev->reg_next = l->reg_next;
    else if (hl_req_lives_ == l) hl_req_lives_ = l->reg_next;
    if (l->reg_next) l->reg_next->reg_prev = l->reg_prev;
    l->reg_next = l->reg_prev = NULL;
    l->conn = NULL;
}

/* The request's connection (a key only), set in the frame that made the
 * life. NULL: no connection (an in-process test request). */
static inline void hl_req_life_bind(HlReqLife *l, const void *conn)
{
    if (!l) return;
    l->bound = 1;
    if (!conn || l->conn) return;
    l->conn = conn;
    l->reg_prev = NULL;
    l->reg_next = hl_req_lives_;
    if (hl_req_lives_) hl_req_lives_->reg_prev = l;
    hl_req_lives_ = l;
}

/* The net backend suspended @p conn and Keel issued @p tok: record it on the
 * live request that connection is serving. Only one can be: a suspension is
 * made in a frame of the request (its owner FREE) or by the op that took the
 * connection (OP). */
static inline void hl_req_life_note_suspend(const void *conn, const HlSuspTok *tok)
{
    for (HlReqLife *l = hl_req_lives_; l; l = l->reg_next) {
        if (l->conn == conn && l->live &&
            (l->owner == HL_OWNER_FREE || l->owner == HL_OWNER_OP)) {
            l->tok = *tok;
            l->has_tok = 1;
            return;
        }
    }
}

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
    l->conn = NULL;
    l->bound = 0;
    memset(&l->tok, 0, sizeof l->tok);
    l->has_tok = 0;
    l->reg_next = l->reg_prev = NULL;
    l->holder = NULL;
    l->stream = NULL;
    l->stream_gone = NULL;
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
    if (l && --l->refs == 0) {
        HL_OWNER_NOTE(&l->owner, "freed");
        HL_LC_ADD(lives, -1);
        if (l->live) HL_LC_ADD(lives_ended, 1);   /* freed without a kill: counted here */
        hl_req_life_unlink_(l);
        free(l);
    }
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
    if (l->terminal == HL_REQ_ACTIVE) (void)hl_req_life_commit(l, HL_REQ_FAILED, NULL);   /* §3 */
    if (l->live) { l->live = 0; HL_LC_ADD(lives_ended, 1); hl_req_life_unlink_(l); }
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
