/*
 * res_stream.c - res:stream(): a streamed response on any route (Lua 5.4).
 * The twin of runtime/js/res_stream.c; design:
 * docs/design/gateway_server_gaps.md D1 and §3 (early close).
 *
 *   local s = res:stream({ status = 200, headers = { ... } })  -- head goes out now
 *   s:write(bytes)   s:event(name, data, id)   s:comment(text)   -- yield when the client is slow
 *   s:close()        -- true: this call ended it
 *   s:closed()
 *
 * A Lua request runs on one coroutine and waits on one op at a time. While
 * the stream is open its HOLDER keeps the connection suspended, so the
 * coroutine's later ops run detached (lua->active_conn is NULL for them);
 * the stream ends when the handler does (async.c / dispatch.c call
 * hl_lua_res_stream_finish). A write that has to wait parks the coroutine
 * on a Hull op resumed from a 0 ms timer, never inline from Keel's writable
 * edge.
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
#include "hull/shared/async_backend.h"
#include "hull/shared/offheap.h"
#include "hull/shared/req_life.h"
#include "hull/shared/work_charge.h"
#include "hull/utils/alloc.h"

#include <keel/async.h>
#include <keel/http_connection.h>
#include <keel/http_response.h>

#include <lauxlib.h>
#include <string.h>

#define HL_RES_STREAM_MT "hull.ResponseStream"

typedef struct HlLuaResStream {
    HlResStream    core;
    HlLua         *lua;
    HlReqLife     *life;        /* ref held */
    KlHttpConn    *conn;        /* NULL in capture mode */
    KlHttpRequest *req;
    int            refs;        /* the userdata, the holder, a parked write */
    HlAsyncCtx    *holder;
    HlAsyncCtx    *wctx;
    HlOffheapHold  whold;
    HlRsWrite      wresult;
    uint64_t       wake_id;
    uint64_t       release_id;   /* the holder's deferred completion (see the JS twin) */
} HlLuaResStream;

/* The userdata: one pointer to the record. */
typedef struct {
    HlLuaResStream *rec;
} HlLuaResStreamUD;

/* Unlink the stream from its request's life (it is terminal). The life
 * held a reference while linked: 1 when this call unlinked it, and the
 * caller drops that reference (rec_release) once it is done with r. */
static int rec_detach_life(HlLuaResStream *r)
{
    if (!r->life || r->life->stream != r) return 0;
    r->life->stream = NULL;
    if (r->life->on_kill_ud == r) {
        r->life->on_kill = NULL;
        r->life->on_kill_ud = NULL;
    }
    return 1;
}

static void rec_release(HlLuaResStream *r)
{
    if (!r || --r->refs > 0) return;
    hl_res_stream_release(&r->core);
    hl_offheap_drop(&r->whold);
    hl_req_life_release(r->life);
    hl_alloc_free(r->lua->base.alloc, r, sizeof *r);
}

/* ── The holder ────────────────────────────────────────────────────── */

typedef struct {
    HlAsyncCont     base;
    HlLuaResStream *rec;   /* ref held */
    int             send;
} HlLuaStreamHoldCont;

static void holder_resume(HlAsyncCont *self, void *driver)
{
    (void)driver;
    HlLuaStreamHoldCont *h = (HlLuaStreamHoldCont *)self;
    HlLuaResStream *r = h->rec;
    r->holder = NULL;
#ifdef HL_ENABLE_HTTP_SERVER
    if (r->conn) {
        if (h->send)
            hl_lua_http_resume_send(r->lua, r->conn, r->req);
        else
            hl_lua_res_answered(r->lua, kl_http_conn_response(r->conn));
    }
#endif
}

static void holder_cancel(HlAsyncCont *self)
{
    HlLuaStreamHoldCont *h = (HlLuaStreamHoldCont *)self;
    HlLuaResStream *r = h->rec;
    /* The client went away while the stream held the connection. */
    r->holder = NULL;
    if (r->release_id && r->lua->base.async_ctx)
        hl_async_backend()->timer_cancel(r->lua->base.async_ctx, r->release_id);
    int timer_ref = r->release_id != 0;
    r->release_id = 0;
    hl_res_base_forget_conn(&r->lua->res_bases, r->conn);
    /* A hangup after the stream ended is not an abort (§3). */
    int was_open = r->core.state == HL_RS_OPEN;
    hl_res_stream_retire(&r->core);
    int linked = rec_detach_life(r);
    if (was_open) {
        hl_lua_req_commit_hangup(r->lua, r->life);   /* §3 */
        hl_req_life_kill(r->life);
    }
    if (linked) rec_release(r);   /* the life's reference (the holder keeps its own) */
    if (timer_ref) rec_release(r);   /* the release timer's */
}

static void holder_destroy(HlAsyncCont *self)
{
    HlLuaStreamHoldCont *h = (HlLuaStreamHoldCont *)self;
    HlAllocator *alloc = h->rec->lua->base.alloc;
    rec_release(h->rec);
    hl_alloc_free(alloc, h, sizeof *h);
}

static int holder_arm(HlLuaResStream *r)
{
    if (r->holder || !r->conn || r->core.state != HL_RS_OPEN || !r->life ||
        !hl_req_life_live(r->life))
        return -1;
    HlLua *lua = r->lua;
    HlAsyncCtx *actx = hl_async_ctx_create(lua->server, lua->base.net_ctx,
                                           lua->base.alloc);
    if (!actx) return -1;
    HlLuaStreamHoldCont *h = hl_alloc_malloc(lua->base.alloc, sizeof *h);
    if (!h) {
        hl_async_ctx_free(actx);
        return -1;
    }
    memset(h, 0, sizeof *h);
    h->base.resume  = holder_resume;
    h->base.cancel  = holder_cancel;
    h->base.destroy = holder_destroy;
    h->rec = r;
    h->send = 1;
    r->refs++;
    actx->cont = &h->base;
    if (hl_net_op_suspend(lua->base.net_ctx, (HlReqHandle *)r->conn,
                          (HlSuspendOp *)&actx->op) < 0) {
        holder_destroy(&h->base);
        hl_async_ctx_free(actx);
        return -1;
    }
    r->holder = actx;
    return 0;
}

static void holder_release_fire(void *ud)
{
    HlLuaResStream *r = (HlLuaResStream *)ud;
    r->release_id = 0;
    HlAsyncCtx *actx = r->holder;
    if (actx)
        hl_net_op_complete(r->lua->base.net_ctx, (HlSuspendOp *)&actx->op);
    rec_release(r);   /* the timer's */
}

/* Complete the holder from a 0 ms timer, never inline (see the JS twin). */
static void holder_release(HlLuaResStream *r, int send)
{
    HlAsyncCtx *actx = r->holder;
    if (!actx) return;
    ((HlLuaStreamHoldCont *)actx->cont)->send = send;
    if (r->release_id) return;
    if (r->lua->base.async_ctx) {
        r->release_id = hl_async_backend()->timer_add(r->lua->base.async_ctx, 0,
                                                       holder_release_fire, r);
        if (r->release_id) { r->refs++; return; }
    }
    hl_net_op_complete(r->lua->base.net_ctx, (HlSuspendOp *)&actx->op);
}

/* The client went away while another op held the connection. */
static void on_life_kill(void *ud)
{
    HlLuaResStream *r = (HlLuaResStream *)ud;
    int linked = rec_detach_life(r);
    hl_res_stream_retire(&r->core);
    if (linked) rec_release(r);   /* the life's reference */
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
    if (actx) hl_async_ctx_resume_detached(actx);
}

typedef struct { void *ud; } WakeArgs;
static void write_wake_vmt_job(void *ud) { write_wake_impl(((WakeArgs *)ud)->ud); }

static void write_wake(void *ud)
{
    HlLuaResStream *r = (HlLuaResStream *)ud;
    HlVmThread *vmt = r->lua->base.vm_thread;
    if (vmt && !hl_vmt_on_vm_thread(vmt)) {
        WakeArgs a = { ud };
        (void)hl_vmt_run(vmt, write_wake_vmt_job, &a, NULL, NULL);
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
    hl_lua_async_track(lua, actx);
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

static void write_preflight(lua_State *L, HlLuaResStream *r, const char *what)
{
    if (r->core.state != HL_RS_OPEN) raise_closed(L, what);
    if (r->core.writing)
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
    KlHttpResponse *res = r->core.res;
    int rc = hl_res_stream_end(&r->core);
    if (rc <= 0) return rc;
    if (res && !r->core.capture) hl_lua_res_answered(r->lua, res);
    int linked = rec_detach_life(r);
    if (r->life && !r->core.capture) r->life->responded = 1;
    holder_release(r, r->core.state == HL_RS_ENDED);
    if (linked) rec_release(r);   /* the life's reference; the object keeps its own */
    return 1;
}

static int l_rs_close(lua_State *L)
{
    HlLuaResStream *r = check_rec(L);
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

int hl_lua_res_stream_open(lua_State *L, HlLua *lua, KlHttpResponse *res,
                           HlReqLife *life, int status)
{
    if (!life || !hl_req_life_live(life))
        return luaL_error(L, "res: the request this response belongs to has finished");
    /* A handler's own response, from its own run: middleware (no request
     * life is active there) and a res kept from another request are
     * refused (review 1 / 4). */
    if (life != lua->active_life)
        return luaL_error(L, "res:stream: only from the handler's own run, on its "
                          "own response (not in middleware)");
    if (life->stream || life->responded || res->body_mode != KL_HTTP_BODY_NONE)
        return luaL_error(L, "res:stream: this response already has a body or a stream");
    ensure_metatable(L);
    HlLuaResStreamUD *ud = (HlLuaResStreamUD *)lua_newuserdatauv(L, sizeof *ud, 0);
    ud->rec = NULL;
    luaL_setmetatable(L, HL_RES_STREAM_MT);
    HlLuaResStream *r = hl_alloc_calloc(lua->base.alloc, 1, sizeof *r);
    if (!r) return luaL_error(L, "res:stream: out of memory");
    r->lua = lua;
    r->life = life;
    hl_req_life_retain(life);
    r->req = lua->active_req;
    r->refs = 1;
    int capture_ok = life->no_conn;   /* the in-process test dispatch only (review 3) */
    if (hl_res_stream_begin(&r->core, res, status, capture_ok) != 0) {
        rec_release(r);
        return luaL_error(L, "[hull:unsupported] res:stream: this connection "
                          "cannot stream a response");
    }
    ud->rec = r;
    r->conn = r->core.capture ? NULL : lua->active_conn;
    life->stream = r;
    r->refs++;   /* the life's, while this is its open stream */
    life->on_kill = on_life_kill;
    life->on_kill_ud = r;
    if (r->conn && holder_arm(r) == 0)
        lua->active_conn = NULL;   /* later ops of this run: detached */
    return 1;
}

int hl_lua_res_stream_finish(HlReqLife *life, int ok)
{
    HlLuaResStream *r = life ? (HlLuaResStream *)life->stream : NULL;
    if (!r) return 0;
    if (ok) {
        if (hl_res_stream_end(&r->core) < 0) hl_res_stream_fail(&r->core);
    } else {
        hl_res_stream_fail(&r->core);
    }
    int linked = rec_detach_life(r);
    holder_release(r, r->core.state == HL_RS_ENDED);
    if (linked) rec_release(r);   /* the life's reference */
    return 1;
}
