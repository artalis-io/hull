/*
 * bindings_response.c - the res:* response helpers, extracted from bindings.c.
 *
 * Moved out (#114) so the core lua_rt_bindings.o holds ZERO Keel-response /
 * compress references (kl_http_response_*, hl_maybe_compress): those live only here,
 * on the HTTP side of the seam, composed into the `http` feature alongside
 * http_register.c.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "log.h"
#include "hull/keel_calls.h"
#include "res_stream.h"
#include "hull/shared/req_life.h"
#include "hull/runtime/lua.h"     /* HlLua, KlHttpResponse, hl_lua_make_response */
#include "hull/utils/compress.h"  /* hl_maybe_compress */
#include "hull/net_life.h"        /* hl_life_response: Keel's authority contract */
#include "hull/http_feature.h"    /* hl_lua_http_error_response (seam strong) */
#include "internal.h"             /* get_hl_lua_from_L (shared with bindings.c) */
#include "hull/limits/runtime.h"  /* HL_RES_HEADER_BYTES_MAX */
#include "hull/shared/res_headers.h" /* the cap, has / re-encode helpers */

#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"

#include <keel/http_response.h>
#include <keel/http_connection.h>  /* kl_http_conn_response (finalize seam) */
#include <keel/http_request.h>     /* kl_http_request_send_response (finalize seam) */

#include <string.h>

/* ── Response metatable name ────────────────────────────────────────── */

#define HL_RESPONSE_MT "HlResponse"

/* ── Response object ────────────────────────────────────────────────── */

/*
 * Response is a Lua userdata with a metatable providing methods:
 *   res:status(code)        → set status (chainable)
 *   res:header(name, val)   → add header (chainable)
 *   res:json(data, code?)   → send JSON response
 *   res:html(str)           → send HTML response
 *   res:text(str)           → send text response
 *   res:redirect(url, code) → HTTP redirect
 */

/* The userdata: the response, and the life of the request it belongs to
 * (shared/req_life.h). Used after its request is over - kept in a closure a
 * timer runs, stashed in a global - it fails closed instead of writing into a
 * response that was already sent, on a connection that may be gone. */
typedef struct {
    KlHttpResponse *res;     /* compared only: reached through hl_life_response */
    int             gzip_ok; /* its request's Accept-Encoding, read when made */
    HlReqLife      *life;    /* NULL: not tracked (always live) */
    int             streamed;
} HlLuaResUD;

/* The header lines each in-flight script entry's response started with
 * (res_headers.h, audits 11 / 12): its error answer keeps them. The list is
 * the runtime's own (HlLua.res_bases), freed with it. Event-loop thread only. */
void hl_lua_res_entry_begin(HlLua *lua, KlHttpResponse *res, const void *conn)
{
    if (lua) hl_res_base_begin(&lua->res_bases, res, conn);
}

void hl_lua_res_answered(HlLua *lua, KlHttpResponse *res)
{
    if (lua) hl_res_base_forget(&lua->res_bases, res);
}

static HlLuaResUD *check_response_ud(lua_State *L, int idx)
{
    HlLuaResUD *ud = (HlLuaResUD *)luaL_checkudata(L, idx, HL_RESPONSE_MT);
    if (!ud->res || !hl_req_life_live(ud->life))
        luaL_error(L, "res: the request this response belongs to has finished");
    if (ud->streamed)
        luaL_error(L, "res: the response is streamed (write through the stream object)");
    /* Keel's authority contract (net_life.h): inside a frame of the request,
     * or through its pending suspension's token, fetched again for every
     * call. A request waiting for its body has neither. */
    HlLua *hlua = get_hl_lua_from_L(L);
    if (!hlua || !hl_life_response(hlua->base.net_ctx, ud->life, hlua->frame_conn, ud->res))
        luaL_error(L, "res: this response can be written only from its request's "
                      "own code or while that request waits on an operation, not "
                      "while it waits for its body");
    return ud;
}

static KlHttpResponse *check_response(lua_State *L, int idx)
{
    return check_response_ud(L, idx)->res;
}

static int lua_res_gc(lua_State *L)
{
    HlLuaResUD *ud = (HlLuaResUD *)luaL_checkudata(L, 1, HL_RESPONSE_MT);
    hl_req_life_release(ud->life);
    ud->life = NULL;
    ud->res = NULL;
    return 0;
}

/* Room for one more "Name: value\r\n" in the response's headers, charged
 * (audit 9 M1). The header buffer is Keel's, outside the script heap, so
 * neither the heap limit nor the allocation charge saw it grow: a loop of
 * res:header grew it to all of memory. Raises past HL_RES_HEADER_BYTES_MAX
 * (hull/shared/res_headers.h, shared with the JS twin). */
static void res_header_room(lua_State *L, KlHttpResponse *res,
                            const char *what, size_t name_len,
                            size_t value_len)
{
    lua_hlcharge(L, 0, name_len + value_len);
    if (!hl_res_header_fits(res, name_len, value_len))
        luaL_error(L, "%s: the response's headers would exceed %d bytes",
                   what, (int)HL_RES_HEADER_BYTES_MAX);
}

/* kl_http_response_header. Keel's KL_HTTP_RESPONSE_MAX_HEADERS bound
 * raises: a header that is silently missing (a CSP, a Content-Type) fails
 * open. Every other refusal (a CR or LF in the value, a framing field,
 * Content-Encoding over a compressed body, a response already sent) is
 * dropped with a WARN, as before Keel 4.0 (not named in the log: the value
 * may be the part carrying a CR or LF). */
static void res_header_add(lua_State *L, KlHttpResponse *res,
                           const char *what, const char *name,
                           const char *value)
{
    if (kl_http_response_header(res, name, value) == 0) return;
    if (hl_res_header_value_has_crlf(value) || !hl_res_header_at_field_limit(res)) {
        log_warn("[hull] %s: a header was dropped - " HL_RES_HEADER_DROPPED_WHY,
                 what);
        return;
    }
    (void)luaL_error(L, "%s: the response cannot take this header (it holds "
                        "the most header fields a response may carry, %d)", what, (int)KL_HTTP_RESPONSE_MAX_HEADERS);
}

/* Add a header Hull itself sets (Content-Type, the default CSP, Location),
 * under the same cap as res:header. */
static void res_set_header(lua_State *L, KlHttpResponse *res,
                           const char *what, const char *name,
                           const char *value)
{
    res_header_room(L, res, what, strlen(name), strlen(value));
    res_header_add(L, res, what, name, value);
}

/* The Content-Type res:json / html / text set. An app's
 * res:header("Content-Type", ...) wins (as the CSP below), and there is only
 * ever one (audit 9) - but a Content-Type an earlier body call added is
 * Hull's own and is replaced: res:html then res:json kept text/html for the
 * JSON (audit 10). */
static void res_default_content_type(lua_State *L, HlLuaResUD *ud,
                                     const char *what, const char *value)
{
    /* Read from the response, not this object (audit 11): a middleware's
     * res:html and the handler's res:json are two objects, one response. */
    if (hl_res_content_type_prepare(ud->res))
        res_set_header(L, ud->res, what, "Content-Type", value);
}

/* A body set by res:json / res:html / res:text is copied out of the heap and
 * may be gzipped, inside one call (audit 9 M2): charged before the work,
 * a unit per 8 bytes (the rate of a digest; gzip costs more per byte than a
 * copy, and either may run), so calling them in a loop is not free. */
static void res_charge_body(lua_State *L, size_t len)
{
    lua_hlwork(L, len / 8, 0);
}

/* res:status(code) */
static int lua_res_status(lua_State *L)
{
    KlHttpResponse *res = check_response(L, 1);
    int code = (int)luaL_checkinteger(L, 2);
    kl_http_response_status(res, code);
    lua_pushvalue(L, 1); /* chainable */
    return 1;
}

/* res:header(name, value) */
static int lua_res_header(lua_State *L)
{
    HlLuaResUD *ud = check_response_ud(L, 1);
    KlHttpResponse *res = ud->res;
    size_t name_len, value_len;
    const char *name = luaL_checklstring(L, 2, &name_len);
    const char *value = luaL_checklstring(L, 3, &value_len);
    (void)check_response_ud(L, 1);   /* again, after app code (net_life.h) */
    /* Keel takes C strings (strlen): a NUL in the name cut it short after
     * the Content-Type check below had looked at all of it (audit 12). A
     * name must be a token; a value may not hold a NUL. */
    if (!hl_res_header_name_valid(name, name_len))
        return luaL_error(L, "res:header: the name is not a valid header name "
                             "(a token: letters, digits and !#$%%&'*+-.^_`|~)");
    if (!hl_res_header_value_valid(value, value_len))
        return luaL_error(L, "res:header: the value contains a NUL");
    res_header_room(L, res, "res:header", name_len, value_len);
    /* The app's Content-Type replaces one an earlier body call added
     * (audit 10): one header, the app's. */
    if (hl_res_is_content_type(name, name_len))
        hl_res_drop_default_content_type(res);
    /* Keel's field bound raises, any other refusal (a CR or LF in the value:
     * the header-injection guard) is dropped with a WARN. An app
     * Content-Type spelled like Hull's default goes out as "content-type"
     * (audit 11). */
    res_header_add(L, res, "res:header",
                   hl_res_app_header_name(name, name_len, value), value);
    lua_pushvalue(L, 1); /* chainable */
    return 1;
}

/* res:stream({ status = 200, headers = { ... } }): begin a streamed
 * response (runtime/lua/res_stream.c). status 200-599, not 204 / 304;
 * headers a table of string keys to string values, added as res:header
 * adds them. */
static int lua_res_stream(lua_State *L)
{
    HlLuaResUD *ud = check_response_ud(L, 1);
    int status = 200;
    if (!lua_isnoneornil(L, 2)) {
        luaL_checktype(L, 2, LUA_TTABLE);
        lua_pushliteral(L, "status");
        if (lua_rawget(L, 2) != LUA_TNIL) {
            if (!lua_isinteger(L, -1))
                return luaL_error(L, "res:stream: status must be an integer");
            lua_Integer st = lua_tointeger(L, -1);
            if (st < 200 || st > 599 || st == 204 || st == 304)
                return luaL_error(L, "res:stream: status must be 200-599 other "
                                  "than 204 and 304");
            status = (int)st;
        }
        lua_pop(L, 1);
    }
    /* A refused call changes nothing (D1a): validate every header (raw
     * reads, no app code), then the refusals, then the room for all of
     * them, and only then add them and send the head. */
    int has_h = 0;
    size_t sum_n = 0, sum_v = 0, nh = 0, raw_v = 0;
    if (!lua_isnoneornil(L, 2)) {
        lua_pushliteral(L, "headers");
        if (lua_rawget(L, 2) != LUA_TNIL) {
            if (!lua_istable(L, -1))
                return luaL_error(L, "res:stream: headers must be a table");
            int ht = lua_gettop(L);
            lua_pushnil(L);
            while (lua_next(L, ht) != 0) {
                if (lua_type(L, -2) != LUA_TSTRING || lua_type(L, -1) != LUA_TSTRING)
                    return luaL_error(L, "res:stream: headers must map strings to strings");
                size_t nl = 0, vl = 0;
                const char *n = lua_tolstring(L, -2, &nl);
                const char *v = lua_tolstring(L, -1, &vl);
                if (!hl_res_header_name_valid(n, nl))
                    return luaL_error(L, "res:stream: a header name is not a valid "
                                      "token");
                if (!hl_res_header_value_valid(v, vl))
                    return luaL_error(L, "res:stream: a header value contains a NUL");
                sum_v += vl + (has_h ? 4 : 0);
                sum_n += nl;
                raw_v += vl;
                nh++;
                has_h = 1;
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    }
    /* The headers, copied off the table now (one VM block: an error raised
     * later cannot leak it). The open adds them once every refusal is behind
     * it, so a refused call changes nothing, not even its headers (D1a). The
     * allocation can run a __gc (app code) that edits the table, so the fill
     * re-checks every entry against the sizes counted above. */
    HlResStreamHdr *rh = NULL;
    if (nh) {
        size_t bytes = nh * sizeof *rh + sum_n + raw_v + 2 * nh;
        rh = (HlResStreamHdr *)lua_newuserdatauv(L, bytes, 0);
        char *pool = (char *)(rh + nh), *end = (char *)rh + bytes;
        size_t i = 0;
        lua_pushliteral(L, "headers");
        lua_rawget(L, 2);
        int ht = lua_gettop(L);
        if (!lua_istable(L, ht))
            return luaL_error(L, "res:stream: headers changed while being read");
        lua_pushnil(L);
        while (lua_next(L, ht) != 0) {
            size_t nl = 0, vl = 0;
            const char *n = lua_type(L, -2) == LUA_TSTRING ? lua_tolstring(L, -2, &nl) : NULL;
            const char *v = lua_type(L, -1) == LUA_TSTRING ? lua_tolstring(L, -1, &vl) : NULL;
            if (!n || !v || i >= nh || (size_t)(end - pool) < nl + vl + 2 ||
                !hl_res_header_name_valid(n, nl) || !hl_res_header_value_valid(v, vl))
                return luaL_error(L, "res:stream: headers changed while being read");
            memcpy(pool, n, nl); pool[nl] = 0; rh[i].name = pool; rh[i].nl = nl; pool += nl + 1;
            memcpy(pool, v, vl); pool[vl] = 0; rh[i].value = pool; rh[i].vl = vl; pool += vl + 1;
            i++;
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        if (i != nh)
            return luaL_error(L, "res:stream: headers changed while being read");
    }
    HlLua *hlua = get_hl_lua_from_L(L);
    hl_lua_res_stream_precheck(L, hlua, ud->res, ud->life);   /* raises */
    if (has_h) res_header_room(L, ud->res, "res:stream", sum_n, sum_v);
    /* Keel's field bound, before the connection is held (D1a): the option
     * headers go on after it, where a refusal could not be undone. */
    if (!hl_res_header_count_fits(ud->res, nh))
        return luaL_error(L, "res:stream: the response cannot take %d more "
                             "headers (a response carries at most %d)",
                          (int)nh, (int)KL_HTTP_RESPONSE_MAX_HEADERS);
    /* ud->streamed is set by open once the head is attempted (a head that
     * fails raises after it): the response is the stream's from then on. */
    return hl_lua_res_stream_open(L, hlua, ud->res, ud->life, status, rh, nh,
                                  &ud->streamed);
}


/* res:json(data, code?) - uses json.encode() from Lua stdlib */
static int lua_res_json(lua_State *L)
{
    HlLuaResUD *ud = check_response_ud(L, 1);
    KlHttpResponse *res = ud->res;
    HlLua *hlua = get_hl_lua_from_L(L);

    /* Optional status code */
    if (lua_gettop(L) >= 3) {
        int code = (int)luaL_checkinteger(L, 3);
        kl_http_response_status(res, code);
    }

    /* Call json.encode(data) via the runtime's cached decoder
     * (registry stash from mod_fs.c init). Works regardless of
     * whether the app declared hull/json - res:json() is a
     * response helper, not a user-visible json import. */
    lua_getfield(L, LUA_REGISTRYINDEX, "__hull_json_internal");
    lua_getfield(L, -1, "encode");
    lua_pushvalue(L, 2); /* push the data argument */
    if (lua_pcall(L, 1, 1, 0) != LUA_OK) {
        lua_remove(L, -2); /* remove json table */
        return lua_error(L);
    }

    size_t json_len;
    const char *json_str = lua_tolstring(L, -1, &json_len);
    if (!json_str) {
        lua_pop(L, 2);
        return luaL_error(L, "res:json - json.encode did not return a string");
    }
    (void)check_response_ud(L, 1);   /* again, after app code (net_life.h) */
    res_default_content_type(L, ud, "res:json", "application/json");
    res_charge_body(L, json_len);
    hl_res_body_reencode(res);
    if (hl_maybe_compress_ae(ud->gzip_ok, res,
                          hlua ? hlua->base.compress : NULL,
                          json_str, json_len) != 0)
        return luaL_error(L, "res:json: out of memory");
    lua_pop(L, 1); /* pop JSON string */
    lua_pop(L, 1); /* pop json table */

    return 0;
}

/* res:html(string) */
static int lua_res_html(lua_State *L)
{
    HlLuaResUD *ud = check_response_ud(L, 1);
    KlHttpResponse *res = ud->res;
    HlLua *hlua = get_hl_lua_from_L(L);
    size_t len;
    const char *html = luaL_checklstring(L, 2, &len);
    (void)check_response_ud(L, 1);   /* again, after app code (net_life.h) */
    res_default_content_type(L, ud, "res:html",
                             "text/html; charset=utf-8");
    /* Skip the default CSP if middleware already wrote one - two CSP
     * headers cause browsers to enforce the strict intersection
     * (typically blocking the page's own scripts). The app-supplied
     * one wins. */
    if (hlua && hlua->base.csp_policy &&
        !hl_res_header_has(res, "Content-Security-Policy"))
        res_set_header(L, res, "res:html", "Content-Security-Policy",
                       hlua->base.csp_policy);
    res_charge_body(L, len);
    hl_res_body_reencode(res);
    if (hl_maybe_compress_ae(ud->gzip_ok, res,
                          hlua ? hlua->base.compress : NULL,
                          html, len) != 0)
        return luaL_error(L, "res:html: out of memory");
    return 0;
}

/* res:text(string) */
static int lua_res_text(lua_State *L)
{
    HlLuaResUD *ud = check_response_ud(L, 1);
    KlHttpResponse *res = ud->res;
    HlLua *hlua = get_hl_lua_from_L(L);
    size_t len;
    const char *text = luaL_checklstring(L, 2, &len);
    (void)check_response_ud(L, 1);   /* again, after app code (net_life.h) */
    res_default_content_type(L, ud, "res:text",
                             "text/plain; charset=utf-8");
    res_charge_body(L, len);
    hl_res_body_reencode(res);
    if (hl_maybe_compress_ae(ud->gzip_ok, res,
                          hlua ? hlua->base.compress : NULL,
                          text, len) != 0)
        return luaL_error(L, "res:text: out of memory");
    return 0;
}

/* res:bytes(string) - binary-safe response primitive.
 *
 * Unlike res:text/res:html/res:json, this does NOT set Content-Type
 * (caller's responsibility; binary content can be anything from
 * image/png to application/zip to application/octet-stream) and does
 * NOT route through hl_maybe_compress (Content-Encoding: gzip on
 * already-compressed payloads is pointless and hides the SHA from
 * any ETag computed on the response bytes).
 *
 * The body is copied into a response-owned buffer via
 * kl_http_response_body_copy, so the Lua string can be GC'd safely. Lua
 * strings are binary-safe (#str gives the byte count), so this is
 * a true bytes API. */
static int lua_res_bytes(lua_State *L)
{
    HlLuaResUD *ud = check_response_ud(L, 1);
    KlHttpResponse *res = ud->res;
    size_t len;
    const char *bytes = luaL_checklstring(L, 2, &len);
    (void)check_response_ud(L, 1);   /* again, after app code (net_life.h) */
    /* The copy (audit 9 M2), at res:json / html / text's rate - a unit per
     * 8 bytes, as JS res.bytes; it was a unit per 64 (audit 27). */
    res_charge_body(L, len);
    /* The headers an earlier res:json / html / text left describe that body,
     * not these bytes (audit 10): its gzip's Content-Encoding and Vary, and
     * the Content-Type Hull chose for it. An app-set Content-Type stays. */
    hl_res_body_reencode(res);
    hl_res_drop_default_content_type(res);
    if (kl_http_response_body_copy(res, bytes, len) != 0)
        return luaL_error(L, "res:bytes: out of memory");
    return 0;
}

/* res:redirect(url, code?) */
static int lua_res_redirect(lua_State *L)
{
    KlHttpResponse *res = check_response(L, 1);
    const char *url = luaL_checkstring(L, 2);
    int code = 302;
    if (lua_gettop(L) >= 3)
        code = (int)luaL_checkinteger(L, 3);
    (void)check_response_ud(L, 1);   /* again, after app code (net_life.h) */

    /* Location first: a refusal raises with the response unchanged. */
    res_set_header(L, res, "res:redirect", "Location", url);
    kl_http_response_status(res, code);
    kl_http_response_body_borrow(res, "", 0);
    return 0;
}

/* ── Response metatable registration ────────────────────────────────── */

static const luaL_Reg response_methods[] = {
    {"status",   lua_res_status},
    {"header",   lua_res_header},
    {"json",     lua_res_json},
    {"html",     lua_res_html},
    {"text",     lua_res_text},
    {"bytes",    lua_res_bytes},
    {"redirect", lua_res_redirect},
    {"stream",   lua_res_stream},
    {NULL, NULL}
};

static void ensure_response_metatable(lua_State *L)
{
    if (luaL_newmetatable(L, HL_RESPONSE_MT)) {
        /* First time - set up metatable */
        hl_lua_newlib(L, response_methods);
        lua_setfield(L, -2, "__index");
        lua_pushcfunction(L, lua_res_gc);
        lua_setfield(L, -2, "__gc");
        /* Locked: Lua decides finalization when the metatable is set, so
         * `getmetatable(res).__gc = nil` made every later res unfinalized
         * (one HlReqLife leaked per request), and the methods table the
         * stdlib calls was the app's to rewrite. */
        lua_pushliteral(L, "locked");
        lua_setfield(L, -2, "__metatable");
    }
    lua_pop(L, 1); /* pop metatable */
}

/* ── Public: create Lua response userdata ───────────────────────────── */

void hl_lua_make_response_life(lua_State *L, KlHttpResponse *res,
                               HlReqLife *life)
{
    ensure_response_metatable(L);

    HlLuaResUD *ud = (HlLuaResUD *)lua_newuserdatauv(L, sizeof *ud, 0);
    ud->res = res;
    /* Made in the request's frame: its Accept-Encoding is read now, and a
     * later call answers that client, never whichever request is active. */
    HlLua *hlua = get_hl_lua_from_L(L);
    ud->gzip_ok = hl_req_accepts_gzip(hlua ? hlua->active_req : NULL);
    ud->life = life;
    ud->streamed = 0;
    hl_req_life_retain(life);
    luaL_setmetatable(L, HL_RESPONSE_MT);
}

void hl_lua_make_response(lua_State *L, KlHttpResponse *res)
{
    hl_lua_make_response_life(L, res, NULL);
}

/* ── HTTP-feature seam: 500-error response ──────────────────────────── */
/* Strong override for the Lua runtime. Extracted from lua/dispatch.c +
 * lua/async.c so those core objects hold no kl_http_response_* refs. */
void hl_lua_http_error_response(struct HlLua *lua, struct KlHttpResponse *res)
{
    if (res && res->body_mode == KL_HTTP_BODY_STREAM && res->headers_sent) {
        if (!res->stream_ended) res->stream_error = 1;
        if (lua) hl_res_base_forget(&lua->res_bases, res);
        return;
    }
    /* Whatever the handler set is dropped: its Set-Cookie / Location, a
     * second Content-Type (audit 10). The headers earlier middleware set
     * stay (audit 11). */
    /* A run stopped by its deadline (cap/run_watchdog.h, audit convergence
     * §6.2) is answered 503 naming the limit: the server gave the request
     * its time and it was not enough, which is not a bug in the request. */
    static const char limit_body[] =
        "Service Unavailable: the request exceeded its time limit";
    if (lua && lua->budget.tripped && lua->budget.timed_out)
        hl_res_base_error_reset(&lua->res_bases, res, 503, limit_body,
                                sizeof limit_body - 1);
    else if (lua)
        hl_res_base_error_reset(&lua->res_bases, res, 500,
                                "Internal Server Error", 21);
    else
        hl_res_error_reset(res, 500, "Internal Server Error", 21);
}

/* Strong overrides: finalize + send a resumed request's response. Keeps ALL
 * kl_http_* refs (incl. kl_http_request_send_response from the heavy
 * http_server_core object) out of the base runtime's lua_rt_async.o; see
 * include/hull/http_feature.h. */
void hl_lua_http_resume_send(struct HlLua *lua, struct KlHttpConn *conn,
                            struct KlHttpRequest *req)
{
    KlHttpResponse *res = kl_http_conn_response(conn);
    hl_lua_res_answered(lua, res);   /* answered: its kept headers go */
    if (res && res->body_mode == KL_HTTP_BODY_STREAM)
        kl_http_response_end_stream(res);
    (void)hl_kl_send_response_logged(req, "lua resume");
}

void hl_lua_http_resume_error(struct HlLua *lua, struct KlHttpConn *conn,
                             struct KlHttpRequest *req)
{
    KlHttpResponse *res = kl_http_conn_response(conn);
    hl_lua_http_error_response(lua, res);
    if (res && res->stream_error) return;
    (void)hl_kl_send_response_logged(req, "lua resume (error)");
}
