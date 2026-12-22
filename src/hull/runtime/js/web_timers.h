/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Private extension of the native task list in async.c. */
#include "web_timers_boot.h"

static void web_timer_stop(HlAsyncTeardown *track, HlAsyncBackendCtx *loop)
{
    HlJsTask *t = (HlJsTask *)((char *)track - offsetof(HlJsTask, track));
    HlJS *js = t->js;
    if (loop && t->timer_id) hl_async_backend()->timer_cancel(loop, t->timer_id);
    hl_async_teardown_unlink(track);
    js_task_unlink(t);
    js->web_timer_count--;
    JS_FreeValue(js->ctx, t->fn);
    hl_alloc_free(js->base.alloc, t, sizeof *t);
}

void hl_js_web_timers_end(HlJS *js, uint64_t tag)
{
    if (!tag || !js->web_timer_count) return;
    for (HlJsTask *t = js->tasks, *next; t; t = next) {
        next = t->next;
        if (t->web_id && t->web_owner == tag)
            web_timer_stop(&t->track, js->base.async_ctx);
    }
}

static uint64_t web_timer_scope(HlJS *js)
{
    uint64_t tag = JS_GetJobTag(js->rt);
    if (tag == js->web_callback_tag && js->web_timer_owner)
        return js->web_timer_owner;
    return tag;
}

static JSValue web_schedule(JSContext *ctx, JSValueConst self,
                            int argc, JSValueConst *args)
{
    (void)self;
    HlJS *js = JS_GetContextOpaque(ctx);
    if (!js || !js->web_timers_allowed || !js->base.async_ctx ||
        js->base.shutting_down)
        return JS_ThrowTypeError(ctx, "Timers require hull/timers and a running loop");
    if (argc != 3 || !JS_IsFunction(ctx, args[0]))
        return JS_ThrowTypeError(ctx, "Invalid timer");
    int32_t delay;
    if (JS_ToInt32(ctx, &delay, args[1]) || hl_js_async_gate(ctx, js, "timer"))
        return JS_EXCEPTION;
    uint64_t owner = web_timer_scope(js);
    if (!owner || hl_js_run_tag_failed(js, owner) ||
        (hl_js_run_foreign(js) && owner != js->web_timer_owner))
        return JS_ThrowTypeError(ctx, "Timer outside its scheduling run");
    if (js->web_timer_count >= HL_WEB_TIMER_MAX_PENDING ||
        js->web_timer_serial == INT32_MAX)
        return JS_ThrowRangeError(ctx, "Timer capacity exhausted");
    HlJsTask *t = hl_alloc_calloc(js->base.alloc, 1, sizeof *t);
    if (!t) return JS_ThrowOutOfMemory(ctx);
    t->js = js;
    t->fn = JS_DupValue(ctx, args[0]);
    t->web_owner = owner;
    t->web_id = ++js->web_timer_serial;
    if (delay < 0) delay = 0;
    if (JS_ToBool(ctx, args[2])) {
        if (!delay) delay = 1;
        t->period = delay;
    }
    t->next = js->tasks;
    if (t->next) t->next->prev = t;
    js->tasks = t;
    js->web_timer_count++;
    t->track.stop = web_timer_stop;
    hl_js_teardown_link(js, &t->track);
    t->web_due = hl_async_backend()->monotonic_ms() + (uint64_t)delay;
    t->timer_id = hl_async_backend()->timer_add(js->base.async_ctx,
                                               (uint64_t)delay, js_task_fire, t);
    if (!t->timer_id) {
        web_timer_stop(&t->track, NULL);
        return JS_ThrowInternalError(ctx, "Cannot arm timer");
    }
    return JS_NewInt32(ctx, t->web_id);
}

static JSValue web_clear(JSContext *ctx, JSValueConst self,
                         int argc, JSValueConst *args)
{
    (void)self;
    HlJS *js = JS_GetContextOpaque(ctx);
    int32_t id;
    if (!argc || !js) return JS_UNDEFINED;
    if (JS_ToInt32(ctx, &id, args[0])) return JS_EXCEPTION;
    if (id > 0) {
        for (HlJsTask *t = js->tasks; t; t = t->next) {
            if (t->web_id != id || t->web_owner != web_timer_scope(js)) continue;
            web_timer_stop(&t->track, js->base.async_ctx);
            break;
        }
    }
    return JS_UNDEFINED;
}

static JSValue web_job(JSContext *ctx, int argc, JSValueConst *args)
{
    (void)argc;
    JSValue result = JS_Call(ctx, args[0], JS_UNDEFINED, 0, NULL);
    if (JS_IsException(result)) return result;
    JS_FreeValue(ctx, result);
    return JS_UNDEFINED;
}

static JSValue web_microtask(JSContext *ctx, JSValueConst self,
                             int argc, JSValueConst *args)
{
    (void)self;
    if (argc != 1 || !JS_IsFunction(ctx, args[0]))
        return JS_ThrowTypeError(ctx, "Expected callback");
    return JS_EnqueueJob(ctx, web_job, 1, args) < 0 ? JS_EXCEPTION : JS_UNDEFINED;
}

int hl_js_install_web_timers(JSContext *ctx)
{
    JSValue init = JS_Eval(ctx, (const char *)web_timers_boot,
                           sizeof web_timers_boot - 1, "<WebTimers>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init)) return -1;
    JSValue args[] = {JS_NewCFunction(ctx, web_schedule, "schedule", 3),
                      JS_NewCFunction(ctx, web_clear, "clear", 1),
                      JS_NewCFunction(ctx, web_microtask, "microtask", 1)};
    JSValue result = JS_IsException(args[0]) || JS_IsException(args[1]) ||
                     JS_IsException(args[2]) ? JS_EXCEPTION :
                     JS_Call(ctx, init, JS_UNDEFINED, 3, args);
    for (int i = 0; i < 3; i++) JS_FreeValue(ctx, args[i]);
    JS_FreeValue(ctx, init);
    if (JS_IsException(result)) return -1;
    JS_FreeValue(ctx, result);
    return 0;
}

/* A pending handler with no native operation would finish immediately.
 * Transfer its earliest timer to the normal connection sleep deadline.
 * Store only a serial, never a task pointer, across suspension. */
static void web_timer_park(HlJS *js)
{
    if (!js->web_timer_count || !js->active_conn || !js->active_life ||
        js->last_async_cont || js->budget_tripped || js->base.shutting_down ||
        !hl_req_life_live(js->active_life) || hl_js_run_foreign(js) ||
        hl_owner_suspended(js->active_life->owner) ||
        hl_js_run_tag_failed(js, js->entry_tag)) return;
    HlJsTask *next = NULL;
    for (HlJsTask *t = js->tasks; t; t = t->next) {
        if (!t->web_id || !t->timer_id || t->web_owner != js->entry_tag) continue;
        if (!next || t->web_due < next->web_due ||
            (t->web_due == next->web_due && t->web_id < next->web_id))
            next = t;
    }
    if (!next) return;
    uint64_t now = hl_async_backend()->monotonic_ms();
    JSValue delay = JS_NewInt64(js->ctx, next->web_due > now ?
                                (int64_t)(next->web_due - now) : 1);
    JSValue wait = js_hull_sleep(js->ctx, JS_UNDEFINED, 1, &delay);
    JS_FreeValue(js->ctx, delay);
    if (JS_IsException(wait)) {
        hl_js_dump_error(js);
        js->budget_tripped = 1;
        return;
    }
    JS_FreeValue(js->ctx, wait);
    HlJsAsyncCont *wake = js->last_async_cont;
    if (!wake || !wake->holds) return;
    wake->web_wake_id = next->web_id;
    hl_async_backend()->timer_cancel(js->base.async_ctx, next->timer_id);
    next->timer_id = 0;
}

/* The deadline belongs to the live handler. The callback itself has no
 * native request, even when it resolves the handler's awaited promise.
 * The normal continuation drains jobs afterwards under their own tags. */
static void web_timer_resume(HlJS *js, int32_t id)
{
    HlJsTask *t = js->tasks;
    while (t && t->web_id != id) t = t->next;
    if (!t || t->web_owner != js->entry_tag || !js->active_life ||
        !hl_req_life_live(js->active_life) || js->base.shutting_down) return;
    JSContext *ctx = js->ctx;
    JSValue fn = JS_DupValue(ctx, t->fn);
    if (t->period) {
        t->web_due = hl_async_backend()->monotonic_ms() + (uint64_t)t->period;
        t->timer_id = hl_async_backend()->timer_add(js->base.async_ctx,
            (uint64_t)t->period, js_task_fire, t);
        if (!t->timer_id) log_error("[hull:timer] interval rearm refused");
    }
    if (!t->timer_id) web_timer_stop(&t->track, NULL);
    KlHttpConn *conn = js->active_conn;
    KlHttpRequest *req = js->active_req;
    HlReqLife *life = js->active_life;
    uint64_t tag = JS_GetJobTag(js->rt);
    uint64_t owner = js->web_timer_owner, callback = js->web_callback_tag;
    js->active_conn = NULL;
    js->active_req = NULL;
    js->active_life = NULL;
    js->web_timer_owner = js->entry_tag;
    js->web_callback_tag = ++js->run_tag_next;
    JS_SetJobTag(js->rt, js->web_callback_tag);
    JSValue result = JS_Call(ctx, fn, JS_UNDEFINED, 0, NULL);
    JS_FreeValue(ctx, fn);
    if (JS_IsException(result)) hl_js_dump_error(js);
    JS_FreeValue(ctx, result);
    JS_SetJobTag(js->rt, tag);
    js->web_timer_owner = owner;
    js->web_callback_tag = callback;
    js->active_life = life;
    js->active_req = req;
    js->active_conn = conn;
}
