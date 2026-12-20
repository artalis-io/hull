/*
 * shared/due.h - finished responses waiting to be handed to Keel.
 * Design: docs/design/gateway_server_gaps.md D1b.2 rules 2-3; model:
 * docs/design/tla/EntryExit.tla (dl, Exit, ExitComplete, DrainNext,
 * SweepOne). Implementation: shared/async.c.
 *
 * Contract. A holder whose response is final (req_owner.h RELEASING) and
 * that became due outside a Keel frame of its own connection JOINS its
 * runtime's due list: the list is intrusive (a link in HlDue, a tail
 * pointer), so joining allocates nothing and is never refused. It is
 * COMPLETED - the request's life ends and Keel is handed the response - by
 * the one guarded completion function, called from an entry's exit, from
 * the holder's deadline, or from teardown. Completion is not delivery: Keel
 * then owns the transport on later loop ticks.
 *
 * The guarded function. It sets `completing`, unlinks each holder before
 * completing it (a completion may free it), and re-reads the list after
 * every completion, completing what is there in join order (FIFO) until the
 * list is empty: holders an earlier skipped or refused exit left, and
 * holders made due inside a completion (a resume run synchronously there),
 * are taken by the same call. Nothing is ever completed twice: a holder is
 * off the list before its completion runs, and every path that ends a
 * holder otherwise (hang-up, teardown) unlinks it first.
 *
 * The guards: an EXIT completes nothing when
 *   - it runs on the VM thread (the loop-side caller exits once the baton
 *     is back);
 *   - a Hull binding call is in progress (`bindings`): an op resumed
 *     synchronously inside one - its holders stay listed for the next exit,
 *     or their deadline (logged);
 *   - a completion is running (`completing`): the running guarded call's
 *     drain takes what the nested entry made due.
 * The guards, not the stack depth, make an exit outermost. The DEADLINE is
 * never refused: Keel sweeps it at the top of its loop, outside any binding
 * call and any completion, and has zeroed the deadline already (a strict
 * build stops if a guard is set there).
 *
 * The baton's holder only. SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_SHARED_DUE_H
#define HL_SHARED_DUE_H

struct HlVmThread;

typedef struct HlDue {
    void (*complete)(struct HlDue *self);   /* called off the list; may free the owner */
    struct HlDue *prev, *next;              /* the list's links, while linked */
    int linked;
} HlDue;

typedef struct HlDueList {
    HlDue *head, *tail;
    struct HlVmThread **vmt;         /* the runtime's VM thread, if it has one */
    /* Binding calls in progress: > 0 = app code is on the stack under us. */
    const int *bindings;
    /* The guarded function is running: an exit nested in it completes
     * nothing (its holders are the running call's drain's). */
    int completing;
    /* Completions made by the guarded call in progress (trace / tests). */
    unsigned last_count;
} HlDueList;

/* @p d joins the end of the list. Never refused; joining twice is a no-op. */
void hl_due_join(HlDueList *l, HlDue *d);
/* @p d leaves the list if it is on it (hang-up, teardown, destroy). */
void hl_due_unlink(HlDueList *l, HlDue *d);
static inline int hl_due_linked(const HlDue *d) { return d && d->linked; }
static inline int hl_due_empty(const HlDueList *l) { return !l || !l->head; }
/* The exit of an entry: the guarded completion of the whole list, unless a
 * guard refuses it (above). Touch nothing the entry owned after this.
 * @p l may be NULL. */
void hl_due_exit(HlDueList *l);
/* The holder's deadline (never refused): @p d first, if still linked, then
 * the rest of the list, through the same guarded function. */
void hl_due_complete_deadline(HlDueList *l, HlDue *d);

#endif /* HL_SHARED_DUE_H */
