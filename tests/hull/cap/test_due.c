/*
 * test_due.c - the due slot (shared/due.h, D1a "Release"): a finished
 * response is completed at most once, at an exit that is not re-entered,
 * not under a binding call, and never after a hang-up cleared it; a second
 * due holder in one entry is refused; a detached resume's exit completes
 * the holder its resume made due, after the ctx and continuation are gone.
 * A strict build stops on the second holder: there it is a death test.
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

typedef struct {
    HlDue       due;
    int         completed;
    HlDueSlot  *slot;        /* for nesting: a due set from inside a completion */
    HlDue      *nested;      /* made due inside this completion, if set */
    int         nested_exit; /* run an exit inside this completion */
} TDue;

static void t_complete(HlDue *d)
{
    TDue *t = (TDue *)d;
    t->completed++;
    if (t->nested) hl_due_set(t->slot, t->nested);
    if (t->nested_exit) hl_due_exit(t->slot);
}

static void t_init(TDue *t, HlDueSlot *s)
{
    memset(t, 0, sizeof *t);
    t->due.complete = t_complete;
    t->slot = s;
}

UTEST(due, exit_completes_once_and_empties_the_slot) {
    HlDueSlot s; memset(&s, 0, sizeof s);
    TDue a; t_init(&a, &s);
    ASSERT_EQ(1, hl_due_set(&s, &a.due));
    hl_due_exit(&s);
    ASSERT_EQ(1, a.completed);
    ASSERT_TRUE(s.due == NULL);
    hl_due_exit(&s);                       /* nothing left: no second completion */
    ASSERT_EQ(1, a.completed);
}

UTEST(due, empty_slot_and_null_are_no_ops) {
    HlDueSlot s; memset(&s, 0, sizeof s);
    hl_due_exit(&s);
    hl_due_exit(NULL);
    ASSERT_EQ(0, hl_due_set(NULL, NULL));
}

#ifndef HL_OWNER_STRICT
UTEST(due, second_holder_is_refused_and_left_for_its_deadline) {
    HlDueSlot s; memset(&s, 0, sizeof s);
    TDue a, b; t_init(&a, &s); t_init(&b, &s);
    ASSERT_EQ(1, hl_due_set(&s, &a.due));
    ASSERT_EQ(0, hl_due_set(&s, &b.due));
    hl_due_exit(&s);
    ASSERT_EQ(1, a.completed);
    ASSERT_EQ(0, b.completed);
}
#else
UTEST(due, second_holder_stops_a_strict_build) {
    pid_t pid = fork();
    ASSERT_TRUE(pid >= 0);
    if (pid == 0) {
        signal(SIGABRT, SIG_DFL);
        /* This abort is the expected one: kept out of the strict-abort log a
         * qualification run counts (HULL_OWNER_STRICT_LOG, opened at load). */
        if (hl_owner_fds_[0] >= 0) { close(hl_owner_fds_[0]); hl_owner_fds_[0] = -1; }
        HlDueSlot s; memset(&s, 0, sizeof s);
        TDue a, b; t_init(&a, &s); t_init(&b, &s);
        (void)hl_due_set(&s, &a.due);
        (void)hl_due_set(&s, &b.due);   /* must not return */
        _exit(0);
    }
    int st = 0;
    ASSERT_EQ(pid, waitpid(pid, &st, 0));
    ASSERT_TRUE(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT);
}
#endif

UTEST(due, hang_up_clears_and_nothing_completes_it) {
    HlDueSlot s; memset(&s, 0, sizeof s);
    TDue a, b; t_init(&a, &s); t_init(&b, &s);
    ASSERT_EQ(1, hl_due_set(&s, &a.due));
    hl_due_clear(&s, &b.due);              /* another's clear: no effect */
    ASSERT_TRUE(s.due == &a.due);
    hl_due_clear(&s, &a.due);              /* its own (hang-up, deadline) */
    hl_due_exit(&s);
    ASSERT_EQ(0, a.completed);
}

UTEST(due, no_completion_under_a_binding_call) {
    HlDueSlot s; memset(&s, 0, sizeof s);
    int depth = 1; s.bindings = &depth;
    TDue a; t_init(&a, &s);
    hl_due_set(&s, &a.due);
    hl_due_exit(&s);
    ASSERT_EQ(0, a.completed);
    ASSERT_TRUE(s.due == &a.due);          /* still due: the next exit takes it */
    depth = 0;
    hl_due_exit(&s);
    ASSERT_EQ(1, a.completed);
}

UTEST(due, exit_is_not_reentered_from_a_completion) {
    HlDueSlot s; memset(&s, 0, sizeof s);
    TDue a, b; t_init(&a, &s); t_init(&b, &s);
    a.nested = &b.due; a.nested_exit = 1;  /* b becomes due inside a's completion */
    hl_due_set(&s, &a.due);
    hl_due_exit(&s);
    ASSERT_EQ(1, a.completed);
    ASSERT_EQ(0, b.completed);             /* the nested exit completed nothing */
    ASSERT_TRUE(s.due == &b.due);          /* b is still due ... */
    ASSERT_EQ(0, s.completing);
    hl_due_exit(&s);                       /* ... and the next exit completes it */
    ASSERT_EQ(1, b.completed);
}

/* A detached resume's exit: the holder its resume made due is completed
 * after the ctx and continuation were destroyed. */
typedef struct { HlAsyncCont base; HlDueSlot *slot; TDue *make_due; int *destroyed; int *seen_at_destroy; } RCont;
static void r_resume(HlAsyncCont *self, void *driver)
{ (void)driver; RCont *c = (RCont *)self; hl_due_set(c->slot, &c->make_due->due); }
static void r_cancel(HlAsyncCont *self) { (void)self; }
static void r_destroy(HlAsyncCont *self)
{ RCont *c = (RCont *)self; *c->seen_at_destroy = c->make_due->completed; (*c->destroyed)++; free(c); }

UTEST(due, detached_resume_exit_completes_after_cleanup) {
    HlDueSlot s; memset(&s, 0, sizeof s);
    TDue a; t_init(&a, &s);
    int destroyed = 0, seen = -1;
    HlAsyncCtx *ctx = hl_async_ctx_create(NULL, NULL, NULL);
    RCont *c = calloc(1, sizeof *c);
    ASSERT_TRUE(ctx && c);
    c->base.resume = r_resume; c->base.cancel = r_cancel; c->base.destroy = r_destroy;
    c->base.due = &s; c->slot = &s; c->make_due = &a;
    c->destroyed = &destroyed; c->seen_at_destroy = &seen;
    ctx->cont = &c->base;
    ctx->detached = 1;
    hl_async_ctx_resume_detached(ctx);
    ASSERT_EQ(1, destroyed);
    ASSERT_EQ(0, seen);                    /* not yet completed while cleaning up */
    ASSERT_EQ(1, a.completed);             /* completed at the exit, after */
    ASSERT_TRUE(s.due == NULL);
}

UTEST_MAIN();
