/*
 * req_signal.h - req.signal / req.state (QuickJS), runtime/js/req_signal.c.
 * Design: docs/design/gateway_server_gaps.md §3, D2.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_JS_REQ_SIGNAL_H
#define HL_JS_REQ_SIGNAL_H

#include "quickjs.h"

struct HlJS;
struct HlReqLife;

/* Install the §3 commit hook on a handler's life, and record its run tag
 * (call right after the run's budget was armed). */
void hl_js_req_life_arm(struct HlJS *js, struct HlReqLife *life);

/* Define req.signal and req.state on a handler's request object. 0, or -1
 * with an exception pending. */
int hl_js_req_signal_install(struct HlJS *js, JSValueConst js_req,
                             struct HlReqLife *life);

#endif /* HL_JS_REQ_SIGNAL_H */
