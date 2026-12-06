/*
 * mod_sse.c - SSE stream JS class (QuickJS)
 *
 * Provides:
 *   - stream.event(name, data, id?)
 *   - stream.comment(text)
 *   - stream.close()
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "mod_buffer.h"
#include "hull/shared/work_charge.h"   /* hl_work_sse_units */
#include "internal.h"   /* hl_js_budget_charge */
#include "hull/shared/req_life.h"
#include "hull/net_life.h"

#include <keel/http_sse.h>

#include <string.h>

/* ── JS class ID ───────────────────────────────────────────────────── */

JSClassID js_sse_stream_class_id;

/* The stream's opaque, HlJSSseStreamUD, is in mod_buffer.h. */

/* Closed by the script, or its request is over: a stream kept past its
 * request (fan-out lists are the usual case) holds a write path into a
 * connection that may have gone away, so it fails closed. */
static int stream_dead(JSContext *ctx, const HlJSSseStreamUD *ud)
{
    if (!ud || ud->closed || !hl_req_life_live(ud->life)) return 1;
    /* Keel's authority contract (net_life.h): its response is reached inside
     * a frame of the request or through the pending suspension's token,
     * fetched again for every call. */
    if (!ud->life) return 0;   /* not tracked: an in-process test stream */
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    return !js || !hl_life_response(js->base.net_ctx, ud->life, js->active_conn,
                                    ud->sse.res);
}

/* ── Methods ───────────────────────────────────────────────────────── */

static JSValue js_sse_event(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    HlJSSseStreamUD *ud = (HlJSSseStreamUD *)JS_GetOpaque2(ctx, this_val,
                                                              js_sse_stream_class_id);
    if (stream_dead(ctx, ud))
        return JS_ThrowTypeError(ctx, "SSE stream is closed");

    if (argc < 2)
        return JS_ThrowTypeError(ctx, "stream.event requires (name, data)");

    /* A conversion that threw is an error, not an absent field: it used to
     * send the event unnamed (or without its id) with the exception still
     * pending. */
    const char *event_name = NULL;
    if (!JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        event_name = JS_ToCString(ctx, argv[0]);
        if (!event_name) return JS_EXCEPTION;
    }

    size_t data_len;
    const char *data = JS_ToCStringLen(ctx, &data_len, argv[1]);
    if (!data) {
        if (event_name) JS_FreeCString(ctx, event_name);
        return JS_EXCEPTION;
    }

    const char *id = NULL;
    if (argc >= 3 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2])) {
        id = JS_ToCString(ctx, argv[2]);
        if (!id) {
            if (event_name) JS_FreeCString(ctx, event_name);
            JS_FreeCString(ctx, data);
            return JS_EXCEPTION;
        }
    }

    /* Charged before the write (audit 14): Keel writes every line as its own
     * field (batched into chunks since Keel 3.3.1), in this one call. */
    if (hl_js_budget_charge(ctx, hl_work_sse_units(data, data_len,
            (event_name ? strlen(event_name) : 0) + (id ? strlen(id) : 0)))) {
        if (event_name) JS_FreeCString(ctx, event_name);
        JS_FreeCString(ctx, data);
        if (id) JS_FreeCString(ctx, id);
        return JS_EXCEPTION;
    }

    /* Again: a toString above is app code, and may have closed the stream
     * - kl_http_sse_end has run, and the write went out after the end. */
    int rc = stream_dead(ctx, ud) ? -2
           : kl_http_sse_event(&ud->sse, event_name, data, data_len, id);

    if (event_name) JS_FreeCString(ctx, event_name);
    JS_FreeCString(ctx, data);
    if (id) JS_FreeCString(ctx, id);

    if (rc == -2)
        return JS_ThrowTypeError(ctx, "SSE stream is closed");
    if (rc < 0)
        return JS_ThrowTypeError(ctx, "SSE write failed");
    return JS_UNDEFINED;
}

static JSValue js_sse_comment(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)argc;
    HlJSSseStreamUD *ud = (HlJSSseStreamUD *)JS_GetOpaque2(ctx, this_val,
                                                              js_sse_stream_class_id);
    if (stream_dead(ctx, ud))
        return JS_ThrowTypeError(ctx, "SSE stream is closed");

    size_t len;
    const char *text = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!text) return JS_EXCEPTION;

    if (hl_js_budget_charge(ctx, hl_work_sse_units(text, len, 0))) {   /* audit 14 */
        JS_FreeCString(ctx, text);
        return JS_EXCEPTION;
    }
    /* Re-checked right before the write, as stream.event does: the
     * toString above may have closed the stream (audit 24). */
    if (stream_dead(ctx, ud)) {
        JS_FreeCString(ctx, text);
        return JS_ThrowTypeError(ctx, "SSE stream is closed");
    }
    int rc = kl_http_sse_comment(&ud->sse, text, len);
    JS_FreeCString(ctx, text);

    if (rc < 0)
        return JS_ThrowTypeError(ctx, "SSE write failed");
    return JS_UNDEFINED;
}

static JSValue js_sse_close(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJSSseStreamUD *ud = (HlJSSseStreamUD *)JS_GetOpaque2(ctx, this_val,
                                                              js_sse_stream_class_id);
    if (stream_dead(ctx, ud))
        return JS_UNDEFINED;

    kl_http_sse_end(&ud->sse);
    ud->closed = 1;
    return JS_UNDEFINED;
}

/* ── Class definition ──────────────────────────────────────────────── */

static void js_sse_stream_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    HlJSSseStreamUD *ud = (HlJSSseStreamUD *)JS_GetOpaque(val,
                                                             js_sse_stream_class_id);
    if (ud) {
        hl_req_life_release(ud->life);
        js_free_rt(rt, ud);
    }
}

static const JSClassDef js_sse_stream_class = {
    "SseStream",
    .finalizer = js_sse_stream_finalizer,
};

static const JSCFunctionListEntry js_sse_stream_proto_funcs[] = {
    JS_CFUNC_DEF("event", 2, js_sse_event),
    JS_CFUNC_DEF("comment", 1, js_sse_comment),
    JS_CFUNC_DEF("close", 0, js_sse_close),
};

/* ── Registration + factory ────────────────────────────────────────── */

void hl_js_sse_register_class(JSContext *ctx)
{
    JS_NewClassID(&js_sse_stream_class_id);
    JS_NewClass(JS_GetRuntime(ctx), js_sse_stream_class_id, &js_sse_stream_class);

    JSValue proto = JS_NewObject(ctx);
    hl_js_set_function_list(ctx, proto, js_sse_stream_proto_funcs,
                               sizeof(js_sse_stream_proto_funcs) /
                               sizeof(js_sse_stream_proto_funcs[0]));
    hl_js_set_class_proto_frozen(ctx, js_sse_stream_class_id, proto);
}

/* Create and return an SSE stream JS object. Calls kl_http_sse_begin.
 * Returns JS_EXCEPTION on error. */
JSValue hl_js_sse_create_stream(JSContext *ctx, KlHttpResponse *res,
                                HlReqLife *life)
{
    JSValue obj = JS_NewObjectClass(ctx, (int)js_sse_stream_class_id);
    if (JS_IsException(obj))
        return obj;

    HlJSSseStreamUD *ud = js_malloc(ctx, sizeof(HlJSSseStreamUD));
    if (!ud) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    ud->closed = 0;
    ud->life = NULL;

    if (kl_http_sse_begin(res, &ud->sse) < 0) {
        js_free(ctx, ud);
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }

    ud->life = life;
    hl_req_life_retain(life);
    JS_SetOpaque(obj, ud);
    return obj;
}

/* Check if stream is closed (used by runtime.c for auto-close on handler return). */
int hl_js_sse_stream_is_closed(JSContext *ctx, JSValueConst val)
{
    (void)ctx;
    HlJSSseStreamUD *ud = (HlJSSseStreamUD *)JS_GetOpaque(val,
                                                             js_sse_stream_class_id);
    return ud ? ud->closed : 1;
}

/* Force-close the stream if still open. */
void hl_js_sse_stream_force_close(JSContext *ctx, JSValueConst val)
{
    (void)ctx;
    HlJSSseStreamUD *ud = (HlJSSseStreamUD *)JS_GetOpaque(val,
                                                             js_sse_stream_class_id);
    if (ud && !ud->closed) {
        kl_http_sse_end(&ud->sse);
        ud->closed = 1;
    }
}
