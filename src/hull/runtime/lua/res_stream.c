/*
 * res_stream.c - res:stream(): a streamed response on any route (Lua 5.4).
 * The twin of runtime/js/res_stream.c; design:
 * docs/design/gateway_server_gaps.md D1, D1a (the owner), D1b.2.
 *
 *   local s = res:stream({ status = 200, headers = { ... } })  -- head goes out now
 *   s:write(bytes)   s:event(name, data, id)   s:comment(text)   -- yield when the client is slow
 *   s:close()        -- true: this call ended it
 *   s:closed()
 *
 * The connection is held by the request's holder op (async.c,
 * hl_lua_hold_*), armed by res:stream() before the head; the run's later
 * ops run detached (lua->active_conn is NULL for them). close() and the
 * run's end commit it; it is completed at the end of the request's own Keel
 * frame or by the entry's exit through the due list (D1b.2 rules 1-2). A
 * hang-up cancels it, and the stream retires (stream_gone).
 *
 * A stream is driven only by its own run (D1b.2): the active entry is this
 * request's and its handler coroutine is the one running (active_co); a
 * coroutine.wrap helper inside the entry is the run, a task or another
 * request's entry is not - refused coded not_owner.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "internal.h"
#include "mod_buffer.h"
#include "refusal.h"
#include "res_stream.h"

#include "hull/cap/res_stream.h"
#include "hull/cap/sse_format.h"
#include "hull/cap/vm_thread.h"
#include "hull/http_feature.h"
#include "hull/net_backend.h"
#include "hull/shared/async.h"
#include "hull/shared/due.h"
#include "hull/shared/async_backend.h"
#include "hull/shared/offheap.h"
#include "hull/shared/req_life.h"
#include "hull/net_life.h"          /* hl_life_response */
#include "hull/shared/work_charge.h"
#include "hull/utils/alloc.h"

#include <keel/async.h>
#include <keel/http_connection.h>
#include <keel/http_response.h>

#include <lauxlib.h>
#include <string.h>

#include "hull/cap/body.h"      /* hl_cap_multipart_inner */

#define HL_RES_STREAM_MT "hull.ResponseStream"

typedef struct HlLuaResStream {
    HlResStream    core;
    HlLua         *lua;
    HlReqLife     *life;        /* ref held */
    KlHttpConn    *conn;        /* NULL in capture mode */
    KlHttpRequest *req;
    lua_State     *co;          /* the run's handler coroutine */
    int            refs;        /* the userdata, the life (while open), a parked write */
    HlAsyncCtx    *wctx;
    HlOffheapHold  whold;
    HlRsWrite      wresult;
    uint64_t       wake_id;
} HlLuaResStream;

typedef struct {
    HlLuaResStream *rec;
} HlLuaResStreamUD;

static void rec_release(HlLuaResStream *r)
{
    if (!r || --r->refs > 0) return;
    hl_res_stream_release(&r->core);
    hl_offheap_drop(&r->whold);
    hl_req_life_release(r->life);
    HL_LC_ADD(streams, -1);
    hl_alloc_free(r->lua->base.alloc, r, sizeof *r);
}

static int rec_detach_life(HlLuaResStream *r)
{
    if (!r->life || r->life->stream != r) return 0;
    r->life->stream = NULL;
    r->life->stream_gone = NULL;
    return 1;
}

/* The holder was cancelled (the client went away): the stream retires. */
static void stream_gone(void *ud)
{
    HlLuaResStream *r = (HlLuaResStream *)ud;
    hl_res_base_forget_conn(&r->lua->res_bases, r->conn);
    hl_res_stream_retire(&r->core);
    if (rec_detach_life(r)) rec_release(r);
}

/* A write failed (Keel ERROR): committed at once, in the entry that learnt
 * it (the write's call or its wake; never Keel's edge, D1b.2 rule 7). */
static void commit_failure(HlLuaResStream *r)
{
    if (r->core.state != HL_RS_FAILED) return;
    int linked = rec_detach_life(r);
    (void)hl_lua_hold_commit(r->lua, r->life, 0);
    if (linked) rec_release(r);
}

/* ── The parked write ──────────────────────────────────────────────── */

extern HlAsyncCont *hl_lua_async_cont_create(HlLua *lua, HlAllocator *alloc,
                                             HlLuaPushResultFn push_result);

/* Pushed when the coroutine resumes: true (written) or false (closed). */
/* A parked write's driver (see the JS twin): the stream, and the ctx it
 * belongs to; it clears the stream's wctx only when that is still its own. */
typedef struct {
    HlLuaResStream *rec;   /* ref held */
    HlAsyncCtx     *actx;
} HlLuaResWrite;

static void write_push_result(lua_State *L, void *driver)
{
    HlLuaResStream *r = driver ? ((HlLuaResWrite *)driver)->rec : NULL;
    lua_pushboolean(L, r && r->wresult == HL_RS_W_DONE);
}

static void write_free_driver(void *driver)
{
    HlLuaResWrite *w = (HlLuaResWrite *)driver;
    HlLuaResStream *r = w->rec;
    if (r->wctx == w->actx) r->wctx = NULL;
    hl_alloc_free(r->lua->base.alloc, w, sizeof *w);
    rec_release(r);
}

static void write_on_shutdown(HlAsyncCtx *ctx, HlAsyncBackendCtx *loop)
{
    HlLuaResStream *r = ctx->driver ? ((HlLuaResWrite *)ctx->driver)->rec : NULL;
    if (r && r->wake_id && loop)
        hl_async_backend()->timer_cancel(loop, r->wake_id);
    if (r) r->wake_id = 0;
}

static void write_wake_impl(void *ud)
{
    HlLuaResStream *r = (HlLuaResStream *)ud;
    r->wake_id = 0;
    HlAsyncCtx *actx = r->wctx;
    if (!actx) return;
    /* The writer slot is free from here (D1a "freed when the write's wake
     * ran"): the coroutine resumed below may write again. */
    r->wctx = NULL;
    /* An entry (detached): its exit completes what it made due. */
    commit_failure(r);
    hl_async_ctx_resume_detached(actx);
}

typedef struct { void *ud; } WakeArgs;
static void write_wake_vmt_job(void *ud) { write_wake_impl(((WakeArgs *)ud)->ud); }

static void write_wake(void *ud)
{
    HlLuaResStream *r = (HlLuaResStream *)ud;
    HlVmThread *vmt = r->lua->base.vm_thread;
    if (vmt && !hl_vmt_on_vm_thread(vmt)) {
        HlDueList *due = &r->lua->base.due;
        WakeArgs a = { ud };
        (void)hl_vmt_run(vmt, write_wake_vmt_job, &a, NULL, NULL);
        /* The wake's exit ran on the VM thread, where it completes nothing:
         * the loop-side exit, once the baton is back (D1b.2 exit table). */
        hl_due_exit(due);
        return;
    }
    write_wake_impl(ud);
}

static void write_done(HlResStream *s, HlRsWrite result, void *ud)
{
    (void)s;
    HlLuaResStream *r = (HlLuaResStream *)ud;
    r->wresult = result;
    hl_offheap_drop(&r->whold);
    if (!r->wctx || r->wake_id || !r->lua->base.async_ctx) return;
    r->wake_id = hl_async_backend()->timer_add(r->lua->base.async_ctx, 0,
                                               write_wake, r);
}

static int raise_closed(lua_State *L, const char *what)
{
    return luaL_error(L, "[hull:closed] %s: the stream is closed", what);
}

static int write_k(lua_State *L, int status, lua_KContext kctx)
{
    (void)status; (void)kctx;
    if (!hl_lua_async_k_ok(L))
        return luaL_error(L, "%s: this wait was abandoned", "stream write");
    if (!lua_toboolean(L, -1))
        return raise_closed(L, "stream write");
    return 0;
}

static HlLuaResStream *check_rec(lua_State *L)
{
    HlLuaResStreamUD *ud = (HlLuaResStreamUD *)luaL_checkudata(L, 1, HL_RES_STREAM_MT);
    if (!ud->rec) luaL_error(L, "res:stream: not a stream object");
    return ud->rec;
}

/* Admit buf (owned, held on whold). Returns 0 values on success; yields
 * when the write has to wait; raises when the stream is closed. */
static int rec_write(lua_State *L, HlLuaResStream *r, char *buf, size_t len,
                     const char *what)
{
    HlLua *lua = r->lua;
    r->wresult = HL_RS_W_PARKED;
    HlRsWrite w = hl_res_stream_write(&r->core, buf, len, write_done, r);
    if (w == HL_RS_W_BUSY) {
        free(buf);
        hl_offheap_drop(&r->whold);
        return hl_lua_refuse(L, HL_LUA_REFUSAL_BUSY "%s: another write on this "
                             "stream is in progress", what);
    }
    if (w == HL_RS_W_DONE) {
        hl_offheap_drop(&r->whold);
        return 0;
    }
    if (w != HL_RS_W_PARKED) {
        hl_offheap_drop(&r->whold);
        commit_failure(r);   /* a Keel ERROR, at once (D1a) */
        return raise_closed(L, what);
    }
    HlAsyncCtx *actx = hl_async_ctx_create(lua->server, lua->base.net_ctx,
                                           lua->base.alloc);
    HlAsyncCont *cont = actx ? hl_lua_async_cont_create(lua, lua->base.alloc,
                                                         write_push_result)
                             : NULL;
    if (!cont) {
        if (actx) hl_async_ctx_free(actx);
        hl_res_stream_fail(&r->core);   /* cut short: the client sees it */
        return luaL_error(L, "%s: cannot wait for the client", what);
    }
    HlLuaResWrite *wd = hl_alloc_malloc(lua->base.alloc, sizeof *wd);
    if (!wd) {
        cont->destroy(cont);
        hl_async_ctx_free(actx);
        hl_res_stream_fail(&r->core);
        return luaL_error(L, "%s: cannot wait for the client", what);
    }
    wd->rec = r;
    wd->actx = actx;
    actx->cont = cont;
    actx->driver = wd;
    actx->free_driver = write_free_driver;
    actx->detached = 1;
    actx->on_shutdown = write_on_shutdown;
    r->refs++;
    r->wctx = actx;
    hl_async_ctx_track(actx, &lua->base.async_live);
    return lua_yieldk(L, 0, (lua_KContext)0, write_k);
}

/* Off-heap budget and the charge for a copy of n bytes. Raises. */
static void copy_reserve(lua_State *L, HlLuaResStream *r, size_t n,
                         uint64_t units, const char *what)
{
    HlLua *lua = r->lua;
    lua_hlwork(L, (size_t)units, 0);
    if (hl_offheap_take(&r->whold, &lua->wasm_buf_bytes, lua->mem_limit, n) != 0)
        luaL_error(L, "[hull:too_large] %s: the write is larger than the VM's "
                   "off-heap budget allows", what);
}

/* A stream is driven only by its own run, executing as the active entry
 * (D1b.2; A4). Raises. */
static void owner_check(lua_State *L, HlLuaResStream *r, const char *what)
{
    HlLua *lua = r->lua;
    if (r->core.capture) return;   /* hull test: no connection, one run */
    if (lua->active_life != r->life || lua->active_co != r->co)
        hl_lua_refuse(L, "[hull:not_owner] %s: only the run that opened the "
                      "stream may use it", what);
}

/* Keel's authority contract (keel/async.h, "Three authorities";
 * hull/net_life.h): outside a frame of its request the stream reaches its
 * response only through the request's pending suspension, fetched again for
 * every call - the kept pointer is only compared. 0 = no longer reachable:
 * the holder is gone, which retires the stream first (stream_gone), so
 * that is an owner-model violation (strict builds stop). */
/* The run-end finish (Hull's own code, after the request's life ended): the
 * holder's suspension is still pending until the holder is released just
 * after, and its token is the authority (keel/async.h, "Three
 * authorities"). 0 = the token no longer names this response. */
static int rec_holder_reaches(const HlLuaResStream *r)
{
    if (!r->core.res || r->core.capture || !r->life) return 1;
    if (!r->life->has_tok) return 0;
    KlHttpConn *c = (KlHttpConn *)hl_net_tok_conn(r->lua->base.net_ctx, &r->life->tok);
    return c && kl_http_conn_response(c) == r->core.res;
}

static int rec_authorized(HlLuaResStream *r)
{
    if (!r->core.res || r->core.capture || !r->life) return 1;
    if (hl_life_response(r->lua->base.net_ctx, r->life, r->lua->frame_conn, r->core.res))
        return 1;
    HL_OWNER_NEVER("a stream's response is not reachable through its request");
    return 0;
}

static void write_preflight(lua_State *L, HlLuaResStream *r, const char *what)
{
    owner_check(L, r, what);
    if (r->core.state != HL_RS_OPEN || !rec_authorized(r)) raise_closed(L, what);
    /* One writer (D1a): the slot is held from the write's call until its
     * wake ran (wctx), not only until Keel took its last byte. */
    if (r->core.writing || r->wctx)
        hl_lua_refuse(L, HL_LUA_REFUSAL_BUSY "%s: another write on this stream "
                      "is in progress", what);
    if (!r->core.capture) hl_lua_check_can_wait(L, what);
}

static int l_rs_write(lua_State *L)
{
    HlLuaResStream *r = check_rec(L);
    const char *p = NULL;
    size_t len = 0;
    HlBufferView view;
    if (lua_type(L, 2) == LUA_TSTRING) {
        p = lua_tolstring(L, 2, &len);
    } else if (lua_get_buffer(L, 2, &view)) {
        p = (const char *)view.data;
        len = view.len;
    } else {
        return luaL_error(L, "stream:write: data must be a string, a "
                          "MappedBuffer or a WasmBuffer");
    }
    write_preflight(L, r, "stream:write");
    copy_reserve(L, r, len, hl_work_send_units(len, 1), "stream:write");
    char *buf = malloc(len ? len : 1);
    if (!buf) {
        hl_offheap_drop(&r->whold);
        return luaL_error(L, "stream:write: out of memory");
    }
    if (len) memcpy(buf, p, len);
    return rec_write(L, r, buf, len, "stream:write");
}

static int l_rs_event(lua_State *L)
{
    HlLuaResStream *r = check_rec(L);
    size_t nlen = 0, dlen = 0, ilen = 0;
    const char *name = luaL_optlstring(L, 2, NULL, &nlen);
    const char *data = luaL_checklstring(L, 3, &dlen);
    const char *id = luaL_optlstring(L, 4, NULL, &ilen);
    if ((name && !hl_sse_field_ok(name, nlen)) || (id && !hl_sse_field_ok(id, ilen)))
        return luaL_error(L, "[hull:invalid] stream:event: an event name or id "
                          "may not contain CR, LF or NUL");
    write_preflight(L, r, "stream:event");
    size_t n = hl_sse_event_size(name, nlen, data, dlen, id, ilen);
    if (n == 0) return luaL_error(L, "stream:event: too large");
    copy_reserve(L, r, n, hl_work_sse_units(data, dlen, nlen + ilen), "stream:event");
    char *buf = malloc(n);
    if (!buf) {
        hl_offheap_drop(&r->whold);
        return luaL_error(L, "stream:event: out of memory");
    }
    (void)hl_sse_event_write(buf, name, nlen, data, dlen, id, ilen);
    return rec_write(L, r, buf, n, "stream:event");
}

static int l_rs_comment(lua_State *L)
{
    HlLuaResStream *r = check_rec(L);
    size_t tlen = 0;
    const char *text = luaL_checklstring(L, 2, &tlen);
    write_preflight(L, r, "stream:comment");
    size_t n = hl_sse_comment_size(text, tlen);
    if (n == 0) return luaL_error(L, "stream:comment: too large");
    copy_reserve(L, r, n, hl_work_sse_units(text, tlen, 0), "stream:comment");
    char *buf = malloc(n);
    if (!buf) {
        hl_offheap_drop(&r->whold);
        return luaL_error(L, "stream:comment: out of memory");
    }
    (void)hl_sse_comment_write(buf, text, tlen);
    return rec_write(L, r, buf, n, "stream:comment");
}

static int rec_close(HlLuaResStream *r)
{
    if (r->wctx) return -1;   /* a write's wake has not run yet: busy (D1a) */
    KlHttpResponse *res = r->core.res;
    int rc = hl_res_stream_end(&r->core);
    if (rc <= 0) return rc;
    if (res && !r->core.capture) hl_lua_res_answered(r->lua, res);
    int linked = rec_detach_life(r);
    (void)hl_lua_hold_commit(r->lua, r->life, 1);
    if (linked) rec_release(r);   /* the life's reference; the object keeps its own */
    return 1;
}

static int l_rs_close(lua_State *L)
{
    HlLuaResStream *r = check_rec(L);
    owner_check(L, r, "stream:close");
    if (r->core.state == HL_RS_OPEN && !rec_authorized(r))
        return raise_closed(L, "stream:close");
    int rc = rec_close(r);
    if (rc < 0)
        return hl_lua_refuse(L, HL_LUA_REFUSAL_BUSY "stream:close: a write on "
                             "this stream is in progress");
    lua_pushboolean(L, rc == 1);
    return 1;
}

static int l_rs_closed(lua_State *L)
{
    HlLuaResStream *r = check_rec(L);
    lua_pushboolean(L, r->core.state != HL_RS_OPEN);
    return 1;
}

/* The finalizer never commits, ends or fails a stream (D1b.2 rule 8). */
static int l_rs_gc(lua_State *L)
{
    HlLuaResStreamUD *ud = (HlLuaResStreamUD *)luaL_checkudata(L, 1, HL_RES_STREAM_MT);
    HlLuaResStream *r = ud->rec;
    ud->rec = NULL;
    if (r) rec_release(r);
    return 0;
}

static const luaL_Reg rs_methods[] = {
    { "write",   l_rs_write },
    { "event",   l_rs_event },
    { "comment", l_rs_comment },
    { "close",   l_rs_close },
    { "closed",  l_rs_closed },
    { NULL, NULL }
};

static void ensure_metatable(lua_State *L)
{
    if (luaL_newmetatable(L, HL_RES_STREAM_MT)) {
        hl_lua_newlib(L, rs_methods);
        lua_setfield(L, -2, "__index");
        lua_pushcfunction(L, l_rs_gc);
        lua_setfield(L, -2, "__gc");
        lua_pushliteral(L, "locked");
        lua_setfield(L, -2, "__metatable");
    }
    lua_pop(L, 1);
}

/* ── Public ────────────────────────────────────────────────────────── */

/* The refusals of res:stream() (D1a "API changes"); raises, changes nothing. */
void hl_lua_res_stream_precheck(lua_State *L, HlLua *lua, KlHttpResponse *res,
                                HlReqLife *life)
{
    if (!life || !hl_req_life_live(life)) {
        (void)luaL_error(L, "[hull:closed] res: the request this response "
                          "belongs to has finished");
        return;
    }
    /* A handler's own response, from its own run (middleware has no request
     * life active; a res kept from another request has another life). */
    if (life != lua->active_life || !lua->active_co)
        (void)hl_lua_refuse(L, "[hull:not_owner] res:stream: only from the "
                             "handler's own run, on its own response (not in "
                             "middleware)");
    /* Opening takes the request's connection and reads its request, which
     * only a Keel frame of that request may do (keel/async.h, "Three
     * authorities"). */
    if (!life->no_conn && life->conn && lua->frame_conn != life->conn)
        (void)hl_lua_refuse(L, "[hull:not_owner] res:stream: only from its "
                             "request's own frame (the handler, or a "
                             "continuation of its own wait)");
    KlHttpRequest *req = lua->active_req;
    if (req && req->body_reader && hl_cap_multipart_inner(req->body_reader))
        (void)luaL_error(L, "[hull:unsupported] res:stream: not available on "
                          "a streaming-multipart route");
    int capture = life->no_conn;
    if (!capture) {
        if (life->owner == HL_OWNER_OP)
            (void)hl_lua_refuse(L, HL_LUA_REFUSAL_BUSY "res:stream: an operation "
                                 "of this request holds its connection");
        if (life->owner != HL_OWNER_FREE || !lua->active_conn)
            (void)luaL_error(L, "[hull:closed] res:stream: the response is "
                              "already final");
    }
    if (life->stream || res->body_mode != KL_HTTP_BODY_NONE || res->headers_sent)
        luaL_error(L, "res:stream: this response already has a body or a stream");
}

int hl_lua_res_stream_open(lua_State *L, HlLua *lua, KlHttpResponse *res,
                           HlReqLife *life, int status,
                           const HlResStreamHdr *hdrs, size_t nh, int *attempted)
{
    hl_lua_res_stream_precheck(L, lua, res, life);   /* raises */
    KlHttpRequest *req = lua->active_req;
    int capture = life->no_conn;
    /* F9 (--vm-thread): standby's early 503 and this head are exclusive. */
    if (!capture && lua->base.vm_thread && hl_vmt_on_vm_thread(lua->base.vm_thread) &&
        !hl_vmt_claim_head(hl_vmt_current_http(lua->base.vm_thread)))
        return luaL_error(L, "[hull:closed] res:stream: the request was "
                          "already answered 503 (its run was abandoned)");
    ensure_metatable(L);
    HlLuaResStreamUD *ud = (HlLuaResStreamUD *)lua_newuserdatauv(L, sizeof *ud, 0);
    ud->rec = NULL;
    luaL_setmetatable(L, HL_RES_STREAM_MT);
    HlLuaResStream *r = hl_alloc_calloc(lua->base.alloc, 1, sizeof *r);
    if (!r) return luaL_error(L, "res:stream: out of memory");
    HL_LC_ADD(streams, 1);
    r->lua = lua;
    r->life = life;
    hl_req_life_retain(life);
    r->req = req;
    r->co = lua->active_co;
    r->refs = 1;
    r->conn = capture ? NULL : lua->active_conn;
    /* The holder first, before the head (D1a Failures). */
    if (r->conn && (
#ifdef HL_RES_STREAM_TEST_HOOKS
                    hl_res_stream_test_hook("hold") ||
#endif
                    hl_lua_hold_open(lua, r->conn, req, life) != 0)) {
        rec_release(r);
        return luaL_error(L, "res:stream: cannot hold the connection");
    }
    /* Every refusal is behind: the option headers go on now (D1a). */
    hl_res_stream_add_headers(res, hdrs, nh);
    if (attempted) *attempted = 1;   /* the head is being sent: res is the stream's */
    if (hl_res_stream_begin(&r->core, res, status, capture) != 0) {
        r->core.state = HL_RS_FAILED;
        if (r->conn) {
            res->stream_error = 1;
            (void)hl_lua_hold_commit(lua, life, 0);
            lua->active_conn = NULL;
        }
        rec_release(r);
        return luaL_error(L, "[hull:closed] res:stream: the response head "
                          "could not be sent");
    }
    ud->rec = r;
    life->stream = r;
    life->stream_gone = stream_gone;
    r->refs++;   /* the life's, while this is its open stream */
    if (r->conn) lua->active_conn = NULL;   /* later ops of this run: detached */
    return 1;
}

int hl_lua_res_stream_finish(HlReqLife *life, int ok)
{
    HlLuaResStream *r = life ? (HlLuaResStream *)life->stream : NULL;
    if (!r) return -1;
    if (r->core.state == HL_RS_OPEN && !rec_holder_reaches(r)) {
        HL_OWNER_NEVER("a stream's holder no longer reaches its response at the run's end");
        hl_res_stream_retire(&r->core);   /* drop the pointer: no Keel call */
    }
    if (ok) {
        if (hl_res_stream_end(&r->core) < 0) hl_res_stream_fail(&r->core);
    } else {
        hl_res_stream_fail(&r->core);
    }
    int clean = r->core.state == HL_RS_ENDED;
    if (clean && r->core.res && !r->core.capture)
        hl_lua_res_answered(r->lua, r->core.res);
    if (rec_detach_life(r)) rec_release(r);
    return clean;
}
