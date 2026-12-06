/*
 * net/keel.c - HlNetBackend implementation backed by Keel.
 *
 * Implements the connection-bound async-op pair
 * (op_suspend / op_complete), which is enough to migrate every
 * existing kl_async_suspend / kl_async_complete caller off of Keel
 * symbols. The remaining vtable slots (server lifecycle, routing,
 * request/response accessors, SSE, WebSocket) stay NULL until each
 * call surface is migrated in follow-up commits.
 *
 * The keel backend treats its opaque vtable types as type-punning
 * facades:
 *   HlNetBackendCtx*   → struct kl_wrap (holds KlHttpServer + ownership flag)
 *   HlReqHandle*       → KlHttpConn*
 *   HlSuspendOp*       → KlAsyncOp* (the `op` of an HlAsyncCtx, whose
 *                        op_tok holds the pending suspension's token)
 *
 * Consumers never see those casts; they just pass the opaque
 * pointers through.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/net_backend.h"
#include "hull/net/keel.h"
#include "hull/shared/async.h"   /* HlAsyncCtx: the op's container, its token */
#include "keel/async.h"
#include "keel/http_server.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Every HlSuspendOp Hull hands this backend is the `op` of an HlAsyncCtx
 * (shared/async.h), and its pending suspension's token lives beside it. The
 * ctx carries a magic set at creation: an op that is not an HlAsyncCtx's has
 * no token storage, and is refused (NULL) rather than written past. */
static KlAsyncToken *op_token(HlSuspendOp *op)
{
    HlAsyncCtx *ctx = (HlAsyncCtx *)((char *)op - offsetof(HlAsyncCtx, op));
    return ctx->op_magic == HL_ASYNC_CTX_MAGIC ? &ctx->op_tok : NULL;
}

/* ── Opaque wrapper layout ─────────────────────────────────────────── */

/*
 * struct kl_wrap is what HlNetBackendCtx* actually points at. We don't
 * embed KlHttpServer because we don't own it - serve.c already owns the
 * server and lends us a pointer.
 */
struct kl_wrap {
    KlHttpServer *server;     /* borrowed; never freed here */
};

/* ── Vtable methods ────────────────────────────────────────────────── */

static int keel_op_suspend(HlNetBackendCtx *ctx, HlReqHandle *req, HlSuspendOp *op)
{
    if (!ctx || !req || !op) return -1;
    struct kl_wrap *w = (struct kl_wrap *)ctx;
    if (!w->server) return -1;
    KlAsyncToken *tok = op_token(op);
    if (!tok) return -1;
    return kl_async_suspend(w->server, (KlHttpConn *)req, (KlAsyncOp *)op, tok);
}

static void keel_op_complete(HlNetBackendCtx *ctx, HlSuspendOp *op)
{
    if (!ctx || !op) return;
    struct kl_wrap *w = (struct kl_wrap *)ctx;
    if (!w->server) return;
    KlAsyncToken *tok = op_token(op);
    /* -1: that suspension already ended (stale token); nothing changed. */
    if (tok) (void)kl_async_complete(w->server, *tok);
}

static void keel_op_cancel(HlNetBackendCtx *ctx, HlSuspendOp *op)
{
    if (!ctx || !op) return;
    struct kl_wrap *w = (struct kl_wrap *)ctx;
    if (!w->server) return;
    /* Idempotent per Keel's exactly-one-terminal contract: safe even if the op
     * already retired via kl_async_complete or a prior cancel. */
    KlAsyncToken *tok = op_token(op);
    if (tok) (void)kl_async_cancel(w->server, *tok);
}

/* Whether an op has the connection suspended now: Keel's public query (the
 * active-ops list it replaces walking is Keel's internal state). */
static int keel_op_held(HlNetBackendCtx *ctx, HlReqHandle *req)
{
    if (!ctx || !req) return 0;
    struct kl_wrap *w = (struct kl_wrap *)ctx;
    if (!w->server) return 0;
    return kl_async_suspended(w->server, (const KlHttpConn *)req);
}

/* ── Vtable + getter ───────────────────────────────────────────────── */

/*
 * The unmigrated slots are intentionally NULL. Adding a stub that
 * aborts would punish anyone who calls hl_net_backend()->server_init
 * after a build setting mismatch; the current contract is "if a slot
 * is NULL the surface isn't ready yet - keep using the direct path
 * for now." When a vtable method is wired in, its NULL goes away
 * here at the same time as its callers migrate.
 */
static const HlNetBackend keel_backend = {
    .name        = "keel",
    .op_suspend  = keel_op_suspend,
    .op_complete = keel_op_complete,
    .op_cancel   = keel_op_cancel,
    .op_held     = keel_op_held,
};

const HlNetBackend *hl_net_backend(void)
{
    return &keel_backend;
}

/* ── Convenience wrappers (declared in net_backend.h) ──────────────── */

int hl_net_op_suspend(HlNetBackendCtx *ctx, HlReqHandle *req, HlSuspendOp *op)
{
    return keel_op_suspend(ctx, req, op);
}

void hl_net_op_complete(HlNetBackendCtx *ctx, HlSuspendOp *op)
{
    keel_op_complete(ctx, op);
}

void hl_net_op_cancel(HlNetBackendCtx *ctx, HlSuspendOp *op)
{
    keel_op_cancel(ctx, op);
}

int hl_net_op_held(HlNetBackendCtx *ctx, HlReqHandle *req)
{
    return keel_op_held(ctx, req);
}

/* ── Wrap / unwrap ─────────────────────────────────────────────────── */

HlNetBackendCtx *hl_net_backend_keel_wrap(KlHttpServer *server)
{
    if (!server) return NULL;

    struct kl_wrap *w = (struct kl_wrap *)calloc(1, sizeof(*w));
    if (!w) return NULL;

    w->server = server;
    return (HlNetBackendCtx *)w;
}

void hl_net_backend_keel_unwrap(HlNetBackendCtx *ctx)
{
    if (!ctx) return;
    struct kl_wrap *w = (struct kl_wrap *)ctx;
    /* w->server is borrowed - don't touch it. */
    free(w);
}

void hl_net_backend_keel_orphan(HlNetBackendCtx *ctx)
{
    if (!ctx) return;
    ((struct kl_wrap *)ctx)->server = NULL;
}
