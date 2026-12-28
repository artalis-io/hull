/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifdef HL_ENABLE_READABLE_STREAM
#include "readable_stream_boot.h"
#endif
#ifdef HL_ENABLE_WRITABLE_STREAM
#include "writable_stream_boot.h"
#endif
#ifdef HL_ENABLE_STREAM_PIPE_TO
#include "stream_pipe_to_boot.h"
#endif
#ifdef HL_ENABLE_TRANSFORM_STREAM
#include "transform_stream_boot.h"
#endif

static JSValue hl_js_stream_owner_tag(JSContext *ctx, JSValueConst self,
                                      int argc, JSValueConst *args)
{
    (void)self; (void)argc; (void)args;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    return JS_NewBigInt64(ctx, js && js->rt ? (int64_t)JS_GetJobTag(js->rt) : 0);
}

static JSValue hl_js_stream_owner_failed(JSContext *ctx, JSValueConst self,
                                         int argc, JSValueConst *args)
{
    (void)self;
    int64_t tag = 0;
    if (argc < 1 || JS_ToBigInt64(ctx, &tag, args[0]) != 0)
        return JS_ThrowTypeError(ctx, "Stream owner tag required");
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    return JS_NewBool(ctx, hl_js_run_tag_failed(js, (uint64_t)tag));
}

/* A stream's internal settlement must not be discarded with its source run.
 * An intrinsic Promise with the intrinsic species path is required: that
 * path cannot execute application code while the temporary cleanup tag is
 * active. Other own properties, including `then`, do not affect the
 * intrinsic Promise.prototype.then used below. The private callback only
 * tears down stream state; it never invokes a source algorithm. */
static JSValue hl_js_stream_observe_cleanup(JSContext *ctx, JSValueConst self,
                                            int argc, JSValueConst *args)
{
    (void)self;
    if (argc < 2 || !JS_IsObject(args[0]) ||
        !JS_IsFunction(ctx, args[1]) ||
        (argc >= 3 && !JS_IsFunction(ctx, args[2])))
        return JS_ThrowTypeError(ctx, "Stream cleanup requires a promise and callback");
    JSValue funcs[2];
    JSValue fresh = JS_NewPromiseCapability(ctx, funcs);
    if (JS_IsException(fresh)) return JS_EXCEPTION;
    JS_FreeValue(ctx, funcs[0]);
    JS_FreeValue(ctx, funcs[1]);
    JSValue intrinsic_proto = JS_GetPrototype(ctx, fresh);
    JS_FreeValue(ctx, fresh);
    JSValue proto = JS_GetPrototype(ctx, args[0]);
    if (JS_IsException(intrinsic_proto) || JS_IsException(proto)) {
        JS_FreeValue(ctx, intrinsic_proto);
        JS_FreeValue(ctx, proto);
        return JS_EXCEPTION;
    }
    int same = JS_IsObject(intrinsic_proto) && JS_IsObject(proto) &&
        JS_VALUE_GET_PTR(intrinsic_proto) == JS_VALUE_GET_PTR(proto);
    JS_FreeValue(ctx, proto);
    if (!same) {
        JS_FreeValue(ctx, intrinsic_proto);
        return JS_ThrowTypeError(ctx, "Stream settlement requires an intrinsic promise");
    }
    JSAtom constructor_atom = JS_NewAtom(ctx, "constructor");
    if (constructor_atom == JS_ATOM_NULL) {
        JS_FreeValue(ctx, intrinsic_proto);
        return JS_EXCEPTION;
    }
    JSPropertyDescriptor descriptor;
    int has_constructor = JS_GetOwnProperty(ctx, &descriptor, args[0],
                                            constructor_atom);
    JS_FreeAtom(ctx, constructor_atom);
    if (has_constructor < 0) {
        JS_FreeValue(ctx, intrinsic_proto);
        return JS_EXCEPTION;
    }
    if (has_constructor) {
        JSValue intrinsic_constructor = JS_GetPropertyStr(ctx, intrinsic_proto,
                                                          "constructor");
        int got_constructor = !JS_IsException(intrinsic_constructor);
        int safe = got_constructor && !(descriptor.flags & JS_PROP_GETSET) &&
                   JS_SameValue(ctx, descriptor.value, intrinsic_constructor);
        JS_FreeValue(ctx, intrinsic_constructor);
        JS_FreeValue(ctx, descriptor.value);
        JS_FreeValue(ctx, descriptor.getter);
        JS_FreeValue(ctx, descriptor.setter);
        if (!got_constructor) {
            JS_FreeValue(ctx, intrinsic_proto);
            return JS_EXCEPTION;
        }
        if (!safe) {
            JS_FreeValue(ctx, intrinsic_proto);
            return JS_ThrowTypeError(ctx,
                "Stream settlement promise has an unsafe constructor");
        }
    }
    JSValue then_fn = JS_GetPropertyStr(ctx, intrinsic_proto, "then");
    JS_FreeValue(ctx, intrinsic_proto);
    if (JS_IsException(then_fn)) return JS_EXCEPTION;
    if (!JS_IsFunction(ctx, then_fn)) {
        JS_FreeValue(ctx, then_fn);
        return JS_ThrowInternalError(ctx, "Promise.prototype.then is missing");
    }
    JSRuntime *rt = JS_GetRuntime(ctx);
    uint64_t saved_tag = JS_GetJobTag(rt);
    JS_SetJobTag(rt, 0);
    JSValueConst callbacks[2] = { args[1], argc >= 3 ? args[2] : args[1] };
    JSValue chained = JS_Call(ctx, then_fn, args[0], 2, callbacks);
    JS_SetJobTag(rt, saved_tag);
    JS_FreeValue(ctx, then_fn);
    if (JS_IsException(chained)) return JS_EXCEPTION;
    JS_FreeValue(ctx, chained);
    return JS_UNDEFINED;
}

static int hl_js_install_stream_boot(JSContext *ctx, const unsigned char *boot,
                                    size_t size, const char *filename,
                                    JSValue *out, JSValueConst extra)
{
    JSValue init = JS_Eval(ctx, (const char *)boot, size - 1,
                             filename, JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init)) return -1;
    JSValue tag = JS_NewCFunction(ctx, hl_js_stream_owner_tag,
                                  "streamOwnerTag", 0);
    JSValue failed = JS_NewCFunction(ctx, hl_js_stream_owner_failed,
                                     "streamOwnerFailed", 1);
    JSValue cleanup = JS_NewCFunction(ctx, hl_js_stream_observe_cleanup,
                                      "streamObserveCleanup", 2);
    JSValueConst args[4] = { tag, failed, cleanup, extra };
    JSValue result = JS_IsException(tag) || JS_IsException(failed) ||
                     JS_IsException(cleanup)
                       ? JS_EXCEPTION : JS_Call(ctx, init, JS_UNDEFINED,
                                                 JS_IsUndefined(extra) ? 3 : 4,
                                                 args);
    JS_FreeValue(ctx, tag);
    JS_FreeValue(ctx, failed);
    JS_FreeValue(ctx, cleanup);
    JS_FreeValue(ctx, init);
    int threw = JS_IsException(result);
    if (out && !threw) *out = result;
    else JS_FreeValue(ctx, result);
    return threw ? -1 : 0;
}

#ifdef HL_ENABLE_READABLE_STREAM
static int hl_js_install_readable_stream(JSContext *ctx, JSValue *ops)
{
    int features = 0;
#ifdef HL_ENABLE_READABLE_TEE
    features |= 1;
#endif
#ifdef HL_ENABLE_READABLE_ASYNC_ITERATION
    features |= 2;
#endif
#ifdef HL_ENABLE_READABLE_BYTE_STREAM
    features |= 4;
#endif
    JSValue enabled = JS_NewInt32(ctx, features);
    if (JS_IsException(enabled)) return -1;
    int rc = hl_js_install_stream_boot(ctx, readable_stream_boot,
                                       sizeof readable_stream_boot,
                                       "<ReadableStream>", ops, enabled);
    JS_FreeValue(ctx, enabled);
    return rc;
}
#endif

#ifdef HL_ENABLE_STREAM_PIPE_TO
static int hl_js_install_stream_pipe_to(JSContext *ctx, JSValueConst readable_ops,
                                        JSValueConst writable_ops)
{
    JSValue ops = JS_NewArray(ctx);
    if (JS_IsException(ops)) return -1;
    if (JS_SetPropertyUint32(ctx, ops, 0, JS_DupValue(ctx, readable_ops)) < 0 ||
        JS_SetPropertyUint32(ctx, ops, 1, JS_DupValue(ctx, writable_ops)) < 0) {
        JS_FreeValue(ctx, ops);
        return -1;
    }
#ifdef HL_ENABLE_STREAM_PIPE_THROUGH
    if (JS_SetPropertyUint32(ctx, ops, 2, JS_TRUE) < 0) {
        JS_FreeValue(ctx, ops);
        return -1;
    }
#endif
    int rc = hl_js_install_stream_boot(ctx, stream_pipe_to_boot,
                                       sizeof stream_pipe_to_boot,
                                       "<ReadableStream.pipeTo>", NULL, ops);
    JS_FreeValue(ctx, ops);
    return rc;
}
#endif

#ifdef HL_ENABLE_WRITABLE_STREAM
static int hl_js_install_writable_stream(JSContext *ctx, JSValue *ops)
{
    return hl_js_install_stream_boot(ctx, writable_stream_boot,
                                     sizeof writable_stream_boot,
                                     "<WritableStream>", ops, JS_UNDEFINED);
}
#endif

#ifdef HL_ENABLE_TRANSFORM_STREAM
static int hl_js_install_transform_stream(JSContext *ctx)
{
    return hl_js_install_stream_boot(ctx, transform_stream_boot,
                                     sizeof transform_stream_boot,
                                     "<TransformStream>", NULL,
                                     JS_UNDEFINED);
}
#endif
