/*
 * db_transport.c: shared SQL-wire byte transport over Keel v3 public primitives.
 *
 * See include/hull/cap/db_transport.h for the ownership split and the contract.
 *
 * This composes Keel's PUBLIC transport surface for the CONNECT phase only:
 * KlConnectOp (resolve + Happy-Eyeballs racing connect) driven on a PRIVATE,
 * operation-local KlEventCtx, plus a KlSocketProvider's public ops table. The
 * connect machinery is the reviewed cap/smtp_transport.c pattern (resolve adapter
 * + KlConnectOp hooks + private KlEventCtx pump + socket-provider wrappers), MINUS
 * the KlStream: a synchronous SQL wire connection needs no queued-write /
 * read pause-resume / graceful-close machinery. After the race is won the winning
 * fd is set_blocking()'d and every subsequent byte is plain blocking recv / send
 * with no event loop (design D1).
 *
 * TLS stays the shared hl_tls_client_* helpers layered over the blocking fd
 * (design D2). This transport only STORES the optional attached HlTlsClient and
 * routes send/recv through it; the SSLRequest negotiation + handshake belong to
 * the wire client (pg_conn.c / mysql_conn.c), which hands the session here via attach_tls.
 *
 * The transport is a HEAP allocation reached through an opaque handle so the
 * exceptional non-detachment path can drop the whole block intentionally and
 * safely (a live op keeps referencing its own storage). See the header banner.
 *
 * NO vendor/keel/src header is used. keel/connect_op_detail.h + keel/event_ctx.h
 * are included solely so KlConnectOp / KlEventCtx can be EMBEDDED fields (storage
 * sizing via the public opt-in layout); their internal struct fields are never
 * read or written.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/cap/db_transport.h"
#include "hull/shared/dispatch_meter.h"   /* excluded waits */
#include "hull/shared/tls_client.h"   /* hl_tls_client_read/_write/_shutdown/_free */
#include "hull/utils/alloc.h"         /* optional embedder HlAllocator (D6) */

/* PUBLIC Keel headers only. */
#include <keel/connect_op.h>
#include <keel/connect_op_detail.h> /* opt-in layout: embed a KlConnectOp (storage only) */
#include <keel/event_ctx.h>
#include <keel/event.h>
#include <keel/socket.h>
#include <keel/sockaddr.h>
#include <keel/handle.h>
#include <keel/timer.h>
#include <keel/error.h>
#include <keel/allocator.h>
#include <keel/clock.h>   /* kl_monotonic_ms: monotonic connect deadline */

/* Resolution (cap/net_resolve.c) is a sandbox-compatible BLOCKING getaddrinfo, kept out of
 * the wire client (which the design keeps free of getaddrinfo/socket/poll/raw I/O).
 * This preserves the current resolver behavior: /etc/hosts, search domains, and
 * the OS resolver the kernel-sandbox network-outbound grant permits. */
#include <sys/socket.h>   /* AF_INET / AF_INET6 (cosmo needs it explicit) */
#include "hull/cap/net_resolve.h"
#include <sys/time.h>     /* struct timeval for SO_RCVTIMEO/SNDTIMEO (set_io_timeout) */
#include <poll.h>         /* hl_db_transport_wait_readable's sliced wait */
#include <fcntl.h>        /* O_NONBLOCK for the sliced TLS read */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>   /* atoi, calloc, free */
#include <string.h>

#include "log.h"

/* One connection's byte transport (opaque to consumers; defined here). Heap-
 * allocated; the exceptional non-detachment path leaks the whole block. */
struct HlDbTransport {
    /* Borrowed, immutable, outlives the connection (docs/db_transport_extraction.md). */
    const KlSocketProvider *sp;

    /* Stable backend label ("pg" / "mysql" / "valkey") for diagnostics only - used
     * solely in the connect-op non-detachment log_error calls, never in behavior or
     * a public error token. Points at a caller-supplied string literal. */
    const char *tag;

    /* Optional embedder allocator (D6). When non-NULL, this transport's heap block
     * AND the KlEventCtx scratch come from it, and it is RETAINED here for the
     * matching frees (including the non-detachment leak, where nothing is freed).
     * NULL selects libc (pg/mysql). hl_alloc_* fall back to libc on NULL, so the
     * allocation paths are unconditional. */
    HlAllocator *hl_alloc;

    /* Owned: the private connect-time event context. Created only when a race is
     * needed (hl_db_transport_connect); the adopt path leaves it uninitialized. */
    KlEventCtx  ev;
    int         ev_ready;      /* 1 once kl_event_ctx_init succeeded            */
    KlAllocator alloc;         /* event-ctx allocator (event-loop lifetime)     */

    /* Owned: the embedded KlConnectOp and its resolved address set. */
    KlConnectOp connect_op;       /* embedded (connect_op_detail.h: storage only) */
    int         connect_started;  /* 1 once kl_connect_op_start succeeded        */
    KlSockAddr  addrs[KL_CONNECT_MAX_ADDRS];
    int         naddrs;
    KlSocketHandle attempt_fd[KL_CONNECT_MAX_ADDRS]; /* in-flight racing fds     */
    int         attempt_armed[KL_CONNECT_MAX_ADDRS]; /* 1 if a watcher is armed  */

    /* Connect outcome. */
    int             connect_done;      /* on_done fired                          */
    KlConnectResult connect_result;
    int             connect_error;

    /* Overall connect deadline (TCP establishment only, design D3). */
    int64_t   deadline_timer;   /* Keel timer id, or -1                          */
    uint64_t  deadline_ms;      /* absolute monotonic instant, or 0 = unbounded  */
    int       deadline_fired;

    /* RFC 8305 Connection Attempt Delay timer (the Happy-Eyeballs stagger). */
    int64_t   delay_timer;      /* Keel timer id, or -1                          */

    /* The winning connected descriptor (blocking after connect). */
    KlSocketHandle fd;

    /* Owned: optional attached TLS session. When non-NULL, send/recv tunnel
     * through it (design D2); the transport frees it in close. */
    struct HlTlsClient *tls;

    /* Asked after every connect pump step (hl_db_transport_connect_stop):
     * the run's budget / deadline. NULL for none. */
    HlDbWaitStopFn connect_stop;
    void          *connect_stop_ud;
    int            connect_stopped;

    /* The I/O timeout hl_db_transport_set_io_timeout last set (0 = none):
     * what a sliced TLS read puts back. */
    int            io_timeout_ms;

    /* 1 once a sliced send or read stopped or failed part-way, or the owner
     * aborted the connection (hl_db_transport_abort): the TLS stream is out
     * of step - a part-sent record may be pending (ssl->out_left) and the
     * peer may not be reading - so close sends no close_notify (audit 24). */
    int            broken;
};

/* SIGPIPE suppression on send has parity with the wire client: the winning / adopted fd
 * gets SO_NOSIGPIPE via the provider's set_nosigpipe hook where the platform
 * offers it, and the POSIX provider's send applies MSG_NOSIGNAL internally, so
 * hl_db_transport_send never emits SIGPIPE. */

#define DBTP_PUMP_STEP_MS   50   /* one kl_event_ctx_run readiness wait (a bounded increment) */

/* Teardown detachment confirm is ITERATION-bounded (deterministic), NOT
 * wall-bounded: after cancel a well-behaved op retires everything synchronously
 * and detaches within 0-1 steps, so this bound only decides when to declare a
 * pathological non-detachment (fail closed, preserve storage). This is a teardown
 * safety bound, never the connect operation's deadline (which stays select(NULL)
 * unbounded when timeout_ms <= 0). */
#define DBTP_DETACH_MAX_STEPS  256

/* RFC 8305 Connection Attempt Delay: wait before starting the next address while
 * an earlier attempt is still in flight (the Happy-Eyeballs stagger). */
#define DBTP_CONNECT_ATTEMPT_DELAY_MS  250

/* ────────────────────────────────────────────────────────────────────────────
 * Socket provider: an immutable process-wide ops table. We call its PUBLIC ops
 * directly. Would-block / EINPROGRESS / EINTR classification prefers the
 * provider's io_status op and falls back to hosted errno only when it is absent.
 * ────────────────────────────────────────────────────────────────────────── */

static const KlSocketProvider *g_sp;
static pthread_once_t          g_sp_once = PTHREAD_ONCE_INIT;
static void init_sp(void) { g_sp = kl_socket_provider_posix(); }
static const KlSocketProvider *default_provider(void)
{
    pthread_once(&g_sp_once, init_sp);
    return g_sp;
}


#ifdef HL_DB_TRANSPORT_TEST_HOOKS
/* Test-only seam (compiled ONLY under -DHL_DB_TRANSPORT_TEST_HOOKS, ABSENT from the
 * production object). db_transport_test_socket_provider REPLACES the default POSIX provider
 * for every sp_* op; db_transport_test_resolve fills t->addrs in exact injected order;
 * db_transport_test_checkpoint observes each pump checkpoint; db_transport_test_force_no_detach makes
 * the detach-confirm predicate report "not detached" so a test can drive the
 * pathological non-detachment path (preserve storage + retryable close);
 * db_transport_test_force_alloc_fail makes transport_new return NULL so a test can drive the
 * allocation-failure path (adopt must still consume the descriptor). */
const KlSocketProvider *db_transport_test_socket_provider;
int (*db_transport_test_resolve)(HlDbTransport *t, const char *host, int port);
void (*db_transport_test_checkpoint)(HlDbTransport *t, unsigned idx);
int  db_transport_test_force_no_detach;
int  db_transport_test_force_alloc_fail;
static unsigned db_transport_test_checkpoint_seq;
#endif

/* The active provider: a test-supplied one when set, else the transport's own
 * borrowed reference. */
static const KlSocketProvider *active_sp(const HlDbTransport *t)
{
#ifdef HL_DB_TRANSPORT_TEST_HOOKS
    if (db_transport_test_socket_provider) return db_transport_test_socket_provider;
#endif
    return t->sp ? t->sp : default_provider();
}

/* Required provider op subset + capability. Missing any is fail-closed: the
 * private event loop watches provider handles (needs KL_SOCK_CAP_NATIVE_FD), and
 * the connect / I/O / close paths dereference these ops. io_status and
 * set_nosigpipe are OPTIONAL (documented hosted-errno / no-op fallbacks). */
static int validate_provider(const KlSocketProvider *sp)
{
    if (!sp || !sp->ops)
        return -1;
    const KlSocketOps *o = sp->ops;
    if (!o->socket || !o->connect || !o->close || !o->send || !o->recv ||
        !o->get_so_error || !o->set_nonblocking || !o->set_blocking)
        return -1;
    if (!kl_socket_provider_has_cap(sp, KL_SOCK_CAP_NATIVE_FD))
        return -1;
    return 0;
}

static KlSocketHandle sp_socket(const HlDbTransport *t, int domain, int type, int protocol)
{ const KlSocketProvider *sp = active_sp(t); return sp->ops->socket(sp->context, domain, type, protocol); }
static int sp_set_nonblocking(const HlDbTransport *t, KlSocketHandle fd)
{ const KlSocketProvider *sp = active_sp(t); return sp->ops->set_nonblocking(sp->context, fd); }
static int sp_set_blocking(const HlDbTransport *t, KlSocketHandle fd)
{ const KlSocketProvider *sp = active_sp(t); return sp->ops->set_blocking(sp->context, fd); }
static void sp_set_nosigpipe(const HlDbTransport *t, KlSocketHandle fd)
{ const KlSocketProvider *sp = active_sp(t); if (sp->ops->set_nosigpipe) sp->ops->set_nosigpipe(sp->context, fd); }
static int sp_connect(const HlDbTransport *t, KlSocketHandle fd, const KlSockAddr *a)
{ const KlSocketProvider *sp = active_sp(t); return sp->ops->connect(sp->context, fd, a); }
static int sp_get_so_error(const HlDbTransport *t, KlSocketHandle fd, int *out)
{ const KlSocketProvider *sp = active_sp(t); return sp->ops->get_so_error(sp->context, fd, out); }
static kl_ssize_t sp_send(const HlDbTransport *t, KlSocketHandle fd, const void *b, size_t n)
{ const KlSocketProvider *sp = active_sp(t); return sp->ops->send(sp->context, fd, b, n); }
static kl_ssize_t sp_recv(const HlDbTransport *t, KlSocketHandle fd, void *b, size_t n)
{ const KlSocketProvider *sp = active_sp(t); return sp->ops->recv(sp->context, fd, b, n); }
static int sp_close(const HlDbTransport *t, KlSocketHandle fd)
{ const KlSocketProvider *sp = active_sp(t); return sp->ops->close(sp->context, fd); }

/* Classify the last op: prefer the provider's io_status, else hosted errno. */
static KlIoStatus sp_io_status(const HlDbTransport *t)
{
    const KlSocketProvider *sp = active_sp(t);
    if (sp->ops->io_status)
        return sp->ops->io_status(sp->context);
    switch (errno) {
        case EINTR:       return KL_IO_INTERRUPTED;
        case EINPROGRESS: return KL_IO_PENDING;
#if EAGAIN != EWOULDBLOCK
        case EAGAIN:      return KL_IO_PENDING;
        case EWOULDBLOCK: return KL_IO_PENDING;
#else
        case EAGAIN:      return KL_IO_PENDING;
#endif
        case EPIPE:       return KL_IO_CLOSED;
        case ECONNRESET:  return KL_IO_RESET;
        case 0:           return KL_IO_OK;
        default:          return KL_IO_FATAL;
    }
}

static void set_err(char *dst, size_t cap, const char *msg)
{ if (dst && cap) snprintf(dst, cap, "%s", msg); }

/* ────────────────────────────────────────────────────────────────────────────
 * KlConnectOp hooks (bring-your-own I/O).
 *
 * Resolution is a sandbox-compatible BLOCKING getaddrinfo (or an IP-literal fast
 * path) that completes synchronously before start; the hook only yields the
 * pre-filled address list to KlConnectOp.
 * ────────────────────────────────────────────────────────────────────────── */

static void co_connect_watcher(KlSocketHandle fd, KlEventMask ready, void *user_data);

/* Resolve host:port into t->addrs. An IP-literal host takes the no-DNS
 * kl_sockaddr_parse fast path; a hostname goes through getaddrinfo. Returns
 * naddrs (>=1) or 0. */
static int resolve_addrs(HlDbTransport *t, const char *host, int port)
{
#ifdef HL_DB_TRANSPORT_TEST_HOOKS
    if (db_transport_test_resolve)
        return db_transport_test_resolve(t, host, port);
#endif
    /* The shared loop (cap/net_resolve.c): address literals without a
     * lookup, then getaddrinfo, keeping each IPv6 scope id. */
    return hl_net_resolve(host, port, t->addrs, KL_CONNECT_MAX_ADDRS);
}

static int co_start_resolve(void *ctx)
{
    HlDbTransport *t = ctx;
    /* t->naddrs was filled by resolve_addrs before start (synchronous, inline). */
    if (t->naddrs < 1) {
        kl_connect_op_on_resolve_failed(&t->connect_op, (int)KL_ERR_DNS);
        return 0;
    }
    kl_connect_op_on_resolved(&t->connect_op, t->naddrs);
    return 0;
}

static int co_start_attempt(void *ctx, int idx, int *out_err)
{
    HlDbTransport *t = ctx;
    if (idx < 0 || idx >= t->naddrs) { *out_err = (int)KL_ERR_CONNECT; return -1; }

    KlSocketHandle fd = sp_socket(t, t->addrs[idx].family == KL_AF_INET6 ? AF_INET6
                                                                         : AF_INET,
                                  SOCK_STREAM, 0);
    if (!kl_handle_valid(fd)) { *out_err = (int)KL_ERR_CONNECT; return -1; }
    if (sp_set_nonblocking(t, fd) < 0) { sp_close(t, fd); *out_err = (int)KL_ERR_CONNECT; return -1; }
    sp_set_nosigpipe(t, fd);

    int rc = sp_connect(t, fd, &t->addrs[idx]);
    if (rc < 0 && sp_io_status(t) != KL_IO_PENDING) {
        sp_close(t, fd);
        *out_err = (int)KL_ERR_CONNECT;
        return -1;   /* hard local failure: advance to the next address */
    }
    if (kl_watcher_add(&t->ev, fd, KL_EVENT_WRITE, co_connect_watcher, t) != 0) {
        /* Keel f97bcc95 (interim): a failed add of an fd not yet watched can
         * leave a kqueue READ filter tagged with Keel's freed node (never this
         * user_data); only closing the fd removes it, so the fd is closed or the
         * owner failed promptly. The del is a no-op there today; kept, it is
         * what detaches once Keel's correction makes failed adds clean. */
        kl_watcher_del(&t->ev, fd);
        sp_close(t, fd);
        *out_err = (int)KL_ERR_CONNECT;
        return -1;
    }
    t->attempt_fd[idx]    = fd;
    t->attempt_armed[idx] = 1;

    if (rc == 0) {   /* connected immediately (loopback often does) */
        kl_watcher_del(&t->ev, fd);
        t->attempt_armed[idx] = 0;
        t->attempt_fd[idx]    = KL_INVALID_SOCKET;
        kl_connect_op_on_attempt_connected(&t->connect_op, idx, fd);
    }
    return 0;
}

static void co_connect_watcher(KlSocketHandle fd, KlEventMask ready, void *user_data)
{
    HlDbTransport *t = user_data;
    (void)ready;
    int idx = -1;
    for (int i = 0; i < t->naddrs; i++)
        if (t->attempt_fd[i] == fd) { idx = i; break; }
    if (idx < 0) return;

    int soerr = 0;
    int gsrc = sp_get_so_error(t, fd, &soerr);
    kl_watcher_del(&t->ev, fd);
    t->attempt_armed[idx] = 0;
    if (gsrc == 0 && soerr == 0) {
        t->attempt_fd[idx] = KL_INVALID_SOCKET;   /* ownership moves to the op */
        kl_connect_op_on_attempt_connected(&t->connect_op, idx, fd);
    } else {
        sp_close(t, fd);
        t->attempt_fd[idx] = KL_INVALID_SOCKET;
        kl_connect_op_on_attempt_failed(&t->connect_op, idx, (int)KL_ERR_CONNECT);
    }
}

static void co_cancel_attempt(void *ctx, int idx)
{
    HlDbTransport *t = ctx;
    if (idx >= 0 && idx < t->naddrs && kl_handle_valid(t->attempt_fd[idx])) {
        if (t->attempt_armed[idx]) {
            kl_watcher_del(&t->ev, t->attempt_fd[idx]);
            t->attempt_armed[idx] = 0;
        }
        sp_close(t, t->attempt_fd[idx]);
        t->attempt_fd[idx] = KL_INVALID_SOCKET;
    }
    kl_connect_op_on_attempt_failed(&t->connect_op, idx, (int)KL_ERR_CONNECT);
}

static void co_dispose_fd(void *ctx, KlSocketHandle fd)
{
    if (kl_handle_valid(fd))
        sp_close((HlDbTransport *)ctx, fd);
}

static void co_on_deadline_fired(void *user_data)
{
    HlDbTransport *t = user_data;
    t->deadline_timer = -1;
    t->deadline_fired = 1;
    kl_connect_op_on_deadline(&t->connect_op, (int)KL_ERR_TIMEOUT);
}

/* ── RFC 8305 Connection Attempt Delay (Happy Eyeballs stagger) ─────────────
 * arm_delay schedules a ~250 ms timer while an attempt is in flight; on fire it
 * tells the op to start the NEXT address (racing) rather than waiting for the
 * earlier attempt to fail. cancel_delay retires the timer synchronously (the
 * KlConnectOp contract requires it when arm_delay is set). */
static void co_on_delay_fired(void *user_data)
{
    HlDbTransport *t = user_data;
    t->delay_timer = -1;
    kl_connect_op_on_delay(&t->connect_op);
}
static int co_arm_delay(void *ctx)
{
    HlDbTransport *t = ctx;
    t->delay_timer = kl_timer_add(&t->ev, DBTP_CONNECT_ATTEMPT_DELAY_MS,
                                  co_on_delay_fired, t);
    if (t->delay_timer < 0)
        return -1;   /* arm failed: the machine fast-starts the next address */
    return 0;
}
static void co_cancel_delay(void *ctx)
{
    HlDbTransport *t = ctx;
    if (t->delay_timer >= 0) {
        kl_timer_cancel(&t->ev, t->delay_timer);
        t->delay_timer = -1;
    }
}

/* The overall connect deadline bounds TCP establishment only (design D3). It is
 * armed with the caller's remaining budget once, at start; the stagger timer does
 * not refresh it. When timeout_ms <= 0 the transport leaves arm_deadline OUT of
 * the hooks table entirely (below), so the op has no deadline (unbounded). */
static int co_arm_deadline(void *ctx, int *out_err)
{
    HlDbTransport *t = ctx;
    uint64_t now = kl_monotonic_ms();
    uint64_t delay = t->deadline_ms > now ? t->deadline_ms - now : 0;
    t->deadline_timer = kl_timer_add(&t->ev, delay, co_on_deadline_fired, t);
    if (t->deadline_timer < 0) { *out_err = (int)KL_ERR_TIMEOUT; return -1; }
    return 0;
}
static void co_cancel_deadline(void *ctx)
{
    HlDbTransport *t = ctx;
    if (t->deadline_timer >= 0) {
        kl_timer_cancel(&t->ev, t->deadline_timer);
        t->deadline_timer = -1;
    }
}

static void co_on_done(void *ctx, KlConnectResult result, KlSocketHandle fd, int error)
{
    HlDbTransport *t = ctx;
    t->connect_done = 1;
    t->connect_result = result;
    t->connect_error = error;
    if (result == KL_CONNECT_SUCCESS) {
        /* The winning fd is non-blocking (created that way for the race). Restore
         * blocking so every subsequent recv / send is plain blocking I/O with no
         * event loop (design D1). set_blocking is a validated-present required op;
         * a failure retires the fd + marks the op failed for the pump. */
        if (sp_set_blocking(t, fd) < 0) {
            t->connect_result = KL_CONNECT_FAILED;
            sp_close(t, fd);
            t->fd = KL_INVALID_SOCKET;
        } else {
            t->fd = fd;
        }
    }
}

/* Two hook tables: one WITH the deadline hooks (timeout_ms > 0), one WITHOUT (an
 * unbounded connect: no arm_deadline, so no deadline timer). The connect / delay
 * / dispose hooks are shared. on_detach is omitted: detachment is observed via
 * kl_connect_op_is_detached (no per-transport flag needed). */
static const KlConnectOpHooks DBTP_HOOKS_DEADLINE = {
    .start_resolve   = co_start_resolve,
    .cancel_resolve  = NULL,
    .start_attempt   = co_start_attempt,
    .cancel_attempt  = co_cancel_attempt,
    .dispose_fd      = co_dispose_fd,
    .arm_delay       = co_arm_delay,
    .cancel_delay    = co_cancel_delay,
    .arm_deadline    = co_arm_deadline,
    .cancel_deadline = co_cancel_deadline,
    .on_done         = co_on_done,
    .on_detach       = NULL,
};
static const KlConnectOpHooks DBTP_HOOKS_NO_DEADLINE = {
    .start_resolve   = co_start_resolve,
    .cancel_resolve  = NULL,
    .start_attempt   = co_start_attempt,
    .cancel_attempt  = co_cancel_attempt,
    .dispose_fd      = co_dispose_fd,
    .arm_delay       = co_arm_delay,
    .cancel_delay    = co_cancel_delay,
    .arm_deadline    = NULL,
    .cancel_deadline = NULL,
    .on_done         = co_on_done,
    .on_detach       = NULL,
};

/* ────────────────────────────────────────────────────────────────────────────
 * Event-loop pumps. The private KlEventCtx drives ONLY the connect phase.
 * ────────────────────────────────────────────────────────────────────────── */

static int done_connect(HlDbTransport *t)
{ return t->connect_done; }

static int done_connect_detached(HlDbTransport *t)
{
#ifdef HL_DB_TRANSPORT_TEST_HOOKS
    if (db_transport_test_force_no_detach) return 0;
#endif
    return kl_connect_op_is_detached(&t->connect_op);
}

static void pump_checkpoint(HlDbTransport *t)
{
#ifdef HL_DB_TRANSPORT_TEST_HOOKS
    if (db_transport_test_checkpoint)
        db_transport_test_checkpoint(t, db_transport_test_checkpoint_seq++);
#else
    (void)t;
#endif
}

/* Pump the connect op to its terminal (done_connect). When t->deadline_ms is set
 * (timeout_ms > 0) the loop is bounded by that single absolute connect ceiling;
 * when it is 0 (timeout_ms <= 0) the connect is TRULY UNBOUNDED - the loop pumps
 * in bounded DBTP_PUMP_STEP_MS increments with NO total deadline, until the op
 * completes (the select(..., NULL) contract, no hidden ceiling). Returns 0 when
 * done, -1 on a deadline expiry or an event-loop error. */
static int pump_connect(HlDbTransport *t)
{
    uint64_t dl = t->deadline_ms;   /* 0 == unbounded */
    for (;;) {
        pump_checkpoint(t);
        if (done_connect(t)) return 0;
        if (dl && kl_monotonic_ms() >= dl) return -1;
        uint64_t hl_mx = hl_meter_exclude_begin();   /* the peer's time */
        int hl_rr = kl_event_ctx_run(&t->ev, 64, DBTP_PUMP_STEP_MS);
        hl_meter_exclude_end(hl_mx);
        if (hl_rr < 0) return -1;
        if (done_connect(t)) return 0;
        if (dl && kl_monotonic_ms() >= dl) return -1;
        /* The caller's run is over its budget or past its deadline: a connect
         * to a host that never answers held the event loop for the whole
         * connect timeout (Valkey's up to 10 min) with neither checked
         * (audit 20). */
        if (t->connect_stop && t->connect_stop(t->connect_stop_ud)) {
            t->connect_stopped = 1;
            return -1;
        }
    }
}

/* Confirm the op has detached, ITERATION-bounded (a teardown safety bound, not
 * the connect deadline). Returns 0 detached, -1 if not within DBTP_DETACH_MAX_STEPS.
 * After kl_connect_op_cancel a well-behaved op retires everything and detaches
 * synchronously (or via queued work), so this returns at step 0-1. The pump is
 * NON-BLOCKING (timeout 0): detachment is never fd-readiness-driven here, so a
 * blocking wait would only stall the pathological non-detachment case; a bounded
 * non-blocking spin declares it promptly instead. */
static int pump_detach(HlDbTransport *t)
{
    for (int i = 0; i < DBTP_DETACH_MAX_STEPS; i++) {
        if (done_connect_detached(t)) return 0;
        if (kl_event_ctx_run(&t->ev, 64, 0 /* non-blocking poll */) < 0) return -1;
        if (done_connect_detached(t)) return 0;
    }
    return -1;
}

/* ────────────────────────────────────────────────────────────────────────────
 * Connect-time teardown. Cancels a still-live op and confirms detachment before
 * retiring embedded storage (frozen rule 4). Returns 0 when the transport is fully
 * quiesced (event ctx freed, no live op) and the heap block may be freed; returns
 * -1 iff the op will NOT confirm detachment - in which case NOTHING is freed (the
 * live op still references its storage) and the caller must preserve or leak the
 * whole allocation.
 * ────────────────────────────────────────────────────────────────────────── */
static int connect_teardown(HlDbTransport *t)
{
    if (t->connect_started && !kl_connect_op_is_detached(&t->connect_op)) {
        kl_connect_op_cancel(&t->connect_op);
        if (pump_detach(t) != 0 || !kl_connect_op_is_detached(&t->connect_op)) {
            log_error("%s: connect op did not confirm detachment; preserving the "
                      "whole transport allocation (a live op still references it)",
                      t->tag);
            return -1;   /* preserve: do NOT free the event ctx / the block */
        }
    }

    /* Retire the winning fd + any escaped racing fds + timers. The op's cancel
     * path normally retires racing attempt fds already, so these find none. */
    if (kl_handle_valid(t->fd)) {
        sp_close(t, t->fd);
        t->fd = KL_INVALID_SOCKET;
    }
    for (int i = 0; i < KL_CONNECT_MAX_ADDRS; i++) {
        if (kl_handle_valid(t->attempt_fd[i])) {
            if (t->attempt_armed[i])
                kl_watcher_del(&t->ev, t->attempt_fd[i]);
            sp_close(t, t->attempt_fd[i]);
            t->attempt_fd[i] = KL_INVALID_SOCKET;
        }
    }
    if (t->delay_timer >= 0) {
        kl_timer_cancel(&t->ev, t->delay_timer);
        t->delay_timer = -1;
    }
    if (t->deadline_timer >= 0) {
        kl_timer_cancel(&t->ev, t->deadline_timer);
        t->deadline_timer = -1;
    }
    if (t->ev_ready) {
        kl_event_ctx_free(&t->ev);
        t->ev_ready = 0;
    }
    return 0;
}

/* ────────────────────────────────────────────────────────────────────────────
 * Public API.
 * ────────────────────────────────────────────────────────────────────────── */

static HlDbTransport *transport_new(const KlSocketProvider *sp, const char *tag,
                                    HlAllocator *hl_alloc)
{
#ifdef HL_DB_TRANSPORT_TEST_HOOKS
    if (db_transport_test_force_alloc_fail) return NULL;   /* simulate calloc failure */
#endif
    HlDbTransport *t = hl_alloc_calloc(hl_alloc, 1, sizeof *t);   /* NULL -> libc */
    if (!t) return NULL;
    t->sp = sp;
    t->tag = tag ? tag : "db";
    t->hl_alloc = hl_alloc;
    t->fd = KL_INVALID_SOCKET;
    t->deadline_timer = -1;
    t->delay_timer = -1;
    t->connect_result = KL_CONNECT_CANCELLED;
    for (int i = 0; i < KL_CONNECT_MAX_ADDRS; i++)
        t->attempt_fd[i] = KL_INVALID_SOCKET;
    return t;
}

/* Fail a connect: tear down, then free the block iff fully quiesced; otherwise
 * leak the whole allocation intentionally (a live op still references it). Always
 * returns NULL. */
static HlDbTransport *connect_fail(HlDbTransport *t, char *errbuf, size_t errlen,
                                 const char *msg)
{
    set_err(errbuf, errlen, msg);
    if (connect_teardown(t) == 0)
        hl_alloc_free(t->hl_alloc, t, sizeof *t);
    /* else: intentional safe leak - the op will not detach; never free under it. */
    return NULL;
}

HlDbTransport *hl_db_transport_connect(const char *tag, HlAllocator *alloc,
                                       const char *host, const char *port,
                                       int timeout_ms,
                                       const KlSocketProvider *sp_or_NULL,
                                       char *errbuf, size_t errlen)
{
    return hl_db_transport_connect_stop(tag, alloc, host, port, timeout_ms,
                                        sp_or_NULL, NULL, NULL, errbuf, errlen);
}

HlDbTransport *hl_db_transport_connect_stop(const char *tag, HlAllocator *alloc,
                                            const char *host, const char *port,
                                            int timeout_ms,
                                            const KlSocketProvider *sp_or_NULL,
                                            HlDbWaitStopFn stop, void *stop_ud,
                                            char *errbuf, size_t errlen)
{
    if (!host || !port) {
        set_err(errbuf, errlen, "invalid connect arguments");
        return NULL;
    }
    /* Digits only, at most five: atoi wrapped "4294972528" to 5232, which
     * then passed the range check. */
    int port_n = 0;
    size_t port_len = strlen(port);
    if (port_len == 0 || port_len > 5) port_n = -1;
    for (size_t i = 0; port_n >= 0 && i < port_len; i++) {
        if (port[i] < '0' || port[i] > '9') port_n = -1;
        else port_n = port_n * 10 + (port[i] - '0');
    }
    if (port_n < 1 || port_n > 65535) {
        set_err(errbuf, errlen, "invalid port");
        return NULL;
    }
    const KlSocketProvider *sp = sp_or_NULL ? sp_or_NULL : default_provider();
    if (validate_provider(sp) != 0) {
        set_err(errbuf, errlen, "socket provider missing a required op or KL_SOCK_CAP_NATIVE_FD");
        return NULL;
    }

    HlDbTransport *t = transport_new(sp, tag, alloc);
    if (!t) { set_err(errbuf, errlen, "out of memory"); return NULL; }
    t->connect_stop = stop;
    t->connect_stop_ud = stop_ud;
    /* Event-ctx scratch rides the embedder allocator (D6) via the canonical
     * hl_alloc_kl adapter; hl_alloc_kl(NULL) delegates to libc, so pg/mysql keep
     * their prior (libc) behavior. */
    t->alloc = hl_alloc_kl(alloc);

    if (kl_event_ctx_init(&t->ev, &t->alloc) != 0) {
        set_err(errbuf, errlen, "failed to init event context");
        hl_alloc_free(t->hl_alloc, t, sizeof *t);
        return NULL;
    }
    t->ev_ready = 1;

    /* Sandbox-compatible blocking system resolve (or IP-literal fast path),
     * inline before start. */
    t->naddrs = resolve_addrs(t, host, port_n);
    if (t->naddrs < 1)
        return connect_fail(t, errbuf, errlen, "could not resolve host");

    /* Freeze the connect deadline AFTER the blocking resolve (DNS is outside the
     * TCP-establishment bound, design D3). timeout_ms <= 0 leaves deadline_ms 0
     * (unbounded) and picks the no-deadline hook table. */
    const KlConnectOpHooks *hooks;
    if (timeout_ms > 0) {
        t->deadline_ms = kl_monotonic_ms() + (uint64_t)timeout_ms;
        hooks = &DBTP_HOOKS_DEADLINE;
    } else {
        hooks = &DBTP_HOOKS_NO_DEADLINE;
    }

    if (kl_connect_op_init(&t->connect_op, hooks, t) != 0)
        return connect_fail(t, errbuf, errlen, "failed to init connect op");
    if (kl_connect_op_start(&t->connect_op) != 0)
        return connect_fail(t, errbuf, errlen, "failed to start connect op");
    t->connect_started = 1;

    if (pump_connect(t) != 0 ||
        t->connect_result != KL_CONNECT_SUCCESS || !kl_handle_valid(t->fd))
        return connect_fail(t, errbuf, errlen, t->connect_stopped
            ? "connect stopped (instruction or time limit exceeded)"
            : "connection failed");

    /* Connect succeeded: the winning fd is already blocking and handed to us, but
     * the op still needs confirmed detachment before its embedded storage is
     * reusable. Confirm detachment, then free the connect-only event ctx: post-
     * connect I/O is pure blocking, no loop. If it will not detach, fail closed
     * (retire the fd) and leak the whole allocation - never free under a live op. */
    if (!kl_connect_op_is_detached(&t->connect_op)) {
        if (pump_detach(t) != 0 || !kl_connect_op_is_detached(&t->connect_op)) {
            set_err(errbuf, errlen, "connect op did not detach");
            if (kl_handle_valid(t->fd)) { sp_close(t, t->fd); t->fd = KL_INVALID_SOCKET; }
            log_error("%s: connect op did not detach after success; leaking the "
                      "transport allocation (a live op still references it)",
                      t->tag);
            return NULL;   /* intentional safe leak */
        }
    }
    if (t->delay_timer >= 0) {
        kl_timer_cancel(&t->ev, t->delay_timer);
        t->delay_timer = -1;
    }
    if (t->deadline_timer >= 0) {
        kl_timer_cancel(&t->ev, t->deadline_timer);
        t->deadline_timer = -1;
    }
    kl_event_ctx_free(&t->ev);
    t->ev_ready = 0;
    return t;
}

HlDbTransport *hl_db_transport_adopt(const char *tag, HlAllocator *alloc, int fd,
                                     const KlSocketProvider *sp_or_NULL,
                                     char *errbuf, size_t errlen)
{
    if (fd < 0) {
        set_err(errbuf, errlen, "invalid descriptor");
        return NULL;
    }
    const KlSocketProvider *sp = sp_or_NULL ? sp_or_NULL : default_provider();
    if (validate_provider(sp) != 0) {
        /* Invalid provider: we cannot know how to close @p fd, so leave it with
         * the caller (the only non-consuming failure other than fd < 0). */
        set_err(errbuf, errlen, "socket provider missing a required op or KL_SOCK_CAP_NATIVE_FD");
        return NULL;
    }
    HlDbTransport *t = transport_new(sp, tag, alloc);
    if (!t) {
        /* CONSUME @p fd: the provider is valid, so close the descriptor through it
         * rather than leaking it. This upholds hl_{pg,my}_conn_start's take-ownership
         * contract (fd is closed on every failure once adoption has a valid
         * provider), and closes it EXACTLY once. */
        sp->ops->close(sp->context, (KlSocketHandle)fd);
        set_err(errbuf, errlen, "out of memory");
        return NULL;
    }
    t->fd = (KlSocketHandle)fd;
    /* SIGPIPE suppression parity: every subsequent write goes through
     * hl_db_transport_send (nosignal flag) plus this per-fd SO_NOSIGPIPE where the
     * platform offers it. No event ctx, no resolution, no racing (the adopt path). */
    sp_set_nosigpipe(t, t->fd);
    return t;
}

int hl_db_transport_attach_tls(HlDbTransport *t, struct HlTlsClient *tls)
{
    if (!t || !tls)                    return -1;  /* one-shot + non-NULL required */
    if (!kl_handle_valid(t->fd))       return -1;  /* require a live descriptor    */
    if (t->tls)                        return -1;  /* reject a second attachment   */
    t->tls = tls;
    return 0;
}

ssize_t hl_db_transport_send(HlDbTransport *t, const uint8_t *buf, size_t len)
{
    if (!t || !kl_handle_valid(t->fd))
        return -1;
    if (t->tls)
        return hl_tls_client_write((int)t->fd, t->tls, buf, len);
    /* EINTR retry classified via the provider's io_status (hosted-errno fallback
     * when absent). SIGPIPE suppression is the fd's SO_NOSIGPIPE + the provider's
     * internal nosignal send flag. */
    kl_ssize_t n;
    do { n = sp_send(t, t->fd, buf, len); }
    while (n < 0 && sp_io_status(t) == KL_IO_INTERRUPTED);
    return (ssize_t)n;
}

ssize_t hl_db_transport_recv(HlDbTransport *t, uint8_t *buf, size_t len)
{
    if (!t || !kl_handle_valid(t->fd))
        return -1;
    if (t->tls) {
        /* The TLS read returns 0 for "nothing for the caller yet" - a record
         * that carried no application data (a post-handshake message) - and
         * -1 for EOF / error. The DB clients read 0 as "connection closed by
         * server", so such a record ended the connection. Retry it; a socket
         * read timeout (SO_RCVTIMEO: EAGAIN) still returns at once. */
        for (int tries = 0; ; tries++) {
            errno = 0;
            ssize_t n = hl_tls_client_read((int)t->fd, t->tls, buf, len);
            if (n != 0 || len == 0) return n;
            if (errno == EAGAIN || errno == EWOULDBLOCK || tries >= 64)
                return -1;
        }
    }
    kl_ssize_t n;
    do { n = sp_recv(t, t->fd, buf, len); }
    while (n < 0 && sp_io_status(t) == KL_IO_INTERRUPTED);
    return (ssize_t)n;
}

int hl_db_transport_time_left(uint64_t *start, int timeout_ms)
{
    if (timeout_ms <= 0)
        return 0;
    uint64_t now = kl_monotonic_ms();
    if (*start == 0)
        *start = now ? now : 1;
    uint64_t spent = now >= *start ? now - *start : 0;
    if (spent >= (uint64_t)timeout_ms)
        return -1;
    return (int)((uint64_t)timeout_ms - spent);
}

ssize_t hl_db_transport_recv_sliced(HlDbTransport *t, uint8_t *buf, size_t len,
                                    int timeout_ms, HlDbWaitStopFn stop,
                                    void *ud)
{
    /* Plaintext: the caller's hl_db_transport_wait_readable saw bytes, so a
     * recv returns at once. TLS plaintext already decrypted: the same. */
    if (!t || !t->tls || len == 0 || hl_db_transport_pending(t) > 0)
        return hl_db_transport_recv(t, buf, len);
    int fd = hl_db_transport_fd(t);
    if (fd < 0)
        return -1;
    /* A TLS read decrypts whole records: readable on a record's first byte,
     * the read then blocked for the rest under SO_RCVTIMEO - the whole
     * ?read_timeout= (300 s by default, 0 = for ever) - with no budget or
     * deadline checked, so a server sending half a record held the event
     * loop (audit 20). A one-slice SO_RCVTIMEO was not enough: a peer that
     * sent the record a byte at a time, each within the slice, kept the one
     * TLS read collecting it with nothing asked (audit 21). So the socket is
     * read non-blocking: every chunk returns control (the TLS session keeps
     * the partial record), and the run is asked after each. Without a stop
     * function (a Postgres COMMIT's reply read on past a trip) the reads are
     * sliced the same way: it fell back to the one blocking read, and the
     * timeout was checked only between records (audit 22). */
    int saved = fcntl(fd, F_GETFL, 0);
    if (saved < 0 ||
        ((saved & O_NONBLOCK) == 0 && fcntl(fd, F_SETFL, saved | O_NONBLOCK) < 0))
        return -1;
    uint64_t start = 0;
    ssize_t n;
    for (int empty = 0; ; ) {
        errno = 0;
        n = hl_tls_client_read(fd, t->tls, buf, len);
        if (n != 0)
            break;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {   /* nothing more yet */
            if (stop && stop(ud)) { n = -2; break; }
            int left = hl_db_transport_time_left(&start, timeout_ms);
            if (left < 0) { n = -1; break; }
            int slice = HL_DB_WAIT_SLICE_MS;
            if (left > 0 && left < slice) slice = left;
            struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
            uint64_t hl_mx = hl_meter_exclude_begin();
            int hl_pr = poll(&pfd, 1, slice);
            hl_meter_exclude_end(hl_mx);
            if (hl_pr < 0 && errno != EINTR) { n = -1; break; }
            continue;
        }
        /* A record with no application data (see hl_db_transport_recv). */
        if (++empty >= 64) { n = -1; break; }
    }
    if ((saved & O_NONBLOCK) == 0 && fcntl(fd, F_SETFL, saved) < 0)
        n = -1;   /* a descriptor left non-blocking would fail later reads */
    if (n < 0)
        t->broken = 1;   /* the session may hold a part-read record */
    return n;
}

int hl_db_transport_send_sliced(HlDbTransport *t, const uint8_t *buf,
                                size_t len, int timeout_ms,
                                HlDbWaitStopFn stop, void *ud)
{
    if (len == 0)
        return 0;
    int fd = hl_db_transport_fd(t);
    if (fd < 0 || !buf)
        return -1;
    /* A blocking send (or TLS write) waited for the peer to take the bytes
     * under SO_SNDTIMEO alone - the whole ?read_timeout=, for ever with 0 -
     * asking no budget and no run deadline: a server that stopped reading a
     * large conn.exec held the event loop (audit 23). As the TLS read in
     * hl_db_transport_recv_sliced, the socket is written non-blocking: every
     * chunk the kernel takes returns control, the run is asked after each one
     * that leaves bytes to go and after each quiet slice, and the whole
     * message shares one deadline (a peer taking a byte now and then cannot
     * restart it). */
    int saved = fcntl(fd, F_GETFL, 0);
    if (saved < 0 ||
        ((saved & O_NONBLOCK) == 0 && fcntl(fd, F_SETFL, saved | O_NONBLOCK) < 0))
        return -1;
    uint64_t start = 0;
    size_t sent = 0;
    int rc = 0;
    /* A TLS write reports WANT_WRITE and WANT_READ alike (0), and a session
     * that must read first (a post-handshake message) is not helped by a
     * writable socket: polling POLLOUT returned at once and the loop spun
     * (audit 39). So a TLS write that stays blocked after the socket was
     * found writable waits for POLLIN next, and back for POLLOUT after a
     * readable socket did not unblock it either. */
    short want = POLLOUT;
    int ready_last = 0;   /* the last poll found the socket ready */
    while (sent < len) {
        int blocked = 0;
        if (t->tls) {
            /* 0 = WANT_WRITE / WANT_READ: the TLS session keeps the record it
             * built and wants the same bytes again, which the loop resends. */
            errno = 0;
            ssize_t n = hl_tls_client_write(fd, t->tls, buf + sent, len - sent);
            if (n < 0) { rc = -1; break; }
            if (n == 0) {
                blocked = 1;
                if (ready_last) want = (want == POLLOUT) ? POLLIN : POLLOUT;
            } else {
                sent += (size_t)n;
                want = POLLOUT;
            }
            ready_last = 0;
        } else {
            kl_ssize_t n = sp_send(t, t->fd, buf + sent, len - sent);
            if (n < 0) {
                KlIoStatus st = sp_io_status(t);
                if (st == KL_IO_INTERRUPTED) continue;
                /* sp_io_status's errno fallback reports EAGAIN as PENDING
                 * (its connect use); a send has no EINPROGRESS. */
                if (st != KL_IO_WOULD_BLOCK && st != KL_IO_PENDING) {
                    rc = -1; break;
                }
                blocked = 1;
            } else if (n == 0) {
                rc = -1; break;
            } else {
                sent += (size_t)n;
            }
        }
        if (sent >= len)
            break;
        if (stop && stop(ud)) { rc = -2; break; }
        int left = hl_db_transport_time_left(&start, timeout_ms);
        if (left < 0) { rc = -1; break; }
        if (!blocked)
            continue;
        int slice = HL_DB_WAIT_SLICE_MS;
        if (left > 0 && left < slice) slice = left;
        /* Intentional native-FD escape, as set_io_timeout (KL_SOCK_CAP_NATIVE_FD). */
        struct pollfd pfd = { .fd = fd, .events = t->tls ? want : POLLOUT,
                              .revents = 0 };
        uint64_t hl_mx = hl_meter_exclude_begin();
        int pr = poll(&pfd, 1, slice);
        hl_meter_exclude_end(hl_mx);
        if (pr < 0 && errno != EINTR) { rc = -1; break; }
        ready_last = pr > 0;
    }
    if ((saved & O_NONBLOCK) == 0 && fcntl(fd, F_SETFL, saved) < 0)
        rc = -1;   /* a descriptor left non-blocking would fail later I/O */
    if (rc != 0)
        t->broken = 1;   /* part of the message (a TLS record) may be pending */
    return rc;
}

size_t hl_db_transport_pending(HlDbTransport *t)
{
    return (t && t->tls) ? hl_tls_client_pending(t->tls) : 0;
}

int hl_db_transport_wait_readable(HlDbTransport *t, int timeout_ms,
                                  HlDbWaitStopFn stop, void *ud)
{
    int fd = hl_db_transport_fd(t);
    if (fd < 0)
        return -1;
    /* Plaintext the TLS session already holds: poll would not see it. */
    if (hl_db_transport_pending(t) > 0)
        return 1;
    uint64_t start = kl_monotonic_ms();
    for (;;) {
        int slice = HL_DB_WAIT_SLICE_MS;
        if (timeout_ms > 0) {
            uint64_t spent = kl_monotonic_ms() - start;
            if (spent >= (uint64_t)timeout_ms)
                return 0;
            if ((uint64_t)slice > (uint64_t)timeout_ms - spent)
                slice = (int)((uint64_t)timeout_ms - spent);
        }
        /* Intentional native-FD escape, as set_io_timeout (KL_SOCK_CAP_NATIVE_FD). */
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        uint64_t hl_mx = hl_meter_exclude_begin();
        int pr = poll(&pfd, 1, slice);
        hl_meter_exclude_end(hl_mx);
        if (pr > 0)
            return 1;
        if (pr < 0 && errno != EINTR)
            return -1;
        if (stop && stop(ud))
            return -2;
    }
}

int hl_db_transport_send_all(HlDbTransport *t, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = hl_db_transport_send(t, buf + sent, len - sent);
        if (n <= 0)
            return -1;
        sent += (size_t)n;
    }
    return 0;
}

int hl_db_transport_fd(const HlDbTransport *t)
{
    if (!t || !kl_handle_valid(t->fd))
        return -1;
    return (int)t->fd;
}

void hl_db_transport_set_io_timeout(HlDbTransport *t, int ms)
{
    if (!t || ms <= 0)
        return;                              /* ms <= 0 is an explicit no-op (D3) */
    t->io_timeout_ms = ms;
    int fd = hl_db_transport_fd(t);
    if (fd < 0)
        return;                              /* no descriptor held */
    /* Intentional native-FD escape (KL_SOCK_CAP_NATIVE_FD guaranteed): best-effort,
     * failures ignored, exactly as the historic Valkey setsockopt was. One pair
     * bounds both the plaintext provider send/recv and the TLS read/write. */
    struct timeval to;
    to.tv_sec  = ms / 1000;
    to.tv_usec = (ms % 1000) * 1000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to);
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof to);
}

int hl_db_transport_abort(HlDbTransport *t)
{
    if (t)
        t->broken = 1;
    return hl_db_transport_close(t);
}

int hl_db_transport_close(HlDbTransport *t)
{
    if (!t)
        return 0;

    /* One close path: TLS shutdown, then TLS free, then provider close (the one
     * documented close path). TLS teardown is idempotent (t->tls cleared), so a retry after
     * a preserved non-detachment does not repeat it.
     *
     * The close_notify was a blocking write: after a sliced send stopped or
     * timed out mid-record, the session flushed the rest of that record first,
     * to a peer that had stopped reading, and the event loop waited out
     * SO_SNDTIMEO (the whole ?read_timeout=, for ever with 0) (audit 24). A
     * broken stream gets none - the record it would finish is part of a
     * message the peer can no longer use - and a healthy one gets a single
     * non-blocking attempt: the descriptor is closed next either way. */
    if (t->tls) {
        if (kl_handle_valid(t->fd) && !t->broken) {
            /* Intentional native-FD escape, as set_io_timeout (KL_SOCK_CAP_NATIVE_FD). */
            int fd = (int)t->fd;
            int fl = fcntl(fd, F_GETFL, 0);
            if (fl >= 0 &&
                ((fl & O_NONBLOCK) || fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0))
                hl_tls_client_shutdown(fd, t->tls);
        }
        hl_tls_client_free(t->tls);
        t->tls = NULL;
    }

    /* A raced connection whose event ctx is still live (a caller closing without a
     * successful connect, or retrying after a preserved non-detachment): drive the
     * op to detachment. On non-detachment PRESERVE the whole allocation (do not
     * free) and report -1 so the owner can retry or intentionally leak. */
    if (t->connect_started && t->ev_ready) {
        if (connect_teardown(t) != 0)
            return -1;   /* preserved: caller retries hl_db_transport_close or leaks */
        hl_alloc_free(t->hl_alloc, t, sizeof *t);
        return 0;
    }

    /* Common paths: a successful connect already freed the ev ctx, or an adopted
     * fd never had one. Plain provider close of the descriptor, then free. */
    if (kl_handle_valid(t->fd)) {
        sp_close(t, t->fd);
        t->fd = KL_INVALID_SOCKET;
    }
    hl_alloc_free(t->hl_alloc, t, sizeof *t);
    return 0;
}
