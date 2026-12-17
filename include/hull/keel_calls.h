/*
 * keel_calls.h - Keel request calls whose refusal Hull must handle.
 *
 * kl_http_request_await_body and kl_http_request_send_response return -1
 * when Keel refuses them: a call from a frame that does not drive the
 * connection, a non-streaming route (await_body), a request already
 * released. Keel's contract for a refusal is "-1, nothing changed". Hull's
 * guards (the multipart park gates, the run tags) keep its own calls off
 * those paths, but a refusal ignored would leave a parked read waiting for
 * data Keel will never deliver, or a response never sent: the request hangs
 * until a deadline. So every call site checks the result through these
 * wrappers.
 *
 * Test builds only (`make HL_KEEL_REFUSE_TEST_HOOKS=1`): HULL_TEST_KEEL_REFUSE
 * = "await_body" or "send_response" makes every such call refuse, so the
 * handling is exercised end to end (tests/e2e_keel_refusals.sh). A release
 * build has no hook.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_KEEL_CALLS_H
#define HL_KEEL_CALLS_H

#include <keel/http_request.h>
#include <keel/http_server.h>

#include "log.h"

#ifdef HL_KEEL_REFUSE_TEST_HOOKS
#include <stdlib.h>
#include <string.h>
static inline int hl_keel_test_refuses(const char *what)
{
    const char *v = getenv("HULL_TEST_KEEL_REFUSE");
    return v && strcmp(v, what) == 0;
}
#endif

/* Ask Keel to keep reading a streaming request's body. 0, or -1 refused
 * (nothing changed: the caller must not wait for on_data). */
static inline int hl_kl_await_body(KlHttpRequest *req)
{
#ifdef HL_KEEL_REFUSE_TEST_HOOKS
    if (hl_keel_test_refuses("await_body")) return -1;
#endif
    return kl_http_request_await_body(req);
}

/* Tell Keel a suspended request's response is ready. 0, or -1 refused (the
 * response was not sent and cannot be from this frame). */
static inline int hl_kl_send_response(KlHttpRequest *req)
{
#ifdef HL_KEEL_REFUSE_TEST_HOOKS
    if (hl_keel_test_refuses("send_response")) return -1;
#endif
    return kl_http_request_send_response(req);
}

/* hl_kl_send_response for the sites that have nothing else to do on a
 * refusal: the response cannot be sent from this frame, so the request is
 * left to Keel's deadlines - say so once, naming the call site (a Hull
 * constant, never app text), instead of letting it hang silently. */
static inline int hl_kl_send_response_logged(KlHttpRequest *req,
                                             const char *where)
{
    int rc = hl_kl_send_response(req);
    if (rc != 0)
        log_error("[hull:c] %s: Keel refused to send the response (not a "
                  "frame that drives the connection, or the request is gone); "
                  "the request is left to its deadline", where);
    return rc;
}

#endif /* HL_KEEL_CALLS_H */
