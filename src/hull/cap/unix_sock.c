/*
 * unix_sock.c - hull/net/unix-socket: the declared socket set and one exchange over a
 * Unix-domain socket. See hull/cap/unix_sock.h.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/cap/unix_sock.h"
#include "hull/shared/host.h"   /* hl_host_is_windows */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0   /* macOS / BSD: SO_NOSIGPIPE is set on the socket */
#endif

/* ── The declared set ───────────────────────────────────────────────── */

int hl_unix_sock_resolve(HlUnixSockSet *out, const char *const *entries, int count,
                         const char *app_dir, const char *state_dir,
                         char *err, size_t err_size)
{
    memset(out, 0, sizeof *out);
    /* A cosmo APE on Windows: refused at load (see the header). */
    if (count > 0 && hl_host_is_windows()) {
        snprintf(err, err_size, "net.unix_socket.paths: hull/net/unix-socket is not "
                 "supported on Windows; this app declares Unix-domain sockets and "
                 "cannot start here");
        return -1;
    }
    if (count < 0 || count > HL_UNIX_SOCK_MAX) {
        snprintf(err, err_size, "net.unix_socket.paths: more than %d entries", HL_UNIX_SOCK_MAX);
        return -1;
    }
    char app_real[PATH_MAX], state_real[PATH_MAX];
    int have_app = app_dir && realpath(app_dir, app_real) != NULL;
    int have_state = state_dir && state_dir[0] && realpath(state_dir, state_real) != NULL;
    for (int i = 0; i < count; i++) {
        const char *e = entries[i];
        char why[64];
        if (!hl_unix_entry_valid(e, HL_UNIX_ENTRY_WILDCARD, why, sizeof why)) {
            snprintf(err, err_size, "net.unix_socket.paths: \"%s\" holds %s", e ? e : "", why);
            return -1;
        }
        if (hl_unix_entry_resolve(e, have_app ? app_real : NULL,
                                  have_state ? state_real : NULL, out->resolved[i],
                                  &out->check_len[i], "net.unix_socket.paths", err, err_size) != 0)
            return -1;
        snprintf(out->declared[i], sizeof out->declared[i], "%s", e);
        out->base_len[i] = e[0] == '/' ? 0 : out->check_len[i];
        out->wildcard[i] = (unsigned char)hl_unix_entry_has_wildcard(e);
    }
    out->count = count;
    return 0;
}

int hl_unix_sock_find(const HlUnixSockSet *set, const char *path, char *dial)
{
    if (!set || !path || !dial) return -1;
    for (int i = 0; i < set->count; i++) {
        if (set->wildcard[i] ? !hl_unix_pattern_match(set->declared[i], path)
                             : strcmp(set->declared[i], path) != 0)
            continue;
        if (!set->base_len[i]) {
            if (strlen(path) >= HL_UNIX_PATH_MAX) return -2;
            snprintf(dial, HL_UNIX_PATH_MAX, "%s", path);
            return i;
        }
        /* A relative entry: its root, then the app's path past its form. */
        const char *rel = path[0] == '@' ? strchr(path, '/') + 1 : path;
        int n = snprintf(dial, HL_UNIX_PATH_MAX, "%.*s/%s", (int)set->base_len[i],
                         set->resolved[i], rel);
        if (n < 0 || n >= HL_UNIX_PATH_MAX) return -2;
        return i;
    }
    return -1;
}

int hl_unix_sock_path_ok(const HlUnixSockSet *set, int i, const char *dial)
{
    if (!set || i < 0 || i >= set->count || !dial) return 0;
    return hl_unix_path_ok(dial, set->check_len[i]);
}

/* ── One exchange ───────────────────────────────────────────────────── */

enum { PH_CONNECT, PH_WRITE, PH_READ, PH_FAILED, PH_DONE };

struct HlUnixExchange {
    const HlAsyncBackend *be;
    HlAsyncBackendCtx    *loop;
    int                   fd;          /* -1 once closed */
    int                   watching;    /* a watcher is registered for fd */
    unsigned              mask;
    uint64_t              timer;       /* 0 = none */
    int                   phase;
    uint8_t              *req;
    size_t                req_len, req_off;
    uint8_t              *buf;
    size_t                len, cap, max;
    int                   status;
    char                  msg[192];
    HlUnixExchangeDone    done;
    void                 *ud;
};

const char *hl_unix_x_code(int status)
{
    switch (status) {
    case HL_UNIX_X_OK:        return "ok";
    case HL_UNIX_X_CONNECT:   return "connect_failed";
    case HL_UNIX_X_TIMEOUT:   return "timeout";
    case HL_UNIX_X_TOO_LARGE: return "too_large";
    default:                  return "io_error";
    }
}

static void x_close(HlUnixExchange *x)
{
    if (x->watching) {
        x->be->watcher_del(x->loop, x->fd);
        x->watching = 0;
    }
    if (x->fd >= 0) {
        close(x->fd);
        x->fd = -1;
    }
}

static void x_cancel_timer(HlUnixExchange *x)
{
    if (x->timer) {
        x->be->timer_cancel(x->loop, x->timer);
        x->timer = 0;
    }
}

/* The end: everything released, then @p done - which may free @p x, so
 * nothing touches it afterwards. */
static void x_finish(HlUnixExchange *x, int status, const char *msg)
{
    x_close(x);
    x_cancel_timer(x);
    x->status = status;
    if (msg) snprintf(x->msg, sizeof x->msg, "%s", msg);
    x->phase = PH_DONE;
    if (x->done) x->done(x, x->ud);
}

static void x_fail_errno(HlUnixExchange *x, int status, const char *what, int err)
{
    char m[192];
    snprintf(m, sizeof m, "unix-socket exchange: %s: %s", what, strerror(err));
    x_finish(x, status, m);
}

static void x_ready(int fd, unsigned ready, void *user);

static int x_watch_cb(HlUnixExchange *x, unsigned mask)
{
    if (x->watching) {
        if (x->mask == mask) return 0;
        if (x->be->watcher_mod(x->loop, x->fd, mask) != 0) return -1;
    } else if (x->be->watcher_add(x->loop, x->fd, mask, x_ready, x) != 0) {
        return -1;
    }
    x->mask = mask;
    x->watching = 1;
    return 0;
}

/* Read what is there: 0 = wait for more, 1 = finished (x may be gone). */
static int x_read(HlUnixExchange *x)
{
    for (;;) {
        if (x->len == x->cap) {
            /* Room for one byte past max, to tell "exactly max" from "more". */
            size_t limit = x->max + 1;
            size_t ncap = x->cap ? x->cap * 2 : 4096;
            if (ncap > limit) ncap = limit;
            if (ncap <= x->cap) {
                x_finish(x, HL_UNIX_X_TOO_LARGE, NULL);
                return 1;
            }
            uint8_t *nb = realloc(x->buf, ncap);
            if (!nb) {
                x_finish(x, HL_UNIX_X_IO, "unix-socket exchange: out of memory");
                return 1;
            }
            x->buf = nb;
            x->cap = ncap;
        }
        ssize_t n = recv(x->fd, x->buf + x->len, x->cap - x->len, 0);
        if (n > 0) {
            x->len += (size_t)n;
            if (x->len > x->max) {
                char m[160];
                snprintf(m, sizeof m, "unix-socket exchange: the answer is longer than "
                         "max_bytes (%zu)", x->max);
                x_finish(x, HL_UNIX_X_TOO_LARGE, m);
                return 1;
            }
            continue;
        }
        if (n == 0) {
            x_finish(x, HL_UNIX_X_OK, NULL);
            return 1;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        x_fail_errno(x, HL_UNIX_X_IO, "recv", errno);
        return 1;
    }
}

/* Write what fits: 0 = wait, 1 = all written (or finished: x may be gone,
 * *gone set). */
static int x_write(HlUnixExchange *x, int *gone)
{
    while (x->req_off < x->req_len) {
        ssize_t n = send(x->fd, x->req + x->req_off, x->req_len - x->req_off,
                         MSG_NOSIGNAL);
        if (n > 0) { x->req_off += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        *gone = 1;
        x_fail_errno(x, HL_UNIX_X_IO, "send", n < 0 ? errno : EPIPE);
        return 1;
    }
    /* The peer reads EOF after a request; with none, nothing is shut (a
     * server that only writes may take a closed read side as a hangup). */
    if (x->req_len) (void)shutdown(x->fd, SHUT_WR);
    return 1;
}

/* Drive the exchange as far as it goes without waiting. */
static void x_step(HlUnixExchange *x)
{
    if (x->phase == PH_WRITE) {
        int gone = 0;
        if (!x_write(x, &gone)) {
            if (x_watch_cb(x, HL_ASYNC_WRITE) != 0)
                x_finish(x, HL_UNIX_X_IO, "unix-socket exchange: cannot watch the socket");
            return;
        }
        if (gone) return;
        x->phase = PH_READ;
    }
    if (x->phase == PH_READ) {
        if (x_read(x)) return;
        if (x_watch_cb(x, HL_ASYNC_READ) != 0)
            x_finish(x, HL_UNIX_X_IO, "unix-socket exchange: cannot watch the socket");
    }
}

/* Readiness of any kind - a hangup is reported as READ even to a watcher that
 * asked for WRITE - is taken as a try of the current phase, which finds the
 * error itself. */
static void x_ready(int fd, unsigned ready, void *user)
{
    (void)fd;
    (void)ready;
    HlUnixExchange *x = user;
    if (x->phase == PH_CONNECT && x->mask == HL_ASYNC_WRITE) {
        /* Readiness: the connect has an outcome; SO_ERROR says which. */
        int err = 0;
        socklen_t el = sizeof err;
        if (getsockopt(x->fd, SOL_SOCKET, SO_ERROR, &err, &el) != 0) err = errno;
        if (err) { x_fail_errno(x, HL_UNIX_X_CONNECT, "connect", err); return; }
        x->phase = PH_WRITE;
    }
    x_step(x);
}

static void x_timer(void *user)
{
    HlUnixExchange *x = user;
    x->timer = 0;   /* fired: the handle is gone */
    if (x->phase == PH_FAILED) {
        x_finish(x, x->status, x->msg);
        return;
    }
    if (x->phase == PH_DONE) return;
    x_finish(x, HL_UNIX_X_TIMEOUT, "unix-socket exchange: no answer within the timeout");
}

/* Report a failure found during start from a 0 ms timer. */
static int x_fail_later(HlUnixExchange *x, int status, const char *what, int err)
{
    x_close(x);
    x_cancel_timer(x);
    x->status = status;
    snprintf(x->msg, sizeof x->msg, "unix-socket exchange: %s: %s", what, strerror(err));
    x->phase = PH_FAILED;
    x->timer = x->be->timer_add(x->loop, 0, x_timer, x);
    return x->timer ? 0 : -1;
}

HlUnixExchange *hl_unix_exchange_start(const HlAsyncBackend *be,
                                       HlAsyncBackendCtx *loop, const char *dial,
                                       const void *req, size_t req_len,
                                       size_t max_bytes, uint32_t timeout_ms,
                                       HlUnixExchangeDone done, void *ud,
                                       char *why, size_t why_size)
{
    if (!be || !loop || !dial || req_len > HL_UNIX_REQUEST_MAX || max_bytes == 0 ||
        max_bytes > HL_UNIX_MAX_BYTES_CEIL || timeout_ms == 0 ||
        strlen(dial) >= sizeof(((struct sockaddr_un *)0)->sun_path) ||
        strlen(dial) >= HL_UNIX_PATH_MAX) {
        snprintf(why, why_size, "unix-socket exchange: bad arguments");
        return NULL;
    }
    HlUnixExchange *x = calloc(1, sizeof *x);
    if (!x) { snprintf(why, why_size, "unix-socket exchange: out of memory"); return NULL; }
    x->be = be;
    x->loop = loop;
    x->fd = -1;
    x->max = max_bytes;
    x->done = done;
    x->ud = ud;
    if (req_len) {
        x->req = malloc(req_len);
        if (!x->req) {
            free(x);
            snprintf(why, why_size, "unix-socket exchange: out of memory");
            return NULL;
        }
        memcpy(x->req, req, req_len);
        x->req_len = req_len;
    }
    /* The whole exchange's deadline, armed first: every later path ends
     * through it or before it. */
    x->timer = be->timer_add(loop, timeout_ms, x_timer, x);
    if (!x->timer) {
        hl_unix_exchange_free(x);
        snprintf(why, why_size, "unix-socket exchange: cannot arm the deadline");
        return NULL;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        if (x_fail_later(x, HL_UNIX_X_IO, "socket", errno) != 0) goto fail;
        return x;
    }
    x->fd = fd;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        if (x_fail_later(x, HL_UNIX_X_IO, "socket setup", errno) != 0) goto fail;
        return x;
    }
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    }
#endif
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, dial, strlen(dial) + 1);
    int rc;
    do rc = connect(fd, (struct sockaddr *)&a, (socklen_t)sizeof a);
    while (rc != 0 && errno == EINTR);
    if (rc != 0 && errno != EINPROGRESS) {
        /* ENOENT, ECONNREFUSED, a full backlog (EAGAIN on Linux), EACCES:
         * reported from the loop, as every outcome is. */
        if (x_fail_later(x, HL_UNIX_X_CONNECT, "connect", errno) != 0) goto fail;
        return x;
    }
    x->phase = rc == 0 ? PH_WRITE : PH_CONNECT;
    /* Nothing is tried inline: the first step runs from the watcher, so
     * @p done never runs inside this call. */
    if (x_watch_cb(x, HL_ASYNC_WRITE) != 0) {
        if (x_fail_later(x, HL_UNIX_X_IO, "watch", ENOMEM) != 0) goto fail;
    }
    return x;

fail:
    hl_unix_exchange_free(x);
    snprintf(why, why_size, "unix-socket exchange: cannot arm the loop");
    return NULL;
}

int hl_unix_exchange_status(const HlUnixExchange *x)
{
    return x ? x->status : HL_UNIX_X_IO;
}

const char *hl_unix_exchange_message(const HlUnixExchange *x)
{
    if (!x) return "unix-socket exchange: no exchange";
    if (x->msg[0]) return x->msg;
    switch (x->status) {
    case HL_UNIX_X_TOO_LARGE: return "unix-socket exchange: the answer is longer than max_bytes";
    case HL_UNIX_X_TIMEOUT:   return "unix-socket exchange: no answer within the timeout";
    default:                  return "unix-socket exchange: failed";
    }
}

const uint8_t *hl_unix_exchange_data(const HlUnixExchange *x, size_t *len)
{
    if (len) *len = x && x->status == HL_UNIX_X_OK ? x->len : 0;
    if (!x || x->status != HL_UNIX_X_OK || !x->buf) return (const uint8_t *)"";
    return x->buf;
}

void hl_unix_exchange_free(HlUnixExchange *x)
{
    if (!x) return;
    x_close(x);
    x_cancel_timer(x);
    free(x->req);
    free(x->buf);
    free(x);
}
