/*
 * shared/req_owner.h - who has a request's connection, as one recorded state.
 * Design: docs/design/gateway_server_gaps.md D1a; model: docs/design/tla/
 * ResponseOwner.tla (each function names its action).
 *
 * Only these functions write the state. Each returns 1 when it made the
 * transition and 0 when the state does not allow it, changing nothing: the
 * caller then must not touch the connection. GONE and DONE are final, so a
 * response given back never regains the connection or touches the next
 * request on it.
 *
 * It says who has the connection and nothing else: not whether the request
 * is live (req_life.h), whether its run goes on, or in which execution
 * context a continuation runs (the JS run tags).
 *
 * Event-loop thread only (or the VM thread holding the baton). No Keel.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_SHARED_REQ_OWNER_H
#define HL_SHARED_REQ_OWNER_H

typedef enum {
    HL_OWNER_FREE = 0,  /* a Keel frame of this request is on the stack */
    HL_OWNER_OP,        /* one Hull op of the run has it suspended */
    HL_OWNER_HOLDER,    /* the request's single holder op has it suspended */
    HL_OWNER_RELEASING, /* final: the loop completes the holder (its deadline) */
    HL_OWNER_DONE,      /* given back to Keel */
    HL_OWNER_GONE,      /* Keel cancelled the suspended op: the client left */
} HlReqOwner;

/* HL_OWNER_EXPECT: a transition the caller knows is legal. In a strict build
 * a refused one aborts; otherwise it is refused, changing nothing. */
#ifdef HL_OWNER_STRICT
/* Qualification builds (-DHL_OWNER_STRICT). Two files, opened when the
 * program is loaded, before any sandbox could refuse them, and unbuffered:
 *   HULL_OWNER_STRICT_LOG  one ABORT line per refused expected transition
 *   HULL_OWNER_TRACE       one line per transition: "<owner> <name>", and
 *                          per note ("<owner> wait conn=1"); <owner> is an
 *                          address, 0 when the code belongs to no request
 *   HULL_OWNER_SEQ         the same events, each "<seq> <conn> <owner> <name>"
 *                          with a process-wide sequence number, plus Hull's
 *                          entry events ("entry:dispatch", "entry:resume",
 *                          "entry:sse", "entry:deadline", "entry:timer") that
 *                          name the connection (0: none) and the request's
 *                          owner - the A7 oracle (D1b.3): no other
 *                          connection's event between a holder's release and
 *                          its released
 * so a suite that only sees HTTP answers can check ownership too. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
/* One pair for the process (weak: every unit that includes this shares it),
 * opened once, close-on-exec: a spawned helper or command gets no copy. */
__attribute__((weak)) int hl_owner_fds_[3] = { -1, -1, -1 };
__attribute__((weak)) int hl_owner_opened_;
__attribute__((weak)) unsigned long hl_owner_seq_n_;
__attribute__((constructor, weak)) void hl_owner_open_(void)
{
    static const char *const names[3] = { "HULL_OWNER_STRICT_LOG", "HULL_OWNER_TRACE",
                                          "HULL_OWNER_SEQ" };
    if (hl_owner_opened_++) return;
    for (int i = 0; i < 3; i++) {
        const char *p = getenv(names[i]);
        if (p) hl_owner_fds_[i] = open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    }
}
__attribute__((unused)) static void hl_owner_seq_(const void *conn, const void *o,
                                                  const char *what, const char *pre)
{
    if (hl_owner_fds_[2] < 0) return;
    char b[200];
    unsigned long seq = __atomic_add_fetch(&hl_owner_seq_n_, 1, __ATOMIC_RELAXED);
    int n = snprintf(b, sizeof b, "%lu %lx %lx %s%s\n", seq, (unsigned long)(size_t)conn,
                     (unsigned long)(size_t)o, pre, what);
    if (n > 0 && write(hl_owner_fds_[2], b, (size_t)n) < 0) {
        close(hl_owner_fds_[2]);
        hl_owner_fds_[2] = -1;
    }
}
__attribute__((unused)) static void hl_owner_note_(const void *o, const char *what)
{
    hl_owner_seq_(NULL, o, what, "");
    char b[160];
    int n = hl_owner_fds_[1] < 0 ? 0 : snprintf(b, sizeof b, "%lx %s\n", (unsigned long)(size_t)o, what);
    /* A trace that cannot be written (a full disk) stops tracing; it must
     * not fail the program it observes. */
    if (n > 0 && write(hl_owner_fds_[1], b, (size_t)n) < 0) {
        close(hl_owner_fds_[1]);
        hl_owner_fds_[1] = -1;
        fprintf(stderr, "HL_OWNER_STRICT: trace write failed; tracing stopped\n");
    }
}
__attribute__((unused)) static _Noreturn void hl_owner_strict_die_(const char *what,
                                                  const char *file, int line)
{
    char b[256];
    int n = snprintf(b, sizeof b, "ABORT %s at %s:%d\n", what, file, line);
    if (hl_owner_fds_[0] >= 0 && n > 0 && write(hl_owner_fds_[0], b, (size_t)n) < 0) abort();
    fprintf(stderr, "HL_OWNER_STRICT: %s", b);
    abort();
}
#define HL_OWNER_EXPECT(call) \
    do { if (!(call)) hl_owner_strict_die_(#call, __FILE__, __LINE__); } while (0)
#define HL_OWNER_NEVER(what)   hl_owner_strict_die_(what, __FILE__, __LINE__)
#define HL_OWNER_NOTE(o, what) hl_owner_note_(o, what)
/* An entry of Hull's (A7): on connection @p conn (NULL: none), for the
 * request whose owner is @p o (NULL: none). HULL_OWNER_SEQ only. */
#define HL_OWNER_ENTRY(conn, o, kind) hl_owner_seq_(conn, o, kind, "entry:")
#else
#define HL_OWNER_EXPECT(call)  ((void)(call))
#define HL_OWNER_NEVER(what)   ((void)0)
#define HL_OWNER_NOTE(o, what) ((void)0)
#define HL_OWNER_ENTRY(conn, o, kind) ((void)0)
#endif

/* Not a transition any caller may make by hand. */
static inline int hl_owner_move_(HlReqOwner *o, HlReqOwner from, HlReqOwner to,
                                 const char *name)
{
    if (!o || *o != from) return 0;
    *o = to;
    HL_OWNER_NOTE(o, name);
    (void)name;
    return 1;
}

/* StartOp: an op about to suspend the connection. 0: it runs detached. */
static inline int hl_owner_take_op(HlReqOwner *o)
{ return hl_owner_move_(o, HL_OWNER_FREE, HL_OWNER_OP, "take_op"); }

/* OpRefused after take_op: the op was never suspended (it could not start). */
static inline int hl_owner_undo_op(HlReqOwner *o)
{ return hl_owner_move_(o, HL_OWNER_OP, HL_OWNER_FREE, "undo_op"); }

/* OpResume: Keel completed that op; its resume is a Keel frame. */
static inline int hl_owner_op_resumed(HlReqOwner *o)
{ return hl_owner_move_(o, HL_OWNER_OP, HL_OWNER_FREE, "op_resumed"); }

/* FrameEnd with the run over and only a body read it left parked: the read
 * has nothing suspended and nothing owes it a resume, so the frame has the
 * connection back and answers. */
static inline int hl_owner_read_left(HlReqOwner *o)
{ return hl_owner_move_(o, HL_OWNER_OP, HL_OWNER_FREE, "read_left"); }

/* FrameEnd (waiting on detached ops) / Open: the holder was suspended. */
static inline int hl_owner_hold(HlReqOwner *o)
{ return hl_owner_move_(o, HL_OWNER_FREE, HL_OWNER_HOLDER, "hold"); }

/* Close / FrameEnd: the response is final. The caller sets the holder's
 * deadline; only hl_owner_released completes it, from the loop. */
static inline int hl_owner_release(HlReqOwner *o)
{ return hl_owner_move_(o, HL_OWNER_HOLDER, HL_OWNER_RELEASING, "release"); }

/* Release: the holder's deadline fired, outside any frame. */
static inline int hl_owner_released(HlReqOwner *o)
{ return hl_owner_move_(o, HL_OWNER_RELEASING, HL_OWNER_DONE, "released"); }

/* FrameEnd in FREE: this frame sends the response. The only other way to
 * answer a request. */
static inline int hl_owner_send(HlReqOwner *o)
{ return hl_owner_move_(o, HL_OWNER_FREE, HL_OWNER_DONE, "send"); }

/* Hangup: Keel cancelled the op that had the connection. */
static inline int hl_owner_gone(HlReqOwner *o)
{
    if (!o || (*o != HL_OWNER_OP && *o != HL_OWNER_HOLDER &&
               *o != HL_OWNER_RELEASING))
        return 0;
    *o = HL_OWNER_GONE;
    HL_OWNER_NOTE(o, "gone");
    return 1;
}

/* What the end of a frame must do (D1a's table; FrameEnd). @p over: the run
 * ended or failed, or waits only on what Hull does not drive. */
typedef enum {
    HL_FRAME_NOTHING = 0,
    HL_FRAME_SEND,       /* hl_owner_send, then send from this frame */
    HL_FRAME_HOLD,       /* arm the holder; if that fails, fail the run and SEND */
    HL_FRAME_RELEASE,    /* hl_owner_release and the deadline */
    HL_FRAME_RUN_ONLY,   /* settle the run; the connection is not its any more */
} HlFrameEnd;

static inline HlFrameEnd hl_owner_frame_end(HlReqOwner o, int over)
{
    switch (o) {
    case HL_OWNER_FREE:   return over ? HL_FRAME_SEND : HL_FRAME_HOLD;
    case HL_OWNER_OP:     return HL_FRAME_NOTHING;   /* its resume decides */
    case HL_OWNER_HOLDER: return over ? HL_FRAME_RELEASE : HL_FRAME_NOTHING;
    case HL_OWNER_RELEASING:
    case HL_OWNER_DONE:
    case HL_OWNER_GONE:   break;
    }
    return over ? HL_FRAME_RUN_ONLY : HL_FRAME_NOTHING;
}

/* The end of a frame that has the connection: if nothing took it, Keel sends
 * the response when the frame returns (FrameEnd in FREE). 1 = it does. */
static inline int hl_owner_frame_sends(HlReqOwner *o)
{ return o && *o == HL_OWNER_FREE ? hl_owner_send(o) : 0; }

/* Is something of this request suspended on the connection? */
static inline int hl_owner_suspended(HlReqOwner o)
{ return o == HL_OWNER_OP || o == HL_OWNER_HOLDER || o == HL_OWNER_RELEASING; }

/* May this request still touch its connection, body reader or response? */
static inline int hl_owner_has_conn(HlReqOwner o)
{ return o == HL_OWNER_FREE || o == HL_OWNER_OP || o == HL_OWNER_HOLDER; }

#endif /* HL_SHARED_REQ_OWNER_H */
