/*
 * http_feature.c - weak no-op defaults for the HTTP-feature seam (issue #114).
 *
 * The runtime-agnostic base always links these. A full base or a
 * composed `http` feature supplies strong overrides from
 * runtime/{lua,js}/http_register.c that register the http/ws/sse/smtp modules;
 * a reduced base with no HTTP keeps these no-ops, so the web bindings are never
 * pulled. Mirrors cap/tui_feature.c / cap/gpu_feature.c.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/http_feature.h"

__attribute__((weak)) void hl_lua_register_http_modules(void *lua_state)
{
    (void)lua_state;
}

__attribute__((weak)) int hl_js_register_http_modules(void *js_ctx, void *hl_js)
{
    (void)js_ctx;
    (void)hl_js;
    return 0;
}

__attribute__((weak)) int hl_http_feature_present(void)
{
    return 0;
}

__attribute__((weak)) void hl_lua_http_error_response(struct HlLua *rt,
                                                      struct KlHttpResponse *res)
{
    (void)rt; (void)res;
}

__attribute__((weak)) void hl_js_http_error_response(struct HlJS *rt,
                                                      struct KlHttpResponse *res)
{
    (void)rt; (void)res;
}

__attribute__((weak)) void hl_lua_http_resume_send(struct HlLua *rt,
        struct KlHttpConn *conn, struct KlHttpRequest *req)
{
    (void)rt; (void)conn; (void)req;
}

__attribute__((weak)) void hl_js_http_resume_send(struct HlJS *rt,
        struct KlHttpConn *conn, struct KlHttpRequest *req)
{
    (void)rt; (void)conn; (void)req;
}

__attribute__((weak)) void hl_lua_http_resume_error(struct HlLua *rt,
        struct KlHttpConn *conn, struct KlHttpRequest *req)
{
    (void)rt; (void)conn; (void)req;
}

__attribute__((weak)) void hl_js_http_resume_error(struct HlJS *rt,
        struct KlHttpConn *conn, struct KlHttpRequest *req)
{
    (void)rt; (void)conn; (void)req;
}

__attribute__((weak)) void hl_js_http_resume_error_limit(struct HlJS *rt,
        struct KlHttpConn *conn, struct KlHttpRequest *req, int limit)
{
    (void)rt; (void)conn; (void)req; (void)limit;
}

__attribute__((weak)) void hl_http_ws_registry_free(void *ws_registry)
{
    (void)ws_registry;
}
