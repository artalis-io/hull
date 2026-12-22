/*
 * js_async.c - JS async continuation + hull.sleep()
 *
 * Implements HlJsAsyncCont (the JS-specific HlAsyncCont vtable) and
 * the hull.sleep() Promise-returning C function.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/shared/lifecycle_stats.h"
#include "hull/runtime/js.h"
#include "internal.h"
#include "db_wait.h"   /* hl_js_db_refuse_wait */
#include "hull/shared/req_life.h"
#include "hull/shared/completion_mark.h"
#include "hull/http_feature.h"  /* hl_js_http_error_response (HTTP-feature seam) */
#include "hull/shared/async.h"
#include "hull/shared/async_backend.h"
#include "hull/net_backend.h"
#include "hull/utils/alloc.h"
#include "hull/cap/db_budget.h"   /* the SQL budget binding (audit 9 H4) */
#include "hull/cap/vm_thread.h"   /* the --vm-thread test hook */

#include "quickjs.h"

#include <keel/keel.h>

#include "log.h"

#ifdef __linux__
#include <fcntl.h>
#include <errno.h>
#endif
#include <stddef.h>   /* offsetof */
#include <assert.h>
#include <stdlib.h>
#include <string.h>   /* memset */

/* ── HlJsAsyncCont ─────────────────────────────────────────────────── */

typedef JSValue (*HlJsPushResultFn)(JSContext *ctx, void *driver);

typedef struct HlJsAsyncCont HlJsAsyncCont;

#ifdef HL_ENABLE_WEB_TIMERS
static void web_timer_park(HlJS *js);
static void web_timer_resume(HlJS *js, int32_t id);
#endif

struct HlJsAsyncCont {
    HlAsyncCont       base;         /* vtable - must be first member */
    HlJsRunLink       link;         /* second: the HlJsContHead layout */
    HlJS             *js;           /* runtime instance */
    JSValue           resolve;      /* Promise resolve function */
    JSValue           reject;       /* Promise reject function */
    HlAllocator      *alloc;
    HlJsPushResultFn  push_result;  /* NULL = no result (sleep) */
    KlHttpConn           *conn;         /* connection to resume (NULL = detached) */
    KlHttpRequest    *req;          /* request for kl_http_request_send_response (transition to SENDING) */
    int               holds;        /* this op took `conn` (req_owner.h OP) */
    void             *timer_ctx;    /* HlJSTimer* if running in a timer callback */
    /* Generic "handler finally completed" hook (subsystem-agnostic). Lets a
     * dispatch site defer teardown that must not run while the handler is
     * still suspended (e.g. the ws on_close conn teardown in ws.c). Called
     * once on fulfilled / rejected completion. */
    void            (*on_complete)(HlJS *js, void *ctx);
    void             *on_complete_ctx;
    HlReqLife        *life;         /* the handler's request life (ref held) */
    int               attached;     /* counted in life->attached */
    int               cli_main;     /* made by app.main's own code */
#ifdef HL_ENABLE_WEB_TIMERS
    int32_t           web_wake_id;
#endif
    int               run_kind;     /* HlRunKind of the run that made it */
};

/* The op no longer holds the connection (its resume is over, or it was
 * cancelled / never armed). Idempotent. */
static void hl_js_cont_unattach(HlJsAsyncCont *jc)
{
    if (!jc->attached) return;
    jc->attached = 0;
    if (jc->life && jc->life->attached > 0)
        jc->life->attached--;
}

/* The op no longer has the connection suspended: Keel retired it (its resume:
 * hl_owner_op_resumed; a cancel: hl_owner_gone), or it was never armed
 * (hl_owner_undo_op). Idempotent. */
static void hl_js_cont_unhold(HlJsAsyncCont *jc, int (*how)(HlReqOwner *))
{
    if (!jc->holds) return;
    jc->holds = 0;
    if (jc->life) HL_OWNER_EXPECT(how(&jc->life->owner));
}

KlHttpConn *hl_js_cont_suspend_conn(HlAsyncCont *cont)
{
    const HlJsAsyncCont *jc = (const HlJsAsyncCont *)cont;
    return jc && jc->holds ? jc->conn : NULL;
}

/*
 * Resume the JS handler by resolving the inner promise and draining
 * microtasks. Then check the outer handler promise state. Under Keel v3
 * this only FINALIZES the response; Keel owns the send after on_resume
 * (see include/hull/shared/async.h). Per promise state:
 *   FULFILLED → build the response, kl_async_complete lets Keel send it
 *   PENDING   → handler re-yielded; a new op is active, conn stays suspended
 *   REJECTED  → build a 500, kl_async_complete lets Keel send it
 *
 * The connection and handler promise are stored per-continuation
 * rather than in the HlJS singleton.  This allows multiple connections
 * to be suspended concurrently (e.g., self-fetch: the original connection
 * is suspended for the async HTTP response, while the server-side
 * connection for /api/slow can also suspend for hull.sleep).
 */
/* Forward declarations for timer reschedule (defined in timers.c -
 * dropped under HL_ENABLE_HTTP=0; call sites are guarded). */
#ifdef HL_ENABLE_HTTP_SERVER
void hl_js_timer_reschedule(HlJSTimer *t);
#endif

static void hl_js_run_once_release(HlJsRunOnce *o)
{
    if (o && --o->refs <= 0) { HL_LC_ADD(runs, -1); free(o); }
}

/* An earlier continuation of the same handler run that has not been given
 * the handler promise yet: dispatch hands it to the LAST one created, and
 * used to drop every other one's - so when those resumed last, the
 * handler's completion was never seen (a timer stopped for good, a ws conn
 * was never torn down, a request never answered). Walked and cleared when
 * the promise is attached. */
void hl_js_run_wire(HlJsRunLink *last, JSContext *ctx, JSValue promise,
                    HlJsRunOnce *once)
{
    for (HlJsRunLink *c = last; c; ) {
        HlJsRunLink *prev = c->unwired_prev;
        c->unwired_prev = NULL;
        if (JS_IsUndefined(c->handler_promise))
            c->handler_promise = JS_DupValue(ctx, promise);
        /* Allocate only at the first consumer. Every counted record now
         * has an owning link and leaves through hl_js_run_drop. */
        if (!c->once) {
            if (!once) {
                once = calloc(1, sizeof *once);
                if (once) HL_LC_ADD(runs, 1);
            }
            c->once = once;
            if (once) once->refs++;
        }
        if (!c->once) {
            /* No run record (out of memory): nothing shares a claim, so
             * every wired continuation would complete the run - a ws conn
             * torn down twice, a timer rescheduled twice (audit 22). Only
             * the newest is wired; the earlier ones belong to no run. */
            while (prev) {
                HlJsRunLink *pp = prev->unwired_prev;
                prev->unwired_prev = NULL;
                prev = pp;
            }
        }
        c = prev;
    }
}

/* A cont with no run record (allocation failed) completes as before. */
int hl_js_run_claim(HlJsRunLink *link)
{
    if (!link->once) return 1;
    if (link->once->done) return 0;
    link->once->done = 1;
    return 1;
}

void hl_js_run_unlink(HlJsRunLink *link, JSContext *ctx)
{
    if (ctx && !JS_IsUndefined(link->handler_promise))
        JS_FreeValue(ctx, link->handler_promise);
    link->handler_promise = JS_UNDEFINED;
    hl_js_run_once_release(link->once);
    link->once = NULL;
}

void hl_js_run_push(HlJS *js, HlAsyncCont *cont)
{
    HlJsRunLink *link = hl_js_cont_link(cont);
    link->handler_promise = JS_UNDEFINED;
    link->once = NULL;
    link->run_tag = js->entry_tag;   /* audit 30: its resume re-enters it */
    link->unwired_prev = hl_js_cont_link((HlAsyncCont *)js->last_async_cont);
    js->last_async_cont = cont;
}

HlJsRunOnce *hl_js_run_attach(HlJS *js, JSValue promise)
{
    HlAsyncCont *cont = (HlAsyncCont *)js->last_async_cont;
    js->last_async_cont = NULL;
    if (!cont) return NULL;
    if (cont->set_handler_promise)
        cont->set_handler_promise(cont, js->ctx, &promise);
    HlJsRunOnce *run = hl_js_cont_link(cont)->once;
    if (!run) return NULL;
    /* Over budget already: the handler's promise never settles, so the
     * first continuation to resume finishes the run as failed. */
    hl_js_run_mark_tripped(js, run);
    run->refs++;
    return run;
}

void hl_js_run_drop(HlJS *js, HlJsRunOnce *run)
{
    if (!run) return;
    hl_js_run_mark_tripped(js, run);
    hl_js_run_once_release(run);
}

/* Did this continuation's run go over its budget (now, or in an earlier
 * resume)? Marks the run when it is the current resume that tripped. */
static int hl_js_run_tripped(HlJS *js, HlJsRunLink *link)
{
    hl_js_run_mark_tripped(js, link->once);
    return js->budget_tripped || (link->once && link->once->tripped);
}

/* app.main's promise is watched by js_cli_main_settle, which a run that
 * failed without settling it never reaches: one over its budget (a tripped
 * run settles nothing), or one that waited holding a transaction (failed at
 * its next resume, not continued). Fail main with @p why and stop the loop
 * instead of leaving the CLI waiting forever. Only for main's own
 * continuations (HlJsAsyncCont.cli_main): a detached op of a ws-client
 * callback, or one nobody awaits, failing does not end the CLI. */
static void hl_js_cli_main_trip(HlJS *js, const char *why)
{
    if (!js->cli_main_active || !js->cli_main_value) return;
    JSValue *slot = (JSValue *)js->cli_main_value;
    JS_FreeValue(js->ctx, *slot);
    *slot = JS_NewString(js->ctx, why);
    js->cli_main_rejected = 1;
    js->cli_main_active = 0;
    if (js->base.async_ctx)
        hl_async_backend()->stop(js->base.async_ctx);
}

/* May this resume's frame answer its request? Only with the connection free:
 * anything else would answer over a suspended op, or the next request. */
const char *hl_js_run_once_reason(const HlJS *js, const HlJsRunOnce *once)
{
    if (once && once->txn_held)
        return "the run waited holding a database transaction";
    if (once && once->tripped)
        return once->timed_out ? HL_RUN_TIME_LIMIT_MSG : "instruction limit exceeded";
    return hl_js_trip_reason(js);
}

int hl_js_frame_may_send(HlJS *js, KlHttpConn *conn, const HlReqLife *life)
{
    /* FrameEnd with the response already final (RELEASING: committed by
     * close(), its holder completed at this frame's end or by the exit;
     * DONE; GONE): the run is finished, nothing is sent (D1a). */
    if (life && hl_owner_frame_end(life->owner, 1) == HL_FRAME_RUN_ONLY)
        return 0;
    /* Keel's own view first, in every build: the record must agree with it
     * (ResponseOwner.tla OwnerIsKeels), and if it ever did not, answering
     * over a live suspension is the recycled-slot class (audits 6 H3, 8 H1).
     * A strict build stops; a release build refuses to send. */
    if (conn && hl_net_op_held(js->base.net_ctx, (HlReqHandle *)conn)) {
        HL_OWNER_NEVER("answering over an op Keel still has suspended");
        log_error("[hull:c] a resumed request's connection is suspended by an "
                  "operation its run does not own; nothing is sent from this "
                  "resume");
        return 0;
    }
    if (life && hl_owner_frame_end(life->owner, 1) == HL_FRAME_SEND) return 1;
    HL_OWNER_NEVER("a resume may not answer");
    log_error("[hull:c] a resumed request's connection is not its run's to "
              "answer; nothing is sent from this resume");
    return 0;
}

int hl_js_drop_left_read(HlReqLife *life)
{
    if (!life || !hl_req_life_live(life) || life->owner != HL_OWNER_OP)
        return 0;
    if (!life->read_holds || life->attached != 0)
        return 0;
    void (*drop)(void *) = life->read_drop;
    void *rctx = life->read_ctx;
    *life->read_holds = 0;
    life->read_holds = NULL;
    life->read_drop = NULL;
    life->read_ctx = NULL;
    HL_OWNER_EXPECT(hl_owner_read_left(&life->owner));
    life->read_dropped = 1;
    if (drop) drop(rctx);   /* unlinked, as FrameEnd does */
    return 1;
}

int hl_js_run_defer_to_holder(HlJS *js, HlJsRunLink *link, HlReqLife *life)
{
    if (!life || !hl_req_life_live(life) || life->owner != HL_OWNER_OP)
        return 0;
    (void)link;
    /* Only a body read the handler left parked: it need never resume (the
     * client may send no more), so the run is not deferred to it. */
    if (hl_js_drop_left_read(life))
        return 0;
    if (js->last_async_cont) {
        hl_js_run_wire(hl_js_cont_link((HlAsyncCont *)js->last_async_cont),
                       js->ctx, link->handler_promise, link->once);
        js->last_async_cont = NULL;
    }
    return 1;
}

/* ── The hold op ─────────────────────────────────────────────────────
 *
 * Only one op at a time can have a connection suspended in Keel, so a
 * request whose handler waits on several Hull ops at once has one attached
 * op (the holder) and runs the others detached. When the holder resumes and
 * the handler is still waiting - on the detached ones - something must keep
 * the connection suspended: Keel otherwise sends the response as it stands
 * as soon as the resume returns. The hold op does that. It has no deadline
 * (each op it waits for has its own), and is completed by whichever
 * continuation finishes the run, which tells it how. */

/* HL_JS_HOLD_CUT: a stream that failed (truncation) - nothing is sent,
 * and Keel closes the connection with no clean end when the holder
 * completes (stream_error). */
enum { HL_JS_HOLD_SEND = 1, HL_JS_HOLD_ERROR = 2, HL_JS_HOLD_CUT = 3 };

typedef struct {
    HlAsyncCont   base;
    HlJS         *js;
    HlJsRunOnce  *run;      /* ref held (NULL until a run adopts a stream's holder) */
    HlReqLife    *life;     /* ref held; life->holder is our ctx */
    KlHttpConn   *conn;
    KlHttpRequest *req;
    HlAllocator  *alloc;
    int           outcome;  /* HL_JS_HOLD_*, or 0: send what res holds */
    int           limit;    /* an error outcome is the run's time limit (503) */
    /* Due in its own Keel frame (D1b.2 rule 1): completed at that frame's
     * end, never listed. 1: a handler's dispatch frame (Keel sends when it
     * returns, as for FREE); 2: an attached op's resume (the resume sends,
     * as for FREE). */
    int           in_frame;
    HlDue         due;      /* in js->base.due's list while RELEASING elsewhere */
    HlAsyncCtx   *actx;
} HlJsHoldCont;

static void hl_js_hold_detach(HlJsHoldCont *h)
{
    if (h->run && h->run->hold == h->actx) h->run->hold = NULL;
    if (h->life && h->life->holder == h->actx) h->life->holder = NULL;
    hl_due_unlink(&h->js->base.due, &h->due);
}

static void hl_js_hold_resume(HlAsyncCont *self, void *driver)
{
    (void)driver;
    HlJsHoldCont *h = (HlJsHoldCont *)self;
    hl_js_hold_detach(h);
    HL_OWNER_EXPECT(hl_owner_released(&h->life->owner));
#ifdef HL_ENABLE_HTTP_SERVER
    /* In its handler's dispatch frame Keel answers when the frame returns
     * (the dispatcher writes a failed run's 500 there). */
    if (h->in_frame == 1) return;
    if (h->outcome == HL_JS_HOLD_SEND)
        hl_js_http_resume_send(h->js, h->conn, h->req);
    else if (h->outcome == HL_JS_HOLD_ERROR)
        hl_js_http_resume_error_limit(h->js, h->conn, h->req, h->limit);
    /* HL_JS_HOLD_CUT: the stream failed; Keel closes with no clean end. */
#endif
}

static void hl_js_hold_cancel(HlAsyncCont *self)
{
    HlJsHoldCont *h = (HlJsHoldCont *)self;
    hl_js_hold_detach(h);
    HL_OWNER_EXPECT(hl_owner_gone(&h->life->owner));
    /* The connection is gone: so is the snapshot its 500 would have kept
     * (audit 12). */
    hl_res_base_forget_conn(&h->js->res_bases, h->conn);
    /* An open stream retires: cancelled, a parked write cut short (D1). */
    if (h->life->stream && h->life->stream_gone)
        h->life->stream_gone(h->life->stream);
    /* Notification ownership: commit abandonment before the life is killed. */
    hl_js_req_commit_hangup(h->js, h->life);
    hl_req_life_kill(h->life);   /* the connection is gone */
}

static void hl_js_hold_destroy(HlAsyncCont *self)
{
    HlJsHoldCont *h = (HlJsHoldCont *)self;
    /* Every path that ends a holder unlinked it first (D1b.2 rule 2). */
    if (hl_due_linked(&h->due)) HL_OWNER_NEVER("a holder was freed while still due");
    hl_js_hold_detach(h);
    hl_req_life_release(h->life);
    hl_js_run_once_release(h->run);
    HL_LC_ADD(holds, -1);
    hl_alloc_free(h->alloc, h, sizeof *h);
}

/* Suspend @p conn with the request's holder op, for @p run (NULL: armed by
 * res.stream(), adopted by the run later). FREE to HOLDER. 0, or -1
 * (nothing suspended, the owner unchanged). */
static int hl_js_hold_arm(HlJS *js, KlHttpConn *conn, KlHttpRequest *req,
                          HlReqLife *life, HlJsRunOnce *run)
{
    if (!life || life->holder || (run && run->hold) ||
        life->owner != HL_OWNER_FREE)
        return -1;
    HlAsyncCtx *actx = hl_async_ctx_create(js->server, js->base.net_ctx,
                                           js->base.alloc);
    if (!actx) return -1;
    HlJsHoldCont *h = hl_alloc_malloc(js->base.alloc, sizeof *h);
    if (!h) {
        hl_async_ctx_free(actx);
        return -1;
    }
    memset(h, 0, sizeof *h);
    HL_LC_ADD(holds, 1);
    h->base.resume  = hl_js_hold_resume;
    h->base.cancel  = hl_js_hold_cancel;
    h->base.destroy = hl_js_hold_destroy;
    h->js = js; h->conn = conn; h->req = req; h->alloc = js->base.alloc;
    h->life = life; hl_req_life_retain(life);
    h->run = run;   if (run) run->refs++;
    h->actx = actx;
    actx->cont = &h->base;
    if (hl_net_op_suspend(js->base.net_ctx, (HlReqHandle *)conn,
                          (HlSuspendOp *)&actx->op) < 0) {
        hl_js_hold_destroy(&h->base);
        hl_async_ctx_free(actx);
        return -1;
    }
    if (run) run->hold = actx;
    life->holder = actx;
    HL_OWNER_EXPECT(hl_owner_hold(&life->owner));
    return 0;
}

/* The one release: Keel sends the response, and may serve the connection's
 * next request from inside this call. Called by the guarded function only,
 * off the list already (shared/due.h). */
static void hl_js_hold_complete(HlDue *d)
{
    HlAsyncCtx *actx = ((HlJsHoldCont *)(void *)((char *)d - offsetof(HlJsHoldCont, due)))->actx;
    hl_net_op_complete(actx->net_ctx, (HlSuspendOp *)&actx->op);
}

/* The fallback, for what no exit completed. */
static void hl_js_hold_due(KlAsyncOp *op, void *user_data)
{
    HlJsHoldCont *h = (HlJsHoldCont *)((HlAsyncCtx *)user_data)->cont;
    (void)op;
    HL_OWNER_ENTRY(h->conn, &h->life->owner, "deadline");
    HL_OWNER_NOTE(&h->life->owner, "deadline");
    /* No exit took it (shared/due.h lists when): the fallback, made visible. */
    log_warn("[hull:c] a finished response was handed to Keel by its "
             "deadline, not at the exit of its entry");
    /* Completed here, outside any frame of the connection: the outcome is
     * applied as for a listed holder (an in-frame one relied on its frame's
     * return to answer, and that frame is long gone). */
    h->in_frame = 0;
    hl_due_complete_deadline(&h->js->base.due, &h->due);
}

/* The response is final (HOLDER to RELEASING; D1a commit / frame_end):
 * @p outcome is applied when the holder completes. In the request's own
 * Keel frame (D1b.2 rule 1) the holder is completed at that frame's end
 * (hl_js_hold_frame_end) and never listed; elsewhere it joins the due list,
 * which the entry's exit completes. Either way the op's deadline is the
 * fallback. */
static void hl_js_hold_release(HlAsyncCtx *hold, int outcome)
{
    if (!hold) return;
    HlJsHoldCont *h = (HlJsHoldCont *)hold->cont;
    if (!hl_owner_release(&h->life->owner)) return;   /* already releasing */
    h->outcome = outcome;
    /* Decided now, from this run's flags: by the time the loop sends, another
     * run may have re-armed them. */
    h->limit = outcome == HL_JS_HOLD_ERROR &&
               (h->run ? hl_js_run_once_hit_limit(h->js, h->run)
                       : hl_js_run_hit_limit(h->js));
    h->due.complete = hl_js_hold_complete;
    h->in_frame = h->js->frame_life != h->life ? 0
                : h->js->frame_dispatch ? 1 : 2;
    if (!h->in_frame)
        hl_due_join(&h->js->base.due, &h->due);
    hold->op.on_deadline = hl_js_hold_due;
    hold->op.deadline_ms = 1;   /* past */
}

/* The end of a Keel frame of @p life's connection, the VM returned (D1b.2
 * rule 1): a holder due in this frame is completed here. Keel is inside a
 * frame of the connection, so it only records the completion and sends (or
 * closes) when the frame returns. After this the frame touches nothing of
 * the request's holder. */
void hl_js_hold_frame_end(HlJS *js, HlReqLife *life)
{
    if (!life || !life->holder || life->owner != HL_OWNER_RELEASING) return;
    HlAsyncCtx *actx = (HlAsyncCtx *)life->holder;
    HlJsHoldCont *h = (HlJsHoldCont *)actx->cont;
    if (!h->in_frame) return;   /* listed: the exit's */
    /* --vm-thread: standby may have abandoned this entry meanwhile; one
     * atomic claim decides which side ends it (D1b.2 rule 1). */
    HlVmThread *vmt = js->base.vm_thread;
    if (vmt && hl_vmt_on_vm_thread(vmt) &&
        !hl_vmt_claim_complete(hl_vmt_current_http(vmt))) {
        HL_OWNER_NOTE(&life->owner, "frame_complete_refused");
        return;   /* standby's: the loop-side branch cancels the holder */
    }
    HL_OWNER_NOTE(&life->owner, "frame_complete");
    HL_COMPLETION_BEGIN();
    hl_net_op_complete(actx->net_ctx, (HlSuspendOp *)&actx->op);
    HL_COMPLETION_END();
}

/* --vm-thread: the entry's run was abandoned (D1b.2 rule 1). If standby
 * took the claim, act on the recorded owner: HOLDER / RELEASING - cancel the
 * holder (inside the frame: Keel closes the connection when it returns),
 * GONE the one terminal; OP - nothing, that op's resume ends the request.
 * Returns 1 when the caller must touch nothing more of the entry (the
 * completion took the claim, or the owner branch handled it), 0 for FREE
 * and the terminal states: the caller's own finish. */
int hl_js_vmt_abandoned(HlJS *js, HlReqLife *life, const HlVmtHttp *http)
{
    int by = hl_vmt_claimed_by(http);
    if (by == HL_VMT_CLAIM_COMPLETE) return 1;   /* completed in-frame */
    if (!life) return 0;
    switch (life->owner) {
    case HL_OWNER_HOLDER:
    case HL_OWNER_RELEASING:
        if (life->holder) {
            HlAsyncCtx *actx = (HlAsyncCtx *)life->holder;
            HL_OWNER_NOTE(&life->owner, "abandoned_cancel");
            hl_net_op_cancel(js->base.net_ctx, (HlSuspendOp *)&actx->op);
        }
        return 1;
    case HL_OWNER_OP:
        return 1;
    default:
        return 0;
    }
}

/* res.stream() (runtime/js/res_stream.c): the request's holder, FREE to
 * HOLDER (armed now) or HOLDER (adopted). 0, or -1 (refused, nothing
 * changed). */
int hl_js_hold_open(HlJS *js, KlHttpConn *conn, KlHttpRequest *req,
                    HlReqLife *life)
{
    if (!life || !conn) return -1;
    if (life->owner == HL_OWNER_HOLDER && life->holder) {
        HL_OWNER_NOTE(&life->owner, "stream_open");   /* adopted */
        return 0;
    }
    if (life->owner != HL_OWNER_FREE) return -1;
    if (hl_js_hold_arm(js, conn, req, life, NULL) != 0) return -1;
    HL_OWNER_NOTE(&life->owner, "stream_open");
    return 0;
}

/* close() / a failed write (D1a commit): HOLDER to RELEASING. 1 if this
 * call committed it. */
int hl_js_hold_commit(HlJS *js, HlReqLife *life, int clean)
{
    (void)js;
    if (!life || !life->holder || life->owner != HL_OWNER_HOLDER) return 0;
    HL_OWNER_NOTE(&life->owner, "commit");
    hl_js_hold_release((HlAsyncCtx *)life->holder,
                       clean ? HL_JS_HOLD_SEND : HL_JS_HOLD_CUT);
    return life->owner == HL_OWNER_RELEASING;
}

/* The run is over with the request's holder in HOLDER (D1a frame_end:
 * RELEASING): an open stream ends with it - cleanly if @p ok is 1, else cut
 * short (runtime/js/res_stream.c) - and the holder is released with the
 * outcome that matches. @p ok -1: the run was given up (it waits on nothing
 * Hull drives): a stream is cut, a plain response sent as it stands. 1 if
 * there was a holder to release. */
int hl_js_run_end_holder(HlJS *js, HlReqLife *life, int ok)
{
    (void)js;
    if (!life) return 0;
    if (!life->holder || life->owner != HL_OWNER_HOLDER) {
        /* No holder: a stream with no connection (hull test's capture)
         * still ends with the run; the frame answers as for FREE. */
#ifdef HL_ENABLE_HTTP_SERVER
        if (life->stream) (void)hl_js_res_stream_finish(life, ok == 1);
#endif
        return 0;
    }
#ifdef HL_ENABLE_HTTP_SERVER
    int st = hl_js_res_stream_finish(life, ok == 1);   /* -1: no stream */
#else
    int st = -1;   /* no HTTP response stream is composed in this build */
#endif
    int outcome = st >= 0 ? (st ? HL_JS_HOLD_SEND : HL_JS_HOLD_CUT)
                : ok == 1 ? HL_JS_HOLD_SEND : ok == 0 ? HL_JS_HOLD_ERROR : 0;
    hl_js_hold_release((HlAsyncCtx *)life->holder, outcome);
    return 1;
}

int hl_js_entry_park(HlJS *js, JSValue ret, int *state)
{
    int st = (int)JS_PromiseState(js->ctx, ret);
    if (st == JS_PROMISE_PENDING) {
        hl_js_run_jobs(js);
        st = (int)JS_PromiseState(js->ctx, ret);
    }
    *state = st;
    /* The drain failed this run: it held a transaction across a wait
     * (hl_js_run_txn_hold_end), and its jobs were dropped from then on, so
     * its promise is pending, or settled by code from before. Either way
     * the run is failed, never answered as its own code left it (audit
     * 32). With continuations made, they are wired into one record marked
     * txn_held and the run waits: the first to resume fails it without
     * continuing it, through the holder of the connection (as
     * hl_js_run_yield_check's runs). Without, the run is failed now, as a
     * tripped one: the caller answers 500, fails app.main, reschedules the
     * timer, ends the ws callback. Its tag stays failed (audit 33): a
     * reaction it left on a promise Hull does not drive is dropped whenever
     * that promise settles. */
    if (st >= 0 && hl_js_run_tag_failed(js, js->entry_tag)) {
        if (js->last_async_cont) {
            HlJsRunOnce *run = hl_js_run_attach(js, ret);
            if (run) run->txn_held = 1;
            hl_js_run_drop(js, run);
            return 1;
        }
        js->budget_tripped = 1;
        js->budget_txn_failed = 1;
        return 0;
    }
    if (st != JS_PROMISE_PENDING)
        return 0;
    /* D1a frame_end: a run that waits only on a promise Hull does not drive
     * is over. A body read nothing reacts to is not something it waits on
     * (O20): when that read is its only continuation, it is dropped here,
     * and the entry ends as an undriven wait (review L1). */
#ifdef HL_ENABLE_HTTP_SERVER   /* body reads exist only with the server */
    if (js->last_async_cont)
        (void)hl_js_drop_unwaited_read(js, js->active_life, NULL, 0);
#endif
#ifdef HL_ENABLE_WEB_TIMERS
    web_timer_park(js);
#endif
    if (!js->last_async_cont) {
        /* Waiting on a promise Hull does not drive: the entry ends now, but
         * the handler may yet resume - from whichever later entry settles
         * the promise, inside that entry's transaction. Not holding one of
         * its own: the check rolls it back (audit 8 c_db L1), and the run is
         * failed - its tag, so the code after the await never runs (its
         * writes went on in autocommit), and the entry, answered as a
         * tripped one (500, app.main exit 1, ...) rather than as a handler
         * that awaits an undriven promise (an empty 200) (audit 33). */
        if (hl_js_run_yield_check(js, NULL, js->entry_tag)) {
            js->budget_tripped = 1;
            js->budget_txn_failed = 1;
        }
        return 0;
    }
    HlJsRunOnce *run = hl_js_run_attach(js, ret);
    hl_js_run_yield_check(js, run, js->entry_tag);
    hl_js_run_drop(js, run);
    return 1;
}

/* The failed-run set (HlJS.txn_dead_tags) is a sorted array. A tag leaves
 * it only in a sweep, once no job or pending reaction (JS_ForEachLiveJobTag)
 * or registered event listener carries it: nothing of that run can
 * run any more, so nothing is left to drop. A tag that stays is backed by at
 * least one live reaction, job or listener on the JS heap, so the set is
 * bounded by the VM heap limit, not by a count that could evict a live run;
 * the sweep runs when the set has doubled since the last one (at least
 * HL_JS_DEAD_TAG_SWEEP_MIN), which keeps its O(heap) walk amortised over the
 * failures that grew it. */
#define HL_JS_DEAD_TAG_SWEEP_MIN 64

static size_t hl_js_dead_tag_pos(const HlJS *js, uint64_t tag)
{
    size_t lo = 0, hi = js->txn_dead_len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (js->txn_dead_tags[mid] < tag) lo = mid + 1; else hi = mid;
    }
    return lo;
}

typedef struct {
    HlJS          *js;
    unsigned char *live;   /* one flag per txn_dead_tags entry */
} HlJsDeadSweep;

static void hl_js_dead_tag_seen(void *opaque, uint64_t tag)
{
    HlJsDeadSweep *sw = opaque;
    size_t i = hl_js_dead_tag_pos(sw->js, tag);
    if (i < sw->js->txn_dead_len && sw->js->txn_dead_tags[i] == tag)
        sw->live[i] = 1;
}

/* Forget the failed tags no code can run under any more. */
static void hl_js_dead_tag_sweep(HlJS *js)
{
    size_t n = js->txn_dead_len;
    if (n == 0 || !js->rt) return;
    unsigned char *live = hl_alloc_calloc(js->base.alloc, n, 1);
    if (!live) return;   /* keep them all: never forget a live one */
    HlJsDeadSweep sw = { js, live };
    if (JS_ForEachLiveJobTag(js->rt, hl_js_dead_tag_seen, &sw) == 0) {
#ifdef HL_ENABLE_EVENT_TARGET
        /* A retained listener can be invoked synchronously, with no pending
         * promise reaction to keep its abandoned tag in the set. */
        for (HlJsEventOwner *o = js->event_owners; o; o = o->next)
            hl_js_dead_tag_seen(&sw, o->tag);
#endif
        size_t w = 0;
        for (size_t i = 0; i < n; i++)
            if (live[i]) js->txn_dead_tags[w++] = js->txn_dead_tags[i];
        js->txn_dead_len = w;
    }
    hl_alloc_free(js->base.alloc, live, n);
    size_t next = js->txn_dead_len * 2;
    js->txn_dead_sweep_at = next > HL_JS_DEAD_TAG_SWEEP_MIN
                            ? next : HL_JS_DEAD_TAG_SWEEP_MIN;
}

static void hl_js_run_tag_fail(HlJS *js, uint64_t tag)
{
    if (!js || tag == 0) return;
#ifdef HL_ENABLE_WEB_TIMERS
    hl_js_web_timers_end(js, tag);
#endif
    size_t i = hl_js_dead_tag_pos(js, tag);
    if (i < js->txn_dead_len && js->txn_dead_tags[i] == tag) return;
    if (js->txn_dead_len >= js->txn_dead_sweep_at) {
        hl_js_dead_tag_sweep(js);
        i = hl_js_dead_tag_pos(js, tag);
    }
    if (js->txn_dead_len == js->txn_dead_cap) {
        size_t ncap = js->txn_dead_cap ? js->txn_dead_cap * 2 : 16;
        uint64_t *nt = (ncap > SIZE_MAX / sizeof *nt) ? NULL
            : hl_alloc_realloc(js->base.alloc, js->txn_dead_tags,
                               js->txn_dead_cap * sizeof *nt,
                               ncap * sizeof *nt);
        if (!nt) {
            /* The run cannot be named: it must still never run again, so
             * every job is dropped from now on - a VM that cannot hold a few
             * more bytes is failing anyway (hl_js_run_jobs). */
            log_error("[hull:c] out of memory recording a failed run: no "
                      "further promise jobs run on this VM");
            js->txn_dead_oom = 1;
            return;
        }
        js->txn_dead_tags = nt;
        js->txn_dead_cap = ncap;
    }
    memmove(js->txn_dead_tags + i + 1, js->txn_dead_tags + i,
            (js->txn_dead_len - i) * sizeof *js->txn_dead_tags);
    js->txn_dead_tags[i] = tag;
    js->txn_dead_len++;
}

void hl_js_run_tag_abandon(HlJS *js, uint64_t tag)
{
    hl_js_run_tag_fail(js, tag);
}

int hl_js_run_tag_failed(const HlJS *js, uint64_t tag)
{
    if (!js || tag == 0) return 0;
    if (js->txn_dead_oom) return 1;
    size_t i = hl_js_dead_tag_pos(js, tag);
    return i < js->txn_dead_len && js->txn_dead_tags[i] == tag;
}

void hl_js_run_tags_free(HlJS *js)
{
    if (!js) return;
    if (js->txn_dead_tags)
        hl_alloc_free(js->base.alloc, js->txn_dead_tags,
                      js->txn_dead_cap * sizeof *js->txn_dead_tags);
    js->txn_dead_tags = NULL;
    js->txn_dead_len = js->txn_dead_cap = js->txn_dead_sweep_at = 0;
}

int hl_js_run_yield_check(HlJS *js, HlJsRunOnce *run, uint64_t tag)
{
    const char *txn = hl_db_registry_open_txn(js->base.db_registry);
    /* Always NULL only in a DB-less build (the inline stub). */
    // cppcheck-suppress knownConditionTrueFalse
    if (!txn) return 0;
    log_error("[hull:c] a handler waited while a transaction was open on "
              "database connection '%s': other requests use the same "
              "connection while it waits. Commit or roll back first. The "
              "transaction is rolled back and the run fails", txn);
    hl_db_registry_guard_stale_txns(js->base.db_registry);
    if (run) run->txn_held = 1;
    /* And its tag (audit 33): the record stops its continuations, but a
     * reaction it left on a promise Hull does not drive (`const s =
     * hull.sleep(..); BEGIN; ...; await gate; ...; await s`) was queued as
     * soon as another entry settled the gate, and its code ran on, in
     * autocommit, before the sleep's resume failed the run. */
    hl_js_run_tag_fail(js, tag);
    return 1;
}

/* Code no entry waits on stopped with a transaction open (audit 31): roll it
 * back and say so. 1 = there was one. */
static int hl_js_txn_left_open(HlJS *js)
{
    if (!js || hl_db_registry_guard_held()) return 0;
    const char *txn = hl_db_registry_open_txn(js->base.db_registry);
    // cppcheck-suppress knownConditionTrueFalse
    if (!txn) return 0;
    log_error("[hull:c] async code waited while a transaction was open on "
              "database connection '%s': other requests use the same "
              "connection while it waits. Commit or roll back first. The "
              "transaction is rolled back and that code is not continued",
              txn);
    hl_db_registry_guard_stale_txns(js->base.db_registry);
    return 1;
}

int hl_js_run_tag_txn_check(HlJS *js, uint64_t tag)
{
    if (!hl_js_txn_left_open(js)) return 0;
    hl_js_run_tag_fail(js, tag);
    return 1;
}

void hl_js_run_session_switch(HlJS *js)
{
    if (!js) return;
    js->session_switches++;
    hl_db_registry_guard_stale_txns(js->base.db_registry);
}

/* The end of every JS entry (audit 35). Each entry kind ends here instead of
 * with a bare hl_db_registry_guard_stale_txns:
 *
 *   - a request handler            (dispatch.c, hl_js_dispatch)
 *   - a middleware                 (dispatch.c, hl_js_dispatch_middleware)
 *   - a timer                      (timers.c, every way out)
 *   - an SSE handler               (sse.c)
 *   - ws-server on_open / on_message / on_close  (ws.c)
 *   - ws-client callbacks          (mod_ws_client.c, js_ws_client_call)
 *   - app.main's own run           (runtime.c)
 *   - a hull:_task task            (async.c, js_task_run)
 *   - an async op's resume         (async.c, hl_js_async_resume)
 *   - a multipart resume           (mod_request.c, mp_js_pump)
 *   - a hull test case             (mod_test.c)
 *   - the app's module top level   (runtime.c, hl_js_settle_module: a run
 *                                   tag of its own, audit 36)
 *   - a hull test file's top level (runtime.c, vt_js_run_test_file)
 *   - an agent eval / template render (agent/eval.c, agent/template.c)
 *
 * A transaction still open when the entry's code has stopped (its drain
 * done) was opened by that run - the drain already checked any other run's
 * stretch (hl_js_run_jobs) - and the run stopped holding it: forgotten, or
 * left waiting on a promise Hull does not drive (`(async () => { BEGIN; ...;
 * await gate; ...; COMMIT })()` from a synchronous handler, a settled async
 * handler, a middleware, a timer). The bare guard rolled it back and nothing
 * more, so the reaction left on `gate` kept a live tag and, once a later
 * request settled it, the code after the await ran on in autocommit. Here
 * the run's tag is failed too (hl_js_run_tag_fail), so that code never runs.
 * For an entry that only forgot to COMMIT nothing of the run is left to
 * drop, so failing the tag is harmless; the entry's own outcome (a response
 * already decided, a timer's reschedule) is unchanged. Entries that wait
 * (hl_js_entry_park returned 1) already checked their wait; then nothing is
 * open here. Nothing while the guard is held (a test case's live
 * transaction around test.get). A new JS entry must end through this. */
int hl_js_entry_end_txn_check(HlJS *js)
{
    if (!js) return 0;
    int found = 0;
    if (!hl_db_registry_guard_held()) {
        const char *txn = hl_db_registry_open_txn(js->base.db_registry);
        // cppcheck-suppress knownConditionTrueFalse
        if (txn) {
            log_error("[hull:c] a run ended while a transaction was open on "
                      "database connection '%s': it was never committed, or "
                      "its code is waiting on a promise Hull does not drive "
                      "and would go on in autocommit. Commit or roll back "
                      "before the run ends. The transaction is rolled back "
                      "and the run's remaining code is not continued", txn);
            found = 1;
        }
    }
    hl_db_registry_guard_stale_txns(js->base.db_registry);
    if (found) hl_js_run_tag_fail(js, js->entry_tag);
    return found;
}

int hl_js_run_txn_open(HlJS *js)
{
    return js && !js->budget_tripped && !hl_db_registry_guard_held() &&
           hl_db_registry_open_txn(js->base.db_registry) != NULL;
}

void hl_js_run_txn_hold_end(HlJS *js)
{
    const char *txn = hl_db_registry_open_txn(js->base.db_registry);
    log_error("[hull:c] a run's code stopped while a transaction was open on "
              "database connection '%s' and other code was waiting to run: "
              "it would have run inside the transaction. Commit or roll back "
              "before yielding. The transaction is rolled back and the run "
              "fails", txn ? txn : "?");
    hl_db_registry_guard_stale_txns(js->base.db_registry);
    hl_js_run_tag_fail(js, js->entry_tag);
}

/* The end of a resume no entry waits on (audit 31). Its chain - this
 * continuation and the ones its code made in this resume - shares one run
 * record (wired with no handler promise, so each of them comes back here),
 * and a transaction left open fails that record AND the run's tag: the code
 * after the await is not continued. The record alone stopped only Hull ops'
 * resumes; a reaction the chain left on a promise Hull does not drive
 * (`BEGIN; ...; await gate`, the gate settled by a later request) kept the
 * tag, was queued when the gate settled and ran in that request's drain, its
 * writes autocommitted (audit 34). The tag is the entry's, so sibling chains
 * of the same entry stop too: they are that run's code (a synchronous
 * handler has answered already; an entry still waiting - an async handler,
 * app.main, a timer, a ws callback - is failed as one that waited holding a
 * transaction, its completion run once through hl_js_run_claim). */
static void hl_js_unwired_txn_check(HlJS *js, HlJsAsyncCont *jc)
{
    HlJsRunOnce *run = jc->link.once;
    if (js->last_async_cont) {
        HlAsyncCont *nc = (HlAsyncCont *)js->last_async_cont;
        hl_js_run_wire(hl_js_cont_link(nc), js->ctx, JS_UNDEFINED,
                       jc->link.once);
        if (!run) run = hl_js_cont_link(nc)->once;
        js->last_async_cont = NULL;
    }
    if (!hl_js_txn_left_open(js)) return;
    if (run) run->txn_held = 1;
    hl_js_run_tag_fail(js, jc->link.run_tag);
}

int hl_js_notification_gate(JSContext *ctx, HlJS *js, const char *what)
{
    if (!js) return 0;
    /* Compare the executing tag so a live U job in N's drain retains U's
     * authority. Call this at native-effect admission, not pure cleanup. */
    if (js->notification_tag && js->rt &&
        JS_GetJobTag(js->rt) == js->notification_tag) {
        JS_ThrowTypeError(ctx, "%s cannot start in an abort notification", what);
        hl_js_refusal_tag(ctx, HL_REFUSAL_WAIT);
        return -1;
    }
    return 0;
}

int hl_js_async_gate(JSContext *ctx, HlJS *js, const char *what)
{
    if (!js) return 0;
    if (hl_js_notification_gate(ctx, js, what) != 0) return -1;
    /* A run that is over - its deadline passed, its budget spent - does not
     * start an op it would park on (C audit L1): under --vm-thread an
     * abandoned run whose stuck native call returned straight into an op
     * parked after standby had already answered its connection 503. The
     * charge raises the uncatchable trip. */
    if (hl_js_budget_charge(ctx, 0) != 0)
        return -1;
    /* The app's module top level waits on nothing (C audit L4), as Lua's
     * does (`L != active_co`): it runs before the phase-2 sandbox, and its
     * first async op would start the worker pool there. Its code after an
     * await, run later in another run's drain, keeps the top level's tag
     * and is refused too. */
    if (js->in_load ||
        (js->load_tag && js->rt && JS_GetJobTag(js->rt) == js->load_tag)) {
        JS_ThrowTypeError(ctx,
            "%s cannot run at the app's top level: start async work in "
            "app.main, a route handler or a timer", what);
        hl_js_refusal_tag(ctx, HL_REFUSAL_WAIT);
        return -1;
    }
    if (js->in_middleware) {
        JS_ThrowTypeError(ctx,
            "%s cannot run in middleware: middleware is synchronous (it "
            "returns 0 to continue, non-zero to stop); do async work in the "
            "route handler", what);
        hl_js_refusal_tag(ctx, HL_REFUSAL_WAIT);
        return -1;
    }
    if (js->active_life && js->active_life->no_conn) {
        JS_ThrowTypeError(ctx,
            "%s cannot wait in a request test.get dispatches: its response "
            "is gone once test.get returns; test the waiting code from the "
            "test case itself, or through test.run_main", what);
        hl_js_refusal_tag(ctx, HL_REFUSAL_WAIT);
        return -1;
    }
    if (js->active_conn && js->active_life && js->active_life->parked > 0) {
        JS_ThrowTypeError(ctx,
            "%s cannot start while req.multipart() is waiting for more of "
            "the request body; await the multipart read first", what);
        hl_js_refusal_tag(ctx, HL_REFUSAL_WAIT);
        return -1;
    }
    return 0;
}

int hl_js_op_suspend(HlJS *js, struct HlSuspendOp *op)
{
    /* Only for the active request's own op: a connection active with no
     * live life is never suspended (audit 8 H1, hl_js_async_cont_create). */
    if (!js || !js->active_conn || js->in_middleware || !js->active_life ||
        !hl_req_life_live(js->active_life) || js->active_life->parked > 0)
        return -1;
    return hl_net_op_suspend(js->base.net_ctx,
                             (HlReqHandle *)js->active_conn, op);
}

/* --vm-thread (cap/vm_thread.h): an async resume runs on the VM thread. */
static void hl_js_async_resume_impl(HlAsyncCont *self, void *driver);
typedef struct {
    HlAsyncCont *self;
    void *driver;
} hl_js_async_resume_vmt_args;
static void hl_js_async_resume_vmt_job(void *ud)
{
    hl_js_async_resume_vmt_args *a = (hl_js_async_resume_vmt_args *)ud;
    hl_js_async_resume_impl(a->self, a->driver);
}
static void js_async_resume_entry_body(HlAsyncCont *self, void *driver);
static void hl_js_async_resume(HlAsyncCont *self, void *driver)
{
    int cm_saved;
    HL_COMPLETION_ENTRY_SAVE(cm_saved);
    js_async_resume_entry_body(self, driver);
    HL_COMPLETION_ENTRY_RESTORE(cm_saved);
}

static void js_async_resume_entry_body(HlAsyncCont *self, void *driver)
{
    HlJsAsyncCont *jc = (HlJsAsyncCont *)self;
    HlVmThread *vmt = jc->js->base.vm_thread;
    if (vmt && !hl_vmt_on_vm_thread(vmt) && jc->holds && jc->life) {
        HlVmtHttp http = { -1, 0, 0, 0 };
        HlReqLife *life = jc->life;
        HlJS *js = jc->js;
        hl_req_life_retain(life);
        hl_js_async_resume_vmt_args a = { self, driver };
        int rc = hl_vmt_run(vmt, hl_js_async_resume_vmt_job, &a, &http, NULL);
        if (rc == HL_VMT_ABANDONED)
            (void)hl_js_vmt_abandoned(js, life, &http);
        hl_req_life_release(life);
        return;
    }
    if (vmt && !hl_vmt_on_vm_thread(vmt)) {
        hl_js_async_resume_vmt_args a = { self, driver };
        (void)hl_vmt_run(vmt, hl_js_async_resume_vmt_job, &a, NULL, NULL);
        return;
    }
    hl_js_async_resume_impl(self, driver);
}

static void hl_js_async_cancel(HlAsyncCont *self);

/* A request's run is ended here, while it still waits: no code of it may
 * run again once req.state says it is over (§3) - its tag is failed, then
 * the life is killed (failed, unless already committed). */
static void js_req_end_run_now(HlJS *js, HlReqLife *life)
{
    (void)js;
    hl_req_life_kill(life);
}

static void js_async_resume_body(HlAsyncCont *self, void *driver);
static void hl_js_async_resume_impl(HlAsyncCont *self, void *driver)
{
    HlJsAsyncCont *jc = (HlJsAsyncCont *)self;
    HlJS *js = jc->js;
    HlReqLife *fl = jc->holds ? jc->life : NULL;
    HL_OWNER_ENTRY(jc->holds ? (void *)jc->conn : NULL,
                   jc->life ? (void *)&jc->life->owner : NULL, "resume");
    hl_req_life_retain(fl);
    HlReqLife *saved = js->frame_life;
    int saved_kind = js->frame_dispatch;
    js->frame_life = fl;
    js->frame_dispatch = 0;
    js_async_resume_body(self, driver);
    js->frame_life = saved;
    js->frame_dispatch = saved_kind;
    hl_js_hold_frame_end(js, fl);
    hl_req_life_release(fl);
}

static void js_async_resume_body(HlAsyncCont *self, void *driver)
{
    HlJsAsyncCont *jc = (HlJsAsyncCont *)self;
    HlJS *js = jc->js;
    KlHttpConn *conn = jc->conn;
    JSContext *ctx = js->ctx;

    if (!ctx) return;

    /* §3: the request this op belongs to was aborted - its run is over and
     * none of its code runs again. The op's result is dropped, exactly as a
     * cancel drops it (a pool job or a detached op that finished after the
     * commit). */
    if (jc->life && jc->life->terminal == HL_REQ_ABORTED) {
        hl_js_async_cancel(self);
        return;
    }

    /* An op of an app.main that is no longer the one running (test.runMain
     * gave up on it and has started main again since: each invocation is a
     * run of its own, cli_main_tag) is not main's: it must not end, or be
     * reported as, the current one. */
    int stale_main = 0;
    if (jc->cli_main && jc->link.run_tag != js->cli_main_tag) {
        jc->cli_main = 0;
        stale_main = 1;
    }

    /* An entry point: the resumed run gets a budget of its own (it used to
     * inherit whatever count the last entry left - and after one trip,
     * every resume failed at its first poll until the next dispatch). A
     * resume of app.main's own code keeps main's deadline default. */
    hl_js_budget_arm_kind(js, jc->cli_main ? HL_RUN_MAIN
                                           : (HlRunKind)jc->run_kind);
    /* The run that made this op, not a new one: its code after the await
     * runs with that tag (audit 30). */
    hl_js_run_tag_enter(js, jc->link.run_tag);
    js->active_timer = NULL;
    /* A stale transaction is not this run's to join (audit 6 M1). */
    hl_db_registry_guard_stale_txns(js->base.db_registry);

    /* Keel retired this op: if it had the connection suspended, nothing has
     * now (the connection is PROCESSING until this returns), and an op the
     * handler starts below may suspend it in turn. */
    int was_holder = jc->holds;
    hl_js_cont_unhold(jc, hl_owner_op_resumed);
    HlReqLife *frame_life = was_holder ? jc->life : NULL;
    /* The request is over (its run completed, or the client went away): an
     * op left running past it resumes with no request - the connection may
     * already serve another client. */
    if (jc->life && !hl_req_life_live(jc->life)) {
        conn = NULL;
        jc->conn = NULL;
        jc->req  = NULL;   /* names whatever request the slot serves now */
    }

    /* Restore per-request context so C functions called during resume
     * (e.g., another http.async.get) can find the active connection and
     * request (a re-yield's new cont captures js->active_req). Mirrors the
     * Lua path. */
    js->active_conn = conn;
    /* A Keel frame only when this op had the connection: a detached resume
     * (a pool done_fn, a timer) runs outside every frame (net_life.h). */
    js->frame_conn  = was_holder ? conn : NULL;
    js->active_req  = jc->req;
    /* A continuation made before this resume (an un-awaited op a finished
     * synchronous handler left behind) is not part of this run: chained to
     * it, the stale one was handed this run's handler promise and could
     * complete it on its own connection. */
    js->last_async_cont = NULL;

    /* The whole entry is active - its life, timer and teardown hook - before
     * any app code runs: settling the promise below can run some (a `then`
     * getter on Object.prototype, read from an object result), and an op it
     * made with the connection active but no life suspended the connection
     * unaccounted for (audit 8 H1). A re-await inside the handler carries
     * them onto every continuation it makes. */
    js->active_on_complete     = jc->on_complete;
    js->active_on_complete_ctx = jc->on_complete_ctx;
    js->active_life            = jc->life;
    js->active_timer           = jc->timer_ctx;
    js->active_cli_main        = jc->cli_main;

    /* Settle the inner promise with the driver result.
     *
     * A push_result may signal a driver-side error two ways:
     *   1. by THROWING - returning JS_EXCEPTION with a pending exception on ctx
     *      (compute / db / gpu async: `return JS_ThrowInternalError(...)`), or
     *   2. by RETURNING an ordinary value that encodes the error
     *      (worker async resolves with `{ error: msg }`; http/tui resolve with
     *      undefined/null on their own terms).
     * Case 2 is the callback's own contract and must reach `resolve` unchanged.
     * Case 1 must reach `reject`: routing a JS_EXCEPTION through `resolve` FULFILLS
     * the promise with undefined and silently swallows the error (#319). Detect
     * the thrown case by the returned value and reject with the real exception so
     * `await` throws - catchable by the handler, else its promise rejects and the
     * REJECTED branch below writes a 500. Exactly one of resolve/reject fires. */
    /* The run waited holding a transaction (rolled back then): fail it
     * without continuing the handler (hl_js_run_yield_check). */
    int aborted = (jc->link.once && jc->link.once->txn_held) ||
                  hl_js_run_tag_failed(js, jc->link.run_tag);   /* audit 31 */
    /* Why it is dropped: an abandoned app.main's run (its tag failed by
     * test.runMain giving up on it) is not a transaction held across a wait. */
    const char *abort_why = stale_main
        ? "an abandoned test.runMain run resumed; dropped"
        : "waited holding a database transaction";

    if (aborted) {
        /* resolve / reject are freed below, uncalled */
    } else if (driver && jc->push_result) {
        JSValue result = jc->push_result(ctx, driver);
        if (JS_IsException(result)) {
            JSValue exc = JS_GetException(ctx); /* retrieve + clear pending */
            JSValue ret = JS_Call(ctx, jc->reject, JS_UNDEFINED, 1, &exc);
            JS_FreeValue(ctx, ret);
            JS_FreeValue(ctx, exc);
        } else {
            JSValue ret = JS_Call(ctx, jc->resolve, JS_UNDEFINED, 1, &result);
            JS_FreeValue(ctx, ret);
        }
        JS_FreeValue(ctx, result);
    } else {
        JSValue ret = JS_Call(ctx, jc->resolve, JS_UNDEFINED, 0, NULL);
        JS_FreeValue(ctx, ret);
    }

    /* Free resolve/reject - no longer needed */
    JS_FreeValue(ctx, jc->resolve);
    JS_FreeValue(ctx, jc->reject);
    jc->resolve = JS_UNDEFINED;
    jc->reject = JS_UNDEFINED;

    /* Drain microtasks - this continues the handler past the await */
    if (!aborted) {
#ifdef HL_ENABLE_WEB_TIMERS
        /* A timer's microtasks inherit its distinct callback tag. Keep the
         * timer scope through this drain without assigning the request
         * tag to those jobs or changing native authority checks. */
        uint64_t saved_timer_owner = js->web_timer_owner;
        uint64_t saved_timer_tag = js->web_callback_tag;
        if (conn && jc->web_wake_id)
            web_timer_resume(js, jc->web_wake_id);
#endif
        hl_js_run_jobs(js);
#ifdef HL_ENABLE_WEB_TIMERS
        js->web_timer_owner = saved_timer_owner;
        js->web_callback_tag = saved_timer_tag;
        if (was_holder && conn && jc->life && jc->life->attached == 1 &&
            JS_PromiseState(ctx, jc->link.handler_promise) == JS_PROMISE_PENDING)
            web_timer_park(js);
#endif
        /* The drain failed this run (hl_js_run_txn_hold_end): its later
         * jobs were dropped. It ends here as one that waited holding a
         * transaction - forced to failure below, not answered as its code
         * left it (audit 32). The continuations it made before that, and
         * its siblings, share a record marked txn_held, so none of them
         * continues it either. */
        if (hl_js_run_tag_failed(js, jc->link.run_tag)) {
            HlJsRunOnce *once = jc->link.once;
            if (js->last_async_cont) {
                HlAsyncCont *nc = (HlAsyncCont *)js->last_async_cont;
                hl_js_run_wire(hl_js_cont_link(nc), js->ctx,
                               jc->link.handler_promise, jc->link.once);
                if (!once) once = hl_js_cont_link(nc)->once;
                js->last_async_cont = NULL;
            }
            if (jc->link.once) jc->link.once->txn_held = 1;
            if (once) once->txn_held = 1;
            /* The tag stays failed (audit 33): a reaction the run left on
             * a promise Hull does not drive may be queued later. */
            aborted = 1;
        }
    }
    /* No entry waits on this continuation (an un-awaited chain, or an op of
     * another run's job): nothing below checks its wait. A transaction still
     * open now is held across whatever its code awaits - `const p =
     * hull.sleep(20); BEGIN; ...; await p` - and the next entry would run
     * inside it (audit 31). Before the active fields are cleared: the
     * rollback runs while this resume is still the active one. */
    if (!aborted && JS_IsUndefined(jc->link.handler_promise))
        hl_js_unwired_txn_check(js, jc);
    js->active_cli_main = 0;

    js->active_on_complete     = NULL;
    js->active_on_complete_ctx = NULL;
    js->active_life            = NULL;
    js->active_timer           = NULL;

    /* The op's own hold on the connection ends with its resume (a park made
     * during the drain above was refused while it lasted - see the gate). */
    hl_js_cont_unattach(jc);

    /* Check outer handler promise state (per-continuation ref) */
    JSPromiseStateEnum state = JS_PromiseState(ctx, jc->link.handler_promise);
    int wired = !JS_IsUndefined(jc->link.handler_promise);

    /* Over the instruction budget, in this resume or an earlier one of the
     * run: the handler's promise will never settle, so finish the run as a
     * failure now (500, timer rescheduled, ws teardown) rather than leave it
     * suspended for good. */
    int tripped = hl_js_run_tripped(js, &jc->link);
    int forced = (tripped || aborted) && state == JS_PROMISE_PENDING && wired;
    if (forced)
        state = JS_PROMISE_REJECTED;
    if (js->budget_tripped && !conn && !jc->timer_ctx && !wired && jc->cli_main)
        hl_js_cli_main_trip(js, hl_js_trip_reason(js));
    if (aborted && !wired) {
        /* Its run held a transaction across a wait: the code after this
         * await is dropped, not continued (audit 31). */
        if (stale_main)
            log_error("[hull:js] %s", abort_why);
        else
            log_error("[hull:js] async code whose run waited holding a database "
                      "transaction is not continued");
        if (jc->cli_main)
            hl_js_cli_main_trip(js, abort_why);
    }
    /* The handler waits again (not a settled one deferred to its holder,
     * below): checked whether or not this resume started a new op - one made
     * before a BEGIN it ran now (`await pa; BEGIN; ...; await pb`) waits
     * across it all the same (audit 8 M7). */
    int waits_again = state == JS_PROMISE_PENDING && wired;

    /* The handler is done, but an op of its run still has the connection
     * suspended (`hull.sleep(5000)` left running before `res.json`). Sending
     * now forced the connection to SENDING over that live suspension; Keel
     * then released or reused the slot, and the op's completion later drove
     * whatever the slot had become (audit 6 H3). The op completes the run
     * instead and sends the response when it resumes - as the synchronous
     * path does, where Keel waits for the suspension. */
    if ((state == JS_PROMISE_FULFILLED || state == JS_PROMISE_REJECTED) &&
        conn && hl_js_run_defer_to_holder(js, &jc->link, jc->life))
        state = JS_PROMISE_PENDING;

    /* Another continuation of this run already completed the handler (a
     * Promise.race, or an early rejection of a Promise.all): nothing left
     * to finish here - running the completion again rescheduled a timer
     * twice or tore a ws conn down twice. */
    if ((state == JS_PROMISE_FULFILLED || state == JS_PROMISE_REJECTED) &&
        !hl_js_run_claim(&jc->link)) {
        JS_FreeValue(ctx, jc->link.handler_promise);
        jc->link.handler_promise = JS_UNDEFINED;
        jc->conn = NULL;
        jc->timer_ctx = NULL;
        jc->on_complete = NULL;
        js->active_conn = NULL;
        js->frame_conn = NULL;
        js->active_req  = NULL;
        js->last_async_cont = NULL;   /* an un-awaited op belongs to no run */
        (void)hl_js_entry_end_txn_check(js);   /* audit 6 M1, audit 35 */
        if (frame_life) (void)hl_owner_frame_sends(&frame_life->owner);
        return;
    }

    if (state == JS_PROMISE_FULFILLED) {
        /* Handler completed - clean up */
        int cancelled = 0;
        if (jc->timer_ctx) {
            JSValue result = JS_PromiseResult(ctx, jc->link.handler_promise);
            if (JS_IsBool(result) && JS_ToBool(ctx, result) == 0)
                cancelled = 1;
            JS_FreeValue(ctx, result);
        }

        JS_FreeValue(ctx, jc->link.handler_promise);
        jc->link.handler_promise = JS_UNDEFINED;
        jc->conn = NULL;

        js->async_pending = 0;
        js->active_conn = NULL;
        js->frame_conn = NULL;
        js->active_req  = NULL;

        /* Handler that awaited has now completed - its request objects (res,
         * an SSE stream) are done, and run any deferred-teardown hook (e.g.
         * ws on_close conn teardown). §3: its terminal. */
        (void)hl_req_life_commit(jc->life, HL_REQ_COMPLETED, NULL);
        hl_req_life_kill(jc->life);
        if (jc->on_complete) {
            jc->on_complete(js, jc->on_complete_ctx);
            jc->on_complete = NULL;
        }

#ifdef HL_ENABLE_HTTP_SERVER
        /* Finalize + send the resumed handler's response entirely behind the
         * HTTP-feature seam, so this base-runtime object holds NO Keel refs
         * (a compute app composes no HTTP and must link zero Keel). The seam
         * ends a streamed body and transitions the conn to SENDING (required on
         * the poll backend). Mirrors the Lua path (runtime/lua/async.c). An
         * op that ran detached sends through the run's hold op instead. */
        if (conn && was_holder && !hl_js_run_end_holder(js, jc->life, 1) &&
            hl_js_frame_may_send(js, conn, jc->life))
            hl_js_http_resume_send(js, conn, jc->req);
#endif
        if (conn && !was_holder)
            (void)hl_js_run_end_holder(js, jc->life, 1);

        /* Timer async completion: clear in_flight and reschedule.
         * Timers are HTTP-only (app.every / app.daily); CLI builds
         * never set timer_ctx so the branch is dead. */
#ifdef HL_ENABLE_HTTP_SERVER
        if (jc->timer_ctx) {
            HlJSTimer *t = (HlJSTimer *)jc->timer_ctx;
            t->in_flight = 0;
            if (!cancelled)
                hl_js_timer_reschedule(t);
        }
#else
        (void)cancelled;
#endif
    } else if (state == JS_PROMISE_REJECTED) {
        /* Handler error - extract message, write 500. A tripped run cannot
         * run a toString, and its promise may not even be rejected. */
        const char *msg = NULL;
        if (!tripped && !aborted) {
            /* The rejection's toString is app code, run after this resume's
             * drain: with no request active (the life, timer and app.main
             * flag are already cleared), and its jobs drained right after -
             * left queued they ran in the next entry's drain, with that
             * entry's request active (audit 9 M1). The request is over: its
             * res is closed to them. */
            js->active_conn = NULL;
            js->frame_conn = NULL;
            js->active_req  = NULL;
            hl_req_life_kill(jc->life);
            JSValue result = JS_PromiseResult(ctx, jc->link.handler_promise);
            msg = JS_ToCString(ctx, result);
            JS_FreeValue(ctx, result);
            JS_FreeValue(ctx, JS_GetException(ctx));
            hl_js_run_jobs(js);
            js->last_async_cont = NULL;
        }
        const char *shown = msg ? msg : tripped
            ? hl_js_run_once_reason(js, jc->link.once)
            : aborted ? abort_why : "(unknown)";
        if (conn)
            log_error("[hull:c] async js handler error: %s", shown);
        else if (jc->timer_ctx)
            log_error("[hull:timer] error: %s", shown);
        else if (!jc->cli_main)   /* app.main reports its own rejection */
            log_error("[hull:js] async callback error: %s", shown);
        if (msg) JS_FreeCString(ctx, msg);
        /* app.main failed without settling its promise: end the CLI. */
        if (forced && jc->cli_main)
            hl_js_cli_main_trip(js, shown);

        JS_FreeValue(ctx, jc->link.handler_promise);
        jc->link.handler_promise = JS_UNDEFINED;
        jc->conn = NULL;

        js->async_pending = 0;
        js->active_conn = NULL;
        js->frame_conn = NULL;
        js->active_req  = NULL;

        /* Run any deferred-teardown hook (handler rejected after awaiting). */
        hl_req_life_kill(jc->life);
        if (jc->on_complete) {
            jc->on_complete(js, jc->on_complete_ctx);
            jc->on_complete = NULL;
        }

#ifdef HL_ENABLE_HTTP_SERVER
        if (conn && was_holder && !hl_js_run_end_holder(js, jc->life, 0) &&
            hl_js_frame_may_send(js, conn, jc->life))
            hl_js_http_resume_error_limit(js, conn, jc->req,   /* 500 / 503 + send */
                hl_js_run_once_hit_limit(js, jc->link.once));
#endif
        if (conn && !was_holder)
            (void)hl_js_run_end_holder(js, jc->life, 0);

        /* Timer error: clear in_flight and reschedule anyway. CLI
         * builds have no timers. */
#ifdef HL_ENABLE_HTTP_SERVER
        if (jc->timer_ctx) {
            HlJSTimer *t = (HlJSTimer *)jc->timer_ctx;
            t->in_flight = 0;
            hl_js_timer_reschedule(t);
        }
#endif
    } else {
        /* PENDING - handler re-yielded (another async op in flight). The
         * new continuations - of either type, HlJsAsyncCont or HlJsMpCont -
         * join THIS run, so the run still completes exactly once across old
         * and new continuations. */
        HlJsRunOnce *run = jc->link.once;
        int rewired = js->last_async_cont != NULL;
        if (js->last_async_cont) {
            HlAsyncCont *nc = (HlAsyncCont *)js->last_async_cont;
            hl_js_run_wire(hl_js_cont_link(nc), ctx, jc->link.handler_promise,
                           jc->link.once);
            if (!run) run = hl_js_cont_link(nc)->once;
            js->last_async_cont = NULL;
        }
        /* A run an entry waits on (a request, a timer, a ws or ws-client
         * callback, app.main) waits again: not holding a transaction - on a
         * new op, an earlier one, or a promise Hull does not drive. */
        if (waits_again)
            hl_js_run_yield_check(js, run, jc->link.run_tag);
        /* A request still waiting must keep its connection suspended until
         * the run completes: Keel otherwise sends the response as it stands
         * when this resume returns (an empty 200), while the handler goes on
         * to write into a connection that serves another client by then. */
        if (conn && wired && jc->life && hl_req_life_live(jc->life)) {
            int suspended = hl_owner_suspended(jc->life->owner);
            if (!suspended && !was_holder) {
                HL_OWNER_NEVER("a detached resume found the connection free");
                /* Nothing suspends it, and this resume is not inside Keel's
                 * completion of it: no way left to answer it. */
                js_req_end_run_now(js, jc->life);
                if (run) run->done = 1;
            } else if (!suspended) {
                /* Nothing suspends it now: this op had it, and the handler
                 * started no op that took it over. */
                if (jc->life->attached > 0) {
                    if (hl_js_hold_arm(js, conn, jc->req, jc->life, run) != 0) {
                        log_error("[hull:c] async js handler: cannot keep the "
                                  "request waiting; it is answered 500");
                        js_req_end_run_now(js, jc->life);
                        if (run) run->done = 1;
#ifdef HL_ENABLE_HTTP_SERVER
                        hl_js_http_resume_error(js, conn, jc->req);
#endif
                    }
                } else {
                    log_warn("[hull:c] handler awaits a promise Hull does not "
                             "drive; the request ends now and its res is closed");
                    js_req_end_run_now(js, jc->life);
                    if (run) run->done = 1;
                }
            } else if (run && jc->life->holder &&
                       jc->life->owner == HL_OWNER_HOLDER &&
                       jc->life->attached == 0) {
                /* Only the hold keeps it: no op of the run is left. */
                log_warn("[hull:c] handler awaits a promise Hull does not "
                         "drive; the request ends now and its res is closed");
                js_req_end_run_now(js, jc->life);
                run->done = 1;
                (void)hl_js_run_end_holder(js, jc->life, -1);
            }
        }
        /* A detached run (a timer, a ws on_close) waiting on nothing Hull
         * drives: this resume wired no continuation, and no other one of the
         * run is left (this one is its only reference) to finish it. A
         * timer stayed in_flight - never to fire again - and an on_close
         * never tore its conn down, which then leaked into JS_FreeRuntime
         * (audit 22). It ends here, as a request's run does above. */
        if (!conn && wired && !rewired && run && run->refs == 1 && !run->hold &&
            (jc->on_complete || jc->timer_ctx) && hl_js_run_claim(&jc->link)) {
            log_warn("[hull:js] async callback awaits a promise Hull does not "
                     "drive; its run ends now");
            if (jc->on_complete) {
                jc->on_complete(js, jc->on_complete_ctx);
                jc->on_complete = NULL;
            }
#ifdef HL_ENABLE_HTTP_SERVER
            if (jc->timer_ctx) {
                HlJSTimer *t = (HlJSTimer *)jc->timer_ctx;
                t->in_flight = 0;
                hl_js_timer_reschedule(t);
            }
#endif
            jc->timer_ctx = NULL;
        }
        JS_FreeValue(ctx, jc->link.handler_promise);
        jc->link.handler_promise = JS_UNDEFINED;
        jc->conn = NULL;
        /* Waiting again: the next run (another request, middleware) must
         * not find this request as the active one. */
        js->active_conn = NULL;
        js->frame_conn = NULL;
        js->active_req  = NULL;
    }
    /* An un-awaited op made by a handler that settled belongs to no run. */
    js->last_async_cont = NULL;
    /* The run is over or parked: roll back a transaction left open (audit 6
     * M1). Only now, after the re-wait's hl_js_run_yield_check: run before
     * it, the guard rolled the transaction back unseen and the handler
     * resumed later without it (audit 6 M2). */
    (void)hl_js_entry_end_txn_check(js);   /* audit 6 M1, audit 35 */
    /* Last: Keel sends the response, and may serve the connection's next
     * request from inside this call. */
    if (frame_life) (void)hl_owner_frame_sends(&frame_life->owner);
}

/*
 * Cancel the JS handler - free promise refs without invoking.
 * Called when connection closes while handler is suspended.
 */
static void hl_js_async_cancel(HlAsyncCont *self)
{
    HlJsAsyncCont *jc = (HlJsAsyncCont *)self;
    HlJS *js = jc->js;
    JSContext *ctx = js->ctx;

    /* Free resolve/reject without calling them */
    JS_FreeValue(ctx, jc->resolve);
    JS_FreeValue(ctx, jc->reject);
    jc->resolve = JS_UNDEFINED;
    jc->reject = JS_UNDEFINED;

    /* Wired into a run: the entry parked on it, so the handler's end is
     * this run's. A continuation never wired is an op the entry did not
     * await (`http.fetch(x)` in a synchronous ws on_close or timer handler):
     * that entry already ended, and ran its own completion, when it
     * returned (audit 21). */
    int wired = !JS_IsUndefined(jc->link.handler_promise);

    /* Free the per-continuation handler promise */
    if (!JS_IsUndefined(jc->link.handler_promise)) {
        JS_FreeValue(ctx, jc->link.handler_promise);
        jc->link.handler_promise = JS_UNDEFINED;
    }
    /* Its connection is gone (and its pool slot may be reused): nothing
     * may still name it as the active one. */
    if (js->active_conn == jc->conn) {
        js->active_conn = NULL;
        js->frame_conn = NULL;
        js->active_req  = NULL;
    }
    /* ...and the snapshot its 500 would have kept (audit 12). */
    hl_res_base_forget_conn(&js->res_bases, jc->conn);
    jc->conn = NULL;
    int was_attached_holder = jc->holds;
    hl_js_cont_unattach(jc);
    hl_js_cont_unhold(jc, hl_owner_gone);
    /* The connection is gone: so is the request every `res` / stream object
     * of this handler points into. Held by this op, the hangup is the
     * request's abort (§3); a detached op cancelled (teardown, an abort's
     * retirement) leaves the commit to whoever caused it. */
    if (was_attached_holder) hl_js_req_commit_hangup(js, jc->life);
    hl_req_life_kill(jc->life);

    /* The handler will never complete, so this is its end too, as in Lua's
     * cancel: run the completion hook (a ws on_close's conn teardown) and
     * end a timer handler's flight. Skipped, a ws on_close parked across a
     * teardown kept its conn object alive, and JS_FreeRuntime aborted on
     * the leaked object (audit 19). Once per run: another continuation of
     * it may already have completed the handler. Only for a wired one: an
     * un-awaited op's hook named a ws conn the synchronous on_close had
     * already freed, so the cancel tore down freed memory, and its
     * timer_ctx ended a later flight of the timer (audit 21). */
    if (wired && hl_js_run_claim(&jc->link)) {
        if (jc->on_complete)
            jc->on_complete(js, jc->on_complete_ctx);
#ifdef HL_ENABLE_HTTP_SERVER
        /* Rescheduled unless the runtime is shutting down
         * (hl_js_timer_reschedule refuses then). */
        if (jc->timer_ctx) {
            HlJSTimer *t = (HlJSTimer *)jc->timer_ctx;
            t->in_flight = 0;
            hl_js_timer_reschedule(t);
        }
#endif
    }
    jc->on_complete = NULL;
    jc->timer_ctx = NULL;
}

/*
 * Destroy the cont struct. Does NOT free the promise refs - that's
 * managed by the resume/cancel functions above.
 */
static void hl_js_async_destroy(HlAsyncCont *self)
{
    HlJsAsyncCont *jc = (HlJsAsyncCont *)self;
    /* resume/cancel already resolved-or-freed and set these to UNDEFINED (so this
     * is a no-op on those paths). When destroy runs WITHOUT a prior resume/cancel
     * (e.g. an immediate scheduling-failure teardown, or a submit-failure cleanup),
     * it is the sole owner of the resolve/reject capability values - free them here
     * so they never leak. JS_FreeValue is a no-op on UNDEFINED. */
    if (jc->js && jc->js->ctx) {
        JS_FreeValue(jc->js->ctx, jc->resolve);
        JS_FreeValue(jc->js->ctx, jc->reject);
    }
    /* Never leave dispatch a pointer to a freed continuation: a failure path
     * that destroys a just-registered cont left last_async_cont dangling, and
     * dispatch then attached the handler promise to freed memory. */
    if (jc->js && jc->js->last_async_cont == jc)
        jc->js->last_async_cont = jc->link.unwired_prev   /* keep the run's chain */
            ? (void *)((char *)jc->link.unwired_prev - offsetof(HlJsContHead, link))
            : NULL;
    hl_js_run_unlink(&jc->link, jc->js ? jc->js->ctx : NULL);
    hl_js_cont_unattach(jc);   /* a never-armed op held nothing */
    hl_js_cont_unhold(jc, hl_owner_undo_op);
    hl_req_life_release(jc->life);
    HL_LC_ADD(js_conts, -1);
    hl_alloc_free(jc->alloc, jc, sizeof(HlJsAsyncCont));
}

/*
 * Create a JS async continuation. Takes ownership of resolve/reject
 * JSValues (caller must not free them).
 * push_result: called on resume to convert driver result to JSValue.
 *              NULL for sleep (no result to push).
 */
/* set_handler_promise vtable slot for HlJsAsyncCont - accessed via
 * the public hl_js_async_cont_set_handler_promise dispatcher (which
 * just calls cont->set_handler_promise). Each JS cont type defines
 * its own setter; the dispatcher no longer cares about the concrete
 * cont type. */
static void hl_js_async_cont_set_handler_promise_impl(HlAsyncCont *self,
                                                         void *ctx_v,
                                                         void *promise_v)
{
    hl_js_run_wire(hl_js_cont_link(self), (JSContext *)ctx_v,
                   *(JSValue *)promise_v, NULL);
}

HlAsyncCont *hl_js_async_cont_create(HlJS *js,
                                              JSValue resolve,
                                              JSValue reject,
                                              HlAllocator *alloc,
                                              JSValue (*push_result)(JSContext *, void *))
{
    /* No op of a request starts while one of its reads is parked: the read
     * has the connection, and an op made beside it would run detached with
     * no frame left to answer the request. hl_js_async_gate refuses this
     * too, but a binding runs app code after its gate (an argument's
     * toString, an option getter) that can park a read; every op is made
     * here, so the rule holds whatever ran before. NULL, with the coded
     * refusal pending: the caller frees what it made and returns it. */
    if (js->active_conn && js->active_life && hl_req_life_live(js->active_life) &&
        js->active_life->parked > 0) {
        JS_ThrowTypeError(js->ctx,
            "an async operation cannot start while req.multipart() is waiting "
            "for more of the request body; await the multipart read first");
        hl_js_refusal_tag(js->ctx, HL_REFUSAL_WAIT);
        return NULL;
    }
    HlJsAsyncCont *jc = hl_alloc_malloc(alloc, sizeof(HlJsAsyncCont));
    if (!jc) return NULL;
    HL_LC_ADD(js_conts, 1);

    jc->base.resume              = hl_js_async_resume;
    jc->base.cancel              = hl_js_async_cancel;
    jc->base.destroy             = hl_js_async_destroy;
    jc->base.set_handler_promise = hl_js_async_cont_set_handler_promise_impl;
    jc->base.due    = &js->base.due;
#ifdef HL_ENABLE_WEB_TIMERS
    jc->web_wake_id = 0;
#endif
    jc->js          = js;
    jc->resolve     = resolve;
    jc->reject      = reject;
    jc->alloc       = alloc;
    jc->push_result = push_result;

    /* Code of another run is running (audit 30): a job this entry's drain
     * runs because this entry settled a promise that run awaited - a handler
     * whose request already ended, waiting on a promise Hull does not drive,
     * or a timer's / ws callback's run. None of the active entry is its: as
     * the active request's op it suspended that request's connection, and
     * the request's client waited for it; chained into this entry's run it
     * could complete it. It runs detached and belongs to no run - except
     * app.main's, whose own code it may be (main awaiting a promise a
     * ws-client callback settles). Its resume re-enters its own run's tag. */
    if (hl_js_run_foreign(js)) {
        jc->conn            = NULL;
        jc->req             = NULL;
        jc->timer_ctx       = NULL;
        jc->on_complete     = NULL;
        jc->on_complete_ctx = NULL;
        jc->life            = NULL;
        jc->cli_main        = js->cli_main_active && js->cli_main_tag != 0 &&
                              JS_GetJobTag(js->rt) == js->cli_main_tag;
        jc->run_kind        = HL_RUN_ENTRY;
        jc->attached        = 0;
        jc->holds           = 0;
        jc->link.handler_promise = JS_UNDEFINED;
        jc->link.once            = NULL;
        jc->link.unwired_prev    = NULL;
        jc->link.run_tag         = JS_GetJobTag(js->rt);
        HL_OWNER_NOTE(NULL, "wait conn=0");
        return &jc->base;
    }

    /* Capture per-request connection so multiple connections can be
     * suspended concurrently without clobbering each other.
     * handler_promise is set later by dispatch (two-step wiring). */
    jc->conn            = js->active_conn;
    jc->req             = js->active_req;
    jc->timer_ctx       = js->active_timer;  /* inherit timer ctx if in timer callback */
    jc->on_complete     = js->active_on_complete;     /* deferred-teardown hook */
    jc->on_complete_ctx = js->active_on_complete_ctx;
    jc->life            = js->active_life;
    jc->cli_main        = js->active_cli_main;
    jc->run_kind        = js->run_kind;   /* the resume's deadline (§6.2) */
    hl_req_life_retain(jc->life);
    /* An op belongs to a request only while the request's live life is the
     * active one. App code can run while a connection is active and its life
     * is not - an Object.prototype `then` getter that a resume's resolve
     * reads, an inherited setter - and an op made there suspended the
     * connection uncounted in life->owner / attached: the response then went
     * out over that live suspension, and the op's completion drove whatever
     * the slot served next (audit 8 H1). Such an op runs detached. */
    if (!jc->life || !hl_req_life_live(jc->life)) {
        jc->conn = NULL;
        jc->req  = NULL;
    }
    /* An op of a request counts until its resume is over: a multipart park
     * in that time is refused (mod_request.c). The first one suspends the
     * connection (hl_js_cont_suspend_conn); one made while another has it
     * suspended runs detached and still belongs to the request's run. */
    jc->attached        = 0;
    jc->holds           = 0;
    if (jc->conn) {
        jc->attached = 1;
        jc->life->attached++;
        jc->holds = hl_owner_take_op(&jc->life->owner);
    }
    HL_OWNER_NOTE(jc->life ? &jc->life->owner : NULL,
                  jc->holds ? "wait conn=1" : "wait conn=0");
    /* Chained behind an earlier, not yet wired continuation of the same
     * run (a parallel await, of either type), and made the last one so
     * dispatch / resume can wire the handler promise. */
    hl_js_run_push(js, &jc->base);

    return &jc->base;
}

/*
 * Set the outer handler promise on a continuation.
 *
 * Called by hl_js_dispatch after detecting a PENDING handler return,
 * since the handler promise only exists after JS_Call returns. The
 * cont may be any JS cont type (HlJsAsyncCont, HlJsMpCont, …) - each
 * sets its own `set_handler_promise` vtable slot in async.h's
 * HlAsyncCont, so this dispatcher is just a thin pass-through.
 */
void hl_js_async_cont_set_handler_promise(HlAsyncCont *cont,
                                            JSContext *ctx,
                                            JSValue promise)
{
    if (cont && cont->set_handler_promise)
        cont->set_handler_promise(cont, ctx, &promise);
}

/* ── hull.sleep(ms) ───────────────────────────────────────────────── */

/*
 * hull.sleep(ms) - return a Promise that resolves after `ms` milliseconds.
 * Uses KlAsyncOp deadline (no driver, no FD). The Keel deadline sweep
 * fires hl_async_on_deadline_sleep, which calls kl_async_complete.
 */
/*
 * Set the timer context on a JS async continuation.
 * Called by the timer trampoline so that async resume can reschedule.
 */
void hl_js_async_cont_set_timer(HlAsyncCont *cont, void *timer)
{
    HlJsAsyncCont *jc = (HlJsAsyncCont *)cont;
    jc->timer_ctx = timer;
}

typedef struct HlJsSleepTimer {
    struct HlJsSleepTimer *next;
    HlJS *js;
    HlAsyncCtx *ctx;
    uint64_t id;
} HlJsSleepTimer;

/* --vm-thread (cap/vm_thread.h): a hull.sleep wake runs on the VM thread. */
static void js_sleep_timer_fire_impl(void *user);
typedef struct {
    void *user;
} js_sleep_timer_fire_vmt_args;
static void js_sleep_timer_fire_vmt_job(void *ud)
{
    js_sleep_timer_fire_vmt_args *a = (js_sleep_timer_fire_vmt_args *)ud;
    js_sleep_timer_fire_impl(a->user);
}
static void js_sleep_timer_fire(void *user)
{
    HlDueList *due = &((HlJsSleepTimer *)user)->js->base.due;
    HlVmThread *vmt = ((HlJsSleepTimer *)user)->js->base.vm_thread;
    if (vmt && !hl_vmt_on_vm_thread(vmt)) {
        js_sleep_timer_fire_vmt_args a = { user };
        (void)hl_vmt_run(vmt, js_sleep_timer_fire_vmt_job, &a, NULL, NULL);
    } else {
        js_sleep_timer_fire_impl(user);
    }
    hl_due_exit(due);   /* the baton is back */
}

static void js_sleep_timer_fire_impl(void *user)
{
    HlJsSleepTimer *t = user;
    HlJsSleepTimer **link = &t->js->sleep_timers;
    while (*link && *link != t) link = &(*link)->next;
    if (*link) *link = t->next;
    HlAsyncCtx *ctx = t->ctx;
    HlAllocator *alloc = t->js->base.alloc;
    hl_alloc_free(alloc, t, sizeof *t);
    hl_async_ctx_resume_detached(ctx);
}

void hl_js_sleep_cancel_pending(HlJS *js)
{
    if (!js) return;
    while (js->sleep_timers) {
        HlJsSleepTimer *t = js->sleep_timers;
        js->sleep_timers = t->next;
        if (js->base.async_ctx)
            hl_async_backend()->timer_cancel(js->base.async_ctx, t->id);
        hl_async_ctx_cancel(t->ctx);
        hl_alloc_free(js->base.alloc, t, sizeof *t);
    }
}

static JSValue js_hull_sleep(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    (void)this_val;

    if (argc < 1)
        return JS_ThrowTypeError(ctx, "hull.sleep requires (ms)");

    int64_t ms;
    if (JS_ToInt64(ctx, &ms, argv[0]) != 0)
        return JS_EXCEPTION;

    if (ms <= 0)
        return JS_UNDEFINED; /* no-op for zero/negative */

    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.async_ctx)
        return JS_ThrowInternalError(ctx,
            "hull.sleep() requires an active event loop");
    if (hl_js_async_gate(ctx, js, "hull.sleep()") != 0)
        return JS_EXCEPTION;
    if (hl_js_db_refuse_wait(ctx, "hull.sleep()")) return JS_EXCEPTION;

    KlHttpServer *server = js->server;

    /* Create async ctx */
    HlAsyncCtx *actx = hl_async_ctx_create(server, js->base.net_ctx, js->base.alloc);
    if (!actx)
        return JS_HasException(ctx) ? JS_EXCEPTION
                                    : JS_ThrowInternalError(ctx, "hull.sleep(): out of memory");

    /* Create Promise and get resolve/reject functions */
    JSValue resolving_funcs[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    if (JS_IsException(promise)) {
        hl_async_ctx_free(actx);
        return JS_EXCEPTION;
    }

    /* Create JS continuation - takes ownership of resolve/reject.
     * No push_result - sleep has no return value. */
    HlAsyncCont *cont = hl_js_async_cont_create(js,
                                                  resolving_funcs[0],
                                                  resolving_funcs[1],
                                                  js->base.alloc,
                                                  NULL);
    if (!cont) {
        JS_FreeValue(ctx, resolving_funcs[0]);
        JS_FreeValue(ctx, resolving_funcs[1]);
        JS_FreeValue(ctx, promise);
        hl_async_ctx_free(actx);
        return JS_HasException(ctx) ? JS_EXCEPTION
                                    : JS_ThrowInternalError(ctx, "hull.sleep(): out of memory");
    }
    actx->cont = cont;
    actx->driver = NULL;
    actx->free_driver = NULL;

    if (hl_js_cont_suspend_conn(cont)) {
        /* Attached mode: use KlAsyncOp deadline via kl_async_suspend */
        actx->op.deadline_ms = hl_async_backend()->monotonic_ms() + (uint64_t)ms;
        actx->op.on_deadline = hl_async_on_deadline_sleep;
        actx->detached = 0;

        if (hl_js_op_suspend(js, (HlSuspendOp *)&actx->op) < 0) {
            /* Never armed: destroy frees resolve / reject. cancel() would also
             * end the still-running handler's request life. */
            actx->cont->destroy(actx->cont);
            hl_async_ctx_free(actx);
            JS_FreeValue(ctx, promise);
            return JS_ThrowInternalError(ctx,
                "hull.sleep(): failed to suspend connection");
        }
    } else {
        /* Detached mode: schedule via the async backend vtable. The
         * underlying loop is the same one KlHttpServer drives (wrapped in
         * serve.c::wire_caps), so the timer fires alongside HTTP work. */
        actx->detached = 1;

        const HlAsyncBackend *be = hl_async_backend();
        HlJsSleepTimer *t = hl_alloc_calloc(js->base.alloc, 1, sizeof *t);
        uint64_t tid = t ? be->timer_add(js->base.async_ctx, (uint64_t)ms,
                                       js_sleep_timer_fire, t) : 0;
        if (tid == 0) {
            /* Never armed: destroy frees resolve / reject. cancel() would also
             * end the still-running handler's request life. */
            actx->cont->destroy(actx->cont);
            hl_async_ctx_free(actx);
            hl_alloc_free(js->base.alloc, t, sizeof *t);
            JS_FreeValue(ctx, promise);
            return JS_ThrowInternalError(ctx,
                "hull.sleep(): failed to add timer");
        }
        t->ctx = actx;
        t->js = js;
        t->id = tid;
        t->next = js->sleep_timers;
        js->sleep_timers = t;
    }

    return promise;
}

/* ── hull:_task - detached tasks ─────────────────────────────────── */

/*
 * _task.spawn(fn) - run fn later, on a loop turn of its own, as a run that
 * belongs to nothing: no request, timer, ws callback or app.main is active
 * while it runs, so every op it makes runs detached and nothing it does
 * reaches its spawner's connection, response or completion. The JS twin of
 * Lua's hull._spawn, except that the body never starts inside the
 * spawner's entry: it is queued on a zero-delay loop timer, so it runs
 * after that entry - and the response a synchronous handler produced - is
 * over.
 *
 * The task is an entry like any other: its own instruction budget, a
 * stale transaction rolled back before and after it, its queued jobs
 * drained, an async body's continuations wired into one run (whose wait is
 * checked for an open transaction). A throw or a rejection is logged, never
 * raised into the spawner, which has moved on.
 *
 * Stdlib-only (an underscore module): auth-flows defers its mail with it,
 * so that work runs after the response in every path.
 */

typedef struct HlJsTask {
    struct HlJsTask *next;
    struct HlJsTask *prev;
    HlJS            *js;
    JSValue          fn;
    uint64_t         timer_id;
    int              abort_timeout;
#ifdef HL_ENABLE_WEB_TIMERS
    int32_t web_id, period;
    uint64_t web_owner, web_due;
    HlAsyncTeardown track;
#endif
} HlJsTask;

static void js_task_unlink(HlJsTask *t)
{
    if (t->prev) t->prev->next = t->next;
    else         t->js->tasks = t->next;
    if (t->next) t->next->prev = t->prev;
    t->next = t->prev = NULL;
}

static void js_task_log(HlJS *js, JSValueConst err)
{
    const char *msg = js->budget_tripped ? NULL : JS_ToCString(js->ctx, err);
    log_error("[hull:js] spawned task error: %s",
              msg ? msg : js->budget_tripped ? hl_js_trip_reason(js)
                                             : "(unknown)");
    if (msg) JS_FreeCString(js->ctx, msg);
    /* A toString can throw: leave nothing pending for the next run. */
    JS_FreeValue(js->ctx, JS_GetException(js->ctx));
}

/* --vm-thread (cap/vm_thread.h): a hull:_task run runs on the VM thread. */
static void js_task_fire_impl(void *user);
typedef struct {
    void *user;
} js_task_fire_vmt_args;
static void js_task_fire_vmt_job(void *ud)
{
    js_task_fire_vmt_args *a = (js_task_fire_vmt_args *)ud;
    js_task_fire_impl(a->user);
}
static void js_task_fire(void *user)
{
    HlVmThread *vmt = ((HlJsTask *)user)->js->base.vm_thread;
    if (vmt && !hl_vmt_on_vm_thread(vmt)) {
        js_task_fire_vmt_args a = { user };
        (void)hl_vmt_run(vmt, js_task_fire_vmt_job, &a, NULL, NULL);
        return;
    }
    js_task_fire_impl(user);
}

#ifdef HL_ENABLE_WEB_TIMERS
#include "web_timers.h"
#endif

#ifdef HL_ENABLE_ABORT_SIGNAL
int hl_js_task_schedule_abort_timeout(HlJS *js, JSValueConst fn,
                                      uint64_t delay_ms)
{
    if (!js || !js->base.async_ctx || js->base.shutting_down ||
        js->abort_timeout_count >= HL_ABORT_TIMEOUT_MAX_PENDING) return -1;
    HlJsTask *t = hl_alloc_calloc(js->base.alloc, 1, sizeof *t);
    if (!t) return -1;
    t->js = js;
    t->fn = JS_DupValue(js->ctx, fn);
    t->abort_timeout = 1;
    t->prev = NULL;
    t->next = (HlJsTask *)js->tasks;
    if (t->next) t->next->prev = t;
    js->tasks = t;
    t->timer_id = hl_async_backend()->timer_add(js->base.async_ctx, delay_ms,
                                                js_task_fire, t);
    if (t->timer_id == 0) {
        js_task_unlink(t);
        JS_FreeValue(js->ctx, t->fn);
        hl_alloc_free(js->base.alloc, t, sizeof *t);
        return -1;
    }
    ++js->abort_timeout_count;
    return 0;
}
#endif

static void js_task_fire_impl(void *user)
{
    HlJsTask *t = (HlJsTask *)user;
    HlJS *js = t->js;
    JSContext *ctx = js->ctx;
    JSValue fn = t->fn;
    if (t->abort_timeout) {
        assert(js->abort_timeout_count > 0);
        --js->abort_timeout_count;
    }
#ifdef HL_ENABLE_WEB_TIMERS
    uint64_t owner = t->web_owner;
    uint64_t saved_owner = js->web_timer_owner;
    uint64_t saved_callback_tag = js->web_callback_tag;
    if (t->web_id) {
        /* Retain the callback across self-cancellation and never touch the
         * record after entering JS. The fired timer handle is already gone. */
        fn = JS_DupValue(ctx, fn);
        t->timer_id = 0;
        if (t->period && !js->base.shutting_down) {
            t->web_due = hl_async_backend()->monotonic_ms() + (uint64_t)t->period;
            t->timer_id = hl_async_backend()->timer_add(js->base.async_ctx,
                (uint64_t)t->period, js_task_fire, t);
            if (!t->timer_id) log_error("[hull:timer] interval rearm refused");
        }
        if (!t->timer_id) web_timer_stop(&t->track, NULL);
    } else
#endif
    {
        js_task_unlink(t);
        hl_alloc_free(js->base.alloc, t, sizeof *t);
    }

    /* What this clobbers, put back after (audit 9 L1). From the event loop
     * nothing is active. But `hull test` pumps the loop while an async case
     * is parked on a promise, so the task fires inside the case's run: it
     * re-armed the case's budget (and a task that tripped failed the case
     * as over the limit) and cleared the case's active state. */
    KlHttpConn   *save_conn        = js->active_conn;
    KlHttpRequest *save_req        = js->active_req;
    void         *save_timer       = js->active_timer;
    struct HlReqLife *save_life    = js->active_life;
    void        (*save_on_complete)(struct HlJS *, void *) = js->active_on_complete;
    void         *save_on_complete_ctx = js->active_on_complete_ctx;
    int           save_cli_main    = js->active_cli_main;
    void         *save_last_cont   = js->last_async_cont;
    int           save_pending     = js->async_pending;
    int64_t       save_count       = js->instruction_count;
    int           save_tripped     = js->budget_tripped;
    int           save_timed_out   = js->budget_timed_out;
    int           save_txn_failed  = js->budget_txn_failed;
    /* The interrupted run's wall-clock deadline: the arm below sets the
     * task's own (cap/run_watchdog.h). */
    uint64_t      save_deadline    = hl_run_watch_save(&js->run_watch);
    /* And its run tag, which the arm below replaces (audit 30). */
    uint64_t      save_entry_tag   = js->entry_tag;
    uint64_t      save_job_tag     = JS_GetJobTag(js->rt);
#ifdef HL_ENABLE_DB
    /* The arm below rebinds this thread's SQL budget to this run. */
    HlDbBudgetBinding save_budget  = hl_db_budget_current();
#endif

    /* Nothing of whatever ran last is active (an op made now captures all
     * of it), and the run has a budget of its own. */
    js->active_conn            = NULL;
    js->active_req             = NULL;
    js->active_timer           = NULL;
    js->active_life            = NULL;
    js->active_on_complete     = NULL;
    js->active_on_complete_ctx = NULL;
    js->active_cli_main        = 0;
    js->last_async_cont        = NULL;
    js->async_pending          = 0;
    hl_js_budget_arm(js);
#ifdef HL_ENABLE_WEB_TIMERS
    /* Never install the parent job tag or native request on a timer. */
    js->web_callback_tag = js->entry_tag;
    js->web_timer_owner = owner;
#endif
    hl_db_registry_guard_stale_txns(js->base.db_registry);   /* audit 6 M1 */

    JSValue ret = JS_Call(ctx, fn, JS_UNDEFINED, 0, NULL);
    JS_FreeValue(ctx, fn);
    if (JS_IsException(ret)) {
        JSValue exc = JS_GetException(ctx);
        js_task_log(js, exc);
        JS_FreeValue(ctx, exc);
    } else {
        /* An async body is a run: its continuations are wired to its
         * promise, whose rejection after a wait the resume logs. */
        int st;
        (void)hl_js_entry_park(js, ret, &st);
        if (st == JS_PROMISE_REJECTED) {
            JSValue reason = JS_PromiseResult(ctx, ret);
            js_task_log(js, reason);
            JS_FreeValue(ctx, reason);
        }
    }
    JS_FreeValue(ctx, ret);
    hl_js_run_jobs(js);
    js->last_async_cont = NULL;   /* an un-awaited op belongs to no run */
    (void)hl_js_entry_end_txn_check(js);   /* audit 6 M1, audit 35 */

    /* Back to whatever run the task interrupted (see above). Its own trip
     * left nothing pending: the logs above drained the exception. */
    if (js->budget_tripped)
        JS_FreeValue(ctx, JS_GetException(ctx));
    js->active_conn            = save_conn;
    js->active_req             = save_req;
    js->active_timer           = save_timer;
    js->active_life            = save_life;
    js->active_on_complete     = save_on_complete;
    js->active_on_complete_ctx = save_on_complete_ctx;
    js->active_cli_main        = save_cli_main;
    js->last_async_cont        = save_last_cont;
    js->async_pending          = save_pending;
    js->instruction_count      = save_count;
    js->budget_tripped         = save_tripped;
    js->budget_timed_out       = save_timed_out;
    js->budget_txn_failed      = save_txn_failed;
    hl_run_watch_restore(&js->run_watch, save_deadline);
#ifdef HL_ENABLE_WEB_TIMERS
    js->web_timer_owner = saved_owner;
    js->web_callback_tag = saved_callback_tag;
#endif
    js->entry_tag = save_entry_tag;
    JS_SetJobTag(js->rt, save_job_tag);
#ifdef HL_ENABLE_DB
    hl_db_budget_restore(save_budget);
#endif
}

static JSValue js_task_spawn(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(ctx, "_task.spawn requires (fn)");
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (hl_js_notification_gate(ctx, js, "_task.spawn") != 0)
        return JS_EXCEPTION;
    if (!js || !js->base.async_ctx)
        return JS_ThrowInternalError(ctx,
            "_task.spawn() requires an active event loop");

    HlJsTask *t = hl_alloc_calloc(js->base.alloc, 1, sizeof *t);
    if (!t)
        return JS_ThrowInternalError(ctx, "_task.spawn(): out of memory");
    t->js   = js;
    t->fn   = JS_DupValue(ctx, argv[0]);
    t->abort_timeout = 0;
    t->prev = NULL;
    t->next = (HlJsTask *)js->tasks;
    if (t->next) t->next->prev = t;
    js->tasks = t;
    t->timer_id = hl_async_backend()->timer_add(js->base.async_ctx, 0,
                                                js_task_fire, t);
    if (t->timer_id == 0) {
        js_task_unlink(t);
        JS_FreeValue(ctx, t->fn);
        hl_alloc_free(js->base.alloc, t, sizeof *t);
        return JS_ThrowInternalError(ctx, "_task.spawn(): failed to add timer");
    }
    return JS_UNDEFINED;
}

void hl_js_tasks_free(HlJS *js)
{
    if (!js) return;
    const HlAsyncBackend *be = hl_async_backend();
    while (js->tasks) {
        HlJsTask *t = (HlJsTask *)js->tasks;
#ifdef HL_ENABLE_WEB_TIMERS
        if (t->web_id) {
            web_timer_stop(&t->track, js->base.async_ctx);
            continue;
        }
#endif
        js_task_unlink(t);
        if (t->abort_timeout) {
            assert(js->abort_timeout_count > 0);
            --js->abort_timeout_count;
        }
        if (js->base.async_ctx)
            be->timer_cancel(js->base.async_ctx, t->timer_id);
        if (js->ctx)
            JS_FreeValue(js->ctx, t->fn);
        hl_alloc_free(js->base.alloc, t, sizeof *t);
    }
}

static int js_task_module_init(JSContext *ctx, JSModuleDef *m)
{
    JSValue task = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, task, "spawn",
                      JS_NewCFunction(ctx, js_task_spawn, "spawn", 1));
    hl_js_export_frozen(ctx, m, "_task", task);
    return 0;
}

int hl_js_init_task_module(JSContext *ctx, HlJS *js)
{
    (void)js;
    JSModuleDef *m = JS_NewCModule(ctx, "hull:_task", js_task_module_init);
    if (!m)
        return -1;
    JS_AddModuleExport(ctx, m, "_task");
    return 0;
}

/* hull._testNativeSleep(ms): the --vm-thread test hook (cap/vm_thread.h),
 * present only under HULL_TEST_NATIVE_SLEEP=1. Sleeps in C, deaf to the
 * budget and the run deadline. */
static JSValue js_hull_test_native_sleep(JSContext *ctx, JSValueConst this_val,
                                         int argc, JSValueConst *argv)
{
    (void)this_val;
    double ms = 0;
    if (argc < 1 || !JS_IsNumber(argv[0]) || JS_ToFloat64(ctx, &ms, argv[0]) < 0 ||
        !(ms >= 1 && ms <= (double)HL_VMT_TEST_SLEEP_MAX_MS))
        return JS_ThrowRangeError(ctx, "hull._testNativeSleep: ms must be 1..%d",
                                  (int)HL_VMT_TEST_SLEEP_MAX_MS);
    hl_vmt_test_native_sleep((uint32_t)ms);
    return JS_UNDEFINED;
}

/* hull._testLifecycleStats(): the live counts of request objects
 * (shared/lifecycle_stats.h) and this VM's request state, for tests that
 * check every request is reclaimed. Present only under HULL_TEST_LIFECYCLE=1. */
static JSValue js_hull_test_lifecycle_stats(JSContext *ctx, JSValueConst this_val,
                                            int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    JSValue o = JS_NewObject(ctx);
    if (JS_IsException(o)) return o;
    const HlLifecycleStats *s = &hl_lifecycle;
    long descriptors = -1;
#ifdef __linux__
    /* Bounded test sample. Count exactly when RLIMIT_NOFILE <= 1024. */
    descriptors = 0;
    for (int fd = 0; fd < 1024; ++fd) {
        if (fcntl(fd, F_GETFD) != -1) ++descriptors;
        else if (errno != EBADF) { descriptors = -1; break; }
    }
#endif
    struct { const char *k; long v; } f[] = {
        { "lives", s->lives }, { "livesMade", s->lives_made }, { "livesEnded", s->lives_ended },
        { "runs", s->runs }, { "jsConts", s->js_conts }, { "mpConts", s->mp_conts },
        { "holds", s->holds }, { "asyncCtxs", s->async_ctxs }, { "staleActive", s->stale_active },
        { "resBases", js ? (long)js->res_bases.count : -1 },
        { "fdsBelow1024", descriptors },
        { "jsAllocated", js ? (long)JS_GetMallocSize(js->rt) : -1 },
        { "httpInflight", js ? js->base.http_inflight : -1 },
        { "allocated", js && js->base.alloc ? (long)hl_alloc_used(js->base.alloc) : -1 },
        { "peakAllocated", js && js->base.alloc ? (long)hl_alloc_peak(js->base.alloc) : -1 },
        { "notifications", js ? (long)js->watched_req_notifications : -1 },
        { "signalTimers", js ? (long)js->abort_timeout_count : -1 },
#ifdef HL_ENABLE_WEB_TIMERS
        { "webTimers", js ? (long)js->web_timer_count : -1 },
#endif
        { "mpReadBytes", js ? (long)js->mp_read_bytes : -1 },
    };
    for (size_t i = 0; i < sizeof f / sizeof f[0]; i++)
        JS_SetPropertyStr(ctx, o, f[i].k, JS_NewInt64(ctx, f[i].v));
    return o;
}

static int lifecycle_hook_enabled(void)
{
    const char *e = getenv("HULL_TEST_LIFECYCLE");
    return e && e[0] == '1' && e[1] == '\0';
}

/* ── Global registration ─────────────────────────────────────────── */

void hl_js_add_hull_global(JSContext *ctx)
{
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue hull = JS_NewObject(ctx);

    JS_SetPropertyStr(ctx, hull, "sleep",
        JS_NewCFunction(ctx, js_hull_sleep, "sleep", 1));
    if (hl_vmt_test_hook_enabled())
        JS_SetPropertyStr(ctx, hull, "_testNativeSleep",
            JS_NewCFunction(ctx, js_hull_test_native_sleep, "_testNativeSleep", 1));
    if (lifecycle_hook_enabled())
        JS_SetPropertyStr(ctx, hull, "_testLifecycleStats",
            JS_NewCFunction(ctx, js_hull_test_lifecycle_stats, "_testLifecycleStats", 0));

    JS_SetPropertyStr(ctx, global, "hull", hull);

    /* hull.map(items, fn, { limit }) - bounded fan-out. Promises already give
     * JS tasks, and Promise.allSettled a gather that waits for everything
     * (Promise.all rejects at the first failure and leaves the rest running);
     * this is the one piece missing, and the one fleet code needs: at most
     * `limit` items in flight (default 16), results in input order, and every
     * item finishes before a failure is reported - the first (by index) as
     * the message, all of them on `.errors`. The Lua twin is hull._async;
     * docs/task_join_design.md. */
    static const char map_src[] =
"(function(hull) {\n"
"  const DEFAULT_LIMIT = 16;\n"
"  hull.map = async function map(items, fn, opts) {\n"
"    if (!Array.isArray(items)) throw new TypeError('hull.map: expected an array');\n"
"    if (typeof fn !== 'function') throw new TypeError('hull.map: expected a function');\n"
"    if (opts != null && typeof opts !== 'object')\n"
"      throw new TypeError('hull.map: opts must be an object');\n"
"    const limit = opts != null && opts.limit != null ? opts.limit : DEFAULT_LIMIT;\n"
"    if (limit !== Infinity && !(Number.isInteger(limit) && limit >= 1))\n"
"      throw new RangeError('hull.map: limit must be a positive integer (or Infinity)');\n"
"    const n = items.length, results = new Array(n);\n"
"    let next = 0, errors = null;\n"
"    async function worker() {\n"
"      while (next < n) {\n"
"        const i = next++;\n"
"        try { results[i] = await fn(items[i], i); }\n"
"        catch (e) { if (!errors) errors = []; errors[i] = e; }\n"
"      }\n"
"    }\n"
"    const workers = [];\n"
"    for (let k = 0; k < Math.min(limit, n); k++) workers.push(worker());\n"
"    await Promise.all(workers);\n"
"    if (errors) {\n"
"      let first = -1;\n"
"      for (let i = 0; i < errors.length; i++) if (i in errors) { first = i; break; }\n"
"      const e0 = errors[first];\n"
"      let msg;\n"
"      try { msg = e0 instanceof Error ? String(e0.message) : String(e0); }\n"
"      catch (_) { msg = '(an error)'; }\n"
"      const err = new Error(msg);\n"
"      err.errors = errors;\n"
"      throw err;\n"
"    }\n"
"    return results;\n"
"  };\n"
"})(globalThis.hull);\n";
    JSValue r = JS_Eval(ctx, map_src, sizeof(map_src) - 1, "<hull-map-init>",
                        JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) {
        /* Out of memory at init. Clear the exception rather than leave it
         * pending for whatever the context runs next; hull.map is missing. */
        JSValue e = JS_GetException(ctx);
        log_error("[hull:js] hull.map could not be installed");
        JS_FreeValue(ctx, e);
    }
    JS_FreeValue(ctx, r);

    JS_FreeValue(ctx, global);
}

/* ── §3: a hangup's commit ───────────────────────────────────────────── */

void hl_js_req_commit_hangup(HlJS *js, HlReqLife *life)
{
    if (!js || !life) return;
    /* After the response was committed (an early stream close) a hangup is
     * not an abort; a teardown is the run failing, not the client leaving. */
    if (js->base.shutting_down) return;
    (void)hl_req_life_commit(life, HL_REQ_ABORTED, "client_gone");
}

/* ── INV-19: request-owned teardown entries ─────────────────────────── */

/* The request a new op / object belongs to: the active one, while its
 * execution is live (docs/design/gateway_server_gaps.md §3). */
static const void *js_track_owner(const HlJS *js)
{
    const HlReqLife *l = js->active_life;
    /* A different run's Promise job may execute inside this request's job
     * drain. It has no authority to attach a native resource to the request
     * merely because the surrounding entry still has an active life. */
    return (l && l->live && l->terminal == HL_REQ_ACTIVE &&
            !hl_js_run_foreign(js)) ? l : NULL;
}

void hl_js_async_track(HlJS *js, HlAsyncCtx *actx)
{
    if (!js || !actx) return;
    actx->track.owner = js_track_owner(js);
    hl_async_ctx_track(actx, &js->base.async_live);
}

void hl_js_teardown_link(HlJS *js, HlAsyncTeardown *node)
{
    if (!js || !node) return;
    node->owner = js_track_owner(js);
    hl_async_teardown_link(&js->base.async_live, node);
}

void hl_js_teardown_link_unowned(HlJS *js, HlAsyncTeardown *node)
{
    if (!js || !node) return;
    node->owner = NULL;
    hl_async_teardown_link(&js->base.async_live, node);
}
