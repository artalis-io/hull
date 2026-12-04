/*
 * res_stream.h - res.stream() for the QuickJS runtime (res_stream.c):
 * opening a stream, and the hooks the dispatch / resume paths call at a
 * run's end and when the connection's holder changes.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_JS_RES_STREAM_H
#define HL_JS_RES_STREAM_H

#include "quickjs.h"

struct HlJS;
struct HlReqLife;
struct KlHttpResponse;
struct KlHttpRequest;

/* res.stream(): begin the stream on res (the head goes out now) and return
 * its object, or JS_EXCEPTION. */
JSValue hl_js_res_stream_open(JSContext *ctx, struct HlJS *js,
                              struct KlHttpResponse *res,
                              struct KlHttpRequest *req,
                              struct HlReqLife *life, int status);

/* 1 if the request has an open stream. */
int hl_js_res_stream_open_on(const struct HlReqLife *life);

/* 1 if the request's open stream holds its connection (its holder op is
 * suspended): the run's completion must not be deferred to a holder that
 * never resumes on its own. */
int hl_js_res_stream_holds(const struct HlReqLife *life);

/* The op that held the connection resumed and the run goes on: the open
 * stream takes the hold. 1 if the stream holds it now, 0 if there is no
 * open stream (or it could not). */
int hl_js_res_stream_take_hold(struct HlReqLife *life);

/* The run is over: end the open stream cleanly (ok) or fail it (the client
 * sees a truncated body), and release its holder. 1 if there was a stream. */
int hl_js_res_stream_finish(struct HlReqLife *life, int ok);

#endif /* HL_JS_RES_STREAM_H */
