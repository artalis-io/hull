/*
 * shared/due.h - a finished response waiting to be handed to Keel.
 * Design: docs/design/gateway_server_gaps.md D1a "Release"; model:
 * docs/design/tla/EntryExit.tla. Implementation: shared/async.c.
 *
 * Contract. A holder whose response is final (req_owner.h RELEASING) takes
 * its runtime's slot, and its op's deadline is set as the fallback. It is
 * COMPLETED - the request's life ends and Keel is handed the response - at
 * the exit of the outermost Hull entry, or by that deadline if no exit took
 * it. Completion is not delivery: Keel then owns the transport (partial
 * writes, TLS segments, backpressure) on later loop ticks, and a shutdown
 * follows the configured drain policy (0 = pending output is not waited for).
 *
 * Where the exit runs. A holder becomes due only at the end of a detached JS
 * resume, and every detached resume ends in hl_async_ctx_resume_detached,
 * whose last statement is the exit (the op's ctx and continuation already
 * freed). On the VM thread (--vm-thread: hull.sleep's timer resumes there)
 * the exit does nothing, and the loop-side caller exits once the baton is
 * back (js_sleep_timer_fire).
 *
 * The guards, and what they see. The exit does nothing (the holder waits for
 * its deadline, with a WARN) when:
 *   - it runs on the VM thread (above: the loop-side exit follows);
 *   - a Hull binding call is in progress (`bindings`, the runtime's count of
 *     binding calls; it does not see C reached from QuickJS otherwise - a
 *     finalizer, the module loader, the interrupt handler - from none of
 *     which a detached resume is reached);
 *   - a completion is running (`completing`): the exit is not re-entered.
 *     No holder can become due inside a completion in Commit A (Keel does not
 *     redispatch from it); Commit B must provide timely completion for one
 *     that can (D1a "Commit B prerequisites").
 * One slot: a second due holder in one entry cannot happen (D1a "Several
 * holders in one entry"); if it did, hl_due_set refuses it and it waits for
 * its deadline (a strict build stops).
 *
 * The baton's holder only. SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_SHARED_DUE_H
#define HL_SHARED_DUE_H

struct HlVmThread;

typedef struct HlDue {
    void (*complete)(struct HlDue *self);   /* called off the slot; may free the owner */
} HlDue;

typedef struct HlDueSlot {
    HlDue *due;
    struct HlVmThread **vmt;         /* the runtime's VM thread, if it has one */
    /* Binding calls in progress: > 0 = app code is on the stack under us. */
    const int *bindings;
    /* A completion is running: an exit nested in it (Keel may serve the
     * connection's next request from inside it) completes nothing; its
     * holder is left to its deadline (D1a: the exit is not re-entered). */
    int completing;
} HlDueSlot;

/* 1: @p d is in the slot; 0: the slot was taken (d waits for its deadline). */
int hl_due_set(HlDueSlot *s, HlDue *d);
void hl_due_clear(HlDueSlot *s, const HlDue *d);   /* no-op for another's */
/* The exit of an entry. Does nothing on the VM thread, or under a binding call
 * (an op that app code completed may resume inside it). Touch nothing the
 * entry owned after this. @p s may be NULL. */
void hl_due_exit(HlDueSlot *s);

#endif /* HL_SHARED_DUE_H */
