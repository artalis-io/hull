/*
 * keel_request.h - Keel's request-API state writers, refused while the
 * request's connection is suspended.
 *
 * kl_http_request_await_body and kl_http_request_send_response move a
 * connection into reading its body or sending its response. Keel 4.0 refuses
 * both while an async op has the connection suspended (they return -1 and
 * change nothing): the op owns the request until it completes. The vendored
 * Keel (3.6) returns void and writes the state unchecked, so a call made then
 * took the connection out from under the op: a suspended connection was put
 * back under the idle sweep (the op ended early), an answer went out behind
 * the op, or the body was read while the op was pending. These wrappers make
 * the same check here, before calling Keel, and report it: 0 when the call
 * was made, -1 when it was refused (nothing changed). A caller handles -1 by
 * failing what waited on the body, or by leaving the answer to the op that
 * holds the connection.
 *
 * When Hull vendors Keel 4.0, each wrapper returns Keel's own result instead
 * (`return kl_http_request_await_body(req);`): Keel then refuses every state
 * that is not handling a request, not only a suspension. The pre-check can
 * stay as a cheap first test; the callers already handle -1. When switching,
 * move the full refusal check before any mutation: hl_{js,lua}_http_resume_send
 * mark the response answered and end a streamed body before
 * hl_keel_send_response, so a refusal Keel 4.0 makes and this pre-check does
 * not (DRAINING, CLOSED, a released request) would arrive after those writes.
 * Test the request is still being handled (a 4.0 query, or the writer itself
 * called first) before them.
 *
 * HTTP side only: it pulls Keel's request header.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_SHARED_KEEL_REQUEST_H
#define HL_SHARED_KEEL_REQUEST_H

#include <keel/http_request.h>

#include "hull/net_backend.h"

/* 1 when an op has @p conn suspended in Keel now. */
static inline int hl_keel_conn_suspended(HlNetBackendCtx *net, KlHttpConn *conn)
{
    return net && conn && hl_net_op_holder(net, (HlReqHandle *)conn) != NULL;
}

/* kl_http_request_await_body, refused (-1, nothing changed) while @p conn is
 * suspended or there is no request. 0 when the connection now reads the body. */
static inline int hl_keel_await_body(HlNetBackendCtx *net, KlHttpConn *conn,
                                     const KlHttpRequest *req)
{
    if (!req || hl_keel_conn_suspended(net, conn)) return -1;
    kl_http_request_await_body(req);
    return 0;
}

/* kl_http_request_send_response, refused (-1, nothing changed) while @p conn
 * is suspended or there is no request. 0 when the connection now sends. */
static inline int hl_keel_send_response(HlNetBackendCtx *net, KlHttpConn *conn,
                                        const KlHttpRequest *req)
{
    if (!req || hl_keel_conn_suspended(net, conn)) return -1;
    kl_http_request_send_response(req);
    return 0;
}

#endif /* HL_SHARED_KEEL_REQUEST_H */
