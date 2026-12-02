/* Completing an async op on the Keel backend always defers, with or without
 * memory. A real KlAllocator that refuses to grow stands for the shortage.
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#include "utest.h"
#include "hull/async/keel.h"
#include "hull/shared/async_backend.h"
#include <keel/keel.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;
static void *a_malloc(void *c, size_t n) { (void)c; return g_fail ? NULL : malloc(n); }
static void *a_realloc(void *c, void *p, size_t o, size_t n) { (void)c; (void)o; return g_fail ? NULL : realloc(p, n); }
static void a_free(void *c, void *p, size_t n) { (void)c; (void)n; free(p); }

struct keel_oom { KlAllocator al; KlEventCtx ev; HlAsyncBackendCtx *ctx; HlAsyncOp op; int resumed, deadline; };
static int *g_resumed, *g_deadline;
static void on_resume(HlAsyncOp *op) { (void)op; (*g_resumed)++; }
static void on_deadline(HlAsyncOp *op) { (void)op; (*g_deadline)++; }
static void nop(void *u) { (void)u; }
#define BE (&hl_async_backend_keel)
extern const HlAsyncBackend hl_async_backend_keel;

UTEST_F_SETUP(keel_oom)
{
    struct keel_oom *f = utest_fixture;
    memset(f, 0, sizeof *f);
    g_fail = 0; g_resumed = &f->resumed; g_deadline = &f->deadline;
    f->al = (KlAllocator){ .malloc = a_malloc, .realloc = a_realloc, .free = a_free };
    ASSERT_EQ(0, kl_event_ctx_init(&f->ev, &f->al));
    f->ctx = hl_async_backend_keel_wrap(&f->ev);
    ASSERT_TRUE(f->ctx != NULL);
    f->op.on_resume = on_resume;
    f->op.on_deadline = on_deadline;
}
UTEST_F_TEARDOWN(keel_oom)
{
    struct keel_oom *f = utest_fixture;
    g_fail = 0;
    BE->op_cancel(f->ctx, &f->op);
    hl_async_backend_keel_unwrap(f->ctx);
    kl_event_ctx_free(&f->ev);
    ASSERT_TRUE(1);
}
/* Fill the heap to its capacity, so one more timer needs memory. */
static void fill(struct keel_oom *f)
{
    while (f->ev.timer_count < f->ev.timer_cap || f->ev.timer_cap == 0)
        (void)kl_timer_add(&f->ev, 1000000, nop, NULL);
}
UTEST_F(keel_oom, completing_never_resumes_inside_the_call)
{
    struct keel_oom *f = utest_fixture;
    ASSERT_EQ(0, BE->op_suspend(f->ctx, &f->op));
    fill(f);
    g_fail = 1;
    ASSERT_LT(kl_timer_add(&f->ev, 0, nop, NULL), 0);   /* the control */
    BE->op_complete(f->ctx, &f->op);
    ASSERT_EQ(0, f->resumed);
    (void)BE->tick(f->ctx, 0);
    ASSERT_EQ(1, f->resumed);                           /* and is not lost */
    BE->op_complete(f->ctx, &f->op);
    (void)BE->tick(f->ctx, 0);
    ASSERT_EQ(1, f->resumed);
}
/* A second completion before the first is delivered changes nothing: the one
 * queued can still be retracted, and is delivered once. */
UTEST_F(keel_oom, a_second_completion_is_ignored)
{
    struct keel_oom *f = utest_fixture;
    int n = f->ev.timer_count;
    ASSERT_EQ(0, BE->op_suspend(f->ctx, &f->op));
    BE->op_complete(f->ctx, &f->op);
    BE->op_complete(f->ctx, &f->op);
    BE->op_cancel(f->ctx, &f->op);
    ASSERT_EQ(n, f->ev.timer_count);
    (void)BE->tick(f->ctx, 0);
    ASSERT_EQ(0, f->resumed);
    ASSERT_EQ(0, BE->op_suspend(f->ctx, &f->op));
    fill(f);
    g_fail = 1;
    BE->op_complete(f->ctx, &f->op);
    BE->op_complete(f->ctx, &f->op);   /* no memory: must not lose the first */
    BE->op_cancel(f->ctx, &f->op);
    (void)BE->tick(f->ctx, 0);
    ASSERT_EQ(0, f->resumed);
}
static struct keel_oom *g_f;
static void resume_suspends_again(HlAsyncOp *op)
{
    if (++g_f->resumed == 1) g_f->deadline = BE->op_suspend(g_f->ctx, op);
}
UTEST_F(keel_oom, suspending_again_from_the_resume_has_its_own_reservation)
{
    struct keel_oom *f = utest_fixture;
    g_f = f;
    f->op.on_resume = resume_suspends_again;
    ASSERT_EQ(0, BE->op_suspend(f->ctx, &f->op));
    fill(f);
    g_fail = 1;                       /* its slot is the one just freed */
    BE->op_complete(f->ctx, &f->op);
    (void)BE->tick(f->ctx, 0);
    ASSERT_EQ(1, f->resumed);
    ASSERT_EQ(0, f->deadline);        /* suspended */
    ASSERT_EQ(f->ev.timer_cap, f->ev.timer_count);   /* the freed slot is taken */
    BE->op_complete(f->ctx, &f->op);
    ASSERT_EQ(1, f->resumed);
    (void)BE->tick(f->ctx, 0);
    ASSERT_EQ(2, f->resumed);
}
UTEST_F(keel_oom, an_orphaned_loop_resumes_nothing)
{
    struct keel_oom *f = utest_fixture;
    ASSERT_EQ(0, BE->op_suspend(f->ctx, &f->op));
    hl_async_backend_keel_orphan(f->ctx);
    BE->op_complete(f->ctx, &f->op);
    ASSERT_TRUE(f->op._backend_state == NULL);
    ASSERT_EQ(0, f->resumed);
}
UTEST_F(keel_oom, a_loop_orphaned_with_a_resume_queued_releases_it)
{
    struct keel_oom *f = utest_fixture;
    ASSERT_EQ(0, BE->op_suspend(f->ctx, &f->op));
    BE->op_complete(f->ctx, &f->op);
    hl_async_backend_keel_orphan(f->ctx);
    BE->op_complete(f->ctx, &f->op);
    ASSERT_TRUE(f->op._backend_state == NULL);
}
UTEST_F(keel_oom, a_loop_orphaned_while_suspended_is_cancelled)
{
    struct keel_oom *f = utest_fixture;
    ASSERT_EQ(0, BE->op_suspend(f->ctx, &f->op));
    hl_async_backend_keel_orphan(f->ctx);
    BE->op_cancel(f->ctx, &f->op);
    ASSERT_TRUE(f->op._backend_state == NULL);
}
/* The op lives in storage its owner frees from the callback (a stream the
 * resumed handler closes): the backend must not touch it afterwards. On the
 * heap, so ASan sees any later access. */
static int g_fired;
static void free_in_callback(HlAsyncOp *op) { g_fired++; free(op); }
static HlAsyncOp *heap_op(void)
{
    HlAsyncOp *op = calloc(1, sizeof *op);
    op->on_resume = free_in_callback;
    op->on_deadline = free_in_callback;
    return op;
}
UTEST_F(keel_oom, a_resume_may_free_its_op)
{
    struct keel_oom *f = utest_fixture;
    int n = f->ev.timer_count;
    g_fired = 0;
    HlAsyncOp *op = heap_op();
    ASSERT_EQ(0, BE->op_suspend(f->ctx, op));
    BE->op_complete(f->ctx, op);
    (void)BE->tick(f->ctx, 0);
    ASSERT_EQ(1, g_fired);
    ASSERT_EQ(n, f->ev.timer_count);
}
UTEST_F(keel_oom, a_deadline_may_free_its_op)
{
    struct keel_oom *f = utest_fixture;
    int n = f->ev.timer_count;
    g_fired = 0;
    HlAsyncOp *op = heap_op();
    op->deadline_ms = 1;                     /* past */
    ASSERT_EQ(0, BE->op_suspend(f->ctx, op));
    (void)BE->tick(f->ctx, 0);
    ASSERT_EQ(1, g_fired);
    ASSERT_EQ(n, f->ev.timer_count);
}
static void resuspend_then_free(HlAsyncOp *op)
{
    g_fired++;
    if (BE->op_suspend(g_f->ctx, op) == 0) BE->op_cancel(g_f->ctx, op);   /* live state, and a reservation */
    free(op);
}
UTEST_F(keel_oom, a_resume_may_suspend_cancel_and_free_its_op)
{
    struct keel_oom *f = utest_fixture;
    int n = f->ev.timer_count;
    g_f = f; g_fired = 0;
    HlAsyncOp *op = heap_op();
    op->on_resume = resuspend_then_free;
    ASSERT_EQ(0, BE->op_suspend(f->ctx, op));
    BE->op_complete(f->ctx, op);
    (void)BE->tick(f->ctx, 0);
    (void)BE->tick(f->ctx, 0);
    ASSERT_EQ(1, g_fired);
    ASSERT_EQ(n, f->ev.timer_count);
}
UTEST_F(keel_oom, suspending_without_memory_is_refused)
{
    struct keel_oom *f = utest_fixture;
    fill(f);
    g_fail = 1;
    ASSERT_NE(0, BE->op_suspend(f->ctx, &f->op));
    ASSERT_TRUE(f->op._backend_state == NULL);
}
UTEST_F(keel_oom, a_deadline_refused_gives_the_reservation_back)
{
    struct keel_oom *f = utest_fixture;
    fill(f);
    int64_t spare = kl_timer_add(&f->ev, 1000000, nop, NULL);   /* grows the heap */
    fill(f);
    ASSERT_EQ(0, kl_timer_cancel(&f->ev, spare));               /* one slot: the reservation's */
    int n = f->ev.timer_count;
    g_fail = 1;
    f->op.deadline_ms = kl_monotonic_ms() + 1000;
    ASSERT_NE(0, BE->op_suspend(f->ctx, &f->op));
    ASSERT_EQ(n, f->ev.timer_count);
}
UTEST_F(keel_oom, no_timer_is_left_behind)
{
    struct keel_oom *f = utest_fixture;
    int n = f->ev.timer_count;
    ASSERT_EQ(0, BE->op_suspend(f->ctx, &f->op));
    BE->op_complete(f->ctx, &f->op);
    (void)BE->tick(f->ctx, 0);
    ASSERT_EQ(n, f->ev.timer_count);
    ASSERT_EQ(0, BE->op_suspend(f->ctx, &f->op));
    BE->op_cancel(f->ctx, &f->op);
    ASSERT_EQ(n, f->ev.timer_count);
    ASSERT_EQ(0, BE->op_suspend(f->ctx, &f->op));
    BE->op_complete(f->ctx, &f->op);
    BE->op_cancel(f->ctx, &f->op);
    ASSERT_EQ(n, f->ev.timer_count);
    f->op.deadline_ms = 1;                              /* past */
    ASSERT_EQ(0, BE->op_suspend(f->ctx, &f->op));
    (void)BE->tick(f->ctx, 0);
    ASSERT_EQ(1, f->deadline);
    ASSERT_EQ(1, f->resumed);
    ASSERT_EQ(n, f->ev.timer_count);
}
UTEST_F(keel_oom, an_idle_reservation_never_fires)
{
    struct keel_oom *f = utest_fixture;
    ASSERT_EQ(0, BE->op_suspend(f->ctx, &f->op));
    for (int i = 0; i < 3; i++) (void)BE->tick(f->ctx, 1);
    ASSERT_EQ(0, f->resumed);
    ASSERT_EQ(1, f->ev.timer_count);
}
UTEST_MAIN()
