/* mod_unix_socket.c - hull.net.unix-socket module: one request / response exchange over a
 * Unix-domain socket the manifest's net.unix_socket.paths declares (cap/unix_sock.h)
 *
 *   local unix_socket = require("hull.net.unix-socket")
 *   local body, err, code = unix_socket.exchange("/run/hs-tp-watch/svc-a/whole.sock",
 *       { request = "", max_bytes = 65536, timeout_ms = 3000 })
 *
 * Connects, writes `request` (if any; the write side is then shut so the
 * peer reads EOF), reads until the peer closes, closes. Returns the bytes
 * (a string). An exchange that fails - nothing listening, the deadline, an
 * answer longer than max_bytes, a broken connection - returns nil, a
 * message and a code ("connect_failed", "timeout", "too_large",
 * "io_error"). A path no entry admits, or one that runs through a symbolic
 * link, raises coded denied; too many exchanges in flight raises coded busy;
 * a call that may not wait here raises coded wait_refused.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "mod_buffer.h"   /* get_hl_lua */
#include "mod_unix_socket.h"
#include "refusal.h"
#include "hull/cap/unix_sock.h"
#include "hull/cap/run_watchdog.h"    /* hl_run_deadline_clamp_ms */
#include "hull/shared/async.h"
#include "hull/shared/offheap.h"
#include "hull/shared/work_charge.h"
#include "hull/net_backend.h"
#include "internal.h"   /* hl_lua_check_can_wait, hl_lua_can_wait, hl_lua_async_k_ok */

#include <lauxlib.h>
#include <stdlib.h>
#include <string.h>

/* An integer option in [1, @p max], else a raise. */
static lua_Integer opt_int(lua_State *L, int opts, const char *key,
                           lua_Integer dflt, lua_Integer max)
{
    lua_pushstring(L, key);
    lua_rawget(L, opts);
    lua_Integer v = dflt;
    if (!lua_isnil(L, -1)) {
        if (!lua_isinteger(L, -1))
            luaL_error(L, "unix_socket.exchange: %s must be an integer", key);
        v = lua_tointeger(L, -1);
        if (v < 1 || v > max)
            luaL_error(L, "unix_socket.exchange: %s must be between 1 and %d", key, (int)max);
    }
    lua_pop(L, 1);
    return v;
}

/* The push of a finished exchange (it must not raise): the answer for OK,
 * nil otherwise; lua_unix_k makes the return values. */
// cppcheck-suppress constParameterCallback
static void lua_unix_push(lua_State *L, void *driver)
{
    const HlUnixExchange *x = driver;
    if (!x || hl_unix_exchange_status(x) != HL_UNIX_X_OK) { lua_pushnil(L); return; }
    size_t len = 0;
    const uint8_t *p = hl_unix_exchange_data(x, &len);
    lua_pushlstring(L, (const char *)p, len);
}

static int lua_unix_k(lua_State *L, int status, lua_KContext kctx)
{
    (void)status;
    if (!hl_lua_async_k_ok(L))   /* audit 33: kctx may be freed */
        return luaL_error(L, "unix_socket.exchange: this wait was abandoned");
    const HlUnixExchange *x = (const HlUnixExchange *)kctx;
    int st = hl_unix_exchange_status(x);
    if (st == HL_UNIX_X_OK && lua_type(L, -1) == LUA_TSTRING) {
        /* The answer is charged on the way in, 1 unit per 8 bytes. */
        size_t len = 0;
        (void)lua_tolstring(L, -1, &len);
        lua_hlwork(L, (size_t)hl_work_bytes_units((uint64_t)len), 0);
        return 1;
    }
    lua_pushnil(L);
    lua_pushstring(L, hl_unix_exchange_message(x));
    lua_pushstring(L, hl_unix_x_code(st == HL_UNIX_X_OK ? HL_UNIX_X_IO : st));
    return 3;
}

/* unix_socket.exchange(path, opts?) -> bytes | nil, message, code
 * opts = { request = string, max_bytes = N, timeout_ms = N } */
static int lua_unix_exchange(lua_State *L)
{
    size_t path_len = 0;
    const char *path = luaL_checklstring(L, 1, &path_len);
    if (strlen(path) != path_len)
        return hl_lua_refuse(L, HL_LUA_REFUSAL_DENIED "unix_socket.exchange: the path holds a NUL");
    if (!lua_isnoneornil(L, 2)) luaL_checktype(L, 2, LUA_TTABLE);
    lua_settop(L, 2);

    /* opts, read raw (lua_next / lua_rawget: no metamethods): a typo is
     * never a silent no-op. */
    const char *req = NULL;
    size_t req_len = 0;
    lua_Integer max_bytes = HL_UNIX_DEFAULT_MAX_BYTES;
    lua_Integer timeout_ms = HL_UNIX_DEFAULT_TIMEOUT_MS;
    if (lua_istable(L, 2)) {
        lua_pushnil(L);
        while (lua_next(L, 2) != 0) {
            const char *k = lua_type(L, -2) == LUA_TSTRING ? lua_tostring(L, -2) : NULL;
            if (!k || (strcmp(k, "request") != 0 && strcmp(k, "max_bytes") != 0 &&
                       strcmp(k, "timeout_ms") != 0))
                return luaL_error(L, "unix_socket.exchange: unknown option (request, "
                                  "max_bytes, timeout_ms)");
            lua_pop(L, 1);
        }
        lua_pushliteral(L, "request");
        lua_rawget(L, 2);
        if (!lua_isnil(L, -1)) {
            if (lua_type(L, -1) != LUA_TSTRING)
                return luaL_error(L, "unix_socket.exchange: request must be a string");
            req = lua_tolstring(L, -1, &req_len);
        }
        lua_pop(L, 1);   /* still referenced by opts: the bytes stay valid */
        if (req_len > HL_UNIX_REQUEST_MAX)
            return luaL_error(L, "unix_socket.exchange: request is longer than %d bytes",
                              (int)HL_UNIX_REQUEST_MAX);
        max_bytes = opt_int(L, 2, "max_bytes", max_bytes, HL_UNIX_MAX_BYTES_CEIL);
        timeout_ms = opt_int(L, 2, "timeout_ms", timeout_ms, HL_UNIX_TIMEOUT_MAX_MS);
    }

    /* The floor (socket, connect, the loop's watcher and timer) and the
     * request's bytes, before anything is dialled. */
    lua_hlwork(L, (size_t)(HL_WORK_UNIX_EXCHANGE_UNITS +
                           hl_work_bytes_units((uint64_t)req_len)), 0);

    HlLua *lua = get_hl_lua(L);
    const HlUnixSockSet *set = lua ? lua->base.unix_sockets : NULL;
    char dial[HL_UNIX_PATH_MAX];
    int i = set ? hl_unix_sock_find(set, path, dial) : -1;
    if (i == -2)
        return hl_lua_refuse(L, HL_LUA_REFUSAL_DENIED "unix_socket.exchange: '%s' resolves "
                             "to a path longer than a socket path can be", path);
    if (i < 0)
        return hl_lua_refuse(L, HL_LUA_REFUSAL_DENIED "unix_socket.exchange: '%s' is not "
                             "declared in the manifest's net.unix_socket.paths", path);
    if (!hl_unix_sock_path_ok(set, i, dial))
        return hl_lua_refuse(L, HL_LUA_REFUSAL_DENIED "unix_socket.exchange: '%s' runs "
                             "through a symbolic link or is not a socket", path);

    if (!lua->base.async_ctx)
        return luaL_error(L, "unix_socket.exchange: no event loop");
    /* The deadline, clamped to what is left of the run's. */
    uint64_t ms = hl_run_deadline_clamp_ms((uint64_t)timeout_ms);
    if (ms == 0) ms = 1;   /* nothing left: the exchange's own timer reports it */

    /* Admission: the in-flight cap, then the request copy and the answer's
     * buffer held on the VM's off-heap total under its heap limit. */
    if (lua->base.unix_inflight >= HL_UNIX_MAX_INFLIGHT)
        return hl_lua_refuse(L, HL_LUA_REFUSAL_BUSY "unix_socket.exchange: too many "
                             "exchanges in flight (at most %d per VM)",
                             HL_UNIX_MAX_INFLIGHT);
    HlOffheapHold hold = {0};
    if (hl_offheap_take(&hold, &lua->wasm_buf_bytes, lua->mem_limit,
                        req_len + (size_t)max_bytes) != 0)
        return hl_lua_refuse(L, HL_LUA_REFUSAL_BUSY "unix_socket.exchange: the exchange "
                             "would take the VM's off-heap copies past its heap limit");

    /* No app code from here to the park. */
    if (!hl_lua_can_wait(L)) {
        hl_offheap_drop(&hold);                 /* before the raise below */
        hl_lua_check_can_wait(L, "unix_socket.exchange");
        return hl_lua_refuse(L, HL_LUA_REFUSAL_WAIT "unix_socket.exchange cannot wait here");
    }

    HlAsyncCtx *ctx = hl_async_ctx_create(lua->server, lua->base.net_ctx,
                                          lua->base.alloc);
    if (!ctx) {
        hl_offheap_drop(&hold);
        return luaL_error(L, "unix_socket.exchange: out of memory");
    }
    ctx->detached = (lua->active_conn == NULL);
    ctx->hold = hold;                           /* given back when the ctx goes */
    ctx->inflight = &lua->base.unix_inflight;
    lua->base.unix_inflight++;
    char why[192];
    if (hl_unix_op_start(ctx, lua->base.async_ctx, dial, req, req_len,
                         (size_t)max_bytes, (uint32_t)ms, why, sizeof why) != 0) {
        hl_async_ctx_free(ctx);     /* no driver, no cont: the hold + slot go back */
        return luaL_error(L, "%s", why);
    }
    HlUnixExchange *x = ctx->driver;

    extern HlAsyncCont *hl_lua_async_cont_create(HlLua *, HlAllocator *,
                                                   HlLuaPushResultFn);
    HlAsyncCont *cont = hl_lua_async_cont_create(lua, lua->base.alloc, lua_unix_push);
    if (!cont) {
        hl_async_ctx_cancel(ctx);   /* frees the exchange: the socket closes */
        return luaL_error(L, "unix_socket.exchange: out of memory");
    }
    ctx->cont = cont;
    if (!ctx->detached) {
        if (hl_net_op_suspend(lua->base.net_ctx, (HlReqHandle *)lua->active_conn,
                              (HlSuspendOp *)&ctx->op) < 0) {
            /* As compute.async: no cancel() (dispatch unrefs the handler). */
            ctx->cont->destroy(ctx->cont);
            ctx->cont = NULL;
            hl_async_ctx_cancel(ctx);
            return luaL_error(L, "unix_socket.exchange: failed to suspend connection");
        }
    } else {
        /* No request holds it: a teardown cancels it, and the exchange's
         * free closes the socket. */
        hl_async_ctx_track(ctx, &lua->base.async_live);
    }
    return lua_yieldk(L, 0, (lua_KContext)x, lua_unix_k);
}

static const luaL_Reg unix_socket_funcs[] = {
    {"exchange", lua_unix_exchange},
    {NULL, NULL}
};

int luaopen_hull_net_unix_socket(lua_State *L)
{
    hl_lua_newlib(L, unix_socket_funcs);
    return 1;
}
