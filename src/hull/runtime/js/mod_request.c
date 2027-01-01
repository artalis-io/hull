/*
 * mod_request.c - JS bindings for streaming-multipart request bodies
 *
 * Mirrors src/hull/runtime/lua/mod_request.c for QuickJS. Routes that
 * declared `{ multipart: {...} }` get `req.multipart()` returning an
 * async iterator:
 *
 *   app.post("/upload", async (req, res) => {
 *       for await (const part of req.multipart()) {
 *           if (part.filename) {
 *               for await (const chunk of part.chunks()) {
 *                   ...
 *               }
 *           } else {
 *               const value = await part.read();
 *           }
 *       }
 *       res.json({ ok: true });
 *   }, { multipart: { maxPartSize: 64 * 1024 * 1024 } });
 *
 * Lifecycle of one iter.next() (or chunks.next() / part.read()) call:
 *
 *   1. Drive kl_http_multipart_next() against the parkable wrapper. If the
 *      parser emits a synchronous event (PART_BEGIN / PART_DATA /
 *      PART_END / DONE / ERROR), build the {value, done} object and
 *      return a resolved (or rejected) Promise immediately.
 *   2. On NEED_DATA, allocate a custom HlJsMpCont, stash resolve/reject,
 *      park the cont's resume as the body wrapper's wake callback, set
 *      c->state = KL_HTTP_CONN_READING_BODY so Keel keeps reading socket
 *      bytes, return the pending Promise.
 *   3. When on_data fires inside Keel's read loop, the park callback -
 *      which IS the cont's resume - runs. It re-drives the parser. If
 *      still NEED_DATA, re-parks (the cont survives). Otherwise it
 *      resolves / rejects the iter Promise, drains microtasks (which
 *      lets the for-await loop continue), checks the outer handler
 *      Promise, and either transfers it to the next cont (PENDING),
 *      cleans up + sets c->state = SENDING (FULFILLED), or writes a
 *      500 + cleans up (REJECTED).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/keel_calls.h"
#include "hull/shared/lifecycle_stats.h"
#include "hull/runtime/js.h"
#include "hull/cap/vm_thread.h"   /* --vm-thread */
#include "hull/utils/alloc.h"
#include "hull/shared/async.h"
#include "hull/shared/req_life.h"
#include "hull/cap/body.h"

#include <keel/http_body_reader.h>
#include <keel/http_body_reader_multipart.h>
#include <keel/http_connection.h>
#include <keel/http_request.h>
#include "hull/shared/res_base.h"   /* hl_res_base_forget_conn */
#include "hull/shared/work_charge.h" /* hl_work_bulk_units */
#include "hull/http_feature.h"       /* hl_js_http_resume_send / _error */

#include "quickjs.h"
#include "internal.h"   /* HlJsRunLink and the run helpers */
#include "db_wait.h"   /* hl_js_db_refuse_wait */
#include "log.h"

#include <stdlib.h>
#include <stddef.h>   /* offsetof */
#include <string.h>

/* ── Forward declarations (cross-runtime helpers) ────────────────────── */

/* Defined in async.c. Used by mp_js_pump to transfer the outer
 * handler-Promise to whichever cont type the handler creates next
 * (could be our own HlJsMpCont or a standard HlJsAsyncCont - the
 * dispatcher routes through the cont's set_handler_promise vtable
 * slot, so this file doesn't have to know which type). */
extern void hl_js_async_cont_set_handler_promise(HlAsyncCont *cont,
                                                  JSContext *ctx,
                                                  JSValue promise);

/* ── Class IDs (registered once during runtime init) ─────────────────── */

static JSClassID hl_mp_iter_class_id;
static JSClassID hl_mp_part_class_id;
static JSClassID hl_mp_chunks_class_id;

/* ── Iterator state ─────────────────────────────────────────────────── */

/*
 * Shared parser-driver state. The iter, all Part JSValues that came out
 * of it, and any Chunks JSValues spawned off a Part all point at the
 * SAME HlJsMpIter - they're views into one in-flight parse.
 *
 * Lifetime: ref-counted. Each holder calls hl_mp_iter_ref on construction
 * and hl_mp_iter_unref on finalize. The last unref frees the meta copies
 * and the struct itself. The wrapper (KlHttpBodyReader) is owned by Keel and
 * outlives all of this.
 */
typedef struct HlJsMpIter {
    int           refs;        /* iter object + each live Part + each live Chunks */
    KlHttpBodyReader *wrapper;
    KlHttpBodyReader *inner;
    HlJS         *js;
    HlAllocator  *alloc;
    /* The request it reads: Keel frees the wrapper with the request (a
     * keep-alive reset, the connection's release), so every use first
     * checks the request's life (reference held) and that its connection
     * is the one being served. */
    HlReqLife    *life;
    KlHttpConn   *conn;
    KlHttpRequest *req;
#ifdef HL_ENABLE_WEB_REQUEST_STREAM
    int           raw;         /* raw transport chunks, not multipart events */
#endif

    int           done;        /* parser returned DONE */
    int           errored;     /* parser returned ERROR */
    int           in_part;     /* between PART_BEGIN..PART_END for the active part */
    unsigned      gen;         /* bumped at every PART_BEGIN: the current part's */

    /* Snapshot of the active Part's metadata. The borrowed pointers
     * returned by kl_http_multipart_next() are valid only until the next
     * mutation, so we copy bytes on PART_BEGIN. Cleared+rewritten on
     * each subsequent PART_BEGIN. */
    char         *name;          size_t name_len;
    char         *filename;      size_t filename_len;
    char         *content_type;  size_t content_type_len;
} HlJsMpIter;

/* Part view: opaque ID for the user, plus a pointer into iter for
 * reading meta + draining body via read() / chunks(). */
typedef struct {
    HlJsMpIter *iter;
    int         spent;          /* PART_END reached for this Part */
    /* Its read() was refused for size (#1014): the bytes read so far are
     * gone, so a later read() / chunks() would return the part's tail as
     * if it were the whole. Both refuse; the iterator skips the rest. */
    int         refused;
    /* The iterator's gen when this Part began (audit 9, the twin of Lua's
     * L5): a Part the iterator has moved past is not the current one, and
     * its read() / chunks() consumed the NEXT part's body. */
    unsigned    gen;
    /* Its metadata, snapshotted when the Part is made (audit 10): the
     * getters read the iterator's current part, so a Part kept past the
     * loop step reported the NEXT part's name / filename / contentType.
     * Strings (or null for filename / contentType). */
    JSValue     name, filename, content_type;
} HlJsMpPart;

/* What read() / chunks() of a Part the iterator has moved past raise (the
 * Lua twin's wording). */
#define MP_STALE_PART "req.multipart(): this part is no longer current " \
                      "(the iterator has moved to a later part)"
/* What read() / chunks() of a Part whose read() was refused raise. */
#define MP_REFUSED_PART "req.multipart(): this part's read() was refused " \
                        "for size; the iterator skips the rest of it"

/* Chunks-iter view: pumps PART_DATA events out of iter for one part.
 *
 * Note: we DON'T hold a pointer back to HlJsMpPart. Part could be GC'd
 * while Chunks is still alive (e.g. user stashed Chunks outside the
 * for-await loop), and the resulting use-after-free would be silent.
 * The chunks iterator stops on `ended` (set when PART_END / DONE was
 * observed for the part it was reading) or on `!iter->in_part` (the
 * outer for-await advanced past the part - see the Part-lifetime note
 * in the docstring at the top of this file).
 */
typedef struct {
    HlJsMpIter *iter;
    int         ended;          /* PART_END consumed; further next() = done */
    unsigned    gen;            /* its Part's gen (see HlJsMpPart) */
} HlJsMpChunks;

/* ── Continuation type ──────────────────────────────────────────────── */

/*
 * Custom continuation for the multipart pump. Implements HlAsyncCont so
 * dispatch can hl_js_async_cont_set_handler_promise on it, but the
 * resume function is our own - it pumps the parser, resolves the iter
 * promise, runs microtasks, and handles handler-promise transitions.
 */
typedef enum {
    MP_MODE_ITER = 0,    /* iter.next() awaiting next Part / done */
    MP_MODE_CHUNKS,      /* chunks.next() awaiting next chunk / part end */
    MP_MODE_READ,        /* part.read() awaiting full body of one part */
} MpMode;

typedef struct HlJsMpCont {
    HlAsyncCont   base;           /* resume = mp_js_pump */
    HlJsRunLink   link;           /* second: the HlJsContHead layout - this
                                   * run's handler promise and chain */
    HlJS         *js;
    HlAllocator  *alloc;
    JSValue       resolve;        /* of the iter.next/chunks.next/read Promise */
    JSValue       reject;
    /* That Promise, held: whether any code reacts to it decides whether the
     * run waits on this read (JS_PromiseIsHandled, hl_js_drop_unwaited_read). */
    JSValue       promise;
    KlHttpConn       *conn;
    KlHttpRequest    *req;        /* for kl_http_request_send_response at completion */
    HlJsMpIter   *iter;           /* not owned; ref-bumped at construction */
    MpMode        mode;
    /* MP_MODE_READ accumulator: grows as PART_DATA events arrive across
     * park-resume cycles. On the server allocator (no VM limit), so
     * read_buf_append holds it to the JS heap limit (audit 18). */
    char         *read_buf;
    size_t        read_len;
    size_t        read_cap;
    /* MP_MODE_CHUNKS state - the chunks iter (for ended-flag updates). */
    HlJsMpChunks *chunks;
    /* MP_MODE_READ state - the Part that owns this read pump (so we can
     * mark p->spent on completion). NOT used by MP_MODE_CHUNKS - see the
     * note on HlJsMpChunks. */
    HlJsMpPart   *part;
    /* The Part / Chunks object `part` / `chunks` belongs to, held while
     * parked: a temporary (part.chunks().next()) is otherwise finalized at
     * once, and arriving data then wrote into its freed state. */
    JSValue       owner;
    /* The handler's request life (shared/req_life.h), reference held. */
    HlReqLife    *life;
    int           parked;         /* counted in life->parked */
    int           holds;          /* took the connection (req_owner.h OP) */
} HlJsMpCont;

/* ── Helpers ────────────────────────────────────────────────────────── */

static void mp_drop_left_read(void *ctx);

/* The cont is (no longer) parked on the body reader. While it is, the
 * connection is in the body-reading state an attached async op's suspend
 * would overwrite (and vice versa): the async gate refuses one then. */
static void mp_cont_set_parked(HlJsMpCont *jc, int parked,
                               int (*how)(HlReqOwner *))
{
    if (jc->parked == parked) return;
    jc->parked = parked;
    if (!jc->life) return;
    if (parked) {
        jc->life->parked++;
        /* The read has the connection, as an op that suspends it does; 0
         * when another read is pending already (the park is then refused). */
        jc->holds = hl_owner_take_op(&jc->life->owner);
        if (jc->holds) {
            jc->life->read_holds = &jc->holds;
            jc->life->read_drop = mp_drop_left_read;
            jc->life->read_ctx = jc;
        }
        HL_OWNER_NOTE(&jc->life->owner, jc->holds ? "wait conn=1" : "wait conn=0");
        return;
    }
    if (jc->life->parked > 0) jc->life->parked--;
    if (jc->holds) {
        jc->holds = 0;
        jc->life->read_holds = NULL;
        jc->life->read_drop = NULL;
        jc->life->read_ctx = NULL;
        HL_OWNER_EXPECT(how(&jc->life->owner));
    }
}

static void hl_mp_iter_unref(HlJsMpIter *it);

static HlJsMpIter *hl_mp_iter_ref(HlJsMpIter *it)
{
    if (it) it->refs++;
    return it;
}

static void hl_mp_iter_clear_meta(HlJsMpIter *it)
{
    if (it->name)         { hl_alloc_free(it->alloc, it->name,         it->name_len);         it->name = NULL;         it->name_len = 0; }
    if (it->filename)     { hl_alloc_free(it->alloc, it->filename,     it->filename_len);     it->filename = NULL;     it->filename_len = 0; }
    if (it->content_type) { hl_alloc_free(it->alloc, it->content_type, it->content_type_len); it->content_type = NULL; it->content_type_len = 0; }
}

static void hl_mp_iter_unref(HlJsMpIter *it)
{
    if (!it) return;
    if (--it->refs > 0) return;
    hl_mp_iter_clear_meta(it);
    hl_req_life_release(it->life);
    hl_alloc_free(it->alloc, it, sizeof(*it));
}

/* NULL when the iterator may touch its body reader; otherwise why not. */
static const char *mp_unusable(const HlJsMpIter *it)
{
    if (!hl_req_life_live(it->life) ||
        (it->conn && it->js->active_conn != it->conn))
        return "req.multipart(): the request is over";
    /* Code of another run (audit 30): a handler that awaited a promise this
     * request's run settled. A read it parked would be this request's. */
    if (hl_js_run_foreign(it->js))
        return "req.multipart(): the body belongs to another request's run";
    return NULL;
}

static int body_park(HlJsMpIter *it, HlMultipartResumeFn fn, void *ctx)
{
#ifdef HL_ENABLE_WEB_REQUEST_STREAM
    if (it->raw) return hl_cap_raw_stream_park(it->wrapper, fn, ctx);
#endif
    return hl_cap_multipart_park(it->wrapper, fn, ctx);
}

static int body_state(HlJsMpIter *it)
{
#ifdef HL_ENABLE_WEB_REQUEST_STREAM
    if (it->raw) return hl_cap_raw_stream_state(it->wrapper);
#endif
    return hl_cap_multipart_state(it->wrapper);
}

static int hl_mp_iter_copy_meta(HlJsMpIter *it, const KlHttpMultipartPartMeta *meta)
{
    hl_mp_iter_clear_meta(it);
    if (meta->name && meta->name_len > 0) {
        it->name = hl_alloc_malloc(it->alloc, meta->name_len);
        if (!it->name) { it->errored = 1; return -1; }
        memcpy(it->name, meta->name, meta->name_len);
        it->name_len = meta->name_len;
    }
    if (meta->filename && meta->filename_len > 0) {
        it->filename = hl_alloc_malloc(it->alloc, meta->filename_len);
        if (!it->filename) { it->errored = 1; return -1; }
        memcpy(it->filename, meta->filename, meta->filename_len);
        it->filename_len = meta->filename_len;
    }
    if (meta->content_type && meta->content_type_len > 0) {
        it->content_type = hl_alloc_malloc(it->alloc, meta->content_type_len);
        if (!it->content_type) { it->errored = 1; return -1; }
        memcpy(it->content_type, meta->content_type, meta->content_type_len);
        it->content_type_len = meta->content_type_len;
    }
    return 0;
}

/* Grow the MP_MODE_READ accumulator to fit at least `add` more bytes.
 * Doubles capacity to amortize. Returns 0 on success, -1 on OOM, -2 when the
 * part would outgrow the VM heap limit, -3 when this VM's accumulators
 * together would. The accumulator is on the server allocator, which no VM
 * limit covers (nor the route's multipart caps, 0 = unlimited by default): a
 * part is held to max_heap_bytes - the size of the ArrayBuffer it becomes -
 * and its bytes are charged to the run by the caller, as Lua's
 * mp_part_acc_add does (audit 18). The cap is also on the SUM of every
 * accumulator of the VM (HlJS.mp_read_bytes): per part only, N slow uploads
 * held N x max_heap_bytes off the heap - 256 connections x 64 MB - where
 * Lua's accumulators all sit in its one VM heap (audit 19). */
static int read_buf_append(HlJsMpCont *jc, const char *data, size_t add)
{
    if (add == 0) return 0;
    if (jc->read_len + add > SIZE_MAX / 2) return -1;
    size_t limit = jc->js ? jc->js->max_heap_bytes : 0;
    if (limit && jc->read_len + add > limit) return -2;
    if (jc->read_len + add > jc->read_cap) {
        size_t new_cap = jc->read_cap ? jc->read_cap * 2 : 1024;
        while (new_cap < jc->read_len + add) {
            if (new_cap > SIZE_MAX / 2) return -1;
            new_cap *= 2;
        }
        if (limit && new_cap > limit) new_cap = limit;
        /* The other accumulators' capacity (this one's is replaced). */
        size_t others = jc->js ? jc->js->mp_read_bytes - jc->read_cap : 0;
        if (limit && others > limit - new_cap) {
            /* Grow to exactly what this part needs, if that fits. */
            new_cap = jc->read_len + add;
            if (others > limit - new_cap) return -3;
        }
        char *nb = hl_alloc_realloc(jc->alloc, jc->read_buf,
                                     jc->read_cap, new_cap);
        if (!nb) return -1;
        if (jc->js)
            jc->js->mp_read_bytes = others + new_cap;
        jc->read_buf = nb;
        jc->read_cap = new_cap;
    }
    memcpy(jc->read_buf + jc->read_len, data, add);
    jc->read_len += add;
    return 0;
}

/* Build a {value, done} iter-result object. Consumes `value`; a value that
 * is JS_EXCEPTION (its construction failed) stays the exception. */
static JSValue make_iter_result(JSContext *ctx, JSValue value, int done)
{
    if (JS_IsException(value)) return value;
    JSValue obj = JS_NewObject(ctx);
    if (JS_IsException(obj)) { JS_FreeValue(ctx, value); return obj; }
    JS_DefinePropertyValueStr(ctx, obj, "value", value, JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, obj, "done", JS_NewBool(ctx, done), JS_PROP_C_W_E);
    return obj;
}

/* Build a JS Error with message "multipart: ..." */
static JSValue make_mp_error(JSContext *ctx, const char *msg)
{
    JSValue err = JS_NewError(ctx);
    JS_DefinePropertyValueStr(ctx, err, "message",
        JS_NewString(ctx, msg),
        JS_PROP_C_W_E);
    return err;
}

/* ── Part / Chunks JS object construction ───────────────────────────── */

/*
 * Build a JS Part object wrapping the given iter. Caller-side state is
 * an HlJsMpPart on the JS object's opaque; the iter's refcount is
 * bumped here (released in the finalizer).
 */
static JSValue make_js_part(JSContext *ctx, HlJsMpIter *it)
{
    JSValue obj = JS_NewObjectClass(ctx, (int)hl_mp_part_class_id);
    if (JS_IsException(obj)) return obj;
    HlJsMpPart *p = hl_alloc_malloc(it->alloc, sizeof(*p));
    if (!p) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    p->iter = hl_mp_iter_ref(it);
    p->spent = 0;
    p->refused = 0;
    p->gen = it->gen;
    p->name = it->name ? JS_NewStringLen(ctx, it->name, it->name_len)
                       : JS_NewString(ctx, "");
    p->filename = it->filename
        ? JS_NewStringLen(ctx, it->filename, it->filename_len) : JS_NULL;
    p->content_type = it->content_type
        ? JS_NewStringLen(ctx, it->content_type, it->content_type_len)
        : JS_NULL;
    JS_SetOpaque(obj, p);   /* the finalizer frees what was made */
    if (JS_IsException(p->name) || JS_IsException(p->filename) ||
        JS_IsException(p->content_type)) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    return obj;
}

static JSValue make_js_chunks(JSContext *ctx, HlJsMpIter *it, unsigned gen)
{
    JSValue obj = JS_NewObjectClass(ctx, (int)hl_mp_chunks_class_id);
    if (JS_IsException(obj)) return obj;
    HlJsMpChunks *c = hl_alloc_malloc(it->alloc, sizeof(*c));
    if (!c) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    c->iter  = hl_mp_iter_ref(it);
    c->ended = 0;
    c->gen   = gen;
    JS_SetOpaque(obj, c);
    return obj;
}

/* ── Pump (the cont's resume + the park callback in one) ────────────── */

static void mp_js_pump(HlAsyncCont *self, void *driver);
static void mp_js_park_thunk(void *ctx, HlMultipartResumeReason reason);

/* set_handler_promise vtable slot for HlJsMpCont - wired into the
 * cont via jc->base.set_handler_promise = mp_js_cont_set_handler_promise_impl
 * at every alloc site. The public dispatcher in async.c dispatches
 * through this slot without needing to know the concrete cont type. */
static void mp_js_cont_set_handler_promise_impl(HlAsyncCont *self,
                                                  void *ctx_v,
                                                  void *promise_v)
{
    /* Joins the run like a standard continuation: a multipart read
     * awaited alongside another op (Promise.all) used to sit outside the
     * chain - resuming last, it held no handler promise and the request
     * was never answered. */
    hl_js_run_wire(hl_js_cont_link(self), (JSContext *)ctx_v,
                   *(JSValue *)promise_v, NULL);
}

/* Drive the parser; return either:
 *   { ready = 1, result = <JSValue to resolve with>, error = JS_UNDEFINED }
 *   { ready = 1, result = JS_UNDEFINED, error = <JSValue to reject with> }
 *   { ready = 0, ... } meaning NEED_DATA (caller should re-park)
 *
 * Each MpMode has its own pump.
 */
typedef struct { int ready; JSValue result; JSValue error; } PumpStep;

/* A step whose result or error could not be built (JS_NewArrayBufferCopy /
 * make_js_part / a chunk copy past the heap, a tripped charge) holds
 * JS_EXCEPTION: settle with the pending exception as the rejection, never
 * resolve with the exception value itself (audit 18). */
static PumpStep pump_settle(JSContext *ctx, PumpStep s)
{
    if (!s.ready) return s;
    if (JS_IsException(s.error)) {
        s.error = JS_GetException(ctx);
    } else if (JS_IsUndefined(s.error) && JS_IsException(s.result)) {
        s.result = JS_UNDEFINED;
        s.error = JS_GetException(ctx);
    }
    if (JS_IsUninitialized(s.error))   /* none was pending */
        s.error = make_mp_error(ctx, "multipart: out of memory");
    return s;
}

#ifdef HL_ENABLE_WEB_REQUEST_STREAM
static PumpStep pump_raw_step(JSContext *ctx, HlJsMpCont *jc)
{
    PumpStep s = {0, JS_UNDEFINED, JS_UNDEFINED};
    HlJsMpIter *it = jc->iter;
    int st = hl_cap_raw_stream_state(it->wrapper);
    if (st == 2 || st < 0) {
        s.ready = 1;
        s.error = make_mp_error(ctx, "request body: transport failed");
        return s;
    }
    const char *data = NULL;
    size_t len = 0;
    int have = hl_cap_raw_stream_peek(it->wrapper, &data, &len);
    if (have < 0) {
        s.ready = 1;
        s.error = make_mp_error(ctx, "request body: reader unavailable");
        return s;
    }
    if (have) {
        JSValue bytes = JS_NewArrayBufferCopy(ctx, (const uint8_t *)data, len);
        if (JS_IsException(bytes)) {
            s.ready = 1;
            s.error = bytes;
            return s;
        }
        /* Keel resumes later, after the copy; no callback can invalidate
         * the borrowed chunk while it is being copied. */
        (void)hl_cap_raw_stream_consume(it->wrapper);
        s.ready = 1;
        s.result = make_iter_result(ctx, bytes, 0);
        return s;
    }
    if (st == 1) {
        it->done = 1;
        s.ready = 1;
        s.result = make_iter_result(ctx, JS_UNDEFINED, 1);
    }
    return s;
}
#endif

static PumpStep pump_iter_step(JSContext *ctx, HlJsMpCont *jc)
{
#ifdef HL_ENABLE_WEB_REQUEST_STREAM
    if (jc->iter->raw) return pump_raw_step(ctx, jc);
#endif
    PumpStep s = {0, JS_UNDEFINED, JS_UNDEFINED};
    HlJsMpIter *it = jc->iter;

    for (;;) {
        if (it->errored) {
            s.ready = 1;
            s.error = make_mp_error(ctx, "multipart: parser error");
            return s;
        }
        if (it->done) {
            s.ready = 1;
            s.result = make_iter_result(ctx, JS_UNDEFINED, 1);
            return s;
        }

        KlHttpMultipartPartMeta meta;
        const char *data = NULL;
        size_t data_len = 0;
        KlHttpMultipartEvent ev = kl_http_multipart_next(it->inner, &meta,
                                                  &data, &data_len);
        switch (ev) {
        case KL_HTTP_MP_EVT_PART_BEGIN:
            if (hl_mp_iter_copy_meta(it, &meta) != 0) {
                s.ready = 1;
                s.error = make_mp_error(ctx, "multipart: out of memory");
                return s;
            }
            it->in_part = 1;
            it->gen++;
            s.ready = 1;
            s.result = make_iter_result(ctx, make_js_part(ctx, it), 0);
            return s;
        case KL_HTTP_MP_EVT_PART_DATA:
        case KL_HTTP_MP_EVT_PART_END:
            it->in_part = (ev == KL_HTTP_MP_EVT_PART_DATA) ? 1 : 0;
            continue; /* auto-drain when user didn't iterate chunks */
        case KL_HTTP_MP_EVT_DONE:
            it->done = 1;
            it->in_part = 0;
            s.ready = 1;
            s.result = make_iter_result(ctx, JS_UNDEFINED, 1);
            return s;
        case KL_HTTP_MP_EVT_NEED_DATA:
            return s; /* ready stays 0 */
        case KL_HTTP_MP_EVT_ERROR:
        default:
            it->errored = 1;
            s.ready = 1;
            s.error = make_mp_error(ctx, "multipart: parser error");
            return s;
        }
    }
}

static PumpStep pump_chunks_step(JSContext *ctx, HlJsMpCont *jc)
{
    PumpStep s = {0, JS_UNDEFINED, JS_UNDEFINED};
    HlJsMpIter *it = jc->iter;
    HlJsMpChunks *c = jc->chunks;

    if (c->ended || !it->in_part) {
        s.ready = 1;
        s.result = make_iter_result(ctx, JS_UNDEFINED, 1);
        return s;
    }

    for (;;) {
        if (it->errored) {
            s.ready = 1;
            s.error = make_mp_error(ctx, "multipart: parser error");
            return s;
        }

        KlHttpMultipartPartMeta meta;
        const char *data = NULL;
        size_t data_len = 0;
        KlHttpMultipartEvent ev = kl_http_multipart_next(it->inner, &meta,
                                                  &data, &data_len);
        switch (ev) {
        case KL_HTTP_MP_EVT_PART_DATA:
            if (data && data_len > 0) {
                /* Binary-safe: ArrayBuffer, not JS_NewStringLen (which
                 * validates UTF-8 and silently mangles binary data). */
                s.ready = 1;
                s.result = make_iter_result(ctx,
                    JS_NewArrayBufferCopy(ctx, (const uint8_t *)data,
                                            data_len), 0);
                return s;
            }
            continue;
        case KL_HTTP_MP_EVT_PART_END:
            it->in_part = 0;
            c->ended = 1;
            s.ready = 1;
            s.result = make_iter_result(ctx, JS_UNDEFINED, 1);
            return s;
        case KL_HTTP_MP_EVT_DONE:
            it->done = 1;
            it->in_part = 0;
            c->ended = 1;
            s.ready = 1;
            s.result = make_iter_result(ctx, JS_UNDEFINED, 1);
            return s;
        case KL_HTTP_MP_EVT_NEED_DATA:
            return s;
        case KL_HTTP_MP_EVT_ERROR:
        default:
            it->errored = 1;
            s.ready = 1;
            s.error = make_mp_error(ctx, "multipart: parser error");
            return s;
        }
    }
}

static PumpStep pump_read_step(JSContext *ctx, HlJsMpCont *jc)
{
    PumpStep s = {0, JS_UNDEFINED, JS_UNDEFINED};
    HlJsMpIter *it = jc->iter;
    HlJsMpPart *p = jc->part;

    if ((p && p->spent) || !it->in_part) {
        /* Already drained - return whatever we accumulated (likely empty). */
        s.ready = 1;
        s.result = JS_NewArrayBufferCopy(ctx,
            (const uint8_t *)(jc->read_buf ? jc->read_buf : ""),
            jc->read_len);
        return s;
    }

    for (;;) {
        if (it->errored) {
            s.ready = 1;
            s.error = make_mp_error(ctx, "multipart: parser error");
            return s;
        }

        KlHttpMultipartPartMeta meta;
        const char *data = NULL;
        size_t data_len = 0;
        KlHttpMultipartEvent ev = kl_http_multipart_next(it->inner, &meta,
                                                  &data, &data_len);
        switch (ev) {
        case KL_HTTP_MP_EVT_PART_DATA:
            if (data && data_len > 0) {
                /* Charged before the copy, 1 unit per 64 bytes (Lua's
                 * mp_part_acc_add rate); a trip leaves the interrupt
                 * pending, which pump_settle rejects with. */
                if (hl_js_budget_charge(ctx, hl_work_bulk_units(data_len))) {
                    it->errored = 1;
                    s.ready = 1;
                    s.error = JS_EXCEPTION;
                    return s;
                }
                int arc = read_buf_append(jc, data, data_len);
                if (arc == -2 || arc == -3) {
                    /* A size refusal is about this part, not the stream
                     * (#1014): the parser is intact, so the iterator's next
                     * step skips the rest of the part and the handler can
                     * read the body to its end before answering. Erroring
                     * the stream left it answering with the body in flight,
                     * past Keel's bounded drain: the close reset the
                     * connection and the client often lost the 413. The
                     * accumulator goes with the cont, which the caller
                     * destroys once the rejection is delivered. */
                    if (p) p->refused = 1;
                    s.ready = 1;
                    s.error = make_mp_error(ctx, arc == -2
                        ? "multipart: part is larger than the heap limit"
                        : "multipart: the parts being read are larger than "
                          "the heap limit together");
                    return s;
                }
                if (arc != 0) {
                    it->errored = 1;
                    s.ready = 1;
                    s.error = make_mp_error(ctx, "multipart: out of memory");
                    return s;
                }
            }
            continue;
        case KL_HTTP_MP_EVT_PART_END:
            it->in_part = 0;
            if (p) p->spent = 1;
            s.ready = 1;
            /* Binary-safe - ArrayBuffer. read() on a text field can be
             * decoded JS-side via `new TextDecoder().decode(buf)`. */
            s.result = JS_NewArrayBufferCopy(ctx,
                (const uint8_t *)(jc->read_buf ? jc->read_buf : ""),
                jc->read_len);
            return s;
        case KL_HTTP_MP_EVT_DONE:
            it->done = 1;
            it->in_part = 0;
            if (p) p->spent = 1;
            s.ready = 1;
            /* Binary-safe - ArrayBuffer. read() on a text field can be
             * decoded JS-side via `new TextDecoder().decode(buf)`. */
            s.result = JS_NewArrayBufferCopy(ctx,
                (const uint8_t *)(jc->read_buf ? jc->read_buf : ""),
                jc->read_len);
            return s;
        case KL_HTTP_MP_EVT_NEED_DATA:
            return s;
        case KL_HTTP_MP_EVT_ERROR:
        default:
            it->errored = 1;
            s.ready = 1;
            s.error = make_mp_error(ctx, "multipart: parser error");
            return s;
        }
    }
}

/*
 * The shared cont resume + park callback. Walks the appropriate per-mode
 * pump; if it needs more data, re-parks (cont survives). If it produced
 * a result, resolves / rejects the iter Promise, drains microtasks,
 * checks the outer handler Promise, then frees the cont.
 */
/* --vm-thread (cap/vm_thread.h): a multipart resume runs on the VM thread. */
static void mp_js_pump_impl(HlAsyncCont *self, void *driver);
static void mp_js_pump_entry(HlAsyncCont *self, void *driver)
{
#ifdef HL_ENABLE_WEB_REQUEST_STREAM
    HlJsMpCont *jc = (HlJsMpCont *)self;
    /* A raw-body continuation may start a Web Response stream. Its final
     * native holder must be completed at this Keel body-callback frame's
     * exit, as an ordinary async resume does. Multipart routes cannot open
     * response streams and retain their established path. */
    HlReqLife *fl = jc->iter && jc->iter->raw && jc->holds ? jc->life : NULL;
    if (fl) {
        HlJS *js = jc->js;
        hl_req_life_retain(fl);
        HlReqLife *saved = js->frame_life;
        int saved_kind = js->frame_dispatch;
        js->frame_life = fl;
        js->frame_dispatch = 0;
        mp_js_pump_impl(self, driver);
        js->frame_life = saved;
        js->frame_dispatch = saved_kind;
        hl_js_hold_frame_end(js, fl);
        hl_req_life_release(fl);
        return;
    }
#endif
    mp_js_pump_impl(self, driver);
}
typedef struct {
    HlAsyncCont *self;
    void *driver;
} mp_js_pump_vmt_args;
static void mp_js_pump_vmt_job(void *ud)
{
    mp_js_pump_vmt_args *a = (mp_js_pump_vmt_args *)ud;
    mp_js_pump_entry(a->self, a->driver);
}
static void mp_js_pump(HlAsyncCont *self, void *driver)
{
    HlVmThread *vmt = ((HlJsMpCont *)self)->js->base.vm_thread;
    if (vmt && !hl_vmt_on_vm_thread(vmt)) {
        mp_js_pump_vmt_args a = { self, driver };
        (void)hl_vmt_run(vmt, mp_js_pump_vmt_job, &a, NULL, NULL);
        return;
    }
    mp_js_pump_entry(self, driver);
}

static void mp_js_pump_impl(HlAsyncCont *self, void *driver)
{
    (void)driver;
    HlJsMpCont *jc = (HlJsMpCont *)self;
    HlJS *js = jc->js;
    JSContext *ctx = js->ctx;
    KlHttpConn *conn = jc->conn;

    /* The park fired: no longer parked (a re-park below parks again). */
    HlReqLife *frame_life = jc->holds ? jc->life : NULL;
    mp_cont_set_parked(jc, 0, hl_owner_op_resumed);

    /* An entry point: this resume's run gets a budget of its own - but it
     * is the run that parked, and keeps that run's tag (audit 30). An HTTP
     * handler's deadline: the request is being read. */
    hl_js_budget_arm_kind(js, HL_RUN_HTTP);
    hl_js_run_tag_enter(js, jc->link.run_tag);
    js->active_timer = NULL;
    hl_db_registry_guard_stale_txns(js->base.db_registry);   /* audit 6 M1 */

    /* Restore per-request context: a re-park, or a nested op, reads both
     * (left as it was, active_req named another request - or none). */
    js->active_conn = conn;
    js->frame_conn = js->active_conn;
    js->active_req  = jc->req;
    js->last_async_cont = NULL;   /* see hl_js_async_resume */
    /* The life with them, before the resolve below can run app code (a
     * `then` getter read from the iterator result): an op made with the
     * connection active and no life was unaccounted for (audit 8 H1). */
    js->active_life = jc->life;

    /* The run waited holding a transaction (rolled back then): fail it
     * without continuing the handler (hl_js_run_yield_check). */
    int aborted = (jc->link.once && jc->link.once->txn_held) ||
                  hl_js_run_tag_failed(js, jc->link.run_tag);   /* audit 31 */

    PumpStep s;
    if (aborted) {
        s.ready = 1;
        s.result = JS_UNDEFINED;
        s.error = JS_UNDEFINED;
    } else switch (jc->mode) {
    case MP_MODE_ITER:   s = pump_settle(ctx, pump_iter_step(ctx, jc));   break;
    case MP_MODE_CHUNKS: s = pump_settle(ctx, pump_chunks_step(ctx, jc)); break;
    case MP_MODE_READ:   s = pump_settle(ctx, pump_read_step(ctx, jc));   break;
    default:
        s.ready = 1;
        s.result = JS_UNDEFINED;
        s.error = make_mp_error(ctx, "multipart: internal pump mode error");
        break;
    }

    if (!s.ready) {
        /* Still NEED_DATA. Re-park; cont survives unchanged. (This runs from
         * the wrapper's own callback, which cleared its registration, and
         * the parser only asks for more while the body is still open.) The
         * run is waiting again: the next entry (another request, a timer)
         * must not find this request active - it suspended this connection,
         * or completed it, from its own ops. */
        js->active_conn = NULL;
        js->frame_conn = NULL;
        js->active_req  = NULL;
        js->active_life = NULL;
        /* Waiting again: not while holding a transaction (audit 6 M2). */
        hl_js_run_yield_check(js, jc->link.once, jc->link.run_tag);
        mp_cont_set_parked(jc, 1, NULL);
        if (body_park(jc->iter, mp_js_park_thunk, jc) != 0)
            mp_cont_set_parked(jc, 0, hl_owner_undo_op);
        return;
    }

    /* Resolve or reject the iter Promise */
    if (aborted) {
        /* resolve / reject are freed below, uncalled */
    } else if (!JS_IsUndefined(s.error)) {
        JSValue ret = JS_Call(ctx, jc->reject, JS_UNDEFINED, 1, &s.error);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, s.error);
    } else {
        JSValue ret = JS_Call(ctx, jc->resolve, JS_UNDEFINED, 1, &s.result);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, s.result);
    }
    JS_FreeValue(ctx, jc->resolve);
    JS_FreeValue(ctx, jc->reject);
    jc->resolve = JS_UNDEFINED;
    jc->reject  = JS_UNDEFINED;

    /* Drain microtasks - the for-await loop body runs here. */
    if (!aborted) {
        hl_js_run_jobs(js);
        /* The drain failed this run (it held a transaction across a wait,
         * hl_js_run_txn_hold_end): its later jobs were dropped, and it ends
         * here failed, as in hl_js_async_resume (audit 32). */
        if (hl_js_run_tag_failed(js, jc->link.run_tag)) {
            if (js->last_async_cont) {
                HlJsRunLink *nl =
                    hl_js_cont_link((HlAsyncCont *)js->last_async_cont);
                hl_js_run_wire(nl, ctx, jc->link.handler_promise,
                               jc->link.once);
                if (nl->once) nl->once->txn_held = 1;
                js->last_async_cont = NULL;
            }
            if (jc->link.once) jc->link.once->txn_held = 1;
            aborted = 1;
        }
    }
    js->active_life = NULL;

    /* Check outer handler-Promise state */
    JSPromiseStateEnum state = JS_PROMISE_PENDING;
    if (!JS_IsUndefined(jc->link.handler_promise))
        state = JS_PromiseState(ctx, jc->link.handler_promise);

    /* Over the instruction budget (now or earlier in the run): the handler's
     * promise never settles, so finish the run as failed - see
     * hl_js_async_resume. */
    hl_js_run_mark_tripped(js, jc->link.once);
    int tripped = js->budget_tripped ||
                  (jc->link.once && jc->link.once->tripped);
    if ((tripped || aborted) && state == JS_PROMISE_PENDING &&
        !JS_IsUndefined(jc->link.handler_promise))
        state = JS_PROMISE_REJECTED;
    int handler_pending = state == JS_PROMISE_PENDING &&
                          !JS_IsUndefined(jc->link.handler_promise);

    /* Done, but an op started in this resume still holds the connection:
     * it completes the run when it resumes (see hl_js_async_resume). */
    if ((state == JS_PROMISE_FULFILLED || state == JS_PROMISE_REJECTED) &&
        conn && hl_js_run_defer_to_holder(js, &jc->link, jc->life))
        state = JS_PROMISE_PENDING;

    /* Another continuation of this run already completed the handler. */
    if ((state == JS_PROMISE_FULFILLED || state == JS_PROMISE_REJECTED) &&
        !hl_js_run_claim(&jc->link)) {
        JS_FreeValue(ctx, jc->link.handler_promise);
        jc->link.handler_promise = JS_UNDEFINED;
        jc->conn = NULL;
        js->active_conn = NULL;
        js->frame_conn = NULL;
        js->active_req  = NULL;
        /* This resume's code ran too: it ends like every other way out of
         * the entry (audit 35 hardening, audit 36). */
        (void)hl_js_entry_end_txn_check(js);
        if (frame_life) (void)hl_owner_frame_sends(&frame_life->owner);
        self->destroy(self);
        return;
    }

    if (state == JS_PROMISE_FULFILLED || state == JS_PROMISE_REJECTED) {
        /* §3: the run's terminal. */
        (void)hl_req_life_commit(jc->life, state == JS_PROMISE_FULFILLED
                                 ? HL_REQ_COMPLETED : HL_REQ_FAILED, NULL);
        hl_req_life_kill(jc->life);   /* the handler is done with its request */
    }

    if (state == JS_PROMISE_FULFILLED) {
        JS_FreeValue(ctx, jc->link.handler_promise);
        jc->link.handler_promise = JS_UNDEFINED;
        jc->conn = NULL;
        js->async_pending = 0;
        js->active_conn = NULL;
        js->frame_conn = NULL;
        js->active_req = NULL;
        if (conn && hl_js_frame_may_send(js, conn, jc->life)) {
            /* This resume runs from the multipart body reader's on_data (not
             * kl_async_complete), so Hull drives the send, as an async
             * resume does: the entry's header snapshot goes (answered), any
             * stream ends, and kl_http_request_send_response transitions the
             * streaming-async conn to sending (Keel's write path flushes it).
             * Sent by hand, the snapshot stayed in res_bases (audit 17). */
            hl_js_http_resume_send(js, conn, jc->req);
        }
    } else if (state == JS_PROMISE_REJECTED) {
        const char *msg = NULL;
        /* (the life was killed above: the request's res is closed) */
        if (!tripped && !aborted) {   /* a tripped run can run no toString */
            /* The rejection's toString is app code, run after the drain
             * above: with no request active, and its jobs drained right
             * after - left queued they ran in the next entry's drain, with
             * that entry's request active (audit 9 M1). */
            js->active_conn = NULL;
            js->frame_conn = NULL;
            js->active_req  = NULL;
            JSValue err = JS_PromiseResult(ctx, jc->link.handler_promise);
            msg = JS_ToCString(ctx, err);
            JS_FreeValue(ctx, err);
            JS_FreeValue(ctx, JS_GetException(ctx));
            hl_js_run_jobs(js);
            js->last_async_cont = NULL;
        }
        /* Logged as the standard async-resume path logs it (async.c), so the
         * installed callback escapes it: the error can quote a field of the
         * remote request body, and fprintf wrote its ESC / CR / LF raw to the
         * operator's terminal and log (audit 34). */
        log_error("[hull:c] async js handler error: %s",
                msg ? msg : tripped ? hl_js_run_once_reason(js, jc->link.once)
                          : aborted ? "waited holding a database transaction"
                                    : "(unknown)");
        if (msg) JS_FreeCString(ctx, msg);
        JS_FreeValue(ctx, jc->link.handler_promise);
        jc->link.handler_promise = JS_UNDEFINED;
        jc->conn = NULL;
        js->async_pending = 0;
        js->active_conn = NULL;
        js->frame_conn = NULL;
        js->active_req = NULL;
        if (conn && hl_js_frame_may_send(js, conn, jc->life)) {
            /* The handler's own headers go (audit 10); the ones earlier
             * middleware set stay, from the entry's snapshot - a plain
             * hl_res_error_reset dropped them too (audit 17). */
            hl_js_http_resume_error_limit(js, conn, jc->req,
                hl_js_run_once_hit_limit(js, jc->link.once));
        }
    } else if (!JS_IsUndefined(jc->link.handler_promise)) {
        /* PENDING - handler awaited again. A new cont was created
         * during the microtask drain; transfer the handler-Promise
         * via the cont's vtable (could be HlJsMpCont or the standard
         * HlJsAsyncCont - the slot dispatches to the right setter). */
        HlJsRunOnce *run = jc->link.once;
        int rewired = 0;
        /* The only continuation this pump's drain made is a body read no
         * code reacts to: the run does not wait on it (D1a O20, review L1).
         * Dropped, the run waits only on a promise Hull does not drive. */
        int dropped_unwaited = js->last_async_cont && jc->life &&
            hl_js_drop_unwaited_read(js, jc->life, run, 1);
        if (js->last_async_cont) {
            HlJsRunLink *nl = hl_js_cont_link((HlAsyncCont *)js->last_async_cont);
            hl_js_run_wire(nl, ctx, jc->link.handler_promise, jc->link.once);
            if (!run) run = nl->once;
            js->last_async_cont = NULL;
            rewired = 1;
        }
        /* Waiting again - on a new op or one made earlier (audit 8 M7): not
         * holding a transaction. A run deferred to its holder has settled. */
        if (handler_pending)
            hl_js_run_yield_check(js, run, jc->link.run_tag);
        /* Waiting on a promise Hull does not drive (`await gate` after the
         * multipart loop): no op holds the connection, no read is parked on
         * it, and no continuation was wired - nothing is left that will
         * answer it. A multipart request's connection stays streaming until
         * Hull sends, so it was held until the client gave up, and the res
         * stayed live for the handler to write into once the promise
         * settled, by then inside another entry, into a connection that may
         * serve another client (audit 20). End it as hl_js_async_resume
         * does, and answer it: the handler never finished its response.
         * (An op cannot be in flight here unheld: a read refuses to park
         * while one is attached, and an op refuses to start while a read
         * is parked - hl_js_async_gate.) */
        if (handler_pending && conn && !rewired && jc->life &&
            hl_req_life_live(jc->life) && jc->life->owner == HL_OWNER_FREE &&
            jc->life->parked == 0 && jc->life->attached == 0) {
            /* §3: none of the run's code runs once it is over. */
            hl_req_life_kill(jc->life);
            if (run) run->done = 1;
            /* A run the wait check above failed (it held a transaction
             * across this wait) is never answered as its code left it
             * (audits 32 / 33; review F1): the 500 below, as the dispatch
             * frame answers the same case. */
            int failed = (run && run->txn_held) ||
                         hl_js_run_tag_failed(js, jc->link.run_tag);
            if (dropped_unwaited && !failed) {
                /* The handler's run is over by D1a's rule: it is answered
                 * as it left its response (frame_end, FREE: send). */
                log_warn("[hull:c] multipart handler awaits a promise Hull "
                         "does not drive and left a body read nothing waits "
                         "on; the request ends now");
                if (hl_js_frame_may_send(js, conn, jc->life))
                    hl_js_http_resume_send(js, conn, jc->req);
            } else {
                log_warn("[hull:c] multipart handler awaits a promise Hull "
                         "does not drive; the request ends now with a 500");
                if (hl_js_frame_may_send(js, conn, jc->life))
                    hl_js_http_resume_error(js, conn, jc->req);
            }
        }
        JS_FreeValue(ctx, jc->link.handler_promise);
        jc->link.handler_promise = JS_UNDEFINED;
        jc->conn = NULL;
    }

    /* Every way out: the run is waiting, or over. Left set (a park whose
     * handler promise was never wired takes none of the branches above),
     * the next entry found this request active, and an op it made suspended
     * this connection; a continuation it made chained into this run. */
    js->active_conn = NULL;
    js->frame_conn = NULL;
    js->active_req  = NULL;
    js->last_async_cont = NULL;
    /* Roll back a transaction left open (audit 6 M1) - after the re-wait's
     * hl_js_run_yield_check above, which must see it first (audit 6 M2). */
    (void)hl_js_entry_end_txn_check(js);   /* audit 6 M1, audit 35 */

    /* Done. Free the cont. */
    if (frame_life) (void)hl_owner_frame_sends(&frame_life->owner);
    self->destroy(self);
}

int hl_js_drop_unwaited_read(HlJS *js, HlReqLife *life,
                             const HlJsRunOnce *run, int in_pump)
{
    HlAsyncCont *c = (HlAsyncCont *)js->last_async_cont;
    if (!c || !life || c->resume != mp_js_pump)
        return 0;
    HlJsMpCont *jc = (HlJsMpCont *)c;
    if (jc->link.unwired_prev || jc->life != life || !jc->holds || !jc->parked)
        return 0;
    if (in_pump && (!run || run->refs != 1 || run->hold))
        return 0;
    /* Only "never handled" is trusted: a handled promise may or may not
     * still have a waiter, and keeps the wait (docs/quickjs_patches.md 0013). */
    if (JS_PromiseIsHandled(js->ctx, jc->promise) != 0)
        return 0;
    return hl_js_drop_left_read(life);
}

static void mp_js_park_thunk(void *ctx, HlMultipartResumeReason reason)
{
    HlAsyncCont *cont = (HlAsyncCont *)ctx;
    if (!cont) return;
    if (reason == HL_MP_RESUME_CANCEL) {
        /* The reader is being destroyed with the connection: the handler
         * never resumes. Release the continuation (cancel ends the life). */
        cont->cancel(cont);
        cont->destroy(cont);
        return;
    }
    if (cont->resume) cont->resume(cont, NULL);
}

static void mp_js_cont_cancel(HlAsyncCont *self)
{
    HlJsMpCont *jc = (HlJsMpCont *)self;
    JSContext *ctx = jc->js->ctx;
    if (!JS_IsUndefined(jc->resolve))         { JS_FreeValue(ctx, jc->resolve);         jc->resolve = JS_UNDEFINED; }
    if (!JS_IsUndefined(jc->reject))          { JS_FreeValue(ctx, jc->reject);          jc->reject  = JS_UNDEFINED; }
    if (!JS_IsUndefined(jc->link.handler_promise)) { JS_FreeValue(ctx, jc->link.handler_promise); jc->link.handler_promise = JS_UNDEFINED; }
    if (jc->js->active_conn == jc->conn) {
        jc->js->active_conn = NULL;
        jc->js->frame_conn = NULL;
        jc->js->active_req  = NULL;
    }
    /* ...and the snapshot its 500 would have kept (audit 12). */
    hl_res_base_forget_conn(&jc->js->res_bases, jc->conn);
    jc->conn = NULL;
    mp_cont_set_parked(jc, 0, hl_owner_gone);
    hl_js_req_commit_hangup(jc->js, jc->life);   /* §3: the client hung up */
    hl_req_life_kill(jc->life);   /* the connection, and its request, are gone */
}

/* life->read_drop: the run ended and left this read parked (read_left), so
 * nothing will ever take its result. Unregistered from the body reader -
 * left there, a later chunk resumed it and ran app code with the request's
 * connection active while it answered, or served the next request
 * (ResponseOwner.tla FrameEnd: linked' = None) - and freed. Its promise stays
 * pending, as a read nobody awaits. */
static void mp_drop_left_read(void *ctx)
{
    HlJsMpCont *jc = (HlJsMpCont *)ctx;
    if (jc->iter && jc->iter->wrapper)
        (void)body_park(jc->iter, NULL, NULL);
    JSContext *jctx = jc->js->ctx;
    if (!JS_IsUndefined(jc->resolve)) { JS_FreeValue(jctx, jc->resolve); jc->resolve = JS_UNDEFINED; }
    if (!JS_IsUndefined(jc->reject))  { JS_FreeValue(jctx, jc->reject);  jc->reject  = JS_UNDEFINED; }
    if (!JS_IsUndefined(jc->link.handler_promise)) {
        JS_FreeValue(jctx, jc->link.handler_promise);
        jc->link.handler_promise = JS_UNDEFINED;
    }
    jc->conn = NULL;
    jc->base.destroy(&jc->base);
}

static void mp_js_cont_destroy(HlAsyncCont *self)
{
    HlJsMpCont *jc = (HlJsMpCont *)self;
    if (jc->read_buf) {
        hl_alloc_free(jc->alloc, jc->read_buf, jc->read_cap);
        if (jc->js && jc->js->mp_read_bytes >= jc->read_cap)
            jc->js->mp_read_bytes -= jc->read_cap;
        jc->read_buf = NULL;
        jc->read_cap = 0;
        jc->read_len = 0;
    }
    if (jc->iter) {
        hl_mp_iter_unref(jc->iter);
        jc->iter = NULL;
    }
    if (jc->js && jc->js->ctx) {
        JS_FreeValue(jc->js->ctx, jc->owner);
        JS_FreeValue(jc->js->ctx, jc->promise);
    }
    mp_cont_set_parked(jc, 0, hl_owner_undo_op);
    hl_req_life_release(jc->life);
    jc->life = NULL;
    /* Never leave dispatch a pointer to a freed continuation (and keep the
     * run's chain). */
    if (jc->js && jc->js->last_async_cont == jc)
        jc->js->last_async_cont = jc->link.unwired_prev
            ? (void *)((char *)jc->link.unwired_prev - offsetof(HlJsContHead, link))
            : NULL;
    hl_js_run_unlink(&jc->link, jc->js ? jc->js->ctx : NULL);
    HL_LC_ADD(mp_conts, -1);
    hl_alloc_free(jc->alloc, jc, sizeof(*jc));
}

/*
 * Allocate + wire a pending cont. Stashes resolve/reject from the iter
 * Promise capability, parks the cont's resume on the body wrapper, sets
 * c->state, and side-effect-sets js->last_async_cont so dispatch can
 * attach the outer handler Promise.
 *
 * Caller owns nothing afterwards - the cont takes ownership of resolve
 * and reject; on failure paths the caller is responsible for freeing
 * those + the promise capability themselves before returning.
 */
/* Why a park cannot be made (NULL: it can). Shared by every park site. */
static const char *mp_park_refusal(HlJsMpIter *it)
{
    const char *bad = mp_unusable(it);
    if (bad) return bad;
    if (!it->js->active_conn)
        return "req.multipart(): no active connection (streaming routes "
               "require a live server)";
    /* The connection is active but not as a request's run (app code a
     * resolve or a property write ran): nothing would account for the park
     * (audit 8 H1). */
    if (!it->js->active_life)
        return "req.multipart(): no request is active here";
    if (it->js->in_middleware)
        return "req.multipart(): cannot wait for the request body in "
               "middleware (middleware is synchronous)";
    /* Parking sets the connection reading the body. An attached async op on
     * it (hull.sleep, db.async, http.fetch, ...) has it suspended - or, in
     * that op's own resume, about to be sent: Keel re-arms no read there,
     * and the upload stalled until the body timeout, then the handler was
     * cancelled. Refused with an error instead. */
    if (it->js->active_life->attached > 0)   /* active_life: checked above */
        return "req.multipart(): cannot wait for more of the request body "
               "while an async operation on this request is in flight or "
               "has just resumed (read the body before awaiting hull.sleep / "
               "db.async / http.fetch, or after the multipart loop)";
    /* The parser wants more, but none can come: parked, the callback fired
     * inline and resumed the handler from inside this call. */
    int st = body_state(it);
    if (st == 1) return "req.multipart(): the request body ended inside a part";
    if (st != 0) return "req.multipart(): reading the request body failed";
    return NULL;
}

static int mp_js_park(JSContext *ctx, HlJsMpIter *it, MpMode mode,
                       HlJsMpPart *part, HlJsMpChunks *chunks,
                       JSValueConst owner, JSValueConst promise,
                       JSValue resolve, JSValue reject, const char **why)
{
    HlJS *js = it->js;
    *why = mp_park_refusal(it);
    if (*why) return -1;
    KlHttpConn *conn = js->active_conn;

    HlJsMpCont *jc = hl_alloc_malloc(it->alloc, sizeof(*jc));
    if (!jc) return -1;
    HL_LC_ADD(mp_conts, 1);
    memset(jc, 0, sizeof(*jc));   /* a refused park destroys it before the push */

    jc->base.resume              = mp_js_pump;
    jc->base.cancel              = mp_js_cont_cancel;
    jc->base.destroy             = mp_js_cont_destroy;
    jc->base.set_handler_promise = mp_js_cont_set_handler_promise_impl;
    jc->js              = js;
    jc->alloc           = it->alloc;
    jc->resolve         = resolve;
    jc->reject          = reject;
    jc->promise         = JS_DupValue(ctx, promise);
    jc->link.handler_promise = JS_UNDEFINED;
    jc->conn            = conn;
    jc->req             = it->req;
    jc->iter            = hl_mp_iter_ref(it);
    jc->mode            = mode;
    jc->read_buf        = NULL;
    jc->read_len        = 0;
    jc->read_cap        = 0;
    jc->chunks          = chunks;
    jc->part            = part;
    jc->owner           = JS_DupValue(ctx, owner);
    jc->life            = js->active_life;
    hl_req_life_retain(jc->life);

    mp_cont_set_parked(jc, 1, NULL);   /* before: a park can fire inline */
    int prc = body_park(it, mp_js_park_thunk, jc);
    if (prc != 0) {
        jc->resolve = jc->reject = JS_UNDEFINED;   /* the caller frees them */
        jc->base.destroy(&jc->base);
        *why = prc == -2 ? "req.multipart(): a read is already pending"
                         : "req.multipart(): body reader is not multipart";
        return -1;
    }
    /* Keel 3.x streaming-async: park and keep reading the request body; Keel
     * re-enters via the body reader's on_data. Replaces the pre-3.0 internal
     * conn->state = KL_HTTP_CONN_READING_BODY (kl_http_request_await_body is the
     * public "park, keep reading" call added in 3.0.0-rc.2). A refusal (-1,
     * nothing changed: keel_calls.h) means no on_data will come, so the park
     * is undone and the read fails instead of waiting for ever. The park did
     * not fire inline: the stream state was checked above. */
    if (hl_kl_await_body(it->req) != 0) {
        (void)body_park(it, NULL, NULL);
        jc->resolve = jc->reject = JS_UNDEFINED;   /* the caller frees them */
        jc->base.destroy(&jc->base);
        *why = "req.multipart(): the server refused to read more of the request body";
        return -1;
    }
    /* Side-effect so dispatch picks up the cont for handler_promise wiring
     * (only once it is really parked), chained into the run. */
    hl_js_run_push(js, &jc->base);
    (void)ctx;
    return 0;
}

/*
 * Carries the seed pump's output if it produced an event, or signals
 * "pending" so the caller knows it must park (with an already-allocated
 * cont and Promise).
 *
 * Usage pattern: every iter.next() / chunks.next() / read() entry point
 * first calls a seed pump synchronously. If ready, return resolved/
 * rejected Promise immediately (no cont). If not ready, allocate the
 * Promise + park as described above.
 */

/* ── iter.next() / chunks.next() / part.read() ──────────────────────── */

/* Build a resolved Promise wrapping `value`. Consumes `value`.
 *
 * QuickJS doesn't expose a direct "make an already-resolved Promise"
 * primitive, so we go through Promise.resolve on the global Promise
 * constructor. Used by the synchronous fast path of iter.next() /
 * chunks.next() - when the parser already has an event queued, the
 * for-await receiver doesn't need to wait. */
static JSValue resolve_with(JSContext *ctx, JSValue value)
{
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue Promise = JS_GetPropertyStr(ctx, global, "Promise");
    JS_FreeValue(ctx, global);
    JSValue fn = JS_GetPropertyStr(ctx, Promise, "resolve");
    JSValue ret = JS_Call(ctx, fn, Promise, 1, &value);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, Promise);
    JS_FreeValue(ctx, value);
    return ret;
}

static JSValue reject_with(JSContext *ctx, JSValue err)
{
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue Promise = JS_GetPropertyStr(ctx, global, "Promise");
    JS_FreeValue(ctx, global);
    JSValue fn = JS_GetPropertyStr(ctx, Promise, "reject");
    JSValue ret = JS_Call(ctx, fn, Promise, 1, &err);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, Promise);
    JS_FreeValue(ctx, err);
    return ret;
}

static JSValue js_iter_next(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJsMpIter *it = JS_GetOpaque2(ctx, this_val, hl_mp_iter_class_id);
    if (!it) return JS_EXCEPTION;
    const char *bad = mp_unusable(it);
    if (bad) return JS_ThrowInternalError(ctx, "%s", bad);

    /* Stage a temporary cont struct on the stack to share the pump impl.
     * If the seed call returns ready, we don't allocate the heap cont. */
    HlJsMpCont stage;
    memset(&stage, 0, sizeof(stage));
    stage.js              = it->js;
    stage.alloc           = it->alloc;
    stage.resolve         = JS_UNDEFINED;
    stage.reject          = JS_UNDEFINED;
    stage.link.handler_promise = JS_UNDEFINED;
    stage.conn            = it->js->active_conn;
    stage.iter            = it; /* not refcounted - stage is stack only */
    stage.mode            = MP_MODE_ITER;

    PumpStep s = pump_settle(ctx, pump_iter_step(ctx, &stage));
    if (s.ready) {
        if (!JS_IsUndefined(s.error)) return reject_with(ctx, s.error);
        return resolve_with(ctx, s.result);
    }

    /* Need data - allocate the real cont + Promise + park */
    if (hl_js_db_refuse_wait(ctx, "a multipart body read")) return JS_EXCEPTION;
    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) return JS_EXCEPTION;
    const char *why = NULL;
    if (mp_js_park(ctx, it, MP_MODE_ITER, NULL, NULL, JS_UNDEFINED, promise,
                    resolving[0], resolving[1], &why) != 0) {
        JS_FreeValue(ctx, resolving[0]);
        JS_FreeValue(ctx, resolving[1]);
        JS_FreeValue(ctx, promise);
        return JS_ThrowInternalError(ctx, "%s", why);
    }
    return promise;
}

/* iter[Symbol.asyncIterator]() returns the iter itself. */
static JSValue js_iter_async_iterator(JSContext *ctx, JSValueConst this_val,
                                       int argc, JSValueConst *argv)
{
    (void)ctx; (void)argc; (void)argv;
    return JS_DupValue(ctx, this_val);
}

/* part.read() - returns a Promise<ArrayBuffer> over the full part body. */
static JSValue js_part_read(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJsMpPart *p = JS_GetOpaque2(ctx, this_val, hl_mp_part_class_id);
    if (!p) return JS_EXCEPTION;
    HlJsMpIter *it = p->iter;
    const char *bad = mp_unusable(it);
    if (bad) return JS_ThrowInternalError(ctx, "%s", bad);
    if (!p->spent && p->gen != it->gen)
        return JS_ThrowInternalError(ctx, "%s", MP_STALE_PART);
    if (p->refused)
        return JS_ThrowInternalError(ctx, "%s", MP_REFUSED_PART);

    /* An empty ArrayBuffer, as every other read() resolves (audit 44: an
     * empty string). */
    if (p->spent || !it->in_part) {
        JSValue empty = JS_NewArrayBufferCopy(ctx, (const uint8_t *)"", 0);
        if (JS_IsException(empty)) return empty;
        return resolve_with(ctx, empty);
    }

    /* Allocate a real cont upfront - read() accumulates across yields,
     * so the staging-on-stack trick doesn't help. */
    if (hl_js_db_refuse_wait(ctx, "part.read()")) return JS_EXCEPTION;
    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) return JS_EXCEPTION;

    HlJsMpCont *jc = hl_alloc_malloc(it->alloc, sizeof(*jc));
    if (!jc) {
        JS_FreeValue(ctx, resolving[0]);
        JS_FreeValue(ctx, resolving[1]);
        JS_FreeValue(ctx, promise);
        return JS_ThrowOutOfMemory(ctx);
    }
    HL_LC_ADD(mp_conts, 1);
    memset(jc, 0, sizeof(*jc));
    jc->base.resume              = mp_js_pump;
    jc->base.cancel              = mp_js_cont_cancel;
    jc->base.destroy             = mp_js_cont_destroy;
    jc->base.set_handler_promise = mp_js_cont_set_handler_promise_impl;
    jc->js              = it->js;
    jc->alloc           = it->alloc;
    jc->resolve         = resolving[0];
    jc->reject          = resolving[1];
    jc->promise         = JS_DupValue(ctx, promise);
    jc->link.handler_promise = JS_UNDEFINED;
    jc->conn            = it->js->active_conn;
    jc->req             = it->req;
    jc->iter            = hl_mp_iter_ref(it);
    jc->mode            = MP_MODE_READ;
    jc->part            = p;
    jc->owner           = JS_DupValue(ctx, this_val);
    jc->life            = it->js->active_life;
    hl_req_life_retain(jc->life);

    /* Run the first pump synchronously; if it completes with no NEED_DATA,
     * resolve immediately and skip the park dance. */
    PumpStep s = pump_settle(ctx, pump_read_step(ctx, jc));
    if (s.ready) {
        if (!JS_IsUndefined(s.error)) {
            JSValue r = JS_Call(ctx, jc->reject, JS_UNDEFINED, 1, &s.error);
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, s.error);
        } else {
            JSValue r = JS_Call(ctx, jc->resolve, JS_UNDEFINED, 1, &s.result);
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, s.result);
        }
        JS_FreeValue(ctx, jc->resolve); jc->resolve = JS_UNDEFINED;
        JS_FreeValue(ctx, jc->reject);  jc->reject  = JS_UNDEFINED;
        jc->base.destroy(&jc->base);
        return promise;
    }

    /* Not ready - park */
    const char *why = mp_park_refusal(it);
    if (!why) mp_cont_set_parked(jc, 1, NULL);   /* before: a park can fire inline */
    int prc = why ? -1 : hl_cap_multipart_park(it->wrapper, mp_js_park_thunk, jc);
    if (prc != 0) {
        if (!why)
            why = prc == -2 ? "req.multipart(): a read is already pending"
                            : "req.multipart(): body reader is not multipart";
        JS_FreeValue(ctx, jc->resolve); jc->resolve = JS_UNDEFINED;
        JS_FreeValue(ctx, jc->reject);  jc->reject  = JS_UNDEFINED;
        jc->base.destroy(&jc->base);
        JS_FreeValue(ctx, promise);
        return JS_ThrowInternalError(ctx, "%s", why);
    }
    /* Keel 3.x streaming-async: park and keep reading the request body; Keel
     * re-enters via the body reader's on_data (public kl_http_request_await_body,
     * added in 3.0.0-rc.2, replaces the pre-3.0 internal conn->state write).
     * A refusal undoes the park and fails the read (as at the other park). */
    if (hl_kl_await_body(it->req) != 0) {
        (void)hl_cap_multipart_park(it->wrapper, NULL, NULL);
        JS_FreeValue(ctx, jc->resolve); jc->resolve = JS_UNDEFINED;
        JS_FreeValue(ctx, jc->reject);  jc->reject  = JS_UNDEFINED;
        jc->base.destroy(&jc->base);
        JS_FreeValue(ctx, promise);
        return JS_ThrowInternalError(ctx, "%s", "req.multipart(): the server refused to read more of the request body");
    }
    hl_js_run_push(it->js, &jc->base);
    return promise;
}

/* chunks.next() - returns a Promise<{value, done}>. */
static JSValue js_chunks_next(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJsMpChunks *c = JS_GetOpaque2(ctx, this_val, hl_mp_chunks_class_id);
    if (!c) return JS_EXCEPTION;
    HlJsMpIter *it = c->iter;
    const char *bad = mp_unusable(it);
    if (bad) return JS_ThrowInternalError(ctx, "%s", bad);
    if (!c->ended && c->gen != it->gen)
        return JS_ThrowInternalError(ctx, "%s", MP_STALE_PART);

    HlJsMpCont stage;
    memset(&stage, 0, sizeof(stage));
    stage.js     = it->js;
    stage.alloc  = it->alloc;
    stage.iter   = it;
    stage.mode   = MP_MODE_CHUNKS;
    stage.chunks = c;
    stage.resolve = stage.reject = stage.link.handler_promise = JS_UNDEFINED;
    stage.conn   = it->js->active_conn;

    PumpStep s = pump_settle(ctx, pump_chunks_step(ctx, &stage));
    if (s.ready) {
        if (!JS_IsUndefined(s.error)) return reject_with(ctx, s.error);
        return resolve_with(ctx, s.result);
    }

    if (hl_js_db_refuse_wait(ctx, "a multipart body read")) return JS_EXCEPTION;
    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) return JS_EXCEPTION;
    const char *why = NULL;
    if (mp_js_park(ctx, it, MP_MODE_CHUNKS, NULL, c, this_val, promise,
                    resolving[0], resolving[1], &why) != 0) {
        JS_FreeValue(ctx, resolving[0]);
        JS_FreeValue(ctx, resolving[1]);
        JS_FreeValue(ctx, promise);
        return JS_ThrowInternalError(ctx, "%s", why);
    }
    return promise;
}

/* chunks[Symbol.asyncIterator]() returns itself. */
static JSValue js_chunks_async_iterator(JSContext *ctx, JSValueConst this_val,
                                         int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    return JS_DupValue(ctx, this_val);
}

/* part.chunks() returns a chunks-iter. Accepts an optional advisory
 * min-bytes hint (currently ignored - see Lua side comment). */
static JSValue js_part_chunks(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    HlJsMpPart *p = JS_GetOpaque2(ctx, this_val, hl_mp_part_class_id);
    if (!p) return JS_EXCEPTION;
    if (argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        int64_t hint;
        if (JS_ToInt64(ctx, &hint, argv[0]) != 0) return JS_EXCEPTION;
    }
    if (!p->spent && p->gen != p->iter->gen)
        return JS_ThrowInternalError(ctx, "%s", MP_STALE_PART);
    if (p->refused)
        return JS_ThrowInternalError(ctx, "%s", MP_REFUSED_PART);
    JSValue obj = make_js_chunks(ctx, p->iter, p->gen);
    if (p->spent && !JS_IsException(obj)) {
        /* A drained part's chunks are done, whatever the iterator does next. */
        HlJsMpChunks *c = JS_GetOpaque(obj, hl_mp_chunks_class_id);
        if (c) c->ended = 1;
    }
    return obj;
}

/* Part getters: name / filename / contentType */
static JSValue js_part_get_name(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJsMpPart *p = JS_GetOpaque2(ctx, this_val, hl_mp_part_class_id);
    if (!p) return JS_EXCEPTION;
    return JS_DupValue(ctx, p->name);   /* this part's, snapshotted */
}

static JSValue js_part_get_filename(JSContext *ctx, JSValueConst this_val,
                                     int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJsMpPart *p = JS_GetOpaque2(ctx, this_val, hl_mp_part_class_id);
    if (!p) return JS_EXCEPTION;
    return JS_DupValue(ctx, p->filename);
}

static JSValue js_part_get_content_type(JSContext *ctx, JSValueConst this_val,
                                         int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJsMpPart *p = JS_GetOpaque2(ctx, this_val, hl_mp_part_class_id);
    if (!p) return JS_EXCEPTION;
    return JS_DupValue(ctx, p->content_type);
}

/* ── Finalizers ─────────────────────────────────────────────────────── */

static void js_iter_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    HlJsMpIter *it = JS_GetOpaque(val, hl_mp_iter_class_id);
    if (it) hl_mp_iter_unref(it);
}

static void js_part_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    HlJsMpPart *p = JS_GetOpaque(val, hl_mp_part_class_id);
    if (!p) return;
    JS_FreeValueRT(rt, p->name);
    JS_FreeValueRT(rt, p->filename);
    JS_FreeValueRT(rt, p->content_type);
    HlAllocator *a = p->iter->alloc;
    hl_mp_iter_unref(p->iter);
    hl_alloc_free(a, p, sizeof(*p));
}

static void js_chunks_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    HlJsMpChunks *c = JS_GetOpaque(val, hl_mp_chunks_class_id);
    if (!c) return;
    HlAllocator *a = c->iter->alloc;
    hl_mp_iter_unref(c->iter);
    hl_alloc_free(a, c, sizeof(*c));
}

static const JSClassDef js_iter_class   = { "MultipartIter",   .finalizer = js_iter_finalizer };
static const JSClassDef js_part_class   = { "MultipartPart",   .finalizer = js_part_finalizer };
static const JSClassDef js_chunks_class = { "MultipartChunks", .finalizer = js_chunks_finalizer };

/* ── req.multipart() entry point ─────────────────────────────────────── */

/* What req.multipart() is bound to: the request's body reader, its life
 * (reference held) and its connection. It used to carry the reader's
 * address as a number - kept by the closure past the request, which Keel
 * then freed under it. */
typedef struct {
    KlHttpBodyReader *wrapper;
    HlReqLife        *life;
    KlHttpConn       *conn;
    KlHttpRequest    *req;
#ifdef HL_ENABLE_WEB_REQUEST_STREAM
    int raw;
    int iter_created;
#endif
} HlJsMpOwner;

static JSClassID hl_mp_owner_class_id;

static void js_mp_owner_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    HlJsMpOwner *o = JS_GetOpaque(val, hl_mp_owner_class_id);
    if (!o) return;
    hl_req_life_release(o->life);
    free(o);
}

static const JSClassDef js_mp_owner_class = {
    "MultipartOwner", .finalizer = js_mp_owner_finalizer
};

static JSValue js_req_multipart(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv,
                                 int magic, JSValueConst *func_data)
{
    (void)this_val; (void)argc; (void)argv; (void)magic;

    HlJsMpOwner *o = JS_GetOpaque(func_data[0], hl_mp_owner_class_id);
    if (!o || !o->wrapper)
        return JS_ThrowInternalError(ctx, "req.multipart(): no body reader");

    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js) return JS_ThrowInternalError(ctx,
        "req.multipart(): no JS runtime context");

    if (!hl_req_life_live(o->life) || (o->conn && js->active_conn != o->conn))
        return JS_ThrowInternalError(ctx, "req.multipart(): the request is over");

    KlHttpBodyReader *inner = hl_cap_multipart_inner(o->wrapper);
    if (!inner)
        return JS_ThrowInternalError(ctx,
            "req.multipart(): body reader is not a streaming-multipart wrapper");

    JSValue obj = JS_NewObjectClass(ctx, (int)hl_mp_iter_class_id);
    if (JS_IsException(obj)) return obj;
    HlJsMpIter *it = hl_alloc_malloc(js->base.alloc, sizeof(*it));
    if (!it) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    memset(it, 0, sizeof(*it));
    it->wrapper = o->wrapper;
    it->inner   = inner;
    it->js      = js;
    it->alloc   = js->base.alloc;
    it->life    = o->life;
    hl_req_life_retain(it->life);
    it->conn    = o->conn;
    it->req     = o->req;
    it->refs    = 1; /* the iter JS object holds the first ref */
    JS_SetOpaque(obj, it);
    return obj;
}

#ifdef HL_ENABLE_WEB_REQUEST_STREAM
static JSValue js_raw_iter_return(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJsMpIter *it = JS_GetOpaque2(ctx, this_val, hl_mp_iter_class_id);
    if (!it || !it->raw) return JS_EXCEPTION;
    if (!it->done && hl_req_life_live(it->life)) {
        const char *bad = mp_unusable(it);
        if (bad) return JS_ThrowInternalError(ctx, "%s", bad);
        /* Remove an outstanding read without resuming JS from inside its
         * own cancellation callback. The canceled stream no longer awaits
         * that native iterator Promise. */
        if (it->life->parked && !hl_js_drop_left_read(it->life))
            return JS_ThrowInternalError(ctx, "request body: could not cancel pending read");
        if (hl_cap_raw_stream_cancel(it->wrapper) != 0)
            return JS_ThrowInternalError(ctx, "request body: could not cancel reader");
    }
    it->done = 1;
    return resolve_with(ctx, make_iter_result(ctx, JS_UNDEFINED, 1));
}

/* One iterator per incoming body. Multiple independent readers would split
 * transport chunks nondeterministically and evade the single park slot. */
static JSValue js_req_raw_chunks(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv,
                                  int magic, JSValueConst *func_data)
{
    (void)this_val; (void)argc; (void)argv; (void)magic;
    HlJsMpOwner *o = JS_GetOpaque(func_data[0], hl_mp_owner_class_id);
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!o || !o->raw || !js || !hl_req_life_live(o->life) ||
        js->active_conn != o->conn || hl_js_run_foreign(js))
        return JS_ThrowInternalError(ctx, "req.rawChunks(): the request is over");
    if (o->iter_created)
        return JS_ThrowTypeError(ctx, "req.rawChunks(): body already acquired");
    JSValue obj = JS_NewObjectClass(ctx, (int)hl_mp_iter_class_id);
    if (JS_IsException(obj)) return obj;
    HlJsMpIter *it = hl_alloc_malloc(js->base.alloc, sizeof(*it));
    if (!it) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    memset(it, 0, sizeof(*it));
    it->wrapper = o->wrapper;
    it->raw = 1;
    it->js = js;
    it->alloc = js->base.alloc;
    it->life = o->life;
    hl_req_life_retain(it->life);
    it->conn = o->conn;
    it->req = o->req;
    it->refs = 1;
    JS_SetOpaque(obj, it);
    if (JS_DefinePropertyValueStr(ctx, obj, "return",
            JS_NewCFunction(ctx, js_raw_iter_return, "return", 0),
            JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    o->iter_created = 1;
    return obj;
}
#endif

/* ── Public installer ───────────────────────────────────────────────── */

/*
 * Install req.multipart on the given JS request object. Called from
 * hl_js_make_request only when the body_reader is a multipart wrapper
 * (i.e. the route was registered via kl_http_server_route_streaming).
 */
int hl_js_request_install_multipart(JSContext *ctx, JSValue req_obj,
                                     KlHttpBodyReader *body_reader,
                                     HlReqLife *life, KlHttpConn *conn,
                                     KlHttpRequest *req)
{
    if (!body_reader || !hl_cap_multipart_inner(body_reader)) return 0;

    /* -1 with an exception pending when it cannot be installed: the request
     * is then not handed to the handler (audit 44: a multipart route ran its
     * handler with no req.multipart()). */
    JSValue owner = JS_NewObjectClass(ctx, (int)hl_mp_owner_class_id);
    if (JS_IsException(owner)) return -1;
    HlJsMpOwner *o = calloc(1, sizeof *o);
    if (!o) { JS_FreeValue(ctx, owner); JS_ThrowOutOfMemory(ctx); return -1; }
    o->wrapper = body_reader;
    o->life    = life;
    hl_req_life_retain(life);
    o->conn    = conn;
    o->req     = req;
    JS_SetOpaque(owner, o);

    JSValueConst func_data[1] = { owner };
    JSValue fn = JS_NewCFunctionData(ctx, js_req_multipart, 0, 0, 1, func_data);
    JS_FreeValue(ctx, owner);
    if (JS_IsException(fn)) return -1;
    return JS_DefinePropertyValueStr(ctx, req_obj, "multipart", fn,
                                     JS_PROP_C_W_E) < 0 ? -1 : 0;
}

#ifdef HL_ENABLE_WEB_REQUEST_STREAM
int hl_js_request_install_raw_chunks(JSContext *ctx, JSValue req_obj,
                                      KlHttpBodyReader *body_reader,
                                      HlReqLife *life, KlHttpConn *conn,
                                      KlHttpRequest *req)
{
    if (hl_cap_raw_stream_state(body_reader) < 0) return 0;
    JSValue owner = JS_NewObjectClass(ctx, (int)hl_mp_owner_class_id);
    if (JS_IsException(owner)) return -1;
    HlJsMpOwner *o = calloc(1, sizeof *o);
    if (!o) { JS_FreeValue(ctx, owner); JS_ThrowOutOfMemory(ctx); return -1; }
    o->wrapper = body_reader;
    o->life = life;
    hl_req_life_retain(life);
    o->conn = conn;
    o->req = req;
    o->raw = 1;
    JS_SetOpaque(owner, o);
    JSValueConst func_data[1] = { owner };
    JSValue fn = JS_NewCFunctionData(ctx, js_req_raw_chunks, 0, 0, 1, func_data);
    JS_FreeValue(ctx, owner);
    if (JS_IsException(fn)) return -1;
    return JS_DefinePropertyValueStr(ctx, req_obj, "rawChunks", fn,
                                     JS_PROP_C_W_E) < 0 ? -1 : 0;
}
#endif

/* ── Class registration ─────────────────────────────────────────────── */

void hl_js_request_register(JSContext *ctx)
{
    JSRuntime *rt = JS_GetRuntime(ctx);

    JS_NewClassID(&hl_mp_iter_class_id);
    JS_NewClass(rt, hl_mp_iter_class_id, &js_iter_class);

    JS_NewClassID(&hl_mp_part_class_id);
    JS_NewClass(rt, hl_mp_part_class_id, &js_part_class);

    JS_NewClassID(&hl_mp_chunks_class_id);
    JS_NewClass(rt, hl_mp_chunks_class_id, &js_chunks_class);

    JS_NewClassID(&hl_mp_owner_class_id);
    JS_NewClass(rt, hl_mp_owner_class_id, &js_mp_owner_class);

    /* MultipartIter prototype: next() + [Symbol.asyncIterator]() */
    {
        JSValue proto = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, proto, "next",
            JS_NewCFunction(ctx, js_iter_next, "next", 0));
        JSAtom async_iter_atom = JS_NewAtom(ctx, "Symbol.asyncIterator");
        /* QuickJS exposes Symbol.asyncIterator as a property of the
         * Symbol global - we install both a Symbol.asyncIterator slot
         * AND a string fallback for engines that don't resolve the
         * Symbol path through atoms. */
        JS_FreeAtom(ctx, async_iter_atom);
        JSValue global = JS_GetGlobalObject(ctx);
        JSValue Symbol = JS_GetPropertyStr(ctx, global, "Symbol");
        JSValue asyncIter = JS_GetPropertyStr(ctx, Symbol, "asyncIterator");
        if (JS_IsSymbol(asyncIter)) {
            JSAtom atom = JS_ValueToAtom(ctx, asyncIter);
            JS_DefinePropertyValue(ctx, proto, atom,
                JS_NewCFunction(ctx, js_iter_async_iterator,
                                 "[Symbol.asyncIterator]", 0),
                JS_PROP_C_W_E);
            JS_FreeAtom(ctx, atom);
        }
        JS_FreeValue(ctx, asyncIter);
        JS_FreeValue(ctx, Symbol);
        JS_FreeValue(ctx, global);
        hl_js_set_class_proto_frozen(ctx, hl_mp_iter_class_id, proto);
    }

    /* MultipartPart prototype: read(), chunks(), name/filename/contentType */
    {
        JSValue proto = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, proto, "read",
            JS_NewCFunction(ctx, js_part_read, "read", 0));
        JS_SetPropertyStr(ctx, proto, "chunks",
            JS_NewCFunction(ctx, js_part_chunks, "chunks", 1));
        JSAtom name_atom         = JS_NewAtom(ctx, "name");
        JSAtom filename_atom     = JS_NewAtom(ctx, "filename");
        JSAtom content_type_atom = JS_NewAtom(ctx, "contentType");
        JS_DefinePropertyGetSet(ctx, proto, name_atom,
            JS_NewCFunction(ctx, js_part_get_name, "name", 0),
            JS_UNDEFINED, JS_PROP_C_W_E);
        JS_DefinePropertyGetSet(ctx, proto, filename_atom,
            JS_NewCFunction(ctx, js_part_get_filename, "filename", 0),
            JS_UNDEFINED, JS_PROP_C_W_E);
        JS_DefinePropertyGetSet(ctx, proto, content_type_atom,
            JS_NewCFunction(ctx, js_part_get_content_type, "contentType", 0),
            JS_UNDEFINED, JS_PROP_C_W_E);
        JS_FreeAtom(ctx, name_atom);
        JS_FreeAtom(ctx, filename_atom);
        JS_FreeAtom(ctx, content_type_atom);
        hl_js_set_class_proto_frozen(ctx, hl_mp_part_class_id, proto);
    }

    /* MultipartChunks prototype: next() + [Symbol.asyncIterator]() */
    {
        JSValue proto = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, proto, "next",
            JS_NewCFunction(ctx, js_chunks_next, "next", 0));
        JSValue global = JS_GetGlobalObject(ctx);
        JSValue Symbol = JS_GetPropertyStr(ctx, global, "Symbol");
        JSValue asyncIter = JS_GetPropertyStr(ctx, Symbol, "asyncIterator");
        if (JS_IsSymbol(asyncIter)) {
            JSAtom atom = JS_ValueToAtom(ctx, asyncIter);
            JS_DefinePropertyValue(ctx, proto, atom,
                JS_NewCFunction(ctx, js_chunks_async_iterator,
                                 "[Symbol.asyncIterator]", 0),
                JS_PROP_C_W_E);
            JS_FreeAtom(ctx, atom);
        }
        JS_FreeValue(ctx, asyncIter);
        JS_FreeValue(ctx, Symbol);
        JS_FreeValue(ctx, global);
        hl_js_set_class_proto_frozen(ctx, hl_mp_chunks_class_id, proto);
    }
}
