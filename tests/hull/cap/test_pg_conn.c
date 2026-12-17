/*
 * test_pg_conn.c: PostgreSQL DSN parsing + startup handshake tests
 *
 * The handshake tests drive the real receive/frame/dispatch loop over a
 * socketpair: canned server bytes are queued on one end and hl_pg_conn_start
 * runs on the other, so the trust / cleartext / error paths are exercised
 * against a genuine (if local) socket without a PostgreSQL server.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "utest.h"
#include "../../../src/hull/utils/base64.h"
#include "hull/cap/pg_conn.h"
#include "hull/cap/db_transport.h"
#include "hull/cap/pgwire.h"
#include "hull/cap/db_budget.h"
#include "hull/cap/db_session_sql.h"
/* The backend itself, for the session refusal / reset legs (cap_db_postgres.o
 * is filtered out of this link). */
#include "../../../src/hull/cap/db_postgres.c"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>

/* ── DSN parsing ──────────────────────────────────────────────────── */

UTEST(pg_dsn, full_url)
{
    HlPgDsn d;
    char e[128];
    ASSERT_EQ(0, hl_pg_dsn_parse(
        "postgres://alice:s3cret@db.example.com:6543/shop?sslmode=require",
        &d, e, sizeof e));
    ASSERT_STREQ(d.user, "alice");
    ASSERT_STREQ(d.password, "s3cret");
    ASSERT_STREQ(d.host, "db.example.com");
    ASSERT_STREQ(d.port, "6543");
    ASSERT_STREQ(d.dbname, "shop");
    ASSERT_STREQ(d.sslmode, "require");
}

UTEST(pg_dsn, minimal_defaults_port)
{
    HlPgDsn d;
    ASSERT_EQ(0, hl_pg_dsn_parse("postgresql://bob@localhost/mydb", &d, NULL, 0));
    ASSERT_STREQ(d.user, "bob");
    ASSERT_STREQ(d.host, "localhost");
    ASSERT_STREQ(d.port, "5432");
    ASSERT_STREQ(d.dbname, "mydb");
    ASSERT_STREQ(d.password, "");
}

/* Audit 20: the selector lowercases the scheme it routes by, so
 * "PostgreSQL://" chose this backend; the parser then refused it. */
UTEST(pg_dsn, scheme_without_case)
{
    HlPgDsn d;
    ASSERT_EQ(0, hl_pg_dsn_parse("PostgreSQL://bob@localhost/mydb", &d, NULL, 0));
    ASSERT_STREQ(d.user, "bob");
    ASSERT_STREQ(d.dbname, "mydb");
    ASSERT_EQ(0, hl_pg_dsn_parse("POSTGRES://bob@localhost/mydb", &d, NULL, 0));
    ASSERT_NE(0, hl_pg_dsn_parse("postgre://bob@localhost/mydb", &d, NULL, 0));
}

UTEST(pg_dsn, percent_decoded_password)
{
    HlPgDsn d;
    ASSERT_EQ(0, hl_pg_dsn_parse("postgres://u:p%40ss%3Aword@h/db", &d, NULL, 0));
    ASSERT_STREQ(d.password, "p@ss:word");
}

UTEST(pg_dsn, rejects_bad_scheme)
{
    HlPgDsn d;
    char e[128];
    ASSERT_EQ(-1, hl_pg_dsn_parse("mysql://u@h/db", &d, e, sizeof e));
}

UTEST(pg_dsn, rejects_missing_user)
{
    HlPgDsn d;
    ASSERT_EQ(-1, hl_pg_dsn_parse("postgres://localhost/db", &d, NULL, 0));
}

UTEST(pg_dsn, rejects_nonnumeric_port)
{
    HlPgDsn d;
    ASSERT_EQ(-1, hl_pg_dsn_parse("postgres://u@h:abc/db", &d, NULL, 0));
}

UTEST(pg_dsn, scrub_clears_password)
{
    HlPgDsn d;
    ASSERT_EQ(0, hl_pg_dsn_parse("postgres://u:pw@h/db", &d, NULL, 0));
    ASSERT_STREQ(d.password, "pw");
    hl_pg_dsn_scrub(&d);
    ASSERT_EQ(d.password[0], 0);
}

/* ── Handshake over a socketpair ──────────────────────────────────── */

static int bytes_contain(const uint8_t *hay, size_t hlen,
                         const char *needle)
{
    size_t nlen = strlen(needle);
    if (nlen == 0 || hlen < nlen) return 0;
    for (size_t i = 0; i + nlen <= hlen; i++)
        if (memcmp(hay + i, needle, nlen) == 0) return 1;
    return 0;
}

UTEST(pg_conn, handshake_trust_auth)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    static const uint8_t resp[] = {
        'R', 0,0,0,8,  0,0,0,0,                      /* AuthenticationOk */
        'S', 0,0,0,8,  'x',0,'y',0,                  /* ParameterStatus  */
        'K', 0,0,0,12, 0,0,0x12,0x34, 0,0,0xab,0xcd, /* BackendKeyData   */
        'Z', 0,0,0,5,  'I',                          /* ReadyForQuery    */
    };
    ASSERT_TRUE(write(sv[0], resp, sizeof resp) == (ssize_t)sizeof resp);

    HlPgDsn dsn;
    memset(&dsn, 0, sizeof dsn);
    snprintf(dsn.user, sizeof dsn.user, "%s", "app");

    HlPgConn conn;
    ASSERT_EQ(0, hl_pg_conn_start(&conn, sv[1], &dsn));
    ASSERT_EQ(conn.tx_status, (int)'I');
    ASSERT_EQ(conn.backend_pid, 0x1234);
    ASSERT_EQ(conn.backend_key, 0xabcd);

    hl_pg_conn_close(&conn);   /* closes sv[1] */
    close(sv[0]);
}

/* A password in the DSN means the server must ask for it: an OK with no
 * exchange ("trust") is what a man in the middle answers. */
UTEST(pg_conn, handshake_trust_with_a_password_refused)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    static const uint8_t resp[] = {
        'R', 0,0,0,8,  0,0,0,0,                      /* AuthenticationOk */
        'Z', 0,0,0,5,  'I',                          /* ReadyForQuery    */
    };
    ASSERT_TRUE(write(sv[0], resp, sizeof resp) == (ssize_t)sizeof resp);

    HlPgDsn dsn;
    memset(&dsn, 0, sizeof dsn);
    snprintf(dsn.user, sizeof dsn.user, "%s", "app");
    snprintf(dsn.password, sizeof dsn.password, "%s", "secret");

    HlPgConn conn;
    EXPECT_NE(0, hl_pg_conn_start(&conn, sv[1], &dsn));
    EXPECT_TRUE(strstr(conn.errmsg, "without asking for the password") != NULL);
    close(sv[0]);
}

UTEST(pg_conn, handshake_cleartext_auth)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    static const uint8_t resp[] = {
        'R', 0,0,0,8, 0,0,0,3,   /* AuthenticationCleartextPassword */
        'R', 0,0,0,8, 0,0,0,0,   /* AuthenticationOk                */
        'Z', 0,0,0,5, 'I',       /* ReadyForQuery                   */
    };
    ASSERT_TRUE(write(sv[0], resp, sizeof resp) == (ssize_t)sizeof resp);

    HlPgDsn dsn;
    memset(&dsn, 0, sizeof dsn);
    snprintf(dsn.user, sizeof dsn.user, "%s", "app");
    snprintf(dsn.password, sizeof dsn.password, "%s", "secret");
    /* Cleartext without TLS only when the DSN chose plaintext. */
    snprintf(dsn.sslmode, sizeof dsn.sslmode, "%s", "disable");

    HlPgConn conn;
    ASSERT_EQ(0, hl_pg_conn_start(&conn, sv[1], &dsn));

    /* The client must have sent a PasswordMessage carrying the password. */
    uint8_t got[512];
    ssize_t n = read(sv[0], got, sizeof got);
    ASSERT_TRUE(n > 0);
    ASSERT_TRUE(bytes_contain(got, (size_t)n, "secret"));

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* Under the default sslmode (prefer), a server that asks for the password in
 * cleartext over a connection without TLS - what stripping the TLS offer
 * produces - is refused, and the password is never sent. */
UTEST(pg_conn, handshake_cleartext_without_tls_refused)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    static const uint8_t resp[] = {
        'R', 0,0,0,8, 0,0,0,3,   /* AuthenticationCleartextPassword */
        'R', 0,0,0,8, 0,0,0,0,   /* AuthenticationOk                */
        'Z', 0,0,0,5, 'I',       /* ReadyForQuery                   */
    };
    ASSERT_TRUE(write(sv[0], resp, sizeof resp) == (ssize_t)sizeof resp);

    HlPgDsn dsn;
    memset(&dsn, 0, sizeof dsn);
    snprintf(dsn.user, sizeof dsn.user, "%s", "app");
    snprintf(dsn.password, sizeof dsn.password, "%s", "secret");

    HlPgConn conn;
    ASSERT_EQ(-1, hl_pg_conn_start(&conn, sv[1], &dsn));
    ASSERT_TRUE(strstr(conn.errmsg, "cleartext") != NULL);

    uint8_t got[512];
    ssize_t n = read(sv[0], got, sizeof got);   /* the startup message only */
    ASSERT_TRUE(n > 0);
    ASSERT_FALSE(bytes_contain(got, (size_t)n, "secret"));
    close(sv[0]);
}

/* Cleartext password auth needs a VERIFIED TLS session or an explicit
 * sslmode=disable: prefer and require verify nothing, so an on-path attacker
 * completes TLS with a self-signed certificate and asks for the password
 * (audit 5 M4). Pure predicate - runs everywhere. */
UTEST(pg_conn, cleartext_allowed_only_verified_or_disable)
{
    EXPECT_EQ(0, hl_pg_cleartext_allowed(0, HL_PG_SSLMODE_PREFER));
    EXPECT_EQ(0, hl_pg_cleartext_allowed(0, HL_PG_SSLMODE_REQUIRE));
    EXPECT_EQ(0, hl_pg_cleartext_allowed(0, HL_PG_SSLMODE_VERIFY));
    EXPECT_NE(0, hl_pg_cleartext_allowed(1, HL_PG_SSLMODE_VERIFY));
    EXPECT_NE(0, hl_pg_cleartext_allowed(0, HL_PG_SSLMODE_DISABLE));
    EXPECT_EQ(0, hl_pg_cleartext_allowed(0, hl_pg_sslmode_parse("")));
}

/* A server that starts SCRAM and then sends AuthenticationOk without the
 * SASLFinal never proved it knows the password: refused. */
UTEST(pg_conn, handshake_scram_without_final_refused)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    static const uint8_t resp[] = {
        'R', 0,0,0,23, 0,0,0,10,                 /* AuthenticationSASL */
        'S','C','R','A','M','-','S','H','A','-','2','5','6',0, 0,
        'R', 0,0,0,8, 0,0,0,0,                   /* AuthenticationOk   */
        'Z', 0,0,0,5, 'I',                       /* ReadyForQuery      */
    };
    ASSERT_TRUE(write(sv[0], resp, sizeof resp) == (ssize_t)sizeof resp);

    HlPgDsn dsn;
    memset(&dsn, 0, sizeof dsn);
    snprintf(dsn.user, sizeof dsn.user, "%s", "app");
    snprintf(dsn.password, sizeof dsn.password, "%s", "secret");

    HlPgConn conn;
    ASSERT_EQ(-1, hl_pg_conn_start(&conn, sv[1], &dsn));
    ASSERT_TRUE(strstr(conn.errmsg, "SCRAM") != NULL);
    close(sv[0]);
}

UTEST(pg_conn, handshake_server_error)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    /* ErrorResponse with a single M (message) field "boom". */
    static const uint8_t resp[] = {
        'E', 0,0,0,11, 'M','b','o','o','m',0, 0,
    };
    ASSERT_TRUE(write(sv[0], resp, sizeof resp) == (ssize_t)sizeof resp);

    HlPgDsn dsn;
    memset(&dsn, 0, sizeof dsn);
    snprintf(dsn.user, sizeof dsn.user, "%s", "app");

    HlPgConn conn;
    ASSERT_EQ(-1, hl_pg_conn_start(&conn, sv[1], &dsn));
    ASSERT_TRUE(strstr(conn.errmsg, "boom") != NULL);

    close(sv[0]);   /* sv[1] already closed by the failed handshake */
}

/* ── Placeholder rewriting ────────────────────────────────────────── */

UTEST(pg_rewrite, placeholders_and_literals)
{
    char out[512];
    int n;

    ASSERT_EQ(0, hl_pg_rewrite_sql("a = ? AND b = ?", out, sizeof out, &n));
    ASSERT_STREQ(out, "a = $1 AND b = $2");
    ASSERT_EQ(n, 2);

    ASSERT_EQ(0, hl_pg_rewrite_sql("SELECT '?' , ?", out, sizeof out, &n));
    ASSERT_STREQ(out, "SELECT '?' , $1");
    ASSERT_EQ(n, 1);

    ASSERT_EQ(0, hl_pg_rewrite_sql("SELECT \"c?\" , ?", out, sizeof out, &n));
    ASSERT_STREQ(out, "SELECT \"c?\" , $1");
    ASSERT_EQ(n, 1);

    ASSERT_EQ(0, hl_pg_rewrite_sql("SELECT 'a''?b', ?", out, sizeof out, &n));
    ASSERT_STREQ(out, "SELECT 'a''?b', $1");
    ASSERT_EQ(n, 1);

    ASSERT_EQ(0, hl_pg_rewrite_sql("x -- ? c\n, ?", out, sizeof out, &n));
    ASSERT_STREQ(out, "x -- ? c\n, $1");
    ASSERT_EQ(n, 1);

    ASSERT_EQ(0, hl_pg_rewrite_sql("x /* ? */ , ?", out, sizeof out, &n));
    ASSERT_STREQ(out, "x /* ? */ , $1");
    ASSERT_EQ(n, 1);

    ASSERT_EQ(0, hl_pg_rewrite_sql("x $$ ? $$ , ?", out, sizeof out, &n));
    ASSERT_STREQ(out, "x $$ ? $$ , $1");
    ASSERT_EQ(n, 1);

    ASSERT_EQ(0, hl_pg_rewrite_sql("x $tag$ ? $tag$, ?", out, sizeof out, &n));
    ASSERT_STREQ(out, "x $tag$ ? $tag$, $1");
    ASSERT_EQ(n, 1);

    ASSERT_EQ(0, hl_pg_rewrite_sql("SELECT 1", out, sizeof out, &n));
    ASSERT_STREQ(out, "SELECT 1");
    ASSERT_EQ(n, 0);
}

UTEST(pg_rewrite, overflow_fails_closed)
{
    char small[4];
    int n;
    ASSERT_EQ(-1, hl_pg_rewrite_sql("SELECT ?", small, sizeof small, &n));
}

/* ── Query exchange over a socketpair ─────────────────────────────── */

struct qcollect {
    int  nrows;
    char v[8][2][64];
    int  isnull[8][2];
    int  nfields;
    char field0[32];
    char field1[32];
};

static void q_desc(void *ctx, const HlPgField *f, int nf)
{
    struct qcollect *co = ctx;
    co->nfields = nf;
    if (nf > 0) snprintf(co->field0, sizeof co->field0, "%s", f[0].name);
    if (nf > 1) snprintf(co->field1, sizeof co->field1, "%s", f[1].name);
}

static int q_row(void *ctx, const char *const *vals, const int32_t *lens, int nc)
{
    struct qcollect *co = ctx;
    if (co->nrows >= 8) return 1;
    int r = co->nrows++;
    for (int i = 0; i < nc && i < 2; i++) {
        if (!vals[i]) {
            co->isnull[r][i] = 1;
        } else {
            int l = lens[i] < 63 ? lens[i] : 63;
            memcpy(co->v[r][i], vals[i], (size_t)l);
            co->v[r][i][l] = '\0';
        }
    }
    return 0;
}

UTEST(pg_query, select_rows_and_affected)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, '1'); hl_pg_msg_end(&s, m);   /* ParseComplete */
    m = hl_pg_msg_begin(&s, '2'); hl_pg_msg_end(&s, m);   /* BindComplete  */
    m = hl_pg_msg_begin(&s, 'T');                          /* RowDescription */
    hl_pg_put_i16(&s, 2);
    hl_pg_put_cstr(&s, "id");
    hl_pg_put_i32(&s, 0); hl_pg_put_i16(&s, 0); hl_pg_put_i32(&s, 23);
    hl_pg_put_i16(&s, 4); hl_pg_put_i32(&s, -1); hl_pg_put_i16(&s, 0);
    hl_pg_put_cstr(&s, "name");
    hl_pg_put_i32(&s, 0); hl_pg_put_i16(&s, 0); hl_pg_put_i32(&s, 25);
    hl_pg_put_i16(&s, -1); hl_pg_put_i32(&s, -1); hl_pg_put_i16(&s, 0);
    hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'D');                          /* DataRow 1 */
    hl_pg_put_i16(&s, 2);
    hl_pg_put_i32(&s, 1); hl_pg_put_bytes(&s, "1", 1);
    hl_pg_put_i32(&s, 5); hl_pg_put_bytes(&s, "alice", 5);
    hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'D');                          /* DataRow 2, NULL name */
    hl_pg_put_i16(&s, 2);
    hl_pg_put_i32(&s, 1); hl_pg_put_bytes(&s, "2", 1);
    hl_pg_put_i32(&s, -1);
    hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "SELECT 2"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    memset(&conn, 0, sizeof conn);
    conn.transport = hl_db_transport_adopt("pg", NULL, sv[1], NULL, conn.errmsg, sizeof conn.errmsg);
    ASSERT_TRUE(conn.transport != NULL);

    struct qcollect co;
    memset(&co, 0, sizeof co);
    HlPgParam p = { .text = "7", .len = 1 };
    int64_t affected = -1;
    ASSERT_EQ(0, hl_pg_query(&conn, "SELECT id, name FROM t WHERE id > ?",
                             &p, 1, q_desc, q_row, &co, &affected));

    ASSERT_EQ(co.nfields, 2);
    ASSERT_STREQ(co.field0, "id");
    ASSERT_STREQ(co.field1, "name");
    ASSERT_EQ(co.nrows, 2);
    ASSERT_STREQ(co.v[0][0], "1");
    ASSERT_STREQ(co.v[0][1], "alice");
    ASSERT_STREQ(co.v[1][0], "2");
    ASSERT_EQ(co.isnull[1][1], 1);
    ASSERT_EQ(affected, (int64_t)2);

    /* The client sent the rewritten SQL (with $1) and the bound value. */
    uint8_t got[512];
    ssize_t n = read(sv[0], got, sizeof got);
    ASSERT_TRUE(n > 0);
    ASSERT_TRUE(bytes_contain(got, (size_t)n, "id > $1"));

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* A budget the row callback trips: the run went over its limit while the
 * reply was being read. */
static int pg_tripped;
static int pg_trip_fn(void *ud, int64_t units)
{
    (void)ud; (void)units;
    return pg_tripped;
}
static int pg_trip_row(void *ctx, const char *const *vals, const int32_t *lens,
                       int nc)
{
    (void)vals; (void)lens; (void)nc;
    (*(int *)ctx)++;
    pg_tripped = 1;
    return 0;
}

/* Once the run's budget or deadline trips, the rest of the reply is not
 * read to its end (audit 15): the connection is closed and marked broken,
 * and the query fails, so the backend reconnects on the next call. */
UTEST(pg_query, a_tripped_run_abandons_the_reply)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, '1'); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, '2'); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'T');
    hl_pg_put_i16(&s, 1);
    hl_pg_put_cstr(&s, "x");
    hl_pg_put_i32(&s, 0); hl_pg_put_i16(&s, 0); hl_pg_put_i32(&s, 25);
    hl_pg_put_i16(&s, -1); hl_pg_put_i32(&s, -1); hl_pg_put_i16(&s, 0);
    hl_pg_msg_end(&s, m);
    for (int i = 0; i < 3; i++) {
        m = hl_pg_msg_begin(&s, 'D');
        hl_pg_put_i16(&s, 1);
        hl_pg_put_i32(&s, 1); hl_pg_put_bytes(&s, "a", 1);
        hl_pg_msg_end(&s, m);
    }
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "SELECT 3"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    memset(&conn, 0, sizeof conn);
    conn.transport = hl_db_transport_adopt("pg", NULL, sv[1], NULL, conn.errmsg, sizeof conn.errmsg);
    ASSERT_TRUE(conn.transport != NULL);

    pg_tripped = 0;
    HlDbBudgetBinding prev = hl_db_budget_swap(pg_trip_fn, NULL);
    int rows = 0;
    int rc = hl_pg_query(&conn, "SELECT x FROM t", NULL, 0, NULL, pg_trip_row,
                         &rows, NULL);
    hl_db_budget_restore(prev);
    EXPECT_EQ(-1, rc);
    EXPECT_EQ(1, rows);                  /* no row read past the trip */
    EXPECT_EQ(1, conn.broken);
    EXPECT_TRUE(conn.transport == NULL); /* closed, not drained */
    EXPECT_TRUE(strstr(conn.errmsg, "interrupted") != NULL);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* A reply stream of frames that are not DataRows - NoticeResponses from a
 * `LOOP RAISE NOTICE`, say - is charged frame by frame (audit 17): only
 * DataRows were checked, and with a 0-unit charge that a db.async op's
 * budget never tripped on. Here an op budget (HlDbOpBudget) of 10 units
 * stops a stream of 40 notices, in both reply loops. */
static void put_notices(HlPgWriter *s, int n)
{
    for (int i = 0; i < n; i++) {
        size_t m = hl_pg_msg_begin(s, 'N');
        hl_pg_put_u8(s, 'M'); hl_pg_put_cstr(s, "x");
        hl_pg_put_u8(s, 0);
        hl_pg_msg_end(s, m);
    }
}

static HlPgConn *pg_adopt(HlPgConn *conn, int fd)
{
    memset(conn, 0, sizeof *conn);
    conn->transport = hl_db_transport_adopt("pg", NULL, fd, NULL, conn->errmsg,
                                            sizeof conn->errmsg);
    return conn->transport ? conn : NULL;
}

UTEST(pg_query, a_notice_stream_is_charged)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, '1'); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, '2'); hl_pg_msg_end(&s, m);
    put_notices(&s, 40);
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "DO"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    HlDbOpBudget budget = { .limit = 10, .used = 0, .tripped = 0 };
    HlDbBudgetBinding prev = hl_db_budget_swap(hl_db_op_budget_charge, &budget);
    int rc = hl_pg_query(&conn, "DO $$ BEGIN LOOP RAISE NOTICE 'x'; END LOOP; END $$",
                         NULL, 0, NULL, NULL, NULL, NULL);
    hl_db_budget_restore(prev);
    EXPECT_EQ(-1, rc);
    EXPECT_EQ(1, budget.tripped);
    EXPECT_EQ(1, conn.broken);
    EXPECT_TRUE(conn.transport == NULL); /* closed, not drained */
    EXPECT_TRUE(strstr(conn.errmsg, "interrupted") != NULL);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

UTEST(pg_exec_simple, a_notice_stream_is_charged)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    put_notices(&s, 40);
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "DO"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    HlDbOpBudget budget = { .limit = 10, .used = 0, .tripped = 0 };
    HlDbBudgetBinding prev = hl_db_budget_swap(hl_db_op_budget_charge, &budget);
    int rc = hl_pg_exec_simple(&conn, "DO $$ BEGIN LOOP RAISE NOTICE 'x'; END LOOP; END $$");
    hl_db_budget_restore(prev);
    EXPECT_EQ(-1, rc);
    EXPECT_EQ(1, budget.tripped);
    EXPECT_EQ(1, conn.broken);
    EXPECT_TRUE(conn.transport == NULL);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* The same op budget is not tripped by a short reply: 1 unit a frame plus
 * its body, so the event-loop and db.async paths keep working. */
UTEST(pg_exec_simple, a_short_reply_fits_the_budget)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    put_notices(&s, 2);
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "DO"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    HlDbOpBudget budget = { .limit = 10, .used = 0, .tripped = 0 };
    HlDbBudgetBinding prev = hl_db_budget_swap(hl_db_op_budget_charge, &budget);
    int rc = hl_pg_exec_simple(&conn, "DO $$ BEGIN RAISE NOTICE 'x'; END $$");
    hl_db_budget_restore(prev);
    EXPECT_EQ(0, rc);
    EXPECT_EQ(0, budget.tripped);
    EXPECT_EQ(0, conn.broken);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* A budget that trips on its @p pg_trip_at'th charge (0-unit asks included). */
static int pg_charges, pg_trip_at;
static int pg_count_trip_fn(void *ud, int64_t units)
{
    (void)ud; (void)units;
    return ++pg_charges >= pg_trip_at;
}

static int64_t pg_test_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* A server that says nothing (pg_sleep, a lock wait) no longer holds the
 * call in recv for the whole read timeout - here none at all - with no
 * budget or run deadline checked (audit 18): the wait is polled in slices
 * that ask the budget, and a trip closes the connection. */
UTEST(pg_query, a_silent_server_is_stopped_by_a_tripped_budget)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    conn.read_timeout_ms = 0;            /* no read timeout: wait for ever */

    pg_charges = 0;
    pg_trip_at = 3;                      /* the third slice's ask trips */
    HlDbBudgetBinding prev = hl_db_budget_swap(pg_count_trip_fn, NULL);
    int64_t t0 = pg_test_ms();
    int rc = hl_pg_query(&conn, "SELECT pg_sleep(3600)", NULL, 0,
                         NULL, NULL, NULL, NULL);
    int64_t spent = pg_test_ms() - t0;
    hl_db_budget_restore(prev);
    EXPECT_EQ(-1, rc);
    EXPECT_EQ(3, pg_charges);
    EXPECT_TRUE(spent < 5000);
    EXPECT_EQ(1, conn.broken);
    EXPECT_TRUE(conn.transport == NULL);
    EXPECT_TRUE(strstr(conn.errmsg, "interrupted") != NULL);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}


/* Audit 21: a peer that sends a frame a byte at a time, each sooner than one
 * wait slice, kept the read going: the run was asked only after a QUIET slice,
 * and every wait restarted ?read_timeout=. A thread drips the frame. */
typedef struct {
    int            fd;
    const uint8_t *head;
    size_t         head_len;
    _Atomic int    stop;
} PgDrip;

static void *pg_drip_main(void *p)
{
    PgDrip *d = p;
    if (write(d->fd, d->head, d->head_len) != (ssize_t)d->head_len)
        return NULL;
    for (int i = 0; i < 250 && !atomic_load(&d->stop); i++) {
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
        uint8_t b = 'x';
        if (write(d->fd, &b, 1) != 1)
            break;
    }
    return NULL;
}

/* A DataRow announcing 1 MB, then its body a byte every 20 ms (5 s). */
static const uint8_t pg_drip_head[] = { 'D', 0x00, 0x10, 0x00, 0x00 };

UTEST(pg_query, a_dripping_server_is_stopped_by_a_tripped_budget)
{
    signal(SIGPIPE, SIG_IGN);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    conn.read_timeout_ms = 0;
    PgDrip d = { .fd = sv[0], .head = pg_drip_head, .head_len = sizeof pg_drip_head };
    pthread_t th;
    ASSERT_EQ(0, pthread_create(&th, NULL, pg_drip_main, &d));

    pg_charges = 0;
    pg_trip_at = 3;                      /* the third chunk's ask trips */
    HlDbBudgetBinding prev = hl_db_budget_swap(pg_count_trip_fn, NULL);
    int64_t t0 = pg_test_ms();
    int rc = hl_pg_query(&conn, "SELECT big", NULL, 0, NULL, NULL, NULL, NULL);
    int64_t spent = pg_test_ms() - t0;
    hl_db_budget_restore(prev);
    atomic_store(&d.stop, 1);
    pthread_join(th, NULL);
    EXPECT_EQ(-1, rc);
    EXPECT_TRUE(spent < 2000);           /* not the 5 s of the drip */
    EXPECT_EQ(1, conn.broken);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

UTEST(pg_query, the_read_timeout_bounds_a_dripping_server)
{
    signal(SIGPIPE, SIG_IGN);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    conn.read_timeout_ms = 300;          /* for the whole frame */
    PgDrip d = { .fd = sv[0], .head = pg_drip_head, .head_len = sizeof pg_drip_head };
    pthread_t th;
    ASSERT_EQ(0, pthread_create(&th, NULL, pg_drip_main, &d));

    int64_t t0 = pg_test_ms();
    int rc = hl_pg_query(&conn, "SELECT big", NULL, 0, NULL, NULL, NULL, NULL);
    int64_t spent = pg_test_ms() - t0;
    atomic_store(&d.stop, 1);
    pthread_join(th, NULL);
    EXPECT_EQ(-1, rc);
    EXPECT_TRUE(spent >= 250 && spent < 2000);
    EXPECT_EQ(1, conn.broken);
    EXPECT_TRUE(strstr(conn.errmsg, "timed out") != NULL);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* ?read_timeout= still bounds the whole wait, sliced or not. */
UTEST(pg_query, the_read_timeout_still_bounds_a_silent_server)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    conn.read_timeout_ms = 250;

    int64_t t0 = pg_test_ms();
    int rc = hl_pg_query(&conn, "SELECT pg_sleep(3600)", NULL, 0,
                         NULL, NULL, NULL, NULL);
    int64_t spent = pg_test_ms() - t0;
    EXPECT_EQ(-1, rc);
    EXPECT_TRUE(spent >= 200 && spent < 5000);
    EXPECT_EQ(1, conn.broken);
    EXPECT_TRUE(strstr(conn.errmsg, "timed out") != NULL);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* Audit 23: the request went out with a blocking send under SO_SNDTIMEO
 * alone (none with ?read_timeout=0), so a server that stopped reading a large
 * statement held the call with no budget or run deadline asked. The write is
 * sliced now: a tripped budget stops it and closes the connection. */
static char *pg_big_sql(size_t n)
{
    char *sql = malloc(n + 1);
    if (!sql) return NULL;
    memcpy(sql, "SELECT 1", 8);
    memset(sql + 8, ' ', n - 8);
    sql[n] = '\0';
    return sql;
}

UTEST(pg_query, a_server_that_never_reads_is_stopped_by_a_tripped_budget)
{
    signal(SIGPIPE, SIG_IGN);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    conn.read_timeout_ms = 0;            /* no timeout: only the budget stops it */
    char *sql = pg_big_sql((size_t)8 << 20);   /* far past the socket buffer */
    ASSERT_TRUE(sql != NULL);

    pg_charges = 0;
    pg_trip_at = 3;
    HlDbBudgetBinding prev = hl_db_budget_swap(pg_count_trip_fn, NULL);
    int64_t t0 = pg_test_ms();
    int rc = hl_pg_exec_simple(&conn, sql);
    int64_t spent = pg_test_ms() - t0;
    hl_db_budget_restore(prev);
    free(sql);
    EXPECT_EQ(-1, rc);
    EXPECT_EQ(3, pg_charges);
    EXPECT_TRUE(spent < 5000);
    EXPECT_EQ(1, conn.broken);
    EXPECT_TRUE(conn.transport == NULL);
    EXPECT_TRUE(strstr(conn.errmsg, "interrupted") != NULL);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* ?read_timeout= bounds the whole write too. */
UTEST(pg_query, the_read_timeout_bounds_a_server_that_never_reads)
{
    signal(SIGPIPE, SIG_IGN);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    conn.read_timeout_ms = 250;
    char *sql = pg_big_sql((size_t)8 << 20);
    ASSERT_TRUE(sql != NULL);

    int64_t t0 = pg_test_ms();
    int rc = hl_pg_exec_simple(&conn, sql);
    int64_t spent = pg_test_ms() - t0;
    free(sql);
    EXPECT_EQ(-1, rc);
    EXPECT_TRUE(spent >= 200 && spent < 5000);
    EXPECT_EQ(1, conn.broken);
    EXPECT_TRUE(strstr(conn.errmsg, "timed out") != NULL);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* A run whose budget trips exactly on COMMIT's CommandComplete: the server
 * has committed, so the reply is read on to its ReadyForQuery and the call
 * reports what the server did (audit 18). The connection used to be dropped
 * there with tx_status still 'T', so the commit was reported failed and the
 * next call was told the server had rolled the transaction back. */
UTEST(pg_query, a_trip_on_commit_complete_reports_the_commit)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, '1'); hl_pg_msg_end(&s, m);   /* ParseComplete */
    m = hl_pg_msg_begin(&s, '2'); hl_pg_msg_end(&s, m);   /* BindComplete  */
    m = hl_pg_msg_begin(&s, 'n'); hl_pg_msg_end(&s, m);   /* NoData        */
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "COMMIT"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    conn.tx_status = 'T';

    /* ParseComplete, BindComplete and NoData cost 1 unit each, the
     * CommandComplete 2: a limit of 4 is passed exactly there. */
    HlDbOpBudget budget = { .limit = 4, .used = 0, .tripped = 0 };
    HlDbBudgetBinding prev = hl_db_budget_swap(hl_db_op_budget_charge, &budget);
    int rc = hl_pg_query(&conn, "COMMIT", NULL, 0, NULL, NULL, NULL, NULL);
    /* The trip is still there for the run to raise once the call returns. */
    int still = hl_db_budget_charge(0);
    hl_db_budget_restore(prev);
    EXPECT_EQ(0, rc);
    EXPECT_EQ(1, budget.tripped);
    EXPECT_NE(0, still);
    EXPECT_EQ('I', conn.tx_status);      /* committed, as the server said */
    EXPECT_EQ(0, conn.broken);
    EXPECT_TRUE(conn.transport != NULL);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* Audit 29: a trip on an early frame of a COMMIT's extended-protocol reply
 * (BindComplete) finishes the reply too - the server commits whatever the
 * client does. Any other statement is still abandoned there. */
static int pg_trip_on_bind_complete(const char *sql, char *tx, int *broken)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -99;
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, '1'); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, '2'); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'n'); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "COMMIT"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    if (s.err || write(sv[0], s.buf, s.len) != (ssize_t)s.len) {
        hl_pg_writer_free(&s); close(sv[0]); close(sv[1]); return -98;
    }
    hl_pg_writer_free(&s);
    HlPgConn conn;
    if (!pg_adopt(&conn, sv[1])) { close(sv[0]); close(sv[1]); return -97; }
    conn.tx_status = 'T';
    /* ParseComplete costs 1 unit: BindComplete is over the limit. */
    HlDbOpBudget budget = { .limit = 1, .used = 0, .tripped = 0 };
    HlDbBudgetBinding prev = hl_db_budget_swap(hl_db_op_budget_charge, &budget);
    int rc = hl_pg_query(&conn, sql, NULL, 0, NULL, NULL, NULL, NULL);
    hl_db_budget_restore(prev);
    *tx = (char)conn.tx_status;
    *broken = conn.broken;
    hl_pg_conn_close(&conn);
    close(sv[0]);
    return rc;
}

UTEST(pg_query, a_trip_on_commit_bind_complete_reports_the_commit)
{
    char tx = 0;
    int broken = -1;
    EXPECT_EQ(0, pg_trip_on_bind_complete("COMMIT", &tx, &broken));
    EXPECT_EQ('I', tx);
    EXPECT_EQ(0, broken);
    EXPECT_EQ(0, pg_trip_on_bind_complete("/* c */ end transaction", &tx, &broken));
    EXPECT_EQ('I', tx);
    /* Not a lone COMMIT: abandoned at the trip, as before. */
    EXPECT_EQ(-1, pg_trip_on_bind_complete("SELECT 1", &tx, &broken));
    EXPECT_EQ('T', tx);
    EXPECT_EQ(1, broken);
}

/* Audit 26: the finishing read after a tripped COMMIT asks no budget, so a
 * server that sent CommandComplete and then stalled held the call for the
 * whole ?read_timeout= (for ever with 0). The finishing read is now bounded
 * (HL_PG_FINISH_MAX_MS, 2 s) and the connection abandoned on expiry. */
UTEST(pg_query, a_stall_after_commit_complete_is_bounded)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, '1'); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, '2'); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'n'); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "COMMIT"); hl_pg_msg_end(&s, m);
    /* ... and no ReadyForQuery. */
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    conn.tx_status = 'T';
    conn.read_timeout_ms = 0;            /* no read timeout: wait for ever */

    HlDbOpBudget budget = { .limit = 4, .used = 0, .tripped = 0 };
    HlDbBudgetBinding prev = hl_db_budget_swap(hl_db_op_budget_charge, &budget);
    int64_t t0 = pg_test_ms();
    int rc = hl_pg_query(&conn, "COMMIT", NULL, 0, NULL, NULL, NULL, NULL);
    int64_t spent = pg_test_ms() - t0;
    hl_db_budget_restore(prev);
    EXPECT_EQ(-1, rc);
    EXPECT_TRUE(spent >= 1500 && spent < 5000);
    EXPECT_EQ(1, conn.broken);
    EXPECT_TRUE(conn.transport == NULL);
    EXPECT_EQ('T', conn.tx_status);      /* the outcome is unknown */

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* Audit 27: after the wait, the TLS read's bound was recomputed from
 * ?read_timeout= alone, so while finishing (no budget asked) it ran for the
 * whole read timeout - for ever with 0 - instead of the 2 s finishing bound.
 * Every read and write while finishing now takes hl_pg_conn_io_left. */
UTEST(pg_query, finishing_io_is_held_to_the_finishing_bound)
{
    HlPgConn conn;
    memset(&conn, 0, sizeof conn);
    uint64_t st = 0;

    conn.read_timeout_ms = 0;            /* not finishing: no bound */
    EXPECT_EQ(0, hl_pg_conn_io_left(&conn, &st));

    st = 0;
    conn.read_timeout_ms = 60000;
    int l = hl_pg_conn_io_left(&conn, &st);
    EXPECT_TRUE(l > 50000 && l <= 60000);

    /* Finishing with read_timeout=0: the finishing bound alone. */
    st = 0;
    conn.read_timeout_ms = 0;
    conn.finishing = 1;
    conn.finish_started = 0;
    l = hl_pg_conn_io_left(&conn, &st);
    EXPECT_TRUE(l > 0 && l <= 2000);

    /* Finishing with a long read timeout: still the finishing bound. */
    st = 0;
    conn.read_timeout_ms = 300000;
    l = hl_pg_conn_io_left(&conn, &st);
    EXPECT_TRUE(l > 0 && l <= 2000);

    /* A shorter read timeout is the bound itself. */
    st = 0;
    conn.read_timeout_ms = 500;
    conn.finish_started = 0;
    l = hl_pg_conn_io_left(&conn, &st);
    EXPECT_TRUE(l > 0 && l <= 500);

    /* The finishing bound has passed: -1, whatever read_timeout says. */
    st = 0;
    conn.read_timeout_ms = 0;
    conn.finish_started = 1;             /* long ago (monotonic ms) */
    EXPECT_EQ(-1, hl_pg_conn_io_left(&conn, &st));
}

/* `COPY ... TO STDOUT`: CopyOutResponse, then CopyData at the server's pace.
 * Hull streams no COPY data, and there is no CopyFail for this direction, so
 * the connection is dropped rather than read (audit 17) - before, CopyOut /
 * CopyData / CopyDone fell through to the default case and the whole COPY
 * was read and discarded, unbounded, even with no budget bound at all. */
static void put_copy_out(HlPgWriter *s, int ndata)
{
    size_t m = hl_pg_msg_begin(s, 'H');      /* CopyOutResponse */
    hl_pg_put_u8(s, 0);                      /* text format */
    hl_pg_put_i16(s, 1);
    hl_pg_put_i16(s, 0);
    hl_pg_msg_end(s, m);
    for (int i = 0; i < ndata; i++) {
        m = hl_pg_msg_begin(s, 'd');         /* CopyData */
        hl_pg_put_bytes(s, "1\n", 2);
        hl_pg_msg_end(s, m);
    }
    m = hl_pg_msg_begin(s, 'c'); hl_pg_msg_end(s, m);   /* CopyDone */
    m = hl_pg_msg_begin(s, 'C'); hl_pg_put_cstr(s, "COPY 3"); hl_pg_msg_end(s, m);
    m = hl_pg_msg_begin(s, 'Z'); hl_pg_put_u8(s, 'I'); hl_pg_msg_end(s, m);
}

UTEST(pg_query, copy_out_is_refused)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, '1'); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, '2'); hl_pg_msg_end(&s, m);
    put_copy_out(&s, 3);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    EXPECT_EQ(-1, hl_pg_query(&conn, "COPY (SELECT 1) TO STDOUT", NULL, 0,
                              NULL, NULL, NULL, NULL));
    EXPECT_EQ(1, conn.broken);
    EXPECT_TRUE(conn.transport == NULL);
    EXPECT_TRUE(strstr(conn.errmsg, "COPY TO STDOUT") != NULL);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

UTEST(pg_exec_simple, copy_out_is_refused)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgWriter s;
    hl_pg_writer_init(&s);
    put_copy_out(&s, 3);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    EXPECT_EQ(-1, hl_pg_exec_simple(&conn, "COPY t TO STDOUT"));
    EXPECT_EQ(1, conn.broken);
    EXPECT_TRUE(conn.transport == NULL);
    EXPECT_TRUE(strstr(conn.errmsg, "COPY TO STDOUT") != NULL);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* `COPY ... FROM STDIN`: a fake server that follows PostgreSQL's copy-in
 * rules. In copy-in mode it ignores Sync; after the CopyFail it sends an
 * ErrorResponse and, when the statement came in on the extended protocol,
 * discards messages until the NEXT Sync, then sends ReadyForQuery. On the
 * simple protocol it sends ReadyForQuery straight after the error. Then it
 * answers one more statement with CommandComplete + ReadyForQuery, so the
 * test can show the connection is still in step. hl_pg_query sent no Sync
 * after its CopyFail, so both sides waited until the run deadline
 * (audit 35). */
typedef struct {
    int fd;
    int extended;
    int syncs_after_copyfail;   /* extended: the Sync that ended the discard;
                                   simple: a stray Sync (must stay 0) */
    int ok;
} PgCopyIn;

static int pgci_read_full(int fd, uint8_t *b, size_t n)
{
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, b + got, n - got);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

/* One frontend message; its type, -1 on EOF. */
static int pgci_next(int fd)
{
    uint8_t h[5];
    if (pgci_read_full(fd, h, 5) != 0) return -1;
    uint32_t len = ((uint32_t)h[1] << 24) | ((uint32_t)h[2] << 16) |
                   ((uint32_t)h[3] << 8) | h[4];
    if (len < 4 || len > 1u << 20) return -1;
    uint8_t body[4096];
    size_t left = len - 4;
    while (left) {
        size_t n = left < sizeof body ? left : sizeof body;
        if (pgci_read_full(fd, body, n) != 0) return -1;
        left -= n;
    }
    return h[0];
}

static int pgci_send(int fd, HlPgWriter *s)
{
    int rc = (!s->err && write(fd, s->buf, s->len) == (ssize_t)s->len) ? 0 : -1;
    hl_pg_writer_free(s);
    hl_pg_writer_init(s);
    return rc;
}

static void *pgci_main(void *p)
{
    PgCopyIn *ci = p;
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    int t;
    /* The statement, up to the point the server enters copy-in mode. */
    if (ci->extended) {
        while ((t = pgci_next(ci->fd)) != HL_PG_F_EXECUTE)
            if (t < 0) goto out;
        m = hl_pg_msg_begin(&s, '1'); hl_pg_msg_end(&s, m);
        m = hl_pg_msg_begin(&s, '2'); hl_pg_msg_end(&s, m);
        m = hl_pg_msg_begin(&s, 'n'); hl_pg_msg_end(&s, m);   /* NoData */
    } else {
        if (pgci_next(ci->fd) != HL_PG_F_QUERY) goto out;
    }
    m = hl_pg_msg_begin(&s, 'G');                 /* CopyInResponse */
    hl_pg_put_u8(&s, 0);
    hl_pg_put_i16(&s, 1);
    hl_pg_put_i16(&s, 0);
    hl_pg_msg_end(&s, m);
    if (pgci_send(ci->fd, &s) != 0) goto out;
    while ((t = pgci_next(ci->fd)) != 'f')        /* a Sync is ignored here */
        if (t < 0 || t == 'X') goto out;

    m = hl_pg_msg_begin(&s, 'E');
    hl_pg_put_u8(&s, 'M');
    hl_pg_put_cstr(&s, "COPY from stdin failed");
    hl_pg_put_u8(&s, 0);
    hl_pg_msg_end(&s, m);
    if (pgci_send(ci->fd, &s) != 0) goto out;
    if (ci->extended) {
        /* Discard until the next Sync: the client must send one. */
        while ((t = pgci_next(ci->fd)) != HL_PG_F_SYNC)
            if (t < 0 || t == 'X') goto out;
        ci->syncs_after_copyfail = 1;
    }
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    if (pgci_send(ci->fd, &s) != 0) goto out;

    /* The next statement. A stray Sync from the simple path shows up here,
     * before the Query. */
    if (ci->extended) {
        while ((t = pgci_next(ci->fd)) != HL_PG_F_SYNC)
            if (t < 0) goto out;
    } else {
        t = pgci_next(ci->fd);
        if (t == HL_PG_F_SYNC) { ci->syncs_after_copyfail++; goto out; }
        if (t != HL_PG_F_QUERY) goto out;
    }
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "SELECT 1"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    if (pgci_send(ci->fd, &s) != 0) goto out;
    ci->ok = 1;
out:
    hl_pg_writer_free(&s);
    return NULL;
}

UTEST(pg_query, copy_in_is_refused_and_the_connection_stays_in_step)
{
    signal(SIGPIPE, SIG_IGN);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    conn.read_timeout_ms = 3000;   /* a hang shows as this, not as forever */
    PgCopyIn ci = { .fd = sv[0], .extended = 1 };
    pthread_t th;
    ASSERT_EQ(0, pthread_create(&th, NULL, pgci_main, &ci));

    int64_t t0 = pg_test_ms();
    int rc = hl_pg_query(&conn, "COPY t FROM STDIN", NULL, 0,
                         NULL, NULL, NULL, NULL);
    int64_t spent = pg_test_ms() - t0;
    EXPECT_EQ(-1, rc);
    EXPECT_TRUE(spent < 1000);
    EXPECT_TRUE(strstr(conn.errmsg, "COPY from stdin failed") != NULL);
    EXPECT_EQ(0, conn.broken);
    EXPECT_EQ('I', conn.tx_status);

    EXPECT_EQ(0, hl_pg_query(&conn, "SELECT 1", NULL, 0, NULL, NULL,
                             NULL, NULL));
    hl_pg_conn_close(&conn);       /* first: a server still waiting sees EOF */
    pthread_join(th, NULL);
    EXPECT_EQ(1, ci.ok);
    EXPECT_EQ(1, ci.syncs_after_copyfail);
    close(sv[0]);
}

UTEST(pg_exec_simple, copy_in_is_refused_without_a_stray_sync)
{
    signal(SIGPIPE, SIG_IGN);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    conn.read_timeout_ms = 3000;
    PgCopyIn ci = { .fd = sv[0], .extended = 0 };
    pthread_t th;
    ASSERT_EQ(0, pthread_create(&th, NULL, pgci_main, &ci));

    int64_t t0 = pg_test_ms();
    EXPECT_EQ(-1, hl_pg_exec_simple(&conn, "COPY t FROM STDIN"));
    EXPECT_TRUE(pg_test_ms() - t0 < 1000);
    EXPECT_TRUE(strstr(conn.errmsg, "COPY from stdin failed") != NULL);
    EXPECT_EQ(0, conn.broken);

    EXPECT_EQ(0, hl_pg_exec_simple(&conn, "SELECT 1"));
    hl_pg_conn_close(&conn);
    pthread_join(th, NULL);
    EXPECT_EQ(1, ci.ok);
    EXPECT_EQ(0, ci.syncs_after_copyfail);
    close(sv[0]);
}

/* An exec-style statement (no rows, no callback) surfaces its CommandComplete
 * row count via the `affected` out-param - the "UPDATE N" tag form, distinct from
 * "SELECT N". This is what db.exec returns on Postgres (fixed: db_postgres.c's
 * pg_query now threads this through instead of discarding it). */
UTEST(pg_query, exec_affected_count)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, '1'); hl_pg_msg_end(&s, m);   /* ParseComplete */
    m = hl_pg_msg_begin(&s, '2'); hl_pg_msg_end(&s, m);   /* BindComplete  */
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "UPDATE 3"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    memset(&conn, 0, sizeof conn);
    conn.transport = hl_db_transport_adopt("pg", NULL, sv[1], NULL, conn.errmsg, sizeof conn.errmsg);
    ASSERT_TRUE(conn.transport != NULL);

    int64_t affected = -1;
    ASSERT_EQ(0, hl_pg_query(&conn, "UPDATE t SET n=1 WHERE id > ?",
                             &(HlPgParam){ .text = "0", .len = 1 }, 1,
                             NULL, NULL, NULL, &affected));
    ASSERT_EQ(affected, (int64_t)3);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* More placeholders than values (Lua's # stops at the first nil, so a params
 * list with trailing nils arrives short): the tail binds NULL. The rewrite
 * buffer was sized from the VALUE count, so 40 '?' and no values failed with
 * "failed to rewrite SQL placeholders". */
UTEST(pg_query, placeholders_beyond_the_values_rewrite)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, '1'); hl_pg_msg_end(&s, m);   /* ParseComplete */
    m = hl_pg_msg_begin(&s, '2'); hl_pg_msg_end(&s, m);   /* BindComplete  */
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "INSERT 0 1"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    memset(&conn, 0, sizeof conn);
    conn.transport = hl_db_transport_adopt("pg", NULL, sv[1], NULL, conn.errmsg, sizeof conn.errmsg);
    ASSERT_TRUE(conn.transport != NULL);

    char sql[512] = "INSERT INTO t VALUES (?";
    for (int i = 1; i < 40; i++) strcat(sql, ",?");
    strcat(sql, ")");
    ASSERT_EQ(0, hl_pg_query(&conn, sql, NULL, 0, NULL, NULL, NULL, NULL));

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* hl_pg_wait_notify: the LISTEN/NOTIFY consumer primitive (Phase 4). A queued
 * NotificationResponse ('A') returns 1; an empty socket times out to 0; a closed
 * peer returns -1. Deterministic over a socketpair - no real Postgres. */
UTEST(pg_query, wait_notify)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    /* NotificationResponse: int32 pid, cstr channel, cstr payload. */
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m = hl_pg_msg_begin(&s, 'A');
    hl_pg_put_i32(&s, 4321);
    hl_pg_put_cstr(&s, "hull_jobs");
    hl_pg_put_cstr(&s, "");
    hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    memset(&conn, 0, sizeof conn);
    conn.transport = hl_db_transport_adopt("pg", NULL, sv[1], NULL, conn.errmsg, sizeof conn.errmsg);
    ASSERT_TRUE(conn.transport != NULL);

    /* 1. A notification is queued -> 1. */
    ASSERT_EQ(1, hl_pg_wait_notify(&conn, NULL, 1000, NULL, NULL));
    /* 2. Nothing more -> times out to 0 (a short bound, no real delay needed). */
    ASSERT_EQ(0, hl_pg_wait_notify(&conn, NULL, 20, NULL, NULL));
    /* 3. Peer closed -> connection dead -> -1. */
    close(sv[0]);
    ASSERT_EQ(-1, hl_pg_wait_notify(&conn, NULL, 1000, NULL, NULL));
    /* ... and the failed wait marks the connection broken (audit 9 L5). */
    ASSERT_EQ(1, conn.broken);

    hl_pg_conn_close(&conn);
}

static void put_notify(HlPgWriter *s, const char *channel)
{
    size_t m = hl_pg_msg_begin(s, 'A');
    hl_pg_put_i32(s, 4321);
    hl_pg_put_cstr(s, channel);
    hl_pg_put_cstr(s, "");
    hl_pg_msg_end(s, m);
}

static void note_other(void *ud, const char *channel)
{
    snprintf((char *)ud, 64, "%s", channel);
}

/* Only the waited channel's notification wakes a wait; one for another
 * channel on the same connection is handed back and the wait goes on
 * (audit 7 L4: any notification woke any waiter). */
UTEST(pg_query, wait_notify_wakes_only_its_channel)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    HlPgWriter s;
    hl_pg_writer_init(&s);
    put_notify(&s, "orders");
    put_notify(&s, "hull_jobs");
    put_notify(&s, "orders");
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    memset(&conn, 0, sizeof conn);
    conn.transport = hl_db_transport_adopt("pg", NULL, sv[1], NULL, conn.errmsg, sizeof conn.errmsg);
    ASSERT_TRUE(conn.transport != NULL);

    char other[64] = "";
    ASSERT_EQ(1, hl_pg_wait_notify(&conn, "HULL_JOBS", 1000, note_other, other));
    EXPECT_STREQ(other, "orders");
    /* The second "orders" does not wake a hull_jobs wait. */
    other[0] = '\0';
    ASSERT_EQ(0, hl_pg_wait_notify(&conn, "hull_jobs", 20, note_other, other));
    EXPECT_STREQ(other, "orders");

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* Audit 20: a NotificationResponse a query (or a script) read - a db.async
 * op on a worker's LISTEN connection - was dropped, so the next wait on that
 * channel slept to its timeout. It goes to the connection's on_notify. */
UTEST(pg_query, a_notification_read_by_a_query_is_handed_on)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, '1'); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, '2'); hl_pg_msg_end(&s, m);
    put_notify(&s, "hull_jobs");
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "SELECT 0"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    put_notify(&s, "orders");                              /* the script's */
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "DO"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    char got[64] = "";
    conn.on_notify = note_other;
    conn.on_notify_ud = got;
    ASSERT_EQ(0, hl_pg_query(&conn, "SELECT 1", NULL, 0, NULL, NULL, NULL, NULL));
    EXPECT_STREQ(got, "hull_jobs");
    got[0] = '\0';
    ASSERT_EQ(0, hl_pg_exec_simple(&conn, "DO $$ BEGIN END $$"));
    EXPECT_STREQ(got, "orders");

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

UTEST(pg_query, server_error_then_ready)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, '1'); hl_pg_msg_end(&s, m);    /* ParseComplete */
    m = hl_pg_msg_begin(&s, 'E');                           /* ErrorResponse */
    hl_pg_put_u8(&s, 'M');
    hl_pg_put_cstr(&s, "syntax error");
    hl_pg_put_u8(&s, 0);                                    /* field terminator */
    hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'E'); hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    memset(&conn, 0, sizeof conn);
    conn.transport = hl_db_transport_adopt("pg", NULL, sv[1], NULL, conn.errmsg, sizeof conn.errmsg);
    ASSERT_TRUE(conn.transport != NULL);

    HlPgParam p = { .text = "7", .len = 1 };
    ASSERT_EQ(-1, hl_pg_query(&conn, "SELECT ?", &p, 1, NULL, NULL, NULL, NULL));
    ASSERT_TRUE(strstr(conn.errmsg, "syntax error") != NULL);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* ── Simple Query protocol (multi-statement scripts, migrations) ──── */

UTEST(pg_exec_simple, multi_statement_ok)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    /* Simple Query streams one CommandComplete per statement, then Ready. */
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "CREATE TABLE"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "INSERT 0 1");   hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I');              hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    memset(&conn, 0, sizeof conn);
    conn.transport = hl_db_transport_adopt("pg", NULL, sv[1], NULL, conn.errmsg, sizeof conn.errmsg);
    ASSERT_TRUE(conn.transport != NULL);

    ASSERT_EQ(0, hl_pg_exec_simple(&conn,
        "CREATE TABLE t (id int); INSERT INTO t VALUES (1)"));

    /* The client sent a Query ('Q') message carrying the whole script. */
    uint8_t got[512];
    ssize_t n = read(sv[0], got, sizeof got);
    ASSERT_TRUE(n > 0);
    ASSERT_EQ(got[0], (uint8_t)'Q');
    ASSERT_TRUE(bytes_contain(got, (size_t)n, "INSERT INTO t VALUES (1)"));

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

UTEST(pg_exec_simple, error_then_ready)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, 'E');
    hl_pg_put_u8(&s, 'M');
    hl_pg_put_cstr(&s, "relation already exists");
    hl_pg_put_u8(&s, 0);
    hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'E'); hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgConn conn;
    memset(&conn, 0, sizeof conn);
    conn.transport = hl_db_transport_adopt("pg", NULL, sv[1], NULL, conn.errmsg, sizeof conn.errmsg);
    ASSERT_TRUE(conn.transport != NULL);

    ASSERT_EQ(-1, hl_pg_exec_simple(&conn, "CREATE TABLE t (id int)"));
    ASSERT_TRUE(strstr(conn.errmsg, "relation already exists") != NULL);

    hl_pg_conn_close(&conn);
    close(sv[0]);
}

/* ── TLS negotiation (SSLRequest / sslmode) ───────────────────────── */

UTEST(pg_ssl, sslmode_parse)
{
    /* Unset / empty defaults to prefer (libpq's default): opportunistic TLS
     * with plaintext fallback. TLS negotiation flipped this from disable. */
    ASSERT_EQ(hl_pg_sslmode_parse(NULL), (int)HL_PG_SSLMODE_PREFER);
    ASSERT_EQ(hl_pg_sslmode_parse(""), (int)HL_PG_SSLMODE_PREFER);
    ASSERT_EQ(hl_pg_sslmode_parse("disable"), (int)HL_PG_SSLMODE_DISABLE);
    ASSERT_EQ(hl_pg_sslmode_parse("prefer"), (int)HL_PG_SSLMODE_PREFER);
    ASSERT_EQ(hl_pg_sslmode_parse("require"), (int)HL_PG_SSLMODE_REQUIRE);
    ASSERT_EQ(hl_pg_sslmode_parse("verify-full"), (int)HL_PG_SSLMODE_VERIFY);
    ASSERT_EQ(hl_pg_sslmode_parse("bogus"), -1);
}

static HlPgSslDecision negotiate_with(HlPgSslMode mode, int have_resp, char resp)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return HL_PG_SSL_FAIL;
    if (have_resp) { ssize_t w = write(sv[0], &resp, 1); (void)w; }
    /* Negotiation now rides the transport: adopt the socketpair end and drive it. */
    HlDbTransport *t = hl_db_transport_adopt("pg", NULL, sv[1], NULL, NULL, 0);
    if (!t) { close(sv[0]); close(sv[1]); return HL_PG_SSL_FAIL; }
    char e[128] = {0};
    HlPgSslDecision d = hl_pg_ssl_negotiate(t, mode, 2000, e, sizeof e);
    hl_db_transport_close(t);   /* closes sv[1] */
    close(sv[0]);
    return d;
}

UTEST(pg_ssl, negotiation_matrix)
{
    /* disable: no SSLRequest sent, immediate plaintext. */
    ASSERT_EQ(negotiate_with(HL_PG_SSLMODE_DISABLE, 0, 0), HL_PG_SSL_PLAINTEXT);
    /* prefer: 'S' uses TLS, 'N' falls back to plaintext. */
    ASSERT_EQ(negotiate_with(HL_PG_SSLMODE_PREFER, 1, 'S'), HL_PG_SSL_USE_TLS);
    ASSERT_EQ(negotiate_with(HL_PG_SSLMODE_PREFER, 1, 'N'), HL_PG_SSL_PLAINTEXT);
    /* require: 'S' uses TLS, 'N' is a hard error. */
    ASSERT_EQ(negotiate_with(HL_PG_SSLMODE_REQUIRE, 1, 'S'), HL_PG_SSL_USE_TLS);
    ASSERT_EQ(negotiate_with(HL_PG_SSLMODE_REQUIRE, 1, 'N'), HL_PG_SSL_FAIL);
    /* verify: 'N' is a hard error too. */
    ASSERT_EQ(negotiate_with(HL_PG_SSLMODE_VERIFY, 1, 'N'), HL_PG_SSL_FAIL);
    /* unexpected reply byte is an error. */
    ASSERT_EQ(negotiate_with(HL_PG_SSLMODE_PREFER, 1, 'X'), HL_PG_SSL_FAIL);
}

/* Audit 20: the SSLRequest answer was a blocking recv bounded only by the
 * read timeout (none under ?read_timeout=0). It is waited for in slices that
 * ask the run's budget: a tripped one fails the negotiation at the first. */
static int pg_ssl_tripped(void *ud, int64_t units)
{
    (void)ud; (void)units;
    return 1;
}
UTEST(pg_ssl, unanswered_sslrequest_stops_on_a_tripped_budget)
{
    int sv[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    HlDbTransport *t = hl_db_transport_adopt("pg", NULL, sv[1], NULL, NULL, 0);
    ASSERT_TRUE(t != NULL);
    HlDbBudgetBinding prev = hl_db_budget_swap(pg_ssl_tripped, NULL);
    char e[128] = {0};
    time_t t0 = time(NULL);
    HlPgSslDecision d = hl_pg_ssl_negotiate(t, HL_PG_SSLMODE_PREFER,
                                            0 /* no read timeout */, e, sizeof e);
    hl_db_budget_restore(prev);
    EXPECT_EQ(d, HL_PG_SSL_FAIL);
    EXPECT_TRUE(strstr(e, "connect stopped") != NULL);
    EXPECT_TRUE(time(NULL) - t0 < 5);   /* not the old unbounded wait */
    hl_db_transport_close(t);
    close(sv[0]);
}

/* ── SCRAM-SHA-256 ────────────────────────────────────────────────── */

UTEST(pg_scram, rfc7677_vector)
{
    /* RFC 7677 SCRAM-SHA-256 worked example (user "user", password "pencil"). */
    uint8_t salt[64];
    size_t salt_len = 0;
    ASSERT_EQ(0, hl_base64_decode("W22ZaJ0SNY7soEsUEjb6gQ==", 24,
                                  salt, sizeof salt, &salt_len, 0));

    const char *auth_msg =
        "n=user,r=rOprNGfwEbeRWgbNEkqO,"
        "r=rOprNGfwEbeRWgbNEkqO%hvYDpWUa2RaTCAfuxFIlj)hNlF$k0,"
        "s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096,"
        "c=biws,r=rOprNGfwEbeRWgbNEkqO%hvYDpWUa2RaTCAfuxFIlj)hNlF$k0";

    uint8_t proof[32], server_sig[32];
    ASSERT_EQ(0, hl_pg_scram_proof("pencil", 6, salt, salt_len, 4096,
                                   auth_msg, strlen(auth_msg), proof, server_sig));

    char proof_b64[64], sig_b64[64];
    ASSERT_TRUE(hl_base64_encode(proof, 32, proof_b64, sizeof proof_b64, 0) >= 0);
    ASSERT_TRUE(hl_base64_encode(server_sig, 32, sig_b64, sizeof sig_b64, 0) >= 0);
    ASSERT_STREQ(proof_b64, "dHzbZapWIk4jUhN+Ute9ytag9zjfMHgsqmmiz7AndVQ=");
    ASSERT_STREQ(sig_b64, "6rriTRBi23WpRR/wtup+mMhUZUn/dB5nLTJRsjl95G4=");
}

/* A hostile iteration count must be REJECTED, not honoured.
 *
 * The field arrives from the server and drives the PBKDF2 loop, so a peer
 * answering i=2000000000 used to make the client run two billion HMAC-SHA256
 * rounds - a hang, reachable by anyone who can MITM the connection, since
 * sslmode defaults to `prefer`. It parsed with atoi() and was bounded only
 * below (iters <= 0), and atoi() on a 15-digit field is undefined behaviour
 * above INT_MAX besides.
 *
 * Drives the real receive/frame/dispatch loop over a socketpair: the canned
 * AuthenticationSASL + server-first below is what a malicious server sends. */
static int scram_start_with_iters(const char *iters_field)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -99;

    /* AuthenticationSASL naming SCRAM-SHA-256, then AuthenticationSASLContinue
     * carrying the server-first message with the iteration count under test. */
    char first[256];
    int fn = snprintf(first, sizeof first,
                      "r=abcdefghijklmnopqrstuvwx,s=W22ZaJ0SNY7soEsUEjb6gQ==,%s",
                      iters_field);
    if (fn < 0 || (size_t)fn >= sizeof first) { close(sv[0]); close(sv[1]); return -98; }

    uint8_t buf[512];
    size_t n = 0;
    const char *mech = "SCRAM-SHA-256";
    uint32_t sasl_len = (uint32_t)(4 + 4 + strlen(mech) + 1 + 1);
    buf[n++] = 'R';
    buf[n++] = (uint8_t)(sasl_len >> 24); buf[n++] = (uint8_t)(sasl_len >> 16);
    buf[n++] = (uint8_t)(sasl_len >> 8);  buf[n++] = (uint8_t)sasl_len;
    buf[n++] = 0; buf[n++] = 0; buf[n++] = 0; buf[n++] = 10;   /* SASL */
    memcpy(buf + n, mech, strlen(mech)); n += strlen(mech);
    buf[n++] = 0;   /* end of this mechanism name */
    buf[n++] = 0;   /* end of the mechanism list  */

    uint32_t cont_len = (uint32_t)(4 + 4 + (size_t)fn);
    buf[n++] = 'R';
    buf[n++] = (uint8_t)(cont_len >> 24); buf[n++] = (uint8_t)(cont_len >> 16);
    buf[n++] = (uint8_t)(cont_len >> 8);  buf[n++] = (uint8_t)cont_len;
    buf[n++] = 0; buf[n++] = 0; buf[n++] = 0; buf[n++] = 11;   /* SASLContinue */
    memcpy(buf + n, first, (size_t)fn); n += (size_t)fn;

    if (write(sv[0], buf, n) != (ssize_t)n) { close(sv[0]); close(sv[1]); return -97; }

    HlPgDsn dsn;
    memset(&dsn, 0, sizeof dsn);
    snprintf(dsn.user, sizeof dsn.user, "%s", "user");
    snprintf(dsn.password, sizeof dsn.password, "%s", "pencil");

    HlPgConn conn;
    int rc = hl_pg_conn_start(&conn, sv[1], &dsn);
    if (rc == 0) hl_pg_conn_close(&conn); else close(sv[1]);
    close(sv[0]);
    return rc;
}

/* The startup exchange is charged to the run that opens the connection:
 * a stream of ParameterStatus / Notice frames before ReadyForQuery trips a
 * small budget, and so does a SCRAM iteration count the run cannot pay for
 * (audit 17). */
UTEST(pg_conn, startup_frames_are_charged)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m = hl_pg_msg_begin(&s, 'R'); hl_pg_put_i32(&s, 0); hl_pg_msg_end(&s, m);
    for (int i = 0; i < 40; i++) {
        m = hl_pg_msg_begin(&s, 'S');
        hl_pg_put_cstr(&s, "x"); hl_pg_put_cstr(&s, "y");
        hl_pg_msg_end(&s, m);
    }
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    ASSERT_TRUE(write(sv[0], s.buf, s.len) == (ssize_t)s.len);
    hl_pg_writer_free(&s);

    HlPgDsn dsn;
    memset(&dsn, 0, sizeof dsn);
    snprintf(dsn.user, sizeof dsn.user, "%s", "app");

    HlPgConn conn;
    HlDbOpBudget budget = { .limit = 10, .used = 0, .tripped = 0 };
    HlDbBudgetBinding prev = hl_db_budget_swap(hl_db_op_budget_charge, &budget);
    int rc = hl_pg_conn_start(&conn, sv[1], &dsn);
    hl_db_budget_restore(prev);
    EXPECT_EQ(-1, rc);
    EXPECT_EQ(1, budget.tripped);
    EXPECT_TRUE(strstr(conn.errmsg, "interrupted") != NULL);
    close(sv[0]);
}

UTEST(pg_conn, startup_frames_fit_a_normal_budget)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    static const uint8_t resp[] = {
        'R', 0,0,0,8,  0,0,0,0,                      /* AuthenticationOk */
        'S', 0,0,0,8,  'x',0,'y',0,                  /* ParameterStatus  */
        'Z', 0,0,0,5,  'I',                          /* ReadyForQuery    */
    };
    ASSERT_TRUE(write(sv[0], resp, sizeof resp) == (ssize_t)sizeof resp);
    HlPgDsn dsn;
    memset(&dsn, 0, sizeof dsn);
    snprintf(dsn.user, sizeof dsn.user, "%s", "app");

    HlPgConn conn;
    HlDbOpBudget budget = { .limit = 100, .used = 0, .tripped = 0 };
    HlDbBudgetBinding prev = hl_db_budget_swap(hl_db_op_budget_charge, &budget);
    int rc = hl_pg_conn_start(&conn, sv[1], &dsn);
    hl_db_budget_restore(prev);
    ASSERT_EQ(0, rc);
    EXPECT_EQ(0, budget.tripped);
    hl_pg_conn_close(&conn);
    close(sv[0]);
}

UTEST(pg_scram, iterations_are_charged_before_the_derivation)
{
    /* 4096 rounds cost 4096 * 16 units: a budget of 1000 cannot pay, so the
     * handshake stops before the PBKDF2 with the limit, not a proof. */
    HlDbOpBudget budget = { .limit = 1000, .used = 0, .tripped = 0 };
    HlDbBudgetBinding prev = hl_db_budget_swap(hl_db_op_budget_charge, &budget);
    int rc = scram_start_with_iters("i=4096");
    hl_db_budget_restore(prev);
    EXPECT_NE(0, rc);
    EXPECT_EQ(1, budget.tripped);
}

UTEST(pg_scram, rejects_absurd_iteration_count)
{
    /* Two billion rounds: the hang this bound exists to prevent. */
    ASSERT_NE(0, scram_start_with_iters("i=2000000000"));
}

UTEST(pg_scram, rejects_overflowing_iteration_count)
{
    /* 15 digits - atoi() territory for undefined behaviour. */
    ASSERT_NE(0, scram_start_with_iters("i=999999999999999"));
}

UTEST(pg_scram, rejects_non_numeric_iteration_count)
{
    /* atoi("4096x") silently yielded 4096; strtol + a digit check does not. */
    ASSERT_NE(0, scram_start_with_iters("i=4096x"));
    ASSERT_NE(0, scram_start_with_iters("i=-1"));
    ASSERT_NE(0, scram_start_with_iters("i="));
}

/* Audit 29: a fake server that reads the client's nonce and answers with a
 * chosen extension and iteration count, so the checks after the nonce one
 * are reached. The client then fails at the missing SASLFinal; what matters
 * is WHICH error it stops with. */
typedef struct {
    int fd;
    const char *suffix;   /* appended to the client nonce */
    int iters;
} ScramPeer;

static void scram_peer_body(ScramPeer *p)
{
    /* Startup message: length-prefixed, no type byte. */
    uint8_t hdr[4];
    if (read(p->fd, hdr, 4) != 4) return;
    uint32_t len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
                   ((uint32_t)hdr[2] << 8) | hdr[3];
    uint8_t skip[512];
    if (len < 4 || len - 4 > sizeof skip ||
        read(p->fd, skip, len - 4) != (ssize_t)(len - 4)) return;

    HlPgWriter w;
    hl_pg_writer_init(&w);
    size_t m = hl_pg_msg_begin(&w, 'R');
    hl_pg_put_i32(&w, 10);                 /* AuthenticationSASL */
    hl_pg_put_cstr(&w, "SCRAM-SHA-256");
    hl_pg_put_u8(&w, 0);
    hl_pg_msg_end(&w, m);
    if (write(p->fd, w.buf, w.len) != (ssize_t)w.len) { hl_pg_writer_free(&w); return; }
    hl_pg_writer_free(&w);

    /* SASLInitialResponse: 'p' len "SCRAM-SHA-256\0" i32 "n,,n=,r=<nonce>" */
    uint8_t buf[512];
    size_t got = 0;
    while (got < 5 || got < 1 + (((size_t)buf[1] << 24) | ((size_t)buf[2] << 16) |
                                  ((size_t)buf[3] << 8) | buf[4])) {
        ssize_t n = read(p->fd, buf + got, sizeof buf - 1 - got);
        if (n <= 0) return;
        got += (size_t)n;
    }
    buf[got] = 0;
    const char *r = NULL;
    for (size_t i = 0; i + 2 < got; i++)
        if (buf[i] == 'r' && buf[i + 1] == '=') { r = (const char *)buf + i + 2; break; }
    if (!r) return;

    char first[256];
    int fn = snprintf(first, sizeof first, "r=%s%s,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=%d",
                      r, p->suffix, p->iters);
    hl_pg_writer_init(&w);
    m = hl_pg_msg_begin(&w, 'R');
    hl_pg_put_i32(&w, 11);                 /* AuthenticationSASLContinue */
    hl_pg_put_bytes(&w, first, (size_t)fn);
    hl_pg_msg_end(&w, m);
    if (write(p->fd, w.buf, w.len) != (ssize_t)w.len) { /* client gone */ }
    hl_pg_writer_free(&w);
    /* Drain whatever the client sends, then hang up. */
    struct timeval tv = { 0, 200000 };
    setsockopt(p->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    while (read(p->fd, buf, sizeof buf) > 0) {}
    return;
}

/* Hang up on every path: the client waits for the server's next word. */
static void *scram_peer(void *arg)
{
    ScramPeer *p = arg;
    scram_peer_body(p);
    shutdown(p->fd, SHUT_RDWR);
    return NULL;
}

static int scram_peer_run(const char *suffix, int iters, const char *sslmode,
                          char *err, size_t errsz)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -99;
    ScramPeer peer = { sv[0], suffix, iters };
    pthread_t th;
    if (pthread_create(&th, NULL, scram_peer, &peer) != 0) {
        close(sv[0]); close(sv[1]); return -98;
    }
    HlPgDsn dsn;
    memset(&dsn, 0, sizeof dsn);
    snprintf(dsn.user, sizeof dsn.user, "%s", "user");
    snprintf(dsn.password, sizeof dsn.password, "%s", "pencil");
    snprintf(dsn.sslmode, sizeof dsn.sslmode, "%s", sslmode);
    HlPgConn conn;
    int rc = hl_pg_conn_start(&conn, sv[1], &dsn);
    snprintf(err, errsz, "%s", conn.errmsg);
    if (rc == 0) hl_pg_conn_close(&conn); else close(sv[1]);
    pthread_join(th, NULL);
    close(sv[0]);
    return rc;
}

UTEST(pg_scram, server_nonce_must_extend_the_client_nonce)
{
    char e[256];
    EXPECT_NE(0, scram_peer_run("", 4096, "", e, sizeof e));
    EXPECT_TRUE(strstr(e, "nonce mismatch") != NULL);
    /* A real extension gets past the nonce check. */
    EXPECT_NE(0, scram_peer_run("srv", 4096, "", e, sizeof e));
    EXPECT_TRUE(strstr(e, "nonce mismatch") == NULL);
}

UTEST(pg_scram, low_iteration_count_needs_a_verified_connection)
{
    char e[256];
    EXPECT_NE(0, scram_peer_run("srv", 1, "", e, sizeof e));
    EXPECT_TRUE(strstr(e, "iteration count below 4096") != NULL);
    EXPECT_NE(0, scram_peer_run("srv", 4095, "require", e, sizeof e));
    EXPECT_TRUE(strstr(e, "iteration count below 4096") != NULL);
    /* sslmode=disable is the cleartext case: the operator chose it. */
    EXPECT_NE(0, scram_peer_run("srv", 1, "disable", e, sizeof e));
    EXPECT_TRUE(strstr(e, "iteration count") == NULL);
    EXPECT_NE(0, scram_peer_run("srv", 4096, "", e, sizeof e));
    EXPECT_TRUE(strstr(e, "iteration count") == NULL);
}

/* ── Backend: refuse session SQL, reset used sessions (audit convergence
 * phase 3) ─────────────────────────────────────────────────────────── */

/* Everything the client sent that the server end has not read, without
 * blocking (NUL-terminated). */
static size_t pgb_sent(int fd, char *buf, size_t cap)
{
    size_t n = 0;
    ssize_t r;
    while (n < cap - 1 && (r = recv(fd, buf + n, cap - 1 - n, MSG_DONTWAIT)) > 0)
        n += (size_t)r;
    buf[n] = '\0';
    return n;
}

static int pgb_has(const char *buf, size_t n, const char *text)
{
    size_t tl = strlen(text);
    for (size_t i = 0; i + tl <= n; i++)
        if (memcmp(buf + i, text, tl) == 0) return 1;
    return 0;
}

static void pgb_put_exec_ok(HlPgWriter *s, const char *tag, char status)
{
    size_t m;
    m = hl_pg_msg_begin(s, '1'); hl_pg_msg_end(s, m);   /* ParseComplete */
    m = hl_pg_msg_begin(s, '2'); hl_pg_msg_end(s, m);   /* BindComplete  */
    m = hl_pg_msg_begin(s, 'C'); hl_pg_put_cstr(s, tag); hl_pg_msg_end(s, m);
    m = hl_pg_msg_begin(s, 'Z'); hl_pg_put_u8(s, (uint8_t)status); hl_pg_msg_end(s, m);
}

static void pgb_put_simple_ok(HlPgWriter *s, const char *tag)
{
    size_t m;
    m = hl_pg_msg_begin(s, 'C'); hl_pg_put_cstr(s, tag); hl_pg_msg_end(s, m);
    m = hl_pg_msg_begin(s, 'Z'); hl_pg_put_u8(s, 'I'); hl_pg_msg_end(s, m);
}

/* A backend handle over a socketpair whose server end has @p s queued. */
static int pgb_start(HlDbHandle *h, HlDbPgCtx *ctx, int sv[2], HlPgWriter *s)
{
    memset(h, 0, sizeof *h);
    memset(ctx, 0, sizeof *ctx);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
    if (s->len && write(sv[0], s->buf, s->len) != (ssize_t)s->len) return -1;
    if (!pg_adopt(&ctx->conn, sv[1])) return -1;
    ctx->conn.tx_status = 'I';
    ctx->dsn = strdup("postgres://u:p@127.0.0.1:1/db");   /* nothing listens */
    h->backend = &hl_db_backend_postgres;
    h->ctx = ctx;
    return ctx->dsn ? 0 : -1;
}

static void pgb_free(HlDbPgCtx *ctx, HlPgWriter *s, int sv[2])
{
    hl_pg_conn_close(&ctx->conn);
    hl_secure_free_str(ctx->dsn);
    hl_pg_writer_free(s);
    close(sv[0]);
}

UTEST(pg_backend, session_sql_is_refused_before_sending)
{
    HlPgWriter s; hl_pg_writer_init(&s);
    HlDbHandle h; HlDbPgCtx ctx; int sv[2];
    ASSERT_EQ(0, pgb_start(&h, &ctx, sv, &s));
    EXPECT_EQ(-1, pg_exec(&h, "SELECT pg_advisory_lock(1)", NULL, 0));
    EXPECT_TRUE(strstr(ctx.conn.errmsg, "advisory lock") != NULL);
    EXPECT_TRUE(strstr(ctx.conn.errmsg, "session_control") != NULL);
    EXPECT_EQ(-1, pg_exec(&h, "SET ROLE admin", NULL, 0));
    EXPECT_EQ(-1, pg_exec_script(&h, "CREATE TABLE t (x int);\nLISTEN ch;"));
    char got[4096];
    EXPECT_EQ(0u, pgb_sent(sv[0], got, sizeof got));
    EXPECT_EQ(0, ctx.used);
    pgb_free(&ctx, &s, sv);
}

/* Hull's migration lock runs with the trust flag; a session_control
 * connection takes session SQL and refuses the stdlib's calls. */
UTEST(pg_backend, trusted_lock_and_session_control)
{
    HlPgWriter s; hl_pg_writer_init(&s);
    pgb_put_exec_ok(&s, "SELECT 1", 'I');    /* pg_advisory_lock (trusted) */
    pgb_put_exec_ok(&s, "SET", 'I');         /* SET ROLE (session_control) */
    HlDbHandle h; HlDbPgCtx ctx; int sv[2];
    ASSERT_EQ(0, pgb_start(&h, &ctx, sv, &s));
    int prev = hl_db_session_sql_trust(1);
    EXPECT_TRUE(pg_exec(&h, "SELECT pg_advisory_lock(42)", NULL, 0) >= 0);
    hl_db_session_sql_trust(prev);
    h.session_control = 1;
    EXPECT_TRUE(pg_exec(&h, "SET ROLE admin", NULL, 0) >= 0);
    int ns = hl_cap_db_ns_trust(1);
    EXPECT_EQ(-1, pg_exec(&h, "SELECT 1", NULL, 0));
    EXPECT_TRUE(strstr(ctx.conn.errmsg, "standard library") != NULL);
    hl_cap_db_ns_restore(ns);
    char got[4096];
    size_t n = pgb_sent(sv[0], got, sizeof got);
    EXPECT_TRUE(pgb_has(got, n, "pg_advisory_lock(42)"));
    EXPECT_TRUE(pgb_has(got, n, "SET ROLE admin"));
    EXPECT_FALSE(pgb_has(got, n, "SELECT 1"));
    pgb_free(&ctx, &s, sv);
}

/* A used connection gets DISCARD ALL at the entry boundary, once; an unused
 * one gets nothing. */
UTEST(pg_backend, guard_discards_a_used_session_only)
{
    HlPgWriter s; hl_pg_writer_init(&s);
    pgb_put_exec_ok(&s, "SET", 'I');         /* SET search_path */
    pgb_put_simple_ok(&s, "DISCARD ALL");
    HlDbHandle h; HlDbPgCtx ctx; int sv[2];
    ASSERT_EQ(0, pgb_start(&h, &ctx, sv, &s));
    char got[4096];
    hl_db_guard_stale_txn(&h);
    EXPECT_EQ(0u, pgb_sent(sv[0], got, sizeof got));

    ASSERT_TRUE(pg_exec(&h, "SET search_path = app", NULL, 0) >= 0);
    EXPECT_EQ(1, ctx.used);
    hl_db_guard_stale_txn(&h);
    EXPECT_EQ(0, ctx.used);
    EXPECT_EQ(0, ctx.conn.broken);
    hl_db_guard_stale_txn(&h);               /* clean: nothing more */
    size_t n = pgb_sent(sv[0], got, sizeof got);
    EXPECT_TRUE(pgb_has(got, n, "DISCARD ALL"));
    int count = 0;
    for (size_t i = 0; i + 11 <= n; i++)
        if (memcmp(got + i, "DISCARD ALL", 11) == 0) count++;
    EXPECT_EQ(1, count);
    pgb_free(&ctx, &s, sv);
}

/* Audit convergence §7.1: a connection marked broken whose socket is still
 * open (a reply left part-read, a failed send) is closed at the entry
 * boundary's reset. Only forgotten, the server kept its session - and any
 * advisory lock a function took in it - until the slot's next call. */
UTEST(pg_convergence_sql, reset_closes_a_broken_connection)
{
    HlPgWriter s; hl_pg_writer_init(&s);
    pgb_put_exec_ok(&s, "SELECT 1", 'I');
    HlDbHandle h; HlDbPgCtx ctx; int sv[2];
    ASSERT_EQ(0, pgb_start(&h, &ctx, sv, &s));
    ASSERT_TRUE(pg_exec(&h, "SELECT 1", NULL, 0) >= 0);
    char got[4096];
    (void)pgb_sent(sv[0], got, sizeof got);
    ctx.conn.broken = 1;                       /* reply left part-read */
    ASSERT_TRUE(ctx.conn.transport != NULL);
    EXPECT_EQ(0, hl_db_reset_session(&h));
    EXPECT_TRUE(ctx.conn.transport == NULL);   /* closed */
    EXPECT_EQ(0, ctx.used);
    char b;
    EXPECT_EQ(0, (int)recv(sv[0], &b, 1, MSG_DONTWAIT));   /* EOF, no Terminate */
    pgb_free(&ctx, &s, sv);
}

/* A worker connection that LISTENs for conn.wait_notify keeps its LISTENs:
 * DISCARD ALL's steps without UNLISTEN *. */
UTEST(pg_backend, reset_keeps_hull_listens)
{
    HlPgWriter s; hl_pg_writer_init(&s);
    pgb_put_exec_ok(&s, "SELECT 1", 'I');
    pgb_put_simple_ok(&s, "DISCARD SEQUENCES");
    HlDbHandle h; HlDbPgCtx ctx; int sv[2];
    ASSERT_EQ(0, pgb_start(&h, &ctx, sv, &s));
    ctx.nlisten = 1;
    snprintf(ctx.listen[0].name, sizeof ctx.listen[0].name, "hull_jobs");
    ASSERT_TRUE(pg_exec(&h, "SELECT 1", NULL, 0) >= 0);
    EXPECT_EQ(0, hl_db_reset_session(&h));
    char got[4096];
    size_t n = pgb_sent(sv[0], got, sizeof got);
    EXPECT_TRUE(pgb_has(got, n, "pg_advisory_unlock_all()"));
    EXPECT_TRUE(pgb_has(got, n, "RESET ALL"));
    EXPECT_FALSE(pgb_has(got, n, "UNLISTEN"));
    EXPECT_FALSE(pgb_has(got, n, "DISCARD ALL"));
    EXPECT_EQ(1, ctx.nlisten);
    pgb_free(&ctx, &s, sv);
}

/* A stale transaction: ROLLBACK, then DISCARD ALL (which cannot run inside a
 * transaction). A reset the server fails abandons the connection. */
UTEST(pg_backend, guard_rolls_back_then_discards_and_abandons_on_failure)
{
    HlPgWriter s; hl_pg_writer_init(&s);
    pgb_put_exec_ok(&s, "BEGIN", 'T');
    pgb_put_exec_ok(&s, "ROLLBACK", 'I');
    size_t m = hl_pg_msg_begin(&s, 'E');     /* DISCARD ALL refused */
    hl_pg_put_u8(&s, 'S'); hl_pg_put_cstr(&s, "ERROR");
    hl_pg_put_u8(&s, 'C'); hl_pg_put_cstr(&s, "XX000");
    hl_pg_put_u8(&s, 'M'); hl_pg_put_cstr(&s, "nope");
    hl_pg_put_u8(&s, 0);
    hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    HlDbHandle h; HlDbPgCtx ctx; int sv[2];
    ASSERT_EQ(0, pgb_start(&h, &ctx, sv, &s));
    ASSERT_EQ(0, pg_begin(&h));
    EXPECT_TRUE(pg_in_txn(&h));
    hl_db_guard_stale_txn(&h);
    EXPECT_FALSE(pg_in_txn(&h));
    EXPECT_EQ(1, ctx.conn.broken);           /* abandoned */
    EXPECT_EQ(0, ctx.used);
    pgb_free(&ctx, &s, sv);
}

/* A pinned handle (the migration lock) is never reset. */
UTEST(pg_backend, guard_leaves_a_pinned_session)
{
    HlPgWriter s; hl_pg_writer_init(&s);
    pgb_put_exec_ok(&s, "SELECT 1", 'I');
    HlDbHandle h; HlDbPgCtx ctx; int sv[2];
    ASSERT_EQ(0, pgb_start(&h, &ctx, sv, &s));
    ASSERT_TRUE(pg_exec(&h, "SELECT 1", NULL, 0) >= 0);
    h.session_pinned = 1;
    hl_db_guard_stale_txn(&h);
    char got[4096];
    size_t n = pgb_sent(sv[0], got, sizeof got);
    EXPECT_FALSE(pgb_has(got, n, "DISCARD"));
    EXPECT_EQ(1, ctx.used);
    pgb_free(&ctx, &s, sv);
}

/* A lost shared connection reconnects on the next call; a lost
 * session_control connection used in this entry refuses until it ends. */
UTEST(pg_backend, lost_connection_reconnects_unless_session_control)
{
    HlPgWriter s; hl_pg_writer_init(&s);
    HlDbHandle h; HlDbPgCtx ctx; int sv[2];
    ASSERT_EQ(0, pgb_start(&h, &ctx, sv, &s));
    ctx.used = 1;
    ctx.conn.broken = 1;
    EXPECT_EQ(-1, pg_exec(&h, "SELECT 1", NULL, 0));
    EXPECT_TRUE(strstr(ctx.conn.errmsg, "reconnecting failed") != NULL);

    h.session_control = 1;
    ctx.used = 1;
    EXPECT_EQ(-1, pg_exec(&h, "SELECT 1", NULL, 0));
    EXPECT_TRUE(strstr(ctx.conn.errmsg, "session_control connection was lost") != NULL);
    hl_db_guard_stale_txn(&h);               /* the entry ends */
    EXPECT_EQ(0, ctx.used);
    EXPECT_EQ(-1, pg_exec(&h, "SELECT 1", NULL, 0));
    EXPECT_TRUE(strstr(ctx.conn.errmsg, "reconnecting failed") != NULL);
    pgb_free(&ctx, &s, sv);
}

/* ── Audit 44 ───────────────────────────────────────────────────────── */

/* A writer thread: @p head (a frame header), then @p body_len bytes of
 * filler, then either a shutdown of the write side or a stall until told to
 * stop. */
typedef struct {
    int fd;
    uint8_t head[5];
    size_t body_len;
    int stall;
    atomic_int stop;
} A44Feed;

static void *a44_feed_main(void *p)
{
    A44Feed *d = p;
    if (write(d->fd, d->head, sizeof d->head) != (ssize_t)sizeof d->head)
        return NULL;
    static uint8_t chunk[4096];
    memset(chunk, 'x', sizeof chunk);
    size_t left = d->body_len;
    while (left > 0 && !atomic_load(&d->stop)) {
        size_t n = left < sizeof chunk ? left : sizeof chunk;
        ssize_t w = write(d->fd, chunk, n);
        if (w <= 0) break;
        left -= (size_t)w;
    }
    if (!d->stall) { shutdown(d->fd, SHUT_WR); return NULL; }
    while (!atomic_load(&d->stop)) {
        struct timespec ts = { 0, 5 * 1000000L };
        nanosleep(&ts, NULL);
    }
    return NULL;
}

/* Write a whole buffer from a thread, so a full socket buffer cannot block
 * the test before the client reads. */
typedef struct { int fd; const uint8_t *p; size_t n; } A44Rest;

static void *a44_rest_main(void *p)
{
    A44Rest *r = p;
    size_t off = 0;
    while (off < r->n) {
        ssize_t w = write(r->fd, r->p + off, r->n - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    return NULL;
}

static void a44_head(uint8_t head[5], char type, uint32_t len)
{
    head[0] = (uint8_t)type;
    head[1] = (uint8_t)(len >> 24); head[2] = (uint8_t)(len >> 16);
    head[3] = (uint8_t)(len >> 8);  head[4] = (uint8_t)len;
}

/* A frame announcing more than HL_PG_MAX_MSG (64 MiB) is refused from its
 * header, before the receive buffer grows to hold any of it: at 256 MiB the
 * buffer grew, off the VM heap, with whatever the server sent. */
UTEST(pg_conn_audit44, frame_over_cap_refused_before_growth)
{
    signal(SIGPIPE, SIG_IGN);
    EXPECT_EQ(64u * 1024u * 1024u, (unsigned)HL_PG_MAX_MSG);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    conn.read_timeout_ms = 3000;
    static A44Feed d;
    memset(&d, 0, sizeof d);
    d.fd = sv[0];
    a44_head(d.head, 'D', 100u * 1024u * 1024u + 4u);   /* a 100 MiB DataRow */
    d.body_len = 256 * 1024;
    pthread_t th;
    ASSERT_EQ(0, pthread_create(&th, NULL, a44_feed_main, &d));
    int rc = hl_pg_query(&conn, "SELECT big", NULL, 0, NULL, NULL, NULL, NULL);
    size_t rcap = conn.rcap;
    hl_pg_conn_close(&conn);          /* closes sv[1]: the feeder stops */
    atomic_store(&d.stop, 1);
    pthread_join(th, NULL);
    EXPECT_EQ(-1, rc);
    EXPECT_TRUE(rcap <= 8192);        /* the buffer never grew */
    EXPECT_TRUE(strstr(conn.errmsg, "exceeds") != NULL);
    close(sv[0]);
}

/* A frame still arriving is charged chunk by chunk, not only once complete:
 * a large frame sent part-way and then held, or one the run cannot pay for,
 * trips the budget while it arrives (Valkey's read_reply rule). */
UTEST(pg_conn_audit44, partial_frame_chunks_charged)
{
    signal(SIGPIPE, SIG_IGN);
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    HlPgConn conn;
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    conn.read_timeout_ms = 3000;
    static A44Feed d;
    memset(&d, 0, sizeof d);
    d.fd = sv[0];
    a44_head(d.head, 'D', 32u * 1024u * 1024u + 4u);    /* 32 MiB announced */
    d.body_len = 512 * 1024;                            /* 512 KiB sent, then held */
    d.stall = 1;
    pthread_t th;
    ASSERT_EQ(0, pthread_create(&th, NULL, a44_feed_main, &d));
    /* 512 KiB is 8192 units at 64 bytes a unit */
    HlDbOpBudget budget = { .limit = 2000, .used = 0, .tripped = 0 };
    HlDbBudgetBinding prev = hl_db_budget_swap(hl_db_op_budget_charge, &budget);
    int64_t t0 = pg_test_ms();
    int rc = hl_pg_query(&conn, "SELECT big", NULL, 0, NULL, NULL, NULL, NULL);
    int64_t spent = pg_test_ms() - t0;
    hl_db_budget_restore(prev);
    atomic_store(&d.stop, 1);
    hl_pg_conn_close(&conn);
    pthread_join(th, NULL);
    EXPECT_EQ(-1, rc);
    EXPECT_EQ(1, budget.tripped);
    EXPECT_TRUE(spent < 2500);        /* not the read timeout */
    close(sv[0]);

    /* A complete large frame is charged once overall: the chunks paid as
     * they came, the frame only the rest. */
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    ASSERT_TRUE(pg_adopt(&conn, sv[1]) != NULL);
    conn.read_timeout_ms = 3000;
    HlPgWriter s;
    hl_pg_writer_init(&s);
    size_t m;
    m = hl_pg_msg_begin(&s, '1'); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, '2'); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'N');                       /* a 256 KiB Notice */
    hl_pg_put_u8(&s, 'M');
    for (int i = 0; i < 256 * 1024; i++) hl_pg_put_u8(&s, 'x');
    hl_pg_put_u8(&s, 0);
    hl_pg_put_u8(&s, 0);
    hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'C'); hl_pg_put_cstr(&s, "DO"); hl_pg_msg_end(&s, m);
    m = hl_pg_msg_begin(&s, 'Z'); hl_pg_put_u8(&s, 'I'); hl_pg_msg_end(&s, m);
    ASSERT_FALSE(s.err);
    static A44Rest r;
    r.fd = sv[0]; r.p = s.buf; r.n = s.len;
    pthread_t th3;
    ASSERT_EQ(0, pthread_create(&th3, NULL, a44_rest_main, &r));
    HlDbOpBudget b2 = { .limit = 1000000, .used = 0, .tripped = 0 };
    prev = hl_db_budget_swap(hl_db_op_budget_charge, &b2);
    rc = hl_pg_query(&conn, "DO 1", NULL, 0, NULL, NULL, NULL, NULL);
    hl_db_budget_restore(prev);
    pthread_join(th3, NULL);
    EXPECT_EQ(0, rc);
    EXPECT_EQ(0, b2.tripped);
    int64_t frame_units = 1 + (256 * 1024 + 4 + HL_DB_ALLOC_UNIT_BYTES - 1) /
                              HL_DB_ALLOC_UNIT_BYTES;
    EXPECT_TRUE(b2.used >= frame_units);
    EXPECT_TRUE(b2.used < frame_units + frame_units / 2);   /* not twice */
    hl_pg_writer_free(&s);
    hl_pg_conn_close(&conn);
    close(sv[0]);
}

UTEST_MAIN()
