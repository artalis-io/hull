/*
 * test_self.c - cap/self.h: the process's own ids and the running
 * executable's SHA-256 (app.process / app.binary).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "utest.h"
#include "hull/cap/self.h"
#include "hull/cap/crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include "../test_tmpdir.h"

static void hex_of(const uint8_t d[32], char out[65])
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[2 * i] = hx[d[i] >> 4];
        out[2 * i + 1] = hx[d[i] & 15];
    }
    out[64] = '\0';
}

UTEST(self, ids_match_libc)
{
    HlSelfIds ids;
    ASSERT_EQ(0, hl_cap_self_ids(&ids));
    ASSERT_EQ((uint32_t)getuid(), ids.uid);
    ASSERT_EQ((uint32_t)geteuid(), ids.euid);
    ASSERT_EQ((uint32_t)getgid(), ids.gid);
    ASSERT_EQ((uint32_t)getegid(), ids.egid);
    gid_t g[HL_SELF_MAX_GROUPS];
    int n = getgroups(HL_SELF_MAX_GROUPS, g);
    if (n >= 0) {
        ASSERT_EQ((uint32_t)n, ids.ngroups);
        for (int i = 0; i < n; i++) ASSERT_EQ((uint32_t)g[i], ids.groups[i]);
    }
    ASSERT_EQ(-1, hl_cap_self_ids(NULL));
}

UTEST(self, version_is_set)
{
    const char *v = hl_cap_self_version();
    ASSERT_TRUE(v != NULL);
    ASSERT_TRUE(v[0] != '\0');
}

/* No descriptor (an app run from source never opens one): no hash. */
UTEST(self, no_descriptor_no_hash)
{
    hl_cap_self_binary_reset_for_test();
    char hex[65];
    ASSERT_EQ((uint64_t)0, hl_cap_self_binary_pending_bytes());
    ASSERT_EQ(-1, hl_cap_self_binary_sha256(hex));
    ASSERT_EQ(-1, hl_cap_self_binary_sha256(NULL));
    char p[256];
    hl_test_path(p, sizeof(p), "hull_self_missing_%d", (int)getpid());
    ASSERT_EQ(-1, hl_cap_self_binary_open_path_for_test(p));
    ASSERT_EQ(-1, hl_cap_self_binary_sha256(hex));
}

/* A known vector, then caching: the digest is of the file as it was at the
 * first call, and the descriptor is released after it. */
UTEST(self, known_vector_and_cached)
{
    char p[256];
    hl_test_path(p, sizeof(p), "hull_self_abc_%d", (int)getpid());
    FILE *f = fopen(p, "wb");
    ASSERT_TRUE(f != NULL);
    fputs("abc", f);
    fclose(f);
    ASSERT_EQ(0, hl_cap_self_binary_open_path_for_test(p));
    ASSERT_EQ((uint64_t)3, hl_cap_self_binary_pending_bytes());
    char hex[65];
    ASSERT_EQ(0, hl_cap_self_binary_sha256(hex));
    ASSERT_STREQ("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", hex);
    ASSERT_EQ((uint64_t)0, hl_cap_self_binary_pending_bytes());
    /* Changing the file after the first hash changes nothing. */
    f = fopen(p, "wb");
    ASSERT_TRUE(f != NULL);
    fputs("abcd", f);
    fclose(f);
    char again[65];
    ASSERT_EQ(0, hl_cap_self_binary_sha256(again));
    ASSERT_STREQ(hex, again);
    /* The open is idempotent once a digest is cached. */
    ASSERT_EQ(0, hl_cap_self_binary_open());
    ASSERT_EQ((uint64_t)0, hl_cap_self_binary_pending_bytes());
    unlink(p);
    hl_cap_self_binary_reset_for_test();
}

/* The descriptor names the inode opened, not the path: a file renamed over
 * the path after the open (an install) does not change the hash. */
UTEST(self, renamed_over_keeps_the_opened_file)
{
    char p[256], q[256];
    hl_test_path(p, sizeof(p), "hull_self_run_%d", (int)getpid());
    hl_test_path(q, sizeof(q), "hull_self_new_%d", (int)getpid());
    FILE *f = fopen(p, "wb"); ASSERT_TRUE(f != NULL); fputs("abc", f); fclose(f);
    f = fopen(q, "wb"); ASSERT_TRUE(f != NULL); fputs("new build", f); fclose(f);
    ASSERT_EQ(0, hl_cap_self_binary_open_path_for_test(p));
    ASSERT_EQ(0, rename(q, p));
    char hex[65];
    ASSERT_EQ(0, hl_cap_self_binary_sha256(hex));
    ASSERT_STREQ("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", hex);
    unlink(p);
    hl_cap_self_binary_reset_for_test();
}

/* A file larger than one read chunk hashes to the one-shot digest. */
UTEST(self, multi_chunk_matches_one_shot)
{
    char p[256];
    hl_test_path(p, sizeof(p), "hull_self_big_%d", (int)getpid());
    size_t n = 300000;
    unsigned char *buf = malloc(n);
    ASSERT_TRUE(buf != NULL);
    for (size_t i = 0; i < n; i++) buf[i] = (unsigned char)(i * 131u + 7u);
    FILE *f = fopen(p, "wb");
    ASSERT_TRUE(f != NULL);
    ASSERT_EQ(n, fwrite(buf, 1, n, f));
    fclose(f);
    uint8_t d[32];
    ASSERT_EQ(0, hl_cap_crypto_sha256(buf, n, d));
    free(buf);
    char want[65];
    hex_of(d, want);
    ASSERT_EQ(0, hl_cap_self_binary_open_path_for_test(p));
    ASSERT_EQ((uint64_t)n, hl_cap_self_binary_pending_bytes());
    char hex[65];
    ASSERT_EQ(0, hl_cap_self_binary_sha256(hex));
    ASSERT_STREQ(want, hex);
    unlink(p);
    hl_cap_self_binary_reset_for_test();
}

/* Only a regular file is held (a directory or a FIFO is refused). */
UTEST(self, refuses_non_regular)
{
    char p[256];
    hl_test_path(p, sizeof(p), "hull_self_dir_%d", (int)getpid());
    mkdir(p, 0700);
    ASSERT_EQ(-1, hl_cap_self_binary_open_path_for_test(p));
    rmdir(p);
    ASSERT_EQ((uint64_t)0, hl_cap_self_binary_pending_bytes());
}

/* The real open finds this test binary: a non-empty file. */
UTEST(self, opens_the_running_executable)
{
    hl_cap_self_binary_reset_for_test();
#if defined(__linux__) || defined(__APPLE__) || defined(__COSMOPOLITAN__)
    ASSERT_EQ(0, hl_cap_self_binary_open());
    ASSERT_TRUE(hl_cap_self_binary_pending_bytes() > 0);
    char hex[65];
    ASSERT_EQ(0, hl_cap_self_binary_sha256(hex));
    ASSERT_EQ((size_t)64, strlen(hex));
#endif
    hl_cap_self_binary_reset_for_test();
}

UTEST_MAIN()
