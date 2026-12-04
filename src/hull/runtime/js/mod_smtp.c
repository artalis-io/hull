/*
 * mod_smtp.c - hull:smtp module (email sending)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "refusal.h"
#include "mod_buffer.h"
#include "internal.h"            /* async gate, instruction budget */
#include "hull/cap/smtp.h"
#include "db_wait.h"   /* hl_js_db_refuse_wait */
#include "hull/cap/smtp_op.h"
#include "hull/cap/smtp_async.h"
#include "hull/shared/async.h"
#include "hull/net_backend.h"
#include "hull/shared/offheap.h"
#include "hull/shared/work_charge.h"

#include <stdio.h>

static void js_free_string_array(JSContext *ctx, const char **strs, int count)
{
    if (!strs) return;
    for (int i = 0; i < count; i++) {
        if (strs[i])
            JS_FreeCString(ctx, strs[i]);
    }
    js_free(ctx, strs);
}

/* Recipients past this many are refused (parity with Lua): SMTP servers cap
 * RCPT TO at 100 per message (RFC 5321 4.5.3.1.8's minimum). */
#define HL_JS_SMTP_CC_MAX 1000

/* Helper: copy the strings of an Array. Every entry is copied or the whole
 * call fails (audit 10): it used to drop - silently - a non-string entry and
 * one whose conversion failed (leaving that exception pending), and its
 * result was never checked, so a message went out to fewer recipients than
 * asked. 0 on success; -1 with an exception thrown, nothing allocated. */
static int js_get_string_array(JSContext *ctx, JSValueConst arr,
                               const char *what,
                               const char ***out, int *out_count)
{
    *out = NULL;
    *out_count = 0;

    JSValue len_val = JS_GetPropertyStr(ctx, arr, "length");
    if (JS_IsException(len_val))
        return -1;
    int64_t len = 0;
    int bad = JS_ToInt64(ctx, &len, len_val);
    JS_FreeValue(ctx, len_val);
    if (bad)
        return -1;
    if (len <= 0)
        return 0;
    if (len > HL_JS_SMTP_CC_MAX) {
        JS_ThrowRangeError(ctx, "smtp.send: %s has more than %d entries",
                           what, HL_JS_SMTP_CC_MAX);
        return -1;
    }

    const char **strs = js_mallocz(ctx, (size_t)len * sizeof(const char *));
    if (!strs)
        return -1;

    int count = 0;
    for (int64_t i = 0; i < len; i++) {
        JSValue v = JS_GetPropertyUint32(ctx, arr, (uint32_t)i);
        if (JS_IsException(v))
            goto fail;
        if (!JS_IsString(v)) {
            JS_FreeValue(ctx, v);
            JS_ThrowTypeError(ctx, "smtp.send: %s[%d] must be a string",
                              what, (int)i);
            goto fail;
        }
        strs[count] = JS_ToCString(ctx, v);
        JS_FreeValue(ctx, v);
        if (!strs[count])
            goto fail;
        count++;
    }

    *out = strs;
    *out_count = count;
    return 0;

fail:
    js_free_string_array(ctx, strs, count);
    return -1;
}

/* Build the { ok, error? } SMTP result object. */
static JSValue js_smtp_result_obj(JSContext *ctx, int ok, const char *err)
{
    /* Defined and checked (audit 29): JS_EXCEPTION when it cannot be made. */
    JSValue o = JS_NewObject(ctx);
    if (JS_IsException(o)) return o;
    if (JS_DefinePropertyValueStr(ctx, o, "ok", ok ? JS_TRUE : JS_FALSE,
                                  JS_PROP_C_W_E) < 0)
        goto fail;
    if (!ok) {
        JSValue e = JS_NewString(ctx, err ? err : "smtp send failed");
        if (JS_IsException(e) ||
            JS_DefinePropertyValueStr(ctx, o, "error", e, JS_PROP_C_W_E) < 0)
            goto fail;
    }
    return o;
fail:
    JS_FreeValue(ctx, o);
    return JS_EXCEPTION;
}

/* Wrap @p value in an already-resolved Promise (consumes @p value). Every SMTP
 * outcome - sync no-loop, immediate scheduling failure, validation failure - is
 * returned this way so smtp.send ALWAYS returns a Promise resolving to {ok,error}.
 * Returns JS_EXCEPTION only if the promise capability itself cannot be created. */
static JSValue js_resolved_promise(JSContext *ctx, JSValue value)
{
    if (JS_IsException(value)) return value;   /* audit 29 */
    JSValue rf[2];
    JSValue promise = JS_NewPromiseCapability(ctx, rf);
    if (JS_IsException(promise)) { JS_FreeValue(ctx, value); return JS_EXCEPTION; }
    JSValue r = JS_Call(ctx, rf[0], JS_UNDEFINED, 1, (JSValueConst *)&value);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, value);
    JS_FreeValue(ctx, rf[0]);
    JS_FreeValue(ctx, rf[1]);
    return promise;
}

static JSValue js_resolved_result(JSContext *ctx, int ok, const char *err)
{
    return js_resolved_promise(ctx, js_smtp_result_obj(ctx, ok, err));
}

/* Async resume push_result: read the published terminal (audit once) and produce
 * the { ok, error } value the cont resolves the Promise with. driver is the
 * HlSmtpAsyncOp. No JSValue/JSContext ever crosses to the worker; this runs on the
 * event-loop thread at resume. */
static JSValue js_push_smtp_result(JSContext *ctx, void *driver)
{
    HlSmtpResult r;
    hl_smtp_async_finish((HlSmtpAsyncOp *)driver, &r);
    return js_smtp_result_obj(ctx, r.rc == 0, r.token);
}

/* smtp.send(opts) */
static JSValue js_smtp_send(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)this_val;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.smtp_cfg)
        return JS_ThrowInternalError(ctx, "smtp not configured (no hosts in manifest)");
    if (hl_js_db_refuse_wait(ctx, "smtp.send()")) return JS_EXCEPTION;

    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(ctx, "smtp.send requires an options object");

    JSValueConst opts = argv[0];

    /* Extract fields. A getter that throws (or the budget interrupt) fails
     * the call with its exception, and no later getter runs (audit 23: the
     * field read as absent - a resolved "host required" - with the
     * exception left pending). So does a string that failed to convert. */
    static const char *const keys[12] = {
        "host", "port", "username", "password", "tls", "from", "to",
        "subject", "body", "content_type", "reply_to", "cc",
    };
    JSValue vals[12];
    int got_exc = 0;
    for (int i = 0; i < 12; i++) {
        vals[i] = got_exc ? JS_UNDEFINED : JS_GetPropertyStr(ctx, opts, keys[i]);
        if (JS_IsException(vals[i])) { vals[i] = JS_UNDEFINED; got_exc = 1; }
    }
    JSValue v_host = vals[0], v_port = vals[1], v_user = vals[2],
            v_pass = vals[3], v_tls = vals[4], v_from = vals[5],
            v_to = vals[6], v_subj = vals[7], v_body = vals[8],
            v_ct = vals[9], v_rto = vals[10], v_cc = vals[11];

    const char *host = JS_IsString(v_host) ? JS_ToCString(ctx, v_host) : NULL;
    /* Range-checked, not wrapped (audit 37): ToInt32 of 2^32 + 25 is 25.
     * Out of range (or not an integer) is 0, which validation refuses. */
    int32_t port = 587;
    if (JS_IsNumber(v_port)) {
        double p = 0;
        JS_ToFloat64(ctx, &p, v_port);   /* a number: no conversion code */
        port = p >= 1 && p <= 65535 && p == (double)(int32_t)p ? (int32_t)p : 0;
    }
    const char *username = JS_IsString(v_user) ? JS_ToCString(ctx, v_user) : NULL;
    const char *password = JS_IsString(v_pass) ? JS_ToCString(ctx, v_pass) : NULL;

    int use_tls = 0;
    if (JS_IsBool(v_tls)) {
        use_tls = JS_ToBool(ctx, v_tls) ? 1 : 0;
    } else if (JS_IsNumber(v_tls)) {
        int32_t t = 0;
        JS_ToInt32(ctx, &t, v_tls);
        use_tls = t;
    }

    const char *from = JS_IsString(v_from) ? JS_ToCString(ctx, v_from) : NULL;
    const char *to   = JS_IsString(v_to)   ? JS_ToCString(ctx, v_to)   : NULL;
    const char *subject = JS_IsString(v_subj) ? JS_ToCString(ctx, v_subj) : NULL;
    const char *body = JS_IsString(v_body) ? JS_ToCString(ctx, v_body) : NULL;
    const char *content_type = JS_IsString(v_ct) ? JS_ToCString(ctx, v_ct) : NULL;
    const char *reply_to = JS_IsString(v_rto) ? JS_ToCString(ctx, v_rto) : NULL;
    if ((JS_IsString(v_host) && !host) || (JS_IsString(v_user) && !username) ||
        (JS_IsString(v_pass) && !password) || (JS_IsString(v_from) && !from) ||
        (JS_IsString(v_to) && !to) || (JS_IsString(v_subj) && !subject) ||
        (JS_IsString(v_body) && !body) || (JS_IsString(v_ct) && !content_type) ||
        (JS_IsString(v_rto) && !reply_to))
        got_exc = 1;

    /* CC array: copied whole, or smtp.send throws (audit 10). */
    const char **cc = NULL;
    int cc_count = 0;
    int cc_failed = 0;
    if (!got_exc && !JS_IsUndefined(v_cc) && !JS_IsNull(v_cc)) {
        int is_arr = JS_IsArray(ctx, v_cc);
        if (is_arr < 0) {
            cc_failed = 1;
        } else if (!is_arr) {
            JS_ThrowTypeError(ctx, "smtp.send: cc must be an array of strings");
            cc_failed = 1;
        } else if (js_get_string_array(ctx, v_cc, "cc", &cc, &cc_count) != 0) {
            cc_failed = 1;
        }
    }

    /* Free JS values */
    JS_FreeValue(ctx, v_host);
    JS_FreeValue(ctx, v_port);
    JS_FreeValue(ctx, v_user);
    JS_FreeValue(ctx, v_pass);
    JS_FreeValue(ctx, v_tls);
    JS_FreeValue(ctx, v_from);
    JS_FreeValue(ctx, v_to);
    JS_FreeValue(ctx, v_subj);
    JS_FreeValue(ctx, v_body);
    JS_FreeValue(ctx, v_ct);
    JS_FreeValue(ctx, v_rto);
    JS_FreeValue(ctx, v_cc);

    /* smtp.send ALWAYS returns a Promise for SMTP outcomes (resolving to
     * {ok,error}); it rejects/throws only for argument/type/binding failures. */
    JSValue result;
    if (cc_failed || got_exc) {
        result = JS_EXCEPTION;
        goto cleanup;
    }

    /* Missing required field: an SMTP-outcome-style {ok:false} (parity with Lua),
     * returned as an already-resolved Promise - NOT a reject. */
    if (!host || !from || !to || !subject || !body) {
        const char *missing = !host ? "host" : !from ? "from" :
                              !to ? "to" : !subject ? "subject" : "body";
        char errbuf[64];
        snprintf(errbuf, sizeof(errbuf), "%s required", missing);
        result = js_resolved_result(ctx, 0, errbuf);
        goto cleanup;
    }

    /* Build message struct */
    HlSmtpMessage msg = {
        .host = host,
        .port = port,
        .username = username,
        .password = password,
        .use_tls = use_tls,
        .from = from,
        .to = to,
        .cc = cc,
        .cc_count = cc_count,
        .reply_to = reply_to,
        .subject = subject,
        .body = body,
        .content_type = content_type,
    };

    /* The send copies the message (into the owned op, or onto the wire on
     * the sync path): charged 1 unit per 8 bytes before the work (audit 26:
     * a loop of sends refused at admission copied it on every call,
     * uncharged). */
    size_t copy_bytes = hl_smtp_message_bytes(&msg);
    /* Plus the send itself - DNS, connect, TLS and the conversation - as
     * an HTTP request is (audit 41). */
    if (hl_js_budget_charge(ctx, HL_WORK_SMTP_SEND_UNITS +
                                 hl_work_bytes_units(copy_bytes)) < 0) {
        result = JS_EXCEPTION;
        goto cleanup;
    }

    /* No active event loop (app.main CLI / in-process test harness): synchronous
     * model 1, returned as an already-resolved Promise. The ONLY sync path; we
     * never fall back to it merely because admission or the pool is unavailable. */
    if (!js->base.async_ctx || !js->base.smtp_async) {
        const char *err_msg = NULL;
        int rc = hl_cap_smtp_send(js->base.smtp_cfg, &msg, &err_msg);
        result = js_resolved_result(ctx, rc == 0, err_msg);
        goto cleanup;
    }

    /* Active loop: model 2 (regardless of cap). Validate (CR/LF in a header
     * field, missing fields) and authorize the host on the submit side (audited
     * once here) before any reservation or worker submission. */
    /* Again, after the message getters (app code that could BEGIN), as
     * http.fetch does (audit 22). */
    if (hl_js_async_gate(ctx, js, "smtp.send") != 0 ||
        hl_js_db_refuse_wait(ctx, "smtp.send()")) {
        result = JS_EXCEPTION;
        goto cleanup;
    }
    if (hl_smtp_validate_message(&msg) != 0) {
        result = js_resolved_result(ctx, 0, "validation_failed");
        goto cleanup;
    }
    if (hl_smtp_check_host(js->base.smtp_cfg, msg.host, msg.port) != 0) {
        hl_smtp_audit_denied(&msg);
        result = js_resolved_result(ctx, 0, "host_not_allowed");
        goto cleanup;
    }

    /* Deep-copy the message into an owned op (crosses to the worker; no JS
     * value/context ever does). */
    int to_ms = js->base.smtp_cfg->timeout_ms > 0 ? js->base.smtp_cfg->timeout_ms : 0;
    /* The owned copy lives until the op is done: held on the VM's off-heap
     * total under its heap limit, given back when the async ctx goes - N
     * sends in flight held N copies of one big body (audit 26). */
    HlOffheapHold copy_hold = {0};
    if (hl_offheap_take(&copy_hold, &js->wasm_buf_bytes, js->max_heap_bytes,
                        copy_bytes) != 0) {
        result = hl_js_refuse(ctx, HL_REFUSAL_BUSY, JS_ThrowRangeError(ctx, "smtp.send: a %zu-byte message would "
                                    "take the VM's off-heap copies past its "
                                    "heap limit", copy_bytes));
        goto cleanup;
    }
    HlSmtpOp *op = hl_smtp_op_create(&msg, to_ms);
    if (!op) { hl_offheap_drop(&copy_hold);
               result = js_resolved_result(ctx, 0, "connect_failed"); goto cleanup; }

    HlAsyncCtx *actx = hl_async_ctx_create(js->server, js->base.net_ctx,
                                           js->base.alloc);
    if (!actx) { hl_smtp_op_free(op); hl_offheap_drop(&copy_hold);
                 result = js_resolved_result(ctx, 0, "connect_failed"); goto cleanup; }
    actx->hold = copy_hold;   /* given back when the ctx goes */

    /* One promise, created up front and returned; resolved either by the cont (on
     * the async resume) or by us (on an immediate scheduling failure). We keep our
     * OWN references to resolve/reject and hand DUPLICATES to the cont, so exactly
     * one side resolves and both free their copies exactly once. */
    JSValue rf[2];
    JSValue promise = JS_NewPromiseCapability(ctx, rf);
    if (JS_IsException(promise)) {
        hl_smtp_op_free(op); hl_async_ctx_free(actx);
        result = JS_EXCEPTION;   /* binding failure -> reject */
        goto cleanup;
    }
    extern HlAsyncCont *hl_js_async_cont_create(HlJS *, JSValue, JSValue,
        HlAllocator *, JSValue (*)(JSContext *, void *));
    HlAsyncCont *cont = hl_js_async_cont_create(js, JS_DupValue(ctx, rf[0]),
                                                JS_DupValue(ctx, rf[1]),
                                                js->base.alloc, js_push_smtp_result);
    if (!cont) {
        JS_FreeValue(ctx, rf[0]); JS_FreeValue(ctx, rf[1]);
        JS_FreeValue(ctx, promise);
        hl_smtp_op_free(op); hl_async_ctx_free(actx);
        result = JS_HasException(ctx) ? JS_EXCEPTION : JS_ThrowInternalError(ctx, "smtp.send: out of memory");
        goto cleanup;
    }
    KlHttpConn *oconn = hl_js_cont_suspend_conn(cont);   /* NULL: detached */
    actx->cont     = cont;
    actx->detached = (oconn == NULL);

    HlSmtpAsyncReq areq = {
        .server     = js->base.smtp_async,
        .pool       = js->base.thread_pool,
        .net_ctx    = js->base.net_ctx,
        .actx       = actx,
        .req_handle = oconn,
        .detached   = (oconn == NULL),
        .inputs     = op,
    };
    HlSmtpAsyncOutcome aout;
    hl_smtp_async_submit(&areq, &aout);

    if (aout.disposition == HL_SMTP_ASYNC_SUSPENDED) {
        JS_FreeValue(ctx, rf[0]); JS_FreeValue(ctx, rf[1]);  /* cont resolves later */
        result = promise;
        goto cleanup;
    }

    /* RESOLVED: the immediate scheduling failure was audited once in the
     * orchestration, which also tore down the unparked cont (freeing its dup of
     * rf); its destroy() took it off js->last_async_cont, so dispatch never
     * attaches the handler promise to freed memory (the handler's `await` on
     * our resolved promise completes via the microtask pump, no cont needed). */

    /* The admission cap is not a connect failure: nothing was sent and a later
     * call may be admitted, so it throws the "busy" refusal (audit 36), as the
     * off-heap copy cap above does. */
    if (aout.schedule && strcmp(aout.schedule, "cap_reached") == 0) {
        JS_FreeValue(ctx, rf[0]); JS_FreeValue(ctx, rf[1]);
        JS_FreeValue(ctx, promise);
        result = hl_js_refuse(ctx, HL_REFUSAL_BUSY, JS_ThrowRangeError(ctx,
                     "smtp.send: too many sends in flight (admission cap "
                     "reached)"));
        goto cleanup;
    }

    /* Resolve the promise ourselves via our own rf copies, then free them. */
    {
        JSValue rv = js_smtp_result_obj(ctx, 0,
            aout.result.token ? aout.result.token : "connect_failed");
        if (JS_IsException(rv)) {   /* audit 29: not resolved with it */
            JS_FreeValue(ctx, rf[0]); JS_FreeValue(ctx, rf[1]);
            JS_FreeValue(ctx, promise);
            result = JS_EXCEPTION;
        } else {
            JSValue rr = JS_Call(ctx, rf[0], JS_UNDEFINED, 1, (JSValueConst *)&rv);
            JS_FreeValue(ctx, rr); JS_FreeValue(ctx, rv);
            JS_FreeValue(ctx, rf[0]); JS_FreeValue(ctx, rf[1]);
            result = promise;
        }
    }

cleanup:
    if (host)         JS_FreeCString(ctx, host);
    if (username)     JS_FreeCString(ctx, username);
    if (password)     JS_FreeCString(ctx, password);
    if (from)         JS_FreeCString(ctx, from);
    if (to)           JS_FreeCString(ctx, to);
    if (subject)      JS_FreeCString(ctx, subject);
    if (body)         JS_FreeCString(ctx, body);
    if (content_type) JS_FreeCString(ctx, content_type);
    if (reply_to)     JS_FreeCString(ctx, reply_to);
    js_free_string_array(ctx, cc, cc_count);

    return result;
}

static int js_smtp_module_init(JSContext *ctx, JSModuleDef *m)
{
    if (hl_js_check_module_declared(ctx, "hull/smtp", "hull:smtp") != 0) return -1;

    JSValue smtp = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, smtp, "send",
                      JS_NewCFunction(ctx, js_smtp_send, "send", 1));
    hl_js_export_frozen(ctx, m, "smtp", smtp);
    return 0;
}

int hl_js_init_smtp_module(JSContext *ctx, HlJS *js)
{
    (void)js;
    JSModuleDef *m = JS_NewCModule(ctx, "hull:smtp", js_smtp_module_init);
    if (!m)
        return -1;
    JS_AddModuleExport(ctx, m, "smtp");
    return 0;
}
