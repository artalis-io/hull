/*
 * res_stream.c - res.stream(): a streamed response on any route (QuickJS).
 * Design: docs/design/gateway_server_gaps.md D1 and §3 (early close).
 *
 *   const s = res.stream({ status, headers });   // the head goes out now
 *   await s.write(bytes);    await s.event(name, data, id);    await s.comment(text);
 *   s.close();               // true: this call ended it
 *
 * The transport half is cap/res_stream.c (bounded writes, the writable edge,
 * one terminal state). Here: the JS object, the request's HOLDER (an op that
 * keeps the connection suspended while the run waits on anything else, so
 * every other op of the request runs detached), the parked write (a Hull op
 * resumed from a 0 ms timer, never inline from Keel's writable edge), and
 * the run-end hooks async.c / dispatch.c call.
 *
 * One record per stream, refcounted: the JS object, the holder's
 * continuation and a parked write's ctx each hold a reference.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "internal.h"
#include "mod_buffer.h"
#include "refusal.h"
#include "db_wait.h"
#include "res_stream.h"

#include "hull/cap/res_stream.h"
#include "hull/cap/sse_format.h"
#include "hull/cap/vm_thread.h"
#include "hull/http_feature.h"
#include "hull/net_backend.h"
#include "hull/shared/async.h"
#include "hull/shared/async_backend.h"
#include "hull/shared/offheap.h"
#include "hull/shared/req_life.h"
#include "hull/shared/work_charge.h"
#include "hull/utils/alloc.h"

#include <keel/async.h>
#include <keel/http_connection.h>
#include <keel/http_request.h>
#include <keel/http_response.h>

#include <string.h>

/* ── The record ────────────────────────────────────────────────────── */

typedef struct HlJsResStream {
    HlResStream    core;
    HlJS          *js;
    HlReqLife     *life;        /* ref held */
    KlHttpConn    *conn;        /* NULL in capture mode (no connection) */
    KlHttpRequest *req;
    int            refs;
    /* The holder: suspends the connection while the stream is open. NULL
     * when not suspended (not yet: another op held the connection when the
     * stream opened - it takes over when that op resumes; or no more: the
     * stream ended / the client went away). */
    HlAsyncCtx    *holder;
    /* The parked write: its ctx, the off-heap hold of its copy, the result
     * the 0 ms wake hands back, and the wake timer's id (0 = none). */
    HlAsyncCtx    *wctx;
    HlOffheapHold  whold;
    HlRsWrite      wresult;
    uint64_t       wake_id;
    /* The holder's deferred completion (a 0 ms timer, id or 0): never
     * completed synchronously from app code or mid-resume, where Keel would
     * drive the send - and over TLS dispatch the client's next request - from
     * a frame that is not driving the connection (review finding 2). */
    uint64_t       release_id;
} HlJsResStream;

static void rec_release(HlJsResStream *r)
{
    if (!r || --r->refs > 0) return;
    hl_res_stream_release(&r->core);
    hl_offheap_drop(&r->whold);
    hl_req_life_release(r->life);
    hl_alloc_free(r->js->base.alloc, r, sizeof *r);
}

/* The stream is no longer the request's open stream (terminal). The life
 * held a reference while it was: 1 when this call unlinked it, and the
 * caller drops that reference (rec_release) once it is done with r. */
static int rec_detach_life(HlJsResStream *r)
{
    if (!r->life || r->life->stream != r) return 0;
    r->life->stream = NULL;
    if (r->life->on_kill_ud == r) {
        r->life->on_kill = NULL;
        r->life->on_kill_ud = NULL;
    }
    return 1;
}

/* ── The holder ────────────────────────────────────────────────────── */

typedef struct {
    HlAsyncCont    base;
    HlJsResStream *rec;     /* ref held */
    int            send;    /* resume: 1 = drive the send (clean end), 0 = let Keel close */
} HlJsStreamHoldCont;

static void holder_resume(HlAsyncCont *self, void *driver)
{
    (void)driver;
    HlJsStreamHoldCont *h = (HlJsStreamHoldCont *)self;
    HlJsResStream *r = h->rec;
    r->holder = NULL;
    if (r->life) r->life->held = 0;
#ifdef HL_ENABLE_HTTP_SERVER
    /* Completed by the stream's end (§3): a clean end transitions the
     * connection to SENDING (the terminating chunk went to Keel at
     * hl_res_stream_end); a failed one (stream_error) is left to Keel's
     * post-resume default, which closes it with no clean end. */
    if (r->conn) {
        if (h->send)
            hl_js_http_resume_send(r->js, r->conn, r->req);
        else
            hl_js_res_answered(r->js, kl_http_conn_response(r->conn));
    }
#endif
}

static void holder_cancel(HlAsyncCont *self)
{
    HlJsStreamHoldCont *h = (HlJsStreamHoldCont *)self;
    HlJsResStream *r = h->rec;
    /* The client went away while the stream held the connection (Keel's
     * on_cancel: no write to the response). The stream retires (a parked
     * write is cut short and resumed from a 0 ms timer), the request ends. */
    r->holder = NULL;
    if (r->life) r->life->held = 0;
    if (r->release_id && r->js->base.async_ctx)
        hl_async_backend()->timer_cancel(r->js->base.async_ctx, r->release_id);
    int timer_ref = r->release_id != 0;
    r->release_id = 0;
    hl_res_base_forget_conn(&r->js->res_bases, r->conn);
    /* A hangup after the stream ended (close(), its release still pending)
     * is not an abort (§3): the response is complete and the run goes on. */
    int was_open = r->core.state == HL_RS_OPEN;
    hl_res_stream_retire(&r->core);
    int linked = rec_detach_life(r);
    if (was_open) {
        hl_js_req_commit_hangup(r->js, r->life);   /* §3: the client hung up */
        hl_req_life_kill(r->life);
    }
    if (linked) rec_release(r);   /* the life's reference (the holder keeps its own) */
    if (timer_ref) rec_release(r);   /* the release timer's */
}

static void holder_destroy(HlAsyncCont *self)
{
    HlJsStreamHoldCont *h = (HlJsStreamHoldCont *)self;
    HlAllocator *alloc = h->rec->js->base.alloc;
    rec_release(h->rec);
    hl_alloc_free(alloc, h, sizeof *h);
}

/* Suspend the connection with the stream's holder. 0, or -1 (not held). */
static int holder_arm(HlJsResStream *r)
{
    if (r->holder || !r->conn || r->core.state != HL_RS_OPEN || !r->life ||
        !hl_req_life_live(r->life) || r->life->held)
        return -1;
    HlJS *js = r->js;
    HlAsyncCtx *actx = hl_async_ctx_create(js->server, js->base.net_ctx,
                                           js->base.alloc);
    if (!actx) return -1;
    HlJsStreamHoldCont *h = hl_alloc_malloc(js->base.alloc, sizeof *h);
    if (!h) {
        hl_async_ctx_free(actx);
        return -1;
    }
    memset(h, 0, sizeof *h);
    h->base.resume  = holder_resume;
    h->base.cancel  = holder_cancel;
    h->base.destroy = holder_destroy;
    h->rec = r;
    h->send = 1;
    r->refs++;
    actx->cont = &h->base;
    if (hl_net_op_suspend(js->base.net_ctx, (HlReqHandle *)r->conn,
                          (HlSuspendOp *)&actx->op) < 0) {
        holder_destroy(&h->base);
        hl_async_ctx_free(actx);
        return -1;
    }
    r->holder = actx;
    r->life->held = 1;
    return 0;
}

/* The deferred completion: on a loop turn of its own, outside any frame or
 * run (Keel may go on to serve the client's next request from inside it). */
static void holder_release_fire(void *ud)
{
    HlJsResStream *r = (HlJsResStream *)ud;
    r->release_id = 0;
    HlAsyncCtx *actx = r->holder;
    if (actx)
        hl_net_op_complete(r->js->base.net_ctx, (HlSuspendOp *)&actx->op);
    rec_release(r);   /* the timer's */
}

/* Complete the holder - the stream is terminal; send: drive the send - from
 * a 0 ms timer, never inline. Until it fires the connection stays
 * suspended; a client hanging up meanwhile cancels the holder (and the
 * timer) instead. */
static void holder_release(HlJsResStream *r, int send)
{
    HlAsyncCtx *actx = r->holder;
    if (!actx) return;
    ((HlJsStreamHoldCont *)actx->cont)->send = send;
    if (r->release_id) return;
    if (r->js->base.async_ctx) {
        r->release_id = hl_async_backend()->timer_add(r->js->base.async_ctx, 0,
                                                      holder_release_fire, r);
        if (r->release_id) { r->refs++; return; }
    }
    /* No loop (cannot happen while a holder is suspended): inline. */
    hl_net_op_complete(r->js->base.net_ctx, (HlSuspendOp *)&actx->op);
}

/* The client went away while ANOTHER op held the connection (its cancel
 * killed the life): the stream retires. Called from hl_req_life_kill. */
static void on_life_kill(void *ud)
{
    HlJsResStream *r = (HlJsResStream *)ud;
    int linked = rec_detach_life(r);
    hl_res_stream_retire(&r->core);
    if (linked) rec_release(r);   /* the life's reference */
}

/* ── The parked write ──────────────────────────────────────────────── */

extern HlAsyncCont *hl_js_async_cont_create(HlJS *js, JSValue resolve,
                                            JSValue reject, HlAllocator *alloc,
                                            JSValue (*push_result)(JSContext *, void *));

/* A parked write's driver: the stream, and the ctx it belongs to. The ctx's
 * driver is freed AFTER its continuation resumed - and that resume may
 * already have parked the next write - so it clears the stream's wctx only
 * when that is still its own. */
typedef struct {
    HlJsResStream *rec;   /* ref held */
    HlAsyncCtx    *actx;
} HlJsResWrite;

static JSValue write_push_result(JSContext *ctx, void *driver)
{
    HlJsResStream *r = driver ? ((HlJsResWrite *)driver)->rec : NULL;
    if (r && r->wresult == HL_RS_W_DONE) return JS_UNDEFINED;
    JS_ThrowTypeError(ctx, "res.stream: the stream is closed");
    return hl_js_refusal_tag(ctx, "closed");
}

static void write_free_driver(void *driver)
{
    HlJsResWrite *w = (HlJsResWrite *)driver;
    HlJsResStream *r = w->rec;
    if (r->wctx == w->actx) r->wctx = NULL;
    hl_alloc_free(r->js->base.alloc, w, sizeof *w);
    rec_release(r);
}

static void write_on_shutdown(HlAsyncCtx *ctx, HlAsyncBackendCtx *loop)
{
    HlJsResStream *r = ctx->driver ? ((HlJsResWrite *)ctx->driver)->rec : NULL;
    if (r && r->wake_id && loop)
        hl_async_backend()->timer_cancel(loop, r->wake_id);
    if (r) r->wake_id = 0;
}

static void write_wake_impl(void *ud);
typedef struct { void *ud; } WakeArgs;
static void write_wake_vmt_job(void *ud) { write_wake_impl(((WakeArgs *)ud)->ud); }

/* The wake: resume the parked write's continuation on a loop turn of its
 * own (CLAUDE.md "A binding never resumes another coroutine's wait
 * inline"). */
static void write_wake(void *ud)
{
    HlJsResStream *r = (HlJsResStream *)ud;
    HlVmThread *vmt = r->js->base.vm_thread;
    if (vmt && !hl_vmt_on_vm_thread(vmt)) {
        WakeArgs a = { ud };
        (void)hl_vmt_run(vmt, write_wake_vmt_job, &a, NULL, NULL);
        return;
    }
    write_wake_impl(ud);
}

static void write_wake_impl(void *ud)
{
    HlJsResStream *r = (HlJsResStream *)ud;
    r->wake_id = 0;
    HlAsyncCtx *actx = r->wctx;
    if (!actx) return;
    hl_async_ctx_resume_detached(actx);   /* push_result reads wresult */
}

/* cap/res_stream.c: the parked write finished (Keel's writable edge, or the
 * stream was cut short). Never resumes here: a 0 ms timer does. */
static void write_done(HlResStream *s, HlRsWrite result, void *ud)
{
    (void)s;
    HlJsResStream *r = (HlJsResStream *)ud;
    r->wresult = result;
    hl_offheap_drop(&r->whold);   /* the copy is freed */
    if (!r->wctx || r->wake_id || !r->js->base.async_ctx) return;
    r->wake_id = hl_async_backend()->timer_add(r->js->base.async_ctx, 0,
                                               write_wake, r);
    /* No timer: the ctx is tracked, and teardown cancels it. */
}

/* ── JS class ──────────────────────────────────────────────────────── */

static JSClassID js_res_stream_class_id;

static HlJsResStream *get_rec(JSContext *ctx, JSValueConst this_val)
{
    HlJsResStream *r = JS_GetOpaque(this_val, js_res_stream_class_id);
    if (!r) JS_ThrowTypeError(ctx, "res.stream: not a stream object");
    return r;
}

static JSValue closed_error(JSContext *ctx)
{
    JS_ThrowTypeError(ctx, "res.stream: the stream is closed");
    return hl_js_refusal_tag(ctx, "closed");
}

/* Admit buf (owned, len bytes, already charged and held on whold). Returns
 * a promise: resolved now (accepted), rejected now (closed), or settled by
 * the parked write's wake. */
static JSValue rec_write(JSContext *ctx, HlJsResStream *r, char *buf, size_t len,
                         const char *what)
{
    HlJS *js = r->js;
    r->wresult = HL_RS_W_PARKED;
    HlRsWrite w = hl_res_stream_write(&r->core, buf, len, write_done, r);
    if (w == HL_RS_W_BUSY) {
        free(buf);
        hl_offheap_drop(&r->whold);
        JS_ThrowTypeError(ctx, "%s: another write on this stream is in progress "
                          "(await each write)", what);
        return hl_js_refusal_tag(ctx, HL_REFUSAL_BUSY);
    }
    if (w != HL_RS_W_PARKED) {
        hl_offheap_drop(&r->whold);
        JSValue funcs[2];
        JSValue p = JS_NewPromiseCapability(ctx, funcs);
        if (JS_IsException(p)) return p;
        if (w == HL_RS_W_DONE) {
            JSValue rr = JS_Call(ctx, funcs[0], JS_UNDEFINED, 0, NULL);
            JS_FreeValue(ctx, rr);
        } else {
            JSValue err = closed_error(ctx);
            (void)err;
            JSValue exc = JS_GetException(ctx);
            JSValue rr = JS_Call(ctx, funcs[1], JS_UNDEFINED, 1, &exc);
            JS_FreeValue(ctx, rr);
            JS_FreeValue(ctx, exc);
        }
        JS_FreeValue(ctx, funcs[0]);
        JS_FreeValue(ctx, funcs[1]);
        return p;
    }
    /* Parked on the writable edge: a Hull op of the request, detached (the
     * stream's holder, or the op that holds the connection until the
     * holder takes over, keeps it suspended). */
    HlAsyncCtx *actx = hl_async_ctx_create(js->server, js->base.net_ctx,
                                           js->base.alloc);
    JSValue funcs[2];
    JSValue promise = actx ? JS_NewPromiseCapability(ctx, funcs) : JS_EXCEPTION;
    HlAsyncCont *cont = NULL;
    if (!JS_IsException(promise)) {
        cont = hl_js_async_cont_create(js, funcs[0], funcs[1], js->base.alloc,
                                       write_push_result);
        if (!cont) {
            JS_FreeValue(ctx, funcs[0]);
            JS_FreeValue(ctx, funcs[1]);
        }
    }
    if (!cont || hl_js_cont_suspend_conn(cont)) {
        /* Out of memory, or the write would hold the connection (nothing
         * else does - cannot happen while the stream is open): the stream
         * fails, so the client sees the body cut short. */
        if (cont) cont->destroy(cont);
        if (actx) hl_async_ctx_free(actx);
        if (!JS_IsException(promise)) JS_FreeValue(ctx, promise);
        hl_res_stream_fail(&r->core);   /* cuts the write: write_done(CLOSED) */
        return JS_ThrowInternalError(ctx, "%s: cannot wait for the client", what);
    }
    HlJsResWrite *wd = hl_alloc_malloc(js->base.alloc, sizeof *wd);
    if (!wd) {
        cont->destroy(cont);
        hl_async_ctx_free(actx);
        JS_FreeValue(ctx, promise);
        hl_res_stream_fail(&r->core);
        return JS_ThrowInternalError(ctx, "%s: cannot wait for the client", what);
    }
    wd->rec = r;
    wd->actx = actx;
    actx->cont = cont;
    actx->driver = wd;
    actx->free_driver = write_free_driver;
    actx->detached = 1;
    actx->on_shutdown = write_on_shutdown;
    r->refs++;
    r->wctx = actx;
    hl_js_async_track(js, actx);
    return promise;
}

/* The common entry of write / event / comment: the stream is open, the run
 * may wait. -1 with an exception pending. */
static int write_preflight(JSContext *ctx, HlJsResStream *r, const char *what)
{
    if (r->core.state != HL_RS_OPEN) { closed_error(ctx); return -1; }
    if (r->core.writing) {
        JS_ThrowTypeError(ctx, "%s: another write on this stream is in progress "
                          "(await each write)", what);
        hl_js_refusal_tag(ctx, HL_REFUSAL_BUSY);
        return -1;
    }
    if (!r->core.capture) {
        if (hl_js_async_gate(ctx, r->js, what) != 0) return -1;
        if (hl_js_db_refuse_wait(ctx, what)) return -1;
    }
    return 0;
}

/* Take n bytes of off-heap budget for a copy (the VM's total, under the
 * heap limit) and charge the copy. -1 with an exception pending. */
static int copy_reserve(JSContext *ctx, HlJsResStream *r, size_t n,
                        uint64_t units, const char *what)
{
    HlJS *js = r->js;
    if (hl_js_budget_charge(ctx, units)) return -1;
    if (hl_offheap_take(&r->whold, &js->wasm_buf_bytes, js->max_heap_bytes, n) != 0) {
        JS_ThrowRangeError(ctx, "%s: the write is larger than the VM's off-heap "
                           "budget allows", what);
        hl_js_refusal_tag(ctx, "too_large");
        return -1;
    }
    return 0;
}

/* The unified probe initializes both string outputs and never coerces
 * objects. Only return borrowed bytes, never a temporary C string. */
static int write_object_view(JSContext *ctx, JSValueConst obj, HlBufferView *view)
{
    const char *str;
    int needs_free;
    if (js_get_buffer(ctx, obj, view, &str, &needs_free) && !str)
        return 1;
    if (needs_free && str) JS_FreeCString(ctx, str);
    return 0;
}

static JSValue js_rs_write(JSContext *ctx, JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    HlJsResStream *r = get_rec(ctx, this_val);
    if (!r) return JS_EXCEPTION;
    if (argc < 1) return JS_ThrowTypeError(ctx, "stream.write requires (data)");
    if (write_preflight(ctx, r, "stream.write") != 0) return JS_EXCEPTION;

    /* A string, or bytes (ArrayBuffer, typed array, MappedBuffer,
     * WasmBuffer). The view is taken last, with no app code after it. */
    char *buf = NULL;
    size_t len = 0;
    if (JS_IsString(argv[0])) {
        const char *s = JS_ToCStringLen(ctx, &len, argv[0]);
        if (!s) return JS_EXCEPTION;
        if (copy_reserve(ctx, r, len, hl_work_send_units(len, 1), "stream.write") != 0) {
            JS_FreeCString(ctx, s);
            return JS_EXCEPTION;
        }
        buf = malloc(len ? len : 1);
        if (buf && len) memcpy(buf, s, len);
        JS_FreeCString(ctx, s);
    } else {
        HlBufferView view = { 0 };
        size_t tlen;
        const uint8_t *tp;
        if (JS_IsObject(argv[0]) && write_object_view(ctx, argv[0], &view)) {
            tp = view.data;
            tlen = view.len;
        } else {
            tp = hl_js_bytes_view(ctx, &tlen, argv[0]);
            if (!tp)
                return JS_ThrowTypeError(ctx, "stream.write: data must be a string, "
                                         "an ArrayBuffer, a typed array, a "
                                         "MappedBuffer or a WasmBuffer");
        }
        /* Again: a getter during the lookup is app code (review 7). */
        if (write_preflight(ctx, r, "stream.write") != 0) return JS_EXCEPTION;
        if (copy_reserve(ctx, r, tlen, hl_work_send_units(tlen, 1), "stream.write") != 0)
            return JS_EXCEPTION;
        /* Re-taken: the charge can run nothing, but the state may have
         * changed under a getter during the view lookup. */
        if (r->core.state != HL_RS_OPEN) {
            hl_offheap_drop(&r->whold);
            return closed_error(ctx);
        }
        len = tlen;
        buf = malloc(len ? len : 1);
        if (buf && len) memcpy(buf, tp, len);
    }
    if (!buf) {
        hl_offheap_drop(&r->whold);
        return JS_ThrowOutOfMemory(ctx);
    }
    if (r->core.state != HL_RS_OPEN) {   /* a toString closed it */
        free(buf);
        hl_offheap_drop(&r->whold);
        return closed_error(ctx);
    }
    return rec_write(ctx, r, buf, len, "stream.write");
}

static JSValue js_rs_event(JSContext *ctx, JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    HlJsResStream *r = get_rec(ctx, this_val);
    if (!r) return JS_EXCEPTION;
    if (argc < 2) return JS_ThrowTypeError(ctx, "stream.event requires (name, data)");
    if (write_preflight(ctx, r, "stream.event") != 0) return JS_EXCEPTION;

    size_t nlen = 0, dlen = 0, ilen = 0;
    const char *name = NULL, *id = NULL;
    if (!JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        name = JS_ToCStringLen(ctx, &nlen, argv[0]);
        if (!name) return JS_EXCEPTION;
    }
    const char *data = JS_ToCStringLen(ctx, &dlen, argv[1]);
    if (!data) {
        if (name) JS_FreeCString(ctx, name);
        return JS_EXCEPTION;
    }
    if (argc >= 3 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2])) {
        id = JS_ToCStringLen(ctx, &ilen, argv[2]);
        if (!id) {
            if (name) JS_FreeCString(ctx, name);
            JS_FreeCString(ctx, data);
            return JS_EXCEPTION;
        }
    }
    JSValue ret = JS_UNDEFINED;
    char *buf = NULL;
    size_t n = 0;
    if ((name && !hl_sse_field_ok(name, nlen)) || (id && !hl_sse_field_ok(id, ilen))) {
        JS_ThrowTypeError(ctx, "stream.event: an event name or id may not contain "
                          "CR, LF or NUL");
        ret = hl_js_refusal_tag(ctx, "invalid");
        goto out;
    }
    /* Again: the conversions above can run an app toString (review 7). */
    if (write_preflight(ctx, r, "stream.event") != 0) { ret = JS_EXCEPTION; goto out; }
    n = hl_sse_event_size(name, nlen, data, dlen, id, ilen);
    if (n == 0) { ret = JS_ThrowRangeError(ctx, "stream.event: too large"); goto out; }
    if (copy_reserve(ctx, r, n, hl_work_sse_units(data, dlen, nlen + ilen),
                     "stream.event") != 0) {
        ret = JS_EXCEPTION;
        goto out;
    }
    buf = malloc(n);
    if (!buf) {
        hl_offheap_drop(&r->whold);
        ret = JS_ThrowOutOfMemory(ctx);
        goto out;
    }
    (void)hl_sse_event_write(buf, name, nlen, data, dlen, id, ilen);
out:
    if (name) JS_FreeCString(ctx, name);
    JS_FreeCString(ctx, data);
    if (id) JS_FreeCString(ctx, id);
    if (!buf) return ret;
    if (r->core.state != HL_RS_OPEN) {   /* a toString closed it */
        free(buf);
        hl_offheap_drop(&r->whold);
        return closed_error(ctx);
    }
    return rec_write(ctx, r, buf, n, "stream.event");
}

static JSValue js_rs_comment(JSContext *ctx, JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    HlJsResStream *r = get_rec(ctx, this_val);
    if (!r) return JS_EXCEPTION;
    if (argc < 1) return JS_ThrowTypeError(ctx, "stream.comment requires (text)");
    if (write_preflight(ctx, r, "stream.comment") != 0) return JS_EXCEPTION;
    size_t tlen = 0;
    const char *text = JS_ToCStringLen(ctx, &tlen, argv[0]);
    if (!text) return JS_EXCEPTION;
    if (write_preflight(ctx, r, "stream.comment") != 0) {   /* review 7 */
        JS_FreeCString(ctx, text);
        return JS_EXCEPTION;
    }
    size_t n = hl_sse_comment_size(text, tlen);
    char *buf = NULL;
    if (n == 0) {
        JS_FreeCString(ctx, text);
        return JS_ThrowRangeError(ctx, "stream.comment: too large");
    }
    if (copy_reserve(ctx, r, n, hl_work_sse_units(text, tlen, 0), "stream.comment") != 0) {
        JS_FreeCString(ctx, text);
        return JS_EXCEPTION;
    }
    buf = malloc(n);
    if (buf) (void)hl_sse_comment_write(buf, text, tlen);
    JS_FreeCString(ctx, text);
    if (!buf) {
        hl_offheap_drop(&r->whold);
        return JS_ThrowOutOfMemory(ctx);
    }
    if (r->core.state != HL_RS_OPEN) {
        free(buf);
        hl_offheap_drop(&r->whold);
        return closed_error(ctx);
    }
    return rec_write(ctx, r, buf, n, "stream.comment");
}

/* End the stream cleanly and commit the response; the run may go on
 * detached (§3). true if this call ended it. */
static int rec_close(HlJsResStream *r)
{
    KlHttpResponse *res = r->core.res;
    int rc = hl_res_stream_end(&r->core);
    if (rc <= 0) return rc;
    /* Answered: its kept 500 headers go (the holder's resume does it too). */
    if (res && !r->core.capture) hl_js_res_answered(r->js, res);
    int linked = rec_detach_life(r);
    if (r->life && !r->core.capture) r->life->responded = 1;
    holder_release(r, r->core.state == HL_RS_ENDED);
    if (linked) rec_release(r);   /* the life's reference; the object keeps its own */
    return 1;
}

static JSValue js_rs_close(JSContext *ctx, JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJsResStream *r = get_rec(ctx, this_val);
    if (!r) return JS_EXCEPTION;
    int rc = rec_close(r);
    if (rc < 0) {
        JS_ThrowTypeError(ctx, "stream.close: a write on this stream is in progress "
                          "(await it first)");
        return hl_js_refusal_tag(ctx, HL_REFUSAL_BUSY);
    }
    return JS_NewBool(ctx, rc == 1);
}

static JSValue js_rs_closed(JSContext *ctx, JSValueConst this_val)
{
    HlJsResStream *r = get_rec(ctx, this_val);
    if (!r) return JS_EXCEPTION;
    return JS_NewBool(ctx, r->core.state != HL_RS_OPEN);
}

static void js_rs_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    HlJsResStream *r = JS_GetOpaque(val, js_res_stream_class_id);
    if (r) rec_release(r);
}

static const JSClassDef js_res_stream_class = {
    "ResponseStream",
    .finalizer = js_rs_finalizer,
};

static const JSCFunctionListEntry js_rs_proto_funcs[] = {
    JS_CFUNC_DEF("write", 1, js_rs_write),
    JS_CFUNC_DEF("event", 3, js_rs_event),
    JS_CFUNC_DEF("comment", 1, js_rs_comment),
    JS_CFUNC_DEF("close", 0, js_rs_close),
    JS_CGETSET_DEF("closed", js_rs_closed, NULL),
};

static int ensure_class(HlJS *js)
{
    if (js->res_stream_class_registered) return 0;
    if (js_res_stream_class_id == 0) JS_NewClassID(&js_res_stream_class_id);
    if (JS_NewClass(JS_GetRuntime(js->ctx), js_res_stream_class_id,
                    &js_res_stream_class) < 0)
        return -1;
    JSValue proto = JS_NewObject(js->ctx);
    hl_js_set_function_list(js->ctx, proto, js_rs_proto_funcs,
                            sizeof js_rs_proto_funcs / sizeof js_rs_proto_funcs[0]);
    hl_js_set_class_proto_frozen(js->ctx, js_res_stream_class_id, proto);
    js->res_stream_class_registered = 1;
    return 0;
}

/* ── Public: open, and the run-end hooks ───────────────────────────── */

JSValue hl_js_res_stream_open(JSContext *ctx, HlJS *js, KlHttpResponse *res,
                              KlHttpRequest *req, HlReqLife *life, int status)
{
    if (!life || !hl_req_life_live(life))
        return JS_ThrowTypeError(ctx, "res.stream: the request this response "
                                 "belongs to has finished");
    /* A handler's own response, from its own run: not middleware (its hold
     * would pin the connection under the handler), and not a res kept from
     * another request (the connection is this request's, review 1 / 4). */
    if (js->in_middleware)
        return JS_ThrowTypeError(ctx, "res.stream: not available in middleware");
    if (life != js->active_life)
        return JS_ThrowTypeError(ctx, "res.stream: only from the handler's own "
                                 "run, on its own response");
    if (life->stream || life->responded || res->body_mode != KL_HTTP_BODY_NONE)
        return JS_ThrowTypeError(ctx, "res.stream: this response already has a "
                                 "body or a stream");
    if (ensure_class(js) != 0)
        return JS_ThrowInternalError(ctx, "res.stream: cannot register the class");
    HlJsResStream *r = hl_alloc_calloc(js->base.alloc, 1, sizeof *r);
    if (!r) return JS_ThrowOutOfMemory(ctx);
    JSValue obj = JS_NewObjectClass(ctx, (int)js_res_stream_class_id);
    if (JS_IsException(obj)) {
        hl_alloc_free(js->base.alloc, r, sizeof *r);
        return obj;
    }
    r->js = js;
    r->life = life;
    hl_req_life_retain(life);
    r->req = req;
    r->refs = 1;   /* the object */
    /* Capture only under the in-process test dispatch: a request with no
     * HTTP/1.1 connection otherwise (an HTTP/2 stream's) is refused, never
     * buffered without bound (review 3). */
    int capture_ok = life->no_conn;
    if (hl_res_stream_begin(&r->core, res, status, capture_ok) != 0) {
        JS_FreeValue(ctx, obj);   /* the finalizer is not run for no opaque */
        rec_release(r);
        JSValue e = JS_ThrowTypeError(ctx, "res.stream: this connection cannot "
                                      "stream a response");
        (void)e;
        return hl_js_refusal_tag(ctx, "unsupported");
    }
    r->conn = r->core.capture || !req ? NULL : kl_http_request_conn(req);
    JS_SetOpaque(obj, r);
    life->stream = r;
    r->refs++;   /* the life's, while this is its open stream */
    life->on_kill = on_life_kill;
    life->on_kill_ud = r;
    /* Hold the connection now if nothing does; otherwise the op that holds
     * it hands over when it resumes (hl_js_res_stream_take_hold). */
    if (r->conn && !life->held)
        (void)holder_arm(r);
    return obj;
}

int hl_js_res_stream_open_on(const HlReqLife *life)
{
    const HlJsResStream *r = life ? (const HlJsResStream *)life->stream : NULL;
    return r && r->core.state == HL_RS_OPEN;
}

int hl_js_res_stream_holds(const HlReqLife *life)
{
    const HlJsResStream *r = life ? (const HlJsResStream *)life->stream : NULL;
    return r && r->holder != NULL;
}

int hl_js_res_stream_take_hold(HlReqLife *life)
{
    HlJsResStream *r = life ? (HlJsResStream *)life->stream : NULL;
    if (!r || r->core.state != HL_RS_OPEN) return 0;
    if (r->holder) return 1;
    return holder_arm(r) == 0;
}

int hl_js_res_stream_finish(HlReqLife *life, int ok)
{
    HlJsResStream *r = life ? (HlJsResStream *)life->stream : NULL;
    if (!r) return 0;
    if (ok) {
        /* A write in flight cannot be: the run is over, so nothing awaits
         * one. If it were, the stream fails rather than end half-written. */
        if (hl_res_stream_end(&r->core) < 0) hl_res_stream_fail(&r->core);
    } else {
        hl_res_stream_fail(&r->core);
    }
    int linked = rec_detach_life(r);
    holder_release(r, r->core.state == HL_RS_ENDED);
    if (linked) rec_release(r);   /* the life's reference */
    return 1;
}
