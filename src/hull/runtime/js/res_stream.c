/*
 * res_stream.c - res.stream(): a streamed response on any route (QuickJS).
 * Design: docs/design/gateway_server_gaps.md D1, D1a (the owner), D1b.2.
 *
 *   const s = res.stream({ status, headers });   // the head goes out now
 *   await s.write(bytes);    await s.event(name, data, id);    await s.comment(text);
 *   s.close();               // true: this call ended it
 *
 * The transport half is cap/res_stream.c (bounded writes, the writable edge,
 * one terminal state). Here: the JS object, its ownership on the request's
 * owner (shared/req_owner.h), the parked write (a Hull op resumed from a
 * 0 ms timer, never inline from Keel's writable edge) and the run-end hook.
 *
 * The connection is held by the request's ONE holder op (async.c,
 * hl_js_hold_*): res.stream() arms it (FREE) or adopts the run's (HOLDER),
 * before the head goes out; every op the run starts while it holds runs
 * detached. close() and the run's end commit it (HOLDER to RELEASING); it is
 * completed at the end of the request's own Keel frame, or else by the
 * entry's exit through the due list (D1b.2 rules 1-2). A client hang-up
 * cancels it, and the stream retires (stream_gone).
 *
 * A stream is driven only by its own run (D1b.2): write / event / comment /
 * close from another run or request, or from the stream's run executing in
 * another entry, are refused coded not_owner.
 *
 * One record per stream, refcounted: the JS object, the life (while the
 * stream is its open stream) and a parked write's ctx each hold one.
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
#include "hull/shared/due.h"
#include "hull/shared/async_backend.h"
#include "hull/shared/offheap.h"
#include "hull/shared/req_life.h"
#include "hull/net_life.h"          /* hl_life_response */
#include "hull/shared/work_charge.h"
#include "hull/utils/alloc.h"

#include <keel/async.h>
#include <keel/http_connection.h>
#include <keel/http_request.h>
#include <keel/http_response.h>

#include <string.h>

#include "hull/cap/body.h"      /* hl_cap_multipart_inner */

/* ── The record ────────────────────────────────────────────────────── */

typedef struct HlJsResStream {
    HlResStream    core;
    HlJS          *js;
    HlReqLife     *life;        /* ref held */
    KlHttpConn    *conn;        /* NULL in capture mode (no connection) */
    KlHttpRequest *req;
    uint64_t       run_tag;     /* the run that opened it (HlJS.entry_tag) */
    int            refs;
    /* The parked write: its ctx, the off-heap hold of its copy, the result
     * the 0 ms wake hands back, and the wake timer's id (0 = none). */
    HlAsyncCtx    *wctx;
    HlOffheapHold  whold;
    HlRsWrite      wresult;
    uint64_t       wake_id;
} HlJsResStream;

static void rec_release(HlJsResStream *r)
{
    if (!r || --r->refs > 0) return;
    hl_res_stream_release(&r->core);
    hl_offheap_drop(&r->whold);
    hl_req_life_release(r->life);
    HL_LC_ADD(streams, -1);
    hl_alloc_free(r->js->base.alloc, r, sizeof *r);
}

/* The stream is no longer the request's open stream (terminal). The life
 * held a reference while it was: 1 when this call unlinked it, and the
 * caller drops that reference (rec_release) once it is done with r. */
static int rec_detach_life(HlJsResStream *r)
{
    if (!r->life || r->life->stream != r) return 0;
    r->life->stream = NULL;
    r->life->stream_gone = NULL;
    return 1;
}

/* The holder was cancelled (the client went away; async.c's hold cancel):
 * the stream retires - cancelled, a parked write cut short (its wake still
 * runs, from a 0 ms timer, and rejects it). */
static void stream_gone(void *ud)
{
    HlJsResStream *r = (HlJsResStream *)ud;
    hl_res_base_forget_conn(&r->js->res_bases, r->conn);
    hl_res_stream_retire(&r->core);
    if (rec_detach_life(r)) rec_release(r);   /* the life's reference */
}

/* A write failed (Keel ERROR: the stream is FAILED): the failure is
 * committed at once (D1a "A failed write"), in the entry that learnt it -
 * the write's call, or its wake (D1b.2 rule 7: never from Keel's edge). */
static void commit_failure(HlJsResStream *r)
{
    if (r->core.state != HL_RS_FAILED) return;
    int linked = rec_detach_life(r);
    (void)hl_js_hold_commit(r->js, r->life, 0);
    if (linked) rec_release(r);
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
        HlDueList *due = &r->js->base.due;
        WakeArgs a = { ud };
        (void)hl_vmt_run(vmt, write_wake_vmt_job, &a, NULL, NULL);
        /* The wake's exit ran on the VM thread, where it completes nothing:
         * the loop-side exit, once the baton is back (D1b.2 exit table). */
        hl_due_exit(due);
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
    /* The writer slot is free from here (D1a "freed when the write's wake
     * ran"): the continuation resumed below may write again. */
    r->wctx = NULL;
    /* This wake is an entry (detached): its exit, at the end of
     * hl_async_ctx_resume_detached, completes what it made due. */
    commit_failure(r);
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
            commit_failure(r);   /* a Keel ERROR, at once (D1a) */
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
    hl_async_ctx_track(actx, &js->base.async_live);
    return promise;
}

/* The common entry of write / event / comment: the stream is open, the run
 * may wait. -1 with an exception pending. */
/* A stream is driven only by its own run, executing as the active entry
 * (D1b.2 "A stream is driven only by its own run"; A4). */
static int owner_check(JSContext *ctx, HlJsResStream *r, const char *what)
{
    HlJS *js = r->js;
    if (r->core.capture) return 0;   /* hull test: no connection, one run */
    if (js->active_life != r->life || hl_js_run_foreign(js) ||
        js->entry_tag != r->run_tag || js->in_middleware) {
        JS_ThrowTypeError(ctx, "%s: only the run that opened the stream may "
                          "use it", what);
        hl_js_refusal_tag(ctx, "not_owner");
        return -1;
    }
    return 0;
}

/* Keel's authority contract (keel/async.h, "Three authorities";
 * hull/net_life.h): outside a frame of its request the stream reaches its
 * response only through the request's pending suspension, fetched again for
 * every call - the kept pointer is only compared. 0 = no longer reachable:
 * the holder is gone, which retires the stream first (stream_gone), so
 * that is an owner-model violation (strict builds stop). */
/* The run-end finish (Hull's own code, after the request's life ended): the
 * holder's suspension is still pending until the holder is released just
 * after, and its token is the authority (keel/async.h, "Three
 * authorities"). 0 = the token no longer names this response. */
static int rec_holder_reaches(const HlJsResStream *r)
{
    if (!r->core.res || r->core.capture || !r->life) return 1;
    if (!r->life->has_tok) return 0;
    KlHttpConn *c = (KlHttpConn *)hl_net_tok_conn(r->js->base.net_ctx, &r->life->tok);
    return c && kl_http_conn_response(c) == r->core.res;
}

static int rec_authorized(HlJsResStream *r)
{
    if (!r->core.res || r->core.capture || !r->life) return 1;
    if (hl_life_response(r->js->base.net_ctx, r->life, r->js->frame_conn, r->core.res))
        return 1;
    HL_OWNER_NEVER("a stream's response is not reachable through its request");
    return 0;
}

static int write_preflight(JSContext *ctx, HlJsResStream *r, const char *what)
{
    if (owner_check(ctx, r, what) != 0) return -1;
    if (r->core.state != HL_RS_OPEN || !rec_authorized(r)) { closed_error(ctx); return -1; }
    /* One writer (D1a): the slot is held from the write's call until its
     * wake ran (wctx), not only until Keel took its last byte. */
    if (r->core.writing || r->wctx) {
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
        /* js_get_buffer never converts an object to a string. Its string
         * output is only used for primitive inputs, handled above. */
        const char *unused_str = NULL;
        int unused_str_needs_free = 0;
        size_t tlen = 0;
        const uint8_t *tp = NULL;
        int have_buffer = JS_IsObject(argv[0]) &&
                          js_get_buffer(ctx, argv[0], &view, &unused_str,
                                        &unused_str_needs_free);
        if (have_buffer) {
            tp = view.data;
            tlen = view.len;
        } else {
            const uint8_t *fallback = hl_js_bytes_view(ctx, &tlen, argv[0]);
            if (!fallback)
                return JS_ThrowTypeError(ctx, "stream.write: data must be a string, "
                                         "an ArrayBuffer, a typed array, a "
                                         "MappedBuffer or a WasmBuffer");
            tp = fallback;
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

/* End the stream cleanly and commit the response (D1a commit); the run may
 * go on, detached. 1 if this call ended it, 0 if it was already terminal,
 * -1 while a write is in progress. */
static int rec_close(HlJsResStream *r)
{
    if (r->wctx) return -1;   /* a write's wake has not run yet: busy (D1a) */
    KlHttpResponse *res = r->core.res;
    int rc = hl_res_stream_end(&r->core);
    if (rc <= 0) return rc;
    /* Answered: its kept 500 headers go. */
    if (res && !r->core.capture) hl_js_res_answered(r->js, res);
    int linked = rec_detach_life(r);
    (void)hl_js_hold_commit(r->js, r->life, 1);
    if (linked) rec_release(r);   /* the life's reference; the object keeps its own */
    return 1;
}

static JSValue js_rs_close(JSContext *ctx, JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJsResStream *r = get_rec(ctx, this_val);
    if (!r) return JS_EXCEPTION;
    if (owner_check(ctx, r, "stream.close") != 0) return JS_EXCEPTION;
    if (r->core.state == HL_RS_OPEN && !rec_authorized(r)) return closed_error(ctx);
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

/* The object's finalizer never commits, ends or fails a stream (D1b.2
 * rule 8): it only drops its reference. */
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

/* ── Public: open, and the run-end hook ────────────────────────────── */

static JSValue refuse(JSContext *ctx, const char *code, const char *msg)
{
    JS_ThrowTypeError(ctx, "res.stream: %s", msg);
    return hl_js_refusal_tag(ctx, code);
}

/* The refusals of res.stream() (D1a "API changes"): JS_UNDEFINED, or the
 * exception thrown. Nothing is changed. */
/* Whether a Keel frame of the request runs now (keel/async.h, "Three
 * authorities"): only there may its request be read. A request with no
 * connection (test.get) is only used inside the call that made it. */
static int in_own_frame(HlJS *js, const HlReqLife *life)
{
    return life->no_conn || !life->conn || js->frame_conn == life->conn;
}

static JSValue stream_refusal(JSContext *ctx, HlJS *js, KlHttpResponse *res,
                              KlHttpRequest *req, HlReqLife *life, int multipart)
{
    if (!life || !hl_req_life_live(life))
        return refuse(ctx, "closed", "the request this response belongs to "
                      "has finished");
    /* A handler's own response, from its own run (D1a "API changes"). */
    if (js->in_middleware)
        return refuse(ctx, "not_owner", "not available in middleware");
    if (life != js->active_life || hl_js_run_foreign(js))
        return refuse(ctx, "not_owner", "only from the handler's own run, on "
                      "its own response");
    /* Outside a frame of its request (a detached continuation) a stream can
     * only adopt the holder the run already has (D1a): it takes nothing and
     * reaches the response through the holder's token. Anything else needs
     * the request, which only its frame may read. */
    int frame = in_own_frame(js, life);
    if (!frame && life->owner != HL_OWNER_HOLDER)
        return refuse(ctx, "not_owner", "only from its request's own frame, "
                      "or while its run holds the connection");
    /* A parked body read and a suspended connection are different Keel
     * states that overwrite each other. Outside a frame, the flag the
     * response captured in its request's frame. */
    if (frame ? (req && req->body_reader && hl_cap_multipart_inner(req->body_reader))
              : multipart)
        return refuse(ctx, "unsupported", "not available on a streaming-"
                      "multipart route");
    int capture = life->no_conn;
    if (!capture) {
        if (life->owner == HL_OWNER_OP)
            return refuse(ctx, HL_REFUSAL_BUSY, "an operation of this request "
                          "holds its connection (await it, or open the stream "
                          "first)");
        if (life->owner != HL_OWNER_FREE && life->owner != HL_OWNER_HOLDER)
            return refuse(ctx, "closed", "the response is already final");
    }
    if (life->stream || res->body_mode != KL_HTTP_BODY_NONE || res->headers_sent)
        return JS_ThrowTypeError(ctx, "res.stream: this response already has a "
                                 "body or a stream");
    return JS_UNDEFINED;
}

int hl_js_res_stream_precheck(JSContext *ctx, HlJS *js, KlHttpResponse *res,
                              KlHttpRequest *req, HlReqLife *life, int multipart)
{
    return JS_IsException(stream_refusal(ctx, js, res, req, life, multipart)) ? -1 : 0;
}

JSValue hl_js_res_stream_open(JSContext *ctx, HlJS *js, KlHttpResponse *res,
                              KlHttpRequest *req, HlReqLife *life, int multipart,
                              int status, const HlResStreamHdr *hdrs, size_t nh,
                              int *attempted)
{
    if (attempted) *attempted = 0;
    JSValue refused = stream_refusal(ctx, js, res, req, life, multipart);
    if (JS_IsException(refused)) return refused;
    int capture = life->no_conn;
    /* F9 (--vm-thread): standby's early 503 and this head are exclusive. */
    if (!capture && js->base.vm_thread && hl_vmt_on_vm_thread(js->base.vm_thread) &&
        !hl_vmt_claim_head(hl_vmt_current_http(js->base.vm_thread)))
        return refuse(ctx, "closed", "the request was already answered 503 "
                      "(its run was abandoned)");
    if (ensure_class(js) != 0)
        return JS_ThrowInternalError(ctx, "res.stream: cannot register the class");
    HlJsResStream *r = hl_alloc_calloc(js->base.alloc, 1, sizeof *r);
    if (!r) return JS_ThrowOutOfMemory(ctx);
    HL_LC_ADD(streams, 1);
    JSValue obj = JS_NewObjectClass(ctx, (int)js_res_stream_class_id);
    if (JS_IsException(obj)) {
        HL_LC_ADD(streams, -1);
        hl_alloc_free(js->base.alloc, r, sizeof *r);
        return obj;
    }
    r->js = js;
    r->life = life;
    hl_req_life_retain(life);
    int frame = in_own_frame(js, life);
    r->req = frame ? req : NULL;   /* never read outside its frame */
    r->run_tag = js->entry_tag;
    r->refs = 1;   /* the object */
    /* The connection: from the request in its frame; outside it (adopting
     * the run's holder) only from the holder's pending token. */
    if (capture)
        r->conn = NULL;
    else if (frame)
        r->conn = req ? kl_http_request_conn(req) : NULL;
    else {
        KlHttpConn *c = life->has_tok
            ? (KlHttpConn *)hl_net_tok_conn(js->base.net_ctx, &life->tok) : NULL;
        r->conn = (c && (const void *)c == life->conn) ? c : NULL;
        if (!r->conn) {
            JS_FreeValue(ctx, obj);
            rec_release(r);
            return refuse(ctx, "closed", "the request's connection is no "
                          "longer held");
        }
    }
    /* The holder first, before the head (D1a Failures): a refusal changes
     * nothing. */
    if (r->conn && (
#ifdef HL_RES_STREAM_TEST_HOOKS
                    hl_res_stream_test_hook("hold") ||
#endif
                    hl_js_hold_open(js, r->conn, req, life) != 0)) {
        JS_FreeValue(ctx, obj);   /* no opaque: no finalizer */
        rec_release(r);
        return JS_ThrowInternalError(ctx, "res.stream: cannot hold the "
                                     "connection");
    }
    /* Every refusal is behind: the option headers go on now (D1a). */
    hl_res_stream_add_headers(res, hdrs, nh);
    if (attempted) *attempted = 1;   /* the head is being sent: res is the stream's */
    if (hl_res_stream_begin(&r->core, res, status, capture) != 0) {
        /* The head failed after the holder was armed (part of it may be
         * out): cut and released, reported closed - never unsupported,
         * after which a second head could be sent (D1a Failures). */
        r->core.state = HL_RS_FAILED;
        if (r->conn) {
            res->stream_error = 1;
            (void)hl_js_hold_commit(js, life, 0);
        }
        JS_FreeValue(ctx, obj);
        rec_release(r);
        return refuse(ctx, "closed", "the response head could not be sent");
    }
    JS_SetOpaque(obj, r);
    life->stream = r;
    life->stream_gone = stream_gone;
    r->refs++;   /* the life's, while this is its open stream */
    return obj;
}

int hl_js_res_stream_finish(HlReqLife *life, int ok)
{
    HlJsResStream *r = life ? (HlJsResStream *)life->stream : NULL;
    if (!r) return -1;
    if (r->core.state == HL_RS_OPEN && !rec_holder_reaches(r)) {
        HL_OWNER_NEVER("a stream's holder no longer reaches its response at the run's end");
        hl_res_stream_retire(&r->core);   /* drop the pointer: no Keel call */
    }
    if (ok) {
        /* A write the run left un-awaited (`s.write(big); return;`) can
         * still be in flight here: its bytes are not all taken, so the
         * stream fails (cut) rather than end on a half-written body -
         * the client must not take a truncated body for a whole one. */
        if (hl_res_stream_end(&r->core) < 0) hl_res_stream_fail(&r->core);
    } else {
        hl_res_stream_fail(&r->core);
    }
    int clean = r->core.state == HL_RS_ENDED;
    if (clean && r->core.res && !r->core.capture)
        hl_js_res_answered(r->js, r->core.res);
    if (rec_detach_life(r)) rec_release(r);
    return clean;
}
