/*
 * unix_sock.h - hull/net/unix-socket: one request / response exchange over a
 * Unix-domain socket the manifest declares (manifest net.unix_socket.paths).
 *
 *   connect -> write the request (0 or more bytes; after a non-empty one the
 *   write side is shut, so the peer reads EOF) -> read until the peer closes
 *   -> close -> the bytes.
 *
 * Never a long-lived stream: the whole exchange has one deadline, the answer
 * a size cap, and the socket is closed when the call ends, whichever way.
 *
 * Authority. net.unix_socket.paths lists the sockets (shared/unix_path.h for the
 * entry rules: absolute, "@state/<rel>", "<rel>", each optionally holding
 * "*" as a whole component). The app names a socket in an entry's own form
 * ("/run/x/svc-a/whole.sock" against "/run/x/(*)/whole.sock",
 * "@state/w.sock"); hl_unix_sock_find matches it component-wise and builds
 * the absolute path, and hl_unix_path_ok checks it on disk at every dial (no
 * symbolic link below the entry's root - for an absolute entry with a
 * wildcard, from the first "*" on - an absolute leaf not a link, the leaf a
 * socket). On macOS the kernel sandbox allows network-outbound to exactly
 * the declared sockets (a wildcard entry as a regex); on Linux Landlock
 * cannot restrict connect(2) by path, so this check is the boundary there.
 *
 * The exchange (hl_unix_exchange_*) runs on the loop thread over an
 * HlAsyncBackend: a nonblocking connect, an fd watcher and one timer. Its
 * done callback runs exactly once, from the loop (a watcher or a timer,
 * never inline from the start call), unless the exchange is freed first.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_CAP_UNIX_SOCK_H
#define HL_CAP_UNIX_SOCK_H

#include <stddef.h>
#include <stdint.h>

#include "hull/shared/unix_path.h"
#include "hull/shared/async_backend.h"

/* ── Limits ─────────────────────────────────────────────────────────── */

#define HL_UNIX_SOCK_MAX            16
#define HL_UNIX_DEFAULT_MAX_BYTES   (64u * 1024u)     /* answer, by default */
#define HL_UNIX_MAX_BYTES_CEIL      (1024u * 1024u)   /* answer, at most     */
#define HL_UNIX_REQUEST_MAX         (64u * 1024u)     /* request, at most    */
#define HL_UNIX_DEFAULT_TIMEOUT_MS  5000u
#define HL_UNIX_TIMEOUT_MAX_MS      60000u
/* Exchanges in flight on one VM (attached and detached): each holds a socket
 * and an answer buffer of up to its max_bytes off the VM heap (also held on
 * the VM's off-heap total). */
#define HL_UNIX_MAX_INFLIGHT        16

/* ── The declared set ───────────────────────────────────────────────── */

typedef struct HlUnixSockSet {
    int            count;
    /* The entry as the manifest spells it (copied: the set outlives the
     * manifest the app context extracted). */
    char           declared[HL_UNIX_SOCK_MAX][HL_UNIX_PATH_MAX];
    /* The absolute path it resolves to; a wildcard entry keeps its "*". */
    char           resolved[HL_UNIX_SOCK_MAX][HL_UNIX_PATH_MAX];
    /* For a relative entry, the length of its root (the app or state
     * directory) at the front of resolved[i]; 0 for an absolute entry. */
    unsigned short base_len[HL_UNIX_SOCK_MAX];
    /* hl_unix_path_ok's root_len for a path this entry admits. */
    unsigned short check_len[HL_UNIX_SOCK_MAX];
    unsigned char  wildcard[HL_UNIX_SOCK_MAX];
} HlUnixSockSet;

/* Resolve the manifest's net.unix_socket.paths @p entries into @p out (absolute as
 * given, "@state/" under realpath(@p state_dir), else under
 * realpath(@p app_dir)). -1 with a message in @p err on a malformed entry,
 * a missing root or a path too long; 0 otherwise.
 *
 * Windows (a cosmo APE): -1 for any non-empty list, so an app that declares
 * net.unix_socket.paths refuses to start there. Windows has AF_UNIX (10
 * 1803+), but Hull has not tested Cosmopolitan's socket / connect over it,
 * the entry rules are POSIX paths, and no kernel sandbox applies there:
 * refusing at load is clear where a call failing at run time would not be. */
int hl_unix_sock_resolve(HlUnixSockSet *out, const char *const *entries, int count,
                         const char *app_dir, const char *state_dir,
                         char *err, size_t err_size);

/* The entry @p path (in an entry's own form) is admitted by, with the
 * absolute path to dial in @p dial (HL_UNIX_PATH_MAX bytes); -1 when no
 * entry admits it, -2 when it would resolve past HL_UNIX_PATH_MAX. The
 * first matching entry wins. */
int hl_unix_sock_find(const HlUnixSockSet *set, const char *path, char *dial);

/* 1 when @p dial (from hl_unix_sock_find for entry @p i) may be dialled now. */
int hl_unix_sock_path_ok(const HlUnixSockSet *set, int i, const char *dial);

/* ── One exchange ───────────────────────────────────────────────────── */

enum {
    HL_UNIX_X_OK = 0,
    HL_UNIX_X_CONNECT,     /* "connect_failed": no socket there, refused, ... */
    HL_UNIX_X_TIMEOUT,     /* "timeout": the whole exchange's deadline        */
    HL_UNIX_X_TOO_LARGE,   /* "too_large": the answer passed max_bytes        */
    HL_UNIX_X_IO,          /* "io_error": a send / recv failed                */
};

/* The stable code for a status (the JS Error's `code`, Lua's third value). */
const char *hl_unix_x_code(int status);

typedef struct HlUnixExchange HlUnixExchange;
typedef void (*HlUnixExchangeDone)(HlUnixExchange *x, void *ud);

/* Start an exchange with @p dial: copies @p req (@p req_len bytes, at most
 * HL_UNIX_REQUEST_MAX), reads at most @p max_bytes (1..HL_UNIX_MAX_BYTES_CEIL)
 * within @p timeout_ms (> 0). A connect that fails at once is reported
 * through @p done from a 0 ms timer, as every other outcome is. NULL (with
 * @p why) only when nothing could be set up (memory, the timer). */
HlUnixExchange *hl_unix_exchange_start(const HlAsyncBackend *be,
                                       HlAsyncBackendCtx *loop, const char *dial,
                                       const void *req, size_t req_len,
                                       size_t max_bytes, uint32_t timeout_ms,
                                       HlUnixExchangeDone done, void *ud,
                                       char *why, size_t why_size);

/* After @p done: the status (HL_UNIX_X_*), a message for a failure, and the
 * answer (status OK). */
int             hl_unix_exchange_status(const HlUnixExchange *x);
const char     *hl_unix_exchange_message(const HlUnixExchange *x);
const uint8_t  *hl_unix_exchange_data(const HlUnixExchange *x, size_t *len);

/* Close the socket, drop the watcher and the timer, free. Any time, from the
 * loop thread; @p done does not run afterwards. NULL is a no-op. */
void hl_unix_exchange_free(HlUnixExchange *x);

/* ── As an async op (both runtimes) ─────────────────────────────────── */

struct HlAsyncCtx;

/* Start the exchange and make it @p ctx's driver (free_driver frees it, so
 * every cancel path - a client gone, a teardown - closes the socket): its
 * end resumes @p ctx (detached) or completes it on its connection. The
 * caller sets ctx->cont and suspends / tracks the ctx afterwards. 0, or -1
 * with @p why. */
int hl_unix_op_start(struct HlAsyncCtx *ctx, HlAsyncBackendCtx *loop,
                     const char *dial, const void *req, size_t req_len,
                     size_t max_bytes, uint32_t timeout_ms,
                     char *why, size_t why_size);

#endif /* HL_CAP_UNIX_SOCK_H */
