/*
 * mod_worker.c - hull:worker module (thread pool dispatch)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "refusal.h"
#include "mod_buffer.h"
#include "internal.h"
#include "db_wait.h"   /* hl_js_db_refuse_wait */
#include "hull/worker_db.h"
#include "hull/module_resolver.h"
#include "hull/shared/async.h"
#include "hull/net_backend.h"
#include "hull/utils/alloc.h"
#include "hull/shared/work_charge.h"   /* hl_work_bytes_units */

#include <keel/http_server.h>

/* Deep-copy a JS object (own string properties only, flat) to HlKV array.
 * @p bytes gets what the copies hold; past @p limit (0 = none) the copy
 * stops and fails with -2 - an ASCII string converts without a copy, so
 * every key naming one big string made a copy of it (audit 22).
 * Returns -1 with an exception pending when a getter throws or a
 * conversion fails: a throwing getter was stored as nil and the dispatch
 * went ahead with the exception pending, a key that would not convert was
 * skipped, and a string that would not convert was a TEXT value with no
 * bytes (audit 24). */
static int js_object_to_kv(JSContext *ctx, JSValueConst obj,
                            HlKV **out_kvs, int *out_count,
                            size_t limit, size_t *bytes)
{
    *out_kvs = NULL;
    *out_count = 0;
    *bytes = 0;

    if (JS_IsNull(obj) || JS_IsUndefined(obj))
        return 0;

    JSPropertyEnum *tab = NULL;
    uint32_t tab_len = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &tab_len, obj,
                                JS_GPN_STRING_MASK |
                                JS_GPN_ENUM_ONLY) < 0)
        return -1;

    if (tab_len == 0) {
        js_free(ctx, tab);
        return 0;
    }

    HlKV *kvs = calloc(tab_len, sizeof(HlKV));
    if (!kvs) {
        for (uint32_t i = 0; i < tab_len; i++)
            JS_FreeAtom(ctx, tab[i].atom);
        js_free(ctx, tab);
        JS_ThrowOutOfMemory(ctx);
        return -1;
    }

    int count = 0;
    int rc = 0;
    size_t total = 0;
    for (uint32_t i = 0; i < tab_len; i++) {
        const char *key = JS_AtomToCString(ctx, tab[i].atom);
        if (!key) { rc = -1; break; }
        size_t klen = strlen(key) + 1;
        if (total > SIZE_MAX - klen || (limit && total + klen > limit)) {
            JS_FreeCString(ctx, key);
            rc = -2;
            break;
        }
        total += klen;

        /* Each copy is charged before it is made (audit 27: the whole
         * ctx was copied, then charged). */
        if (hl_js_budget_charge(ctx, hl_work_bytes_units(klen)) < 0) {
            JS_FreeCString(ctx, key);
            rc = -1;
            break;
        }
        kvs[count].key = strdup(key);
        JS_FreeCString(ctx, key);
        if (!kvs[count].key) {
            JS_ThrowOutOfMemory(ctx);
            rc = -1;
            break;
        }
        /* The key is owned from here: count it, so a failure below
         * releases it with the rest. */
        HlValue *v = &kvs[count].value;
        v->type = HL_TYPE_NIL;
        count++;

        JSValue val = JS_GetProperty(ctx, obj, tab[i].atom);
        if (JS_IsException(val)) { rc = -1; break; }

        if (JS_IsBool(val)) {
            v->type = HL_TYPE_BOOL;
            v->b = JS_ToBool(ctx, val);
        } else if (JS_IsNumber(val)) {
            double d;
            JS_ToFloat64(ctx, &d, val);
            if (d >= -9007199254740992.0 && d <= 9007199254740992.0 &&  /* range first: casting NaN / out-of-range is UB */
                d == (double)(int64_t)d) {
                v->type = HL_TYPE_INT;
                v->i = (int64_t)d;
            } else {
                v->type = HL_TYPE_DOUBLE;
                v->d = d;
            }
        } else if (JS_IsString(val)) {
            size_t slen;
            const char *sv = JS_ToCStringLen(ctx, &slen, val);
            if (!sv) { JS_FreeValue(ctx, val); rc = -1; break; }
            if (slen >= SIZE_MAX - total ||
                (limit && total + slen + 1 > limit)) {
                JS_FreeCString(ctx, sv);
                JS_FreeValue(ctx, val);
                rc = -2;
                break;
            }
            total += slen + 1;
            if (hl_js_budget_charge(ctx, hl_work_bytes_units(slen + 1)) < 0) {
                JS_FreeCString(ctx, sv);
                JS_FreeValue(ctx, val);
                rc = -1;
                break;
            }
            char *buf = malloc(slen + 1);
            if (!buf) {
                JS_FreeCString(ctx, sv);
                JS_FreeValue(ctx, val);
                JS_ThrowOutOfMemory(ctx);
                rc = -1;
                break;
            }
            memcpy(buf, sv, slen);
            buf[slen] = '\0';
            v->type = HL_TYPE_TEXT;
            v->s = buf;
            v->len = slen;
            JS_FreeCString(ctx, sv);
        }
        JS_FreeValue(ctx, val);
    }
    for (uint32_t j = 0; j < tab_len; j++)
        JS_FreeAtom(ctx, tab[j].atom);
    js_free(ctx, tab);
    if (rc != 0) {
        hl_kv_free(kvs, count);
        return rc;
    }

    *out_kvs = kvs;
    *out_count = count;
    *bytes = total;
    return 0;
}

/* push_result callback: convert HlJsWorkerDispatchOp result to JSValue.
 * Every value made and every property defined is checked: an unchecked
 * JS_NewObject / JS_NewString(Len) or define left a field holding
 * JS_EXCEPTION, resolving the dispatch with a broken object (audit 27).
 * JS_EXCEPTION rejects the dispatch with the pending error. */
static JSValue js_push_worker_dispatch_result(JSContext *ctx, void *driver)
{
    HlJsWorkerDispatchOp *op = (HlJsWorkerDispatchOp *)driver;

    if (op->error) {
        JSValue obj = JS_NewObject(ctx);
        if (JS_IsException(obj))
            return JS_EXCEPTION;
        JSValue msg = JS_NewString(ctx, op->error_msg);
        if (JS_IsException(msg) ||
            JS_DefinePropertyValueStr(ctx, obj, "error", msg,
                                      JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
        return obj;
    }

    switch (op->result_kind) {
    case 0: /* nil */
        return JS_NULL;
    case 1: /* bool */
        return JS_NewBool(ctx, op->result_bool);
    case 2: /* int */
        return JS_NewInt64(ctx, op->result_int);
    case 3: /* double */
        return JS_NewFloat64(ctx, op->result_double);
    case 4: /* string */
        return JS_NewStringLen(ctx, op->result_str, op->result_str_len);
    case 5: { /* table/object */
        JSValue obj = JS_NewObject(ctx);
        if (JS_IsException(obj))
            return JS_EXCEPTION;
        for (int i = 0; i < op->result_count; i++) {
            JSValue val;
            switch (op->result_kvs[i].value.type) {
            case HL_TYPE_INT:
                val = JS_NewInt64(ctx, op->result_kvs[i].value.i);
                break;
            case HL_TYPE_DOUBLE:
                val = JS_NewFloat64(ctx, op->result_kvs[i].value.d);
                break;
            case HL_TYPE_TEXT:
                val = JS_NewStringLen(ctx, op->result_kvs[i].value.s,
                                     op->result_kvs[i].value.len);
                break;
            case HL_TYPE_BOOL:
                val = JS_NewBool(ctx, op->result_kvs[i].value.b);
                break;
            default:
                val = JS_NULL;
                break;
            }
            /* The define consumes val, failed or not. */
            if (JS_IsException(val) ||
                JS_DefinePropertyValueStr(ctx, obj, op->result_kvs[i].key,
                                          val, JS_PROP_C_W_E) < 0) {
                JS_FreeValue(ctx, obj);
                return JS_EXCEPTION;
            }
        }
        return obj;
    }
    default:
        return JS_NULL;
    }
}

/* worker.dispatch(fn, ctx) - serialize fn + ctx, submit to thread pool */
static JSValue js_worker_dispatch(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    (void)this_val;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.thread_pool)
        return JS_ThrowInternalError(ctx,
            "worker.dispatch not available (no thread pool)");
    if (!js->base.async_ctx)
        return JS_ThrowInternalError(ctx,
            "worker.dispatch requires an active event loop");
    if (hl_js_async_gate(ctx, js, "worker.dispatch") != 0)
        return JS_EXCEPTION;
    if (hl_js_db_refuse_wait(ctx, "worker.dispatch()")) return JS_EXCEPTION;

    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(ctx,
            "worker.dispatch requires (fn, ctx?)");

    /* The source text, from the ORIGINAL Function.prototype.toString kept
     * at init - never the function's own (overridable) toString, which let
     * an app pass any string to be compiled in the worker. */
    if (!js->fn_to_string)
        return JS_ThrowInternalError(ctx,
            "worker.dispatch: cannot serialize function");
    JSValue fn_str = JS_Call(ctx, *(JSValue *)js->fn_to_string, argv[0],
                             0, NULL);
    if (JS_IsException(fn_str))
        return JS_ThrowInternalError(ctx,
            "worker.dispatch: cannot serialize function");
    size_t src_len = 0;
    const char *src_cstr = JS_ToCStringLen(ctx, &src_len, fn_str);
    JS_FreeValue(ctx, fn_str);
    if (!src_cstr)
        return JS_ThrowInternalError(ctx,
            "worker.dispatch: cannot serialize function");

    /* Deep-copy ctx object */
    HlKV *ctx_kvs = NULL;
    int ctx_count = 0;
    size_t ctx_bytes = 0;
    if (argc >= 2 && !JS_IsNull(argv[1]) && !JS_IsUndefined(argv[1])) {
        int krc = js_object_to_kv(ctx, argv[1], &ctx_kvs, &ctx_count,
                                  js->max_heap_bytes, &ctx_bytes);
        if (krc != 0) {
            JS_FreeCString(ctx, src_cstr);
            if (krc == -2)
                return JS_ThrowRangeError(ctx, "worker.dispatch: ctx is "
                    "larger than the VM's heap limit");
            return JS_EXCEPTION;   /* the getter's / conversion's own error */
        }
    }

    /* The source and ctx copies live outside the heap until the op is
     * freed: held on the VM's off-heap total under its heap limit, and
     * charged (audit 22). */
    HlOffheapHold copy_hold = {0};
    size_t copy_bytes = ctx_bytes > SIZE_MAX - src_len - 1
                      ? SIZE_MAX : ctx_bytes + src_len + 1;
    if (hl_offheap_take(&copy_hold, &js->wasm_buf_bytes, js->max_heap_bytes,
                        copy_bytes) != 0) {
        JS_FreeCString(ctx, src_cstr);
        hl_kv_free(ctx_kvs, ctx_count);
        return hl_js_refuse(ctx, HL_REFUSAL_BUSY, JS_ThrowRangeError(ctx, "worker.dispatch: %zu bytes of fn and "
            "ctx would take the VM's off-heap copies past its heap limit",
            copy_bytes));
    }
    /* The ctx copies were charged as they were made; this is the
     * source's. */
    if (hl_js_budget_charge(ctx, hl_work_bytes_units(src_len + 1)) < 0) {
        hl_offheap_drop(&copy_hold);
        JS_FreeCString(ctx, src_cstr);
        hl_kv_free(ctx_kvs, ctx_count);
        return JS_EXCEPTION;
    }

    /* Allocate dispatch op */
    HlJsWorkerDispatchOp *op = calloc(1, sizeof(HlJsWorkerDispatchOp));
    if (!op) {
        hl_offheap_drop(&copy_hold);
        JS_FreeCString(ctx, src_cstr);
        hl_kv_free(ctx_kvs, ctx_count);
        return JS_ThrowInternalError(ctx, "worker.dispatch: out of memory");
    }
    op->copy_hold = copy_hold;

    op->server = js->server;
    op->alloc = js->base.alloc;
    op->max_heap_bytes = js->max_heap_bytes;
    hl_offheap_shared_init(&op->result_hold, &js->async_result_bytes,
                           js->max_heap_bytes);
    op->max_stack_bytes = js->max_stack_bytes;
    op->max_instructions = js->max_instructions;
    op->input_limits = js->base.input_limits.json_max_depth
        ? js->base.input_limits : hl_input_limits_default();
    op->with_db = js->base.module_set &&
                  hl_module_set_contains_short(js->base.module_set, "db");
    /* Copy source text (JS_ToCStringLen returns js_malloc'd memory) */
    op->fn_source = malloc(src_len + 1);
    if (!op->fn_source) {
        JS_FreeCString(ctx, src_cstr);
        hl_kv_free(ctx_kvs, ctx_count);
        hl_offheap_drop(&op->copy_hold);
        free(op);
        return JS_ThrowInternalError(ctx, "worker.dispatch: out of memory");
    }
    memcpy(op->fn_source, src_cstr, src_len);
    op->fn_source[src_len] = '\0';
    op->fn_source_len = src_len;
    JS_FreeCString(ctx, src_cstr);

    op->ctx_kvs = ctx_kvs;
    op->ctx_count = ctx_count;

    /* Create async ctx */
    HlAsyncCtx *actx = hl_async_ctx_create(js->server, js->base.net_ctx, js->base.alloc);
    if (!actx) {
        hl_js_worker_dispatch_op_free(op);
        free(op);
        return JS_ThrowInternalError(ctx, "worker.dispatch: out of memory");
    }

    /* Create Promise */
    JSValue resolving_funcs[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    if (JS_IsException(promise)) {
        hl_js_worker_dispatch_op_free(op);
        free(op);
        hl_async_ctx_free(actx);
        return JS_EXCEPTION;
    }

    /* Create JS continuation */
    extern HlAsyncCont *hl_js_async_cont_create(HlJS *js,
        JSValue resolve, JSValue reject, HlAllocator *alloc,
        JSValue (*push_result)(JSContext *, void *));
    HlAsyncCont *cont = hl_js_async_cont_create(js,
                                                  resolving_funcs[0],
                                                  resolving_funcs[1],
                                                  js->base.alloc,
                                                  js_push_worker_dispatch_result);
    if (!cont) {
        JS_FreeValue(ctx, resolving_funcs[0]);
        JS_FreeValue(ctx, resolving_funcs[1]);
        JS_FreeValue(ctx, promise);
        hl_js_worker_dispatch_op_free(op);
        free(op);
        hl_async_ctx_free(actx);
        return JS_HasException(ctx) ? JS_EXCEPTION : JS_ThrowInternalError(ctx, "worker.dispatch: out of memory");
    }
    actx->cont = cont;
    actx->driver = op;
    actx->free_driver = hl_js_worker_dispatch_op_free_all;
    actx->op.on_cancel = hl_js_worker_dispatch_cancel;
    actx->detached = (hl_js_cont_suspend_conn(cont) == NULL);

    op->async_ctx = actx;
    op->cancelled = 0;

    /* Submit to thread pool */
    if (hl_js_worker_dispatch_submit(js->base.thread_pool, op) != 0) {
        actx->cont->destroy(actx->cont);
        hl_js_worker_dispatch_op_free(op);
        free(op);
        hl_async_ctx_free(actx);
        JS_FreeValue(ctx, promise);
        return hl_js_refuse(ctx, HL_REFUSAL_BUSY, JS_ThrowInternalError(ctx,
            "worker.dispatch: thread pool full"));
    }

    /* Suspend the FD (attached only). */
    if (!actx->detached &&
        hl_js_op_suspend(js, (HlSuspendOp *)&actx->op) < 0) {
        op->cancelled = 1;
        /* Never armed: destroy frees resolve / reject. cancel() would also
         * end the still-running handler's request life. */
        actx->cont->destroy(actx->cont);
        actx->cont = NULL;
        JS_FreeValue(ctx, promise);
        return JS_ThrowInternalError(ctx,
            "worker.dispatch: failed to suspend connection");
    }

    return promise;
}

static int js_worker_module_init(JSContext *ctx, JSModuleDef *m)
{
    if (hl_js_check_module_declared(ctx, "hull/worker", "hull:worker") != 0)
        return -1;

    JSValue worker = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, worker, "dispatch",
                      JS_NewCFunction(ctx, js_worker_dispatch, "dispatch", 2));
    hl_js_export_frozen(ctx, m, "worker", worker);
    return 0;
}

int hl_js_init_worker_module(JSContext *ctx, HlJS *js)
{
    (void)js;
    JSModuleDef *m = JS_NewCModule(ctx, "hull:worker", js_worker_module_init);
    if (!m)
        return -1;
    JS_AddModuleExport(ctx, m, "worker");
    return 0;
}
