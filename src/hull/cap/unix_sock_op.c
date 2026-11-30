/*
 * unix_sock_op.c - one unixSocket.exchange as an async op (both runtimes): the
 * exchange is the HlAsyncCtx's driver. See hull/cap/unix_sock.h.
 *
 * Kept apart from unix_sock.c so the exchange's unit test links without the
 * continuation layer.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/cap/unix_sock.h"
#include "hull/shared/async.h"
#include "hull/net_backend.h"

static void unix_op_free(void *driver)
{
    hl_unix_exchange_free(driver);
}

/* The exchange ended (from a watcher or a timer, on the loop): resume the
 * waiting run. The ctx frees the exchange (free_driver) after the resume. */
static void unix_op_done(HlUnixExchange *x, void *ud)
{
    (void)x;
    HlAsyncCtx *ctx = ud;
    if (ctx->detached) hl_async_ctx_resume_detached(ctx);
    else hl_net_op_complete(ctx->net_ctx, (HlSuspendOp *)&ctx->op);
}

int hl_unix_op_start(HlAsyncCtx *ctx, HlAsyncBackendCtx *loop,
                     const char *dial, const void *req, size_t req_len,
                     size_t max_bytes, uint32_t timeout_ms,
                     char *why, size_t why_size)
{
    HlUnixExchange *x = hl_unix_exchange_start(hl_async_backend(), loop, dial, req,
                                               req_len, max_bytes, timeout_ms,
                                               unix_op_done, ctx, why, why_size);
    if (!x) return -1;
    ctx->driver = x;
    ctx->free_driver = unix_op_free;
    /* The exchange keeps its own deadline (one backend timer, attached or
     * detached), so the ctx's op carries none. */
    ctx->op.deadline_ms = 0;
    return 0;
}
