/*
 * net_life.h - reach a request's response from wherever app code runs.
 *
 * Keel's authority contract (keel/async.h, "Three authorities"): a
 * request's storage - its response included - may be used inside a frame
 * that drives its connection; outside one, only through the connection the
 * pending suspension's token names (kl_async_conn), fetched again for each
 * use and never kept. A request parked waiting for its body has no
 * suspension, so nothing outside its frames may reach it.
 *
 * A script object (res, an SSE stream) keeps the pointer it was made with
 * only to compare: every method asks hl_life_response first, which answers
 * the pointer Keel's rule allows now, or NULL (fail closed).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_NET_LIFE_H
#define HL_NET_LIFE_H

#include "hull/net_backend.h"
#include "hull/shared/req_life.h"

#include <keel/http_connection.h>

/* @p frame_conn: the connection a Keel frame is driving now (the runtime's
 * frame_conn), NULL outside every request frame. */
static inline KlHttpResponse *hl_life_response(HlNetBackendCtx *net,
                                               const HlReqLife *l,
                                               const void *frame_conn,
                                               KlHttpResponse *kept)
{
    if (!l) return kept;                 /* not tracked: an in-process test request */
    if (!l->live) return NULL;
    /* A test.get request is only ever used inside the call that made it. */
    if (l->no_conn) return kept;
    /* Every request life is bound when it is made: one that was not is
     * refused, never trusted. Made with no connection (an in-process
     * dispatch): nothing outside the call can reach it either. */
    if (!l->bound) return NULL;
    if (!l->conn) return kept;
    /* Inside a Keel frame of the request, or a run nested in one. */
    if (frame_conn == l->conn) return kept;
    /* Outside its frames: only through the pending suspension's token. A
     * request parked waiting for its body has none. */
    if (!l->has_tok) return NULL;
    KlHttpConn *c = (KlHttpConn *)hl_net_tok_conn(net, &l->tok);
    KlHttpResponse *r = c ? kl_http_conn_response(c) : NULL;
    return r == kept ? r : NULL;
}

#endif /* HL_NET_LIFE_H */
