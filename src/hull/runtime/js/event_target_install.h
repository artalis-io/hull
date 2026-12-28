/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "event_target_boot.h"

/* Only the private listener record owns this token. The sweep index must
 * never keep a target, callback, or token alive. */
static JSClassID hl_event_owner_id;

static void hl_event_owner_free(JSRuntime *rt, JSValue value)
{
    HlJsEventOwner *owner = JS_GetOpaque(value, hl_event_owner_id);
    if (!owner) return;
    *owner->link = owner->next;
    if (owner->next) owner->next->link = owner->link;
    js_free_rt(rt, owner);
}

static JSValue hl_js_event_owner_tag(JSContext *ctx, JSValueConst self,
                                    int argc, JSValueConst *args)
{
    (void)self; (void)argc; (void)args;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    uint64_t tag = JS_GetJobTag(JS_GetRuntime(ctx));
    if (!tag) return JS_NULL;
    JSValue token = JS_NewObjectClass(ctx, hl_event_owner_id);
    if (JS_IsException(token)) return token;
    HlJsEventOwner *owner = js_mallocz(ctx, sizeof *owner);
    if (!owner) {
        JS_FreeValue(ctx, token);
        return JS_EXCEPTION;
    }
    owner->tag = tag;
    owner->link = &js->event_owners;
    owner->next = js->event_owners;
    if (owner->next) owner->next->link = &owner->next;
    js->event_owners = owner;
    JS_SetOpaque(token, owner);
    return token;
}

static JSValue hl_js_event_owner_failed(JSContext *ctx, JSValueConst self,
                                       int argc, JSValueConst *args)
{
    (void)self;
    if (argc < 1) return JS_ThrowTypeError(ctx, "Event owner tag required");
    HlJsEventOwner *owner = JS_GetOpaque2(ctx, args[0], hl_event_owner_id);
    if (!owner) return JS_EXCEPTION;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    return JS_NewBool(ctx, hl_js_run_tag_failed(js, owner->tag));
}

static int hl_js_install_event_target(JSContext *ctx, JSValue *trusted_factory)
{
    static const JSClassDef def = {
        .class_name = "EventListenerOwner", .finalizer = hl_event_owner_free
    };
    JS_NewClassID(&hl_event_owner_id);
    if (JS_NewClass(JS_GetRuntime(ctx), hl_event_owner_id, &def) < 0)
        return -1;
    JSValue init = JS_Eval(ctx, (const char *)event_target_boot,
                             sizeof event_target_boot - 1,
                             "<EventTarget>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init)) return -1;
    JSValue tag = JS_NewCFunction(ctx, hl_js_event_owner_tag, "eventOwnerTag", 0);
    JSValue failed = JS_NewCFunction(ctx, hl_js_event_owner_failed,
                                     "eventOwnerFailed", 1);
    JSValue args[2] = { tag, failed };
    JSValue result = JS_IsException(tag) || JS_IsException(failed)
                       ? JS_EXCEPTION : JS_Call(ctx, init, JS_UNDEFINED, 2, args);
    JS_FreeValue(ctx, tag);
    JS_FreeValue(ctx, failed);
    JS_FreeValue(ctx, init);
    if (JS_IsException(result)) return -1;
    *trusted_factory = result;
    return 0;
}
