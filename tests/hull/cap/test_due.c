/*
 * test_due.c - the due list and its guarded completion (shared/due.h;
 * docs/design/gateway_server_gaps.md D1b.2 rules 2-3; EntryExit.tla).
 *
 * Named after the model's properties where one applies:
 *   Fifo          - the list is completed in join order;
 *   ListEmptied   - an unrefused exit, or a deadline's completion, leaves the
 *                   list empty, the exit's decision to drain included;
 *   OneCompletion - no completion starts while another runs (the nested exit
 *                   completes nothing; the running call's drain takes it);
 *   HullWork      - one guarded call completes its own holder plus one per
 *                   injected failure (a nested resume, a refused exit);
 *   Cancel        - a hang-up / teardown unlinks a holder: never completed.
 * A holder joins once, is never refused, and is completed at most once.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "utest.h"
#include "hull/shared/due.h"
#include "hull/shared/async.h"

#include <stdlib.h>
#include <string.h>
#ifdef HL_OWNER_STRICT
#include "hull/shared/req_owner.h"   /* hl_owner_fds_: the strict-abort log */
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

/* The completion order, across the holders of one test. */
static char g_order[32];
static int  g_n;

typedef struct TDue {
    HlDue        due;
    char         name;
    int          completed;
    HlDueList   *list;
    struct TDue *join_inside;    /* joins the list inside this completion */
    struct TDue *hangup_inside;  /* is hung up (unlinked) inside this completion */
    int          exit_inside;    /* an exit runs inside this completion */
    int          free_self;      /* the completion frees the holder (ASan) */
    int          completing_seen;
} TDue;

static void t_complete(HlDue *d)
{
    TDue *t = (TDue *)d;
    t->completed++;
    t->completing_seen = t->list->completing;
    if (g_n < (int)sizeof g_order - 1) g_order[g_n++] = t->name;
    g_order[g_n] = 0;
    if (t->join_inside) hl_due_join(t->list, &t->join_inside->due);
    if (t->hangup_inside) hl_due_unlink(t->list, &t->hangup_inside->due);
    if (t->exit_inside) hl_due_exit(t->list);
    if (t->free_self) { memset(t, 0xA5, sizeof *t); free(t); }
}

static void t_init(TDue *t, HlDueList *l, char name)
{
    memset(t, 0, sizeof *t);
    t->due.complete = t_complete;
    t->list = l;
    t->name = name;
}

static void reset_order(void) { g_n = 0; g_order[0] = 0; }

UTEST(due, fifo_and_list_emptied) {
    HlDueList l; memset(&l, 0, sizeof l); reset_order();
    TDue a, b, c; t_init(&a, &l, 'a'); t_init(&b, &l, 'b'); t_init(&c, &l, 'c');
    hl_due_join(&l, &a.due); hl_due_join(&l, &b.due); hl_due_join(&l, &c.due);
    ASSERT_TRUE(hl_due_linked(&b.due));
    hl_due_exit(&l);
    ASSERT_STREQ("abc", g_order);
    ASSERT_EQ(1, a.completed); ASSERT_EQ(1, b.completed); ASSERT_EQ(1, c.completed);
    ASSERT_TRUE(hl_due_empty(&l));
    ASSERT_TRUE(l.tail == NULL);
    ASSERT_EQ(0, l.completing);
    ASSERT_EQ(1, a.completing_seen);          /* completed inside the guarded call */
    hl_due_exit(&l);                          /* nothing left: no second completion */
    ASSERT_EQ(1, a.completed); ASSERT_EQ(1, c.completed);
}

UTEST(due, join_is_never_refused_and_once) {
    HlDueList l; memset(&l, 0, sizeof l); reset_order();
    TDue a, b; t_init(&a, &l, 'a'); t_init(&b, &l, 'b');
    hl_due_join(&l, &a.due);
    hl_due_join(&l, &b.due);                  /* a second holder: taken, not refused */
    hl_due_join(&l, &a.due);                  /* joining twice changes nothing */
    hl_due_exit(&l);
    ASSERT_STREQ("ab", g_order);
    ASSERT_EQ(1, a.completed);
}

UTEST(due, empty_and_null_are_noops) {
    HlDueList l; memset(&l, 0, sizeof l);
    hl_due_exit(&l);
    hl_due_exit(NULL);
    hl_due_join(NULL, NULL);
    hl_due_unlink(NULL, NULL);
    hl_due_complete_deadline(NULL, NULL);
    ASSERT_TRUE(hl_due_empty(&l));
}

UTEST(due, binding_guard_refuses_and_the_next_exit_takes_all) {
    HlDueList l; memset(&l, 0, sizeof l); reset_order();
    int depth = 1; l.bindings = &depth;
    TDue a, b; t_init(&a, &l, 'a'); t_init(&b, &l, 'b');
    hl_due_join(&l, &a.due);
    hl_due_exit(&l);                          /* refused: a stays listed */
    ASSERT_EQ(0, a.completed);
    ASSERT_TRUE(hl_due_linked(&a.due));
    depth = 0;
    hl_due_join(&l, &b.due);
    hl_due_exit(&l);                          /* an unrefused exit takes every holder */
    ASSERT_STREQ("ab", g_order);
    ASSERT_TRUE(hl_due_empty(&l));
    ASSERT_EQ(2u, l.last_count);              /* own + one left by a refused exit */
}

UTEST(due, nested_exit_completes_nothing_and_the_drain_takes_it) {
    HlDueList l; memset(&l, 0, sizeof l); reset_order();
    TDue a, b; t_init(&a, &l, 'a'); t_init(&b, &l, 'b');
    a.join_inside = &b; a.exit_inside = 1;   /* a resume run synchronously inside a's completion */
    hl_due_join(&l, &a.due);
    hl_due_exit(&l);
    ASSERT_STREQ("ab", g_order);              /* b after a, by the same call: no nesting */
    ASSERT_EQ(1, b.completing_seen);
    ASSERT_EQ(1, b.completed);
    ASSERT_TRUE(hl_due_empty(&l));
    ASSERT_EQ(0, l.completing);
    ASSERT_EQ(2u, l.last_count);              /* HullWork: own + one per injected failure */
}

UTEST(due, work_added_during_completion_goes_last) {
    HlDueList l; memset(&l, 0, sizeof l); reset_order();
    TDue a, b, c; t_init(&a, &l, 'a'); t_init(&b, &l, 'b'); t_init(&c, &l, 'c');
    a.join_inside = &c;
    hl_due_join(&l, &a.due); hl_due_join(&l, &b.due);
    hl_due_exit(&l);
    ASSERT_STREQ("abc", g_order);
    ASSERT_TRUE(hl_due_empty(&l));
}

UTEST(due, hangup_unlinks_and_order_survives) {
    HlDueList l; memset(&l, 0, sizeof l); reset_order();
    TDue a, b, c, d; t_init(&a, &l, 'a'); t_init(&b, &l, 'b'); t_init(&c, &l, 'c'); t_init(&d, &l, 'd');
    hl_due_join(&l, &a.due); hl_due_join(&l, &b.due); hl_due_join(&l, &c.due);
    hl_due_unlink(&l, &b.due);                /* middle */
    hl_due_unlink(&l, &c.due);                /* tail: the tail pointer moves back */
    hl_due_unlink(&l, &c.due);                /* twice: no effect */
    ASSERT_FALSE(hl_due_linked(&c.due));
    hl_due_join(&l, &d.due);                  /* appended after a, not after a stale tail */
    hl_due_exit(&l);
    ASSERT_STREQ("ad", g_order);
    ASSERT_EQ(0, b.completed); ASSERT_EQ(0, c.completed);
}

UTEST(due, hangup_inside_a_completion_is_not_completed) {
    HlDueList l; memset(&l, 0, sizeof l); reset_order();
    TDue a, b, c; t_init(&a, &l, 'a'); t_init(&b, &l, 'b'); t_init(&c, &l, 'c');
    a.hangup_inside = &b;
    hl_due_join(&l, &a.due); hl_due_join(&l, &b.due); hl_due_join(&l, &c.due);
    hl_due_exit(&l);
    ASSERT_STREQ("ac", g_order);
    ASSERT_EQ(0, b.completed);
}

UTEST(due, completion_may_free_the_holder) {
    HlDueList l; memset(&l, 0, sizeof l); reset_order();
    TDue *a = malloc(sizeof *a), *b = malloc(sizeof *b);
    ASSERT_TRUE(a && b);
    t_init(a, &l, 'a'); t_init(b, &l, 'b');
    a->free_self = 1; b->free_self = 1;
    hl_due_join(&l, &a->due); hl_due_join(&l, &b->due);
    hl_due_exit(&l);                          /* ASan: no read of a freed holder */
    ASSERT_STREQ("ab", g_order);
    ASSERT_TRUE(hl_due_empty(&l));
}

UTEST(due, deadline_completes_its_holder_first_then_drains) {
    HlDueList l; memset(&l, 0, sizeof l); reset_order();
    TDue a, b, c; t_init(&a, &l, 'a'); t_init(&b, &l, 'b'); t_init(&c, &l, 'c');
    hl_due_join(&l, &a.due); hl_due_join(&l, &b.due); hl_due_join(&l, &c.due);
    hl_due_complete_deadline(&l, &b.due);
    ASSERT_STREQ("bac", g_order);
    ASSERT_TRUE(hl_due_empty(&l));
    ASSERT_EQ(1, b.completing_seen);          /* the same guarded function */
    ASSERT_EQ(0, l.completing);
}

UTEST(due, deadline_drains_work_added_inside_it) {
    HlDueList l; memset(&l, 0, sizeof l); reset_order();
    TDue a, b; t_init(&a, &l, 'a'); t_init(&b, &l, 'b');
    a.join_inside = &b; a.exit_inside = 1;
    hl_due_join(&l, &a.due);
    hl_due_complete_deadline(&l, &a.due);
    ASSERT_STREQ("ab", g_order);
    ASSERT_TRUE(hl_due_empty(&l));
}

#ifdef HL_OWNER_STRICT
/* A6 / rule 3: a driving completion never starts inside another, and the
 * deadline never fires under one. A strict build stops (death tests). */
static int strict_child_aborts(void (*fn)(void))
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        signal(SIGABRT, SIG_DFL);
        /* The expected abort: kept out of the strict-abort log a
         * qualification run counts (HULL_OWNER_STRICT_LOG, opened at load). */
        if (hl_owner_fds_[0] >= 0) { close(hl_owner_fds_[0]); hl_owner_fds_[0] = -1; }
        fn();
        _exit(0);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return -1;
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT;
}
static HlDueList g_dl;
static TDue g_da, g_db;
static void deadline_inside_completion(void)
{
    memset(&g_dl, 0, sizeof g_dl);
    t_init(&g_da, &g_dl, 'a'); t_init(&g_db, &g_dl, 'b');
    hl_due_join(&g_dl, &g_da.due);
    hl_due_join(&g_dl, &g_db.due);
    g_dl.completing = 1;                      /* as inside a's completion */
    hl_due_complete_deadline(&g_dl, &g_db.due);   /* must not return */
}
static void deadline_under_a_binding(void)
{
    static int depth = 1;
    memset(&g_dl, 0, sizeof g_dl);
    g_dl.bindings = &depth;
    t_init(&g_da, &g_dl, 'a');
    hl_due_join(&g_dl, &g_da.due);
    hl_due_complete_deadline(&g_dl, &g_da.due);   /* must not return */
}
/* D1b.2 rule 8: a blocking primitive under Hull's completion code stops a
 * strict build; an entry nested in a completion runs unmarked. */
#include "hull/shared/completion_mark.h"
#include "hull/shared/dispatch_meter.h"   /* hl_meter_fsync */
static void fsync_complete(HlDue *d) { (void)d; (void)hl_meter_fsync(-1); }
static void fsync_under_the_mark(void)
{
    memset(&g_dl, 0, sizeof g_dl);
    HlDue d; memset(&d, 0, sizeof d); d.complete = fsync_complete;
    hl_due_join(&g_dl, &d);
    hl_due_exit(&g_dl);                        /* must not return */
}
static int g_nested_ran;
static void nested_entry_complete(HlDue *d)
{
    (void)d;
    int saved;
    HL_COMPLETION_ENTRY_SAVE(saved);           /* an entry Keel runs inside */
    (void)hl_meter_fsync(-1);                  /* its own work: unmarked */
    g_nested_ran = 1;
    HL_COMPLETION_ENTRY_RESTORE(saved);
}
UTEST(due, a_blocking_call_under_the_completion_mark_stops_a_strict_build) {
    ASSERT_EQ(1, strict_child_aborts(fsync_under_the_mark));
}
UTEST(due, an_entry_nested_in_a_completion_runs_unmarked) {
    HlDueList l; memset(&l, 0, sizeof l);
    HlDue d; memset(&d, 0, sizeof d); d.complete = nested_entry_complete;
    g_nested_ran = 0;
    hl_due_join(&l, &d);
    hl_due_exit(&l);
    ASSERT_EQ(1, g_nested_ran);
    ASSERT_EQ(0, *hl_completion_mark_ptr_());  /* restored, and cleared after */
}
UTEST(due, a_completion_inside_another_stops_a_strict_build) {
    ASSERT_EQ(1, strict_child_aborts(deadline_inside_completion));
}
UTEST(due, a_deadline_under_a_binding_stops_a_strict_build) {
    ASSERT_EQ(1, strict_child_aborts(deadline_under_a_binding));
}
#endif

#ifndef HL_OWNER_STRICT
/* A strict build stops on either (HL_OWNER_NEVER); a release build still
 * completes, since Keel zeroed the deadline: a refusal would lose it. */
UTEST(due, deadline_is_never_refused) {
    HlDueList l; memset(&l, 0, sizeof l); reset_order();
    int depth = 1; l.bindings = &depth;
    TDue a; t_init(&a, &l, 'a');
    hl_due_join(&l, &a.due);
    hl_due_complete_deadline(&l, &a.due);
    ASSERT_EQ(1, a.completed);
    TDue b; t_init(&b, &l, 'b');             /* not listed: completed alone */
    hl_due_complete_deadline(&l, &b.due);
    ASSERT_EQ(1, b.completed);
    ASSERT_TRUE(hl_due_empty(&l));
}
#endif

/* A detached resume's exit: the holder its resume made due is completed
 * after the ctx and continuation were destroyed, with the whole list. */
typedef struct { HlAsyncCont base; HlDueList *list; TDue *make_due; int *destroyed; int *seen_at_destroy; } RCont;
static void r_resume(HlAsyncCont *self, void *driver)
{ (void)driver; RCont *c = (RCont *)self; hl_due_join(c->list, &c->make_due->due); }
static void r_cancel(HlAsyncCont *self) { (void)self; }
static void r_destroy(HlAsyncCont *self)
{ RCont *c = (RCont *)self; *c->seen_at_destroy = c->make_due->completed; (*c->destroyed)++; free(c); }

UTEST(due, detached_resume_exit_completes_after_cleanup) {
    HlDueList l; memset(&l, 0, sizeof l); reset_order();
    TDue a, left; t_init(&a, &l, 'a'); t_init(&left, &l, 'l');
    hl_due_join(&l, &left.due);              /* left by an earlier refused exit */
    int destroyed = 0, seen = -1;
    HlAsyncCtx *ctx = hl_async_ctx_create(NULL, NULL, NULL);
    RCont *c = calloc(1, sizeof *c);
    ASSERT_TRUE(ctx && c);
    c->base.resume = r_resume; c->base.cancel = r_cancel; c->base.destroy = r_destroy;
    c->base.due = &l; c->list = &l; c->make_due = &a;
    c->destroyed = &destroyed; c->seen_at_destroy = &seen;
    ctx->cont = &c->base;
    ctx->detached = 1;
    hl_async_ctx_resume_detached(ctx);
    ASSERT_EQ(1, destroyed);
    ASSERT_EQ(0, seen);                       /* not yet completed while cleaning up */
    ASSERT_STREQ("la", g_order);              /* completed at the exit, in join order */
    ASSERT_TRUE(hl_due_empty(&l));
}

UTEST_MAIN();
