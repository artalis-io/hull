/**
 * @file cap/body.h
 * @brief Request-body reader factory + accessor.
 *
 * Hull plugs a body-reader factory into Keel so the body bytes are
 * collected during the post-body middleware phase and exposed as
 * `req.body` to handlers.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_CAP_BODY_H
#define HL_CAP_BODY_H

#include <stddef.h>
#include <keel/http_body_reader.h>
#include <keel/http_body_reader_multipart.h>

/**
 * @brief Body-reader factory function.
 *
 * Called by Keel for each request. Returns a `KlHttpBodyReader` configured
 * with Hull's max-body-size policy (default 1 MiB, override via
 * `--body-max-size`).
 *
 * @param alloc      Keel's per-request allocator. Pass-through.
 * @param req        Inbound request (read-only).
 * @param user_data  Opaque pointer registered with `kl_http_server_set_body_factory`.
 *
 * @return A configured `KlHttpBodyReader`. The caller (Keel) owns its lifetime.
 */
KlHttpBodyReader *hl_cap_body_factory(KlAllocator *alloc, const KlHttpRequest *req,
                                  void *user_data);

/* A reader that refuses any body byte, for routes that never read one
 * (app.sse): Keel's server body limit bounds every route, and a route with
 * no reader has its body drained up to it, which Hull raises for its
 * multipart routes (hl_cap_multipart_max_route_total). */
KlHttpBodyReader *hl_cap_body_refuse_factory(KlAllocator *alloc,
                                             const KlHttpRequest *req,
                                             void *user_data);

/**
 * @brief Get the collected body bytes from a reader.
 *
 * @param reader    Body reader (post-body phase or later).
 * @param out_data  Out-parameter: pointer to the body bytes. May contain NULs;
 *                  NOT NUL-terminated.
 *
 * @return Byte count. `0` if no body was sent.
 */
size_t hl_cap_body_data(const KlHttpBodyReader *reader, const char **out_data);

/* ── Streaming multipart body reader ──────────────────────────────── */

/**
 * @brief Reason for resuming a parked handler.
 */
typedef enum {
    HL_MP_RESUME_DATA = 1,   /**< on_data fired; more bytes available */
    HL_MP_RESUME_DONE,       /**< on_complete fired; no more bytes ever */
    HL_MP_RESUME_ERROR,      /**< on_error fired or parser hit ERROR */
    HL_MP_RESUME_CANCEL      /**< the reader is being destroyed (connection
                                  released / reset): never resume the handler,
                                  release what the park holds */
} HlMultipartResumeReason;

/**
 * @brief Callback fired when the parked handler should be resumed.
 *
 * Runtime-agnostic: the Lua and JS bindings each register a callback
 * that wakes their respective coroutine / Promise.
 */
typedef void (*HlMultipartResumeFn)(void *ctx, HlMultipartResumeReason reason);

/**
 * @brief Streaming-multipart body-reader factory.
 *
 * Use with kl_http_server_route_streaming when the route's handler will
 * drive kl_http_multipart_next() (via req:multipart() or req.multipart()).
 *
 * The returned reader wraps Keel's kl_http_body_reader_multipart with a
 * Hull-owned slot for a "parked handler" callback. When the handler
 * yields on NEED_DATA, it registers its resume callback via
 * hl_cap_multipart_park(); subsequent on_data / on_complete / on_error
 * callbacks invoke the resume callback so the handler can pump more
 * events.
 *
 * @param alloc      Per-request allocator.
 * @param req        Inbound request (Content-Type must be multipart/form-data).
 * @param user_data  KlHttpMultipartConfig*; caller-owned. NULL, or a cap
 *                   left at 0, takes Hull's default
 *                   (hl_cap_multipart_effective_config) - never unlimited.
 *
 * @return Body reader, or NULL on rejection (non-multipart Content-Type,
 *         missing/oversized boundary, allocation failure → 415).
 */
KlHttpBodyReader *hl_cap_multipart_factory(KlAllocator *alloc,
                                       const KlHttpRequest *req,
                                       void *user_data);

/**
 * @brief Fill every cap a route left at 0 with Hull's default (audit 34).
 *
 * max_headers_size → HL_MP_DEFAULT_MAX_HEADERS, max_input_buffer →
 * HL_MP_DEFAULT_MAX_INPUT, max_parts → HL_MP_DEFAULT_MAX_PARTS, and
 * max_total_size → the server body limit (hl_cap_multipart_set_body_limit),
 * raised to fit one max_part_size part with its headers and framing.
 * max_part_size stays 0 (bounded by max_total_size). Unlimited is not
 * offered: a route that needs more sets an explicit (large) value.
 *
 * @param in   Route config, or NULL (all defaults).
 * @param out  Receives the effective config.
 */
void hl_cap_multipart_effective_config(const KlHttpMultipartConfig *in,
                                       KlHttpMultipartConfig *out);

/**
 * @brief Set the server body limit that max_total_size defaults to.
 * Called once by the server at startup (--body-max-size); 0 restores
 * HL_BODY_MAX_SIZE.
 */
void hl_cap_multipart_set_body_limit(size_t limit);

/**
 * @brief Mark the factory calls that follow as fed the WHOLE body in one
 * on_data (the in-process test harness): an unset max_input_buffer then
 * defaults to the effective max_total_size, since nothing drains the
 * input before the handler runs. Reset to 0 after the call.
 */
void hl_cap_multipart_set_whole_body_feed(int on);

/**
 * @brief Get the inner Keel multipart reader for kl_http_multipart_next.
 *
 * The wrapper holds the parked-handler slot but delegates parsing to
 * Keel's kl_http_body_reader_multipart. Pass this pointer to kl_http_multipart_next.
 *
 * @param wrapper  Body reader returned by hl_cap_multipart_factory.
 * @return Inner KlHttpBodyReader*, or NULL if wrapper is not a multipart wrapper.
 */
KlHttpBodyReader *hl_cap_multipart_inner(KlHttpBodyReader *wrapper);

/**
 * @brief Register a callback to fire on the next data/complete/error event.
 *
 * Called by the handler when it yields on NEED_DATA. The callback fires
 * AT MOST ONCE per park; the registration is cleared on fire. If the
 * handler yields again, it re-parks. ctx is opaque, owned by caller.
 *
 * Passing a NULL callback unparks (used when the handler is being
 * cancelled, e.g. on connection close).
 *
 * @param wrapper  Body reader returned by hl_cap_multipart_factory.
 * @param on_resume Callback fired on next event (or NULL to unpark).
 * @param ctx      Opaque caller context passed to on_resume.
 * @return 0 on success, -1 if wrapper is not a multipart wrapper.
 */
int hl_cap_multipart_park(KlHttpBodyReader *wrapper,
                          HlMultipartResumeFn on_resume,
                          void *ctx);

/* Whether the body behind @p wrapper can still deliver anything: 0 more may
 * arrive, 1 the stream has ended, 2 it failed, -1 not a multipart wrapper.
 * Checked before parking: park fires its callback INLINE when the stream is
 * already over, which resumed the caller's own running coroutine. */
int hl_cap_multipart_state(KlHttpBodyReader *wrapper);

/* The largest effective max_total_size of any multipart route wired so far
 * (hl_cap_multipart_note_route records each). Keel's server-wide
 * max_body_size bounds every route, multipart ones included, and Hull
 * creates the server before the app (and so its routes) exists: serve.c
 * compares this with the server limit after wiring and refuses to start a
 * route the limit would cut off (a 413 for every upload past it). */
void   hl_cap_multipart_note_route(const KlHttpMultipartConfig *cfg);
size_t hl_cap_multipart_max_route_total(void);

#ifdef HL_ENABLE_WEB_REQUEST_STREAM
/* One-chunk incoming reader for the opt-in Web request stream bridge.
 * Keel owns the wrapper. A pulled chunk pauses transport until the JS
 * consumer copies and releases it; terminal callbacks wake one waiter. */
KlHttpBodyReader *hl_cap_raw_stream_factory(KlAllocator *alloc,
                                             const KlHttpRequest *req,
                                             void *user_data);
int hl_cap_raw_stream_state(KlHttpBodyReader *reader);
int hl_cap_raw_stream_peek(KlHttpBodyReader *reader,
                            const char **data, size_t *len);
int hl_cap_raw_stream_consume(KlHttpBodyReader *reader);
int hl_cap_raw_stream_cancel(KlHttpBodyReader *reader);
int hl_cap_raw_stream_park(KlHttpBodyReader *reader,
                            HlMultipartResumeFn on_resume, void *ctx);
#endif

#endif /* HL_CAP_BODY_H */
