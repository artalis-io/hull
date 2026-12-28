/* FTW_DEPTH / FTW_PHYS are XSI extensions to nftw; on glibc they're
 * only declared when _XOPEN_SOURCE >= 500. macOS exposes them
 * unconditionally AND uses _XOPEN_SOURCE to gate Darwin extensions
 * the other way (defining it hides clock_gettime_nsec_np /
 * CLOCK_UPTIME_RAW that utest.h needs), so this define has to stay
 * Linux-only. */
#if defined(__linux__) && !defined(_XOPEN_SOURCE)
# define _XOPEN_SOURCE 700
#endif

/*
 * test_tools_install.c - Unit tests for the tool registry + path helpers.
 *
 * Covers the API in include/hull/tools_install.h:
 *   - hl_tools_registry() returns a NUL-terminated table with at least
 *     one entry (wamrc).
 *   - hl_tools_find() - present, absent, NULL inputs.
 *   - hl_tools_name_valid() - accepted chars, rejected escape attempts.
 *   - hl_tools_published_for() - known + unknown platforms.
 *   - hl_tools_asset_name() - composition + buffer overflow rejection.
 *   - hl_tools_install_path() - refuses traversal-bearing names.
 *   - hl_tools_dir() - creates ~/.hull/tools, idempotent.
 *   - hl_tools_lookup_path() - find an installed binary, miss when
 *     absent, prefer ~/.hull/tools/ over $PATH.
 *
 * The tests redirect HOME and PATH to a tempdir per fixture so a real
 * user environment is never touched.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "utest.h"
#include "hull/tools_install.h"
#include "hull/shared/host.h"
#include "hull/cap/tar.h"

#include <errno.h>
#include <ftw.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/wait.h>
#include "test_tmpdir.h"

/* ── Fixture: per-test sandbox under /tmp ───────────────────────────── */

struct tools_fixture {
    char tmpdir[PATH_MAX];          /* sandbox root */
    char saved_home[PATH_MAX];      /* original HOME, restored on teardown */
    char saved_userprofile[PATH_MAX]; /* original USERPROFILE (Windows home) */
    char saved_path[2048];          /* original PATH */
    int  had_home;
    int  had_userprofile;
    int  had_path;
};

static int rm_recursive_entry(const char *path, const struct stat *sb,
                              int typeflag, struct FTW *ftwbuf)
{
    (void)sb; (void)typeflag; (void)ftwbuf;
    return remove(path);
}

static int rm_recursive(const char *path)
{
    /* In-process recursive delete via nftw(FTW_DEPTH). Replaces
     * `system("rm -rf ...")` because Cosmopolitan's toybox rm
     * rejects `-r` ("rm: illegal option -- r"), and a missing
     * cleanup leaves the next mkdir hitting EEXIST and the rest
     * of the suite cascading-failing. POSIX nftw works on Linux,
     * macOS, and cosmo uniformly. Ignore ENOENT - missing-path
     * is the steady state we're trying to reach anyway. */
    if (nftw(path, rm_recursive_entry, 16, FTW_DEPTH | FTW_PHYS) != 0
        && errno != ENOENT) {
        return -1;
    }
    return 0;
}

UTEST_F_SETUP(tools_fixture) {
    hl_test_path(utest_fixture->tmpdir, sizeof(utest_fixture->tmpdir),
                 "hull-tools-test-%d", getpid());
    rm_recursive(utest_fixture->tmpdir);
    ASSERT_EQ(mkdir(utest_fixture->tmpdir, 0700), 0);

    const char *h = getenv("HOME");
    utest_fixture->had_home = h != NULL;
    if (h) snprintf(utest_fixture->saved_home, sizeof(utest_fixture->saved_home), "%s", h);
    setenv("HOME", utest_fixture->tmpdir, 1);

    /* Clear USERPROFILE (the Windows home fallback) so HOME is the sole driver
     * by default; tests that exercise the fallback set it explicitly. */
    const char *u = getenv("USERPROFILE");
    utest_fixture->had_userprofile = u != NULL;
    if (u) snprintf(utest_fixture->saved_userprofile, sizeof(utest_fixture->saved_userprofile), "%s", u);
    unsetenv("USERPROFILE");

    const char *p = getenv("PATH");
    utest_fixture->had_path = p != NULL;
    if (p) snprintf(utest_fixture->saved_path, sizeof(utest_fixture->saved_path), "%s", p);
    /* Empty PATH so step (3) of lookup is a no-op unless the test sets
     * its own - keeps tests hermetic. */
    setenv("PATH", "", 1);
}

UTEST_F_TEARDOWN(tools_fixture) {
    (void)utest_result;
    if (utest_fixture->had_home) setenv("HOME", utest_fixture->saved_home, 1);
    else                          unsetenv("HOME");
    if (utest_fixture->had_userprofile) setenv("USERPROFILE", utest_fixture->saved_userprofile, 1);
    else                                unsetenv("USERPROFILE");
    if (utest_fixture->had_path) setenv("PATH", utest_fixture->saved_path, 1);
    else                          unsetenv("PATH");
    rm_recursive(utest_fixture->tmpdir);
}

/* ── Registry ──────────────────────────────────────────────────────── */

UTEST(registry, sentinel_terminated) {
    const HlToolSpec *r = hl_tools_registry();
    ASSERT_TRUE(r != NULL);
    /* At least one real entry. */
    ASSERT_TRUE(r[0].name != NULL);
    /* Walk to sentinel without running forever. */
    int n = 0;
    for (const HlToolSpec *t = r; t->name; t++) {
        n++;
        ASSERT_TRUE(t->description != NULL);
        if (n > 64) break;  /* registry is small; fail loud if it isn't */
    }
    ASSERT_LT(n, 64);
}

UTEST(registry, wamrc_present_with_platform_publish_flags) {
    const HlToolSpec *spec = hl_tools_find("wamrc");
    ASSERT_TRUE(spec != NULL);
    /* Native binaries are published for the three native targets; cosmo
     * is intentionally skipped (LLVM doesn't fit). */
    ASSERT_EQ(spec->has_linux_x86_64, 1);
    ASSERT_EQ(spec->has_linux_aarch64, 1);
    ASSERT_EQ(spec->has_darwin_arm64, 1);
    ASSERT_EQ(spec->has_cosmo, 0);
}

UTEST(registry, find_unknown_returns_null) {
    ASSERT_TRUE(hl_tools_find("not-a-real-tool") == NULL);
    ASSERT_TRUE(hl_tools_find("") == NULL);
    ASSERT_TRUE(hl_tools_find(NULL) == NULL);
}

/* ── Name validation ──────────────────────────────────────────────── */

UTEST(name_valid, accepts_simple_identifiers) {
    ASSERT_EQ(hl_tools_name_valid("wamrc"), 1);
    ASSERT_EQ(hl_tools_name_valid("wgpu-native"), 1);
    ASSERT_EQ(hl_tools_name_valid("Some_Tool9"), 1);
    ASSERT_EQ(hl_tools_name_valid("a"), 1);  /* single char OK */
}

UTEST(name_valid, rejects_traversal_and_separators) {
    ASSERT_EQ(hl_tools_name_valid(""), 0);
    ASSERT_EQ(hl_tools_name_valid(NULL), 0);
    ASSERT_EQ(hl_tools_name_valid(".."), 0);
    ASSERT_EQ(hl_tools_name_valid("../etc/passwd"), 0);
    ASSERT_EQ(hl_tools_name_valid("/etc/passwd"), 0);
    ASSERT_EQ(hl_tools_name_valid("foo/bar"), 0);
    ASSERT_EQ(hl_tools_name_valid("foo bar"), 0);     /* space */
    ASSERT_EQ(hl_tools_name_valid("foo\nbar"), 0);    /* newline */
    ASSERT_EQ(hl_tools_name_valid("foo:bar"), 0);     /* PATH separator */
    ASSERT_EQ(hl_tools_name_valid("foo.bar"), 0);     /* dot - would shadow ext */
}

UTEST(name_valid, rejects_overlong) {
    char overlong[HL_TOOL_NAME_MAX + 8];
    memset(overlong, 'a', sizeof(overlong) - 1);
    overlong[sizeof(overlong) - 1] = '\0';
    ASSERT_EQ(hl_tools_name_valid(overlong), 0);
}

/* ── Platform / asset name ───────────────────────────────────────── */

UTEST(asset_name, composes_correctly) {
    const HlToolSpec *spec = hl_tools_find("wamrc");
    ASSERT_TRUE(spec != NULL);
    char out[128];
    ASSERT_EQ(hl_tools_asset_name(spec, "linux-x86_64", out, sizeof(out)), 0);
    ASSERT_STREQ(out, "hull-wamrc-linux-x86_64");
    ASSERT_EQ(hl_tools_asset_name(spec, "darwin-arm64", out, sizeof(out)), 0);
    ASSERT_STREQ(out, "hull-wamrc-darwin-arm64");
}

UTEST(asset_name, refuses_unpublished_platform) {
    const HlToolSpec *spec = hl_tools_find("wamrc");
    char out[128];
    /* wamrc is not published for cosmo. */
    ASSERT_EQ(hl_tools_asset_name(spec, "cosmo", out, sizeof(out)), -1);
}

UTEST(asset_name, refuses_unknown_platform) {
    const HlToolSpec *spec = hl_tools_find("wamrc");
    char out[128];
    ASSERT_EQ(hl_tools_asset_name(spec, "freebsd-riscv32", out, sizeof(out)), -1);
}

UTEST(asset_name, refuses_short_buffer) {
    const HlToolSpec *spec = hl_tools_find("wamrc");
    char tiny[4];
    ASSERT_EQ(hl_tools_asset_name(spec, "darwin-arm64", tiny, sizeof(tiny)), -1);
}

UTEST(published_for, null_safe) {
    ASSERT_EQ(hl_tools_published_for(NULL, "linux-x86_64"), 0);
    const HlToolSpec *spec = hl_tools_find("wamrc");
    ASSERT_EQ(hl_tools_published_for(spec, NULL), 0);
}

/* ── Directory creation ──────────────────────────────────────────── */

UTEST_F(tools_fixture, dir_creates_and_returns_trailing_slash) {
    (void)utest_fixture;
    char dir[PATH_MAX];
    ASSERT_EQ(hl_tools_dir(dir, sizeof(dir)), 0);
    /* ends with slash */
    size_t L = strlen(dir);
    ASSERT_GT(L, 0u);
    ASSERT_EQ(dir[L - 1], '/');

    /* Created on disk. */
    struct stat st;
    ASSERT_EQ(stat(dir, &st), 0);
    ASSERT_TRUE(S_ISDIR(st.st_mode));

    /* Mode masked by umask, but at least owner-readable/writable. */
    ASSERT_NE((st.st_mode & 0700), (mode_t)0);
}

UTEST_F(tools_fixture, dir_is_idempotent) {
    (void)utest_fixture;
    char a[PATH_MAX], b[PATH_MAX];
    ASSERT_EQ(hl_tools_dir(a, sizeof(a)), 0);
    ASSERT_EQ(hl_tools_dir(b, sizeof(b)), 0);
    ASSERT_STREQ(a, b);
}

/* Audit 20: the tools store, the code caches and their seal key took $HOME
 * as given, so a relative one (HOME=. in a unit file) put them under the
 * working directory - the app directory - where a cloned app could ship its
 * own. The home is hl_host_home's now: an absolute $HOME or $USERPROFILE, else
 * the password database's, never a relative path. */
UTEST_F(tools_fixture, relative_home_is_never_used) {
    (void)utest_fixture;
    char out[PATH_MAX];
    setenv("HOME", "relative-home", 1);
    unsetenv("USERPROFILE");
    if (hl_tools_install_path("cosmocc", out, sizeof(out)) == 0) {
        EXPECT_EQ(out[0], '/');              /* the password database's */
        EXPECT_TRUE(strncmp(out, "relative-home", 13) != 0);
    }   /* else no usable home at all (Windows): nothing resolved */
}

/* Spec item D: a cosmo hull on Windows has no $HOME; $USERPROFILE is the home
 * fallback, so tool paths still resolve. */
UTEST_F(tools_fixture, home_falls_back_to_userprofile) {
    char out[PATH_MAX];
    unsetenv("HOME");
    setenv("USERPROFILE", utest_fixture->tmpdir, 1);
    ASSERT_EQ(hl_tools_install_path("cosmocc", out, sizeof(out)), 0);
    char expect[PATH_MAX];
    snprintf(expect, sizeof(expect), "%s/.hull/tools/cosmocc", utest_fixture->tmpdir);
    ASSERT_STREQ(out, expect);
}

/* ── Install path ────────────────────────────────────────────────── */

UTEST_F(tools_fixture, install_path_composes) {
    char out[PATH_MAX];
    ASSERT_EQ(hl_tools_install_path("wamrc", out, sizeof(out)), 0);
    char expect[PATH_MAX];
    snprintf(expect, sizeof(expect), "%s/.hull/tools/wamrc", utest_fixture->tmpdir);
    ASSERT_STREQ(out, expect);
}

UTEST_F(tools_fixture, install_path_rejects_traversal) {
    (void)utest_fixture;
    char out[PATH_MAX];
    ASSERT_EQ(hl_tools_install_path("../etc/passwd", out, sizeof(out)), -1);
    ASSERT_EQ(hl_tools_install_path("foo/bar", out, sizeof(out)), -1);
    ASSERT_EQ(hl_tools_install_path("", out, sizeof(out)), -1);
}

/* ── Lookup ──────────────────────────────────────────────────────── */

/* Write an executable stub at `path`. Returns 0 on success. */
static int touch_exec(const char *path)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        /* Walk down and mkdir each component (cheap mkdir -p). */
        char acc[PATH_MAX] = "";
        if (dir[0] == '/') { acc[0] = '/'; acc[1] = '\0'; }
        char *t = dir;
        while (*t == '/') t++;
        char buf[PATH_MAX]; snprintf(buf, sizeof(buf), "%s", t);
        char *save = NULL;
        for (char *seg = strtok_r(buf, "/", &save); seg;
             seg = strtok_r(NULL, "/", &save)) {
            size_t L = strlen(acc);
            if (L > 0 && acc[L-1] != '/')
                snprintf(acc + L, sizeof(acc) - L, "/%s", seg);
            else
                snprintf(acc + L, sizeof(acc) - L, "%s", seg);
            mkdir(acc, 0755);
        }
    }
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    fputs("#!/bin/sh\nexit 0\n", f);
    fclose(f);
    return chmod(path, 0755);
}

UTEST_F(tools_fixture, lookup_misses_when_nothing_exists) {
    (void)utest_fixture;
    char out[PATH_MAX];
    ASSERT_EQ(hl_tools_lookup_path("wamrc", NULL, out, sizeof(out)), -1);
}

UTEST_F(tools_fixture, lookup_finds_canonical_install) {
    (void)utest_fixture;
    /* Place a stub at ~/.hull/tools/wamrc. */
    char dir[PATH_MAX];
    ASSERT_EQ(hl_tools_dir(dir, sizeof(dir)), 0);
    char target[PATH_MAX];
    snprintf(target, sizeof(target), "%swamrc", dir);
    ASSERT_EQ(touch_exec(target), 0);

    char out[PATH_MAX];
    ASSERT_EQ(hl_tools_lookup_path("wamrc", NULL, out, sizeof(out)), 0);
    ASSERT_STREQ(out, target);
}

UTEST_F(tools_fixture, lookup_follows_symlink_to_blob) {
    /* The post-§1.5.b-X-3 install layout: the canonical
     * ~/.hull/tools/<name> path is a symlink into the
     * ~/.hull/blobs/tools/blobs/<XX>/<sha>/ pool. Lookup must
     * accept the symlink transparently because access(X_OK)
     * follows symlinks by default. This test mocks that layout
     * without going through a real network install. */

    /* 1. Create the blob target - pretend `hull tools install`
     *    put it there via hl_blob_store_put_durable + chmod 0755. */
    char blob_dir[PATH_MAX];
    snprintf(blob_dir, sizeof(blob_dir),
             "%s/.hull/blobs/tools/blobs/ab", utest_fixture->tmpdir);
    /* mkdir -p: .hull/blobs/tools/blobs/ab */
    char step[PATH_MAX];
    snprintf(step, sizeof(step), "%s/.hull", utest_fixture->tmpdir);
    mkdir(step, 0755);
    snprintf(step, sizeof(step), "%s/.hull/blobs", utest_fixture->tmpdir);
    mkdir(step, 0755);
    snprintf(step, sizeof(step), "%s/.hull/blobs/tools", utest_fixture->tmpdir);
    mkdir(step, 0755);
    snprintf(step, sizeof(step), "%s/.hull/blobs/tools/blobs",
             utest_fixture->tmpdir);
    mkdir(step, 0755);
    ASSERT_EQ(mkdir(blob_dir, 0755), 0);

    char blob_path[PATH_MAX];
    snprintf(blob_path, sizeof(blob_path),
             "%s/ab1234567890abcdef1234567890abcdef1234567890abcdef"
             "1234567890ab12", blob_dir);
    ASSERT_EQ(touch_exec(blob_path), 0);

    /* 2. Plant the symlink at the canonical lookup path. */
    char dir[PATH_MAX];
    ASSERT_EQ(hl_tools_dir(dir, sizeof(dir)), 0);
    char link_path[PATH_MAX];
    snprintf(link_path, sizeof(link_path), "%swamrc", dir);
    ASSERT_EQ(symlink(blob_path, link_path), 0);

    /* 3. lookup_path finds it. access(X_OK) follows the symlink, so
     *    a 0755 blob target satisfies the check. The returned path
     *    is the symlink path (not the resolved blob path) - exec(2)
     *    callers transparently follow the link. */
    char out[PATH_MAX];
    ASSERT_EQ(hl_tools_lookup_path("wamrc", NULL, out, sizeof(out)), 0);
    ASSERT_STREQ(out, link_path);
}

UTEST_F(tools_fixture, lookup_finds_sibling_of_hull_exe) {
    /* No canonical install; place stub next to "hull". */
    char hull_dir[PATH_MAX];
    snprintf(hull_dir, sizeof(hull_dir), "%s/bin", utest_fixture->tmpdir);
    ASSERT_EQ(mkdir(hull_dir, 0755), 0);

    char hull_path[PATH_MAX];
    snprintf(hull_path, sizeof(hull_path), "%s/hull", hull_dir);
    ASSERT_EQ(touch_exec(hull_path), 0);

    char tool_path[PATH_MAX];
    snprintf(tool_path, sizeof(tool_path), "%s/wamrc", hull_dir);
    ASSERT_EQ(touch_exec(tool_path), 0);

    char out[PATH_MAX];
    ASSERT_EQ(hl_tools_lookup_path("wamrc", hull_path, out, sizeof(out)), 0);
    ASSERT_STREQ(out, tool_path);
}

UTEST_F(tools_fixture, lookup_finds_on_PATH) {
    char path_dir[PATH_MAX];
    snprintf(path_dir, sizeof(path_dir), "%s/path-stub", utest_fixture->tmpdir);
    ASSERT_EQ(mkdir(path_dir, 0755), 0);

    char tool_path[PATH_MAX];
    snprintf(tool_path, sizeof(tool_path), "%s/wamrc", path_dir);
    ASSERT_EQ(touch_exec(tool_path), 0);

    setenv("PATH", path_dir, 1);

    char out[PATH_MAX];
    ASSERT_EQ(hl_tools_lookup_path("wamrc", NULL, out, sizeof(out)), 0);
    ASSERT_STREQ(out, tool_path);
}

UTEST_F(tools_fixture, lookup_prefers_canonical_over_PATH) {
    /* Both ~/.hull/tools and PATH have a wamrc. Canonical must win. */
    char dir[PATH_MAX];
    ASSERT_EQ(hl_tools_dir(dir, sizeof(dir)), 0);
    char canonical[PATH_MAX];
    snprintf(canonical, sizeof(canonical), "%swamrc", dir);
    ASSERT_EQ(touch_exec(canonical), 0);

    char path_dir[PATH_MAX];
    snprintf(path_dir, sizeof(path_dir), "%s/path-stub", utest_fixture->tmpdir);
    ASSERT_EQ(mkdir(path_dir, 0755), 0);
    char path_tool[PATH_MAX];
    snprintf(path_tool, sizeof(path_tool), "%s/wamrc", path_dir);
    ASSERT_EQ(touch_exec(path_tool), 0);
    setenv("PATH", path_dir, 1);

    char out[PATH_MAX];
    ASSERT_EQ(hl_tools_lookup_path("wamrc", NULL, out, sizeof(out)), 0);
    ASSERT_STREQ(out, canonical);
}

UTEST_F(tools_fixture, lookup_rejects_invalid_name) {
    (void)utest_fixture;
    char out[PATH_MAX];
    ASSERT_EQ(hl_tools_lookup_path("../etc/passwd", NULL, out, sizeof(out)), -1);
    ASSERT_EQ(hl_tools_lookup_path("foo/bar", NULL, out, sizeof(out)), -1);
}

/* ── libc-musl bundle (.tar) registry tests ────────────────────────── */
/* The tar extraction core itself is covered by tests/hull/cap/test_tar.c;
 * here we only assert the registry classifies the floors as bundles and
 * that a bundle's asset name is the `.tar` form. */

UTEST(tools_bundle, registry_has_musl_floors) {
    const HlToolSpec *x = hl_tools_find("libc-musl-x86_64");
    const HlToolSpec *a = hl_tools_find("libc-musl-aarch64");
    ASSERT_NE(x, NULL);
    ASSERT_NE(a, NULL);
    ASSERT_TRUE(x->is_bundle);
    ASSERT_TRUE(a->is_bundle);
    ASSERT_TRUE(hl_tools_published_for(x, "linux-x86_64"));
    ASSERT_EQ(hl_tools_published_for(x, "linux-aarch64"), 0);  /* wrong arch */
    ASSERT_TRUE(hl_tools_published_for(a, "linux-aarch64"));
    ASSERT_EQ(hl_tools_published_for(a, "darwin-arm64"), 0);
}

UTEST(tools_bundle, asset_name_is_dot_tar) {
    char asset[128];
    ASSERT_EQ(hl_tools_asset_name(hl_tools_find("libc-musl-x86_64"),
                                  "linux-x86_64", asset, sizeof(asset)), 0);
    ASSERT_STREQ(asset, "hull-libc-musl-x86_64.tar");
    /* a binary tool keeps the per-platform form */
    ASSERT_EQ(hl_tools_asset_name(hl_tools_find("wamrc"),
                                  "linux-x86_64", asset, sizeof(asset)), 0);
    ASSERT_STREQ(asset, "hull-wamrc-linux-x86_64");
}

/* ── zig per-platform linker bundle ────────────────────────────────── */
/* (A standalone `lld` bundle is intentionally NOT registered - every binary
 * lld is dynamically linked against libLLVM, so it can't be bundled flat; see
 * the NOTE in tools_install.c's registry.) */

UTEST(tools_linker, registry_has_zig) {
    const HlToolSpec *zig = hl_tools_find("zig");
    ASSERT_NE(zig, NULL);
    ASSERT_TRUE(zig->is_bundle);
    ASSERT_TRUE(zig->bundle_per_platform);
    /* The exec driver inside the extracted dir (what lookup resolves). */
    ASSERT_STREQ(zig->bundle_entry, "zig");
    /* Published for all three native platforms, never cosmo. */
    ASSERT_TRUE(hl_tools_published_for(zig, "linux-x86_64"));
    ASSERT_TRUE(hl_tools_published_for(zig, "linux-aarch64"));
    ASSERT_TRUE(hl_tools_published_for(zig, "darwin-arm64"));
    ASSERT_EQ(hl_tools_published_for(zig, "cosmo"), 0);
    /* lld is not a registered tool. */
    ASSERT_EQ(hl_tools_find("lld"), NULL);
}

UTEST(tools_linker, per_platform_bundle_asset_names) {
    char asset[128];
    /* A per-platform bundle carries BOTH the platform suffix AND `.tar`. */
    ASSERT_EQ(hl_tools_asset_name(hl_tools_find("zig"),
                                  "linux-x86_64", asset, sizeof(asset)), 0);
    ASSERT_STREQ(asset, "hull-zig-linux-x86_64.tar");
    ASSERT_EQ(hl_tools_asset_name(hl_tools_find("zig"),
                                  "darwin-arm64", asset, sizeof(asset)), 0);
    ASSERT_STREQ(asset, "hull-zig-darwin-arm64.tar");
    /* An unpublished platform (cosmo) is refused. */
    ASSERT_EQ(hl_tools_asset_name(hl_tools_find("zig"),
                                  "cosmo", asset, sizeof(asset)), -1);
}

/* ── cosmocc bundle (the cosmo-only APE toolchain, item E) ─────────────── */

UTEST(tools_cosmocc, registry_row) {
    const HlToolSpec *cc = hl_tools_find("cosmocc");
    ASSERT_NE(cc, NULL);
    ASSERT_TRUE(cc->is_bundle);
    /* Arch-free (cosmocc binaries are APEs) → NOT per-platform. */
    ASSERT_FALSE(cc->bundle_per_platform);
    /* The exec resolved inside the extracted dir. */
    ASSERT_STREQ(cc->bundle_entry, "bin/cosmocc");
    /* COSMO-ONLY: the exception to every other tool. A native hull can't drive
     * cosmocc (its resolver branch is #ifdef __COSMOPOLITAN__). */
    ASSERT_TRUE(hl_tools_published_for(cc, "cosmo"));
    ASSERT_EQ(hl_tools_published_for(cc, "linux-x86_64"), 0);
    ASSERT_EQ(hl_tools_published_for(cc, "darwin-arm64"), 0);
}

UTEST(tools_cosmocc, asset_name_is_arch_free_tar) {
    char asset[128];
    /* A non-per-platform bundle: arch-free `hull-cosmocc.tar`, for cosmo. */
    ASSERT_EQ(hl_tools_asset_name(hl_tools_find("cosmocc"),
                                  "cosmo", asset, sizeof(asset)), 0);
    ASSERT_STREQ(asset, "hull-cosmocc.tar");
    /* A native platform is not published for it. */
    ASSERT_EQ(hl_tools_asset_name(hl_tools_find("cosmocc"),
                                  "linux-x86_64", asset, sizeof(asset)), -1);
}

/* Write a file of `n` bytes (mkdir -p its parent), 0644 (non-exec) unless
 * `exec`. Returns 0 on success. */
static int write_data(const char *path, size_t n, int exec)
{
    if (touch_exec(path) != 0) return -1;   /* reuse its mkdir -p + create */
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    for (size_t i = 0; i < n; i++) fputc('x', f);
    fclose(f);
    return chmod(path, exec ? 0755 : 0644);
}

/* ── hl_tools_dir_size ──────────────────────────────────────────── */

UTEST_F(tools_fixture, dir_size_of_regular_file) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/f", utest_fixture->tmpdir);
    ASSERT_EQ(write_data(p, 1234, 0), 0);
    ASSERT_EQ(hl_tools_dir_size(p), 1234ULL);
}

UTEST_F(tools_fixture, dir_size_recurses) {
    char base[PATH_MAX];
    snprintf(base, sizeof(base), "%s/tree", utest_fixture->tmpdir);
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/a", base);         ASSERT_EQ(write_data(p, 100, 0), 0);
    snprintf(p, sizeof(p), "%s/sub/b", base);     ASSERT_EQ(write_data(p, 200, 0), 0);
    snprintf(p, sizeof(p), "%s/sub/c/d", base);   ASSERT_EQ(write_data(p, 300, 1), 0);
    ASSERT_EQ(hl_tools_dir_size(base), 600ULL);
}

UTEST_F(tools_fixture, dir_size_missing_is_zero) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/nope", utest_fixture->tmpdir);
    ASSERT_EQ(hl_tools_dir_size(p), 0ULL);
}

/* ── hl_tools_status ────────────────────────────────────────────── */

UTEST_F(tools_fixture, status_none_when_absent) {
    HlToolStatus st;
    ASSERT_EQ(hl_tools_status("wamrc", NULL, &st), 0);
    ASSERT_FALSE(st.managed);
    ASSERT_FALSE(st.resolved);
    ASSERT_EQ(st.source, HL_TOOL_SRC_NONE);
    ASSERT_EQ(st.size_bytes, 0ULL);
}

UTEST_F(tools_fixture, status_unknown_tool_errors) {
    HlToolStatus st;
    ASSERT_EQ(hl_tools_status("definitely-not-a-tool", NULL, &st), -1);
}

UTEST_F(tools_fixture, status_managed_single_binary) {
    /* A single-binary managed install: ~/.hull/tools/wamrc, sized by stat. */
    char dir[PATH_MAX];
    ASSERT_EQ(hl_tools_dir(dir, sizeof(dir)), 0);
    char target[PATH_MAX];
    snprintf(target, sizeof(target), "%swamrc", dir);
    ASSERT_EQ(write_data(target, 4096, 1), 0);

    HlToolStatus st;
    ASSERT_EQ(hl_tools_status("wamrc", NULL, &st), 0);
    ASSERT_TRUE(st.managed);
    ASSERT_TRUE(st.resolved);
    ASSERT_EQ(st.source, HL_TOOL_SRC_MANAGED);
    ASSERT_STREQ(st.path, target);
    ASSERT_EQ(st.size_bytes, 4096ULL);
}

/* ── install -> resolve, through the REAL extractor ──────────────────────
 *
 * Everything else in this file fakes an install with write_data(), i.e. create
 * + chmod. That is not how a tool arrives: `hull tools install <bundle>` lands
 * it with hl_tar_extract, and `hull doctor` then resolves it through
 * hl_tools_status -> hl_tools_lookup_path, whose bundle probe is a single
 * access(entry, X_OK).
 *
 * Nothing covered that seam end to end on any platform. discover_compilers in
 * doctor.c falls back to hl_tools_status specifically so "a PATH-only probe
 * would [not] report a hull-installed cosmocc as missing", and CI never
 * exercises that branch because it puts cosmocc on PATH.
 *
 * It matters most where the two halves can disagree. On Windows access(X_OK)
 * reflects an execute ACL rather than a permission bit, and hl_tar_extract sets
 * modes with chmod(), so "extracted" and "executable" are not obviously the
 * same thing there. This test asserts they are: install the way the installer
 * installs, then resolve the way doctor resolves.
 */
static void tools_put_header(unsigned char *b, const char *name, size_t size,
                             unsigned mode)
{
    memset(b, 0, 512);
    strncpy((char *)b, name, 99);
    snprintf((char *)(b + 100), 8, "%07o", mode);
    snprintf((char *)(b + 124), 12, "%011o", (unsigned)size);
    b[156] = '0';
    /* The header checksum, computed last: the parser verifies it. */
    unsigned sum = 0;
    memset(b + 148, ' ', 8);
    for (int i = 0; i < 512; i++) sum += b[i];
    snprintf((char *)(b + 148), 7, "%06o", sum);
    b[154] = '\0';
    b[155] = ' ';
}

UTEST_F(tools_fixture, extracted_bundle_resolves_like_doctor_resolves) {
    /* A cosmocc-shaped bundle: the entry the registry names, plus one sibling
     * so the directory is not degenerate. */
    unsigned char *tar = calloc(1, 8192);
    ASSERT_NE(tar, NULL);
    size_t off = 0;
    tools_put_header(tar + off, "bin/cosmocc", 6, 0755);
    off += 512;
    memcpy(tar + off, "DRIVER", 6);
    off += 512;
    tools_put_header(tar + off, "lib/x.a", 4, 0644);
    off += 512;
    memcpy(tar + off, "DATA", 4);
    off += 512;
    off += 1024;   /* two zero blocks: end of archive */

    char root[PATH_MAX];
    ASSERT_EQ(hl_tools_install_path("cosmocc", root, sizeof(root)), 0);
    ASSERT_EQ(hl_tar_extract(tar, off, root), 0);
    free(tar);

    /* The file landed. */
    char entry[PATH_MAX];
    snprintf(entry, sizeof(entry), "%s/bin/cosmocc", root);
    struct stat st;
    ASSERT_EQ(stat(entry, &st), 0);

    /* And doctor's resolver finds it. This is the assertion that matters: if a
     * host cannot make an extracted file executable, `hull tools install
     * cosmocc` succeeds and `hull doctor` still reports cosmocc missing, which
     * would break `hull doctor --fix` - the primary Windows onboarding path. */
    HlToolStatus ts;
    ASSERT_EQ(hl_tools_status("cosmocc", NULL, &ts), 0);
    ASSERT_TRUE(ts.managed);
    ASSERT_TRUE_MSG(ts.resolved,
        "extracted bundle entry did not resolve; hull tools install would "
        "succeed while hull doctor still reports the tool missing");
    ASSERT_STREQ(ts.path, entry);
}

UTEST_F(tools_fixture, status_managed_executable_bundle) {
    /* cosmocc is a bundle (bundle_entry "bin/cosmocc", executable): managed via
     * the sentinel, resolved to the entry, sized RECURSIVELY over the dir. */
    char dir[PATH_MAX];
    ASSERT_EQ(hl_tools_dir(dir, sizeof(dir)), 0);
    char entry[PATH_MAX], extra[PATH_MAX], root[PATH_MAX];
    snprintf(root,  sizeof(root),  "%scosmocc", dir);
    snprintf(entry, sizeof(entry), "%scosmocc/bin/cosmocc", dir);
    snprintf(extra, sizeof(extra), "%scosmocc/lib/x.a", dir);
    ASSERT_EQ(write_data(entry, 3000, 1), 0);
    ASSERT_EQ(write_data(extra, 2000, 0), 0);

    HlToolStatus st;
    ASSERT_EQ(hl_tools_status("cosmocc", NULL, &st), 0);
    ASSERT_TRUE(st.managed);
    ASSERT_TRUE(st.resolved);
    ASSERT_EQ(st.source, HL_TOOL_SRC_MANAGED);
    ASSERT_STREQ(st.path, entry);
    ASSERT_STREQ(st.install_path, root);
    ASSERT_EQ(st.size_bytes, 5000ULL);   /* the old S_ISREG check reported 0 */
}

UTEST_F(tools_fixture, status_managed_data_only_bundle) {
    /* A data-only floor bundle: its bundle_entry (libhull_platform.a) is NOT
     * executable, so hl_tools_lookup_path's bundle-entry probe misses; but its
     * install DIRECTORY is searchable (X_OK on a dir), so the resolver returns
     * the dir - the documented behavior build.lua relies on. So it is `managed`
     * (installed, accurately sized) and `resolved` to its directory (source
     * MANAGED), never to an executable. `installed`-based surfaces (list, agent)
     * key off `managed`, which is what matters here. */
    char dir[PATH_MAX];
    ASSERT_EQ(hl_tools_dir(dir, sizeof(dir)), 0);
    char root[PATH_MAX], sentinel[PATH_MAX];
    snprintf(root,     sizeof(root),     "%splatform-musl-x86_64", dir);
    snprintf(sentinel, sizeof(sentinel), "%s/libhull_platform.a", root);
    ASSERT_EQ(write_data(sentinel, 8192, 0), 0);

    HlToolStatus st;
    ASSERT_EQ(hl_tools_status("platform-musl-x86_64", NULL, &st), 0);
    ASSERT_TRUE(st.managed);
    ASSERT_EQ(st.source, HL_TOOL_SRC_MANAGED);
    ASSERT_STREQ(st.path, root);         /* the searchable install dir */
    ASSERT_EQ(st.size_bytes, 8192ULL);
}

UTEST_F(tools_fixture, status_sibling_source) {
    /* No managed install; a wamrc beside the hull binary resolves as SIBLING. */
    char hull_dir[PATH_MAX], hull_path[PATH_MAX], tool_path[PATH_MAX];
    snprintf(hull_dir,  sizeof(hull_dir),  "%s/bin", utest_fixture->tmpdir);
    ASSERT_EQ(mkdir(hull_dir, 0755), 0);
    snprintf(hull_path, sizeof(hull_path), "%s/hull",  hull_dir);
    snprintf(tool_path, sizeof(tool_path), "%s/wamrc", hull_dir);
    ASSERT_EQ(touch_exec(hull_path), 0);
    ASSERT_EQ(touch_exec(tool_path), 0);

    HlToolStatus st;
    ASSERT_EQ(hl_tools_status("wamrc", hull_path, &st), 0);
    ASSERT_FALSE(st.managed);
    ASSERT_TRUE(st.resolved);
    ASSERT_EQ(st.source, HL_TOOL_SRC_SIBLING);
    ASSERT_STREQ(st.path, tool_path);
}

UTEST_F(tools_fixture, lookup_finds_a_tool_on_a_host_shaped_path) {
    /* Step 3 of hl_tools_lookup_path walked PATH with a private ':'-splitting,
     * '/'-joining loop, which on Windows - where PATH is ';'-separated with
     * `C:\...` components - collapsed the whole list into one nonsense
     * component and found nothing however much was installed. Building the
     * search list with the HOST separator makes this test fail on that walker
     * and pass on the shared resolver, on either host.
     *
     * The fixture points HOME at a fresh tmpdir, so the managed-install step
     * cannot answer first and this really does exercise the PATH step. */
    char bin[PATH_MAX], tool[PATH_MAX];
    snprintf(bin,  sizeof(bin),  "%s/pathdir", utest_fixture->tmpdir);
    ASSERT_EQ(mkdir(bin, 0755), 0);
    snprintf(tool, sizeof(tool), "%s/wamrc", bin);
    ASSERT_EQ(touch_exec(tool), 0);

    const char *prev = getenv("PATH");
    char saved[4096];
    snprintf(saved, sizeof(saved), "%s", prev ? prev : "");

    char list[PATH_MAX * 2];
    snprintf(list, sizeof(list), "%s%c%s/nowhere",
             bin, hl_host_path_list_sep(), utest_fixture->tmpdir);
    setenv("PATH", list, 1);

    char out[PATH_MAX];
    int rc = hl_tools_lookup_path("wamrc", NULL, out, sizeof(out));

    if (*saved) setenv("PATH", saved, 1); else unsetenv("PATH");

    ASSERT_EQ(rc, 0);
    /* The join keeps the COMPONENT's own separator, so a POSIX-shaped entry
     * stays POSIX-shaped on every host - these paths get printed (hull doctor,
     * hull tools list) and a mixed `.../pathdir\wamrc` reads like a bug. */
    ASSERT_TRUE(strstr(out, "pathdir/wamrc") != NULL);
}

/* -- Staging debris and concurrent installs (#1375) -- */

/* A second installer, alive until released; reports its identity token. */
static pid_t staging_owner(char tok[HL_PROC_ID_TOKEN_MAX], int *release_fd)
{
    int up[2], down[2];
    if (pipe(up) != 0 || pipe(down) != 0) return -1;
    pid_t c = fork();
    if (c < 0) return -1;
    if (c == 0) {
        close(up[0]); close(down[1]);
        HlProcId me; char t[HL_PROC_ID_TOKEN_MAX];
        hl_proc_id_self(&me);
        hl_proc_id_format(&me, t, sizeof t);
        ssize_t w = write(up[1], t, sizeof t); (void)w;
        char b; ssize_t r = read(down[0], &b, 1); (void)r;
        _exit(0);
    }
    close(up[1]); close(down[0]);
    ssize_t r = read(up[0], tok, HL_PROC_ID_TOKEN_MAX);
    close(up[0]);
    *release_fd = down[1];
    return r == HL_PROC_ID_TOKEN_MAX ? c : -1;
}

UTEST(tools_staging, a_concurrent_installs_staging_is_kept_until_it_is_gone)
{
    char name[256], tok[HL_PROC_ID_TOKEN_MAX];
    int rel = -1;
    pid_t c = staging_owner(tok, &rel);
    ASSERT_GT(c, 0);
    snprintf(name, sizeof name, "zig.tmp.%s", tok);
    EXPECT_EQ(0, hl_tools_staging_owner_gone("zig", name));   /* running */
    snprintf(name, sizeof name, "zig.old.%s", tok);
    EXPECT_EQ(0, hl_tools_staging_owner_gone("zig", name));
    close(rel);
    int st = 0;
    ASSERT_EQ(c, waitpid(c, &st, 0));
    snprintf(name, sizeof name, "zig.tmp.%s", tok);
    EXPECT_EQ(1, hl_tools_staging_owner_gone("zig", name));   /* gone */
    snprintf(name, sizeof name, "zig.old.%s", tok);
    EXPECT_EQ(1, hl_tools_staging_owner_gone("zig", name));
}

UTEST(tools_staging, own_unknown_and_unrelated_names_are_never_removed)
{
    HlProcId self; char tok[HL_PROC_ID_TOKEN_MAX], name[256];
    ASSERT_EQ(0, hl_proc_id_self(&self));
    ASSERT_EQ(0, hl_proc_id_format(&self, tok, sizeof tok));
    snprintf(name, sizeof name, "zig.tmp.%s", tok);
    EXPECT_EQ(0, hl_tools_staging_owner_gone("zig", name));   /* this process */
    snprintf(name, sizeof name, "zig.tmp.%ld", (long)getpid());
    EXPECT_EQ(0, hl_tools_staging_owner_gone("zig", name));   /* legacy, live */
    /* A reused id (same pid, another start) is another process: gone. */
    if (self.start != 0) {
        HlProcId other = self; other.start++;
        ASSERT_EQ(0, hl_proc_id_format(&other, tok, sizeof tok));
        snprintf(name, sizeof name, "zig.tmp.%s", tok);
        /* our pid, another start: an earlier process that had our pid */
        EXPECT_EQ(1, hl_tools_staging_owner_gone("zig", name));
    }
    EXPECT_EQ(0, hl_tools_staging_owner_gone("zig", "zig"));
    EXPECT_EQ(0, hl_tools_staging_owner_gone("zig", "zig.tmp."));
    EXPECT_EQ(0, hl_tools_staging_owner_gone("zig", "zig.bak.1-2-3"));
    EXPECT_EQ(0, hl_tools_staging_owner_gone("zig", "other.tmp.1-2-3"));
    EXPECT_EQ(0, hl_tools_staging_owner_gone("zig", "zig.tmp.1-2-3-junk"));
    EXPECT_EQ(0, hl_tools_staging_owner_gone("zig", "zig.tmp.x"));
}

UTEST(tools_staging, a_legacy_bare_pid_name_is_removed_only_where_dead_is_provable)
{
    char tok[HL_PROC_ID_TOKEN_MAX], name[256];
    int rel = -1;
    pid_t c = staging_owner(tok, &rel);
    ASSERT_GT(c, 0);
    close(rel);
    int st = 0;
    ASSERT_EQ(c, waitpid(c, &st, 0));
    snprintf(name, sizeof name, "zig.tmp.%ld", (long)c);
    /* Windows: a bare pid may be a Cosmopolitan or a Win32 id - kept. */
    EXPECT_EQ(hl_host_is_windows() ? 0 : 1, hl_tools_staging_owner_gone("zig", name));
}

UTEST_MAIN()
