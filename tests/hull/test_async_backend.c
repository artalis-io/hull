/*
 * test_async_backend.c - End-to-end tests for the Keel-backed
 * HlAsyncBackend impl. Exercises init/free, timers, monotonic time,
 * op_suspend/op_complete, and the run/stop loop.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "utest.h"
#include "hull/shared/async_backend.h"

#include <string.h>
#include <unistd.h>

/* ── Fixture ────────────────────────────────────────────────────────── */

typedef struct {
    const HlAsyncBackend *be;
    HlAsyncBackendCtx    *ctx;
} Fixture;

static int fixture_init(Fixture *f)
{
    f->be = hl_async_backend();
    if (!f->be) return -1;
    return f->be->init(&f->ctx, NULL);
}

static void fixture_free(Fixture *f)
{
    if (f->be && f->ctx) f->be->free(f->ctx);
}

/* ── Lifecycle ─────────────────────────────────────────────────────── */

UTEST(async_backend, getter_returns_non_null)
{
    const HlAsyncBackend *be = hl_async_backend();
    ASSERT_NE(be, NULL);
    ASSERT_NE(be->name, NULL);
}

UTEST(async_backend, init_and_free)
{
    Fixture f;
    ASSERT_EQ(fixture_init(&f), 0);
    /* HlAsyncBackendCtx is opaque (forward-declared); cast to void* so
     * utest.h's __typeof__(x + 0) doesn't do pointer arithmetic on an
     * incomplete type (GCC -Werror). */
    ASSERT_NE((void *)f.ctx, (void *)NULL);
    fixture_free(&f);
}

UTEST(async_backend, name_is_keel)
{
    /* Keel's backend overrides the poll one only where Keel is linked. */
    const HlAsyncBackend *be = hl_async_backend();
#ifdef HL_ENABLE_HTTP_SERVER
    ASSERT_STREQ(be->name, "keel");
#else
    ASSERT_STREQ(be->name, "poll");
#endif
}

/* ── Time ──────────────────────────────────────────────────────────── */

UTEST(async_backend, monotonic_ms_is_monotonic)
{
    const HlAsyncBackend *be = hl_async_backend();
    uint64_t a = be->monotonic_ms();
    /* Tiny busy work to ensure clock advances. */
    for (volatile int i = 0; i < 100000; i++) {}
    uint64_t b = be->monotonic_ms();
    ASSERT_TRUE(b >= a);
}

/* ── Timers ────────────────────────────────────────────────────────── */

static int timer_fired;
static void on_timer(void *u) { (void)u; timer_fired = 1; }

UTEST(async_backend, timer_fires)
{
    Fixture f;
    ASSERT_EQ(fixture_init(&f), 0);

    timer_fired = 0;
    uint64_t h = f.be->timer_add(f.ctx, 10, on_timer, NULL);
    ASSERT_GT(h, (uint64_t)0);

    /* Drive the loop with a deadline-based stop predicate. */
    uint64_t start = f.be->monotonic_ms();
    while (!timer_fired && f.be->monotonic_ms() - start < 500) {
        /* run_until polls until the predicate returns 1 or stop is called */
        f.be->tick(f.ctx, 20);
        if (timer_fired) break;
    }
    ASSERT_EQ(timer_fired, 1);

    fixture_free(&f);
}

UTEST(async_backend, timer_cancel_prevents_fire)
{
    Fixture f;
    ASSERT_EQ(fixture_init(&f), 0);

    timer_fired = 0;
    uint64_t h = f.be->timer_add(f.ctx, 50, on_timer, NULL);
    ASSERT_GT(h, (uint64_t)0);
    f.be->timer_cancel(f.ctx, h);

    /* Wait twice as long as the original deadline; nothing should fire. */
    uint64_t start = f.be->monotonic_ms();
    while (f.be->monotonic_ms() - start < 120) {
        f.be->tick(f.ctx, 20);
    }
    ASSERT_EQ(timer_fired, 0);

    fixture_free(&f);
}

/* ── Async op suspend / complete ───────────────────────────────────── */

static int op_resumed;
static int op_deadlined;
static void on_resume(HlAsyncOp *op)   { (void)op; op_resumed = 1; }
static void on_deadline(HlAsyncOp *op) { (void)op; op_deadlined = 1; }

UTEST(async_backend, op_complete_fires_resume)
{
    Fixture f;
    ASSERT_EQ(fixture_init(&f), 0);

    op_resumed = 0; op_deadlined = 0;
    HlAsyncOp op = { .on_resume = on_resume, .on_deadline = on_deadline };
    ASSERT_EQ(f.be->op_suspend(f.ctx, &op), 0);

    f.be->op_complete(f.ctx, &op);

    uint64_t start = f.be->monotonic_ms();
    while (!op_resumed && f.be->monotonic_ms() - start < 200) {
        f.be->tick(f.ctx, 20);
    }
    ASSERT_EQ(op_resumed, 1);
    ASSERT_EQ(op_deadlined, 0);

    fixture_free(&f);
}

UTEST(async_backend, op_deadline_fires_when_not_completed)
{
    Fixture f;
    ASSERT_EQ(fixture_init(&f), 0);

    op_resumed = 0; op_deadlined = 0;
    uint64_t deadline = f.be->monotonic_ms() + 20;
    HlAsyncOp op = {
        .deadline_ms = deadline,
        .on_resume   = on_resume,
        .on_deadline = on_deadline,
    };
    ASSERT_EQ(f.be->op_suspend(f.ctx, &op), 0);

    uint64_t start = f.be->monotonic_ms();
    while (!op_deadlined && f.be->monotonic_ms() - start < 200) {
        f.be->tick(f.ctx, 20);
    }
    ASSERT_EQ(op_deadlined, 1);
    ASSERT_EQ(op_resumed, 0);

    fixture_free(&f);
}

/* ── Watchers: a refused add leaves nothing behind (Keel 0ce5fa18+) ─────
 *
 * Keel's watcher contract: an add for an fd not yet watched that fails
 * leaves no watcher and no backend registration. The Hull call sites
 * (async/keel.c, db_transport.c, smtp_transport.c, exec_broker.c,
 * main_signal.c) rely on it: they no longer close or drop on a refused add
 * to clear a leftover kqueue filter. A closed descriptor is refused by epoll
 * and kqueue; its number, reused for a new pipe, must then report only to
 * the new watcher. Keel's poll backend (the cosmo build, Hull's "keel" too)
 * accepts any fd - success means accepted, not that it can report - so the
 * test skips on an accepted add. It guards the contract the call sites rely
 * on; it does not reproduce a partial kqueue change (READ accepted, WRITE
 * refused), which needs fault injection inside Keel's own suite. */
static int refused_hits_old;
static int refused_hits_new;
static void refused_cb_old(int fd, unsigned ready, void *u) { (void)fd; (void)ready; (void)u; refused_hits_old++; }
static void refused_cb_new(int fd, unsigned ready, void *u) { (void)fd; (void)ready; (void)u; refused_hits_new++; }

UTEST(async_backend, refused_add_leaves_no_registration)
{
    Fixture f;
    ASSERT_EQ(fixture_init(&f), 0);
    int p[2];
    ASSERT_EQ(pipe(p), 0);
    int stale = p[0];
    close(p[0]);
    close(p[1]);
    refused_hits_old = refused_hits_new = 0;
    if (f.be->watcher_add(f.ctx, stale, HL_ASYNC_READ, refused_cb_old, NULL) == 0) {
        /* A backend that accepts any fd (poll): nothing refused to check. */
        f.be->watcher_del(f.ctx, stale);
        fixture_free(&f);
        return;
    }

    int q[2];
    ASSERT_EQ(pipe(q), 0);
    if (q[0] != stale) {                     /* the number was not reused: nothing to check */
        close(q[0]);
        close(q[1]);
        fixture_free(&f);
        return;
    }
    ASSERT_EQ(f.be->watcher_add(f.ctx, q[0], HL_ASYNC_READ, refused_cb_new, NULL), 0);
    ASSERT_EQ(write(q[1], "x", 1), 1);
    for (int i = 0; i < 20 && refused_hits_new == 0; i++)
        f.be->tick(f.ctx, 10);
    EXPECT_EQ(refused_hits_new, 1);
    EXPECT_EQ(refused_hits_old, 0);
    f.be->watcher_del(f.ctx, q[0]);
    close(q[0]);
    close(q[1]);
    fixture_free(&f);
}

UTEST_MAIN();
