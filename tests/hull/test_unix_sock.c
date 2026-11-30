/*
 * test_unix_sock.c - hull/net/unix-socket: the shared entry rules (shared/unix_path.h)
 * with their wildcard, the declared set (resolve, find, the on-disk check)
 * and one exchange over the poll backend against an AF_UNIX server thread
 * (cap/unix_sock.h).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "utest.h"
#include "hull/cap/unix_sock.h"
#include "hull/shared/unix_path.h"
#include "hull/shared/async_backend.h"
#include "hull/shared/host.h"   /* hl_host_test_force_windows */

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

extern const HlAsyncBackend hl_async_backend_poll;

/* ── Entry rules and the wildcard matcher ──────────────────────────── */

UTEST(unix_path, entry_shape_with_wildcard)
{
    char why[64];
    const unsigned W = HL_UNIX_ENTRY_WILDCARD;
    EXPECT_EQ(1, hl_unix_entry_valid("/run/hs-tp-watch/*/whole.sock", W, why, sizeof why));
    EXPECT_EQ(1, hl_unix_entry_valid("@state/*/w.sock", W, why, sizeof why));
    EXPECT_EQ(1, hl_unix_entry_valid("run/*/*/w.sock", W, why, sizeof why));
    EXPECT_EQ(1, hl_unix_entry_valid("*/w.sock", W, why, sizeof why));
    const char *bad[] = {
        "/run/svc-*/w.sock",   /* not a whole component */
        "/run/*",              /* the socket's own name */
        "/*/w.sock",           /* directly under / */
        "/run/**/w.sock", "run/a*b/w.sock", "/run/x/\"q\".sock",
        "../x.sock", "run/../x.sock", ".hull/x.sock", "@other/x.sock", "",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        EXPECT_EQ(0, hl_unix_entry_valid(bad[i], W, why, sizeof why));
    /* Without the flag a '*' is an ordinary character (http.unix_sockets). */
    EXPECT_EQ(1, hl_unix_entry_valid("/run/svc-*/w.sock", 0, why, sizeof why));
    EXPECT_EQ(1, hl_unix_entry_has_wildcard("/a/*/b"));
    EXPECT_EQ(0, hl_unix_entry_has_wildcard("/a/b*/c"));
}

UTEST(unix_path, pattern_match)
{
    const char *p = "/run/hs-tp-watch/*/whole.sock";
    EXPECT_EQ(1, hl_unix_pattern_match(p, "/run/hs-tp-watch/tp0/whole.sock"));
    EXPECT_EQ(1, hl_unix_pattern_match(p, "/run/hs-tp-watch/a-b_c.1/whole.sock"));
    EXPECT_EQ(0, hl_unix_pattern_match(p, "/run/hs-tp-watch/whole.sock"));
    EXPECT_EQ(0, hl_unix_pattern_match(p, "/run/hs-tp-watch/a/b/whole.sock"));
    EXPECT_EQ(0, hl_unix_pattern_match(p, "/run/hs-tp-watch/../whole.sock"));
    EXPECT_EQ(0, hl_unix_pattern_match(p, "/run/hs-tp-watch/.x/whole.sock"));
    EXPECT_EQ(0, hl_unix_pattern_match(p, "/run/hs-tp-watch/*/whole.sock"));
    EXPECT_EQ(0, hl_unix_pattern_match(p, "/run/hs-tp-watch//whole.sock"));
    EXPECT_EQ(0, hl_unix_pattern_match(p, "/run/hs-tp-watch/a/whole.sock/"));
    EXPECT_EQ(0, hl_unix_pattern_match(p, "/run/hs-tp-watch/a/other.sock"));
    EXPECT_EQ(0, hl_unix_pattern_match(p, "run/hs-tp-watch/a/whole.sock"));
    /* The forms do not cross. */
    EXPECT_EQ(1, hl_unix_pattern_match("@state/*/w.sock", "@state/a/w.sock"));
    EXPECT_EQ(0, hl_unix_pattern_match("@state/*/w.sock", "state/a/w.sock"));
    EXPECT_EQ(0, hl_unix_pattern_match("*/w.sock", "@state/w.sock"));
    EXPECT_EQ(1, hl_unix_pattern_match("*/w.sock", "a/w.sock"));
    EXPECT_EQ(0, hl_unix_pattern_match("*/w.sock", ".hull/w.sock"));
    EXPECT_EQ(0, hl_unix_pattern_match(p, NULL));
}

/* ── The declared set ───────────────────────────────────────────────── */

typedef struct { char root[64]; char app[96]; char state[96]; } Dirs;

static int make_dirs(Dirs *d)
{
    snprintf(d->root, sizeof d->root, "/tmp/hus.XXXXXX");
    if (!mkdtemp(d->root)) return -1;
    char real[PATH_MAX];
    if (!realpath(d->root, real) || strlen(real) >= sizeof d->root) return -1;
    snprintf(d->root, sizeof d->root, "%s", real);
    snprintf(d->app, sizeof d->app, "%s/app", d->root);
    snprintf(d->state, sizeof d->state, "%s/st", d->root);
    if (mkdir(d->app, 0700) != 0 || mkdir(d->state, 0700) != 0) return -1;
    char p[160];
    snprintf(p, sizeof p, "%s/w", d->root);
    if (mkdir(p, 0700) != 0) return -1;
    snprintf(p, sizeof p, "%s/w/a", d->root);
    return mkdir(p, 0700);
}

static void rm_tree(const char *root)
{
    const char *names[] = { "w/a/whole.sock", "w/lnk", "w/a", "w", "app", "st" };
    char p[200];
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        snprintf(p, sizeof p, "%s/%s", root, names[i]);
        if (unlink(p) != 0) rmdir(p);
    }
    rmdir(root);
}

static int bind_listen(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    unlink(path);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(fd, 8) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

UTEST(unix_sock, resolve_find_and_check)
{
    Dirs d;
    ASSERT_EQ(0, make_dirs(&d));
    char wild[128];
    snprintf(wild, sizeof wild, "%s/w/*/whole.sock", d.root);
    const char *e[] = { wild, "run/s.sock", "@state/*/w.sock" };
    HlUnixSockSet set;
    char err[256];
    ASSERT_EQ(0, hl_unix_sock_resolve(&set, e, 3, d.app, d.state, err, sizeof err));
    EXPECT_EQ(3, set.count);
    EXPECT_EQ(1, (int)set.wildcard[0]);
    EXPECT_EQ(0, (int)set.base_len[0]);
    /* An absolute wildcard entry checks from its fixed prefix on. */
    EXPECT_EQ((int)strlen(d.root) + 2, (int)set.check_len[0]);
    EXPECT_EQ((int)strlen(d.app), (int)set.base_len[1]);

    char dial[HL_UNIX_PATH_MAX], want[160], path[160];
    snprintf(path, sizeof path, "%s/w/a/whole.sock", d.root);
    EXPECT_EQ(0, hl_unix_sock_find(&set, path, dial));
    EXPECT_STREQ(path, dial);
    EXPECT_EQ(1, hl_unix_sock_find(&set, "run/s.sock", dial));
    snprintf(want, sizeof want, "%s/run/s.sock", d.app);
    EXPECT_STREQ(want, dial);
    EXPECT_EQ(2, hl_unix_sock_find(&set, "@state/x/w.sock", dial));
    snprintf(want, sizeof want, "%s/x/w.sock", d.state);
    EXPECT_STREQ(want, dial);
    EXPECT_EQ(-1, hl_unix_sock_find(&set, "run/other.sock", dial));
    EXPECT_EQ(-1, hl_unix_sock_find(&set, want, dial));   /* not an entry's form */
    snprintf(path, sizeof path, "%s/w/.a/whole.sock", d.root);
    EXPECT_EQ(-1, hl_unix_sock_find(&set, path, dial));

    /* On disk: a socket passes, a link in the wildcard's place does not. */
    snprintf(path, sizeof path, "%s/w/a/whole.sock", d.root);
    int lfd = bind_listen(path);
    ASSERT_TRUE(lfd >= 0);
    ASSERT_EQ(0, hl_unix_sock_find(&set, path, dial));
    EXPECT_EQ(1, hl_unix_sock_path_ok(&set, 0, dial));
    char lnk[160];
    snprintf(lnk, sizeof lnk, "%s/w/lnk", d.root);
    ASSERT_EQ(0, symlink("a", lnk));
    snprintf(path, sizeof path, "%s/w/lnk/whole.sock", d.root);
    ASSERT_EQ(0, hl_unix_sock_find(&set, path, dial));
    EXPECT_EQ(0, hl_unix_sock_path_ok(&set, 0, dial));
    close(lfd);

    /* Malformed entries, a missing state directory. */
    const char *bad[] = { "/run/svc-*/w.sock" };
    EXPECT_EQ(-1, hl_unix_sock_resolve(&set, bad, 1, d.app, NULL, err, sizeof err));
    EXPECT_EQ(-1, hl_unix_sock_resolve(&set, e + 2, 1, d.app, NULL, err, sizeof err));
    EXPECT_TRUE(strstr(err, "state directory") != NULL);

    /* A Windows host (a cosmo APE) refuses any declared socket at load. */
    hl_host_test_force_windows(1);
    EXPECT_EQ(-1, hl_unix_sock_resolve(&set, e + 1, 1, d.app, d.state, err, sizeof err));
    EXPECT_TRUE(strstr(err, "not supported on Windows") != NULL);
    EXPECT_EQ(0, hl_unix_sock_resolve(&set, e, 0, d.app, d.state, err, sizeof err));
    hl_host_test_force_windows(-1);
    rm_tree(d.root);
}

/* ── One exchange ───────────────────────────────────────────────────── */

typedef struct {
    int         lfd;
    const char *mode;     /* "json", "echo", "big", "mute" */
    char        got[256]; /* what "echo" read */
} Server;

static void *server_main(void *arg)
{
    Server *s = arg;
    int c = accept(s->lfd, NULL, NULL);
    if (c < 0) return NULL;
    if (strcmp(s->mode, "json") == 0) {
        const char *m = "{\"healthy\":true}";
        if (write(c, m, strlen(m)) < 0) { /* the test sees it */ }
    } else if (strcmp(s->mode, "echo") == 0) {
        size_t n = 0;
        ssize_t r;
        while ((r = read(c, s->got + n, sizeof s->got - 1 - n)) > 0) n += (size_t)r;
        s->got[n] = '\0';
        char out[300];
        int k = snprintf(out, sizeof out, "got:%s", s->got);
        if (write(c, out, (size_t)k) < 0) { /* the test sees it */ }
    } else if (strcmp(s->mode, "big") == 0) {
        static char big[8192];
        memset(big, 'x', sizeof big);
        if (write(c, big, sizeof big) < 0) { /* the test sees it */ }
    } else {   /* mute: hold until the client goes */
        char b[16];
        while (read(c, b, sizeof b) > 0) {}
    }
    close(c);
    return NULL;
}

typedef struct {
    int done;
    int status;
    char data[300];
    size_t len;
    char msg[192];
} Outcome;

static void on_done(HlUnixExchange *x, void *ud)
{
    Outcome *o = ud;
    o->done++;
    o->status = hl_unix_exchange_status(x);
    size_t n = 0;
    const uint8_t *p = hl_unix_exchange_data(x, &n);
    o->len = n;
    memcpy(o->data, p, n < sizeof o->data ? n : sizeof o->data - 1);
    snprintf(o->msg, sizeof o->msg, "%s", hl_unix_exchange_message(x));
}

static int until_done(void *u) { return ((Outcome *)u)->done > 0; }

/* Run one exchange to its end on a fresh poll loop. */
static int exchange(const char *path, const char *req, size_t max_bytes,
                    uint32_t timeout_ms, Outcome *o)
{
    const HlAsyncBackend *be = &hl_async_backend_poll;
    HlAsyncBackendCtx *loop = NULL;
    if (be->init(&loop, NULL) != 0) return -1;
    memset(o, 0, sizeof *o);
    char why[192];
    HlUnixExchange *x = hl_unix_exchange_start(be, loop, path, req,
                                               req ? strlen(req) : 0, max_bytes,
                                               timeout_ms, on_done, o, why, sizeof why);
    if (!x) { be->free(loop); return -1; }
    /* Never inside the start call. */
    if (o->done) { hl_unix_exchange_free(x); be->free(loop); return -2; }
    be->run_until(loop, until_done, o);
    hl_unix_exchange_free(x);
    be->free(loop);
    return 0;
}

static int start_server(Server *s, pthread_t *t, const char *path, const char *mode)
{
    memset(s, 0, sizeof *s);
    s->mode = mode;
    s->lfd = bind_listen(path);
    if (s->lfd < 0) return -1;
    return pthread_create(t, NULL, server_main, s);
}

UTEST(unix_exchange, outcomes)
{
    signal(SIGPIPE, SIG_IGN);   /* the server's write to a client that left */
    char root[64];
    snprintf(root, sizeof root, "/tmp/hux.XXXXXX");
    ASSERT_TRUE(mkdtemp(root) != NULL);
    char path[128];
    snprintf(path, sizeof path, "%s/s.sock", root);
    Server s;
    pthread_t t;
    Outcome o;

    /* An answer, then EOF. */
    ASSERT_EQ(0, start_server(&s, &t, path, "json"));
    ASSERT_EQ(0, exchange(path, NULL, 65536, 2000, &o));
    pthread_join(t, NULL);
    close(s.lfd);
    EXPECT_EQ(1, o.done);
    EXPECT_EQ(HL_UNIX_X_OK, o.status);
    EXPECT_STREQ("{\"healthy\":true}", o.data);

    /* The request is written and its end seen (the write side shut). */
    ASSERT_EQ(0, start_server(&s, &t, path, "echo"));
    ASSERT_EQ(0, exchange(path, "hello", 65536, 2000, &o));
    pthread_join(t, NULL);
    close(s.lfd);
    EXPECT_EQ(HL_UNIX_X_OK, o.status);
    EXPECT_STREQ("hello", s.got);
    EXPECT_STREQ("got:hello", o.data);

    /* Exactly max_bytes is fine; one byte more is too_large. */
    ASSERT_EQ(0, start_server(&s, &t, path, "big"));
    ASSERT_EQ(0, exchange(path, NULL, 8192, 2000, &o));
    pthread_join(t, NULL);
    close(s.lfd);
    EXPECT_EQ(HL_UNIX_X_OK, o.status);
    EXPECT_EQ((size_t)8192, o.len);
    ASSERT_EQ(0, start_server(&s, &t, path, "big"));
    ASSERT_EQ(0, exchange(path, NULL, 8191, 2000, &o));
    pthread_join(t, NULL);
    close(s.lfd);
    EXPECT_EQ(HL_UNIX_X_TOO_LARGE, o.status);
    EXPECT_STREQ("too_large", hl_unix_x_code(o.status));

    /* A server that never answers: the deadline. */
    ASSERT_EQ(0, start_server(&s, &t, path, "mute"));
    ASSERT_EQ(0, exchange(path, NULL, 65536, 150, &o));
    pthread_join(t, NULL);   /* the client's close ended it */
    close(s.lfd);
    EXPECT_EQ(HL_UNIX_X_TIMEOUT, o.status);

    /* Nothing listening: connect_failed, reported from the loop. */
    unlink(path);
    ASSERT_EQ(0, exchange(path, NULL, 65536, 2000, &o));
    EXPECT_EQ(1, o.done);
    EXPECT_EQ(HL_UNIX_X_CONNECT, o.status);
    EXPECT_STREQ("connect_failed", hl_unix_x_code(o.status));

    /* A bound socket no one listens on any more: refused. */
    int dead = bind_listen(path);
    ASSERT_TRUE(dead >= 0);
    close(dead);
    ASSERT_EQ(0, exchange(path, NULL, 65536, 2000, &o));
    EXPECT_EQ(HL_UNIX_X_CONNECT, o.status);
    unlink(path);
    rmdir(root);
}

/* Freed before its end (a cancelled run): the socket closes, done never
 * runs, the loop holds no watcher or timer for it. */
UTEST(unix_exchange, free_before_done)
{
    char root[64];
    snprintf(root, sizeof root, "/tmp/hux.XXXXXX");
    ASSERT_TRUE(mkdtemp(root) != NULL);
    char path[128];
    snprintf(path, sizeof path, "%s/s.sock", root);
    Server s;
    pthread_t t;
    ASSERT_EQ(0, start_server(&s, &t, path, "mute"));

    const HlAsyncBackend *be = &hl_async_backend_poll;
    HlAsyncBackendCtx *loop = NULL;
    ASSERT_EQ(0, be->init(&loop, NULL));
    Outcome o;
    memset(&o, 0, sizeof o);
    char why[192];
    HlUnixExchange *x = hl_unix_exchange_start(be, loop, path, NULL, 0, 1024, 5000,
                                               on_done, &o, why, sizeof why);
    ASSERT_TRUE(x != NULL);
    for (int i = 0; i < 5; i++) be->tick(loop, 10);
    hl_unix_exchange_free(x);
    for (int i = 0; i < 5; i++) be->tick(loop, 10);
    EXPECT_EQ(0, o.done);
    pthread_join(t, NULL);   /* the server saw the close */
    be->free(loop);
    close(s.lfd);
    unlink(path);
    rmdir(root);
}

UTEST(unix_exchange, bad_arguments)
{
    const HlAsyncBackend *be = &hl_async_backend_poll;
    HlAsyncBackendCtx *loop = NULL;
    ASSERT_EQ(0, be->init(&loop, NULL));
    char why[192];
    Outcome o;
    EXPECT_TRUE(hl_unix_exchange_start(be, loop, "/tmp/x.sock", NULL, 0, 0, 100,
                                       on_done, &o, why, sizeof why) == NULL);
    EXPECT_TRUE(hl_unix_exchange_start(be, loop, "/tmp/x.sock", NULL, 0,
                                       HL_UNIX_MAX_BYTES_CEIL + 1, 100,
                                       on_done, &o, why, sizeof why) == NULL);
    EXPECT_TRUE(hl_unix_exchange_start(be, loop, "/tmp/x.sock", "x",
                                       HL_UNIX_REQUEST_MAX + 1, 1024, 100,
                                       on_done, &o, why, sizeof why) == NULL);
    EXPECT_TRUE(hl_unix_exchange_start(be, loop, "/tmp/x.sock", NULL, 0, 1024, 0,
                                       on_done, &o, why, sizeof why) == NULL);
    be->free(loop);
}

UTEST_MAIN()
