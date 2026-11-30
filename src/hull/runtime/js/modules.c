/*
 * modules.c - hull:* module registry dispatcher for QuickJS
 *
 * All module implementations live in mod_*.c files. This file
 * contains only the hl_js_register_modules() entry point that
 * registers each module based on runtime availability.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "mod_buffer.h"
#include "mod_exec.h"
#include "mod_unix_socket.h"
#include "internal.h"  /* hl_js_request_register, hl_js_sse_register_class */
#include "hull/cap/gpu.h"  /* hl_gpu_backend_present */
#include "hull/cap/tui.h"  /* hl_tui_feature_register_js (composed-feature seam) */
#include "hull/http_feature.h"  /* hl_js_register_http_modules (HTTP-feature seam, #114) */

/* ════════════════════════════════════════════════════════════════════
 * Module registry - called by hl_js_init() to register all
 * hull:* built-in modules.
 * ════════════════════════════════════════════════════════════════════ */

int hl_js_register_modules(HlJS *js)
{
    if (!js || !js->ctx)
        return -1;

    /* Register hull:app module */
    if (hl_js_init_app_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:db module (only if database is available) */
#ifdef HL_ENABLE_DB
    if (js->base.db_registry) {
        if (hl_js_init_db_module(js->ctx, js) != 0)
            return -1;
    }
#endif

    /* Register hull:kv:_native (base-resident KV connection cap). The stdlib
     * valkey backend imports it; on a base with no KV backend composed, open()
     * fails closed with a 'hull feature install valkey' hint. */
    if (hl_js_init_kv_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:encoding:_native, the C codecs behind hull:encoding
     * (pure computation, no authority). */
    if (hl_js_init_encoding_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:json module */
    if (hl_js_init_json_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:time module */
    if (hl_js_init_time_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:env module */
    if (hl_js_init_env_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:crypto module */
    if (hl_js_init_crypto_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:log module */
    if (hl_js_init_log_module(js->ctx, js) != 0)
        return -1;

    /* HTTP-dependent modules (http-client/server, smtp, ws-server/client, sse,
     * multipart) register through the HTTP-feature seam (hl_js_register_http_modules,
     * below) so this core registry no longer references them. See
     * hull/http_feature.h (#114). */

    /* Register hull:_template - internal bridge for hull:template stdlib */
    if (hl_js_init_template_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:_task - detached tasks for the stdlib (async.c) */
    if (hl_js_init_task_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:worker module (only if thread pool is available) */
    if (js->base.thread_pool) {
        if (hl_js_init_worker_module(js->ctx, js) != 0)
            return -1;
    }

    /* Register hull:fs module - always available; per-function checks
     * enforce that fs_cfg is set (wired from manifest after load_app). */
    if (hl_js_init_fs_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:blob module - always available; per-function checks
     * gate on the singleton created by blob.init(). */
    if (hl_js_init_blob_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:mime module - pure utility, always available */
    if (hl_js_init_mime_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:exec - declared commands, gated by the manifest's exec
     * section (docs/design/exec_broker.md) */
    if (hl_js_init_exec_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:net:unix-socket - one exchange over a declared Unix-domain socket,
     * gated by the manifest's net.unix_socket.paths (cap/unix_sock.h) */
    if (hl_js_init_unix_socket_module(js->ctx, js) != 0)
        return -1;

    /* Register hull:tar module - pure format core; extract/pack use fs cap */
    if (hl_js_init_tar_module(js->ctx, js) != 0)
        return -1;

    /* image has a DUAL role (audit T4b), unlike the always-in-base blob/mime/tar
     * above. Two independent gates: the #ifdef HL_ENABLE_IMAGE is the SUBTRACTIVE
     * gate (HL_ENABLE_IMAGE=0 drops image wholesale), while
     * hl_js_init_image_module itself is a WEAK no-op stub (runtime/js/image_stub.c)
     * on the default composable base - a no-op until the composed
     * libhull_feature-image-js.a provides the STRONG real initializer for an app
     * that declares hull/image. See the Lua modules.c for the full note. */
#ifdef HL_ENABLE_IMAGE
    if (hl_js_init_image_module(js->ctx, js) != 0)
        return -1;
#endif

#ifdef HL_ENABLE_WASM
    /* Register hull:compute module (only if WASM runtime is available) */
    if (js->base.wasm_cache) {
        if (hl_js_init_compute_module(js->ctx, js) != 0)
            return -1;
    }
#endif

    /* hull:gpu registers when the binary has a GPU backend (monolithic
     * HL_ENABLE_GPU build or a composed --with=gpu feature), device or not:
     * with no device (gpu_ctx NULL) gpu.available() is false and the other
     * calls throw. Registered only with a device, a declared
     * `import { gpu } from "hull:gpu"` failed the app's load on a host with
     * none. */
    if (js->base.gpu_ctx || hl_gpu_backend_present()) {
        if (hl_js_init_gpu_module(js->ctx, js) != 0)
            return -1;
    }

    /* TUI native module - registered by the tui feature (monolithic
     * HL_ENABLE_TUI or a composed --with=tui). Base ships a weak no-op; the
     * feature's strong override calls hl_js_init_tui_module. Gated at use time
     * by the resolver (requires the tui cap + manifest.tui). Unconditional so a
     * composed binary picks it up without HL_ENABLE_TUI. */
    if (hl_tui_feature_register_js(js->ctx, js) != 0)
        return -1;

    /* HTTP-feature seam (#114): registers http-client/server, smtp,
     * ws-server/client, the SSE class + the streaming-multipart request
     * classes. Weak no-op in a base with no HTTP composed; the strong override
     * (runtime/js/http_register.c) wins on a full base / composed http feature.
     * Consolidated here from the former inline #ifdef HL_ENABLE_HTTP_* blocks -
     * module registration is order-independent, so behavior is unchanged. */
    if (hl_js_register_http_modules(js->ctx, js) != 0)
        return -1;

    return 0;
}
