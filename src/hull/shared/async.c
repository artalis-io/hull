/*
 * hull_async.c - Runtime-agnostic async glue layer
 *
 * Implements HlAsyncCtx lifecycle and the KlAsyncOp callbacks that
 * bridge Keel primitives to Hull runtime continuations via the
 * HlAsyncCont vtable.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/shared/async.h"
#include "hull/utils/alloc.h"
#include "hull/net_backend.h"
#include <stddef.h>
#include <string.h>

/* ── Teardown list ────────────────────────────────────────────────── */

void hl_async_teardown_link(HlAsyncTeardown **list, HlAsyncTeardown *t)
{
    if (!list || !t || t->pprev) return;
    t->next = *list;
    if (t->next) t->next->pprev = &t->next;
    t->pprev = list;
    *list = t;
}

void hl_async_teardown_unlink(HlAsyncTeardown *t)
{
    if (!t || !t->pprev) return;
    *t->pprev = t->next;
    if (t->next) t->next->pprev = t->pprev;
    t->next = NULL;
    t->pprev = NULL;
}

void hl_async_teardown_run(HlAsyncTeardown **list, HlAsyncBackendCtx *loop)
{
    if (!list) return;
    while (*list) {
        HlAsyncTeardown *t = *list;
        hl_async_teardown_unlink(t);
        if (t->stop) t->stop(t, loop);
    }
}

int hl_async_teardown_run_owned(HlAsyncTeardown **list, HlAsyncBackendCtx *loop,
                                const void *owner)
{
    if (!list || !owner) return 0;
    int n = 0;
    /* Restart from the head after each stop: a stop may unlink (or free)
     * any other entry. Bounded by the entries linked: each stop unlinks
     * the one it was given. */
    for (;;) {
        HlAsyncTeardown *t = *list;
        while (t && t->owner != owner) t = t->next;
        if (!t) return n;
        hl_async_teardown_unlink(t);
        t->owner = NULL;
        if (t->stop) t->stop(t, loop);
        n++;
    }
}

int hl_async_teardown_disown(HlAsyncTeardown **list, const void *owner)
{
    if (!list || !owner) return 0;
    int n = 0;
    for (HlAsyncTeardown *t = *list; t; t = t->next)
        if (t->owner == owner) { t->owner = NULL; n++; }
    return n;
}

/* ── KlAsyncOp callbacks ──────────────────────────────────────────── */

/*
 * Called by kl_async_complete() when the async operation finishes.
 * Resumes the runtime handler via the cont vtable, then cleans up.
 */
/* Every path that retires a ctx ends here: its off-heap hold goes back
 * first (the VM is alive - teardown drains every op before it goes). */
static void hl_async_ctx_release(HlAsyncCtx *ctx)
{
    hl_offheap_drop(&ctx->hold);
    if (ctx->inflight && *ctx->inflight > 0)
        (*ctx->inflight)--;
    ctx->inflight = NULL;
    hl_alloc_free(ctx->alloc, ctx, sizeof(HlAsyncCtx));
}

static void hl_async_on_resume(KlAsyncOp *op, void *user_data)
{
    HlAsyncCtx *ctx = (HlAsyncCtx *)user_data;
    (void)op;
    hl_async_teardown_unlink(&ctx->track);

    /* Resume the runtime handler - it finalizes the response; Keel 3.x drives
     * the send itself after this returns (see HlAsyncCont.resume). */
    ctx->cont->resume(ctx->cont, ctx->driver);

    /* Clean up this async operation (always - even on re-yield,
     * because a new HlAsyncCtx was created by the yielding function) */
    if (ctx->free_driver && ctx->driver)
        ctx->free_driver(ctx->driver);
    ctx->cont->destroy(ctx->cont);
    hl_async_ctx_release(ctx);
}

/*
 * Called when the connection is closed while the handler is suspended,
 * or during server shutdown. Cancels the runtime handler without
 * invoking it, then cleans up.
 */
static void hl_async_on_cancel(KlAsyncOp *op, void *user_data)
{
    HlAsyncCtx *ctx = (HlAsyncCtx *)user_data;
    (void)op;
    hl_async_ctx_cancel(ctx);
}

/* ── Public API ───────────────────────────────────────────────────── */

HlAsyncCtx *hl_async_ctx_create(KlHttpServer *s, HlNetBackendCtx *net_ctx,
                                HlAllocator *alloc)
{
    /* Both may be NULL - detached callers don't need either field;
     * the actual loop is reached via the async backend ctx that the
     * caller's runtime carries separately. */

    HlAsyncCtx *ctx = hl_alloc_malloc(alloc, sizeof(HlAsyncCtx));
    if (!ctx) return NULL;

    memset(ctx, 0, sizeof(*ctx));
    ctx->server = s;
    ctx->net_ctx = net_ctx;
    ctx->alloc = alloc;

    /* Wire common callbacks - caller sets on_deadline (operation-specific) */
    ctx->op.on_resume = hl_async_on_resume;
    ctx->op.on_cancel = hl_async_on_cancel;
    ctx->op.user_data = ctx;

    return ctx;
}

void hl_async_ctx_free(HlAsyncCtx *ctx)
{
    if (!ctx) return;
    hl_async_teardown_unlink(&ctx->track);
    hl_async_ctx_release(ctx);
}

/* A runtime is shutting down with this detached op still pending. */
static void hl_async_ctx_teardown_stop(HlAsyncTeardown *t, HlAsyncBackendCtx *loop)
{
    HlAsyncCtx *ctx = (HlAsyncCtx *)(void *)((char *)t - offsetof(HlAsyncCtx, track));
    if (ctx->on_shutdown)
        ctx->on_shutdown(ctx, loop);   /* stop the driver: nothing fires later */
    hl_async_ctx_cancel(ctx);
}

void hl_async_ctx_track(HlAsyncCtx *ctx, HlAsyncTeardown **list)
{
    if (!ctx || !list) return;
    ctx->track.stop = hl_async_ctx_teardown_stop;
    hl_async_teardown_link(list, &ctx->track);
}

void hl_async_ctx_drop_unrun(HlAsyncCtx *ctx)
{
    if (!ctx) return;
    if (ctx->cont && !ctx->detached) {
        /* Still suspended on its connection: Keel unlinks the op and runs its
         * on_cancel, which releases the continuation and leaves the ctx. */
        hl_net_op_cancel(ctx->net_ctx, (HlSuspendOp *)&ctx->op);
    }
    if (ctx->cont) {
        ctx->cont->cancel(ctx->cont);
        ctx->cont->destroy(ctx->cont);
        ctx->cont = NULL;
    }
    hl_async_ctx_free(ctx);
}

void hl_async_on_deadline_sleep(KlAsyncOp *op, void *user_data)
{
    HlAsyncCtx *ctx = (HlAsyncCtx *)user_data;
    /* For sleep, deadline = "timer fired" = success. The attached
     * path routes through the net backend to revive the suspended
     * connection. CLI builds (HTTP=0) never reach here - connection-
     * less sleeps go through the detached-mode timer path in
     * runtime/{lua,js}/async.c. */
#ifdef HL_ENABLE_HTTP_SERVER
    hl_net_op_complete(ctx->net_ctx, (HlSuspendOp *)op);
#else
    (void)ctx;
    (void)op;
#endif
}

void hl_async_ctx_resume_detached(HlAsyncCtx *ctx)
{
    if (!ctx || !ctx->cont) return;
    hl_async_teardown_unlink(&ctx->track);

    ctx->cont->resume(ctx->cont, ctx->driver);

    if (ctx->free_driver && ctx->driver)
        ctx->free_driver(ctx->driver);
    ctx->cont->destroy(ctx->cont);
    hl_async_ctx_release(ctx);
}

void hl_async_ctx_cancel(HlAsyncCtx *ctx)
{
    if (!ctx) return;
    hl_async_teardown_unlink(&ctx->track);
    if (ctx->cont)
        ctx->cont->cancel(ctx->cont);

    if (ctx->free_driver && ctx->driver)
        ctx->free_driver(ctx->driver);
    if (ctx->cont)
        ctx->cont->destroy(ctx->cont);
    hl_async_ctx_release(ctx);
}

void hl_detached_timer_fire(void *user_data)
{
    HlAsyncCtx *ctx = (HlAsyncCtx *)user_data;
    hl_async_ctx_resume_detached(ctx);
}
