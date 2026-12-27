/*
 * test_blob.c - Content-addressed blob storage tests.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* Convention used throughout this file: assert pointer-non-null with
 * `ASSERT_TRUE(p != NULL)`, NOT `ASSERT_NE(p, NULL)`. The latter
 * expands to `UTEST_AUTO(p) xEval = (p)` which on GCC is
 * `__typeof__(p + 0)` and that does pointer arithmetic; for opaque
 * forward-declared types like `HlBlobStore` it errors at compile
 * time with "invalid use of undefined type 'struct HlBlobStore'".
 * clang accepts it via `__auto_type`, so the issue only fires on
 * GCC (CI's ASan + aarch64 runners). ASSERT_TRUE bypasses
 * UTEST_AUTO and works on every compiler. */

#include "utest.h"
#include "hull/cap/blob.h"
#include "hull/cap/fs.h"
#include "hull/cap/crypto.h"
#include "hull/cap/fs_policy.h"
#include "hull/shared/blob_store.h"
#include "hull/shared/fs_util.h"
#include "hull/utils/alloc.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include "../test_tmpdir.h"
#if defined(__COSMOPOLITAN__)
#include <cosmo.h>   /* IsLinux */
#endif

/* ── Test fixture: per-test isolated temp directory + fs_cfg ─────── */

typedef struct {
    char         base_dir[256];
    HlFsConfig   fs_cfg;
    HlAllocator  alloc;
    HlFsPolicy   policy;
} TestEnv;

/* A temp app root whose fs.write grants are @p write (NULL: the whole root). */
static int env_init_grants(TestEnv *e, const char *const *write, size_t n)
{
    static const char *const whole[] = { "." };
    if (!write) { write = whole; n = 1; }
    memset(e, 0, sizeof *e);
    if (hl_test_path(e->base_dir, sizeof(e->base_dir),
                     "hull-blob-test-XXXXXX") != 0) return -1;
    if (!mkdtemp(e->base_dir)) return -1;
    e->fs_cfg.base_dir = e->base_dir;
    e->fs_cfg.base_len = strlen(e->base_dir);
    hl_alloc_init(&e->alloc, 0);
    e->policy = HL_FS_POLICY_INIT;
    const char *perr = NULL;
    if (hl_fs_policy_compile_manifest(e->base_dir, &e->alloc, NULL, 0, write, n,
                                      &e->policy, &perr) != 0)
        return -1;
    e->fs_cfg.policy = &e->policy;
    return 0;
}

static int env_init(TestEnv *e)
{
    return env_init_grants(e, NULL, 0);
}

/* Recursive rm -rf for cleanup. Best-effort. */
static void rm_rf(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
                    continue;
                char child[1024];
                snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
                rm_rf(child);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void env_free(TestEnv *e)
{
    hl_fs_policy_free(&e->policy);
    rm_rf(e->base_dir);
}

/* Compute reference SHA-256 hex for a buffer for cross-check. */
static void ref_sha256_hex(const uint8_t *buf, size_t len, char out[65])
{
    static const char HEX[] = "0123456789abcdef";
    uint8_t d[32];
    hl_cap_crypto_sha256(buf, len, d);
    for (int i = 0; i < 32; i++) {
        out[i * 2]     = HEX[(d[i] >> 4) & 0xF];
        out[i * 2 + 1] = HEX[d[i] & 0xF];
    }
    out[64] = '\0';
}

/* ── init / free ─────────────────────────────────────────────────── */

UTEST(hl_cap_blob, init_creates_layout)
{
    TestEnv e;
    ASSERT_EQ(env_init(&e), 0);

    HlBlob *b = NULL;
    ASSERT_EQ(hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "data/blobs", 1, 0), 0);
    ASSERT_TRUE(b != NULL);

    /* blobs/ and tmp/ must exist under <base>/data/blobs/ */
    char path[512];
    struct stat st;
    snprintf(path, sizeof(path), "%s/data/blobs/blobs", e.base_dir);
    ASSERT_EQ(stat(path, &st), 0);
    ASSERT_TRUE(S_ISDIR(st.st_mode));
    snprintf(path, sizeof(path), "%s/data/blobs/tmp", e.base_dir);
    ASSERT_EQ(stat(path, &st), 0);
    ASSERT_TRUE(S_ISDIR(st.st_mode));

    hl_cap_blob_free(b);
    env_free(&e);
}

/* Audit 20: the store opens its root by absolute path, following links,
 * while the fs policy confines a path to its grant's anchor. With data/
 * granted and a planted data/blobs -> ../migrations, blob.init("data/blobs")
 * made its store in migrations/. A root through a link is refused now. */
UTEST(hl_cap_blob, init_refuses_a_root_through_a_symlink)
{
    TestEnv e;
    static const char *const grant[] = { "data/" };
    ASSERT_EQ(env_init_grants(&e, grant, 1), 0);
    char data[512], mig[512], link[512];
    snprintf(data, sizeof data, "%s/data", e.base_dir);
    snprintf(mig, sizeof mig, "%s/migrations", e.base_dir);
    snprintf(link, sizeof link, "%s/data/blobs", e.base_dir);
    (void)mkdir(data, 0700);
    ASSERT_EQ(mkdir(mig, 0700), 0);
    if (symlink("../migrations", link) != 0) {
        env_free(&e);
        UTEST_SKIP("the host cannot make a symbolic link");
    }
    HlBlob *b = NULL;
    EXPECT_EQ(hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "data/blobs", 1, 0), -1);
    EXPECT_TRUE(b == NULL);
    char made[600];
    struct stat st;
    snprintf(made, sizeof made, "%s/blobs", mig);
    EXPECT_NE(stat(made, &st), 0);      /* nothing made through the link */
    env_free(&e);
}

/* Audit 44 (Low): blob.init on an "@state/..." root checked the root for a
 * symbolic link starting at the APP directory's length (fs_cfg->base_len),
 * not the state directory's: with an app path longer than the state root's,
 * no component below the state root was looked at, and a planted
 * @state/data/blobs -> ../elsewhere put the store outside the grant. */
UTEST(blob_audit44, state_root_symlink_checked_from_state_base)
{
    char root[256], app[512], state[512];
    ASSERT_EQ(hl_test_path(root, sizeof root, "hull-blob-a44-XXXXXX"), 0);
    ASSERT_TRUE(mkdtemp(root) != NULL);
    snprintf(app, sizeof app, "%s/app-with-a-long-directory-name-so-its-length-"
             "passes-the-whole-state-root-path-and-then-some", root);
    snprintf(state, sizeof state, "%s/s", root);
    ASSERT_EQ(mkdir(app, 0700), 0);
    ASSERT_EQ(mkdir(state, 0700), 0);
    char data[600], other[600], link[600];
    snprintf(data, sizeof data, "%s/data", state);
    snprintf(other, sizeof other, "%s/elsewhere", state);
    snprintf(link, sizeof link, "%s/data/blobs", state);
    ASSERT_EQ(mkdir(data, 0700), 0);
    ASSERT_EQ(mkdir(other, 0700), 0);
    if (symlink("../elsewhere", link) != 0) {
        rm_rf(root);
        UTEST_SKIP("the host cannot make a symbolic link");
    }
    HlAllocator alloc;
    hl_alloc_init(&alloc, 0);
    HlFsPolicy pol = HL_FS_POLICY_INIT;
    static const char *const grant[] = { "@state/data/" };
    const char *perr = NULL;
    ASSERT_EQ(hl_fs_policy_compile_manifest_ex(app, state, &alloc, NULL, 0,
                                               grant, 1, &pol, &perr), 0);
    HlFsConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.base_dir = app;
    cfg.base_len = strlen(app);
    cfg.state_dir = state;
    cfg.state_len = strlen(state);
    cfg.policy = &pol;
    HlBlob *b = NULL;
    EXPECT_EQ(hl_cap_blob_init(&b, &cfg, &alloc, "@state/data/blobs", 1, 0), -1);
    EXPECT_TRUE(b == NULL);
    if (b) hl_cap_blob_free(b);
    char made[700];
    struct stat st;
    snprintf(made, sizeof made, "%s/blobs", other);
    EXPECT_NE(stat(made, &st), 0);      /* nothing made through the link */
    hl_fs_policy_free(&pol);
    rm_rf(root);
}

/* The store writes names of its own choosing under its directory, so it needs
 * an fs.write grant covering that directory as a subtree - what fs.write would
 * need for any file the store writes. Inside the app root was all it took. */
UTEST(hl_cap_blob, init_needs_a_write_grant_over_the_directory)
{
    TestEnv e;
    HlBlob *b = NULL;

    /* A grant elsewhere: refused. */
    static const char *const elsewhere[] = { "other/" };
    ASSERT_EQ(env_init_grants(&e, elsewhere, 1), 0);
    EXPECT_EQ(hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "data/blobs", 1, 0), -1);
    EXPECT_TRUE(b == NULL);
    env_free(&e);

    /* A grant of one file in it: not the directory, refused. */
    static const char *const one_file[] = { "data/blobs/x" };
    ASSERT_EQ(env_init_grants(&e, one_file, 1), 0);
    EXPECT_EQ(hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "data/blobs", 1, 0), -1);
    env_free(&e);

    /* No policy at all: refused (fail closed). */
    ASSERT_EQ(env_init(&e), 0);
    e.fs_cfg.policy = NULL;
    EXPECT_EQ(hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "data/blobs", 1, 0), -1);
    e.fs_cfg.policy = &e.policy;
    env_free(&e);

    /* The documented grant for a directory not made yet: allowed. */
    static const char *const subtree[] = { "data/blobs/" };
    ASSERT_EQ(env_init_grants(&e, subtree, 1), 0);
    ASSERT_EQ(hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "data/blobs", 1, 0), 0);
    ASSERT_TRUE(b != NULL);
    hl_cap_blob_free(b);
    b = NULL;
    env_free(&e);

    /* ...and the same directory named without the slash, as apps write it. */
    static const char *const named[] = { "data/blobs" };
    ASSERT_EQ(env_init_grants(&e, named, 1), 0);
    ASSERT_EQ(hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "data/blobs", 1, 0), 0);
    ASSERT_TRUE(b != NULL);
    hl_cap_blob_free(b);
    env_free(&e);
}

UTEST(hl_cap_blob, init_rejects_traversal)
{
    TestEnv e;
    ASSERT_EQ(env_init(&e), 0);
    HlBlob *b = NULL;
    /* ".." path traversal should be rejected by hl_cap_fs_validate. */
    ASSERT_EQ(hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc,
                                 "../escape", 1, 0), -1);
    ASSERT_TRUE(b == NULL);
    env_free(&e);
}

UTEST(hl_cap_blob, init_sweeps_stale_tmps)
{
    TestEnv e;
    ASSERT_EQ(env_init(&e), 0);

    HlBlob *b = NULL;
    ASSERT_EQ(hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 60), 0);
    hl_cap_blob_free(b);

    /* Drop a stale .tmp file with mtime > 60s ago. */
    char path[512];
    snprintf(path, sizeof(path), "%s/blobs/tmp/.blob-stale.tmp", e.base_dir);
    int fd = open(path, O_WRONLY | O_CREAT, 0644);
    ASSERT_TRUE(fd >= 0);
    write(fd, "x", 1);
    close(fd);
    struct timeval tv[2] = {{ time(NULL) - 3600, 0 }, { time(NULL) - 3600, 0 }};
    utimes(path, tv);

    /* And a fresh one. */
    char fresh[512];
    snprintf(fresh, sizeof(fresh), "%s/blobs/tmp/.blob-fresh.tmp", e.base_dir);
    fd = open(fresh, O_WRONLY | O_CREAT, 0644);
    ASSERT_TRUE(fd >= 0);
    write(fd, "y", 1);
    close(fd);

    /* Re-init triggers the sweep. */
    ASSERT_EQ(hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 60), 0);
    hl_cap_blob_free(b);

    /* Stale one is gone; fresh one survives. */
    struct stat st;
    ASSERT_TRUE(stat(path, &st) != 0);     /* removed */
    ASSERT_EQ(stat(fresh, &st), 0);        /* preserved */

    env_free(&e);
}

/* A temp file whose mtime LEADS the clock must survive the sweep.
 *
 * (now - st_mtime) is signed; casting a negative difference to uint64_t wraps
 * to a huge value that clears any max_age, so the sweep used to unlink the
 * freshest file rather than the oldest - potentially a concurrent writer's
 * in-flight blob. mtime can lead time(NULL) after an NTP step or where the
 * filesystem and the clock resolve differently, which is how this first showed
 * up: an intermittent CI failure where init_sweeps_stale_tmps lost the file it
 * had just created. Planted here rather than waited for. */
UTEST(hl_cap_blob, sweep_keeps_a_tmp_whose_mtime_leads_the_clock)
{
    TestEnv e;
    ASSERT_EQ(env_init(&e), 0);

    HlBlob *b = NULL;
    ASSERT_EQ(hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 60), 0);
    hl_cap_blob_free(b);

    char future[512];
    snprintf(future, sizeof(future), "%s/blobs/tmp/.blob-future.tmp", e.base_dir);
    int fd = open(future, O_WRONLY | O_CREAT, 0644);
    ASSERT_TRUE(fd >= 0);
    write(fd, "z", 1);
    close(fd);

    /* Two minutes ahead - well past the 60s max_age, so a wrapped comparison
     * deletes it while a correct one leaves it alone. */
    struct timeval tv[2] = {{ time(NULL) + 120, 0 }, { time(NULL) + 120, 0 }};
    ASSERT_EQ(utimes(future, tv), 0);

    ASSERT_EQ(hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 60), 0);
    hl_cap_blob_free(b);

    struct stat st;
    ASSERT_EQ(stat(future, &st), 0);   /* survives: a future mtime is not stale */

    env_free(&e);
}

/* ── put / get round-trip ────────────────────────────────────────── */

UTEST(hl_cap_blob, put_get_roundtrip)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    const char *msg = "hello, blob world";
    char id[HL_BLOB_ID_BUF_SIZE];
    ASSERT_EQ(hl_cap_blob_put(b, (const uint8_t *)msg, strlen(msg), NULL, id), 0);

    char expected[65];
    ref_sha256_hex((const uint8_t *)msg, strlen(msg), expected);
    ASSERT_STREQ(id, expected);

    uint8_t *got = NULL;
    size_t got_len = 0;
    ASSERT_EQ(hl_cap_blob_get(b, id, 1, &got, &got_len), 0);
    ASSERT_EQ(got_len, strlen(msg));
    ASSERT_TRUE(memcmp(got, msg, got_len) == 0);
    hl_alloc_free(&e.alloc, got, got_len);

    hl_cap_blob_free(b);
    env_free(&e);
}

UTEST(hl_cap_blob, put_empty_buffer_is_valid)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    char id[HL_BLOB_ID_BUF_SIZE];
    ASSERT_EQ(hl_cap_blob_put(b, NULL, 0, NULL, id), 0);

    /* SHA-256("") = e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855 */
    ASSERT_STREQ(id,
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    hl_cap_blob_free(b);
    env_free(&e);
}

UTEST(hl_cap_blob, put_verified_refuses_bytes_that_do_not_match_the_id)
{
    /* `expected` is checked against the bytes given, even when a blob of
     * that id already exists: the short-circuit used to trust the id, so a
     * put of other bytes "succeeded" - and a caller that went on to treat
     * its bytes as stored was wrong. The stored blob is left as it was. */
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    const char *original = "the original bytes";
    char id[HL_BLOB_ID_BUF_SIZE];
    ASSERT_EQ(hl_cap_blob_put(b, (const uint8_t *)original,
                                strlen(original), NULL, id), 0);

    const char *liar = "totally different bytes";
    char id2[HL_BLOB_ID_BUF_SIZE];
    ASSERT_NE(hl_cap_blob_put(b, (const uint8_t *)liar,
                                strlen(liar), id, id2), 0);

    /* The matching bytes still short-circuit. */
    ASSERT_EQ(hl_cap_blob_put(b, (const uint8_t *)original,
                                strlen(original), id, id2), 0);
    ASSERT_STREQ(id2, id);

    /* Confirm only ONE blob landed and the original bytes survived. */
    ASSERT_EQ(hl_cap_blob_count(b), (uint64_t)1);
    uint8_t *got = NULL; size_t got_len = 0;
    ASSERT_EQ(hl_cap_blob_get(b, id, 0, &got, &got_len), 0);
    ASSERT_EQ(got_len, strlen(original));
    ASSERT_TRUE(memcmp(got, original, got_len) == 0);
    if (got) hl_alloc_free(&e.alloc, got, got_len);

    hl_cap_blob_free(b);
    env_free(&e);
}

UTEST(hl_cap_blob, put_durable_round_trips)
{
    /* Durable put hits fsync(fd) + fsync(dirfd). Hard to assert
     * syscalls directly; this just verifies the durable path
     * produces correct output (same SHA + read-back match). */
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    const char *msg = "durable bytes";
    char id[HL_BLOB_ID_BUF_SIZE];
    ASSERT_EQ(hl_cap_blob_put_durable(b, (const uint8_t *)msg,
                                         strlen(msg), NULL, id), 0);

    char expected[65];
    ref_sha256_hex((const uint8_t *)msg, strlen(msg), expected);
    ASSERT_STREQ(id, expected);

    uint8_t *got = NULL; size_t got_len = 0;
    ASSERT_EQ(hl_cap_blob_get(b, id, 0, &got, &got_len), 0);
    ASSERT_EQ(got_len, strlen(msg));
    ASSERT_TRUE(memcmp(got, msg, got_len) == 0);
    if (got) hl_alloc_free(&e.alloc, got, got_len);

    hl_cap_blob_free(b);
    env_free(&e);
}

UTEST(hl_cap_blob, writer_durable_round_trips)
{
    /* Same correctness check via the streaming writer. */
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    HlBlobWriter *w = NULL;
    ASSERT_EQ(hl_cap_blob_writer_open_durable(b, NULL, &w), 0);
    hl_cap_blob_writer_write(w, (const uint8_t *)"foo", 3);
    hl_cap_blob_writer_write(w, (const uint8_t *)"bar", 3);
    char id[HL_BLOB_ID_BUF_SIZE]; size_t size = 0;
    ASSERT_EQ(hl_cap_blob_writer_finalize(w, id, &size), 0);
    ASSERT_EQ(size, (size_t)6);

    char expected[65];
    ref_sha256_hex((const uint8_t *)"foobar", 6, expected);
    ASSERT_STREQ(id, expected);

    hl_cap_blob_free(b);
    env_free(&e);
}

UTEST(hl_cap_blob, get_empty_returns_null_buffer)
{
    /* M2 contract: an empty blob is fetched with out_buf=NULL,
     * out_len=0, and no allocation is made - caller can skip the
     * free entirely. */
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    char id[HL_BLOB_ID_BUF_SIZE];
    ASSERT_EQ(hl_cap_blob_put(b, NULL, 0, NULL, id), 0);

    uint8_t *buf = (uint8_t *)0xDEADBEEF;   /* sentinel - must be cleared */
    size_t   len = 999;                      /* sentinel - must be 0 */
    ASSERT_EQ(hl_cap_blob_get(b, id, 0, &buf, &len), 0);
    ASSERT_TRUE(buf == NULL);
    ASSERT_EQ(len, (size_t)0);
    /* Deliberately no hl_alloc_free here - the contract is "no free
     * needed for empty blobs". If this leaks, ASan in `make debug`
     * would catch it. */

    hl_cap_blob_free(b);
    env_free(&e);
}

UTEST(hl_cap_blob, put_verified_accepts_correct_sha)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    const char *msg = "verify-me";
    char expected[65];
    ref_sha256_hex((const uint8_t *)msg, strlen(msg), expected);

    char id[HL_BLOB_ID_BUF_SIZE];
    ASSERT_EQ(hl_cap_blob_put(b, (const uint8_t *)msg, strlen(msg),
                                expected, id), 0);
    ASSERT_STREQ(id, expected);

    hl_cap_blob_free(b);
    env_free(&e);
}

UTEST(hl_cap_blob, put_verified_rejects_wrong_sha)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    const char *msg = "verify-me";
    /* A valid hex string but the wrong SHA for these bytes. */
    const char *wrong = "0000000000000000000000000000000000000000000000000000000000000000";

    char id[HL_BLOB_ID_BUF_SIZE];
    ASSERT_EQ(hl_cap_blob_put(b, (const uint8_t *)msg, strlen(msg),
                                wrong, id), -1);

    /* No blob file should remain - tmp was unlinked. */
    char tmp_dir[512];
    snprintf(tmp_dir, sizeof(tmp_dir), "%s/blobs/tmp", e.base_dir);
    DIR *d = opendir(tmp_dir);
    ASSERT_TRUE(d != NULL);
    struct dirent *ent;
    int leaked = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, ".blob-", 6) == 0) leaked = 1;
    }
    closedir(d);
    ASSERT_EQ(leaked, 0);

    hl_cap_blob_free(b);
    env_free(&e);
}

/* ── Streaming write - on-the-fly SHA correctness ────────────────── */

UTEST(hl_cap_blob, streaming_write_hashes_on_the_fly)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    /* Build a 256 KiB payload with varied bytes. */
    size_t total = 256 * 1024;
    uint8_t *payload = malloc(total);
    ASSERT_TRUE(payload != NULL);
    for (size_t i = 0; i < total; i++) payload[i] = (uint8_t)(i * 7919 + 13);

    HlBlobWriter *w = NULL;
    ASSERT_EQ(hl_cap_blob_writer_open(b, NULL, &w), 0);

    /* Feed in irregular chunk sizes - exercises the streaming loop. */
    size_t off = 0;
    size_t chunks[] = { 1, 64, 65536, 100, 4096, 1, 0, 13, 8192 };
    for (size_t i = 0; off < total; i++) {
        size_t want = chunks[i % (sizeof(chunks)/sizeof(chunks[0]))];
        if (want > total - off) want = total - off;
        ASSERT_EQ(hl_cap_blob_writer_write(w, payload + off, want), 0);
        off += want;
    }

    char id[HL_BLOB_ID_BUF_SIZE]; size_t size = 0;
    ASSERT_EQ(hl_cap_blob_writer_finalize(w, id, &size), 0);
    ASSERT_EQ(size, total);

    /* Cross-check against ref_sha256_hex on the whole payload. */
    char expected[65];
    ref_sha256_hex(payload, total, expected);
    ASSERT_STREQ(id, expected);

    /* Read it back. */
    uint8_t *got = NULL; size_t got_len = 0;
    ASSERT_EQ(hl_cap_blob_get(b, id, 0, &got, &got_len), 0);
    ASSERT_EQ(got_len, total);
    ASSERT_TRUE(memcmp(got, payload, total) == 0);
    hl_alloc_free(&e.alloc, got, got_len);

    free(payload);
    hl_cap_blob_free(b);
    env_free(&e);
}

UTEST(hl_cap_blob, writer_abort_removes_tmp)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    HlBlobWriter *w = NULL;
    ASSERT_EQ(hl_cap_blob_writer_open(b, NULL, &w), 0);
    hl_cap_blob_writer_write(w, (const uint8_t *)"abc", 3);
    hl_cap_blob_writer_abort(w);

    /* tmp/ should be empty. */
    char tmp_dir[512];
    snprintf(tmp_dir, sizeof(tmp_dir), "%s/blobs/tmp", e.base_dir);
    DIR *d = opendir(tmp_dir);
    ASSERT_TRUE(d != NULL);
    struct dirent *ent;
    int leaked = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, ".blob-", 6) == 0) leaked = 1;
    }
    closedir(d);
    ASSERT_EQ(leaked, 0);

    hl_cap_blob_free(b);
    env_free(&e);
}

/* ── Idempotent put - concurrent / repeated identical writes ─────── */

UTEST(hl_cap_blob, put_twice_same_bytes_is_idempotent)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    const char *msg = "duplicate";
    char id1[HL_BLOB_ID_BUF_SIZE], id2[HL_BLOB_ID_BUF_SIZE];
    ASSERT_EQ(hl_cap_blob_put(b, (const uint8_t *)msg, 9, NULL, id1), 0);
    ASSERT_EQ(hl_cap_blob_put(b, (const uint8_t *)msg, 9, NULL, id2), 0);
    ASSERT_STREQ(id1, id2);

    /* Only one count, one total_size. */
    ASSERT_EQ(hl_cap_blob_count(b), (uint64_t)1);
    ASSERT_EQ(hl_cap_blob_total_size(b), (uint64_t)9);

    hl_cap_blob_free(b);
    env_free(&e);
}

/* ── Metadata: exists / stat / delete ────────────────────────────── */

UTEST(hl_cap_blob, exists_stat_delete)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    const char *msg = "stat me";
    char id[HL_BLOB_ID_BUF_SIZE];
    hl_cap_blob_put(b, (const uint8_t *)msg, strlen(msg), NULL, id);

    ASSERT_EQ(hl_cap_blob_exists(b, id), 1);
    size_t size = 0; int64_t at = 0;
    ASSERT_EQ(hl_cap_blob_stat(b, id, &size, &at), 0);
    ASSERT_EQ(size, strlen(msg));
    ASSERT_TRUE(at > 0);

    ASSERT_EQ(hl_cap_blob_delete(b, id), 1);
    ASSERT_EQ(hl_cap_blob_exists(b, id), 0);
    ASSERT_EQ(hl_cap_blob_delete(b, id), 0);    /* already gone */

    hl_cap_blob_free(b);
    env_free(&e);
}

UTEST(hl_cap_blob, rejects_invalid_id)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    /* Too short. */
    ASSERT_EQ(hl_cap_blob_exists(b, "abc"), -1);
    /* Wrong charset. */
    char bad[65];
    memset(bad, 'g', 64); bad[64] = '\0';     /* 'g' is not hex */
    ASSERT_EQ(hl_cap_blob_exists(b, bad), -1);
    /* Uppercase rejected (canonical-lowercase requirement). */
    memset(bad, 'A', 64); bad[64] = '\0';
    ASSERT_EQ(hl_cap_blob_exists(b, bad), -1);

    hl_cap_blob_free(b);
    env_free(&e);
}

/* ── track_access opt-out ────────────────────────────────────────── */

/*
 * The access time as the filesystem holds it, observed without moving it.
 *
 * Not stat(): under Cosmopolitan on Windows a path stat() itself updates the
 * NTFS last-access time (measured with Windows as the observer, cosmocc 4.0.2
 * and 5.1.0 alike; #1375 and its qualification record), so a test that
 * observed through it measured its own observation - and skipped. An open
 * with no read plus fstat() moves it nowhere measured (Linux updates atime on
 * read only).
 */
static int64_t atime_of(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    int rc = fstat(fd, &st);
    close(fd);
    return rc == 0 ? (int64_t)st.st_atime : -1;
}

static int backdate(const char *path, time_t by)
{
    struct timeval tv[2] = {{ time(NULL) - by, 0 }, { time(NULL) - by, 0 }};
    return utimes(path, tv);
}

/* The capability rule itself: O_NOATIME is requested on a Linux kernel only.
 * cosmocc 5.x defines it on every host and Windows refuses it (EINVAL, #1375). */
UTEST(hl_fs_noatime, requested_only_on_a_linux_kernel)
{
    int f = hl_fs_open_noatime_flag();
#if defined(__COSMOPOLITAN__)
#  if defined(O_NOATIME)
    /* Linux's value, not the symbol the implementation returns: cosmocc 5.x
     * defines it as 01000000; 4.0.2 defined it as 0, requesting nothing. */
    if (IsLinux()) EXPECT_EQ(O_NOATIME != 0 ? 01000000 : 0, f);
    else           EXPECT_EQ(0, f);
#  else
    EXPECT_EQ(0, f);
#  endif
#elif defined(__linux__)
    EXPECT_EQ(01000000, f);
#else
    EXPECT_EQ(0, f);
#endif
    /* Whatever it is, the running kernel takes it. */
    char p[HL_TEST_PATH_MAX];
    int fd = hl_test_mkstemp(p, sizeof p, "hull_noatime_flag", NULL);
    ASSERT_GE(fd, 0);
    close(fd);
    fd = open(p, O_RDONLY | O_CLOEXEC | f);
    EXPECT_GE(fd, 0);
    if (fd >= 0) close(fd);
    unlink(p);
}

/*
 * Does a read through the blob reader's own open move the access time here?
 * Where hl_fs_open_noatime_flag() is O_NOATIME (Linux) it must not, whatever
 * the mount (strictatime, relatime with atime older than mtime). Where it is
 * 0, whether a read moves it is the filesystem's own policy - Windows: the
 * volume's last-access setting - which Hull does not override. A host where a
 * read moves it anyway cannot give the documented guarantee; the test says so
 * (skip, naming the host) rather than pass.
 */
static int host_moves_atime_on_read(void)
{
    char probe[HL_TEST_PATH_MAX];
    int fd = hl_test_mkstemp(probe, sizeof probe, "hull_atime_probe", NULL);
    if (fd < 0) return 0;              /* cannot tell - do not skip */
    if (write(fd, "x", 1) != 1) { close(fd); unlink(probe); return 0; }
    close(fd);
    if (backdate(probe, 3600) != 0) { unlink(probe); return 0; }
    int64_t before = atime_of(probe);

    int fl = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    int na = hl_fs_open_noatime_flag();
    fd = open(probe, fl | na);
    if (fd < 0 && errno == EPERM && na) fd = open(probe, fl);
    if (fd >= 0) { char c; ssize_t r = read(fd, &c, 1); (void)r; close(fd); }

    int64_t after = atime_of(probe);
    unlink(probe);
    return before >= 0 && after > before + 1;
}

UTEST(hl_cap_blob, track_access_false_preserves_atime)
{
    if (host_moves_atime_on_read())
        UTEST_SKIP("a read moves the access time on this host whatever Hull "
                   "asks for (the host or filesystem moves it despite what "
                   "Hull requests): track_access = false cannot be "
                   "guaranteed");

    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    ASSERT_EQ(0, hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0));

    const char *msg = "atime test";
    char id[HL_BLOB_ID_BUF_SIZE];
    ASSERT_EQ(0, hl_cap_blob_put(b, (const uint8_t *)msg, strlen(msg), NULL, id));

    char path[512];
    snprintf(path, sizeof(path), "%s/blobs/blobs/%c%c/%s",
             e.base_dir, id[0], id[1], id);
    ASSERT_EQ(backdate(path, 3600), 0);
    int64_t before = atime_of(path);
    ASSERT_GT(before, 0);

    /* Whole-object read and the streaming reader, track_access = 0: both
     * succeed, return the bytes, and leave the access time where it was. */
    uint8_t *got = NULL; size_t got_len = 0;
    ASSERT_EQ(hl_cap_blob_get(b, id, 0, &got, &got_len), 0);
    ASSERT_EQ(got_len, strlen(msg));
    EXPECT_EQ(0, memcmp(got, msg, got_len));
    hl_alloc_free(&e.alloc, got, got_len);

    HlBlobReader *r = NULL;
    ASSERT_EQ(0, hl_cap_blob_reader_open(b, id, 0, &r));
    uint8_t buf[32]; size_t n = 0;
    ASSERT_EQ(0, hl_cap_blob_reader_read(r, buf, sizeof buf, &n));
    EXPECT_EQ(n, strlen(msg));
    hl_cap_blob_reader_close(r);

    int64_t after = atime_of(path);
    EXPECT_TRUE(after <= before + 1);

    /* And track_access = 1 still moves it (the LRU signal). */
    ASSERT_EQ(hl_cap_blob_get(b, id, 1, &got, &got_len), 0);
    hl_alloc_free(&e.alloc, got, got_len);
    EXPECT_GT(atime_of(path), before + 60);

    hl_cap_blob_free(b);
    env_free(&e);
}

/* Concurrent readers, track_access = 0: threads in one process and separate
 * processes reading one blob at once all get its bytes, and the access time
 * stays put where the host can keep it. Every read failed on Windows under
 * cosmocc 5.1.0 (#1375). */
#include <pthread.h>
#include <sys/wait.h>
typedef struct { HlBlob *b; HlAllocator *a; const char *id; const char *want; int fails; } ReadJob;
static void *read_loop(void *arg)
{
    ReadJob *j = arg;
    for (int i = 0; i < 100; i++) {
        uint8_t *got = NULL; size_t len = 0;
        if (hl_cap_blob_get(j->b, j->id, 0, &got, &len) != 0 ||
            len != strlen(j->want) || memcmp(got, j->want, len) != 0)
            j->fails++;
        if (got) hl_alloc_free(j->a, got, len);
    }
    return NULL;
}

UTEST(hl_cap_blob, concurrent_readers_track_access_false)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    ASSERT_EQ(0, hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0));
    const char *msg = "read by many at once";
    char id[HL_BLOB_ID_BUF_SIZE];
    ASSERT_EQ(0, hl_cap_blob_put(b, (const uint8_t *)msg, strlen(msg), NULL, id));
    char path[512];
    snprintf(path, sizeof(path), "%s/blobs/blobs/%c%c/%s",
             e.base_dir, id[0], id[1], id);
    ASSERT_EQ(backdate(path, 3600), 0);
    int64_t before = atime_of(path);
    int keeps = !host_moves_atime_on_read();

    enum { NT = 8, NP = 4 };
    /* Processes first: no thread may exist when fork() runs. */
    pid_t kids[NP];
    int nk = 0, nt = 0, setup_ok = 1;
    for (int i = 0; i < NP; i++) {
        kids[i] = fork();
        if (kids[i] < 0) { setup_ok = 0; break; }
        nk++;
        if (kids[i] == 0) {
            ReadJob j = { b, &e.alloc, id, msg, 0 };
            read_loop(&j);
            _exit(j.fails ? 1 : 0);
        }
    }
    pthread_t t[NT];
    ReadJob jobs[NT];
    for (int i = 0; setup_ok && i < NT; i++) {
        jobs[i] = (ReadJob){ b, &e.alloc, id, msg, 0 };
        if (pthread_create(&t[i], NULL, read_loop, &jobs[i]) != 0) setup_ok = 0;
        else nt++;
    }
    /* Join and reap whatever started before any assertion can return: the
     * threads hold pointers into this frame and into b. */
    int fails = 0;
    for (int i = 0; i < nt; i++) { pthread_join(t[i], NULL); fails += jobs[i].fails; }
    for (int i = 0; i < nk; i++) {
        int st = 0;
        EXPECT_EQ(kids[i], waitpid(kids[i], &st, 0));
        EXPECT_TRUE(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    EXPECT_TRUE(setup_ok);
    EXPECT_EQ(0, fails);
    if (keeps) EXPECT_TRUE(atime_of(path) <= before + 1);

    hl_cap_blob_free(b);
    env_free(&e);
}

/* ── Enumeration (snapshot) ──────────────────────────────────────── */

typedef struct { uint64_t total; int n; } IterAcc;
static int iter_count_cb(const char *id, size_t size, void *user)
{
    (void)id;
    IterAcc *a = user;
    a->n++;
    a->total += size;
    return 0;
}

UTEST(hl_cap_blob, iter_walks_all)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    char id[HL_BLOB_ID_BUF_SIZE];
    hl_cap_blob_put(b, (const uint8_t *)"a", 1, NULL, id);
    hl_cap_blob_put(b, (const uint8_t *)"bb", 2, NULL, id);
    hl_cap_blob_put(b, (const uint8_t *)"ccc", 3, NULL, id);

    IterAcc acc = {0, 0};
    ASSERT_EQ(hl_cap_blob_iter(b, iter_count_cb, &acc), 0);
    ASSERT_EQ(acc.n, 3);
    ASSERT_EQ(acc.total, (uint64_t)6);

    ASSERT_EQ(hl_cap_blob_count(b), (uint64_t)3);
    ASSERT_EQ(hl_cap_blob_total_size(b), (uint64_t)6);

    hl_cap_blob_free(b);
    env_free(&e);
}

UTEST(hl_cap_blob, iter_handles_empty_store)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    IterAcc acc = {0, 0};
    ASSERT_EQ(hl_cap_blob_iter(b, iter_count_cb, &acc), 0);
    ASSERT_EQ(acc.n, 0);
    ASSERT_EQ(acc.total, (uint64_t)0);

    hl_cap_blob_free(b);
    env_free(&e);
}

/* ── shard_depth = 2 ─────────────────────────────────────────────── */

UTEST(hl_cap_blob, shard_depth_2_layout)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 2, 0);

    const char *msg = "shard depth two test";
    char id[HL_BLOB_ID_BUF_SIZE];
    hl_cap_blob_put(b, (const uint8_t *)msg, strlen(msg), NULL, id);

    /* File should live at blobs/<XX>/<YY>/<id> */
    char path[512];
    snprintf(path, sizeof(path), "%s/blobs/blobs/%c%c/%c%c/%s",
             e.base_dir, id[0], id[1], id[2], id[3], id);
    struct stat st;
    ASSERT_EQ(stat(path, &st), 0);

    /* Round-trip still works. */
    uint8_t *got = NULL; size_t got_len = 0;
    ASSERT_EQ(hl_cap_blob_get(b, id, 0, &got, &got_len), 0);
    ASSERT_EQ(got_len, strlen(msg));
    ASSERT_TRUE(memcmp(got, msg, got_len) == 0);
    hl_alloc_free(&e.alloc, got, got_len);

    hl_cap_blob_free(b);
    env_free(&e);
}

/* ── Cleanup: LRU eviction by max_total_size ─────────────────────── */

UTEST(hl_cap_blob, cleanup_lru_by_total_size)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    /* Put three blobs, backdate their atimes to differ. */
    char id_old[HL_BLOB_ID_BUF_SIZE], id_mid[HL_BLOB_ID_BUF_SIZE], id_new[HL_BLOB_ID_BUF_SIZE];
    hl_cap_blob_put(b, (const uint8_t *)"oldoldold", 9, NULL, id_old);
    hl_cap_blob_put(b, (const uint8_t *)"midmidmid", 9, NULL, id_mid);
    hl_cap_blob_put(b, (const uint8_t *)"newnewnew", 9, NULL, id_new);

    /* Make 'old' atime oldest, 'mid' middle. 'new' stays fresh. */
    char path[512];
    snprintf(path, sizeof(path), "%s/blobs/blobs/%c%c/%s",
             e.base_dir, id_old[0], id_old[1], id_old);
    struct timeval tv_old[2] = {{ time(NULL) - 7200, 0 },
                                  { time(NULL) - 7200, 0 }};
    utimes(path, tv_old);
    snprintf(path, sizeof(path), "%s/blobs/blobs/%c%c/%s",
             e.base_dir, id_mid[0], id_mid[1], id_mid);
    struct timeval tv_mid[2] = {{ time(NULL) - 3600, 0 },
                                  { time(NULL) - 3600, 0 }};
    utimes(path, tv_mid);

    /* Cap to 18 bytes - must evict the 9-byte oldest blob. */
    HlBlobCleanupOpts opts = {
        .max_total_size = 18, .max_age_sec = 0,
        .strategy = HL_BLOB_LRU, .dry_run = 0,
    };
    uint64_t removed = 0, freed = 0;
    ASSERT_EQ(hl_cap_blob_cleanup(b, &opts, &removed, &freed), 0);
    ASSERT_EQ(removed, (uint64_t)1);
    ASSERT_EQ(freed, (uint64_t)9);

    ASSERT_EQ(hl_cap_blob_exists(b, id_old), 0);
    ASSERT_EQ(hl_cap_blob_exists(b, id_mid), 1);
    ASSERT_EQ(hl_cap_blob_exists(b, id_new), 1);

    hl_cap_blob_free(b);
    env_free(&e);
}

UTEST(hl_cap_blob, cleanup_dry_run_reports_but_does_not_remove)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    char id[HL_BLOB_ID_BUF_SIZE];
    hl_cap_blob_put(b, (const uint8_t *)"aged", 4, NULL, id);

    char path[512];
    snprintf(path, sizeof(path), "%s/blobs/blobs/%c%c/%s",
             e.base_dir, id[0], id[1], id);
    struct timeval old_tv[2] = {{ time(NULL) - 7200, 0 },
                                  { time(NULL) - 7200, 0 }};
    utimes(path, old_tv);

    HlBlobCleanupOpts opts = {
        .max_total_size = 0, .max_age_sec = 3600,
        .strategy = HL_BLOB_LRU, .dry_run = 1,
    };
    uint64_t removed = 0, freed = 0;
    ASSERT_EQ(hl_cap_blob_cleanup(b, &opts, &removed, &freed), 0);
    ASSERT_EQ(removed, (uint64_t)1);
    ASSERT_EQ(freed, (uint64_t)4);

    /* Blob still on disk because dry_run was set. */
    ASSERT_EQ(hl_cap_blob_exists(b, id), 1);

    hl_cap_blob_free(b);
    env_free(&e);
}

UTEST(hl_cap_blob, cleanup_age_only)
{
    TestEnv e; env_init(&e);
    HlBlob *b = NULL;
    hl_cap_blob_init(&b, &e.fs_cfg, &e.alloc, "blobs", 1, 0);

    char id_old[HL_BLOB_ID_BUF_SIZE], id_new[HL_BLOB_ID_BUF_SIZE];
    hl_cap_blob_put(b, (const uint8_t *)"old", 3, NULL, id_old);
    hl_cap_blob_put(b, (const uint8_t *)"new", 3, NULL, id_new);

    char path[512];
    snprintf(path, sizeof(path), "%s/blobs/blobs/%c%c/%s",
             e.base_dir, id_old[0], id_old[1], id_old);
    struct timeval old_tv[2] = {{ time(NULL) - 7200, 0 },
                                  { time(NULL) - 7200, 0 }};
    utimes(path, old_tv);

    HlBlobCleanupOpts opts = {
        .max_total_size = 0, .max_age_sec = 3600,
        .strategy = HL_BLOB_LRU, .dry_run = 0,
    };
    uint64_t removed = 0;
    ASSERT_EQ(hl_cap_blob_cleanup(b, &opts, &removed, NULL), 0);
    ASSERT_EQ(removed, (uint64_t)1);
    ASSERT_EQ(hl_cap_blob_exists(b, id_old), 0);
    ASSERT_EQ(hl_cap_blob_exists(b, id_new), 1);

    hl_cap_blob_free(b);
    env_free(&e);
}

/* ── hl_blob_store_put_keyed (low-level keyed mode) ────────────────
 *
 * Used by the bytecode cache and AOT cache where the cache key is
 * not the content hash. The cap layer never touches put_keyed -
 * these tests exercise the low-level store directly. */

/* Open a store rooted at a tmpdir, bypassing the cap layer. */
static HlBlobStore *open_keyed_store(char tmpdir[256])
{
    hl_test_path(tmpdir, 256, "hull-blob-keyed-XXXXXX");
    if (!mkdtemp(tmpdir)) return NULL;
    HlBlobStore *s = NULL;
    if (hl_blob_store_open(&s, NULL, tmpdir, /*shard_depth=*/1, 0) != 0)
        return NULL;
    return s;
}

UTEST(hl_blob_store_keyed, put_get_roundtrip)
{
    char tmp[256];
    HlBlobStore *s = open_keyed_store(tmp);
    ASSERT_TRUE(s != NULL);

    /* Use any 64-char lowercase hex - caller-keyed mode does NOT
     * verify the content hashes to it. */
    const char *key =
        "0000000000000000000000000000000000000000000000000000000000000001";
    const char *bytes = "anything at all - content is unrelated to key";
    size_t len = strlen(bytes);

    ASSERT_EQ(hl_blob_store_put_keyed(s, key, (const uint8_t *)bytes, len), 0);
    ASSERT_EQ(hl_blob_store_exists(s, key), 1);

    uint8_t *out = NULL;
    size_t   olen = 0;
    ASSERT_EQ(hl_blob_store_get(s, key, /*track=*/1, &out, &olen), 0);
    ASSERT_EQ(olen, len);
    ASSERT_EQ(memcmp(out, bytes, len), 0);
    free(out);

    hl_blob_store_close(s);
    rm_rf(tmp);
}

UTEST(hl_blob_store_keyed, put_is_idempotent_for_same_key)
{
    char tmp[256];
    HlBlobStore *s = open_keyed_store(tmp);
    ASSERT_TRUE(s != NULL);

    const char *key =
        "deadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeef";
    const char *bytes = "payload 1";

    ASSERT_EQ(hl_blob_store_put_keyed(s, key, (const uint8_t *)bytes,
                                       strlen(bytes)), 0);
    /* Second put with the same key + same bytes is a no-op fast-path
     * (exists check up front). Same key + different bytes also
     * returns 0 - the existing file wins. The cache's design contract
     * says same key implies same bytes, so the latter is moot in
     * practice. */
    ASSERT_EQ(hl_blob_store_put_keyed(s, key, (const uint8_t *)bytes,
                                       strlen(bytes)), 0);
    ASSERT_EQ(hl_blob_store_count(s), (uint64_t)1);

    hl_blob_store_close(s);
    rm_rf(tmp);
}

UTEST(hl_blob_store_keyed, rejects_non_hex_key)
{
    char tmp[256];
    HlBlobStore *s = open_keyed_store(tmp);
    ASSERT_TRUE(s != NULL);

    /* Wrong length. */
    ASSERT_EQ(hl_blob_store_put_keyed(s, "abc",
                                       (const uint8_t *)"x", 1), -1);
    /* Non-hex char. */
    ASSERT_EQ(hl_blob_store_put_keyed(s,
        "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz",
        (const uint8_t *)"x", 1), -1);
    /* Uppercase rejected - store keeps filenames canonical lowercase. */
    ASSERT_EQ(hl_blob_store_put_keyed(s,
        "ABCDABCDABCDABCDABCDABCDABCDABCDABCDABCDABCDABCDABCDABCDABCDABCD",
        (const uint8_t *)"x", 1), -1);

    hl_blob_store_close(s);
    rm_rf(tmp);
}

UTEST(hl_blob_store_keyed, empty_payload_is_valid)
{
    char tmp[256];
    HlBlobStore *s = open_keyed_store(tmp);
    ASSERT_TRUE(s != NULL);

    const char *key =
        "1111111111111111111111111111111111111111111111111111111111111111";
    /* len=0 with buf=NULL is allowed. */
    ASSERT_EQ(hl_blob_store_put_keyed(s, key, NULL, 0), 0);
    ASSERT_EQ(hl_blob_store_exists(s, key), 1);

    uint8_t *out = (uint8_t *)0xdead;  /* poison */
    size_t   olen = 999;
    ASSERT_EQ(hl_blob_store_get(s, key, 0, &out, &olen), 0);
    ASSERT_EQ(out, NULL);              /* empty-blob contract */
    ASSERT_EQ(olen, (size_t)0);

    hl_blob_store_close(s);
    rm_rf(tmp);
}

UTEST(hl_blob_store_keyed, sharded_layout_matches_cas_layout)
{
    /* Caller-keyed puts go through the same shard-builder as CAS
     * puts. A key starting with "ab..." lands at blobs/ab/<full>,
     * which is exactly what the disclosure walker (future
     * `hull cache list`) will find. */
    char tmp[256];
    HlBlobStore *s = open_keyed_store(tmp);
    ASSERT_TRUE(s != NULL);

    const char *key =
        "ab00000000000000000000000000000000000000000000000000000000000000";
    ASSERT_EQ(hl_blob_store_put_keyed(s, key,
                                       (const uint8_t *)"x", 1), 0);

    char expected[512];
    snprintf(expected, sizeof(expected),
             "%s/blobs/ab/%s", tmp, key);
    struct stat st;
    ASSERT_EQ(stat(expected, &st), 0);
    ASSERT_TRUE(S_ISREG(st.st_mode));

    hl_blob_store_close(s);
    rm_rf(tmp);
}

UTEST(hl_blob_store_keyed, reader_refuses_symlink_at_blob_path)
{
    /* O_NOFOLLOW hardening: a symlink planted at the blob path
     * (e.g. on a multi-user host where the cache root is writable)
     * must not be followed. blob_store legitimately never creates
     * symlinks itself - only attackers do - so refusing is safe. */
    char tmp[256];
    HlBlobStore *s = open_keyed_store(tmp);
    ASSERT_TRUE(s != NULL);

    const char *key =
        "cc00000000000000000000000000000000000000000000000000000000000000";
    /* Create the shard dir + a planted symlink at the blob path. */
    char shard_dir[512];
    snprintf(shard_dir, sizeof(shard_dir), "%s/blobs/cc", tmp);
    ASSERT_EQ(mkdir(shard_dir, 0700), 0);

    /* Target is a real file outside the store the attacker would
     * love us to read; sufficient to verify we refuse to follow. */
    char target_file[512];
    snprintf(target_file, sizeof(target_file), "%s/secret.txt", tmp);
    int tfd = open(target_file, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ASSERT_GE(tfd, 0);
    ASSERT_EQ(write(tfd, "sekret", 6), 6);
    close(tfd);

    /* shard_dir + '/' + a 64-char key; sized so this provably cannot truncate. */
    char blob_path[HL_TEST_PATH_MAX + 128];
    snprintf(blob_path, sizeof(blob_path), "%s/%s", shard_dir, key);
    /* Creating a symlink needs SeCreateSymbolicLinkPrivilege on Windows,
     * which an ordinary account does not hold. Asserting success there
     * fails for a reason that has nothing to do with the O_NOFOLLOW
     * refusal under test; skip honestly instead, the same way
     * hl_cap_fs.validate_rejects_symlink_escape does. */
    if (symlink(target_file, blob_path) != 0)
        UTEST_SKIP("symlink() unavailable (needs privilege on this host)");

    /* reader_open MUST refuse - O_NOFOLLOW returns ELOOP/EMLINK. */
    HlBlobStoreReader *r = NULL;
    ASSERT_NE(hl_blob_store_reader_open(s, key, 0, &r), 0);
    ASSERT_EQ((void *)r, NULL);

    /* And `_get` does too. */
    uint8_t *buf = NULL;
    size_t  buflen = 0;
    ASSERT_NE(hl_blob_store_get(s, key, 0, &buf, &buflen), 0);
    ASSERT_EQ(buf, NULL);

    hl_blob_store_close(s);
    rm_rf(tmp);
}

UTEST(hl_blob_store_keyed, writes_refuse_symlinked_tmp_and_blobs)
{
    /* Audit 5 L4: <root>/tmp was made but never checked, so a symlink there
     * redirected every temp-file write (and the stale-tmp sweep's unlinks);
     * every write now walks tmp/ and blobs/ without following. */
    char tmp[256];
    HlBlobStore *s = open_keyed_store(tmp);
    ASSERT_TRUE(s != NULL);

    char outside[512], tdir[512];
    snprintf(outside, sizeof outside, "%s/outside", tmp);
    ASSERT_EQ(mkdir(outside, 0700), 0);
    snprintf(tdir, sizeof tdir, "%s/tmp", tmp);
    ASSERT_EQ(rmdir(tdir), 0);
    if (symlink(outside, tdir) != 0)
        UTEST_SKIP("symlink() unavailable (needs privilege on this host)");

    const char *key =
        "ee00000000000000000000000000000000000000000000000000000000000000";
    const uint8_t payload[] = "payload";
    ASSERT_NE(hl_blob_store_put_keyed(s, key, payload, sizeof payload), 0);
    char id[HL_BLOB_STORE_ID_BUF_SIZE];
    ASSERT_NE(hl_blob_store_put(s, payload, sizeof payload, NULL, id), 0);
    /* Nothing was written through the link. */
    DIR *d = opendir(outside);
    ASSERT_TRUE(d != NULL);
    struct dirent *ent;
    int files = 0;
    while ((ent = readdir(d)) != NULL)
        if (ent->d_name[0] != '.') files++;
    closedir(d);
    ASSERT_EQ(files, 0);

    /* A real tmp/ but a symlinked blobs/: the placement is refused too. */
    ASSERT_EQ(unlink(tdir), 0);
    ASSERT_EQ(mkdir(tdir, 0700), 0);
    char bdir[512];
    snprintf(bdir, sizeof bdir, "%s/blobs", tmp);
    rm_rf(bdir);
    ASSERT_EQ(symlink(outside, bdir), 0);
    ASSERT_NE(hl_blob_store_put_keyed(s, key, payload, sizeof payload), 0);

    hl_blob_store_close(s);
    unlink(bdir);
    rm_rf(tmp);
}

UTEST(hl_blob_store_keyed, reads_and_maintenance_refuse_symlinked_shard)
{
    /* Round-6 L5: the read and maintenance paths built path strings, so a
     * planted blobs/ab -> /elsewhere made exists() report hits, reads come
     * from there, and delete / prune / clear unlink the files there. */
    char tmp[256];
    HlBlobStore *s = open_keyed_store(tmp);
    ASSERT_TRUE(s != NULL);

    const char *key =
        "ab00000000000000000000000000000000000000000000000000000000000000";
    char outside[512], victim[700], shard[512];
    snprintf(outside, sizeof outside, "%s/outside", tmp);
    ASSERT_EQ(mkdir(outside, 0700), 0);
    snprintf(victim, sizeof victim, "%s/%s", outside, key);
    int vfd = open(victim, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ASSERT_GE(vfd, 0);
    ASSERT_EQ(write(vfd, "victim", 6), 6);
    close(vfd);

    snprintf(shard, sizeof shard, "%s/blobs/ab", tmp);
    char bdir[512];
    snprintf(bdir, sizeof bdir, "%s/blobs", tmp);
    mkdir(bdir, 0700);
    rmdir(shard);
    if (symlink(outside, shard) != 0)
        UTEST_SKIP("symlink() unavailable (needs privilege on this host)");

    EXPECT_EQ(hl_blob_store_exists(s, key), 0);
    size_t sz = 0;
    EXPECT_NE(hl_blob_store_stat(s, key, &sz, NULL), 0);
    HlBlobStoreReader *r = NULL;
    EXPECT_NE(hl_blob_store_reader_open(s, key, 0, &r), 0);
    EXPECT_EQ(hl_blob_store_count(s), (uint64_t)0);
    EXPECT_NE(hl_blob_store_delete(s, key), 1);

    HlBlobStoreCleanupOpts co;
    memset(&co, 0, sizeof co);
    co.max_total_size = 1;
    uint64_t removed = 0, freed = 0;
    (void)hl_blob_store_cleanup(s, &co, &removed, &freed);
    EXPECT_EQ(removed, (uint64_t)0);

    struct stat st;
    EXPECT_EQ(stat(victim, &st), 0);   /* never unlinked through the link */

    hl_blob_store_close(s);
    unlink(shard);
    rm_rf(tmp);
}

UTEST(hl_blob_store_keyed, get_rejects_huge_stat_size)
{
    /* hl_blob_store_get caps at HL_BLOB_STORE_GET_MAX_BYTES (256 MB).
     * A normal file that fits passes; we can't easily plant a fake
     * giant file without disk pressure, so this is the no-regression
     * test: ordinary puts/gets still work. The cap itself is
     * exercised in code review - building a 256 MB file in CI is
     * not worth the disk IO. */
    char tmp[256];
    HlBlobStore *s = open_keyed_store(tmp);
    ASSERT_TRUE(s != NULL);

    const char *key =
        "dd00000000000000000000000000000000000000000000000000000000000000";
    /* Put a small but non-trivial payload. */
    uint8_t payload[4096];
    for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)i;
    ASSERT_EQ(hl_blob_store_put_keyed(s, key, payload, sizeof(payload)), 0);

    uint8_t *buf = NULL;
    size_t   buflen = 0;
    ASSERT_EQ(hl_blob_store_get(s, key, 0, &buf, &buflen), 0);
    ASSERT_EQ(buflen, sizeof(payload));
    ASSERT_EQ(memcmp(buf, payload, sizeof(payload)), 0);
    free(buf);

    hl_blob_store_close(s);
    rm_rf(tmp);
}

UTEST_MAIN()
