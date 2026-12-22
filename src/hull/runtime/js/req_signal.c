/*
 * req_signal.c - req.signal and req.state (QuickJS).
 * Design: docs/design/gateway_server_gaps.md §3 (commit / notify), D2.
 *
 *   req.state                  // "active", then "completed" | "aborted" | "failed"
 *   req.signal.aborted         // false, then true once the abort committed
 *   req.signal.reason          // undefined, then "client_gone"
 *   req.signal.onabort = fn;   // called once, as an entry of its own
 *   await req.signal.promise   // resolves with the reason; never rejects
 *
 * Two halves:
 * - the COMMIT hook (js_req_commit), installed on every handler's life and
 *   run once by hl_req_life_commit, possibly inside Keel's on_cancel: no app
 *   code. On an abort it retires what the request owns (the teardown
 *   entries it owns, INV-19; its run tag, so none of its code runs again)
 *   and schedules the notification when anyone watches. On completed /
 *   failed it disowns those entries and drops the callback.
 * - the NOTIFICATION entry (INV-18): a 0 ms backend timer, never inline,
 *   run as a callback entry (5 s run limit, the stale-transaction guard at
 *   both ends, the end-of-entry check, under --vm-thread on the VM thread);
 *   teardown cancels one not yet run.
 *
 * The RequestSignal object owns the record and reports its values to the
 * collector (gc_mark): an app callback or reaction that captures `req` makes
 * a cycle. Until the terminal (or a scheduled notification ran) the request
 * roots the object (`self`), so a stored onabort does not depend on app code
 * keeping `req`, and the collector never frees values still to be used.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "internal.h"
#include "refusal.h"
#include "req_signal.h"

#include "hull/cap/db_registry.h"
#include "hull/cap/vm_thread.h"
#include "hull/shared/async.h"
#include "hull/shared/async_backend.h"
#include "hull/shared/req_life.h"
#include "hull/utils/alloc.h"

#include <log.h>
#include <sh_arena.h>
#include <assert.h>
#include <string.h>

typedef struct HlJsReqSig {
    JSValue        self;       /* the object, rooted until the terminal */
    HlJS          *js;
    JSRuntime     *rt;
    HlReqLife     *life;       /* ref held */
    JSValue        onabort;    /* undefined, or the stored function */
    JSValue        promise;    /* undefined until read */
    JSValue        resolve;    /* the promise's resolve, while it may settle */
    int            reserved;   /* one watched-request capacity slot */
    uint64_t       timer_id;   /* the scheduled notification, 0 = none */
    HlAsyncTeardown teardown;  /* linked while scheduled (unowned) */
} HlJsReqSig;

static JSClassID js_req_signal_class_id;

static int sig_reserve(HlJsReqSig *s)
{
    if (s->reserved) return 0;
    if (s->js->watched_req_notifications >= HL_REQ_NOTIFY_MAX_WATCHED)
        return -1;
    ++s->js->watched_req_notifications;
    s->reserved = 1;
    return 0;
}

static void sig_release(HlJsReqSig *s)
{
    if (!s->reserved) return;
    assert(s->js->watched_req_notifications > 0);
    --s->js->watched_req_notifications;
    s->reserved = 0;
}

/* Drop what the record holds of app values: the request reached a terminal
 * nobody will be told about, or the notification ran. */
static void sig_drop_values(HlJsReqSig *s)
{
    sig_release(s);
    /* By runtime: a finalizer may run in JS_FreeRuntime, after the context. */
    JSRuntime *rt = s->rt;
    JS_FreeValueRT(rt, s->onabort);
    s->onabort = JS_UNDEFINED;
    JS_FreeValueRT(rt, s->resolve);
    s->resolve = JS_UNDEFINED;
    if (s->life) s->life->watched = 0;
}

/* Unroot the object. The record may be freed: call last. */
static void sig_unroot(HlJsReqSig *s)
{
    JSValue self = s->self;
    s->self = JS_UNDEFINED;
    JS_FreeValueRT(s->rt, self);
}

static HlJsReqSig *sig_of(const HlReqLife *l)
{
    return l ? (HlJsReqSig *)l->rt_sig : NULL;
}

/* ── The notification entry ────────────────────────────────────────── */

static void sig_notify_impl(void *ud);
typedef struct { void *ud; } sig_notify_vmt_args;
static void sig_notify_vmt_job(void *ud)
{
    sig_notify_impl(((sig_notify_vmt_args *)ud)->ud);
}
static void sig_notify_fire(void *ud)
{
    HlVmThread *vmt = ((HlJsReqSig *)ud)->js->base.vm_thread;
    if (vmt && !hl_vmt_on_vm_thread(vmt)) {
        sig_notify_vmt_args a = { ud };
        (void)hl_vmt_run(vmt, sig_notify_vmt_job, &a, NULL, NULL);
        return;
    }
    sig_notify_impl(ud);
}

/* Log an entry's exception once; never retried (§3.3). */
static void sig_log_exception(HlJS *js, const char *what)
{
    JSContext *ctx = js->ctx;
    JSValue e = JS_GetException(ctx);
    const char *msg = js->budget_tripped ? NULL : JS_ToCString(ctx, e);
    log_error("[hull:signal] %s: %s", what, msg ? msg : js->budget_tripped
              ? hl_js_trip_reason(js) : "unknown error");
    if (msg) JS_FreeCString(ctx, msg);
    else if (!js->budget_tripped) JS_FreeValue(ctx, JS_GetException(ctx));
    JS_FreeValue(ctx, e);
}

static void sig_notify_impl(void *ud)
{
    HlJsReqSig *s = (HlJsReqSig *)ud;
    HlJS *js = s->js;
    JSContext *ctx = js->ctx;
    /* The timer and VM handoff are serialized by the backend baton. Release
     * the watched-request slot before application code can register again. */
    sig_release(s);
    s->timer_id = 0;
    hl_async_teardown_unlink(&s->teardown);

    /* The entry: no request, no response, no timer active. */
    sh_arena_reset(js->scratch);
    hl_db_registry_guard_stale_txns(js->base.db_registry);
    js->active_conn = NULL;
    js->active_req = NULL;
    js->active_life = NULL;
    js->active_timer = NULL;
    js->last_async_cont = NULL;
    js->async_pending = 0;
    uint64_t prior_notification_tag = js->notification_tag;
    hl_js_budget_arm_as(js, HL_RUN_CALLBACK);
    uint64_t notification_tag = js->entry_tag;
    js->notification_tag = notification_tag;

    JSValue reason = JS_NewString(ctx, s->life && s->life->reason
                                       ? s->life->reason : "client_gone");
    /* The promise first: its reactions run in this entry's drain. */
    if (!JS_IsUndefined(s->resolve) && !JS_IsException(reason)) {
        JSValue r = JS_Call(ctx, s->resolve, JS_UNDEFINED, 1, &reason);
        if (JS_IsException(r)) sig_log_exception(js, "onabort promise");
        JS_FreeValue(ctx, r);
    }
    /* Then the stored callback, if any - whatever is stored now. */
    JSValue fn = s->onabort;
    s->onabort = JS_UNDEFINED;
    if (JS_IsFunction(ctx, fn) && !JS_IsException(reason) && !js->budget_tripped) {
        JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &reason);
        if (JS_IsException(r)) sig_log_exception(js, "onabort");
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, reason);
    if (s->life) s->life->notify = HL_REQ_NOTIFY_DONE;
    sig_drop_values(s);

    /* Its jobs (a promise reaction, an async callback's code up to its first
     * wait) run now, inside the entry. */
    hl_js_run_jobs(js);
    js->last_async_cont = NULL;
    (void)hl_js_entry_end_txn_check(js);
    /* Any N reaction that settles after this drain belongs to a retired
     * run. U's independently tagged reactions remain eligible. */
    hl_js_run_tag_abandon(js, notification_tag);
    js->notification_tag = prior_notification_tag;
    sig_unroot(s);
}

/* Teardown (or the commit with no loop): the notification never runs. */
static void sig_teardown_stop(HlAsyncTeardown *self, HlAsyncBackendCtx *loop)
{
    HlJsReqSig *s = (HlJsReqSig *)((char *)self - offsetof(HlJsReqSig, teardown));
    if (s->timer_id && loop) hl_async_backend()->timer_cancel(loop, s->timer_id);
    s->timer_id = 0;
    if (s->life) s->life->notify = HL_REQ_NOTIFY_DONE;
    sig_drop_values(s);
    sig_unroot(s);
}

/* ── The commit hook ───────────────────────────────────────────────── */

static void js_req_commit(HlReqLife *life, void *ud)
{
    if (!life) return;
    HlJS *js = (HlJS *)ud;
    HlJsReqSig *s = sig_of(life);
#ifdef HL_ENABLE_WEB_TIMERS
    /* Web timers, including nested timers, end with their request. */
    hl_js_web_timers_end(js, life->run_tag);
#endif
    if (life->terminal == HL_REQ_ABORTED) {
        /* (b) Logical cancellation of what the request owns: its detached
         * ops and loop-bound objects, then its run's code. Each stop is
         * non-blocking (§3.2). */
        (void)hl_async_teardown_run_owned(&js->base.async_live,
                                          js->base.async_ctx, life);
        if (life->run_tag) hl_js_run_tag_abandon(js, life->run_tag);
        /* (c) The notification, only when someone watches (D2). */
        int watched = s && (JS_IsFunction(js->ctx, s->onabort) ||
                            !JS_IsUndefined(s->promise));
        if (watched && !js->base.shutting_down && js->base.async_ctx) {
            uint64_t id = hl_async_backend()->timer_add(js->base.async_ctx, 0,
                                                        sig_notify_fire, s);
            if (id) {
                s->timer_id = id;
                /* it stays rooted until the notification ran */
                s->teardown.stop = sig_teardown_stop;
                hl_js_teardown_link_unowned(js, &s->teardown);
                life->notify = HL_REQ_NOTIFY_SCHEDULED;
                return;
            }
            log_error("[hull:signal] cannot schedule the onabort notification");
        }
        life->notify = HL_REQ_NOTIFY_DONE;
        if (s) { sig_drop_values(s); sig_unroot(s); }
        return;
    }
    /* Completed or failed: nobody is told; no other request work is
     * stopped (an un-awaited op of a completed handler runs on), but none
     * of it is owned any more - this life may be freed and its address
     * reused. */
    (void)hl_async_teardown_disown(&js->base.async_live, life);
    life->notify = HL_REQ_NOTIFY_DONE;
    if (s) { sig_drop_values(s); sig_unroot(s); }
}

void hl_js_req_life_arm(HlJS *js, HlReqLife *life)
{
    if (!js || !life) return;
    life->on_commit = js_req_commit;
    life->on_commit_ud = js;
    life->run_tag = js->entry_tag;
}

/* ── RequestSignal ─────────────────────────────────────────────────── */

static HlJsReqSig *get_sig(JSValueConst this_val)
{
    return (HlJsReqSig *)JS_GetOpaque(this_val, js_req_signal_class_id);
}

static JSValue js_sig_aborted(JSContext *ctx, JSValueConst this_val)
{
    HlJsReqSig *s = get_sig(this_val);
    if (!s) return JS_ThrowTypeError(ctx, "not a RequestSignal");
    return JS_NewBool(ctx, s->life && s->life->terminal == HL_REQ_ABORTED);
}

static JSValue js_sig_reason(JSContext *ctx, JSValueConst this_val)
{
    HlJsReqSig *s = get_sig(this_val);
    if (!s) return JS_ThrowTypeError(ctx, "not a RequestSignal");
    if (!s->life || s->life->terminal != HL_REQ_ABORTED || !s->life->reason)
        return JS_UNDEFINED;
    return JS_NewString(ctx, s->life->reason);
}

static JSValue js_sig_onabort_get(JSContext *ctx, JSValueConst this_val)
{
    HlJsReqSig *s = get_sig(this_val);
    if (!s) return JS_ThrowTypeError(ctx, "not a RequestSignal");
    return JS_IsFunction(ctx, s->onabort) ? JS_DupValue(ctx, s->onabort) : JS_NULL;
}

/* D2's registration table: stored while active or while the notification
 * is scheduled (replace / remove; never a second entry); ignored once it is
 * done, and on a request that completed or failed. */
static JSValue js_sig_onabort_set(JSContext *ctx, JSValueConst this_val,
                                  JSValueConst v)
{
    HlJsReqSig *s = get_sig(this_val);
    if (!s) return JS_ThrowTypeError(ctx, "not a RequestSignal");
    int is_fn = JS_IsFunction(ctx, v);
    if (!is_fn && !JS_IsNull(v) && !JS_IsUndefined(v))
        return JS_ThrowTypeError(ctx, "signal.onabort: a function, or null");
    HlReqLife *l = s->life;
    int storable = l && (l->terminal == HL_REQ_ACTIVE ||
                         (l->terminal == HL_REQ_ABORTED &&
                          l->notify == HL_REQ_NOTIFY_SCHEDULED));
    if (!storable) return JS_UNDEFINED;
    int watches = is_fn || !JS_IsUndefined(s->promise);
    if (watches && sig_reserve(s) != 0)
        return JS_ThrowRangeError(ctx, "signal.onabort: watched request limit reached");
    JS_FreeValue(ctx, s->onabort);
    s->onabort = is_fn ? JS_DupValue(ctx, v) : JS_UNDEFINED;
    /* A queued notification still owns its slot after the last callback is
     * removed; its timer is released only when it fires or is canceled. */
    if (!watches && l->notify != HL_REQ_NOTIFY_SCHEDULED) sig_release(s);
    l->watched = watches;
    return JS_UNDEFINED;
}

static JSValue js_sig_promise(JSContext *ctx, JSValueConst this_val)
{
    HlJsReqSig *s = get_sig(this_val);
    if (!s) return JS_ThrowTypeError(ctx, "not a RequestSignal");
    if (!JS_IsUndefined(s->promise)) return JS_DupValue(ctx, s->promise);
    HlReqLife *l = s->life;
    int settles = l && (l->terminal == HL_REQ_ACTIVE ||
                        (l->terminal == HL_REQ_ABORTED &&
                         l->notify == HL_REQ_NOTIFY_SCHEDULED));
    int newly_reserved = settles && !s->reserved;
    if (settles && sig_reserve(s) != 0)
        return JS_ThrowRangeError(ctx, "signal.promise: watched request limit reached");
    JSValue funcs[2];
    JSValue p = JS_NewPromiseCapability(ctx, funcs);
    if (JS_IsException(p)) {
        if (newly_reserved) sig_release(s);
        return p;
    }
    if (l && l->terminal == HL_REQ_ABORTED && l->notify == HL_REQ_NOTIFY_DONE) {
        /* After the cutoff: already resolved; its reactions run in the
         * reading run's own drain, not as a notification. */
        JSValue reason = JS_NewString(ctx, l->reason ? l->reason : "client_gone");
        JSValue r = JS_Call(ctx, funcs[0], JS_UNDEFINED, 1, &reason);
        JS_FreeValue(ctx, reason);
        if (JS_IsException(r)) {
            JS_FreeValue(ctx, funcs[0]);
            JS_FreeValue(ctx, funcs[1]);
            JS_FreeValue(ctx, p);
            return r;
        }
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, funcs[0]);
    } else if (settles) {
        s->resolve = funcs[0];   /* the notification resolves it */
        l->watched = 1;
    } else {
        JS_FreeValue(ctx, funcs[0]);   /* completed / failed: never settles */
    }
    JS_FreeValue(ctx, funcs[1]);   /* it never rejects */
    s->promise = p;
    return JS_DupValue(ctx, p);
}

static void js_sig_finalizer(JSRuntime *rt, JSValue val)
{
    HlJsReqSig *s = (HlJsReqSig *)JS_GetOpaque(val, js_req_signal_class_id);
    if (!s) return;
    sig_drop_values(s);
    JS_FreeValueRT(rt, s->promise);
    if (s->life && s->life->rt_sig == s) s->life->rt_sig = NULL;
    hl_req_life_release(s->life);
    hl_alloc_free(s->js->base.alloc, s, sizeof *s);
}

static void js_sig_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark)
{
    HlJsReqSig *s = (HlJsReqSig *)JS_GetOpaque(val, js_req_signal_class_id);
    if (!s) return;
    JS_MarkValue(rt, s->onabort, mark);
    JS_MarkValue(rt, s->promise, mark);
    JS_MarkValue(rt, s->resolve, mark);
}

static const JSClassDef js_req_signal_class = {
    "RequestSignal",
    .finalizer = js_sig_finalizer,
    .gc_mark = js_sig_mark,
};

static const JSCFunctionListEntry js_sig_proto_funcs[] = {
    JS_CGETSET_DEF("aborted", js_sig_aborted, NULL),
    JS_CGETSET_DEF("reason", js_sig_reason, NULL),
    JS_CGETSET_DEF("onabort", js_sig_onabort_get, js_sig_onabort_set),
    JS_CGETSET_DEF("promise", js_sig_promise, NULL),
};

static int ensure_class(HlJS *js)
{
    if (js->req_signal_class_registered) return 0;
    if (js_req_signal_class_id == 0) JS_NewClassID(&js_req_signal_class_id);
    if (JS_NewClass(JS_GetRuntime(js->ctx), js_req_signal_class_id,
                    &js_req_signal_class) < 0)
        return -1;
    JSValue proto = JS_NewObject(js->ctx);
    hl_js_set_function_list(js->ctx, proto, js_sig_proto_funcs,
                            sizeof js_sig_proto_funcs / sizeof js_sig_proto_funcs[0]);
    hl_js_set_class_proto_frozen(js->ctx, js_req_signal_class_id, proto);
    js->req_signal_class_registered = 1;
    return 0;
}

/* req.state: a getter bound to the request's signal object. */
static JSValue js_req_state(JSContext *ctx, JSValueConst this_val, int argc,
                            JSValueConst *argv, int magic, JSValue *data)
{
    (void)this_val; (void)argc; (void)argv; (void)magic;
    HlJsReqSig *s = get_sig(data[0]);
    return JS_NewString(ctx, hl_req_life_state(s ? s->life : NULL));
}

int hl_js_req_signal_install(HlJS *js, JSValueConst js_req, HlReqLife *life)
{
    JSContext *ctx = js->ctx;
    if (!life) return 0;
    if (ensure_class(js) != 0) {
        JS_ThrowInternalError(ctx, "req.signal: cannot register the class");
        return -1;
    }
    HlJsReqSig *s = hl_alloc_calloc(js->base.alloc, 1, sizeof *s);
    if (!s) { JS_ThrowOutOfMemory(ctx); return -1; }
    JSValue obj = JS_NewObjectClass(ctx, (int)js_req_signal_class_id);
    if (JS_IsException(obj)) {
        hl_alloc_free(js->base.alloc, s, sizeof *s);
        return -1;
    }
    s->js = js;
    s->rt = JS_GetRuntime(ctx);
    s->life = life;
    hl_req_life_retain(life);
    s->onabort = JS_UNDEFINED;
    s->promise = JS_UNDEFINED;
    s->resolve = JS_UNDEFINED;
    JS_SetOpaque(obj, s);
    s->self = JS_DupValue(ctx, obj);
    life->rt_sig = s;

    JSValue getter = JS_NewCFunctionData(ctx, js_req_state, 0, 0, 1, &obj);
    if (JS_IsException(getter)) { JS_FreeValue(ctx, obj); return -1; }
    JSAtom a = JS_NewAtom(ctx, "state");
    int rc = JS_DefinePropertyGetSet(ctx, js_req, a, getter, JS_UNDEFINED,
                                     JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, a);
    if (rc < 0) { JS_FreeValue(ctx, obj); return -1; }
    if (JS_DefinePropertyValueStr(ctx, js_req, "signal", obj,
                                  JS_PROP_ENUMERABLE) < 0)
        return -1;
    return 0;
}
