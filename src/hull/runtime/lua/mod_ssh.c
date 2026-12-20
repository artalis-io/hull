/*
 * mod_ssh.c: the private bridge between the SSH stdlib and the outbound
 * byte stream (cap/net_stream.c).
 *
 * Exposes an internal module `hull.ssh._stream` with one entry, connect{...},
 * returning a stream userdata carrying read / write / close. The SSH protocol
 * itself is Lua (stdlib/lua/hull/ssh/); this file moves bytes and knows nothing
 * about SSH framing. The grants, the relay's TLS and the dial are decided by
 * the capability, hl_cap_ssh_open (cap/ssh.c), so another runtime's binding
 * cannot decide them differently.
 *
 * TWO gates, and they do different jobs:
 *
 *   1. The POLICY gate (hl_cap_ssh_open) bounds WHERE a connection may go
 *      and as WHOM, from the manifest. It does not care who is calling, so it
 *      holds even if this module is reached directly.
 *
 *   2. The CALLER gate (stdlib-only) is what makes "the application never holds
 *      a socket" true. Without it an app could reach an already-permitted host
 *      and speak something other than SSH over it. The policy alone would allow
 *      that, because the destination is genuinely granted.
 *
 * The caller gate rests on chunk names, which is sound because a chunk name
 * cannot be forged: the one bridge that compiles caller-supplied source builds
 * its chunk name rather than accepting one (mod_template.c).
 *
 * ## Reaching a host through a relay
 *
 * `via = { host, port, tls }` dials somewhere OTHER than the SSH destination
 * and hands back the bytes, which is how a host behind a WebSocket-over-TLS
 * tunnel (Cloudflare Access, say) is reached. The WebSocket framing is not
 * here - it is pure Lua in hull.ssh.ws_stream, layered on the stream this
 * returns, because it is a byte transform with no authority in it.
 *
 * The POLICY gate then checks BOTH, and both must pass:
 *
 *   - hl_ssh_check_connect on the SSH destination, exactly as before, so a
 *     relay never widens which machine may be reached or as which login
 *   - hl_ssh_check_tunnel on the relay, because that is the machine a socket
 *     is actually opened to
 *
 * One list could not express this. The destination travels inside the
 * tunnel's own headers and never appears in the socket address, so a single
 * allowlist naming the relay would have authorised SSH to every host behind
 * it.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "mod_buffer.h"        /* get_hl_lua, luaopen decls */

#ifdef HL_ENABLE_HTTP_CLIENT

#include "internal.h"          /* hl_lua_source_is_stdlib */
#include "refusal.h"           /* coded notification refusal */

#include "hull/cap/ssh.h"         /* hl_cap_ssh_open */
#include "hull/cap/net_stream.h"
#include "hull/shared/errno_name.h"
#include "hull/shared/async.h"
#include "hull/shared/async_backend.h"
#include "hull/net_backend.h"   /* hl_net_op_suspend / _complete, HlSuspendOp */
#include "hull/shared/refusal.h" /* HL_REFUSAL_BUSY */

/* Declared at its call sites rather than in a header, matching
 * mod_http_client.c and mod_compute.c. */
extern HlAsyncCont *hl_lua_async_cont_create(HlLua *lua, HlAllocator *alloc,
                                             HlLuaPushResultFn push_result);

#include "log.h"

#include <stdlib.h>
#include <string.h>

#define HL_LUA_SSH_MT "hull.ssh.stream"

/* Default connect budget. A fleet tool waits on machines that may be asleep,
 * so this is generous; an opts.timeout_ms overrides it per call. */
#define SSH_CONNECT_MS_DEF 10000

/* Uservalue 1 holds the buffer a parked write is retrying, anchoring it
 * against collection: a resumed coroutine does not get its arguments back, so
 * the bytes have to be owned by something that survives the yield. */
#define SSH_UV_WRITE_BUF 1

typedef struct {
    HlNetStream *s;     /* owned; NULL after close (idempotent, __gc-safe) */
    HlAsyncCtx  *ctx;   /* live only while parked (or its wake is pending) */
    HlAsyncBackendCtx *loop;   /* the loop a pending wake timer is on */
    size_t       want;  /* size a parked read is retrying */
} HlLuaSshStream;

/* ── gates ──────────────────────────────────────────────────────────── */

/* The immediate Lua caller must be stdlib. Level 1 is the caller of this C
 * function; a C frame (level 0) is this one. */
static int caller_is_stdlib(lua_State *L)
{
    lua_Debug ar;
    if (lua_getstack(L, 1, &ar) == 0) return 0;
    if (lua_getinfo(L, "S", &ar) == 0) return 0;
    return hl_lua_source_is_stdlib(ar.source);
}

/* Raise unless the caller is stdlib. Every entry point, not only connect:
 * a handle that leaks to application code - it once did, as conn.t.stream -
 * must be inert there, or "the application never holds a socket" rests on
 * every stdlib object keeping every field private forever. */
static void require_stdlib_caller(lua_State *L)
{
    if (!caller_is_stdlib(L))
        luaL_error(L, "ssh: the byte stream is internal to the SSH module; "
                      "use require('hull.ssh')");
}

/* ── the stream handle ──────────────────────────────────────────────── */

static HlLuaSshStream *check_stream(lua_State *L)
{
    return luaL_checkudata(L, 1, HL_LUA_SSH_MT);
}

/* Push (nil, message) - the Lua convention this binding returns errors in, so
 * a transport failure is data the protocol code can act on rather than a raise
 * that unwinds a half-open connection. */
static int push_err(lua_State *L, const char *msg)
{
    lua_pushnil(L);
    lua_pushstring(L, msg);
    return 2;
}

/* The short code for a transport failure: what the protocol layer branches on,
 * so it never has to match on the prose next to it. Name resolution, refusal
 * and a failed TLS handshake are all "the connection could not be made";
 * separating them would give a caller distinctions it cannot act on. */
static const char *net_err_code(int rc)
{
    switch (rc) {
    case HL_NET_E_TIMEOUT:  return "timeout";
    case HL_NET_E_DEADLINE: return "deadline";
    case HL_NET_E_CLOSED:   return "closed";
    case HL_NET_E_LIMIT:    return "too_many_streams";
    case HL_NET_E_RESOLVE:
    case HL_NET_E_CONNECT:
    case HL_NET_E_TLS:      return "connect_failed";
    default:                return "io_error";
    }
}

/* Push (nil, message, code). */
static int push_net_err(lua_State *L, int rc)
{
    lua_pushnil(L);
    lua_pushstring(L, hl_net_stream_strerror(rc));
    lua_pushstring(L, net_err_code(rc));
    return 3;
}

/* Push (nil, message, code, errno_name) for a dial that failed with a socket
 * errno: the name ("EHOSTUNREACH") is what the stdlib hands the app as
 * `err.errno`, and the message gains it with the C strerror text. No host or
 * port is added - the app knows what it dialled. Without an errno (DNS, TLS)
 * this is push_net_err. */
static int push_net_connect_err(lua_State *L, int rc, int en)
{
    if (en == 0) return push_net_err(L, rc);
    char nbuf[HL_ERRNO_NAME_MAX];
    const char *name = hl_errno_name(en, nbuf, sizeof nbuf);
    lua_pushnil(L);
    lua_pushfstring(L, "%s: %s (%s)", hl_net_stream_strerror(rc), name,
                    strerror(en));
    lua_pushstring(L, net_err_code(rc));
    lua_pushstring(L, name);
    return 4;
}

/* Stop a close's pending wake (the ctx is going). */
static void ssh_cancel_wake(HlAsyncCtx *ctx, HlAsyncBackendCtx *loop)
{
    if (ctx->detached_timer > 0 && loop)
        hl_async_backend()->timer_cancel(loop, (uint64_t)ctx->detached_timer);
    ctx->detached_timer = 0;
}

/* Hand a parked coroutine back, once. Only ever from the loop: the stream's
 * own op resuming (ssh_on_resume), or the wake a close scheduled
 * (ssh_wake_fire). hl_lua_async_resume assumes a loop-level call - it runs the
 * stale-transaction guard, re-arms the budget and deadline, and clears
 * active_co / active_conn - so resuming from inside another coroutine's run
 * would roll back THAT run's transaction and leave it unable to wait. */
static void ssh_unpark(HlLuaSshStream *o)
{
    HlAsyncCtx *ctx = o->ctx;
    if (!ctx) return;
    o->ctx = NULL;                 /* one resume per park */
    ssh_cancel_wake(ctx, o->loop); /* ctx is freed below: no wake may name it */

    /* Same split as worker_wasm.c: a detached (app.main) caller has no
     * connection to hand back, an attached one does. */
    if (ctx->detached)
        hl_async_ctx_resume_detached(ctx);
    else
        hl_net_op_complete(ctx->net_ctx, (HlSuspendOp *)&ctx->op);
}

/* The deferred half of a close that had a coroutine parked on the stream, on
 * the loop (the shape of hull._wake's slot_wake_fire). The ctx is still parked:
 * a cancelled request or a teardown cancels this timer before it frees the
 * ctx. ctx->driver is the handle, which the parked coroutine's own stack
 * keeps alive. */
static void ssh_wake_fire(void *user_data)
{
    HlAsyncCtx *ctx = (HlAsyncCtx *)user_data;
    HlLuaSshStream *o = (HlLuaSshStream *)ctx->driver;
    ctx->detached_timer = 0;       /* fired: nothing to cancel any more */
    if (o && o->ctx == ctx) ssh_unpark(o);
}

static int lua_ssh_close(lua_State *L)
{
    require_stdlib_caller(L);
    HlLuaSshStream *o = check_stream(L);
    if (o->s) {
        /* A read or write parked on this stream is waiting for a wake-up the
         * close below retracts with the stream's op, so it has to be handed
         * back explicitly - but from the loop, not from inside this caller's
         * run (audit 18 M3: resumed here, the waiter's resume rolled back the
         * CLOSER's transaction, re-armed its budget and cleared active_co, so
         * the closer could no longer wait). Scheduled before anything is
         * touched, so a failure leaves the stream as it was. The ctx stays
         * parked (o->ctx) until the timer fires; a cancelled request or a
         * teardown cancels the timer first. */
        if (o->ctx && o->ctx->detached_timer == 0) {
            uint64_t tid = o->loop
                ? hl_async_backend()->timer_add(o->loop, 0, ssh_wake_fire, o->ctx)
                : 0;
            if (tid == 0)
                return luaL_error(L, "ssh: failed to schedule the close");
            o->ctx->detached_timer = (int64_t)tid;
        }
        /* The resumed coroutine's retry finds the stream gone and returns
         * "connection closed" instead of parking again. */
        hl_net_stream_close(o->s);
        hl_net_stream_set_user(o->s, NULL);
        hl_net_stream_free(o->s);
        o->s = NULL;
    }
    return 0;
}

static int lua_ssh_gc(lua_State *L)
{
    HlLuaSshStream *o = luaL_checkudata(L, 1, HL_LUA_SSH_MT);
    /* Nothing is parked here (below); were a wait left, its wake and its owner
     * must not reach this userdata. */
    if (o->ctx) {
        ssh_cancel_wake(o->ctx, o->loop);
        o->ctx->driver = NULL;
        o->ctx = NULL;
    }
    if (o->s) {
        /* NOT ssh_unpark here: resuming a coroutine from a finalizer is not
         * something the runtime guarantees. It is also unnecessary - while a
         * read is parked, the coroutine's own stack holds this userdata, so
         * it is not collectable and this cannot run. If both the coroutine
         * and the userdata have become garbage together, there is nobody
         * left to resume. */
        hl_net_stream_set_user(o->s, NULL);
        hl_net_stream_close(o->s);
        hl_net_stream_free(o->s);
        o->s = NULL;
    }
    return 0;
}

/* ── parking ────────────────────────────────────────────────────────── */

/* The loop finished what the stream was waiting on. Walk op -> stream -> this
 * binding's state (the seam in cap/net_stream.h exists for exactly this) and
 * hand the coroutine back to the runtime. */
static void ssh_on_resume(HlAsyncOp *op)
{
    HlNetStream *s = hl_net_stream_from_op(op);
    HlLuaSshStream *o = s ? hl_net_stream_user(s) : NULL;
    if (!o) return;
    ssh_unpark(o);                 /* one resume per park, see above */
}

/* The HTTP request a handler was parked in has gone away (client disconnect,
 * server shutdown) and Keel is cancelling it; hl_async_ctx_cancel below frees
 * the ctx. Before that happens, the stream must stop pointing at it: its own
 * op is still armed, and the next bytes from the peer would otherwise resume
 * a freed ctx through ssh_unpark.
 *
 * The stream is closed as well, not just detached. The coroutine was stopped
 * part-way through an SSH exchange - a packet half-read, a channel half-open -
 * so whatever the connection's protocol state is now, nothing can vouch for
 * it; the next caller gets "closed" rather than a corrupt stream. Closing also
 * completes the stream's op, so it can be armed again. */
static void ssh_on_request_cancel(KlAsyncOp *kop, void *user_data)
{
    (void)kop;
    HlAsyncCtx *ctx = (HlAsyncCtx *)user_data;
    HlLuaSshStream *o = (HlLuaSshStream *)ctx->driver;
    if (o && o->ctx == ctx) {
        o->ctx = NULL;
        ssh_cancel_wake(ctx, o->loop);    /* a close's pending wake */
        if (o->s) hl_net_stream_close(o->s);
    }
    hl_async_ctx_cancel(ctx);
}

/* A detached (app.main, timer, task) park still pending when the runtime
 * shuts down (HlAsyncCtx.on_shutdown, audit 14): the same as a cancelled
 * request - the stream stops pointing at the ctx and is closed - before
 * hl_async_ctx_cancel releases the coroutine. */
static void ssh_on_shutdown(HlAsyncCtx *ctx, HlAsyncBackendCtx *loop)
{
    HlLuaSshStream *o = (HlLuaSshStream *)ctx->driver;
    if (o && o->ctx == ctx) {
        o->ctx = NULL;
        ssh_cancel_wake(ctx, loop);       /* a close's pending wake */
        if (o->s) hl_net_stream_close(o->s);
    }
}

/* Park the calling coroutine on the stream's pending op. Returns 0 on success,
 * -1 if the park could not be armed - the caller must then report an error
 * rather than yield, because nothing would ever resume it.
 *
 * One park per stream: the entry points refuse a second caller before they
 * touch the stream (see ssh_busy), and this re-checks so the invariant does
 * not rest on every caller remembering. */
static int ssh_park(HlLua *lua, HlLuaSshStream *o)
{
    if (o->ctx) return -1;
    HlAsyncOp *op = hl_net_stream_pending_op(o->s);
    if (!op) return -1;            /* nothing pending: resuming would hang */

    const HlAsyncBackend *be = hl_async_backend();
    if (!be || !be->op_suspend || !be->op_cancel) return -1;

    HlAsyncCtx *ctx = hl_async_ctx_create(lua->server, lua->base.net_ctx,
                                          lua->base.alloc);
    if (!ctx) return -1;

    /* The continuation pushes nothing: each entry point re-reads the stream
     * after resuming, so the result comes from the retry rather than being
     * smuggled across the yield. */
    HlAsyncCont *cont = hl_lua_async_cont_create(lua, lua->base.alloc, NULL);
    if (!cont) {
        hl_async_ctx_free(ctx);
        return -1;
    }
    ctx->cont     = cont;
    ctx->detached = (lua->active_conn == NULL);
    ctx->driver   = o;             /* for ssh_on_request_cancel; not owned */
    ctx->op.on_cancel = ssh_on_request_cancel;

    hl_net_stream_set_user(o->s, o);
    op->on_resume = ssh_on_resume;
    op->on_cancel = ssh_on_resume;   /* a cancel must still un-park the coro */

    /* Two suspensions, in an order chosen so a failure never has to undo the
     * one that cannot be undone quietly.
     *
     * The stream's op with the async backend FIRST. That is what makes the
     * wake-up reach us at all - cap/net_stream.c's wake() calls op_complete,
     * which finds nothing to schedule unless op_suspend created per-op state -
     * and it is retracted silently by op_cancel.
     *
     * The HTTP request (attached callers only) LAST. Keel owns an op once it
     * is suspended, and cancelling it runs on_cancel, which frees the ctx:
     * unwinding that by hand after a later failure would free it twice. */
    if (be->op_suspend(lua->base.async_ctx, op) != 0) {
        cont->destroy(cont);
        hl_async_ctx_free(ctx);
        return -1;
    }
    if (!ctx->detached &&
        hl_net_op_suspend(lua->base.net_ctx, (HlReqHandle *)lua->active_conn,
                          (HlSuspendOp *)&ctx->op) < 0) {
        be->op_cancel(lua->base.async_ctx, op);
        cont->destroy(cont);
        hl_async_ctx_free(ctx);
        return -1;
    }

    /* Published only once both are armed: nothing can reach it before then,
     * because op_complete defers its resume to a later tick. */
    o->ctx = ctx;
    o->loop = lua->base.async_ctx;
    if (ctx->detached) {
        ctx->on_shutdown = ssh_on_shutdown;
        hl_lua_async_track(lua, ctx);
    }
    return 0;
}

/* A second coroutine using a stream that already has one parked on it (two
 * requests sharing a module-level connection, say). Refused before anything
 * is touched: a read would overwrite the parked read's size, and a write the
 * parked write's anchored bytes - which the first writer's retry would then
 * send as its own. The SSH layer above has one reader per connection, so the
 * refusal names the caller's mistake rather than queueing behind it. */
static int ssh_busy(lua_State *L, const HlLuaSshStream *o)
{
    /* A closed stream's waiter may still be due its wake; a new caller just
     * gets "closed" from the step below. */
    if (!o->ctx || !o->s) return 0;
    /* (nil, message, "busy"): the code as the third value, as a transport
     * failure carries its own, so the protocol layer never matches the prose
     * (audit 36). */
    lua_pushnil(L);
    lua_pushstring(L, "busy: another coroutine is waiting on this connection");
    lua_pushstring(L, HL_REFUSAL_BUSY);
    return 1;
}

/* ── read / write ───────────────────────────────────────────────────── */

/* Both entry points are shaped the same way: try, and on AGAIN park and retry
 * the identical operation after resuming. The retry is safe because read
 * consumes nothing when it reports AGAIN and write is all-or-none, so neither
 * can half-apply and then repeat. */

static int ssh_read_step(lua_State *L, HlLuaSshStream *o);

static int lua_ssh_read_k(lua_State *L, int status, lua_KContext kctx)
{
    (void)status;
    if (!hl_lua_async_k_ok(L))   /* audit 33: kctx may be freed */
        return luaL_error(L, "%s: this wait was abandoned", "ssh read");
    return ssh_read_step(L, (HlLuaSshStream *)kctx);
}

static int ssh_read_step(lua_State *L, HlLuaSshStream *o)
{
    if (!o->s) return push_net_err(L, HL_NET_E_CLOSED);

    luaL_Buffer b;
    char *p = luaL_buffinitsize(L, &b, o->want);
    long n  = hl_net_stream_read(o->s, p, o->want);

    if (n >= 0) {
        luaL_pushresultsize(&b, (size_t)n);   /* 0 is a clean EOF */
        return 1;
    }
    luaL_pushresultsize(&b, 0);
    lua_pop(L, 1);                            /* drop the empty result */

    if (n != HL_NET_E_AGAIN)
        return push_net_err(L, (int)n);

    hl_lua_check_can_wait(L, "ssh read");
    HlLua *lua = get_hl_lua(L);
    if (!lua || ssh_park(lua, o) != 0)
        return push_err(L, "cannot wait for data");
    return lua_yieldk(L, 0, (lua_KContext)o, lua_ssh_read_k);
}

static int lua_ssh_read(lua_State *L)
{
    require_stdlib_caller(L);
    HlLuaSshStream *o = check_stream(L);
    if (ssh_busy(L, o)) return 3;
    lua_Integer want = luaL_optinteger(L, 2, 4096);
    if (want <= 0) return push_err(L, "read size must be positive");

    /* The buffer is sized from `want` before a byte arrives, so a size taken
     * from a peer's length field would allocate that much up front. A read is
     * allowed to be short, and the stream never holds more than its read cap
     * (left at the default by connect below), so asking beyond it is only
     * ever an allocation, never more data. */
    if ((lua_Unsigned)want > HL_NET_READ_CAP_DEFAULT)
        want = (lua_Integer)HL_NET_READ_CAP_DEFAULT;

    o->want = (size_t)want;
    return ssh_read_step(L, o);
}

static int ssh_write_step(lua_State *L, HlLuaSshStream *o, int ud_idx);

static int lua_ssh_write_k(lua_State *L, int status, lua_KContext kctx)
{
    (void)status;
    if (!hl_lua_async_k_ok(L))   /* audit 33: kctx may be freed */
        return luaL_error(L, "%s: this wait was abandoned", "ssh write");
    /* The userdata is back at the bottom of the stack on resume. */
    return ssh_write_step(L, (HlLuaSshStream *)kctx, 1);
}

static int ssh_write_step(lua_State *L, HlLuaSshStream *o, int ud_idx)
{
    if (!o->s) return push_net_err(L, HL_NET_E_CLOSED);

    if (lua_getiuservalue(L, ud_idx, SSH_UV_WRITE_BUF) != LUA_TSTRING) {
        lua_pop(L, 1);
        return push_err(L, "nothing to write");
    }
    size_t len;
    const char *data = lua_tolstring(L, -1, &len);
    int rc = hl_net_stream_write(o->s, data, len);
    lua_pop(L, 1);                            /* the anchored buffer */

    if (rc == HL_NET_OK) {
        lua_pushnil(L);
        lua_setiuservalue(L, ud_idx, SSH_UV_WRITE_BUF);   /* release it */
        lua_pushboolean(L, 1);
        return 1;
    }
    if (rc != HL_NET_E_AGAIN)
        return push_net_err(L, rc);

    hl_lua_check_can_wait(L, "ssh write");
    HlLua *lua = get_hl_lua(L);
    if (!lua || ssh_park(lua, o) != 0)
        return push_err(L, "cannot wait for send capacity");
    return lua_yieldk(L, 0, (lua_KContext)o, lua_ssh_write_k);
}

static int lua_ssh_write(lua_State *L)
{
    require_stdlib_caller(L);
    HlLuaSshStream *o = check_stream(L);
    if (ssh_busy(L, o)) return 3;
    size_t len;
    luaL_checklstring(L, 2, &len);
    if (!len) { lua_pushboolean(L, 1); return 1; }

    /* Anchor the bytes on the handle so a parked retry still has them. */
    lua_pushvalue(L, 2);
    lua_setiuservalue(L, 1, SSH_UV_WRITE_BUF);
    return ssh_write_step(L, o, 1);
}

/* ── connect ────────────────────────────────────────────────────────── */

static int ssh_connect_step(lua_State *L, HlLuaSshStream *o);

static int lua_ssh_connect_k(lua_State *L, int status, lua_KContext kctx)
{
    (void)status;
    if (!hl_lua_async_k_ok(L))   /* audit 33: kctx may be freed */
        return luaL_error(L, "%s: this wait was abandoned", "ssh connect");
    return ssh_connect_step(L, (HlLuaSshStream *)kctx);
}

static int ssh_connect_step(lua_State *L, HlLuaSshStream *o)
{
    int rc = hl_net_stream_connect_result(o->s);
    if (rc == HL_NET_OK) return 1;             /* the handle is on the stack */

    if (rc == HL_NET_E_AGAIN) {
        hl_lua_check_can_wait(L, "ssh connect");
        HlLua *lua = get_hl_lua(L);
        if (!lua || ssh_park(lua, o) != 0)
            return push_err(L, "cannot wait for the connection");
        return lua_yieldk(L, 0, (lua_KContext)o, lua_ssh_connect_k);
    }

    /* Terminal failure. Release the stream now rather than leaving a dead
     * handle for __gc: the caller is getting an error, not a connection. */
    int en = hl_net_stream_connect_errno(o->s);
    hl_net_stream_set_user(o->s, NULL);
    hl_net_stream_free(o->s);
    o->s = NULL;
    return push_net_connect_err(L, rc, en);
}

/*
 * _stream.connect{ host=, port=, user=, timeout_ms=,
 *                  via = { host=, port=, tls=, tls_hostname= } }
 *     -> handle | nil, err
 *
 * `host`/`port`/`user` always name the SSH DESTINATION, whether or not a
 * relay is used: they are what the grant, the host key and the login are
 * about. `via`, when present, names the machine a socket is actually opened
 * to, and the bytes that come back are the relay's, not SSH's - wrapping them
 * is the caller's job (hull.ssh.ws_stream).
 *
 * Refused unless the caller is stdlib AND the manifest grants the exact
 * destination and login - and, with a relay, the relay too. The order
 * matters: the caller check first, so an application probing this bridge
 * learns nothing about the grant.
 */
/* An optional integer option at the top of the stack, within [lo, hi]. Returns
 * it, or -1 when present and out of range (or not an integer). A cast to int
 * alone would wrap: port 2^32 + 22 became 22, which the policy then checked
 * and the connect then used - consistent, so not a bypass, but not the port
 * that was asked for either. */
static long opt_int_in(lua_State *L, lua_Integer def, lua_Integer lo, lua_Integer hi)
{
    if (lua_isnoneornil(L, -1)) return (long)def;
    /* A Lua integer only (audit 39): lua_tointegerx also converts strings
     * ("22e2" -> 2200, the port the grant was checked against) and floats,
     * while the stdlib wrote the same value into a relay's destination
     * header with tostring - "10.0.0.1:22e2", which a relay that reads the
     * port with atoi / strtol dialled as port 22. */
    if (!lua_isinteger(L, -1)) return -1;
    lua_Integer v = lua_tointeger(L, -1);
    if (v < lo || v > hi) return -1;
    return (long)v;
}

static int lua_ssh_connect(lua_State *L)
{
    require_stdlib_caller(L);
    HlLua *notify_lua = get_hl_lua(L);
    if (notify_lua && notify_lua->notification_co)
        return hl_lua_refuse(L, HL_LUA_REFUSAL_WAIT
                             "ssh.connect cannot start in an abort notification");

    luaL_checktype(L, 1, LUA_TTABLE);
    lua_settop(L, 1);
    /* The handle first, holding no stream yet: made after hl_cap_ssh_open,
     * running out of memory for it raised past a live stream (descriptor +
     * connect op), which then leaked. __gc copes with a NULL stream. */
    HlLuaSshStream *o = lua_newuserdatauv(L, sizeof *o, 1);
    memset(o, 0, sizeof *o);
    o->want = 4096;
    luaL_setmetatable(L, HL_LUA_SSH_MT);
    int base = lua_gettop(L);

    lua_getfield(L, 1, "host");
    const char *host = lua_tostring(L, -1);
    lua_getfield(L, 1, "port");
    long port = opt_int_in(L, 22, 1, 65535);
    lua_getfield(L, 1, "user");
    const char *user = lua_tostring(L, -1);
    lua_getfield(L, 1, "timeout_ms");
    long timeout = opt_int_in(L, SSH_CONNECT_MS_DEF, 1, 24L * 3600 * 1000);
    if (port < 0 || timeout < 0) {
        lua_settop(L, base);
        return push_err(L, port < 0 ? "ssh: port must be an integer 1..65535"
                                    : "ssh: timeout_ms must be an integer 1..86400000");
    }
    /* The dial's own deadline is clamped (audit 35): a connect held for up
     * to 24 h kept its sockets and its live-stream slot all that time. The
     * stdlib's handshake deadline keeps the caller's full value. */
    if (timeout > HL_SSH_CONNECT_MS_MAX) timeout = HL_SSH_CONNECT_MS_MAX;

    /* The relay, if any. Its strings stay on the stack until after connect:
     * cfg.host and cfg.tls_hostname are BORROWED for the duration of the
     * call, so popping them first would hand the transport freed memory. */
    const char *via_host = NULL, *via_sni = NULL;
    int via_port = 0, via_tls = 0, has_via = 0;
    lua_getfield(L, 1, "via");
    if (!lua_isnil(L, -1) && !lua_istable(L, -1)) {
        /* Refuse rather than fall through. A `via` that is present but not a
         * table would otherwise be ignored, and the connection would go
         * DIRECT - a caller that asked to reach a host through a relay, and
         * whose credentials live in that relay's headers, would never find
         * out. Same reasoning as the tls downgrade refused below. */
        lua_settop(L, base);
        return push_err(L, "ssh: via must be a table");
    }
    if (lua_istable(L, -1)) {
        int v = lua_gettop(L);
        has_via = 1;
        lua_getfield(L, v, "host");
        via_host = lua_tostring(L, -1);
        lua_getfield(L, v, "port");
        long vp = opt_int_in(L, 443, 1, 65535);
        if (vp < 0) {
            lua_settop(L, base);
            return push_err(L, "ssh: via.port must be an integer 1..65535");
        }
        via_port = (int)vp;
        lua_getfield(L, v, "tls");
        via_tls = lua_toboolean(L, -1);
        lua_getfield(L, v, "tls_hostname");
        via_sni = lua_tostring(L, -1);
    }

    HlLua *lua = get_hl_lua(L);
    if (!lua) { lua_settop(L, base); return push_err(L, "no runtime"); }

    /* The grants, the relay's TLS and the dial are the capability's
     * (cap/ssh.c); this binding only parses and reports. */
    HlSshOpen req = {
        .host = host, .port = (int)port, .user = user,
        .connect_ms = (int)timeout,
        .via = has_via, .via_host = via_host, .via_port = via_port,
        .via_tls = via_tls, .via_tls_hostname = via_sni,
    };
    HlSshEnv env = {
        .policy     = lua->base.ssh_policy,
        .client_tls = lua->base.client_tls,
        .alloc      = lua->base.alloc,
        .async      = lua->base.async_ctx,
        .pool       = lua->base.thread_pool,
    };
    HlNetStream *s = NULL;
    const char *why = NULL;
    int rc = hl_cap_ssh_open(&env, &req, &s, &why);
    if (rc == HL_NET_E_LIMIT) {
        /* Live streams are capped (HL_SSH_MAX_LIVE_STREAMS, audit 35), and a
         * stream the app dropped without close() holds its slot until it is
         * collected: collect once and retry, as kv.open and blob do. The
         * option strings the request borrows are still on the stack (each is
         * reachable from it), so the collection frees none of them, and the
         * handle at `base` holds no stream yet. A slot a collected stream
         * gives back only after its in-flight connect op lets go is not
         * waited for. */
        lua_gc(L, LUA_GCCOLLECT);
        why = NULL;
        rc = hl_cap_ssh_open(&env, &req, &s, &why);
    }
    lua_settop(L, base);                 /* every option lookup, at once */

    if (!s) {
        if (rc == HL_NET_E_LIMIT) {
            push_err(L, why);
            lua_pushstring(L, "too_many_streams");
            return 3;
        }
        if (rc == HL_NET_E_DENIED) {
            push_err(L, why);
            lua_pushstring(L, "denied");   /* the manifest said no */
            return 3;
        }
        if (why) return push_err(L, why);
        return push_net_err(L, rc);
    }

    o->s = s;                            /* the handle at `base` owns it now */
    hl_net_stream_set_user(s, o);

    return ssh_connect_step(L, o);
}

/* ── registration ───────────────────────────────────────────────────── */

/* stream:deadline(ms) / stream:wait(ms): the two bounds in cap/net_stream.h.
 * Neither ends the stream; an expiry comes back from the read or write it
 * interrupted as (nil, message, "deadline" | "timeout"). 0 clears. */
static int bound_arg(lua_State *L)
{
    lua_Integer ms = luaL_checkinteger(L, 2);
    if (ms < 0 || ms > 24LL * 3600 * 1000)
        luaL_error(L, "ssh: a wait bound must be 0..86400000 ms");
    return (int)ms;
}

static int lua_ssh_deadline(lua_State *L)
{
    require_stdlib_caller(L);
    HlLuaSshStream *o = check_stream(L);
    int ms = bound_arg(L);
    if (o->s) hl_net_stream_deadline(o->s, ms);
    return 0;
}

static int lua_ssh_wait(lua_State *L)
{
    require_stdlib_caller(L);
    HlLuaSshStream *o = check_stream(L);
    int ms = bound_arg(L);
    if (o->s) hl_net_stream_wait(o->s, ms);
    return 0;
}

static const luaL_Reg ssh_stream_methods[] = {
    {"read",     lua_ssh_read},
    {"write",    lua_ssh_write},
    {"close",    lua_ssh_close},
    {"deadline", lua_ssh_deadline},
    {"wait",     lua_ssh_wait},
    {NULL, NULL}
};

static const luaL_Reg ssh_module[] = {
    {"connect", lua_ssh_connect},
    {NULL, NULL}
};

int luaopen_hull_ssh_stream(lua_State *L)
{
    /* Handle metatable: __index = methods, __gc = finalizer. A dropped handle
     * closes its stream, so an abandoned connection never leaks a descriptor. */
    luaL_newmetatable(L, HL_LUA_SSH_MT);
    lua_pushcfunction(L, lua_ssh_gc);
    lua_setfield(L, -2, "__gc");
    /* Locked: with getmetatable(h).__gc reachable, a handle's stream could be
     * freed while a coroutine is parked on it. */
    lua_pushliteral(L, "locked");
    lua_setfield(L, -2, "__metatable");
    hl_lua_newlib(L, ssh_stream_methods);
    lua_setfield(L, -2, "__index");
    lua_pop(L, 1);

    hl_lua_newlib(L, ssh_module);
    return 1;
}

#else  /* !HL_ENABLE_HTTP_CLIENT */

/* Nothing to bind: the guard matches where the module is registered
 * (http_register.c, under the same flag), and on a pure-compute build
 * cap/net_stream.c is filtered out of CAP_SRCS entirely. The resolver refuses
 * `hull/ssh@1` on such a build, so an app gets a clear message rather than a
 * link error. A translation unit has to declare something, hence the typedef.
 *
 * The object is still produced, because the http-lua feature archive names it.
 */
typedef int hl_mod_ssh_unused;

#endif /* HL_ENABLE_HTTP_CLIENT */
