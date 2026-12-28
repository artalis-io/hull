/*
 * res_stream.h - res.stream() for the QuickJS runtime (res_stream.c).
 * The run-end hook (hl_js_res_stream_finish) is declared in internal.h,
 * with a weak default in http_weakstub.c.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_JS_RES_STREAM_H
#define HL_JS_RES_STREAM_H

#include "quickjs.h"
#include "hull/cap/res_stream.h"   /* HlResStreamHdr */

struct HlJS;
struct HlReqLife;
struct KlHttpResponse;
struct KlHttpRequest;

/* res.stream(): arm or adopt the request's holder, begin the stream on res
 * (the head goes out now) and return its object, or JS_EXCEPTION.
 * *attempted (may be NULL) is 1 once the head was attempted. */
JSValue hl_js_res_stream_open(JSContext *ctx, struct HlJS *js,
                              struct KlHttpResponse *res,
                              struct KlHttpRequest *req,
                              struct HlReqLife *life, int multipart, int status,
                              const HlResStreamHdr *hdrs, size_t nh,
                              int *attempted);
/* The refusals alone (busy, unsupported, not_owner, closed, already a
 * body): 0, or -1 with the exception thrown. Changes nothing. */
int hl_js_res_stream_precheck(JSContext *ctx, struct HlJS *js,
                              struct KlHttpResponse *res,
                              struct KlHttpRequest *req,
                              struct HlReqLife *life, int multipart);

#endif /* HL_JS_RES_STREAM_H */
