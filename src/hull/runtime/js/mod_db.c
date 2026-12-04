/*
 * mod_db.c - hull:db module (query, exec, batch, async, udf)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HL_ENABLE_DB

#include "refusal.h"
#include "mod_buffer.h"
#include "internal.h"            /* async gate, instruction budget */
#include "hull/shared/work_charge.h"   /* hl_work_bytes_units */
#include "mod_db.h"               /* js_call_handle / new_bound_subobject seam */
#include "log.h"
#include "hull/utils/secure_zero.h"
#include "db_wait.h"   /* hl_js_db_refuse_wait */
#include "hull/manifest.h"
#include "hull/cap/db.h"
#include "hull/cap/db_backend.h"
#include "hull/cap/db_registry.h"
#include "hull/cap/db_dynamic.h"
#include "hull/cap/fs_resolve.h"   /* the db.open charge scope (audit 39) */
#include "hull/worker_db.h"
#include "hull/shared/async.h"
#include "hull/net_backend.h"
#include "hull/utils/alloc.h"

#include <keel/http_server.h>

/* Callback context for building JS result array from hl_cap_db_query */
typedef struct {
    JSContext *ctx;
    JSValue    array;
    int32_t    row_count;
    int        failed;   /* a value could not be made: the row loop stopped */
} JsQueryCtx;

/* A value or a define that failed (out of memory, the budget's interrupt)
 * stops the row loop with the exception pending: it was stored as a column
 * value (JS_EXCEPTION) and the query returned the partial result (audit
 * 25). The binding sees `failed` and returns JS_EXCEPTION. */
static int js_query_row_cb(void *opaque, HlColumn *cols, int ncols)
{
    JsQueryCtx *qc = (JsQueryCtx *)opaque;

    JSValue row = JS_NewObject(qc->ctx);
    if (JS_IsException(row)) { qc->failed = 1; return 1; }
    for (int i = 0; i < ncols; i++) {
        JSValue val;
        switch (cols[i].value.type) {
        case HL_TYPE_INT:
            val = JS_NewInt64(qc->ctx, cols[i].value.i);
            break;
        case HL_TYPE_DOUBLE:
            val = JS_NewFloat64(qc->ctx, cols[i].value.d);
            break;
        case HL_TYPE_TEXT:
            val = JS_NewStringLen(qc->ctx, cols[i].value.s,
                                  cols[i].value.len);
            break;
        case HL_TYPE_BLOB:
            val = JS_NewArrayBufferCopy(qc->ctx,
                                         (const uint8_t *)cols[i].value.s,
                                         cols[i].value.len);
            break;
        case HL_TYPE_BOOL:
            val = JS_NewBool(qc->ctx, cols[i].value.b);
            break;
        case HL_TYPE_NIL:
        default:
            val = JS_NULL;
            break;
        }
        /* Defined, never set: a set runs any Object.prototype setter -
         * app code, inside the statement's row loop, where it could close
         * the connection or evict the statement being stepped. */
        if (JS_IsException(val) ||
            JS_DefinePropertyValueStr(qc->ctx, row,
                                      cols[i].name ? cols[i].name : "?", val,
                                      JS_PROP_C_W_E) < 0) {
            JS_FreeValue(qc->ctx, row);
            qc->failed = 1;
            return 1;
        }
    }

    if (JS_DefinePropertyValueUint32(qc->ctx, qc->array,
                                     (uint32_t)qc->row_count,
                                     row, JS_PROP_C_W_E) < 0) {
        qc->failed = 1;
        return 1;
    }
    qc->row_count++;
    return 0;
}

/* The exception a failed row / column callback left: the budget's interrupt
 * when the run is over its limit, else the pending one (out of memory). */
static JSValue js_db_cb_failed(JSContext *ctx, HlJS *js)
{
    if (js->budget_tripped)
        return hl_js_budget_throw(ctx);
    if (!JS_HasException(ctx))
        return JS_ThrowOutOfMemory(ctx);
    return JS_EXCEPTION;
}

static void js_free_hl_values(JSContext *ctx, HlValue *params, int count);

/* Marshal JS values to HlValue array for parameter binding. Returns 0, or
 * -1 with an exception pending: the app's own (a throwing length trap or
 * element getter, the budget's interrupt from a string conversion - audit
 * 23), else a TypeError / RangeError naming the problem - every failure
 * used to become "params must be an array" (audit 24). */
static int js_to_hl_values(JSContext *ctx, JSValueConst arr,
                              HlValue **out_params, int *out_count)
{
    *out_params = NULL;
    *out_count = 0;

    if (JS_IsUndefined(arr) || JS_IsNull(arr))
        return 0;

    if (JS_IsArray(ctx, arr) != 1) {
        if (!JS_HasException(ctx))   /* a revoked Proxy throws its own */
            JS_ThrowTypeError(ctx, "params must be an array");
        return -1;
    }

    /* The length as an int64: read as int32, a length in [2^31, 2^32)
     * wrapped negative and bound no params, and a Proxy reporting 2^32 + 1
     * bound one - the limit below never fired (audit 24). A throwing length
     * trap is refused with its own error (audit 23). */
    JSValue len_val = JS_GetPropertyStr(ctx, arr, "length");
    if (JS_IsException(len_val))
        return -1;
    int64_t len = 0;
    int lrc = JS_ToInt64(ctx, &len, len_val);
    JS_FreeValue(ctx, len_val);
    if (lrc != 0)
        return -1;

    if (len <= 0)
        return 0;

    /* SQLite's variable limit: a sparse [] with length 1e9 drove a billion
     * uninterruptible element reads. */
    if (len > 32766) {
        JS_ThrowRangeError(ctx, "params: too many (at most 32766)");
        return -1;
    }

    HlValue *params = js_mallocz(ctx, (size_t)len * sizeof(HlValue));
    if (!params)
        return -1;   /* js_mallocz threw */

    for (int32_t i = 0; i < (int32_t)len; i++) {
        JSValue v = JS_GetPropertyUint32(ctx, arr, (uint32_t)i);
        if (JS_IsException(v)) {
            /* A throwing element getter: bound as NULL, it ran the statement
             * with a value the app never supplied. */
            js_free_hl_values(ctx, params, i);
            return -1;
        }
        int tag = JS_VALUE_GET_NORM_TAG(v);

        switch (tag) {
        case JS_TAG_INT:
            params[i].type = HL_TYPE_INT;
            params[i].i = JS_VALUE_GET_INT(v);
            break;
        case JS_TAG_FLOAT64: {
            double d;
            JS_ToFloat64(ctx, &d, v);
            params[i].type = HL_TYPE_DOUBLE;
            params[i].d = d;
            break;
        }
        case JS_TAG_STRING:
        case JS_TAG_STRING_ROPE: { /* a concatenation result (QuickJS 2025+) */
            size_t slen;
            const char *s = JS_ToCStringLen(ctx, &slen, v);
            if (!s) {
                /* Out of memory: bound as NULL, the statement ran with a
                 * value the app never supplied and reported success
                 * (audit 22). */
                JS_FreeValue(ctx, v);
                js_free_hl_values(ctx, params, i);
                return -1;
            }
            params[i].type = HL_TYPE_TEXT;
            params[i].s = s; /* kept alive until JS_FreeCString */
            params[i].len = slen;
            break;
        }
        case JS_TAG_BOOL:
            params[i].type = HL_TYPE_BOOL;
            params[i].b = JS_VALUE_GET_BOOL(v);
            break;
        case JS_TAG_NULL:
        case JS_TAG_UNDEFINED:
            params[i].type = HL_TYPE_NIL;
            break;
        default: {
            const uint8_t *view = NULL;
            if (hl_js_db_param_other(ctx, v, &params[i], &view) != 0) {
                JS_FreeValue(ctx, v);
                js_free_hl_values(ctx, params, i);
                return -1;
            }
            if (params[i].type == HL_TYPE_BLOB) {
                char *copy = js_malloc(ctx, params[i].len ? params[i].len : 1);
                if (!copy) {
                    params[i].type = HL_TYPE_NIL;
                    JS_FreeValue(ctx, v);
                    js_free_hl_values(ctx, params, i);
                    return -1;
                }
                if (params[i].len) memcpy(copy, view, params[i].len);
                params[i].s = copy;
            }
            break;
        }
        }
        JS_FreeValue(ctx, v);
    }

    *out_params = params;
    *out_count = (int)len;
    return 0;
}

static void js_free_hl_values(JSContext *ctx, HlValue *params, int count)
{
    if (!params)
        return;
    /* Free any strings we borrowed via JS_ToCStringLen, and the blob
     * copies */
    for (int i = 0; i < count; i++) {
        if (params[i].type == HL_TYPE_TEXT && params[i].s)
            JS_FreeCString(ctx, params[i].s);
        else if (params[i].type == HL_TYPE_BLOB && params[i].s)
            js_free(ctx, (void *)(uintptr_t)params[i].s);
    }
    js_free(ctx, params);
}

/* Marshal a JS array of strings into a `const char **` for the vtable
 * helpers (insert_if_absent / upsert).  Returns 0 on success.  Caller must
 * free each string via JS_FreeCString and the array via js_free. */
static int js_to_string_array(JSContext *ctx, JSValueConst arr,
                               const char ***out_strs, int *out_count)
{
    *out_strs = NULL;
    *out_count = 0;

    if (!JS_IsArray(ctx, arr))
        return -1;

    int32_t len = 0;
    if (hl_js_get_length32(ctx, arr, &len) < 0)   /* audit 23 */
        return -1;

    if (len <= 0)
        return -1;

    /* SQLite's variable limit, as for params: a sparse [] with a huge
     * length drove that many uninterruptible element reads (audit 24). */
    if (len > 32766) {
        JS_ThrowRangeError(ctx, "too many columns (at most 32766)");
        return -1;
    }

    const char **strs = js_mallocz(ctx, (size_t)len * sizeof(char *));
    if (!strs)
        return -1;

    for (int32_t i = 0; i < len; i++) {
        JSValue v = JS_GetPropertyUint32(ctx, arr, (uint32_t)i);
        const char *s = JS_ToCString(ctx, v);
        JS_FreeValue(ctx, v);
        if (!s) {
            for (int32_t j = 0; j < i; j++)
                JS_FreeCString(ctx, strs[j]);
            js_free(ctx, strs);
            return -1;
        }
        strs[i] = s;
    }

    *out_strs = strs;
    *out_count = len;
    return 0;
}

static void js_free_string_array(JSContext *ctx, const char **strs, int count)
{
    if (!strs)
        return;
    for (int i = 0; i < count; i++) {
        if (strs[i])
            JS_FreeCString(ctx, strs[i]);
    }
    js_free(ctx, strs);
}

/* Check if the immediate JS caller is a stdlib module (module name starts
 * with "hull:").  User modules start with "./" - so a simple prefix check
 * is sufficient.  Returns 1 for stdlib, 0 for user code.
 *
 * n_stack_levels=1 skips the C function stack frame (level 0) to reach
 * the JS caller's frame.
 *
 * A stdlib frame is not enough on its own: a stdlib helper that calls a
 * function the APP handed it (hull.map(list, fn), a loader, a callback) would
 * lend its identity to whatever that function is, and passing `conn.exec`
 * itself ran app SQL with stdlib privilege. So `this` must also be a real
 * connection object, the way the stdlib calls it (`conn.exec(sql)`): a function
 * invoked as a callback gets `this` undefined, or the object it was stored on.
 * A bound function would keep its bound `this` - QuickJS gives it a frame of
 * its own for that reason (HULL PATCH 0002), which is not a stdlib frame. */
static JSClassID hull_db_conn_class_id;  /* connection objects (below) */
static JSClassID hull_db_owned_conn_class_id;

static int js_is_stdlib_caller(JSContext *ctx, JSValueConst this_val)
{
    if (!JS_GetOpaque(this_val, hull_db_conn_class_id) &&
        !JS_GetOpaque(this_val, hull_db_owned_conn_class_id))
        return 0;
    JSAtom name = JS_GetScriptOrModuleName(ctx, 1);
    if (name == JS_ATOM_NULL)
        return 0;
    const char *str = JS_AtomToCString(ctx, name);
    JS_FreeAtom(ctx, name);
    if (!str)
        return 0;
    int is_stdlib = 0;
    if (hl_js_name_is_stdlib(str))   /* not a path (audit 42) */
        /* hull:search: see HL_DB_NS_STDLIB_SCOPED (audit 40) */
        is_stdlib = strcmp(str, "hull:search") == 0 ? HL_DB_NS_STDLIB_SCOPED
                                                    : HL_DB_NS_TRUSTED;
    JS_FreeCString(ctx, str);
    return is_stdlib;
}

/* ── Connection objects: db.connect(name) / db.default() ──────────── */

/* The connection handle is registry-owned, so the object's finalizer frees
 * nothing; the opaque is just a borrowed HlDbHandle*. Non-forgeable: only C
 * sets the opaque, so app JS cannot fabricate a connection over an arbitrary
 * pointer (a plain object's JS_GetOpaque against this class id is NULL). */
static void js_db_conn_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt; (void)val;   /* handle owned by the registry; nothing to free */
}
static const JSClassDef js_db_conn_class = {
    "HullDbConnection",
    .finalizer = js_db_conn_finalizer,
};

/* A caller-owned (db.open) connection. Its opaque is a malloc'd owner box that
 * this object owns; box->h is the connection, nulled by close(). The box itself
 * stays as the opaque so js_call_handle can tell "owned but closed" (box != NULL,
 * box->h == NULL, fail closed) apart from "not an owned object" (box == NULL,
 * fall through to the default). close() and the finalizer both release the
 * handle exactly once (NULL-guarded).
 *
 * The box is shared by the connection object AND its conn.async sub-object (both
 * are this class), so it is refcounted: each object holds one ref, the finalizer
 * decrements, and the last one out closes the handle + frees the box + dsn.
 * Refcounting (rather than the borrowed connection's no-op finalizer) is needed
 * because the box is malloc'd C state QuickJS does not GC-manage, and the
 * sub-object may outlive the parent. box->dsn is the validated DSN, for
 * conn.async to key the worker pool. Distinct class id from the borrowed
 * connection so this finalizer only ever runs on owned handles. */
/* UDF functions registered on the connection (conn.udf) live in `holder`, a
 * prototype-less object no app code can reach, keyed by an integer per
 * registration; the SQLite function context borrows them. They are part of
 * the GC graph rather than C roots: each object sharing the box holds one
 * reference to holder and marks it (js_db_owned_conn_mark), so a UDF that
 * captures its own connection forms an ordinary cycle the collector frees -
 * held from C, the connection would never be collected, and its slot of the
 * HL_DB_DYNAMIC_MAX cap would be gone until teardown. */
typedef struct {
    HlDbHandle *h;        /* owned; NULL after close (idempotent) */
    char       *dsn;      /* owned; validated DSN, for conn.async */
    int         refcount; /* live objects sharing this box (conn + subobjects) */
    JSValue     holder;   /* UDF functions; one reference per sharer */
    uint32_t    next_key; /* next holder key */
    int         finalizing; /* the last sharer's finalizer is closing h */
} HlJsOwnedConn;
static void js_db_owned_conn_finalizer(JSRuntime *rt, JSValue val)
{
    HlJsOwnedConn *box =
        (HlJsOwnedConn *)JS_GetOpaque(val, hull_db_owned_conn_class_id);
    if (!box) return;
    if (--box->refcount > 0) {         /* another sharer still alive */
        JS_FreeValueRT(rt, box->holder);   /* this object's reference */
        return;
    }
    /* Closing the connection runs the UDFs' destructors: they must not touch
     * holder while the collector is freeing it (js_db_udf_release). */
    box->finalizing = 1;
    if (box->h) hl_db_dynamic_close(box->h);
    JS_FreeValueRT(rt, box->holder);
    hl_secure_free_str(box->dsn);
    free(box);
}
/* One edge per sharer, matching the one reference each holds. */
static void js_db_owned_conn_mark(JSRuntime *rt, JSValueConst val,
                                  JS_MarkFunc *mark_func)
{
    HlJsOwnedConn *box =
        (HlJsOwnedConn *)JS_GetOpaque(val, hull_db_owned_conn_class_id);
    if (box) JS_MarkValue(rt, box->holder, mark_func);
}
static const JSClassDef js_db_owned_conn_class = {
    "HullDbOwnedConnection",
    .finalizer = js_db_owned_conn_finalizer,
    .gc_mark   = js_db_owned_conn_mark,
};

/* The default connection, resolved from the registry (there is no separate
 * default-handle field). NULL under --no-db. */
static HlDbHandle *default_db(HlJS *js)
{
    return js ? hl_db_registry_default(js->base.db_registry) : NULL;
}

/* Resolve the connection this call operates on: the bound handle when invoked
 * as a connection-object method (this is a HullDbConnection), else the default
 * connection. Internal-table access is gated by a caller check at each call
 * site, not by a separate handle. */
/* Non-static: shared with the composed SQLite UDF bridge (mod_db.h). */
HlDbHandle *js_call_handle(JSContext *ctx, JSValueConst this_val)
{
    HlDbHandle *bound = (HlDbHandle *)JS_GetOpaque(this_val, hull_db_conn_class_id);
    if (bound) return bound;
    /* A db.open() object carries an owner box; box->h is NULL once closed, so a
     * post-close method call fails closed rather than silently hitting the
     * default connection. A non-owned object has a NULL box and falls through. */
    HlJsOwnedConn *box =
        (HlJsOwnedConn *)JS_GetOpaque(this_val, hull_db_owned_conn_class_id);
    if (box) return box->h;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    return js ? default_db(js) : NULL;
}

/* Whether @p this_val is a caller-owned (db.open) connection object, open or
 * closed. A registry connection's udf methods refuse one as `this` (audit
 * 29): they must not register on another connection, and the call could
 * close it during its own conversions. */
bool js_call_is_owned(JSValueConst this_val)
{
    return JS_GetOpaque(this_val, hull_db_owned_conn_class_id) != NULL;
}

/* Whether @p v is a connection object or sub-object of either kind. */
bool js_db_is_conn(JSValueConst v)
{
    return JS_GetOpaque(v, hull_db_conn_class_id) != NULL ||
           JS_GetOpaque(v, hull_db_owned_conn_class_id) != NULL;
}

/* The owner box of a db.open() object (or sub-object), else NULL. Opaque to
 * the udf bridge: only js_db_udf_hold / _release look inside. */
void *js_db_owned_box(JSValueConst v)
{
    return JS_GetOpaque(v, hull_db_owned_conn_class_id);
}

/* Keep @p fn alive for as long as the connection's objects are (its
 * holder), under a fresh key in *key. 0, or -1 with an exception pending. */
int js_db_udf_hold(JSContext *ctx, void *owner, JSValueConst fn, uint32_t *key)
{
    HlJsOwnedConn *box = (HlJsOwnedConn *)owner;
    if (!box || !JS_IsObject(box->holder) || box->next_key == UINT32_MAX) {
        JS_ThrowInternalError(ctx, "db.udf.register: database not available");
        return -1;
    }
    uint32_t k = box->next_key++;
    if (JS_DefinePropertyValueUint32(ctx, box->holder, k,
                                     JS_DupValue(ctx, fn), JS_PROP_C_W_E) < 0)
        return -1;
    *key = k;
    return 0;
}

/* Drop a function js_db_udf_hold kept (the UDF's destructor: unregister,
 * a replacing register, close(), a replaced connection). Never while the
 * box's last finalizer runs - the collector is freeing holder then, and it
 * goes with the box anyway. Raises nothing. */
/* The deferred half of js_db_udf_release: argv = { holder, key }. */
static JSValue js_db_udf_release_job(JSContext *ctx, int argc, JSValueConst *argv)
{
    (void)argc;
    uint32_t key = 0;
    if (JS_ToUint32(ctx, &key, argv[1]) == 0) {
        JSAtom a = JS_NewAtomUInt32(ctx, key);
        if (a != JS_ATOM_NULL) {
            if (JS_DeleteProperty(ctx, argv[0], a, 0) < 0)
                JS_FreeValue(ctx, JS_GetException(ctx));
            JS_FreeAtom(ctx, a);
        } else {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    } else {
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    return JS_UNDEFINED;
}

void js_db_udf_release(JSContext *ctx, void *owner, uint32_t key)
{
    HlJsOwnedConn *box = (HlJsOwnedConn *)owner;
    if (!box || box->finalizing || !JS_IsObject(box->holder)) return;
    /* Dropped from a job, never here: this runs inside SQLite (the UDF's
     * destructor, from sqlite3_close_v2 or a re-registration), and the
     * function may hold a reference to its own connection - were it the
     * last, its finalizer would close the handle under the stuck-transaction
     * reopen that is closing the old connection (audit 45, defence in depth:
     * the connection's udf methods keep it in a cycle today). A job that
     * cannot be queued leaves the function to the holder's own end. */
    JSValue args[2] = { box->holder, JS_NewUint32(ctx, key) };
    if (JS_EnqueueJob(ctx, js_db_udf_release_job, 2, args) < 0)
        JS_FreeValue(ctx, JS_GetException(ctx));
}

HlDbHandle *hl_js_db_owned_handle(JSContext *ctx, JSValueConst conn)
{
    (void)ctx;
    HlJsOwnedConn *box =
        (HlJsOwnedConn *)JS_GetOpaque(conn, hull_db_owned_conn_class_id);
    return box ? box->h : NULL;
}

/* Resolve the DSN this call's connection opened from, symmetric with
 * js_call_handle: an owner box (db.open) carries its own validated DSN; a
 * borrowed handle (db.connect/default) is matched in the registry. Used only by
 * conn.async to tell the worker pool which database to open its per-thread
 * connection against. NULL = unknown → the worker falls back to its default. */
static const char *js_call_dsn(JSContext *ctx, JSValueConst this_val)
{
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js) return NULL;
    HlDbHandle *bound = (HlDbHandle *)JS_GetOpaque(this_val, hull_db_conn_class_id);
    if (bound) return hl_db_registry_dsn_for(js->base.db_registry, bound);
    HlJsOwnedConn *box =
        (HlJsOwnedConn *)JS_GetOpaque(this_val, hull_db_owned_conn_class_id);
    if (box) return box->dsn;
    return hl_db_registry_dsn_for(js->base.db_registry, default_db(js));
}

/* db.query implementation */
static JSValue js_db_query_impl(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js_call_handle(ctx, this_val))
        return JS_ThrowInternalError(ctx, "database not available");

    if (argc < 1)
        return JS_ThrowTypeError(ctx, "db.query requires (sql, params?)");

    size_t sql_len;
    const char *sql = JS_ToCStringLen(ctx, &sql_len, argv[0]);
    if (!sql)
        return JS_EXCEPTION;
    /* The text check and the statement cache's compare walk the whole
     * text: charged first, stdlib or not (audit 41). */
    if (hl_js_budget_charge(ctx, hl_work_sql_units(sql_len))) {
        JS_FreeCString(ctx, sql);
        return JS_EXCEPTION;
    }

    int is_stdlib = js_is_stdlib_caller(ctx, this_val);
    HlDbHandle *h;   /* resolved after the parameters: see below */

    if (!is_stdlib && hl_cap_db_check_namespace(sql) != 0) {
        JS_FreeCString(ctx, sql);
        return JS_ThrowInternalError(ctx,
            "access denied: _hull_* tables are reserved");
    }

    HlValue *params = NULL;
    int nparams = 0;
    if (argc >= 2) {
        if (js_to_hl_values(ctx, argv[1], &params, &nparams) != 0) {
            JS_FreeCString(ctx, sql);
            return JS_EXCEPTION;   /* the conversion's own error */
        }
    }

    /* Resolve again: converting the parameters can run app code (a Proxy's
     * getters), which can close() a db.open handle and free h. */
    h = js_call_handle(ctx, this_val);
    if (!h) {
        js_free_hl_values(ctx, params, nparams);
        JS_FreeCString(ctx, sql);
        return JS_ThrowInternalError(ctx, "database connection is closed");
    }

    JsQueryCtx qc = {
        .ctx = ctx,
        .array = JS_NewArray(ctx),
        .row_count = 0,
    };
    if (JS_IsException(qc.array)) {
        js_free_hl_values(ctx, params, nparams);
        JS_FreeCString(ctx, sql);
        return JS_EXCEPTION;
    }

    /* The SQLite authorizer's `_hull_*` check takes the same verdict as the
     * text check above (audit 39): a stored view / trigger reaching one is
     * refused for app SQL. Around the call only (prepare and step). */
    int ns_prev = hl_cap_db_ns_trust(is_stdlib);
    int rc = hl_db_query(h, sql, params, nparams,
                         js_query_row_cb, &qc, js->base.alloc);
    hl_cap_db_ns_restore(ns_prev);

    js_free_hl_values(ctx, params, nparams);
    JS_FreeCString(ctx, sql);

    if (qc.failed) {
        JS_FreeValue(ctx, qc.array);
        return js_db_cb_failed(ctx, js);
    }

    if (rc != 0) {
        JS_FreeValue(ctx, qc.array);
        /* A UDF hit the instruction limit: re-raise the interrupt, not a
         * catchable SQL error (try/catch around the query looped on). */
        if (js->budget_tripped)
            return hl_js_budget_throw(ctx);
        return JS_ThrowInternalError(ctx, "query failed: %s",
                                     hl_db_errmsg(h));
    }

    return qc.array;
}

/* db.exec implementation */
static JSValue js_db_exec_impl(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)this_val;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js_call_handle(ctx, this_val))
        return JS_ThrowInternalError(ctx, "database not available");

    if (argc < 1)
        return JS_ThrowTypeError(ctx, "db.exec requires (sql, params?)");

    size_t sql_len;
    const char *sql = JS_ToCStringLen(ctx, &sql_len, argv[0]);
    if (!sql)
        return JS_EXCEPTION;
    /* The text check and the statement cache's compare walk the whole
     * text: charged first, stdlib or not (audit 41). */
    if (hl_js_budget_charge(ctx, hl_work_sql_units(sql_len))) {
        JS_FreeCString(ctx, sql);
        return JS_EXCEPTION;
    }

    int is_stdlib = js_is_stdlib_caller(ctx, this_val);
    HlDbHandle *h;   /* resolved after the parameters: see below */

    if (!is_stdlib && hl_cap_db_check_namespace(sql) != 0) {
        JS_FreeCString(ctx, sql);
        return JS_ThrowInternalError(ctx,
            "access denied: _hull_* tables are reserved");
    }

    HlValue *params = NULL;
    int nparams = 0;
    if (argc >= 2) {
        if (js_to_hl_values(ctx, argv[1], &params, &nparams) != 0) {
            JS_FreeCString(ctx, sql);
            return JS_EXCEPTION;   /* the conversion's own error */
        }
    }

    /* Resolve again: converting the parameters can run app code (a Proxy's
     * getters), which can close() a db.open handle and free h. */
    h = js_call_handle(ctx, this_val);
    if (!h) {
        js_free_hl_values(ctx, params, nparams);
        JS_FreeCString(ctx, sql);
        return JS_ThrowInternalError(ctx, "database connection is closed");
    }

    int ns_prev = hl_cap_db_ns_trust(is_stdlib);   /* see query */
    int rc = hl_db_exec(h, sql, params, nparams);
    hl_cap_db_ns_restore(ns_prev);

    js_free_hl_values(ctx, params, nparams);
    JS_FreeCString(ctx, sql);

    if (rc < 0) {
        if (js->budget_tripped)   /* a UDF hit the limit: see query */
            return hl_js_budget_throw(ctx);
        return JS_ThrowInternalError(ctx, "exec failed: %s",
                                     hl_db_errmsg(h));
    }

    return JS_NewInt32(ctx, rc);
}

static JSValue js_db_query(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{ return js_db_query_impl(ctx, this_val, argc, argv); }

static JSValue js_db_exec(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{ return js_db_exec_impl(ctx, this_val, argc, argv); }

/* db.lastId() */
static JSValue js_db_last_id(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js_call_handle(ctx, this_val))
        return JS_ThrowInternalError(ctx, "database not available");

    return JS_NewInt64(ctx, hl_db_last_id(js_call_handle(ctx, this_val)));
}

/* conn.inTransaction() - whether this connection is inside a transaction (a
 * db.batch, or a raw BEGIN). False where the backend cannot tell. The
 * durable-workflow waits (hull:jobs ctx.sleep / ctx.waitSignal) refuse inside
 * one: they unwind by throwing, which rolled back their own record. */
static JSValue js_db_in_transaction(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js_call_handle(ctx, this_val))
        return JS_ThrowInternalError(ctx, "database not available");
    return JS_NewBool(ctx, hl_db_in_txn(js_call_handle(ctx, this_val)));
}

/* 1 when @p fn is an async (or async generator) function, 0 when not, -1 on
 * an exception (a Proxy's getPrototypeOf trap). QuickJS exports no class id,
 * so its prototype is compared with the intrinsic ones, taken from a fresh
 * async function made by host code (not from app-reachable globals). */
int hl_js_fn_is_async(JSContext *ctx, JSValueConst fn)
{
    static const char src[] = "[async function(){}, async function*(){}]";
    JSValue proto = JS_GetPrototype(ctx, fn);
    if (JS_IsException(proto)) return -1;
    JSValue probe = JS_Eval(ctx, src, sizeof src - 1, "<hull:batch>",
                            JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(probe)) { JS_FreeValue(ctx, proto); return -1; }
    int is = 0;
    for (uint32_t i = 0; i < 2 && !is; i++) {
        JSValue f = JS_GetPropertyUint32(ctx, probe, i);
        JSValue p = JS_GetPrototype(ctx, f);
        is = JS_IsObject(proto) && JS_IsObject(p) &&
             JS_VALUE_GET_PTR(p) == JS_VALUE_GET_PTR(proto);
        JS_FreeValue(ctx, p);
        JS_FreeValue(ctx, f);
    }
    JS_FreeValue(ctx, probe);
    JS_FreeValue(ctx, proto);
    return is;
}

int hl_js_is_thenable(JSContext *ctx, JSValueConst v)
{
    if (!JS_IsObject(v)) return 0;
    if ((int)JS_PromiseState(ctx, v) >= 0) return 1;
    JSValue then = JS_GetPropertyStr(ctx, v, "then");
    if (JS_IsException(then)) return -1;
    int is = JS_IsFunction(ctx, then);
    JS_FreeValue(ctx, then);
    return is;
}

/* db.batch(fn) - execute fn() inside a transaction (BEGIN IMMEDIATE..COMMIT) */
static JSValue js_db_batch(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js_call_handle(ctx, this_val))
        return JS_ThrowInternalError(ctx, "database not available");

    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(ctx, "db.batch requires a function argument");

    /* An async fn is refused before BEGIN (audit 6 L4): refused after it
     * returned its promise, the rollback was right but the fn kept running,
     * and its statements after the first await autocommitted. */
    int is_async = hl_js_fn_is_async(ctx, argv[0]);
    if (is_async < 0) return JS_EXCEPTION;
    if (is_async)
        return JS_ThrowTypeError(ctx,
            "db.batch: fn must be synchronous - an async function's "
            "statements after its first await would run outside the "
            "transaction");

    /* Resolved again: the async probe can run app code (a Proxy fn's
     * getPrototypeOf trap) that closes a db.open handle (audit 25). */
    HlDbHandle *h = js_call_handle(ctx, this_val);
    if (!h)
        return JS_ThrowInternalError(ctx, "database connection is closed");

    /* Nested inside another batch: a savepoint (see hl_db_batch_enter). */
    if (hl_db_batch_enter(h) != 0)
        return JS_ThrowInternalError(ctx, "BEGIN failed: %s",
                                     hl_db_errmsg(h));

    JSValue result = JS_Call(ctx, argv[0], JS_UNDEFINED, 0, NULL);

    /* An async fn (or one returning a promise / thenable) has not finished
     * when JS_Call returns: committing here committed only the statements
     * before its first await, ran the rest in autocommit, and turned its
     * errors into an unhandled rejection after the COMMIT. Roll back and say
     * so instead. Checked before the handle is re-resolved: reading `then`
     * can run a getter (app code). */
    int async_result = 0;
    if (!JS_IsException(result)) {
        async_result = hl_js_is_thenable(ctx, result);
        if (async_result < 0) {
            JS_FreeValue(ctx, result);
            result = JS_EXCEPTION;
        }
    }

    /* Resolve again: fn may have closed a db.open handle, freeing h. */
    h = js_call_handle(ctx, this_val);
    if (JS_IsException(result)) {
        if (h) (void)hl_db_batch_leave(h, 0);
        return result; /* propagate exception */
    }
    JS_FreeValue(ctx, result);
    if (async_result) {
        if (h) (void)hl_db_batch_leave(h, 0);
        return JS_ThrowTypeError(ctx,
            "db.batch: fn must be synchronous - it returned a Promise, so its "
            "statements after the first await would run outside the "
            "transaction (the batch was rolled back; an async function fn "
            "called still runs, and its statements after its first await "
            "commit one by one)");
    }
    if (!h)
        return JS_ThrowInternalError(ctx,
            "db.batch: the connection was closed inside the batch");

    if (hl_db_batch_leave(h, 1) != 0) {
        if (js->budget_tripped)   /* see query */
            return hl_js_budget_throw(ctx);
        return JS_ThrowInternalError(ctx, "COMMIT failed: %s",
                                     hl_db_errmsg(h));
    }

    return JS_UNDEFINED;
}

/* ── Dialect-aware helpers (insert_if_absent / upsert / table_columns) ── */

/* Shared body for db.insertIfAbsent / db.upsert - they differ only in
 * which vtable method they dispatch through. */
static JSValue js_db_dialect_write(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv, int is_upsert,
                                    const char *name)
{
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js_call_handle(ctx, this_val))
        return JS_ThrowInternalError(ctx, "database not available");

    if (argc < 4)
        return JS_ThrowTypeError(ctx,
            "%s requires (table, conflictCols, cols, values)", name);

    const char *table = JS_ToCString(ctx, argv[0]);
    if (!table)
        return JS_EXCEPTION;

    int is_stdlib = js_is_stdlib_caller(ctx, this_val);

    const char **conflict_cols = NULL;
    int n_conflict = 0;
    const char **cols = NULL;
    int n_cols = 0;
    HlValue *values = NULL;
    int n_values = 0;

    if (js_to_string_array(ctx, argv[1], &conflict_cols, &n_conflict) != 0) {
        JS_FreeCString(ctx, table);
        if (JS_HasException(ctx)) return JS_EXCEPTION;   /* an app getter's own (audit 24) */
        return JS_ThrowTypeError(ctx, "conflictCols must be a non-empty array");
    }
    if (js_to_string_array(ctx, argv[2], &cols, &n_cols) != 0) {
        js_free_string_array(ctx, conflict_cols, n_conflict);
        JS_FreeCString(ctx, table);
        if (JS_HasException(ctx)) return JS_EXCEPTION;   /* an app getter's own (audit 24) */
        return JS_ThrowTypeError(ctx, "cols must be a non-empty array");
    }
    int vrc = js_to_hl_values(ctx, argv[3], &values, &n_values);
    if (vrc != 0 || n_values != n_cols) {
        js_free_hl_values(ctx, values, n_values);
        js_free_string_array(ctx, cols, n_cols);
        js_free_string_array(ctx, conflict_cols, n_conflict);
        JS_FreeCString(ctx, table);
        if (vrc != 0)
            return JS_EXCEPTION;   /* the conversion's own error */
        return JS_ThrowTypeError(ctx, "values length must match cols length");
    }

    /* Every identifier lands in the statement these build, so an app caller
     * may not name a reserved table in any of them (case-insensitive, as the
     * query/exec check is). The handle is resolved last: the conversions above
     * run app code (getters), which can close a db.open handle. */
    /* The names are scanned here and land in the statement the backend
     * builds: charged first, stdlib or not (audit 41). */
    uint64_t id_bytes = strlen(table);
    for (int i = 0; i < n_conflict; i++) id_bytes += strlen(conflict_cols[i]);
    for (int i = 0; i < n_cols; i++) id_bytes += strlen(cols[i]);
    if (hl_js_budget_charge(ctx, hl_work_sql_units((size_t)id_bytes))) {
        js_free_hl_values(ctx, values, n_values);
        js_free_string_array(ctx, cols, n_cols);
        js_free_string_array(ctx, conflict_cols, n_conflict);
        JS_FreeCString(ctx, table);
        return JS_EXCEPTION;
    }
    int denied = 0;
    if (!is_stdlib) {
        denied = hl_cap_db_check_namespace(table) != 0;
        for (int i = 0; !denied && i < n_conflict; i++)
            denied = hl_cap_db_check_namespace(conflict_cols[i]) != 0;
        for (int i = 0; !denied && i < n_cols; i++)
            denied = hl_cap_db_check_namespace(cols[i]) != 0;
    }
    HlDbHandle *h = denied ? NULL : js_call_handle(ctx, this_val);
    if (denied || !h) {
        js_free_hl_values(ctx, values, n_values);
        js_free_string_array(ctx, cols, n_cols);
        js_free_string_array(ctx, conflict_cols, n_conflict);
        JS_FreeCString(ctx, table);
        return JS_ThrowInternalError(ctx, denied
            ? "access denied: _hull_* tables are reserved"
            : "database connection is closed");
    }

    int ns_prev = hl_cap_db_ns_trust(is_stdlib);   /* see query */
    int rc = is_upsert
        ? hl_db_upsert(h, table, conflict_cols, n_conflict,
                       cols, values, n_cols)
        : hl_db_insert_if_absent(h, table, conflict_cols, n_conflict,
                                  cols, values, n_cols);
    hl_cap_db_ns_restore(ns_prev);

    js_free_hl_values(ctx, values, n_values);
    js_free_string_array(ctx, cols, n_cols);
    js_free_string_array(ctx, conflict_cols, n_conflict);
    JS_FreeCString(ctx, table);

    if (rc < 0) {
        if (js->budget_tripped)   /* see query */
            return hl_js_budget_throw(ctx);
        return JS_ThrowInternalError(ctx, "%s failed: %s",
                                     name, hl_db_errmsg(h));
    }

    return JS_NewInt32(ctx, rc);
}

static JSValue js_db_insert_if_absent(JSContext *ctx, JSValueConst this_val,
                                       int argc, JSValueConst *argv)
{
    return js_db_dialect_write(ctx, this_val, argc, argv, 0, "db.insertIfAbsent");
}

static JSValue js_db_upsert(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    return js_db_dialect_write(ctx, this_val, argc, argv, 1, "db.upsert");
}

/* db.tableColumns(table) -> string[] */
typedef struct {
    JSContext *ctx;
    JSValue    array;
    uint32_t   n;
    int        failed;   /* see JsQueryCtx (audit 25) */
} JsColumnsCtx;

static void js_table_columns_cb(void *cb_ctx, const char *col_name)
{
    JsColumnsCtx *cc = (JsColumnsCtx *)cb_ctx;
    if (cc->failed) return;   /* the exception stays the first one */
    JSValue name = JS_NewString(cc->ctx, col_name);
    if (JS_IsException(name) ||
        JS_DefinePropertyValueUint32(cc->ctx, cc->array, cc->n, name,
                                     JS_PROP_C_W_E) < 0) {
        cc->failed = 1;
        return;
    }
    cc->n++;
}

static JSValue js_db_table_columns(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv)
{
    (void)this_val;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js_call_handle(ctx, this_val))
        return JS_ThrowInternalError(ctx, "database not available");

    if (argc < 1)
        return JS_ThrowTypeError(ctx, "db.tableColumns requires (table)");

    size_t table_len;
    const char *table = JS_ToCStringLen(ctx, &table_len, argv[0]);
    if (!table)
        return JS_EXCEPTION;
    if (hl_js_budget_charge(ctx, hl_work_sql_units(table_len))) {   /* audit 41 */
        JS_FreeCString(ctx, table);
        return JS_EXCEPTION;
    }

    int is_stdlib = js_is_stdlib_caller(ctx, this_val);

    if (!is_stdlib && hl_cap_db_check_namespace(table) != 0) {
        JS_FreeCString(ctx, table);
        return JS_ThrowInternalError(ctx,
            "access denied: _hull_* tables are reserved");
    }
    /* After the conversion: toString can close a db.open handle. */
    HlDbHandle *h = js_call_handle(ctx, this_val);
    if (!h) {
        JS_FreeCString(ctx, table);
        return JS_ThrowInternalError(ctx, "database connection is closed");
    }

    JsColumnsCtx cc = { .ctx = ctx, .array = JS_NewArray(ctx), .n = 0 };
    if (JS_IsException(cc.array)) {
        JS_FreeCString(ctx, table);
        return JS_EXCEPTION;
    }
    int rc = hl_db_table_columns(h, table, js_table_columns_cb, &cc);
    JS_FreeCString(ctx, table);
    if (cc.failed) {
        JS_FreeValue(ctx, cc.array);
        return js_db_cb_failed(ctx, js);
    }

    if (rc != 0) {
        JS_FreeValue(ctx, cc.array);
        if (js->budget_tripped)   /* see query */
            return hl_js_budget_throw(ctx);
        return JS_ThrowInternalError(ctx, "db.tableColumns failed: %s",
                                     hl_db_errmsg(h));
    }
    return cc.array;
}

/* db.quoteIdentifier(name) -> dialect-quoted identifier string. Wraps a table /
 * column name in the backend's identifier-quote char (doubling any internal
 * occurrence) so a reserved word or special char is safe when interpolated into
 * SQL. Mirrors the Lua conn.quote_identifier. */
static JSValue js_db_quote_identifier(JSContext *ctx, JSValueConst this_val,
                                      int argc, JSValueConst *argv)
{
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "db.quoteIdentifier requires (name)");
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    char buf[512];
    int n = hl_db_quote_ident(js_call_handle(ctx, this_val), name,
                              buf, sizeof buf);
    JS_FreeCString(ctx, name);
    if (n < 0)
        return JS_ThrowInternalError(ctx, "db.quoteIdentifier: name too long");
    return JS_NewStringLen(ctx, buf, (size_t)n);
}

/* ── db.async.query / db.async.exec ─────────────────────────────────── */

/* push_result callback: convert HlWorkerDbOp result to JSValue.
 * On error, returns JS_EXCEPTION (after throwing) - the async resume
 * machinery rejects the awaiting Promise. Successful exec returns
 * { changes, lastId }; query returns the rows array directly. */
static JSValue js_push_worker_db_result(JSContext *ctx, void *driver)
{
    HlWorkerDbOp *op = (HlWorkerDbOp *)driver;

    if (op->error) {
        return JS_ThrowInternalError(ctx, "db.async: %s", op->error_msg);
    }

    if (op->kind == HL_WORK_DB_WAIT_NOTIFY) {
        return JS_NewBool(ctx, op->notified);
    }

    if (op->kind == HL_WORK_DB_EXEC) {
        /* Defined and checked (audit 29): an object that cannot be built
         * fails the op, not resolves it half-made. */
        JSValue obj = JS_NewObject(ctx);
        if (JS_IsException(obj)) return obj;
        if (JS_DefinePropertyValueStr(ctx, obj, "changes",
                                      JS_NewInt32(ctx, op->exec_changes),
                                      JS_PROP_C_W_E) < 0 ||
            JS_DefinePropertyValueStr(ctx, obj, "lastId",
                                      JS_NewInt64(ctx, op->last_id),
                                      JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
        return obj;
    }

    /* HL_WORK_DB_QUERY - array of row objects, built exactly as the sync
     * db.query builds them: a BLOB is an ArrayBuffer (it was decoded as a
     * string - lossy for binary, and a different type than the sync path
     * returns for the same row), and columns are DEFINED, never set (a set
     * ran an Object.prototype setter for a column named like one, and a
     * column named __proto__ replaced the row's prototype). */
    HlDbResult *r = &op->result;
    JSValue arr = JS_NewArray(ctx);
    if (JS_IsException(arr)) return arr;

    for (int row = 0; row < r->nrows; row++) {
        JSValue obj = JS_NewObject(ctx);
        if (JS_IsException(obj)) { JS_FreeValue(ctx, arr); return obj; }
        HlDbValue *vals = &r->values[row * r->ncols];
        for (int col = 0; col < r->ncols; col++) {
            JSValue v;
            switch (vals[col].type) {
            case HL_TYPE_INT:
                v = JS_NewInt64(ctx, vals[col].i);
                break;
            case HL_TYPE_DOUBLE:
                v = JS_NewFloat64(ctx, vals[col].d);
                break;
            case HL_TYPE_TEXT:
                v = JS_NewStringLen(ctx, vals[col].s, vals[col].len);
                break;
            case HL_TYPE_BLOB:
                v = JS_NewArrayBufferCopy(ctx, (const uint8_t *)vals[col].s,
                                          vals[col].len);
                break;
            case HL_TYPE_BOOL:
                /* Postgres bool columns arrive as HL_TYPE_BOOL (flag in .i);
                 * SQLite never emits this type. */
                v = JS_NewBool(ctx, vals[col].i != 0);
                break;
            case HL_TYPE_NIL:
            default:
                v = JS_NULL;
                break;
            }
            if (JS_IsException(v) ||
                JS_DefinePropertyValueStr(ctx, obj, r->col_names[col], v,
                                          JS_PROP_C_W_E) < 0) {
                JS_FreeValue(ctx, obj);
                JS_FreeValue(ctx, arr);
                return JS_EXCEPTION;
            }
        }
        if (JS_DefinePropertyValueUint32(ctx, arr, (uint32_t)row, obj,
                                         JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, arr);
            return JS_EXCEPTION;
        }
    }

    return arr;
}

/* Common implementation for db.async.query and db.async.exec */
static JSValue js_db_async_common(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv,
                                   HlWorkerDbKind kind)
{
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.thread_pool)
        return JS_ThrowInternalError(ctx,
            "db.async not available (no thread pool)");
    if (!js->base.async_ctx)
        return JS_ThrowInternalError(ctx,
            "db.async requires an active event loop");
    if (hl_js_async_gate(ctx, js, "db.async") != 0)
        return JS_EXCEPTION;
    if (hl_js_db_refuse_wait(ctx, "db.async")) return JS_EXCEPTION;
    /* Require a live bound connection: a closed db.open() handle resolves to
     * NULL here, so async-after-close fails closed instead of silently
     * targeting the default database. */
    HlDbHandle *bound = js_call_handle(ctx, this_val);
    if (!bound)
        return JS_ThrowInternalError(ctx, "database not available");

    /* Input differs by kind: WAIT_NOTIFY takes (channel, timeoutMs); the
     * query/exec kinds take (sql, params). */
    HlWorkerDbOp *op = NULL;
    int ns_trusted = 0;   /* the stdlib-frame verdict, for the worker */

    if (kind == HL_WORK_DB_WAIT_NOTIFY) {
        /* A backend with no LISTEN/NOTIFY fails here (audit 14): the worker
         * opened a connection only to have the wait return at once. */
        if (!bound->backend || !bound->backend->dialect.supports_notify ||
            !bound->backend->wait_notify)
            return JS_ThrowTypeError(ctx, "waitNotify: this database has no "
                "LISTEN/NOTIFY (check conn.dialect.supportsNotify)");
        if (argc < 1)
            return JS_ThrowTypeError(ctx, "waitNotify requires (channel, timeoutMs?)");
        size_t channel_len;
        const char *channel = JS_ToCStringLen(ctx, &channel_len, argv[0]);
        if (!channel)
            return JS_EXCEPTION;
        if (channel_len > HL_WORKER_DB_CHANNEL_MAX) {
            JS_FreeCString(ctx, channel);
            return JS_ThrowRangeError(ctx, "waitNotify: a channel name is at "
                                      "most %d bytes", HL_WORKER_DB_CHANNEL_MAX);
        }
        /* 0..HL_WORKER_DB_NOTIFY_MAX_MS (audit 14): the wait holds a pool
         * thread, and an unclamped value held one for ~24 days. Read as a
         * double: ToInt32 wraps 2**32 - 1 to -1 and 2**32 + 5 to 5. */
        double t = 1000;
        if (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1]) &&
            JS_ToFloat64(ctx, &t, argv[1]) < 0) {
            /* A throwing valueOf/Symbol.toPrimitive on the timeout arg left a
             * pending exception; propagate it rather than proceeding. */
            JS_FreeCString(ctx, channel);
            return JS_EXCEPTION;
        }
        int timeout_ms = hl_worker_db_notify_timeout(t);
        op = calloc(1, sizeof(HlWorkerDbOp));
        if (!op) {
            JS_FreeCString(ctx, channel);
            return JS_ThrowInternalError(ctx, "db.async: out of memory");
        }
        op->kind = kind;
        op->server = js->server;
        op->alloc = js->base.alloc;
        op->channel = strdup(channel);
        op->timeout_ms = timeout_ms;
        JS_FreeCString(ctx, channel);
        if (!op->channel) {
            free(op);
            return JS_ThrowInternalError(ctx, "db.async: out of memory");
        }
    } else {
        if (argc < 1)
            return JS_ThrowTypeError(ctx, "db.async requires (sql, params?)");

        size_t sql_len;
        const char *sql = JS_ToCStringLen(ctx, &sql_len, argv[0]);
        if (!sql)
            return JS_EXCEPTION;
        /* Before the scan (audit 41). */
        if (hl_js_budget_charge(ctx, hl_work_sql_units(sql_len))) {
            JS_FreeCString(ctx, sql);
            return JS_EXCEPTION;
        }

        ns_trusted = js_is_stdlib_caller(ctx, this_val);
        if (!ns_trusted && hl_cap_db_check_namespace(sql) != 0) {
            JS_FreeCString(ctx, sql);
            return JS_ThrowInternalError(ctx,
                "access denied: _hull_* tables are reserved");
        }

        /* Parse params */
        HlValue *params = NULL;
        int nparams = 0;
        if (argc >= 2) {
            if (js_to_hl_values(ctx, argv[1], &params, &nparams) != 0) {
                JS_FreeCString(ctx, sql);
                return JS_EXCEPTION;   /* the conversion's own error */
            }
        }

        /* The copies below live outside the heap until the op is freed:
         * held on the VM's off-heap total under its heap limit, and
         * charged, before they are made. An ASCII string param converts
         * without a copy, so 32766 references to one 32 MB string cost one
         * string here and were copied 32766 times (audit 22). */
        HlOffheapHold copy_hold = {0};
        size_t copy_bytes = hl_worker_db_copy_bytes(params, nparams,
                                                    strlen(sql) + 1);
        if (hl_offheap_take(&copy_hold, &js->wasm_buf_bytes,
                            js->max_heap_bytes, copy_bytes) != 0) {
            js_free_hl_values(ctx, params, nparams);
            JS_FreeCString(ctx, sql);
            return hl_js_refuse(ctx, HL_REFUSAL_BUSY, JS_ThrowRangeError(ctx, "db.async: %zu bytes of SQL and "
                "params would take the VM's off-heap copies past its heap "
                "limit", copy_bytes));
        }
        if (hl_js_budget_charge(ctx, hl_work_bytes_units(copy_bytes)) < 0) {
            hl_offheap_drop(&copy_hold);
            js_free_hl_values(ctx, params, nparams);
            JS_FreeCString(ctx, sql);
            return JS_EXCEPTION;
        }

        /* Allocate op */
        op = calloc(1, sizeof(HlWorkerDbOp));
        if (!op) {
            hl_offheap_drop(&copy_hold);
            js_free_hl_values(ctx, params, nparams);
            JS_FreeCString(ctx, sql);
            return JS_ThrowInternalError(ctx, "db.async: out of memory");
        }
        op->copy_hold = copy_hold;

        op->kind = kind;
        op->server = js->server;
        op->alloc = js->base.alloc;
        op->sql = strdup(sql);
        JS_FreeCString(ctx, sql);
        if (!op->sql) {
            js_free_hl_values(ctx, params, nparams);
            hl_worker_db_op_free(op);
            free(op);
            return JS_ThrowInternalError(ctx, "db.async: out of memory");
        }

        /* Deep-copy params */
        if (nparams > 0) {
            op->params = hl_deep_copy_params(params, nparams);
            op->nparams = nparams;
            if (!op->params) {
                js_free_hl_values(ctx, params, nparams);
                hl_worker_db_op_free(op);
                free(op);
                return JS_ThrowInternalError(ctx, "db.async: out of memory");
            }
        }
        js_free_hl_values(ctx, params, nparams);
    }

    /* The conversions above ran app code (toString / valueOf, a Proxy's
     * traps), which may have closed a db.open handle: the op would then run
     * against a closed connection's DSN (audit 15). Resolve it again. */
    if (!js_call_handle(ctx, this_val)) {
        hl_worker_db_op_free(op);
        free(op);
        return JS_ThrowInternalError(ctx, "database not available");
    }

    /* Target the database this async call is bound to: db.connect(name).async
     * hits that named connection's DSN; db.open(dsn).async its dynamic DSN;
     * db.default().async resolves to the default. js_call_dsn recovers it from
     * whichever carrier this_val is; NULL (unknown) yields the worker default. */
    {
        const char *dsn = js_call_dsn(ctx, this_val);
        op->max_instructions = js->max_instructions;   /* the op's own */
        op->max_result_bytes = js->max_heap_bytes;
        op->ns_trusted = ns_trusted;
        {
            HlDbHandle *sh = js_call_handle(ctx, this_val);
            op->session_control = sh ? sh->session_control : 0;
        }
        hl_offheap_shared_init(&op->result_hold, &js->async_result_bytes,
                               js->max_heap_bytes);
        op->no_cache = JS_GetOpaque(this_val, hull_db_owned_conn_class_id) != NULL;
        if (op->no_cache) op->dyn_id = hl_db_dynamic_id(js_call_handle(ctx, this_val));
        if (dsn) {
            op->dsn = strdup(dsn);
            if (!op->dsn) {
                hl_worker_db_op_free(op);
                free(op);
                return JS_ThrowInternalError(ctx, "db.async: out of memory");
            }
        }
    }

    /* Create async ctx */
    HlAsyncCtx *actx = hl_async_ctx_create(js->server, js->base.net_ctx, js->base.alloc);
    if (!actx) {
        hl_worker_db_op_free(op);
        free(op);
        return JS_ThrowInternalError(ctx, "db.async: out of memory");
    }

    /* Create Promise */
    JSValue resolving_funcs[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    if (JS_IsException(promise)) {
        hl_worker_db_op_free(op);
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
                                                  js_push_worker_db_result);
    if (!cont) {
        JS_FreeValue(ctx, resolving_funcs[0]);
        JS_FreeValue(ctx, resolving_funcs[1]);
        JS_FreeValue(ctx, promise);
        hl_worker_db_op_free(op);
        free(op);
        hl_async_ctx_free(actx);
        return JS_HasException(ctx) ? JS_EXCEPTION : JS_ThrowInternalError(ctx, "db.async: out of memory");
    }
    actx->cont = cont;
    actx->driver = op;
    actx->free_driver = hl_worker_db_op_free_all;
    actx->op.on_cancel = hl_worker_db_async_cancel;
    actx->detached = (hl_js_cont_suspend_conn(cont) == NULL);

    op->async_ctx = actx;
    op->cancelled = 0;

    /* Submit to thread pool */
    if (hl_worker_db_submit(js->base.thread_pool, op) != 0) {
        /* destroy() also takes this cont off js->last_async_cont (back to
         * the run's previous unwired cont), so dispatch never attaches the
         * handler promise to freed memory. */
        actx->cont->destroy(actx->cont);
        hl_worker_db_op_free(op);
        free(op);
        hl_async_ctx_free(actx);
        JS_FreeValue(ctx, promise);
        return hl_js_refuse(ctx, HL_REFUSAL_BUSY, JS_ThrowInternalError(ctx, "db.async: thread pool full"));
    }

    /* Suspend the FD (attached only). */
    if (!actx->detached &&
        hl_js_op_suspend(js, (HlSuspendOp *)&actx->op) < 0) {
        op->cancelled = 1;
        /* Never armed: destroy frees resolve / reject. cancel() would also
         * end the still-running handler's request life. */
        actx->cont->destroy(actx->cont);
        actx->cont = NULL;   /* destroy() took it off js->last_async_cont */
        JS_FreeValue(ctx, promise);
        return JS_ThrowInternalError(ctx,
            "db.async: failed to suspend connection");
    }

    return promise;
}

static JSValue js_db_async_query(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    return js_db_async_common(ctx, this_val, argc, argv, HL_WORK_DB_QUERY);
}

static JSValue js_db_async_exec(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    return js_db_async_common(ctx, this_val, argc, argv, HL_WORK_DB_EXEC);
}

/* conn.waitNotify(channel, timeoutMs) -> Promise<boolean>. Yielding
 * low-latency wakeup: parks on the db.async worker pool while a worker blocks
 * on the backend's LISTEN/NOTIFY primitive; resolves true (notified) or false
 * (timeout, or a dropped connection). Throws on a backend without
 * LISTEN/NOTIFY: callers gate on conn.dialect.supportsNotify. The timeout is
 * clamped to 0..HL_WORKER_DB_NOTIFY_MAX_MS. */
static JSValue js_db_wait_notify(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    return js_db_async_common(ctx, this_val, argc, argv, HL_WORK_DB_WAIT_NOTIFY);
}

/* ── db.udf - user-defined SQL functions (JS) ────────────────────────── */
/* The SQLite UDF bindings live in the composed per-runtime bridge
 * (mod_db_udf.c → libhull_feature-sqlite-js.a) so THIS base runtime archive
 * carries no sqlite3_* references (docs/sqlite_feature.md). The
 * bridge provides a strong hl_js_db_attach_udf; this weak default (no udf
 * sub-object) stands in when no SQLite backend is composed. */
__attribute__((weak)) void hl_js_db_attach_udf(JSContext *ctx, JSValue conn,
                                               HlDbHandle *h)
{
    (void)ctx; (void)conn; (void)h;
}

/* A sub-object (conn.async / conn.udf) that is itself a HullDbConnection
 * carrying the SAME handle @p h, so a call on conn.async.* / conn.udf.*
 * recovers the bound handle via js_call_handle(this_val) exactly like the sync
 * methods. The class finalizer is a no-op (the handle is registry-owned), so
 * sharing the opaque across the object + its sub-objects is safe. */
/* Non-static: shared with the composed SQLite UDF bridge (mod_db.h). */
JSValue new_bound_subobject(JSContext *ctx, HlDbHandle *h)
{
    JSValue o = JS_NewObjectClass(ctx, (int)hull_db_conn_class_id);
    if (JS_IsException(o)) return o;
    JS_SetOpaque(o, h);
    return o;
}

/* Build a connection object (HullDbConnection instance) carrying @p h as its
 * opaque. The sync methods are the same C functions the top-level bridge uses;
 * js_call_handle picks the bound handle over the runtime default. async targets
 * this connection's database via the worker pool's per-DSN connections; udf
 * registers on this connection (SQLite only). */

/* Set obj.dialect: a read-only snapshot of the backend's SQL dialect descriptor
 * (the single home for quoting / placeholder / upsert / RETURNING / identity
 * DDL that the query & schema builders read). */
/* No prototype, and every property DEFINED (audit 9 L2): with
 * Object.prototype behind it, a key the backend leaves out
 * (`identitySequence` on SQLite) read whatever app code had put on
 * Object.prototype - into the DDL the stdlib builds from it - and a set
 * could run an inherited setter. js_db_seal freezes it with the connection. */
static void js_set_dialect(JSContext *ctx, JSValue obj, const HlDbBackend *be)
{
    JSValue d = JS_NewObjectProto(ctx, JS_NULL);
    if (JS_IsException(d)) return;   /* OOM: no dialect (the stdlib defaults) */
    char qs[2] = { (be && be->dialect.identifier_quote)
                   ? be->dialect.identifier_quote : '"', '\0' };
#define DIALECT_SET(k, v) JS_DefinePropertyValueStr(ctx, d, (k), (v), JS_PROP_C_W_E)
    DIALECT_SET("identifierQuote", JS_NewString(ctx, qs));
    DIALECT_SET("placeholder",
                JS_NewString(ctx, (be && be->dialect.placeholder)
                                  ? be->dialect.placeholder : "?"));
    DIALECT_SET("upsertStyle",
                JS_NewString(ctx, (be && be->dialect.upsert_style)
                                  ? be->dialect.upsert_style : "on_conflict"));
    DIALECT_SET("supportsReturning",
                JS_NewBool(ctx, be && be->dialect.supports_returning));
    DIALECT_SET("supportsIndexIfNotExists",
                JS_NewBool(ctx, be && be->dialect.supports_index_if_not_exists));
    DIALECT_SET("supportsSkipLocked",
                JS_NewBool(ctx, be && be->dialect.supports_skip_locked));
    DIALECT_SET("supportsNotify",
                JS_NewBool(ctx, be && be->dialect.supports_notify));
    DIALECT_SET("identityColumn",
                JS_NewString(ctx, (be && be->dialect.identity_column)
                                  ? be->dialect.identity_column
                                  : "INTEGER PRIMARY KEY"));
    if (be && be->dialect.identity_sequence)
        DIALECT_SET("identitySequence",
                    JS_NewString(ctx, be->dialect.identity_sequence));
#undef DIALECT_SET
    JS_DefinePropertyValueStr(ctx, obj, "dialect", d, JS_PROP_C_W_E);
}

/* Make a connection object tamper-proof: every own property non-writable
 * and non-configurable, no new ones, and the same for its async / udf /
 * dialect sub-objects. The `_hull_*` check trusts a call whose `this` is a
 * real connection and whose caller is a stdlib frame; an extensible
 * connection let app code store `exec` under an option's name
 * (`c.retryOn = c.exec`) and hand the connection to a stdlib helper that
 * calls that option as a method - running app SQL with stdlib identity
 * (audit 6 H2). Returns 0, or -1 with an exception pending. */
static int js_db_seal(JSContext *ctx, JSValueConst obj, int depth)
{
    if (depth > 4) return 0;
    JSPropertyEnum *tab = NULL;
    uint32_t n = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &n, obj,
                               JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK) < 0)
        return -1;
    int rc = 0;
    for (uint32_t i = 0; i < n && rc == 0; i++) {
        JSValue v = JS_GetProperty(ctx, obj, tab[i].atom);
        if (JS_IsException(v)) { rc = -1; break; }
        if (JS_IsObject(v) && !JS_IsFunction(ctx, v) &&
            js_db_seal(ctx, v, depth + 1) != 0)
            rc = -1;
        JS_FreeValue(ctx, v);
        if (rc == 0 &&
            JS_DefineProperty(ctx, obj, tab[i].atom, JS_UNDEFINED, JS_UNDEFINED,
                              JS_UNDEFINED,
                              JS_PROP_HAS_WRITABLE | JS_PROP_HAS_CONFIGURABLE |
                              JS_PROP_THROW) < 0)
            rc = -1;
    }
    for (uint32_t i = 0; i < n; i++) JS_FreeAtom(ctx, tab[i].atom);
    js_free(ctx, tab);
    if (rc == 0 && JS_PreventExtensions(ctx, obj) < 0) rc = -1;
    return rc;
}

static JSValue push_conn_object(JSContext *ctx, HlDbHandle *h)
{
    JSValue obj = JS_NewObjectClass(ctx, (int)hull_db_conn_class_id);
    if (JS_IsException(obj)) return obj;
    JS_SetOpaque(obj, h);
    JS_SetPropertyStr(ctx, obj, "query",
                      JS_NewCFunction(ctx, js_db_query, "query", 2));
    JS_SetPropertyStr(ctx, obj, "exec",
                      JS_NewCFunction(ctx, js_db_exec, "exec", 2));
    JS_SetPropertyStr(ctx, obj, "lastId",
                      JS_NewCFunction(ctx, js_db_last_id, "lastId", 0));
    JS_SetPropertyStr(ctx, obj, "batch",
                      JS_NewCFunction(ctx, js_db_batch, "batch", 1));
    JS_SetPropertyStr(ctx, obj, "insertIfAbsent",
                      JS_NewCFunction(ctx, js_db_insert_if_absent,
                                       "insertIfAbsent", 4));
    JS_SetPropertyStr(ctx, obj, "upsert",
                      JS_NewCFunction(ctx, js_db_upsert, "upsert", 4));
    JS_SetPropertyStr(ctx, obj, "tableColumns",
                      JS_NewCFunction(ctx, js_db_table_columns,
                                       "tableColumns", 1));
    JS_SetPropertyStr(ctx, obj, "quoteIdentifier",
                      JS_NewCFunction(ctx, js_db_quote_identifier,
                                       "quoteIdentifier", 1));
    JS_SetPropertyStr(ctx, obj, "waitNotify",
                      JS_NewCFunction(ctx, js_db_wait_notify, "waitNotify", 2));
    JS_SetPropertyStr(ctx, obj, "inTransaction",
                      JS_NewCFunction(ctx, js_db_in_transaction,
                                       "inTransaction", 0));
    /* async targets this connection's database via the worker pool's per-DSN
     * connections; udf registers on this connection's SQLite handle (a udf on
     * a non-SQLite connection errors at call time). Both sub-objects share the
     * bound handle, so a named connection is fully featured. */
    JSValue async_obj = new_bound_subobject(ctx, h);
    if (JS_IsException(async_obj)) { JS_FreeValue(ctx, obj); return async_obj; }
    JS_SetPropertyStr(ctx, async_obj, "query",
                      JS_NewCFunction(ctx, js_db_async_query, "query", 2));
    JS_SetPropertyStr(ctx, async_obj, "exec",
                      JS_NewCFunction(ctx, js_db_async_exec, "exec", 2));
    JS_SetPropertyStr(ctx, obj, "async", async_obj);

    const HlDbBackend *be = h ? h->backend : NULL;
    /* udf only when the backend supports it (§2.5). The sub-object itself is
     * attached by the composed SQLite bridge (strong hl_js_db_attach_udf); a
     * base with no SQLite backend gets the weak no-op and thus no udf. */
    if (be && be->supports_udf)
        hl_js_db_attach_udf(ctx, obj, h);
    JS_SetPropertyStr(ctx, obj, "backendName",
                      JS_NewString(ctx, be ? be->name : "none"));
    JS_SetPropertyStr(ctx, obj, "autoincrementIdDdl",
                      JS_NewString(ctx, (be && be->dialect.identity_column)
                                        ? be->dialect.identity_column
                                        : "INTEGER PRIMARY KEY"));
    js_set_dialect(ctx, obj, be);
    if (js_db_seal(ctx, obj, 0) != 0) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    return obj;
}

/* conn.close() → release a db.open() handle now (idempotent; the finalizer is
 * the backstop). */
static JSValue js_db_owned_close(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJsOwnedConn *box =
        (HlJsOwnedConn *)JS_GetOpaque(this_val, hull_db_owned_conn_class_id);
    /* From a UDF running inside one of this connection's own statements:
     * closing would finalize that statement under its step. */
    if (box && box->h && hl_db_in_use(box->h))
        return JS_ThrowTypeError(ctx, "db: close() called from inside one of "
                                 "this connection's own statements (a UDF)");
    if (box && box->h) {
        hl_db_dynamic_close(box->h);
        box->h = NULL;
    }
    return JS_UNDEFINED;
}

/* A conn.async sub-object for an owned connection: itself a HullDbOwnedConnection
 * sharing @p box (refcount++ on success), so js_call_handle / js_call_dsn resolve
 * the same live handle + DSN as the parent's sync methods. */
static JSValue new_owned_subobject(JSContext *ctx, HlJsOwnedConn *box)
{
    JSValue o = JS_NewObjectClass(ctx, (int)hull_db_owned_conn_class_id);
    if (JS_IsException(o)) return o;   /* refcount untouched on failure */
    box->refcount++;
    JS_DupValue(ctx, box->holder);     /* this object's reference (mark) */
    JS_SetOpaque(o, box);
    return o;
}

/* A sub-object sharing the owner box of the db.open() object @p owned (the
 * udf bridge's conn.udf). JS_EXCEPTION when @p owned is not one. */
JSValue js_db_owned_subobject(JSContext *ctx, JSValueConst owned)
{
    HlJsOwnedConn *box =
        (HlJsOwnedConn *)JS_GetOpaque(owned, hull_db_owned_conn_class_id);
    if (!box) return JS_ThrowTypeError(ctx, "not a db.open() connection");
    return new_owned_subobject(ctx, box);
}

/* Weak default: no SQLite bridge composed, so a db.open() connection has no
 * udf (as a registry one gets none from the weak hl_js_db_attach_udf). */
__attribute__((weak)) void hl_js_db_attach_owned_udf(JSContext *ctx,
                                                     JSValue conn)
{
    (void)ctx; (void)conn;
}

/* Build a caller-owned connection object wrapping @p h (from hl_db_dynamic_open),
 * opened from @p dsn. Unlike push_conn_object, this object owns its handle: it
 * adds a close() method and a finalizer that both release it via
 * hl_db_dynamic_close. It carries sync methods + async (a sub-object sharing the
 * refcounted owner box, so conn.async targets @p dsn through the worker pool),
 * and on SQLite a udf sub-object bound to the same box. As on a registry
 * connection, a UDF is visible to this connection's own (sync) statements
 * only: conn.async runs on a worker connection that has none. */
static JSValue push_owned_conn_object(JSContext *ctx, HlDbHandle *h,
                                      const char *dsn)
{
    HlJsOwnedConn *box = malloc(sizeof *box);
    if (!box) {
        hl_db_dynamic_close(h);
        return JS_ThrowOutOfMemory(ctx);
    }
    box->h = h;
    box->refcount = 1;   /* the connection object created just below */
    box->dsn = NULL;
    box->next_key = 0;
    box->finalizing = 0;
    box->holder = JS_UNDEFINED;
    if (h && h->backend && h->backend->supports_udf) {
        /* No prototype: a key a lookup misses reads nothing inherited. */
        box->holder = JS_NewObjectProto(ctx, JS_NULL);
        if (JS_IsException(box->holder)) {
            free(box);
            hl_db_dynamic_close(h);
            return JS_EXCEPTION;
        }
    }
    if (dsn) {
        box->dsn = strdup(dsn);
        if (!box->dsn) {
            JS_FreeValue(ctx, box->holder);
            free(box);
            hl_db_dynamic_close(h);
            return JS_ThrowOutOfMemory(ctx);
        }
    }
    JSValue obj = JS_NewObjectClass(ctx, (int)hull_db_owned_conn_class_id);
    if (JS_IsException(obj)) {
        JS_FreeValue(ctx, box->holder);
        hl_secure_free_str(box->dsn);
        free(box);
        hl_db_dynamic_close(h);
        return obj;
    }
    JS_SetOpaque(obj, box);   /* obj holds ref 1; its finalizer decrements */
    JS_SetPropertyStr(ctx, obj, "query",
                      JS_NewCFunction(ctx, js_db_query, "query", 2));
    JS_SetPropertyStr(ctx, obj, "exec",
                      JS_NewCFunction(ctx, js_db_exec, "exec", 2));
    JS_SetPropertyStr(ctx, obj, "lastId",
                      JS_NewCFunction(ctx, js_db_last_id, "lastId", 0));
    JS_SetPropertyStr(ctx, obj, "batch",
                      JS_NewCFunction(ctx, js_db_batch, "batch", 1));
    JS_SetPropertyStr(ctx, obj, "insertIfAbsent",
                      JS_NewCFunction(ctx, js_db_insert_if_absent,
                                       "insertIfAbsent", 4));
    JS_SetPropertyStr(ctx, obj, "upsert",
                      JS_NewCFunction(ctx, js_db_upsert, "upsert", 4));
    JS_SetPropertyStr(ctx, obj, "tableColumns",
                      JS_NewCFunction(ctx, js_db_table_columns,
                                       "tableColumns", 1));
    JS_SetPropertyStr(ctx, obj, "quoteIdentifier",
                      JS_NewCFunction(ctx, js_db_quote_identifier,
                                       "quoteIdentifier", 1));
    JS_SetPropertyStr(ctx, obj, "waitNotify",
                      JS_NewCFunction(ctx, js_db_wait_notify, "waitNotify", 2));
    JS_SetPropertyStr(ctx, obj, "inTransaction",
                      JS_NewCFunction(ctx, js_db_in_transaction,
                                       "inTransaction", 0));
    JS_SetPropertyStr(ctx, obj, "close",
                      JS_NewCFunction(ctx, js_db_owned_close, "close", 0));

    /* async: shares the refcounted box; targets box->dsn via js_call_dsn. On
     * failure, freeing obj runs its finalizer (refcount 1 -> 0), which closes
     * the handle + frees the box. */
    JSValue async_obj = new_owned_subobject(ctx, box);
    if (JS_IsException(async_obj)) { JS_FreeValue(ctx, obj); return async_obj; }
    JS_SetPropertyStr(ctx, async_obj, "query",
                      JS_NewCFunction(ctx, js_db_async_query, "query", 2));
    JS_SetPropertyStr(ctx, async_obj, "exec",
                      JS_NewCFunction(ctx, js_db_async_exec, "exec", 2));
    JS_SetPropertyStr(ctx, obj, "async", async_obj);

    const HlDbBackend *be = h ? h->backend : NULL;
    /* udf only when the backend supports it (§2.5), bound to this
     * connection's box; attached by the composed SQLite bridge. */
    if (be && be->supports_udf)
        hl_js_db_attach_owned_udf(ctx, obj);
    JS_SetPropertyStr(ctx, obj, "backendName",
                      JS_NewString(ctx, be ? be->name : "none"));
    JS_SetPropertyStr(ctx, obj, "autoincrementIdDdl",
                      JS_NewString(ctx, (be && be->dialect.identity_column)
                                        ? be->dialect.identity_column
                                        : "INTEGER PRIMARY KEY"));
    js_set_dialect(ctx, obj, be);
    if (js_db_seal(ctx, obj, 0) != 0) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    return obj;
}

/* db.open(dsn) → caller-owned connection object for a runtime-computed DSN,
 * validated against manifest.databases.dynamic (host/scheme allowlist, fs gate
 * for file backends). The app owns the result: call conn.close(), or let GC
 * finalize it. */
static JSValue js_db_open(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "db.open requires (dsn)");
    const char *dsn = JS_ToCString(ctx, argv[0]);
    if (!dsn)
        return JS_EXCEPTION;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.db_registry) {
        JS_FreeCString(ctx, dsn);
        return JS_ThrowInternalError(ctx, "no database registry available");
    }
    const HlManifestDbDynamic *policy =
        hl_db_registry_dynamic_policy(js->base.db_registry);
    const char *err = NULL;
    /* The DSN actually opened (a file DSN resolves under the app directory):
     * conn.async opens its worker connection from this, so both name the same
     * database. */
    char opened[HL_DB_DYNAMIC_DSN_MAX];
    /* At the cap, collect once first: a connection the app dropped without
     * close() holds its slot until collected - one whose UDF captures it is
     * a cycle reference counting never frees - as kv.open retries for its
     * connections. The collection is charged first (hl_js_gc_for_retry). */
    if (hl_db_dynamic_full() && hl_js_gc_for_retry(ctx)) {
        JS_FreeCString(ctx, dsn);
        return JS_EXCEPTION;
    }
    /* Still at the cap: an admission cap, coded "busy" like kv.open's (a
     * plain error read as a backend failure). */
    if (hl_db_dynamic_full()) {
        JS_FreeCString(ctx, dsn);
        return hl_js_refuse(ctx, HL_REFUSAL_BUSY, JS_ThrowRangeError(ctx,
            "db.open: too many open dynamic connections (close some first)"));
    }
    /* The path checks and the open's fixed work are charged to the run as
     * they go (audit 39); a trip there, or in SQLite's allocator during the
     * open (the budget bound on this thread), throws the run's limit
     * rather than "connection failed". */
    HlFsChargeScope cs = hl_fs_charge_begin(hl_js_fs_charge, ctx);
    HlDbHandle *h = hl_db_dynamic_open_ex(dsn, policy, js->base.fs_cfg,
                                          opened, sizeof opened, &err);
    int tripped = hl_fs_charge_end(cs);
    if (tripped || js->budget_tripped) {
        if (h) hl_db_dynamic_close(h);
        JS_FreeCString(ctx, dsn);
        return tripped ? JS_EXCEPTION : hl_js_budget_throw(ctx);
    }
    if (!h) {
        JS_FreeCString(ctx, dsn);
        return JS_ThrowInternalError(ctx, "%s", err ? err : "db.open: denied");
    }
    JSValue obj = push_owned_conn_object(ctx, h, opened);   /* strdups it */
    JS_FreeCString(ctx, dsn);
    return obj;
}

/* db.default() → connection object for the "default" connection. Returns an
 * object even when no DB is configured; its methods error lazily on use, so
 * importing a db-using module in a no-db context does not fail at load. */
static JSValue js_db_default(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    return push_conn_object(ctx, js ? default_db(js) : NULL);
}

/* db.connect(name) → connection object for a manifest-declared database. */
static JSValue js_db_connect(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "db.connect requires (name)");
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.db_registry) {
        JS_FreeCString(ctx, name);
        return JS_ThrowInternalError(ctx, "no database registry available");
    }
    const char *err = NULL;
    HlDbHandle *h = hl_db_registry_get(js->base.db_registry, name, &err);
    if (!h) {
        JSValue e = JS_ThrowInternalError(ctx, "db.connect('%s'): %s",
                                          name, err ? err : "unknown database");
        JS_FreeCString(ctx, name);
        return e;
    }
    JS_FreeCString(ctx, name);
    return push_conn_object(ctx, h);
}

/* hull:db:_internal_conn - _internal_conn.connection() -> { conn, final }
 *
 * The connection the stdlib keeps its _hull_* tables on (manifest
 * `databases.internal`, else the default one). Stdlib-only: the module name's
 * underscore segment keeps it out of app code's reach. `final` is true once
 * the manifest is wired; before that (a stdlib init() at app top level) the
 * DSN is read from the app's manifest on the spot, and the caller (the
 * hull:db:_internal proxy) must not cache the result. */
static JSValue js_db_internal_conn_impl(JSContext *ctx, int app_table)
{
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    HlDbRegistry *reg = js ? js->base.db_registry : NULL;
    int final = 1;
    HlDbHandle *h = NULL;
    if (reg) {
        final = hl_db_registry_manifest_wired(reg);
        if (!final) {
            HlManifest m;
            memset(&m, 0, sizeof m);
            char ref_err[256] = {0};
            int ref_bad = 0;
            if (hl_manifest_extract_js(ctx, &m, js->base.alloc) == 0) {
                /* A "$VAR" is read from the environment by the registry, so it
                 * must be declared (env / secrets) before it is used: the
                 * load-time check runs after the top level (audit 17). */
                if (hl_manifest_check_env_refs(&m, ref_err, sizeof ref_err) != 0) {
                    ref_bad = 1;
                    (void)hl_db_registry_set_internal_dsn(reg, NULL);
                } else if (hl_db_registry_set_internal_dsn(reg, m.databases.internal) != 0) {
                    log_warn("[hull:db] databases.internal is too long; ignored");
                }
            }
            hl_manifest_free(&m);
            if (ref_bad)
                return JS_ThrowInternalError(ctx, "hull internal database: %s", ref_err);
        }
        const char *err = NULL;
        h = app_table ? hl_db_registry_internal_or_app(reg, &err)
                      : hl_db_registry_internal(reg, &err);
        if (!h && hl_db_registry_has_internal(reg))
            return JS_ThrowInternalError(ctx, "hull internal database: %s",
                                         err ? err : "cannot open databases.internal");
    }
    JSValue conn = push_conn_object(ctx, h);
    if (JS_IsException(conn)) return conn;
    JSValue out = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, out, "conn", conn);
    JS_SetPropertyStr(ctx, out, "final", JS_NewBool(ctx, final));
    return out;
}

static JSValue js_db_internal_conn(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return js_db_internal_conn_impl(ctx, 0);
}

/* _internal_conn.appConnection() -> { conn, final }: where an APP table the
 * stdlib reads for the app lives (auth-flows' standardUsers): a declared
 * databases.internal, else the default connection - never the Hull-owned
 * default internal database (§7.2). */
static JSValue js_db_internal_app_conn(JSContext *ctx, JSValueConst this_val,
                                       int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return js_db_internal_conn_impl(ctx, 1);
}

/* ── Module init ─────────────────────────────────────────────────────── */

/* Register the connection-object classes once (idempotent per runtime). */
static void js_db_register_classes(JSContext *ctx)
{
    /* The id is process-wide (JS_NewClassID only assigns once); the class
     * is registered in EVERY runtime. Registered only in the first, a later
     * runtime (hull mcp's reload, agent commands) made connection objects
     * from an unregistered slot: no prototype, and no finalizer, so a
     * db.open handle was never closed. */
    JSRuntime *rt = JS_GetRuntime(ctx);
    JS_NewClassID(&hull_db_conn_class_id);
    if (!JS_IsRegisteredClass(rt, hull_db_conn_class_id))
        JS_NewClass(rt, hull_db_conn_class_id, &js_db_conn_class);
    JS_NewClassID(&hull_db_owned_conn_class_id);
    if (!JS_IsRegisteredClass(rt, hull_db_owned_conn_class_id))
        JS_NewClass(rt, hull_db_owned_conn_class_id, &js_db_owned_conn_class);
}

static int js_db_internal_conn_module_init(JSContext *ctx, JSModuleDef *m)
{
    js_db_register_classes(ctx);
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "connection",
                      JS_NewCFunction(ctx, js_db_internal_conn, "connection", 0));
    JS_SetPropertyStr(ctx, o, "appConnection",
                      JS_NewCFunction(ctx, js_db_internal_app_conn, "appConnection", 0));
    hl_js_export_frozen(ctx, m, "_internal_conn", o);
    return 0;
}

static int js_db_module_init(JSContext *ctx, JSModuleDef *m)
{
    if (hl_js_check_module_declared(ctx, "hull/db", "hull:db") != 0) return -1;

    js_db_register_classes(ctx);

    /* The DB module exposes only connection acquisition: every query goes
     * through a connection object from db.connect(name) or db.default(). The
     * historical top-level db.query / exec / async / udf / backendName / ...
     * bridge is gone; those live on the connection object (db.default()). */
    JSValue db = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, db, "connect",
                      JS_NewCFunction(ctx, js_db_connect, "connect", 1));
    JS_SetPropertyStr(ctx, db, "default",
                      JS_NewCFunction(ctx, js_db_default, "default", 0));
    JS_SetPropertyStr(ctx, db, "open",
                      JS_NewCFunction(ctx, js_db_open, "open", 1));

    hl_js_export_frozen(ctx, m, "db", db);
    return 0;
}

int hl_js_init_db_module(JSContext *ctx, HlJS *js)
{
    (void)js;
    JSModuleDef *m = JS_NewCModule(ctx, "hull:db", js_db_module_init);
    if (!m)
        return -1;
    JS_AddModuleExport(ctx, m, "db");
    /* The stdlib's internal-table connection (underscore: stdlib-only). */
    JSModuleDef *im = JS_NewCModule(ctx, "hull:db:_internal_conn",
                                    js_db_internal_conn_module_init);
    if (!im)
        return -1;
    JS_AddModuleExport(ctx, im, "_internal_conn");
    return 0;
}

#endif /* HL_ENABLE_DB */
