/*
 * shared/due.h - a finished response waiting to be handed to Keel.
 * Design: docs/design/gateway_server_gaps.md D1a "Release"; model:
 * docs/design/tla/EntryExit.tla. Implementation: shared/async.c.
 *
 * A holder whose response is final (req_owner.h RELEASING) takes its runtime's
 * slot, and its op's deadline is set as the fallback. It is completed at the
 * EXIT of the outermost Hull entry - on the loop thread, no VM code and no op
 * cleanup on the stack - or by that deadline. Each empties the slot first, and
 * so does a hang-up, so neither can use a freed holder. One slot: a second
 * holder in one entry is its deadline's.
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

void hl_due_set(HlDueSlot *s, HlDue *d);
void hl_due_clear(HlDueSlot *s, const HlDue *d);   /* no-op for another's */
/* The exit of an entry. Does nothing on the VM thread, or under a binding call
 * (an op that app code completed may resume inside it). Touch nothing the
 * entry owned after this. @p s may be NULL. */
void hl_due_exit(HlDueSlot *s);

#endif /* HL_SHARED_DUE_H */
