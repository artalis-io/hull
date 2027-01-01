/*
 * mod_app.c - hull:app module (route registration, manifest, timers)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "internal.h"
#include "mod_buffer.h"
#include "hull/cap/self.h"
#include "hull/shared/work_charge.h"

/* The internal stores (__hull_routes, the def arrays, the test cases) and
 * the def objects in them are built with DEFINE, never set: a set consults
 * the prototype chain, so an indexed setter on Array.prototype (or a
 * "method" one on Object.prototype) ran app code with `this` = the internal
 * array, which then reached handlers after registration closed (audit 16).
 * The def objects have no prototype, so a key a def leaves out (multipart,
 * on_open_id) is not read through Object.prototype either. */
static void app_put(JSContext *ctx, JSValueConst obj, const char *key,
                    JSValue val)
{
    JS_DefinePropertyValueStr(ctx, obj, key, val, JS_PROP_C_W_E);
}

static void app_put_idx(JSContext *ctx, JSValueConst arr, uint32_t idx,
                        JSValue val)
{
    JS_DefinePropertyValueUint32(ctx, arr, idx, val, JS_PROP_C_W_E);
}

/* A list with no prototype: a hole (handler ids leave them in the def
 * arrays) reads as undefined, never through an Array.prototype getter
 * (audit 16). */
static JSValue app_new_list(JSContext *ctx)
{
    JSValue arr = JS_NewArray(ctx);
    if (!JS_IsException(arr))
        JS_SetPrototype(ctx, arr, JS_NULL);
    return arr;
}

/* Returns 1 if app.main was already registered. */
static int js_app_main_registered(JSContext *ctx)
{
    JSValue store = hl_js_internals(ctx);
    JSValue m = JS_GetPropertyStr(ctx, store, "__hull_main");
    int has = !JS_IsUndefined(m) && !JS_IsNull(m);
    JS_FreeValue(ctx, m);
    JS_FreeValue(ctx, store);
    return has;
}

/* Phase gate.  Throws a structured TypeError if the runtime has moved
 * past the boot phase (top-level + app.main).  Returns 1 when it
 * threw, 0 when the call should proceed.  Caller pattern matches the
 * existing call sites:
 *
 *     if (js_app_throw_if_serving(ctx, "app.use")) return JS_EXCEPTION;
 *
 * Mirrors Lua's lua_app_reject_if_serving - see that doc-comment for
 * the full rationale (clear-error UX instead of silent drop; the
 * router itself is not mprotect-sealed, docs/security.md §4e).  NULL HlJS is the test-harness-only path: real serve setups
 * always have it wired; harnesses that drive QuickJS directly without
 * spinning up a serve loop never set the flag anyway. */
static int js_app_throw_if_serving(JSContext *ctx, const char *call)
{
    HlJS *js = get_hl_js(ctx);
    if (js && js->base.registration_closed) {
        JS_ThrowTypeError(ctx,
            "%s can only be called at app startup (top-level code or "
            "inside app.main). Hull closes registration once the "
            "routes are wired, so registering from request handlers / "
            "timer callbacks is not supported. Move the "
            "registration to top level, or to an app.main(fn) that "
            "runs before the serve loop starts.",
            call);
        return 1;
    }
    return 0;
}

/* opts.multipart's caps, read ONCE at registration into a plain
 * null-prototype object of numbers under their snake_case names (audit 29).
 * The live object was stored and routes.c read it through the app's getters
 * at wiring: one that threw left the exception pending and the cap 0 - Keel's
 * "unlimited". Each cap may be given in snake_case or camelCase (snake_case
 * wins); it must be a non-negative finite number, else the call fails, as it
 * does on a getter that throws. A missing / undefined cap is left out (0). */
static JSValue js_app_multipart_caps(JSContext *ctx, JSValueConst mp)
{
    static const char *const keys[][2] = {
        { "max_part_size",    "maxPartSize"    },
        { "max_total_size",   "maxTotalSize"   },
        { "max_parts",        "maxParts"       },
        { "max_headers_size", "maxHeadersSize" },
        { "max_input_buffer", "maxInputBuffer" },
    };
    JSValue out = JS_NewObjectProto(ctx, JS_NULL);
    if (JS_IsException(out)) return out;
    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
        JSValue v = JS_UNDEFINED;
        for (int alt = 0; alt < 2 && JS_IsUndefined(v); alt++) {
            v = JS_GetPropertyStr(ctx, mp, keys[k][alt]);
            if (JS_IsException(v)) goto fail;
        }
        if (JS_IsUndefined(v)) continue;
        double d = 0;
        if (!JS_IsNumber(v) || JS_ToFloat64(ctx, &d, v) < 0 ||
            !(d >= 0) || d > 9007199254740991.0) {
            JS_FreeValue(ctx, v);
            JS_ThrowTypeError(ctx, "opts.multipart.%s must be a non-negative "
                              "number", keys[k][1]);
            goto fail;
        }
        JS_FreeValue(ctx, v);
        if (JS_DefinePropertyValueStr(ctx, out, keys[k][0],
                                      JS_NewFloat64(ctx, d),
                                      JS_PROP_C_W_E) < 0)
            goto fail;
    }
    return out;
fail:
    JS_FreeValue(ctx, out);
    return JS_EXCEPTION;
}

/* Helper: register a route with given method string.
 *
 * Signature: app.<verb>(pattern, handler [, opts])
 *
 *   opts.multipart = { maxPartSize?, maxTotalSize?, maxParts?,
 *                      maxHeadersSize?, maxInputBuffer? }
 *     When present, this route uses Keel's streaming-multipart body
 *     reader instead of the default buffered reader. The handler can
 *     iterate parts via req.multipart() (see §1.5.b-2 iterator
 *     bindings). All caps are numbers; 0 or missing = unlimited.
 *     The whole opts.multipart subobject is stashed on the route def
 *     and re-read in routes.c (which allocates the KlHttpMultipartConfig
 *     and registers the route via kl_http_server_route_streaming).
 */
static JSValue js_app_route(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv, int magic)
{
    (void)this_val;
    if (js_app_throw_if_serving(ctx, "app.get/post/put/delete/patch/options"))
        return JS_EXCEPTION;
    static const char *method_names[] = {
        "GET", "POST", "PUT", "DELETE", "PATCH", "HEAD", "OPTIONS", "*"
    };

    if (magic < 0 || magic >= (int)(sizeof(method_names)/sizeof(method_names[0])))
        return JS_ThrowInternalError(ctx, "invalid route method index");

    if (argc < 2)
        return JS_ThrowTypeError(ctx, "app.%s requires (pattern, handler)",
                                 method_names[magic]);

    const char *pattern = JS_ToCString(ctx, argv[0]);
    if (!pattern)
        return JS_EXCEPTION;

    if (!JS_IsFunction(ctx, argv[1])) {
        JS_FreeCString(ctx, pattern);
        return JS_ThrowTypeError(ctx, "handler must be a function");
    }

    /* Arg 2 is the optional opts object - must be a plain object if present. */
    int has_opts = (argc >= 3) && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2]);
    if (has_opts && !JS_IsObject(argv[2])) {
        JS_FreeCString(ctx, pattern);
        return JS_ThrowTypeError(ctx, "app.%s opts must be an object",
                                 method_names[magic]);
    }
    /* opts.multipart is read before anything is registered: a throwing
     * getter fails the call, rather than registering the route without it
     * and leaving the exception pending (audit 23). */
    JSValue mp = JS_UNDEFINED;
#ifdef HL_ENABLE_WEB_REQUEST_STREAM
    int raw_stream = 0;
#endif
    if (has_opts) {
        mp = JS_GetPropertyStr(ctx, argv[2], "multipart");
        if (JS_IsException(mp)) {
            JS_FreeCString(ctx, pattern);
            return JS_EXCEPTION;
        }
        if (JS_IsObject(mp) && !JS_IsFunction(ctx, mp) && !JS_IsArray(ctx, mp)) {
            JSValue plain = js_app_multipart_caps(ctx, mp);
            JS_FreeValue(ctx, mp);
            if (JS_IsException(plain)) {
                JS_FreeCString(ctx, pattern);
                return JS_EXCEPTION;
            }
            mp = plain;
        }
#ifdef HL_ENABLE_WEB_REQUEST_STREAM
        JSValue raw = JS_GetPropertyStr(ctx, argv[2], "rawStream");
        if (JS_IsException(raw)) {
            JS_FreeValue(ctx, mp);
            JS_FreeCString(ctx, pattern);
            return JS_EXCEPTION;
        }
        if (!JS_IsUndefined(raw) && !JS_IsBool(raw)) {
            JS_FreeValue(ctx, raw);
            JS_FreeValue(ctx, mp);
            JS_FreeCString(ctx, pattern);
            return JS_ThrowTypeError(ctx, "opts.rawStream must be a boolean");
        }
        raw_stream = JS_ToBool(ctx, raw) == 1;
        JS_FreeValue(ctx, raw);
        if (raw_stream && JS_IsObject(mp)) {
            JS_FreeValue(ctx, mp);
            JS_FreeCString(ctx, pattern);
            return JS_ThrowTypeError(ctx, "opts.rawStream and opts.multipart are exclusive");
        }
        if (raw_stream && (magic == 0 || magic == 5 || magic == 7)) {
            JS_FreeValue(ctx, mp);
            JS_FreeCString(ctx, pattern);
            return JS_ThrowTypeError(ctx,
                "opts.rawStream requires a body-capable HTTP method");
        }
#endif
    }

    JSValue store = hl_js_internals(ctx);

    /* Ensure __hull_routes array exists */
    JSValue routes = JS_GetPropertyStr(ctx, store, "__hull_routes");
    if (JS_IsUndefined(routes)) {
        routes = app_new_list(ctx);
        JS_SetPropertyStr(ctx, store, "__hull_routes", JS_DupValue(ctx, routes));
    }

    /* Ensure __hull_route_defs array exists */
    JSValue defs = JS_GetPropertyStr(ctx, store, "__hull_route_defs");
    if (JS_IsUndefined(defs)) {
        defs = app_new_list(ctx);
        JS_SetPropertyStr(ctx, store, "__hull_route_defs", JS_DupValue(ctx, defs));
    }

    /* Get current length (= next index) */
    JSValue len_val = JS_GetPropertyStr(ctx, routes, "length");
    int32_t idx = 0;
    JS_ToInt32(ctx, &idx, len_val);
    JS_FreeValue(ctx, len_val);

    /* Store handler function */
    app_put_idx(ctx, routes, (uint32_t)idx, JS_DupValue(ctx, argv[1]));

    /* Store route definition */
    JSValue def = JS_NewObjectProto(ctx, JS_NULL);
    app_put(ctx, def, "method", JS_NewString(ctx, method_names[magic]));
    app_put(ctx, def, "pattern", JS_NewString(ctx, pattern));
    app_put(ctx, def, "handler_id", JS_NewInt32(ctx, idx));

    /* Stash opts.multipart's caps - the plain object of numbers
     * js_app_multipart_caps built above, never the app's object (audit 29)
     * - on the def. routes.c reads them when materializing the
     * KlHttpMultipartConfig. */
    if (has_opts) {
        if (JS_IsObject(mp) && !JS_IsFunction(ctx, mp) && !JS_IsArray(ctx, mp)) {
            app_put(ctx, def, "multipart", mp); /* takes ownership */
        } else {
            JS_FreeValue(ctx, mp);
        }
    }
#ifdef HL_ENABLE_WEB_REQUEST_STREAM
    if (raw_stream) app_put(ctx, def, "rawStream", JS_TRUE);
#endif

    app_put_idx(ctx, defs, (uint32_t)idx, def);

    JS_FreeValue(ctx, defs);
    JS_FreeValue(ctx, routes);
    JS_FreeValue(ctx, store);
    JS_FreeCString(ctx, pattern);

    return JS_UNDEFINED;
}

/* app.use(method, pattern, handler) - middleware registration */
static JSValue js_app_use(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    (void)this_val;
    if (js_app_throw_if_serving(ctx, "app.use")) return JS_EXCEPTION;
    if (argc < 3)
        return JS_ThrowTypeError(ctx, "app.use requires (method, pattern, handler)");

    /* A conversion that throws is the call's error (audit 29: the pattern
     * was converted after it, and a TypeError thrown over both). */
    const char *method = JS_ToCString(ctx, argv[0]);
    if (!method) return JS_EXCEPTION;
    const char *pattern = JS_ToCString(ctx, argv[1]);
    if (!pattern) {
        JS_FreeCString(ctx, method);
        return JS_EXCEPTION;
    }
    if (!JS_IsFunction(ctx, argv[2])) {
        JS_FreeCString(ctx, method);
        JS_FreeCString(ctx, pattern);
        return JS_ThrowTypeError(ctx, "app.use requires (method, pattern, handler)");
    }

    JSValue store = hl_js_internals(ctx);

    /* Store handler in __hull_routes (same array as route handlers) */
    JSValue routes = JS_GetPropertyStr(ctx, store, "__hull_routes");
    if (JS_IsUndefined(routes)) {
        routes = app_new_list(ctx);
        JS_SetPropertyStr(ctx, store, "__hull_routes", JS_DupValue(ctx, routes));
    }

    JSValue routes_len_val = JS_GetPropertyStr(ctx, routes, "length");
    int32_t handler_id = 0;
    JS_ToInt32(ctx, &handler_id, routes_len_val);
    JS_FreeValue(ctx, routes_len_val);

    app_put_idx(ctx, routes, (uint32_t)handler_id,
                JS_DupValue(ctx, argv[2]));
    JS_FreeValue(ctx, routes);

    /* Store in __hull_middleware array with handler_id */
    JSValue mw = JS_GetPropertyStr(ctx, store, "__hull_middleware");
    if (JS_IsUndefined(mw)) {
        mw = app_new_list(ctx);
        JS_SetPropertyStr(ctx, store, "__hull_middleware", JS_DupValue(ctx, mw));
    }

    JSValue len_val = JS_GetPropertyStr(ctx, mw, "length");
    int32_t idx = 0;
    JS_ToInt32(ctx, &idx, len_val);
    JS_FreeValue(ctx, len_val);

    JSValue entry = JS_NewObjectProto(ctx, JS_NULL);
    app_put(ctx, entry, "method", JS_NewString(ctx, method));
    app_put(ctx, entry, "pattern", JS_NewString(ctx, pattern));
    app_put(ctx, entry, "handler_id", JS_NewInt32(ctx, handler_id));
    app_put_idx(ctx, mw, (uint32_t)idx, entry);

    JS_FreeValue(ctx, mw);
    JS_FreeValue(ctx, store);
    JS_FreeCString(ctx, pattern);
    JS_FreeCString(ctx, method);

    return JS_UNDEFINED;
}

/* app.usePost(method, pattern, fn) - register post-body middleware */
static JSValue js_app_use_post(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)this_val;
    if (js_app_throw_if_serving(ctx, "app.usePost")) return JS_EXCEPTION;
    if (argc < 3)
        return JS_ThrowTypeError(ctx, "app.usePost requires (method, pattern, handler)");

    /* A conversion that throws is the call's error (audit 29). */
    const char *method = JS_ToCString(ctx, argv[0]);
    if (!method) return JS_EXCEPTION;
    const char *pattern = JS_ToCString(ctx, argv[1]);
    if (!pattern) {
        JS_FreeCString(ctx, method);
        return JS_EXCEPTION;
    }
    if (!JS_IsFunction(ctx, argv[2])) {
        JS_FreeCString(ctx, method);
        JS_FreeCString(ctx, pattern);
        return JS_ThrowTypeError(ctx, "app.usePost requires (method, pattern, handler)");
    }

    JSValue store = hl_js_internals(ctx);

    /* Store handler in __hull_routes (same array as route handlers) */
    JSValue routes = JS_GetPropertyStr(ctx, store, "__hull_routes");
    if (JS_IsUndefined(routes)) {
        routes = app_new_list(ctx);
        JS_SetPropertyStr(ctx, store, "__hull_routes", JS_DupValue(ctx, routes));
    }

    JSValue routes_len_val = JS_GetPropertyStr(ctx, routes, "length");
    int32_t handler_id = 0;
    JS_ToInt32(ctx, &handler_id, routes_len_val);
    JS_FreeValue(ctx, routes_len_val);

    app_put_idx(ctx, routes, (uint32_t)handler_id,
                JS_DupValue(ctx, argv[2]));
    JS_FreeValue(ctx, routes);

    /* Store in __hull_post_middleware array with handler_id */
    JSValue mw = JS_GetPropertyStr(ctx, store, "__hull_post_middleware");
    if (JS_IsUndefined(mw)) {
        mw = app_new_list(ctx);
        JS_SetPropertyStr(ctx, store, "__hull_post_middleware", JS_DupValue(ctx, mw));
    }

    JSValue len_val = JS_GetPropertyStr(ctx, mw, "length");
    int32_t idx = 0;
    JS_ToInt32(ctx, &idx, len_val);
    JS_FreeValue(ctx, len_val);

    JSValue entry = JS_NewObjectProto(ctx, JS_NULL);
    app_put(ctx, entry, "method", JS_NewString(ctx, method));
    app_put(ctx, entry, "pattern", JS_NewString(ctx, pattern));
    app_put(ctx, entry, "handler_id", JS_NewInt32(ctx, handler_id));
    app_put_idx(ctx, mw, (uint32_t)idx, entry);

    JS_FreeValue(ctx, mw);
    JS_FreeValue(ctx, store);
    JS_FreeCString(ctx, pattern);
    JS_FreeCString(ctx, method);

    return JS_UNDEFINED;
}

/* app.every(interval_ms, handler) - repeating timer */
static JSValue js_app_every(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)this_val;
    if (js_app_throw_if_serving(ctx, "app.every")) return JS_EXCEPTION;
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "app.every requires (interval_ms, handler)");

    int64_t interval_ms;
    if (JS_ToInt64(ctx, &interval_ms, argv[0]) != 0)
        return JS_EXCEPTION;

    if (interval_ms < 100)
        return JS_ThrowRangeError(ctx, "app.every() minimum interval is 100ms");
    /* Stored as a JS number, so it must stay exact (the wiring re-checks). */
    if (interval_ms > ((int64_t)1 << 53))
        return JS_ThrowRangeError(ctx, "app.every() maximum interval is 2^53 ms");

    if (!JS_IsFunction(ctx, argv[1]))
        return JS_ThrowTypeError(ctx, "app.every requires a function handler");

    JSValue store = hl_js_internals(ctx);

    /* Store handler in __hull_timers */
    JSValue timers = JS_GetPropertyStr(ctx, store, "__hull_timers");
    if (JS_IsUndefined(timers)) {
        timers = app_new_list(ctx);
        JS_SetPropertyStr(ctx, store, "__hull_timers", JS_DupValue(ctx, timers));
    }

    JSValue len_val = JS_GetPropertyStr(ctx, timers, "length");
    int32_t handler_id = 0;
    JS_ToInt32(ctx, &handler_id, len_val);
    JS_FreeValue(ctx, len_val);

    app_put_idx(ctx, timers, (uint32_t)handler_id,
                JS_DupValue(ctx, argv[1]));
    JS_FreeValue(ctx, timers);

    /* Store timer def in __hull_timer_defs */
    JSValue defs = JS_GetPropertyStr(ctx, store, "__hull_timer_defs");
    if (JS_IsUndefined(defs)) {
        defs = app_new_list(ctx);
        JS_SetPropertyStr(ctx, store, "__hull_timer_defs", JS_DupValue(ctx, defs));
    }

    JSValue defs_len_val = JS_GetPropertyStr(ctx, defs, "length");
    int32_t idx = 0;
    JS_ToInt32(ctx, &idx, defs_len_val);
    JS_FreeValue(ctx, defs_len_val);

    JSValue entry = JS_NewObjectProto(ctx, JS_NULL);
    app_put(ctx, entry, "type", JS_NewString(ctx, "every"));
    app_put(ctx, entry, "interval_ms", JS_NewInt64(ctx, interval_ms));
    app_put(ctx, entry, "handler_id", JS_NewInt32(ctx, handler_id));
    app_put_idx(ctx, defs, (uint32_t)idx, entry);

    JS_FreeValue(ctx, defs);
    JS_FreeValue(ctx, store);

    return JS_UNDEFINED;
}

/* app.daily(time_str, handler [, opts]) - daily timer at HH:MM */
static JSValue js_app_daily(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)this_val;
    if (js_app_throw_if_serving(ctx, "app.daily")) return JS_EXCEPTION;
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "app.daily requires (time_str, handler)");

    const char *time_str = JS_ToCString(ctx, argv[0]);
    if (!time_str)
        return JS_EXCEPTION;

    /* Character-level validation, no sscanf */
    int bad_fmt = (strlen(time_str) != 5 || time_str[2] != ':' ||
        time_str[0] < '0' || time_str[0] > '9' ||
        time_str[1] < '0' || time_str[1] > '9' ||
        time_str[3] < '0' || time_str[3] > '9' ||
        time_str[4] < '0' || time_str[4] > '9');
    int hour = bad_fmt ? -1 : (time_str[0] - '0') * 10 + (time_str[1] - '0');
    int minute = bad_fmt ? -1 : (time_str[3] - '0') * 10 + (time_str[4] - '0');
    if (bad_fmt || hour > 23 || minute > 59) {
        JS_FreeCString(ctx, time_str);
        return JS_ThrowRangeError(ctx, "app.daily() requires time in HH:MM format");
    }
    JS_FreeCString(ctx, time_str);

    if (!JS_IsFunction(ctx, argv[1]))
        return JS_ThrowTypeError(ctx, "app.daily requires a function handler");

    /* Check opts for localtime */
    int use_localtime = 0;
    if (argc >= 3 && JS_IsObject(argv[2])) {
        JSValue lt_val = JS_GetPropertyStr(ctx, argv[2], "localtime");
        if (JS_IsException(lt_val)) return JS_EXCEPTION;   /* audit 23 */
        if (JS_IsBool(lt_val))
            use_localtime = JS_ToBool(ctx, lt_val);
        JS_FreeValue(ctx, lt_val);
    }

    JSValue store = hl_js_internals(ctx);

    /* Store handler in __hull_timers */
    JSValue timers = JS_GetPropertyStr(ctx, store, "__hull_timers");
    if (JS_IsUndefined(timers)) {
        timers = app_new_list(ctx);
        JS_SetPropertyStr(ctx, store, "__hull_timers", JS_DupValue(ctx, timers));
    }

    JSValue len_val = JS_GetPropertyStr(ctx, timers, "length");
    int32_t handler_id = 0;
    JS_ToInt32(ctx, &handler_id, len_val);
    JS_FreeValue(ctx, len_val);

    app_put_idx(ctx, timers, (uint32_t)handler_id,
                JS_DupValue(ctx, argv[1]));
    JS_FreeValue(ctx, timers);

    /* Store timer def in __hull_timer_defs */
    JSValue defs = JS_GetPropertyStr(ctx, store, "__hull_timer_defs");
    if (JS_IsUndefined(defs)) {
        defs = app_new_list(ctx);
        JS_SetPropertyStr(ctx, store, "__hull_timer_defs", JS_DupValue(ctx, defs));
    }

    JSValue defs_len_val = JS_GetPropertyStr(ctx, defs, "length");
    int32_t idx = 0;
    JS_ToInt32(ctx, &idx, defs_len_val);
    JS_FreeValue(ctx, defs_len_val);

    JSValue entry = JS_NewObjectProto(ctx, JS_NULL);
    app_put(ctx, entry, "type", JS_NewString(ctx, "daily"));
    app_put(ctx, entry, "hour", JS_NewInt32(ctx, hour));
    app_put(ctx, entry, "minute", JS_NewInt32(ctx, minute));
    app_put(ctx, entry, "localtime", JS_NewBool(ctx, use_localtime));
    app_put(ctx, entry, "handler_id", JS_NewInt32(ctx, handler_id));
    app_put_idx(ctx, defs, (uint32_t)idx, entry);

    JS_FreeValue(ctx, defs);
    JS_FreeValue(ctx, store);

    return JS_UNDEFINED;
}

/* ── Helper: store handler in __hull_routes, return handler_id ───── */

static int32_t js_store_handler(JSContext *ctx, JSValueConst func)
{
    JSValue store = hl_js_internals(ctx);
    JSValue routes = JS_GetPropertyStr(ctx, store, "__hull_routes");
    if (JS_IsUndefined(routes)) {
        routes = app_new_list(ctx);
        JS_SetPropertyStr(ctx, store, "__hull_routes", JS_DupValue(ctx, routes));
    }

    JSValue len_val = JS_GetPropertyStr(ctx, routes, "length");
    int32_t handler_id = 0;
    JS_ToInt32(ctx, &handler_id, len_val);
    JS_FreeValue(ctx, len_val);

    app_put_idx(ctx, routes, (uint32_t)handler_id, JS_DupValue(ctx, func));
    JS_FreeValue(ctx, routes);
    JS_FreeValue(ctx, store);
    return handler_id;
}

/* app.ws(path, { onOpen, onMessage, onClose }) - WebSocket endpoint */
static JSValue js_app_ws(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    (void)this_val;
    if (js_app_throw_if_serving(ctx, "app.ws")) return JS_EXCEPTION;
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "app.ws requires (path, handlers)");

    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_EXCEPTION;

    if (!JS_IsObject(argv[1])) {
        JS_FreeCString(ctx, path);
        return JS_ThrowTypeError(ctx, "app.ws requires handlers object");
    }

    /* The handlers are read before anything is registered: a throwing
     * getter fails the call (audit 23 - the endpoint was registered
     * without that handler, the exception left pending). */
    JSValue on_open = JS_GetPropertyStr(ctx, argv[1], "onOpen");
    JSValue on_message = JS_IsException(on_open) ? JS_EXCEPTION
                       : JS_GetPropertyStr(ctx, argv[1], "onMessage");
    JSValue on_close = JS_IsException(on_message) ? JS_EXCEPTION
                     : JS_GetPropertyStr(ctx, argv[1], "onClose");
    if (JS_IsException(on_close)) {
        JS_FreeValue(ctx, on_open);
        JS_FreeValue(ctx, on_message);
        JS_FreeCString(ctx, path);
        return JS_EXCEPTION;
    }

    JSValue store = hl_js_internals(ctx);

    /* Ensure __hull_ws_defs array exists */
    JSValue defs = JS_GetPropertyStr(ctx, store, "__hull_ws_defs");
    if (JS_IsUndefined(defs)) {
        defs = app_new_list(ctx);
        JS_SetPropertyStr(ctx, store, "__hull_ws_defs", JS_DupValue(ctx, defs));
    }

    JSValue len_val = JS_GetPropertyStr(ctx, defs, "length");
    int32_t idx = 0;
    JS_ToInt32(ctx, &idx, len_val);
    JS_FreeValue(ctx, len_val);

    JSValue entry = JS_NewObjectProto(ctx, JS_NULL);
    app_put(ctx, entry, "path", JS_NewString(ctx, path));

    /* Extract and store each callback */
    if (JS_IsFunction(ctx, on_open)) {
        int32_t hid = js_store_handler(ctx, on_open);
        app_put(ctx, entry, "on_open_id", JS_NewInt32(ctx, hid));
    }
    JS_FreeValue(ctx, on_open);

    if (JS_IsFunction(ctx, on_message)) {
        int32_t hid = js_store_handler(ctx, on_message);
        app_put(ctx, entry, "on_message_id", JS_NewInt32(ctx, hid));
    }
    JS_FreeValue(ctx, on_message);

    if (JS_IsFunction(ctx, on_close)) {
        int32_t hid = js_store_handler(ctx, on_close);
        app_put(ctx, entry, "on_close_id", JS_NewInt32(ctx, hid));
    }
    JS_FreeValue(ctx, on_close);

    app_put_idx(ctx, defs, (uint32_t)idx, entry);
    JS_FreeValue(ctx, defs);
    JS_FreeValue(ctx, store);
    JS_FreeCString(ctx, path);

    return JS_UNDEFINED;
}

/* app.sse(path, handler) - SSE endpoint registration */
static JSValue js_app_sse(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)this_val;
    if (js_app_throw_if_serving(ctx, "app.sse")) return JS_EXCEPTION;
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "app.sse requires (path, handler)");

    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_EXCEPTION;

    if (!JS_IsFunction(ctx, argv[1])) {
        JS_FreeCString(ctx, path);
        return JS_ThrowTypeError(ctx, "handler must be a function");
    }

    int32_t handler_id = js_store_handler(ctx, argv[1]);

    JSValue store = hl_js_internals(ctx);

    /* Ensure __hull_sse_defs array exists */
    JSValue defs = JS_GetPropertyStr(ctx, store, "__hull_sse_defs");
    if (JS_IsUndefined(defs)) {
        defs = app_new_list(ctx);
        JS_SetPropertyStr(ctx, store, "__hull_sse_defs", JS_DupValue(ctx, defs));
    }

    JSValue len_val = JS_GetPropertyStr(ctx, defs, "length");
    int32_t idx = 0;
    JS_ToInt32(ctx, &idx, len_val);
    JS_FreeValue(ctx, len_val);

    JSValue entry = JS_NewObjectProto(ctx, JS_NULL);
    app_put(ctx, entry, "path", JS_NewString(ctx, path));
    app_put(ctx, entry, "handler_id", JS_NewInt32(ctx, handler_id));
    app_put_idx(ctx, defs, (uint32_t)idx, entry);

    JS_FreeValue(ctx, defs);
    JS_FreeValue(ctx, store);
    JS_FreeCString(ctx, path);

    return JS_UNDEFINED;
}

/* app.manifest(obj) - declare application capabilities (one-shot) */
/* Forward decls for the conditionally-installed timer methods. */
static JSValue js_app_every(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv);
static JSValue js_app_daily(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv);

/* Scan a manifest object for a `modules` array entry that starts
 * with `prefix` (e.g. "hull/timers"). Returns 1 if found.
 * Manifest and modules array are inspected via JS_GetPropertyStr;
 * caller owns the manifest reference. */
/* Walk a registry spec's deps recursively for a name-prefix match.
 * Mirrors the Lua-side spec_chain_matches; see mod_app.c (lua) for
 * design rationale. */
static int js_spec_chain_matches(const HlModuleSpec *spec, const char *prefix,
                                 size_t plen, int depth)
{
    if (!spec || depth > 8) return 0;
    if (strncmp(spec->name, prefix, plen) == 0) return 1;
    for (int i = 0; i < HL_MODULE_MAX_DEPS && spec->deps[i]; i++) {
        const HlModuleSpec *dep = hl_module_registry_find(spec->deps[i]);
        if (js_spec_chain_matches(dep, prefix, plen, depth + 1)) return 1;
    }
    return 0;
}

/* 1 when the manifest declares a module matching @p prefix (directly or
 * through its deps), 0 when not, -1 with an exception pending. */
static int js_manifest_declares_module(JSContext *ctx, JSValueConst manifest,
                                       const char *prefix)
{
    int found = 0;
    size_t plen = strlen(prefix);

    JSValue modules = JS_GetPropertyStr(ctx, manifest, "modules");
    if (JS_IsException(modules)) return -1;
    if (JS_IsArray(ctx, modules)) {
        JSValue len_val = JS_GetPropertyStr(ctx, modules, "length");
        uint32_t len = 0;
        int lrc = JS_IsException(len_val) ? -1 : JS_ToUint32(ctx, &len, len_val);
        JS_FreeValue(ctx, len_val);
        if (lrc < 0) { JS_FreeValue(ctx, modules); return -1; }
        for (uint32_t i = 0; i < len; i++) {
            JSValue item = JS_GetPropertyUint32(ctx, modules, i);
            if (JS_IsException(item)) { found = -1; break; }
            if (JS_IsString(item)) {
                const char *s = JS_ToCString(ctx, item);
                if (!s) {
                    /* A conversion the budget or the allocator failed is
                     * not "not declared" (audit 27). */
                    JS_FreeValue(ctx, item);
                    found = -1;
                    break;
                }
                if (strncmp(s, prefix, plen) == 0) {
                    /* Fast path: direct prefix match on the declared
                     * string (e.g. "hull/http-server@1"). */
                    found = 1;
                } else {
                    /* Slow path: walk transitive deps so middleware
                     * declarations decorate the app intrinsic the same
                     * way explicit declarations do. */
                    char nameonly[HL_MODULE_NAME_MAX];
                    const char *at = strchr(s, '@');
                    size_t nlen = at ? (size_t)(at - s) : strlen(s);
                    if (nlen + 1 <= sizeof(nameonly)) {
                        memcpy(nameonly, s, nlen);
                        nameonly[nlen] = '\0';
                        const HlModuleSpec *spec =
                            hl_module_registry_find(nameonly);
                        if (js_spec_chain_matches(spec, prefix, plen, 0))
                            found = 1;
                    }
                }
                JS_FreeCString(ctx, s);
            }
            JS_FreeValue(ctx, item);
            if (found) break;
        }
    }
    JS_FreeValue(ctx, modules);
    return found;
}

/* Install app.every / app.daily on the exported `app` object.
 * The app object is stashed in the internal store (hl_js_internals) under
 * __hull_app_ref by js_app_module_init so this function can reach it.
 * Mirrors the Lua partial-class pattern. */
/* Install app.transform (hull/build-plugin): runtime/js/build_plugin.c. */
static int js_install_app_transform(JSContext *ctx)
{
    JSValue store = hl_js_internals(ctx);
    JSValue app = JS_GetPropertyStr(ctx, store, "__hull_app_ref");
    JS_FreeValue(ctx, store);
    int rc = JS_IsObject(app) ? hl_js_install_app_transform(ctx, app) : 0;
    JS_FreeValue(ctx, app);
    return rc;
}

static void js_install_app_timers(JSContext *ctx)
{
#ifdef HL_ENABLE_WEB_TIMERS
    HlJS *js = JS_GetContextOpaque(ctx);
    js->web_timers_allowed = 1;
#endif
    JSValue store = hl_js_internals(ctx);
    JSValue app = JS_GetPropertyStr(ctx, store, "__hull_app_ref");
    if (JS_IsObject(app)) {
        JS_SetPropertyStr(ctx, app, "every",
            JS_NewCFunction(ctx, js_app_every, "every", 2));
        JS_SetPropertyStr(ctx, app, "daily",
            JS_NewCFunction(ctx, js_app_daily, "daily", 3));
    }
    JS_FreeValue(ctx, app);
    JS_FreeValue(ctx, store);
}

/* Install the REST + middleware + router surface. Called when the
 * manifest declares "hull/http-server@1". Mirrors install_app_http_server
 * on the Lua side. The router is a pure-JS class evaluated against
 * the live `app` object. */
static void js_install_app_http_server(JSContext *ctx)
{
    JSValue store = hl_js_internals(ctx);
    JSValue app = JS_GetPropertyStr(ctx, store, "__hull_app_ref");
    JS_FreeValue(ctx, store);
    if (JS_IsObject(app)) {
        JS_SetPropertyStr(ctx, app, "get",
            JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_app_route,
                                 "get", 2, JS_CFUNC_generic_magic, 0));
        JS_SetPropertyStr(ctx, app, "post",
            JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_app_route,
                                 "post", 2, JS_CFUNC_generic_magic, 1));
        JS_SetPropertyStr(ctx, app, "put",
            JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_app_route,
                                 "put", 2, JS_CFUNC_generic_magic, 2));
        JS_SetPropertyStr(ctx, app, "delete",
            JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_app_route,
                                 "delete", 2, JS_CFUNC_generic_magic, 3));
        JS_SetPropertyStr(ctx, app, "del",
            JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_app_route,
                                 "del", 2, JS_CFUNC_generic_magic, 3));
        JS_SetPropertyStr(ctx, app, "patch",
            JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_app_route,
                                 "patch", 2, JS_CFUNC_generic_magic, 4));
        JS_SetPropertyStr(ctx, app, "options",
            JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)js_app_route,
                                 "options", 2, JS_CFUNC_generic_magic, 6));
        JS_SetPropertyStr(ctx, app, "use",
            JS_NewCFunction(ctx, js_app_use, "use", 3));
        JS_SetPropertyStr(ctx, app, "usePost",
            JS_NewCFunction(ctx, js_app_use_post, "usePost", 3));
    }

    /* Router (pure JS). The source evaluates to a function that is called
     * with the freshly-decorated app. It used to read the app from a
     * temporary globalThis property, which app code could define first as
     * a getter / setter and see or swap (audit 19). */
    static const char router_src[] =
"(function(app) {\n"
"  class Router {\n"
"    constructor(prefix, opts) { this.prefix = prefix || ''; this.opts = opts; }\n"
"    get(p, h)     { app.get    (this.prefix + p, h); return this; }\n"
"    post(p, h)    { app.post   (this.prefix + p, h); return this; }\n"
"    put(p, h)     { app.put    (this.prefix + p, h); return this; }\n"
"    delete(p, h)  { app.delete (this.prefix + p, h); return this; }\n"
"    patch(p, h)   { app.patch  (this.prefix + p, h); return this; }\n"
"    options(p, h) { app.options(this.prefix + p, h); return this; }\n"
"    use(...args) {\n"
"      if (typeof args[0] === 'function') app.use('*', this.prefix + '/*', args[0]);\n"
"      else app.use(args[0], this.prefix + args[1], args[2]);\n"
"      return this;\n"
"    }\n"
"    usePost(...args) {\n"
"      if (typeof args[0] === 'function') app.usePost('*', this.prefix + '/*', args[0]);\n"
"      else app.usePost(args[0], this.prefix + args[1], args[2]);\n"
"      return this;\n"
"    }\n"
"    ws(p, h)  { if (app.ws)  app.ws (this.prefix + p, h); return this; }\n"
"    sse(p, h) { if (app.sse) app.sse(this.prefix + p, h); return this; }\n"
"    router(sub, opts) { return new Router(this.prefix + (sub || ''), opts); }\n"
"  }\n"
"  app.router = function(prefix, opts) { return new Router(prefix, opts); };\n"
"})\n";

    JSValue init = JS_Eval(ctx, router_src, sizeof(router_src) - 1,
                           "<hull-router-init>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsFunction(ctx, init)) {
        JSValue rret = JS_Call(ctx, init, JS_UNDEFINED, 1, &app);
        if (JS_IsException(rret))
            JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, rret);
    } else if (JS_IsException(init)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    JS_FreeValue(ctx, init);
    JS_FreeValue(ctx, app);
}

/* Install app.ws on the exported `app` object. */
static void js_install_app_ws_server(JSContext *ctx)
{
    JSValue store = hl_js_internals(ctx);
    JSValue app = JS_GetPropertyStr(ctx, store, "__hull_app_ref");
    if (JS_IsObject(app)) {
        JS_SetPropertyStr(ctx, app, "ws",
            JS_NewCFunction(ctx, js_app_ws, "ws", 2));
    }
    JS_FreeValue(ctx, app);
    JS_FreeValue(ctx, store);
}

/* Install app.sse on the exported `app` object. */
static void js_install_app_sse(JSContext *ctx)
{
    JSValue store = hl_js_internals(ctx);
    JSValue app = JS_GetPropertyStr(ctx, store, "__hull_app_ref");
    if (JS_IsObject(app)) {
        JS_SetPropertyStr(ctx, app, "sse",
            JS_NewCFunction(ctx, js_app_sse, "sse", 2));
    }
    JS_FreeValue(ctx, app);
    JS_FreeValue(ctx, store);
}

/* Freeze @p v deeply in C (an app could have replaced Object.freeze):
 * every own property non-writable and non-configurable, no extensions.
 * A plain object also loses its prototype, so an app reading getManifest()
 * never sees an inherited Object.prototype.hosts. (manifest_js.c reads own
 * properties only in any case: an inherited field never reaches the
 * enforced policy.) Arrays keep Array.prototype so getManifest().modules.map
 * still works. */
static int js_manifest_freeze(JSContext *ctx, JSValueConst v, int depth)
{
    if (!JS_IsObject(v)) return 0;
    if (depth > 16) { JS_ThrowRangeError(ctx, "app.manifest: nested too deeply"); return -1; }
    JSPropertyEnum *tab = NULL;
    uint32_t n = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &n, v,
                               JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK) < 0)
        return -1;
    int rc = 0;
    for (uint32_t i = 0; i < n && rc == 0; i++) {
        JSValue pv = JS_GetProperty(ctx, v, tab[i].atom);
        if (JS_IsException(pv)) { rc = -1; break; }
        if (js_manifest_freeze(ctx, pv, depth + 1) != 0) rc = -1;
        if (rc == 0 &&
            JS_DefineProperty(ctx, v, tab[i].atom, JS_UNDEFINED, JS_UNDEFINED,
                              JS_UNDEFINED,
                              JS_PROP_HAS_WRITABLE | JS_PROP_HAS_CONFIGURABLE) < 0)
            rc = -1;
        JS_FreeValue(ctx, pv);
    }
    for (uint32_t i = 0; i < n; i++) JS_FreeAtom(ctx, tab[i].atom);
    js_free(ctx, tab);
    if (rc == 0) {
        int is_arr = JS_IsArray(ctx, v);
        if (is_arr < 0 || (!is_arr && JS_SetPrototype(ctx, v, JS_NULL) < 0))
            rc = -1;
    }
    if (rc == 0 && JS_PreventExtensions(ctx, v) < 0) rc = -1;
    return rc;
}

/* globalThis.__hull_manifest's getter: the C-held manifest, or undefined. */
static JSValue js_manifest_global_get(JSContext *ctx, JSValueConst this_val)
{
    (void)this_val;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->manifest) return JS_UNDEFINED;
    return JS_DupValue(ctx, *(JSValue *)js->manifest);
}

int hl_js_define_manifest_global(JSContext *ctx)
{
    JSValue global = JS_GetGlobalObject(ctx);
    JSAtom a = JS_NewAtom(ctx, "__hull_manifest");
    JSCFunctionType ft;
    ft.getter = js_manifest_global_get;
    JSValue getter = JS_NewCFunction2(ctx, ft.generic, "__hull_manifest", 0,
                                      JS_CFUNC_getter, 0);
    /* Neither configurable nor enumerable, no setter: assignment fails, and
     * so do defineProperty and delete. */
    int rc = JS_IsException(getter) ? -1
           : JS_DefinePropertyGetSet(ctx, global, a, getter, JS_UNDEFINED,
                                     JS_PROP_HAS_GET | JS_PROP_HAS_SET |
                                     JS_PROP_HAS_CONFIGURABLE |
                                     JS_PROP_HAS_ENUMERABLE | JS_PROP_THROW);
    if (rc < 0) JS_FreeValue(ctx, JS_GetException(ctx));
    JS_FreeAtom(ctx, a);
    JS_FreeValue(ctx, global);
    return rc < 0 ? -1 : 0;
}

static JSValue js_app_manifest_store(JSContext *ctx, HlJS *js,
                                     JSValueConst arg);

static JSValue js_app_manifest(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "app.manifest requires an object");
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js)
        return JS_ThrowInternalError(ctx, "app.manifest: no runtime");

    /* Reject second call - manifest is immutable once declared. A call
     * nested inside this one (from a toJSON, a getter or a Proxy trap the
     * argument's stringify runs) is refused too: it stored its own manifest
     * and installed its decorations, then the outer call overwrote the
     * stored one - app.get / app.every came from a manifest that was not the
     * signed, enforced one (audit 7 L1). */
    if (js->manifest || js->manifest_busy)
        return JS_ThrowTypeError(ctx, "app.manifest() can only be called once");
    /* Only the top level declares the manifest: a call from app.main, a
     * handler or code after a top-level await would install decorations and
     * report a manifest the runner never extracted, resolved or verified
     * (audit 44). */
    if (js->base.manifest_closed)
        return JS_ThrowTypeError(ctx, "app.manifest() can only be called at "
                                      "the app's top level, before it "
                                      "finishes loading");
    js->manifest_busy = 1;
    JSValue r = js_app_manifest_store(ctx, js, argv[0]);
    js->manifest_busy = 0;
    return r;
}

static JSValue js_app_manifest_store(JSContext *ctx, HlJS *js,
                                     JSValueConst arg)
{
    /* A plain, frozen copy (a JSON round trip: data only), held in C: the
     * policy extractor and the --verify-sig encoder read this one value, and
     * nothing app code can reach replaces it. An array is not a manifest:
     * its fields would be read through Array.prototype. */
    JSValue copy;
    {
        JSValue txt = JS_JSONStringify(ctx, arg, JS_UNDEFINED, JS_UNDEFINED);
        if (JS_IsException(txt)) return JS_EXCEPTION;
        size_t tl = 0;
        const char *ts = JS_ToCStringLen(ctx, &tl, txt);
        JS_FreeValue(ctx, txt);
        if (!ts) return JS_EXCEPTION;
        copy = JS_ParseJSON(ctx, ts, tl, "<manifest>");
        JS_FreeCString(ctx, ts);
        if (JS_IsException(copy)) return JS_EXCEPTION;
        int is_obj = JS_IsObject(copy) && JS_IsArray(ctx, copy) == 0;
        if (!is_obj || js_manifest_freeze(ctx, copy, 0) != 0) {
            JS_FreeValue(ctx, copy);
            return is_obj ? JS_EXCEPTION
                          : JS_ThrowTypeError(ctx, "app.manifest requires an object");
        }
    }
    JSValue *slot = malloc(sizeof *slot);
    if (!slot) {
        JS_FreeValue(ctx, copy);
        return JS_ThrowOutOfMemory(ctx);
    }
    *slot = JS_DupValue(ctx, copy);
    js->manifest = slot;

#ifdef HL_ENABLE_WEB_PERFORMANCE
    js->web_performance_allowed = js_manifest_declares_module(ctx, copy, "hull/time@1");
    if (js->web_performance_allowed < 0) {
        js->web_performance_allowed = 0;
        JS_FreeValue(ctx, copy);
        return JS_EXCEPTION;
    }
#endif
#ifdef HL_ENABLE_WEB_BASE64
    js->web_base64_allowed = js_manifest_declares_module(ctx, copy, "hull/encoding@1");
    if (js->web_base64_allowed < 0) {
        js->web_base64_allowed = 0;
        JS_FreeValue(ctx, copy);
        return JS_EXCEPTION;
    }
#endif
#ifdef HL_ENABLE_WEB_CRYPTO
    js->web_crypto_allowed = js_manifest_declares_module(ctx, copy, "hull/crypto@1");
    if (js->web_crypto_allowed < 0) {
        js->web_crypto_allowed = 0;
        JS_FreeValue(ctx, copy);
        return JS_EXCEPTION;
    }
#endif
    /* Module-conditional method installation. Each declared module
     * may decorate the `app` intrinsic with additional methods. */
    static const struct {
        const char *prefix;
        void (*install)(JSContext *);
    } decorations[] = {
        { "hull/http-server",   js_install_app_http_server },
        { "hull/web/ws-server", js_install_app_ws_server },
        { "hull/web/sse",       js_install_app_sse },
        { "hull/timers",        js_install_app_timers },
    };
    for (size_t i = 0; i < sizeof decorations / sizeof decorations[0]; i++) {
        int d = js_manifest_declares_module(ctx, copy, decorations[i].prefix);
        if (d < 0) {   /* the exception is pending (audit 27) */
            JS_FreeValue(ctx, copy);
            return JS_EXCEPTION;
        }
        if (d) decorations[i].install(ctx);
    }
    {
        int d = js_manifest_declares_module(ctx, copy, "hull/build-plugin");
        if (d < 0 || (d && js_install_app_transform(ctx) != 0)) {
            JS_FreeValue(ctx, copy);
            return JS_EXCEPTION;
        }
    }

    JS_FreeValue(ctx, copy);
    return JS_UNDEFINED;
}

/* app.getManifest() - retrieve the stored manifest object */
static JSValue js_app_get_manifest(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;

    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->manifest)
        return JS_NULL;
    return JS_DupValue(ctx, *(JSValue *)js->manifest);
}

/* Define @p key on @p o; -1 (o left for the caller to free) on failure. */
static int js_app_def(JSContext *ctx, JSValue o, const char *key, JSValue v)
{
    if (JS_IsException(v)) return -1;
    return JS_DefinePropertyValueStr(ctx, o, key, v, JS_PROP_C_W_E) < 0 ? -1 : 0;
}

/* app.process() -> { uid, euid, gid, egid, groups: number[] }.
 * The process's own numeric ids (getuid / geteuid / getgid / getegid /
 * getgroups); no name lookup. Read at each call. Throws when getgroups
 * fails. */
static JSValue js_app_process(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (hl_js_budget_charge(ctx, HL_WORK_CALL_UNITS + HL_SELF_MAX_GROUPS / 8))
        return JS_EXCEPTION;
    HlSelfIds ids;   /* ~4 KiB, on the C stack */
    if (hl_cap_self_ids(&ids) != 0)
        return JS_ThrowInternalError(ctx, "app.process: getgroups failed");
    JSValue o = JS_NewObject(ctx);
    if (JS_IsException(o)) return o;
    JSValue groups = JS_NewArray(ctx);
    if (JS_IsException(groups)) { JS_FreeValue(ctx, o); return groups; }
    for (uint32_t i = 0; i < ids.ngroups; i++) {
        if (JS_DefinePropertyValueUint32(ctx, groups, i,
                JS_NewInt64(ctx, (int64_t)ids.groups[i]), JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, groups);
            JS_FreeValue(ctx, o);
            return JS_EXCEPTION;
        }
    }
    if (js_app_def(ctx, o, "uid",  JS_NewInt64(ctx, (int64_t)ids.uid))  != 0 ||
        js_app_def(ctx, o, "euid", JS_NewInt64(ctx, (int64_t)ids.euid)) != 0 ||
        js_app_def(ctx, o, "gid",  JS_NewInt64(ctx, (int64_t)ids.gid))  != 0 ||
        js_app_def(ctx, o, "egid", JS_NewInt64(ctx, (int64_t)ids.egid)) != 0 ||
        js_app_def(ctx, o, "groups", groups) != 0) {
        JS_FreeValue(ctx, o);
        return JS_EXCEPTION;
    }
    return o;
}

/* app.binary() -> { sha256: string | null, version: string }.
 * sha256: the running executable's SHA-256 (cap/self.h), only for a built
 * binary - null for an app run from source. Hashed on the first call
 * (charged before the work, 1 unit per 8 bytes), cached after. */
static JSValue js_app_binary(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    uint64_t pending = hl_cap_self_binary_pending_bytes();
    if (hl_js_budget_charge(ctx, HL_WORK_CALL_UNITS + pending / 8))
        return JS_EXCEPTION;
    char hex[65];
    int have = hl_cap_self_binary_sha256(hex) == 0;
    JSValue o = JS_NewObject(ctx);
    if (JS_IsException(o)) return o;
    if (js_app_def(ctx, o, "sha256",
                   have ? JS_NewString(ctx, hex) : JS_NULL) != 0 ||
        js_app_def(ctx, o, "version",
                   JS_NewString(ctx, hl_cap_self_version())) != 0) {
        JS_FreeValue(ctx, o);
        return JS_EXCEPTION;
    }
    return o;
}

/* app.main(fn) - register a startup hook.
 *
 * Lifecycle: serve.c invokes the function once after manifest extraction
 * + sandbox + migrations, on the event loop thread. If the app also
 * registered routes / middleware / timers / WebSocket / SSE handlers,
 * the HTTP listener auto-starts after main resolves. Returning a
 * non-zero exit code from main short-circuits - the process exits with
 * that code even if routes are registered. Apps with main only and no
 * routes exit when main returns. */
static JSValue js_app_main(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(ctx, "app.main requires a function");

    if (js_app_main_registered(ctx))
        return JS_ThrowTypeError(ctx, "app.main() can only be called once");

    JSValue store = hl_js_internals(ctx);
    JS_SetPropertyStr(ctx, store, "__hull_main", JS_DupValue(ctx, argv[0]));
    JS_FreeValue(ctx, store);

    return JS_UNDEFINED;
}

static int js_app_module_init(JSContext *ctx, JSModuleDef *m)
{
    if (hl_js_check_module_declared(ctx, "hull/app", "hull:app") != 0) return -1;

    JSValue app = JS_NewObject(ctx);

    /* Default app surface is just bootstrap registration. Every other
     * method (get/post/use/router/ws/sse/every/daily) is installed
     * conditionally by js_app_manifest based on which modules the
     * manifest declares:
     *   hull/http-server@1 → get/post/put/delete/del/patch/options +
     *                         use/usePost + router
     *   hull/web/ws-server@1   → ws
     *   hull/web/sse@1         → sse
     *   hull/timers@1      → every/daily
     */
    JS_SetPropertyStr(ctx, app, "main",
                      JS_NewCFunction(ctx, js_app_main, "main", 1));
    JS_SetPropertyStr(ctx, app, "manifest",
                      JS_NewCFunction(ctx, js_app_manifest, "manifest", 1));
    JS_SetPropertyStr(ctx, app, "getManifest",
                      JS_NewCFunction(ctx, js_app_get_manifest, "getManifest", 0));
    JS_SetPropertyStr(ctx, app, "process",
                      JS_NewCFunction(ctx, js_app_process, "process", 0));
    JS_SetPropertyStr(ctx, app, "binary",
                      JS_NewCFunction(ctx, js_app_binary, "binary", 0));

    /* Stash the app object in the internal store so js_app_manifest can
     * find it later to install module-conditional methods. */
    JSValue store = hl_js_internals(ctx);
    JS_SetPropertyStr(ctx, store, "__hull_app_ref", JS_DupValue(ctx, app));
    JS_FreeValue(ctx, store);

    JS_SetModuleExport(ctx, m, "app", app);
    return 0;
}

int hl_js_init_app_module(JSContext *ctx, HlJS *js)
{
    (void)js;
    JSModuleDef *m = JS_NewCModule(ctx, "hull:app", js_app_module_init);
    if (!m)
        return -1;
    JS_AddModuleExport(ctx, m, "app");
    return 0;
}
