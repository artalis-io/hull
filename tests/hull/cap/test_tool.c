/*
 * test_tool.c - Tests for tool hardening (spawn, find_files, copy, rmdir, unveil)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "utest.h"
#include "hull/cap/tool.h"
#include "hull/compilers.h"
#include "hull/shared/host.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../test_tmpdir.h"

/* ── Helper: create a temp directory ──────────────────────────────── */

static char *make_tmpdir(void)
{
    char tmpl[HL_TEST_PATH_MAX];
    char *dir = hl_test_mkdtemp(tmpl, sizeof tmpl, "hull_test");
    if (!dir) return NULL;
    return strdup(dir);
}

/* Helper: write a file */
static int write_test_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    fputs(content, f);
    fclose(f);
    return 0;
}

/* ── Allowlist tests ──────────────────────────────────────────────── */

UTEST(tool, allowlist_accept_cc)
{
    ASSERT_EQ(hl_tool_check_allowlist("cc"), 0);
}

UTEST(tool, allowlist_accept_gcc)
{
    ASSERT_EQ(hl_tool_check_allowlist("gcc"), 0);
}

UTEST(tool, allowlist_accept_clang)
{
    ASSERT_EQ(hl_tool_check_allowlist("clang"), 0);
}

UTEST(tool, allowlist_accept_cosmocc)
{
    ASSERT_EQ(hl_tool_check_allowlist("cosmocc"), 0);
}

UTEST(tool, allowlist_accepts_default_cc)
{
    ASSERT_EQ(hl_tool_check_allowlist(HL_DEFAULT_CC), 0);
}

UTEST(tool, allowlist_accept_ar)
{
    ASSERT_EQ(hl_tool_check_allowlist("ar"), 0);
}

UTEST(tool, allowlist_accept_cosmoar)
{
    ASSERT_EQ(hl_tool_check_allowlist("cosmoar"), 0);
}

UTEST(tool, allowlist_versioned_clang)
{
    ASSERT_EQ(hl_tool_check_allowlist("clang-18"), 0);
}

/* The TypeScript compilers `hull check --types` runs, by name or path. */
UTEST(tool, allowlist_typescript_compilers)
{
    ASSERT_EQ(hl_tool_check_allowlist("tsc"), 0);
    ASSERT_EQ(hl_tool_check_allowlist("tsgo"), 0);
    ASSERT_EQ(hl_tool_check_allowlist("/app/node_modules/.bin/tsgo"), 0);
    ASSERT_NE(hl_tool_check_allowlist("node"), 0);
    ASSERT_NE(hl_tool_check_allowlist("tsx"), 0);
}

UTEST(tool, allowlist_versioned_gcc)
{
    ASSERT_EQ(hl_tool_check_allowlist("gcc-12"), 0);
}

UTEST(tool, allowlist_with_path)
{
    ASSERT_EQ(hl_tool_check_allowlist("/usr/bin/cc"), 0);
    ASSERT_EQ(hl_tool_check_allowlist("/usr/bin/clang-18"), 0);
}

UTEST(tool, allowlist_reject_sh)
{
    ASSERT_NE(hl_tool_check_allowlist("sh"), 0);
}

UTEST(tool, allowlist_reject_bash)
{
    ASSERT_NE(hl_tool_check_allowlist("bash"), 0);
}

UTEST(tool, allowlist_reject_rm)
{
    ASSERT_NE(hl_tool_check_allowlist("rm"), 0);
}

UTEST(tool, allowlist_reject_curl)
{
    ASSERT_NE(hl_tool_check_allowlist("curl"), 0);
}

UTEST(tool, allowlist_reject_null)
{
    ASSERT_NE(hl_tool_check_allowlist(NULL), 0);
}

UTEST(tool, allowlist_reject_empty)
{
    ASSERT_NE(hl_tool_check_allowlist(""), 0);
}

/* Windows executable names. A cosmo APE reaches Windows, where the tools
 * `hull build` spawns are `cc.exe` / `gcc.exe` and paths are backslash-
 * separated. Two blind spots made every one of them DENIED there: the basename
 * was split on '/' only, so "C:\tools\gcc.exe" stayed whole and matched
 * nothing; and the match accepts only an exact name or a `-<digit>` version, so
 * a clean "cc.exe" fell through as well. */
UTEST(tool, allowlist_accept_windows_com_suffix)
{
    ASSERT_EQ(hl_tool_check_allowlist("hull.com"), 0);
    ASSERT_EQ(hl_tool_check_allowlist("cosmocc.com"), 0);
}

UTEST(tool, allowlist_accept_windows_exe_suffix)
{
    ASSERT_EQ(hl_tool_check_allowlist("cc.exe"), 0);
    ASSERT_EQ(hl_tool_check_allowlist("clang-18.exe"), 0);
}

UTEST(tool, allowlist_accept_windows_backslash_path)
{
    ASSERT_EQ(hl_tool_check_allowlist("C:\\Users\\m\\.local\\bin\\hull.com"), 0);
    ASSERT_EQ(hl_tool_check_allowlist("C:\\tools\\gcc.exe"), 0);
}

/* Stripping a suffix must not admit a name that was not already allowed:
 * only the SUFFIX is removed, and what remains still has to be on the list. */
UTEST(tool, allowlist_suffix_strip_admits_no_new_name)
{
    ASSERT_NE(hl_tool_check_allowlist("evil.com"), 0);
    ASSERT_NE(hl_tool_check_allowlist("sh.exe"), 0);
    ASSERT_NE(hl_tool_check_allowlist("cc-evil.exe"), 0);
    ASSERT_NE(hl_tool_check_allowlist("rm.com"), 0);
    /* not a trailing suffix - must not be stripped from the middle */
    ASSERT_NE(hl_tool_check_allowlist("cc.exe.evil"), 0);
    /* the suffix alone is not a name */
    ASSERT_NE(hl_tool_check_allowlist(".com"), 0);
    ASSERT_NE(hl_tool_check_allowlist(".exe"), 0);
}

/* The boundary this fix does NOT cross. `hull-cosmo.exe` is a real name the CI
 * runs, and it stays denied: stripping ".exe" leaves "hull-cosmo", which the
 * exact-or-`-<digit>` match rejects. That is deliberate - loosening it would
 * admit any `hull-*`. Re-execing hull does not need the allowlist at all and
 * goes through hl_tool_spawn_self instead (#427). */
UTEST(tool, allowlist_still_rejects_suffixed_variant_names)
{
    ASSERT_NE(hl_tool_check_allowlist("hull-cosmo.exe"), 0);
    ASSERT_NE(hl_tool_check_allowlist("gcc-wrapper.exe"), 0);
}

/* The suffix strip is case-SENSITIVE, like the name match it feeds. "CC.EXE"
 * is therefore denied - exactly as bare "CC" is, so this is a limitation
 * carried over rather than introduced. Matching names case-insensitively would
 * be a real behaviour change, and wrong on POSIX where case is significant. */
UTEST(tool, allowlist_suffix_strip_is_case_sensitive)
{
    ASSERT_NE(hl_tool_check_allowlist("CC.EXE"), 0);
    ASSERT_NE(hl_tool_check_allowlist("cc.EXE"), 0);
}

UTEST(tool, allowlist_reject_cc_evil)
{
    ASSERT_NE(hl_tool_check_allowlist("cc-evil"), 0);
}

UTEST(tool, allowlist_reject_ar_malicious)
{
    ASSERT_NE(hl_tool_check_allowlist("ar-malicious"), 0);
}

UTEST(tool, allowlist_reject_clang_backdoor)
{
    ASSERT_NE(hl_tool_check_allowlist("clang-backdoor"), 0);
}

UTEST(tool, allowlist_reject_evil_cc)
{
    ASSERT_NE(hl_tool_check_allowlist("evil-cc"), 0);
}

UTEST(tool, allowlist_reject_cross_cc)
{
    ASSERT_NE(hl_tool_check_allowlist("x86_64-unknown-cosmo-cc"), 0);
}

UTEST(tool, allowlist_accept_ld)
{
    ASSERT_EQ(hl_tool_check_allowlist("ld"), 0);
}

UTEST(tool, allowlist_accept_gcc_12)
{
    ASSERT_EQ(hl_tool_check_allowlist("gcc-12"), 0);
}

UTEST(tool, allowlist_accept_clang_18)
{
    ASSERT_EQ(hl_tool_check_allowlist("clang-18"), 0);
}

/* ── Dangerous flag validation tests ──────────────────────────────── */

UTEST(tool, validate_reject_load)
{
    const char *argv[] = { "cc", "-load", "evil.so", NULL };
    ASSERT_NE(hl_tool_validate_args(argv), 0);
}

UTEST(tool, validate_reject_fplugin)
{
    const char *argv[] = { "cc", "-fplugin=evil.so", NULL };
    ASSERT_NE(hl_tool_validate_args(argv), 0);
}

UTEST(tool, validate_reject_fplugin_separate)
{
    const char *argv[] = { "cc", "-fplugin", "evil.so", NULL };
    ASSERT_NE(hl_tool_validate_args(argv), 0);
}

UTEST(tool, validate_reject_xlinker)
{
    const char *argv[] = { "cc", "-Xlinker", "-rpath", NULL };
    ASSERT_NE(hl_tool_validate_args(argv), 0);
}

UTEST(tool, validate_reject_wl)
{
    const char *argv[] = { "cc", "-Wl,-rpath,/evil", NULL };
    ASSERT_NE(hl_tool_validate_args(argv), 0);
}

/* -Wp, hands its comma pieces to the preprocessor unchecked: a plugin load
 * spelled through it bypassed the -load / -fplugin checks (audit 9). */
UTEST(tool, validate_reject_wp)
{
    const char *a1[] = { "cc", "-Wp,-load,evil.so", NULL };
    ASSERT_NE(hl_tool_validate_args(a1), 0);
    const char *a2[] = { "cc", "-Wp,-fplugin=evil.so", NULL };
    ASSERT_NE(hl_tool_validate_args(a2), 0);
    const char *a3[] = { "cc", "-Wp,-DX=1", NULL };
    ASSERT_NE(hl_tool_validate_args(a3), 0);
}

/* -Xclang=<arg> hands <arg> to cc1 joined: "-Xclang=-load" got past the
 * separate "-load" check (audit 10). */
UTEST(tool, validate_reject_xclang_joined)
{
    const char *a1[] = { "clang", "-Xclang=-load", "-Xclang=evil.so", NULL };
    ASSERT_NE(hl_tool_validate_args(a1), 0);
    const char *a2[] = { "clang", "-Xclang", "-load", NULL };
    ASSERT_NE(hl_tool_validate_args(a2), 0);
}

UTEST(tool, validate_reject_response_file)
{
    const char *argv[] = { "cc", "@commands.txt", NULL };
    ASSERT_NE(hl_tool_validate_args(argv), 0);
}

/* Every comma piece of -Wl, is a linker argument and is checked: a safe
 * first piece used to carry anything after it. */
UTEST(tool, validate_wl_checks_every_piece)
{
    const char *smuggled[] = { "cc", "-Wl,--export=x,--plugin=/tmp/evil.so", NULL };
    ASSERT_NE(hl_tool_validate_args(smuggled), 0);
    const char *after_load[] = { "cc", "-Wl,-force_load,a.a,-plugin,/tmp/e.so", NULL };
    ASSERT_NE(hl_tool_validate_args(after_load), 0);
    const char *prefix_only[] = { "cc", "-Wl,--no-entryX", NULL };
    ASSERT_NE(hl_tool_validate_args(prefix_only), 0);
    const char *no_archive[] = { "cc", "-Wl,-force_load", NULL };
    ASSERT_NE(hl_tool_validate_args(no_archive), 0);

    const char *ok[] = { "cc", "-Wl,--export=hull_process", "-Wl,--no-entry",
                         "-Wl,-force_load,/b/libhull_feature-tui.a",
                         "-Wl,--whole-archive", "-Wl,--start-group", NULL };
    ASSERT_EQ(hl_tool_validate_args(ok), 0);
}

/* H5: the ELF hardening the linker backends pass (-Wl,-z,relro / now /
 * noexecstack) is admitted; any other -z keyword - one that loosens the
 * image, or anything else - is not, nor a bare -z. */
UTEST(tool, validate_wl_z_only_hardening_keywords)
{
    const char *ok[] = { "cc", "-pie", "-Wl,-z,relro", "-Wl,-z,now",
                         "-Wl,-z,noexecstack", "-Wl,-z,relro,-z,now", NULL };
    ASSERT_EQ(hl_tool_validate_args(ok), 0);
    const char *execstack[] = { "cc", "-Wl,-z,execstack", NULL };
    ASSERT_NE(hl_tool_validate_args(execstack), 0);
    const char *norelro[] = { "cc", "-Wl,-z,norelro", NULL };
    ASSERT_NE(hl_tool_validate_args(norelro), 0);
    const char *lazy[] = { "cc", "-Wl,-z,lazy", NULL };
    ASSERT_NE(hl_tool_validate_args(lazy), 0);
    const char *other[] = { "cc", "-Wl,-z,defs", NULL };
    ASSERT_NE(hl_tool_validate_args(other), 0);
    const char *bare[] = { "cc", "-Wl,-z", NULL };
    ASSERT_NE(hl_tool_validate_args(bare), 0);
    const char *smuggled[] = { "cc", "-Wl,-z,relro,--plugin=/tmp/e.so", NULL };
    ASSERT_NE(hl_tool_validate_args(smuggled), 0);
    /* Exactly what the backends now pass. */
    const char *backend[] = { "cc", "-pie", "-Wl,-z,relro", "-Wl,-z,now",
                              "-Wl,-z,noexecstack", "-o", "app", "a.o", NULL };
    ASSERT_EQ(hl_tool_validate_args(backend), 0);
}

UTEST(tool, validate_reject_driver_program_flags)
{
    const char *wrapper[] = { "cc", "-wrapper", "/tmp/x", NULL };
    ASSERT_NE(hl_tool_validate_args(wrapper), 0);
    const char *specs[] = { "cc", "-specs=/tmp/s", NULL };
    ASSERT_NE(hl_tool_validate_args(specs), 0);
    /* audit 15: the separate-argument forms and --specs abbreviations. */
    const char *specs_sep[] = { "cc", "-specs", "/tmp/s", NULL };
    ASSERT_NE(hl_tool_validate_args(specs_sep), 0);
    const char *specs_long[] = { "cc", "--specs=/tmp/s", NULL };
    ASSERT_NE(hl_tool_validate_args(specs_long), 0);
    const char *specs_long_sep[] = { "cc", "--specs", "/tmp/s", NULL };
    ASSERT_NE(hl_tool_validate_args(specs_long_sep), 0);
    const char *specs_abbr[] = { "cc", "--spec=/tmp/s", NULL };
    ASSERT_NE(hl_tool_validate_args(specs_abbr), 0);
    const char *specs_abbr_sep[] = { "cc", "--sp", "/tmp/s", NULL };
    ASSERT_NE(hl_tool_validate_args(specs_abbr_sep), 0);
    const char *ldpath[] = { "cc", "--ld-path=/tmp/ld", NULL };
    ASSERT_NE(hl_tool_validate_args(ldpath), 0);
    const char *fuse_path[] = { "cc", "-fuse-ld=/tmp/ld", NULL };
    ASSERT_NE(hl_tool_validate_args(fuse_path), 0);
    const char *pass_plugin[] = { "cc", "-fpass-plugin=/tmp/p.so", NULL };
    ASSERT_NE(hl_tool_validate_args(pass_plugin), 0);

    const char *gcc_tc[] = { "cc", "--gcc-toolchain=/tmp/tc", NULL };
    ASSERT_NE(hl_tool_validate_args(gcc_tc), 0);

    /* -B's aliases: --prefix (both forms), gcc's abbreviation of it, and
     * clang's -ccc-install-dir. "--print-file-name" still passes. */
    const char *pfx_eq[] = { "cc", "--prefix=/tmp/x", "a.c", NULL };
    ASSERT_NE(hl_tool_validate_args(pfx_eq), 0);
    const char *pfx_sep[] = { "cc", "--prefix", "/tmp/x", "a.c", NULL };
    ASSERT_NE(hl_tool_validate_args(pfx_sep), 0);
    const char *pfx_abbr[] = { "cc", "--pref=/tmp/x", "a.c", NULL };
    ASSERT_NE(hl_tool_validate_args(pfx_abbr), 0);
    const char *ccc[] = { "cc", "-ccc-install-dir", "/tmp/x", NULL };
    ASSERT_NE(hl_tool_validate_args(ccc), 0);
    const char *xl_abbr[] = { "cc", "--for-link=--plugin=/x", NULL };
    ASSERT_NE(hl_tool_validate_args(xl_abbr), 0);
    const char *print[] = { "cc", "--print-file-name=libc.a", NULL };
    ASSERT_EQ(hl_tool_validate_args(print), 0);

    /* -B<dir>: refused unless the directory is a $PATH entry holding an
     * ld.lld - what Hull's own lld backend passes. */
    char tmpl[HL_TEST_PATH_MAX];
    char *dir = hl_test_mkdtemp(tmpl, sizeof tmpl, "hull_bdir");
    ASSERT_TRUE(dir != NULL);
    char bflag[PATH_MAX + 3];
    snprintf(bflag, sizeof bflag, "-B%s", dir);
    const char *lld[] = { "cc", bflag, "-fuse-ld=lld", NULL };
    ASSERT_NE(hl_tool_validate_args(lld), 0);      /* not on PATH */

    const char *old = getenv("PATH");
    char *saved = old ? strdup(old) : NULL;
    char newpath[PATH_MAX * 2];
    snprintf(newpath, sizeof newpath, "%s:%s", dir, old ? old : "");
    setenv("PATH", newpath, 1);
    ASSERT_NE(hl_tool_validate_args(lld), 0);      /* on PATH, but no lld */
    char ldf[PATH_MAX];
    snprintf(ldf, sizeof ldf, "%s/ld.lld", dir);
    FILE *f = fopen(ldf, "w");
    ASSERT_TRUE(f != NULL);
    fclose(f);
    ASSERT_EQ(hl_tool_validate_args(lld), 0);      /* the lld backend's form */
    const char *evil[] = { "cc", "-B/tmp", NULL };
    ASSERT_NE(hl_tool_validate_args(evil), 0);

    /* A relative $PATH entry ("." here) names the cwd - an app directory
     * holding an ld.lld must not make -B. trusted. */
    char cwd[PATH_MAX];
    ASSERT_TRUE(getcwd(cwd, sizeof cwd) != NULL);
    ASSERT_EQ(chdir(dir), 0);
    setenv("PATH", ".", 1);
    const char *rel[] = { "cc", "-B.", "-fuse-ld=lld", NULL };
    ASSERT_NE(hl_tool_validate_args(rel), 0);
    ASSERT_EQ(chdir(cwd), 0);

    if (saved) { setenv("PATH", saved, 1); free(saved); } else unsetenv("PATH");
    unlink(ldf);
    rmdir(dir);
}

UTEST(tool, validate_accept_normal)
{
    const char *argv[] = { "cc", "-std=c11", "-O2", "-c", "-o", "out.o", "main.c", NULL };
    ASSERT_EQ(hl_tool_validate_args(argv), 0);
}

/* ── Spawn tests ──────────────────────────────────────────────────── */

UTEST(tool, spawn_reject_disallowed)
{
    const char *argv[] = { "ls", "-la", NULL };
    int rc = hl_tool_spawn(argv);
    ASSERT_EQ(rc, -1);
}

UTEST(tool, spawn_null_argv)
{
    ASSERT_EQ(hl_tool_spawn(NULL), -1);
}

UTEST(tool, spawn_read_reject_disallowed)
{
    const char *argv[] = { "echo", "hello", NULL };
    char *out = hl_tool_spawn_read(argv, NULL);
    ASSERT_TRUE(out == NULL);
}

/* Round-6 L4: a clang configuration file is more driver options, read past
 * every per-argument check - every spelling is refused. */
UTEST(tool, validate_args_rejects_clang_config_files)
{
    const char *sep[]   = { "clang", "--config", "/tmp/x.cfg", "a.c", NULL };
    const char *eq[]    = { "clang", "--config=/tmp/x.cfg", "a.c", NULL };
    const char *sysd[]  = { "clang", "--config-system-dir=/tmp", "a.c", NULL };
    const char *userd[] = { "clang", "--config-user-dir=/tmp", "a.c", NULL };
    const char *ok[]    = { "clang", "-c", "a.c", "-o", "a.o", NULL };
    EXPECT_EQ(hl_tool_validate_args(sep), -1);
    EXPECT_EQ(hl_tool_validate_args(eq), -1);
    EXPECT_EQ(hl_tool_validate_args(sysd), -1);
    EXPECT_EQ(hl_tool_validate_args(userd), -1);
    EXPECT_EQ(hl_tool_validate_args(ok), 0);
}

/* Positive: run an allowlisted driver THROUGH /bin/sh and prove the $0/$@
 * plumbing reaches it. `sh -c 'exec "$0" "$@"' cc --version` -> `cc --version`.
 * A real cc is standard on the CI hosts; skip cleanly if it is somehow absent. */
/* ── Spawning a real child ─────────────────────────────────────────
 *
 * A child every host can run, Windows included: a copy of this test binary
 * named "hull" (an allowlisted name). Run with --list-tests it prints every
 * test name and exits 0. On cosmo these go through posix_spawnp: the
 * emulated fork() those paths used on Windows could fault in the child before
 * exec, and the parent then blocked forever reading the child's pipe. */

static char g_self[PATH_MAX];   /* this binary, resolved in main() (realpath: PATH_MAX) */

/* Copy this test binary to <dir>/hull (0755); returns 0 on success. */
static int copy_self_as_hull(const char *dir, char *out, size_t outsz)
{
    if (!g_self[0]) return -1;
    if ((size_t)snprintf(out, outsz, "%s/hull", dir) >= outsz) return -1;
    FILE *in = fopen(g_self, "rb");
    if (!in) return -1;
    FILE *o = fopen(out, "wb");
    if (!o) { fclose(in); return -1; }
    char buf[65536];
    size_t n;
    int bad = 0;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        if (fwrite(buf, 1, n, o) != n) { bad = 1; break; }
    if (ferror(in)) bad = 1;
    fclose(in);
    if (fclose(o) != 0) bad = 1;
    if (bad || chmod(out, 0755) != 0) { remove(out); return -1; }
    return 0;
}

UTEST(tool, spawn_read_captures_child_stdout)
{
    char *dir = make_tmpdir();
    ASSERT_TRUE(dir != NULL);
    char exe[HL_TEST_PATH_MAX];
    if (copy_self_as_hull(dir, exe, sizeof exe) != 0) {
        rmdir(dir); free(dir);
        UTEST_SKIP("could not copy this test binary");
    }
    const char *argv[] = { exe, "--list-tests", NULL };
    size_t len = 0;
    char *out = hl_tool_spawn_read(argv, &len);
    ASSERT_TRUE(out != NULL);
    EXPECT_TRUE(len > 0);
    EXPECT_TRUE(strstr(out, "tool.spawn_read_captures_child_stdout") != NULL);
    free(out);
    remove(exe); rmdir(dir); free(dir);
}

UTEST(tool, spawn_runs_child_and_returns_its_status)
{
    char *dir = make_tmpdir();
    ASSERT_TRUE(dir != NULL);
    char exe[HL_TEST_PATH_MAX];
    if (copy_self_as_hull(dir, exe, sizeof exe) != 0) {
        rmdir(dir); free(dir);
        UTEST_SKIP("could not copy this test binary");
    }
    /* a filter that matches nothing: the child runs no tests and exits 0 */
    const char *argv[] = { exe, "--filter=tool.matches_nothing_at_all", NULL };
    EXPECT_EQ(hl_tool_spawn(argv), 0);
    remove(exe); rmdir(dir); free(dir);
}

UTEST(tool, spawn_of_a_missing_program_fails)
{
    char *dir = make_tmpdir();
    ASSERT_TRUE(dir != NULL);
    char exe[HL_TEST_PATH_MAX];
    ASSERT_TRUE((size_t)snprintf(exe, sizeof exe, "%s/absent/hull", dir) < sizeof exe);
    const char *argv[] = { exe, "--list-tests", NULL };
    EXPECT_TRUE(hl_tool_spawn_read(argv, NULL) == NULL);
    EXPECT_NE(hl_tool_spawn(argv), 0);
    rmdir(dir); free(dir);
}

/* Audit 17: a bare name is looked up in the ABSOLUTE PATH entries only. exec's
 * own search took "." and an empty entry as the working directory, so a repo
 * shipping `nm` ran it during `hull build`. Here the cwd holds an allowlisted
 * "hull" and PATH names only "." and an empty entry: nothing may run. With the
 * directory on PATH by absolute path, the same bare name runs. */
UTEST(tool, spawn_bare_name_skips_cwd_path_entries)
{
    char *dir = make_tmpdir();
    ASSERT_TRUE(dir != NULL);
    char exe[HL_TEST_PATH_MAX];
    if (copy_self_as_hull(dir, exe, sizeof exe) != 0) {
        rmdir(dir); free(dir);
        UTEST_SKIP("could not copy this test binary");
    }
    char oldcwd[PATH_MAX];
    ASSERT_TRUE(getcwd(oldcwd, sizeof oldcwd) != NULL);
    const char *op = getenv("PATH");
    char *oldpath = op ? strdup(op) : NULL;
    ASSERT_EQ(chdir(dir), 0);

    const char *argv[] = { "hull", "--list-tests", NULL };
    setenv("PATH", ".::", 1);
    char *out = hl_tool_spawn_read(argv, NULL);
    EXPECT_TRUE(out == NULL);
    free(out);
    EXPECT_NE(hl_tool_spawn(argv), 0);

    setenv("PATH", dir, 1);
    out = hl_tool_spawn_read(argv, NULL);
    EXPECT_TRUE(out != NULL);
    free(out);

    if (oldpath) setenv("PATH", oldpath, 1); else unsetenv("PATH");
    free(oldpath);
    EXPECT_EQ(chdir(oldcwd), 0);
    remove(exe); rmdir(dir); free(dir);
}

/* Audit 24: tool_exec_path found the program through absolute PATH entries
 * only, but the child inherited the raw PATH and searched it itself (gcc's
 * `as` / collect2, clang honouring "."). The child sees PATH reduced to its
 * absolute components. The probe is this test binary, copied as "hull" and
 * run with --filter on the child half below, which prints its PATH. */
UTEST(tool, path_probe_child)
{
    (void)utest_result;
    const char *probe = getenv("HULL_TOOL_PATH_PROBE");
    if (!probe || strcmp(probe, "1") != 0) return;   /* only as the child */
    const char *p = getenv("PATH");
    printf("CHILD-PATH=[%s]\n", p ? p : "(unset)");
}

UTEST(tool, spawned_child_sees_only_absolute_path_entries)
{
    char *dir = make_tmpdir();
    ASSERT_TRUE(dir != NULL);
    char exe[HL_TEST_PATH_MAX];
    if (copy_self_as_hull(dir, exe, sizeof exe) != 0) {
        rmdir(dir); free(dir);
        UTEST_SKIP("could not copy this test binary");
    }
    const char *op = getenv("PATH");
    char *oldpath = op ? strdup(op) : NULL;
    char newpath[HL_TEST_PATH_MAX + 64];
    snprintf(newpath, sizeof newpath, ".::rel/bin:%s:", dir);
    setenv("PATH", newpath, 1);
    setenv("HULL_TOOL_PATH_PROBE", "1", 1);

    const char *argv[] = { "hull", "--filter=tool.path_probe_child", NULL };
    char *out = hl_tool_spawn_read(argv, NULL);
    char want[HL_TEST_PATH_MAX + 64];
    snprintf(want, sizeof want, "CHILD-PATH=[%s]", dir);
    EXPECT_TRUE(out != NULL);
    if (out) EXPECT_TRUE_MSG(strstr(out, want) != NULL, out);
    free(out);

    unsetenv("HULL_TOOL_PATH_PROBE");
    if (oldpath) setenv("PATH", oldpath, 1); else unsetenv("PATH");
    free(oldpath);
    remove(exe); rmdir(dir); free(dir);
}

/* ── find_files tests ─────────────────────────────────────────────── */

UTEST(tool, find_files_basic)
{
    char *tmpdir = make_tmpdir();
    ASSERT_TRUE(tmpdir != NULL);

    /* Create test files */
    char path[512];
    snprintf(path, sizeof(path), "%s/test_one.lua", tmpdir);
    write_test_file(path, "-- test");
    snprintf(path, sizeof(path), "%s/test_two.lua", tmpdir);
    write_test_file(path, "-- test");
    snprintf(path, sizeof(path), "%s/other.txt", tmpdir);
    write_test_file(path, "not a lua file");

    char **files = hl_tool_find_files(tmpdir, "*.lua", NULL);
    ASSERT_TRUE(files != NULL);

    int count = 0;
    for (char **p = files; *p; p++) count++;
    ASSERT_EQ(count, 2);

    /* Cleanup */
    for (char **p = files; *p; p++) free(*p);
    free(files);
    hl_tool_rmdir(tmpdir, NULL);
    free(tmpdir);
}

UTEST(tool, find_files_recursive)
{
    char *tmpdir = make_tmpdir();
    ASSERT_TRUE(tmpdir != NULL);

    /* Create subdirectory */
    char subdir[HL_TEST_PATH_MAX];
    snprintf(subdir, sizeof(subdir), "%s/sub", tmpdir);
    mkdir(subdir, 0755);

    /* subdir plus a filename; sized so this provably cannot truncate. */
    char path[HL_TEST_PATH_MAX + 64];
    snprintf(path, sizeof(path), "%s/test_a.lua", tmpdir);
    write_test_file(path, "-- test");
    snprintf(path, sizeof(path), "%s/test_b.lua", subdir);
    write_test_file(path, "-- test");

    char **files = hl_tool_find_files(tmpdir, "*.lua", NULL);
    ASSERT_TRUE(files != NULL);

    int count = 0;
    for (char **p = files; *p; p++) count++;
    ASSERT_EQ(count, 2);

    for (char **p = files; *p; p++) free(*p);
    free(files);
    hl_tool_rmdir(tmpdir, NULL);
    free(tmpdir);
}

UTEST(tool, find_files_skips_dotdirs)
{
    char *tmpdir = make_tmpdir();
    ASSERT_TRUE(tmpdir != NULL);

    char dotdir[512];
    snprintf(dotdir, sizeof(dotdir), "%s/.hidden", tmpdir);
    mkdir(dotdir, 0755);

    char path[512];
    snprintf(path, sizeof(path), "%s/test_a.lua", tmpdir);
    write_test_file(path, "-- visible");
    snprintf(path, sizeof(path), "%s/.hidden/test_b.lua", tmpdir);
    write_test_file(path, "-- hidden");

    char **files = hl_tool_find_files(tmpdir, "*.lua", NULL);
    ASSERT_TRUE(files != NULL);

    int count = 0;
    for (char **p = files; *p; p++) count++;
    ASSERT_EQ(count, 1);

    for (char **p = files; *p; p++) free(*p);
    free(files);
    hl_tool_rmdir(tmpdir, NULL);
    free(tmpdir);
}

UTEST(tool, find_files_skips_vendor)
{
    char *tmpdir = make_tmpdir();
    ASSERT_TRUE(tmpdir != NULL);

    char vendordir[512];
    snprintf(vendordir, sizeof(vendordir), "%s/vendor", tmpdir);
    mkdir(vendordir, 0755);
    char nodedir[512];
    snprintf(nodedir, sizeof(nodedir), "%s/node_modules", tmpdir);
    mkdir(nodedir, 0755);

    char path[512];
    snprintf(path, sizeof(path), "%s/test_a.lua", tmpdir);
    write_test_file(path, "-- visible");
    snprintf(path, sizeof(path), "%s/vendor/test_b.lua", tmpdir);
    write_test_file(path, "-- skipped");
    snprintf(path, sizeof(path), "%s/node_modules/test_c.lua", tmpdir);
    write_test_file(path, "-- skipped");

    char **files = hl_tool_find_files(tmpdir, "*.lua", NULL);
    ASSERT_TRUE(files != NULL);

    int count = 0;
    for (char **p = files; *p; p++) count++;
    ASSERT_EQ(count, 1);

    for (char **p = files; *p; p++) free(*p);
    free(files);
    hl_tool_rmdir(tmpdir, NULL);
    free(tmpdir);
}

/* HL_TOOL_FIND_ALL lists what --verify-sig's startup scan counts: dot-names,
 * vendor / node_modules / dot directories, and symbolic links (not followed)
 * - `hull verify` skipped them all and said OK for an app the runtime then
 * refused (audit 22). The default walk is unchanged. */
UTEST(tool, find_files_all_entries)
{
    char *tmpdir = make_tmpdir();
    ASSERT_TRUE(tmpdir != NULL);

    char path[512];
    snprintf(path, sizeof(path), "%s/.hidden", tmpdir);
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/node_modules", tmpdir);
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/a.css", tmpdir);
    write_test_file(path, "a");
    snprintf(path, sizeof(path), "%s/.planted", tmpdir);
    write_test_file(path, "b");
    snprintf(path, sizeof(path), "%s/.hidden/c.css", tmpdir);
    write_test_file(path, "c");
    snprintf(path, sizeof(path), "%s/node_modules/d.css", tmpdir);
    write_test_file(path, "d");
    int want = 4;
    char link[512];
    snprintf(link, sizeof(link), "%s/linked.css", tmpdir);
    if (symlink("a.css", link) == 0) want++;   /* no symlinks on some hosts */

    char **files = hl_tool_find_files(tmpdir, "*", NULL);
    ASSERT_TRUE(files != NULL);
    int count = 0;
    for (char **p = files; *p; p++) { count++; free(*p); }
    free(files);
    EXPECT_EQ(count, 1);   /* a.css only: dot-names, node_modules and links skipped */

    files = hl_tool_find_files_ex(tmpdir, "*", NULL, HL_TOOL_FIND_ALL, NULL);
    ASSERT_TRUE(files != NULL);
    count = 0;
    int saw_dot = 0;
    for (char **p = files; *p; p++) {
        count++;
        if (strstr(*p, "/.planted")) saw_dot = 1;
        free(*p);
    }
    free(files);
    EXPECT_EQ(count, want);
    EXPECT_TRUE(saw_dot);

    unlink(link);
    hl_tool_rmdir(tmpdir, NULL);
    free(tmpdir);
}

/* Audit 23: the walk had no depth bound (each level a PATH_MAX buffer on
 * the stack), and a verify (ALL) walk went deeper than --verify-sig's scan,
 * which fails past 16 levels - so verify said OK for an app that then
 * refused to start. */
UTEST(tool, find_files_depth_is_bounded)
{
    char *tmpdir = make_tmpdir();
    ASSERT_TRUE(tmpdir != NULL);
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s", tmpdir);
    for (int i = 0; i < 20; i++) {
        n += snprintf(path + n, sizeof(path) - (size_t)n, "/d");
        ASSERT_EQ(mkdir(path, 0755), 0);
    }
    char file[1100];
    snprintf(file, sizeof(file), "%s/x.css", path);
    write_test_file(file, "x");

    char **files = hl_tool_find_files(tmpdir, "*", NULL);
    ASSERT_TRUE(files != NULL);   /* 20 levels: within a build walk's bound */
    int count = 0;
    for (char **p = files; *p; p++) { count++; free(*p); }
    free(files);
    EXPECT_EQ(count, 1);
    EXPECT_TRUE(hl_tool_find_files_ex(tmpdir, "*", NULL, HL_TOOL_FIND_ALL,
                                      NULL) == NULL);   /* past 16 */

    for (int i = 20; i < 70; i++) {
        n += snprintf(path + n, sizeof(path) - (size_t)n, "/d");
        ASSERT_EQ(mkdir(path, 0755), 0);
    }
    EXPECT_TRUE(hl_tool_find_files(tmpdir, "*", NULL) == NULL);   /* past 64 */

    hl_tool_rmdir(tmpdir, NULL);
    free(tmpdir);
}

UTEST(tool, find_files_pattern_match)
{
    char *tmpdir = make_tmpdir();
    ASSERT_TRUE(tmpdir != NULL);

    char path[512];
    snprintf(path, sizeof(path), "%s/test_foo.lua", tmpdir);
    write_test_file(path, "-- test");
    snprintf(path, sizeof(path), "%s/helper.lua", tmpdir);
    write_test_file(path, "-- helper");

    char **files = hl_tool_find_files(tmpdir, "test_*.lua", NULL);
    ASSERT_TRUE(files != NULL);

    int count = 0;
    for (char **p = files; *p; p++) count++;
    ASSERT_EQ(count, 1);

    for (char **p = files; *p; p++) free(*p);
    free(files);
    hl_tool_rmdir(tmpdir, NULL);
    free(tmpdir);
}

/* ── copy tests ───────────────────────────────────────────────────── */

UTEST(tool, copy_basic)
{
    char *tmpdir = make_tmpdir();
    ASSERT_TRUE(tmpdir != NULL);

    char src[512], dst[512];
    snprintf(src, sizeof(src), "%s/original.txt", tmpdir);
    snprintf(dst, sizeof(dst), "%s/copied.txt", tmpdir);

    write_test_file(src, "hello world");

    int rc = hl_tool_copy(src, dst, NULL);
    ASSERT_EQ(rc, 0);

    /* Verify content */
    FILE *f = fopen(dst, "r");
    ASSERT_TRUE(f != NULL);
    char buf[64];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    buf[n] = '\0';
    ASSERT_STREQ(buf, "hello world");

    hl_tool_rmdir(tmpdir, NULL);
    free(tmpdir);
}

UTEST(tool, copy_path_validation)
{
    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    /* Unveil the temp dir this test actually writes into, not the literal
     * "/tmp": mkdtemp here honours $TMPDIR, so a hardcoded prefix need not
     * cover the path under test. */
    ASSERT_TRUE(hl_test_tmpdir() != NULL);
    hl_tool_unveil_add(&ctx, hl_test_tmpdir(), "rwc");
    hl_tool_unveil_seal(&ctx);

    /* A copy inside the temp dir should work. */
    char *tmpdir = make_tmpdir();
    ASSERT_TRUE(tmpdir != NULL);

    char src[512], dst[512];
    snprintf(src, sizeof(src), "%s/src.txt", tmpdir);
    snprintf(dst, sizeof(dst), "%s/dst.txt", tmpdir);
    write_test_file(src, "test data");

    ASSERT_EQ(hl_tool_copy(src, dst, &ctx), 0);

    hl_tool_rmdir(tmpdir, NULL);
    free(tmpdir);
    hl_tool_unveil_free(&ctx);
}

/* ── rmdir tests ──────────────────────────────────────────────────── */

UTEST(tool, rmdir_basic)
{
    char *tmpdir = make_tmpdir();
    ASSERT_TRUE(tmpdir != NULL);

    /* Create files in it */
    char path[512];
    snprintf(path, sizeof(path), "%s/file.txt", tmpdir);
    write_test_file(path, "data");

    /* Create subdirectory with file */
    char sub[512];
    snprintf(sub, sizeof(sub), "%s/subdir", tmpdir);
    mkdir(sub, 0755);
    snprintf(path, sizeof(path), "%s/subdir/nested.txt", tmpdir);
    write_test_file(path, "nested");

    int rc = hl_tool_rmdir(tmpdir, NULL);
    ASSERT_EQ(rc, 0);

    /* Verify it's gone */
    ASSERT_NE(access(tmpdir, F_OK), 0);

    free(tmpdir);
}

UTEST(tool, rmdir_path_validation)
{
    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    ASSERT_TRUE(hl_test_tmpdir() != NULL);
    hl_tool_unveil_add(&ctx, hl_test_tmpdir(), "rwc");
    hl_tool_unveil_seal(&ctx);

    char *tmpdir = make_tmpdir();
    ASSERT_TRUE(tmpdir != NULL);

    /* Should succeed - the temp dir is unveiled for write */
    ASSERT_EQ(hl_tool_rmdir(tmpdir, &ctx), 0);

    free(tmpdir);
    hl_tool_unveil_free(&ctx);
}

/* A dangling symlink in the not-yet-existing tail of a path: realpath fails,
 * so the check used to append the tail to the nearest existing ancestor and
 * pass the NOMINAL spelling, while the writer (a linker's -o) followed the
 * link to its target - a cloned app's `app -> ~/.local/bin/git` had
 * `hull build` drop an executable there (audit 32). */
UTEST(tool, unveil_refuses_dangling_symlink_tail)
{
    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    ASSERT_TRUE(hl_test_tmpdir() != NULL);
    char *tmpdir = make_tmpdir();
    ASSERT_TRUE(tmpdir != NULL);
    hl_tool_unveil_add(&ctx, tmpdir, "rwc");
    hl_tool_unveil_seal(&ctx);

    char leaf[512], link_leaf[512], link_dir[512], via_dir[512], inside[512];
    snprintf(leaf, sizeof leaf, "%s/app", tmpdir);
    snprintf(link_leaf, sizeof link_leaf, "%s/app-link", tmpdir);
    snprintf(link_dir, sizeof link_dir, "%s/out", tmpdir);
    snprintf(via_dir, sizeof via_dir, "%s/out/app", tmpdir);
    snprintf(inside, sizeof inside, "%s/missing-target", tmpdir);

    /* A missing plain leaf is still a writable output. */
    ASSERT_EQ(hl_tool_unveil_check(&ctx, leaf, 'w'), 0);

    /* A dangling leaf link outside every grant is refused ... */
    ASSERT_EQ(symlink("/nonexistent-hull-audit32/planted", link_leaf), 0);
    ASSERT_EQ(hl_tool_unveil_check(&ctx, link_leaf, 'w'), -1);
    unlink(link_leaf);
    /* ... and so is one whose (missing) target is inside: a link is never a
     * new output. */
    ASSERT_EQ(symlink(inside, link_leaf), 0);
    ASSERT_EQ(hl_tool_unveil_check(&ctx, link_leaf, 'w'), -1);
    unlink(link_leaf);

    /* A dangling link as a directory component of the tail. */
    ASSERT_EQ(symlink("/nonexistent-hull-audit32/dir", link_dir), 0);
    ASSERT_EQ(hl_tool_unveil_check(&ctx, via_dir, 'w'), -1);
    unlink(link_dir);

    hl_tool_rmdir(tmpdir, NULL);
    free(tmpdir);
    hl_tool_unveil_free(&ctx);
}

/* ── Unveil context tests ─────────────────────────────────────────── */

UTEST(tool, unveil_init_and_add)
{
    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    ASSERT_EQ(ctx.count, 0);
    ASSERT_EQ(ctx.sealed, 0);

    ASSERT_EQ(hl_tool_unveil_add(&ctx, "/tmp", "rwc"), 0);
    /* On macOS /tmp → /private/tmp, so both paths are stored (count=2).
     * On Linux /tmp is real, so only one entry (count=1). */
    ASSERT_TRUE(ctx.count >= 1);
    hl_tool_unveil_free(&ctx);
}

UTEST(tool, unveil_seal_prevents_add)
{
    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    hl_tool_unveil_add(&ctx, "/tmp", "rwc");
    hl_tool_unveil_seal(&ctx);
    ASSERT_EQ(ctx.sealed, 1);

    /* Adding after seal should fail */
    ASSERT_EQ(hl_tool_unveil_add(&ctx, "/usr", "r"), -1);
    hl_tool_unveil_free(&ctx);
}

/* mkdir -p must not abort on a component that already exists, whatever
 * errno the platform reports for it. Regression: Cosmopolitan spells absolute
 * paths "/C/Users/...", so the first component of the walk is the drive root
 * "/C" - and mkdir("/C") answers EACCES on Windows, not EEXIST. The walk bailed
 * there, so every hl_tool_mkdir under a drive root failed and `hull build` could
 * not create <app>/.hull/build (leaving cosmocc's debug sidecars in the app
 * root). "/tmp/..." never showed it: that first component answers EEXIST. */
UTEST(tool, mkdir_p_under_an_existing_root)
{
    /* Somewhere real and deep enough to exercise several components. Default
     * to the temp dir; HULL_UNVEIL_PROBE_DIR points it at another volume. */
    char tmpl[HL_TEST_PATH_MAX];
    const char *env = getenv("HULL_UNVEIL_PROBE_DIR");
    const char *base = env;
    if (!base) {
        ASSERT_TRUE(hl_test_mkdtemp(tmpl, sizeof tmpl, "hull_mkdirp") != NULL);
        base = tmpl;
    }

    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    ASSERT_EQ(hl_tool_unveil_add(&ctx, base, "rwc"), 0);
    hl_tool_unveil_seal(&ctx);

    char nested[PATH_MAX];
    snprintf(nested, sizeof(nested), "%s/.hull/build", base);

    ASSERT_EQ(hl_tool_mkdir(nested, &ctx), 0);
    struct stat st;
    ASSERT_EQ(stat(nested, &st), 0);
    ASSERT_TRUE(S_ISDIR(st.st_mode));

    /* Idempotent: a second call over the same tree must also succeed. */
    ASSERT_EQ(hl_tool_mkdir(nested, &ctx), 0);

    hl_tool_unveil_free(&ctx);
    rmdir(nested);
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s/.hull", base);
    rmdir(parent);
    if (!env) rmdir(tmpl);
}

UTEST(tool, unveil_check_allowed)
{
    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    hl_tool_unveil_add(&ctx, "/tmp", "rwc");
    hl_tool_unveil_seal(&ctx);

    ASSERT_EQ(hl_tool_unveil_check(&ctx, "/tmp/foo/bar", 'r'), 0);
    ASSERT_EQ(hl_tool_unveil_check(&ctx, "/tmp/foo/bar", 'w'), 0);
    hl_tool_unveil_free(&ctx);
}

UTEST(tool, unveil_check_denied)
{
    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    hl_tool_unveil_add(&ctx, "/tmp", "r");
    hl_tool_unveil_seal(&ctx);

    /* Read allowed, write denied */
    ASSERT_EQ(hl_tool_unveil_check(&ctx, "/tmp/foo", 'r'), 0);
    ASSERT_NE(hl_tool_unveil_check(&ctx, "/tmp/foo", 'w'), 0);

    /* Path outside unveiled dirs denied */
    ASSERT_NE(hl_tool_unveil_check(&ctx, "/etc/passwd", 'r'), 0);
    hl_tool_unveil_free(&ctx);
}

/* #1375: a grant that does not exist yet must be stored in the form the
 * check compares against. The check canonicalises a missing path through its
 * nearest existing ancestor; the grant was stored RAW, so whenever that
 * ancestor resolved to another spelling the grant matched nothing below it:
 * $TMPDIR (/var/folders/...) is /private/var/... on macOS, and under
 * cosmocc 5.x on Windows "/" is "/C", so a missing "/tmp" (C:\tmp) grant
 * denied "/tmp/foo/bar" - tool.unveil_check_allowed / _denied there. */
UTEST(tool, unveil_missing_grant_matches_below_itself_only)
{
    char base[HL_TEST_PATH_MAX];
    ASSERT_TRUE(hl_test_mkdtemp(base, sizeof base, "hull_mg") != NULL);
    char grant[PATH_MAX], below[PATH_MAX], deep[PATH_MAX], sibling[PATH_MAX],
         prefix[PATH_MAX], escape[PATH_MAX];
    snprintf(grant, sizeof grant, "%s/missing", base);
    snprintf(below, sizeof below, "%s/missing/out.o", base);
    snprintf(deep, sizeof deep, "%s/missing/a/b/c", base);
    snprintf(sibling, sizeof sibling, "%s/other/out.o", base);
    snprintf(prefix, sizeof prefix, "%s/missingX/out.o", base);
    snprintf(escape, sizeof escape, "%s/missing/../other/out.o", base);

    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    ASSERT_EQ(hl_tool_unveil_add(&ctx, grant, "rwc"), 0);
    hl_tool_unveil_seal(&ctx);

    EXPECT_EQ(hl_tool_unveil_check(&ctx, grant, 'w'), 0);
    EXPECT_EQ(hl_tool_unveil_check(&ctx, below, 'w'), 0);
    EXPECT_EQ(hl_tool_unveil_check(&ctx, deep, 'c'), 0);
    /* Negative controls: nothing beside, above or textually alike. */
    EXPECT_NE(hl_tool_unveil_check(&ctx, sibling, 'r'), 0);
    EXPECT_NE(hl_tool_unveil_check(&ctx, prefix, 'r'), 0);
    EXPECT_NE(hl_tool_unveil_check(&ctx, base, 'r'), 0);
    EXPECT_NE(hl_tool_unveil_check(&ctx, escape, 'r'), 0);
    EXPECT_NE(hl_tool_unveil_check(&ctx, escape, 'w'), 0);

    /* Created after the grant, the same paths still pass, and still only
     * those: the grant names the location, not the spelling. */
    ASSERT_EQ(mkdir(grant, 0700), 0);
    EXPECT_EQ(hl_tool_unveil_check(&ctx, below, 'w'), 0);
    EXPECT_NE(hl_tool_unveil_check(&ctx, sibling, 'w'), 0);

    hl_tool_unveil_free(&ctx);
    rmdir(grant);
    rmdir(base);
}

/* #1375: a grant reached through a symbolic link is the link's TARGET. The
 * raw spelling was stored beside the resolved one, so once the link was
 * replaced by a real directory the grant matched that directory - a
 * location it never resolved to. */
UTEST(tool, unveil_grant_through_symlink_is_its_target_only)
{
    char tbase[HL_TEST_PATH_MAX];
    ASSERT_TRUE(hl_test_mkdtemp(tbase, sizeof tbase, "hull_sg") != NULL);
    /* Resolved, so a raw spelling of the link is also its canonical
     * parent's spelling (on macOS $TMPDIR is under the /var symlink). */
    char base[PATH_MAX];
    ASSERT_TRUE(realpath(tbase, base) != NULL);
    char target[PATH_MAX + 16], link[PATH_MAX + 16], via_link[PATH_MAX + 16],
         via_target[PATH_MAX + 16];
    snprintf(target, sizeof target, "%s/target", base);
    snprintf(link, sizeof link, "%s/link", base);
    snprintf(via_link, sizeof via_link, "%s/link/out.o", base);
    snprintf(via_target, sizeof via_target, "%s/target/out.o", base);
    ASSERT_EQ(mkdir(target, 0700), 0);
    ASSERT_EQ(symlink(target, link), 0);

    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    ASSERT_EQ(hl_tool_unveil_add(&ctx, link, "rwc"), 0);
    hl_tool_unveil_seal(&ctx);
    EXPECT_EQ(ctx.count, 1);   /* one entry: the target */

    EXPECT_EQ(hl_tool_unveil_check(&ctx, via_target, 'w'), 0);
    EXPECT_EQ(hl_tool_unveil_check(&ctx, via_link, 'w'), 0);

    /* The link replaced by a directory of its own: not the granted one. */
    ASSERT_EQ(unlink(link), 0);
    ASSERT_EQ(mkdir(link, 0700), 0);
    EXPECT_NE(hl_tool_unveil_check(&ctx, via_link, 'r'), 0);
    EXPECT_NE(hl_tool_unveil_check(&ctx, via_link, 'w'), 0);
    EXPECT_EQ(hl_tool_unveil_check(&ctx, via_target, 'w'), 0);

    hl_tool_unveil_free(&ctx);
    rmdir(link);
    rmdir(target);
    rmdir(base);
}

/* #1375: a grant that cannot be canonicalised is refused and permits
 * nothing - a "." / ".." piece or a symbolic link in its missing tail, the
 * same rules the check applies. Stored raw before, such a grant could only
 * match by accident. */
UTEST(tool, unveil_refuses_uncanonical_grant)
{
    char base[HL_TEST_PATH_MAX];
    ASSERT_TRUE(hl_test_mkdtemp(base, sizeof base, "hull_ug") != NULL);
    char dotdot[PATH_MAX], dangling[PATH_MAX], via_dangling[PATH_MAX],
         inside[PATH_MAX];
    snprintf(dotdot, sizeof dotdot, "%s/nx/../granted", base);
    snprintf(dangling, sizeof dangling, "%s/dangling", base);
    snprintf(via_dangling, sizeof via_dangling, "%s/dangling/sub", base);
    snprintf(inside, sizeof inside, "%s/granted/out.o", base);
    ASSERT_EQ(symlink("/nonexistent-hull-1375/dir", dangling), 0);

    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    EXPECT_EQ(hl_tool_unveil_add(&ctx, dotdot, "rwc"), -1);
    EXPECT_EQ(hl_tool_unveil_add(&ctx, via_dangling, "rwc"), -1);
    EXPECT_EQ(ctx.count, 0);
    hl_tool_unveil_seal(&ctx);
    EXPECT_NE(hl_tool_unveil_check(&ctx, inside, 'w'), 0);
    EXPECT_NE(hl_tool_unveil_check(&ctx, base, 'r'), 0);

    hl_tool_unveil_free(&ctx);
    unlink(dangling);
    rmdir(base);
}

/* #1375, Windows under cosmocc 5.x: "/tmp" is the system drive's C:\tmp,
 * not the temp directory (4.0.2 mapped /tmp to GetTempPath()). A "/tmp"
 * grant covers the paths open() reaches under that spelling and nothing in
 * the real temp directory. Elsewhere /tmp is the temp directory. */
UTEST(tool, unveil_tmp_grant_on_windows_is_not_the_temp_dir)
{
    if (!hl_host_is_windows()) UTEST_SKIP("Windows path model");
    char td[HL_TEST_PATH_MAX];
    ASSERT_TRUE(hl_test_mkdtemp(td, sizeof td, "hull_wt") != NULL);
    char rtd[PATH_MAX];
    ASSERT_TRUE(realpath(td, rtd) != NULL);
    char rtmp[PATH_MAX];
    if (realpath("/tmp", rtmp) != NULL &&
        strncasecmp(rtd, rtmp, strlen(rtmp)) == 0)
        UTEST_SKIP("this host's temp directory is under /tmp");
    char in_td[PATH_MAX];
    snprintf(in_td, sizeof in_td, "%s/out.o", rtd);

    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    ASSERT_EQ(hl_tool_unveil_add(&ctx, "/tmp", "rwc"), 0);
    hl_tool_unveil_seal(&ctx);
    EXPECT_EQ(hl_tool_unveil_check(&ctx, "/tmp/hull-1375/out.o", 'w'), 0);
    EXPECT_NE(hl_tool_unveil_check(&ctx, in_td, 'r'), 0);
    EXPECT_NE(hl_tool_unveil_check(&ctx, in_td, 'w'), 0);
    hl_tool_unveil_free(&ctx);
    rmdir(td);
}

/* audit 8 M3: when a component is missing, realpath fails and the check
 * canonicalises through the nearest existing ancestor. It split on '/'
 * only, so on Windows - which splits on '\\' too and resolves ".." when it
 * opens the path - "<grant>/nx\..\..\secret" passed the prefix check and
 * read a file outside every grant. Refused on every host now (on a POSIX
 * host such a name is one harmless file, but nothing needs it). */
UTEST(tool, unveil_check_refuses_backslash_dotdot)
{
    char grant[HL_TEST_PATH_MAX];
    ASSERT_TRUE(hl_test_mkdtemp(grant, sizeof grant, "hull_bs") != NULL);
    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    hl_tool_unveil_add(&ctx, grant, "rwc");
    hl_tool_unveil_seal(&ctx);

    static const char *const bad[] = {
        "nx\\..\\..\\secret",            /* read outside, via a missing dir */
        "..\\written.txt",               /* create outside */
        "nx\\..\\..\\..\\Downloads\\evil\\cc.exe",
        "nx/sub\\..\\..\\..\\x",
        "nx\\.\\..\\..\\x",
        "nx/..",
        "nx/./x",
        NULL
    };
    char p[PATH_MAX];
    for (int i = 0; bad[i]; i++) {
        snprintf(p, sizeof p, "%s/%s", grant, bad[i]);
        EXPECT_NE(hl_tool_unveil_check(&ctx, p, 'r'), 0);
        EXPECT_NE(hl_tool_unveil_check(&ctx, p, 'w'), 0);
    }
    /* A backslash that climbs nothing stays inside the grant either way. */
    snprintf(p, sizeof p, "%s/nx\\sub\\file", grant);
    EXPECT_EQ(hl_tool_unveil_check(&ctx, p, 'w'), 0);
    snprintf(p, sizeof p, "%s/new.txt", grant);
    EXPECT_EQ(hl_tool_unveil_check(&ctx, p, 'w'), 0);

    hl_tool_unveil_free(&ctx);
    rmdir(grant);
}

UTEST(tool, unveil_check_new_directory_with_trailing_separator)
{
    char grant[HL_TEST_PATH_MAX], path[PATH_MAX];
    ASSERT_TRUE(hl_test_mkdtemp(grant, sizeof grant, "hull_newdir") != NULL);
    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    ASSERT_EQ(hl_tool_unveil_add(&ctx, grant, "rwc"), 0);
    hl_tool_unveil_seal(&ctx);
    ASSERT_TRUE((size_t)snprintf(path, sizeof path, "%s/build/", grant) < sizeof path);
    EXPECT_EQ(hl_tool_unveil_check(&ctx, path, 'w'), 0);
    EXPECT_EQ(hl_tool_unveil_check(&ctx, path, 'c'), 0);
    ASSERT_TRUE((size_t)snprintf(path, sizeof path, "%s/build/../outside/", grant) < sizeof path);
    EXPECT_NE(hl_tool_unveil_check(&ctx, path, 'w'), 0);
    hl_tool_unveil_free(&ctx);
    rmdir(grant);
}

UTEST(tool, unveil_check_windows_new_output)
{
    if (!hl_host_is_windows()) UTEST_SKIP("Windows path spellings");
    char grant[HL_TEST_PATH_MAX], resolved[PATH_MAX], native[PATH_MAX];
    ASSERT_TRUE(hl_test_mkdtemp(grant, sizeof grant, "hull_winout") != NULL);
    ASSERT_TRUE(realpath(grant, resolved) != NULL);
    if (resolved[0] == '/' && resolved[1] && resolved[2] == '/')
        ASSERT_TRUE((size_t)snprintf(native, sizeof native, "%c:%s",
                                   resolved[1], resolved + 2) < sizeof native);
    else
        ASSERT_TRUE((size_t)snprintf(native, sizeof native, "%s", resolved) < sizeof native);
    for (char *p = native; *p; p++) if (*p == '/') *p = '\\';

    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    ASSERT_EQ(hl_tool_unveil_add(&ctx, grant, "rwc"), 0);
    hl_tool_unveil_seal(&ctx);
    char path[PATH_MAX];
    ASSERT_TRUE((size_t)snprintf(path, sizeof path, "%s\\out.com", native) < sizeof path);
    EXPECT_EQ(hl_tool_unveil_check(&ctx, path, 'w'), 0);
    EXPECT_EQ(hl_tool_unveil_check(&ctx, path, 'c'), 0);
    ASSERT_TRUE((size_t)snprintf(path, sizeof path, "%s\\new\\nested\\out.com", native) < sizeof path);
    EXPECT_EQ(hl_tool_unveil_check(&ctx, path, 'w'), 0);
    static const char *const bad[] = {
        "new\\..\\..\\outside.com", "new\\.. \\outside.com",
        "new\\...\\outside.com", "new\\out.com:stream", NULL
    };
    for (int i = 0; bad[i]; i++) {
        ASSERT_TRUE((size_t)snprintf(path, sizeof path, "%s\\%s", native, bad[i]) < sizeof path);
        EXPECT_NE(hl_tool_unveil_check(&ctx, path, 'w'), 0);
    }
    hl_tool_unveil_free(&ctx);
    rmdir(grant);
}

UTEST(tool, unveil_enforcement_find_files)
{
    HlToolUnveilCtx ctx;
    hl_tool_unveil_init(&ctx);
    hl_tool_unveil_add(&ctx, "/tmp", "r");
    hl_tool_unveil_seal(&ctx);

    /* Should fail - /etc is not unveiled */
    char **files = hl_tool_find_files("/etc", "*.conf", &ctx);
    ASSERT_TRUE(files == NULL);
    hl_tool_unveil_free(&ctx);
}

UTEST(tool, find_files_null_args)
{
    ASSERT_TRUE(hl_tool_find_files(NULL, "*.lua", NULL) == NULL);
    ASSERT_TRUE(hl_tool_find_files("/tmp", NULL, NULL) == NULL);
}

UTEST(tool, copy_null_args)
{
    ASSERT_EQ(hl_tool_copy(NULL, "/tmp/dst", NULL), -1);
    ASSERT_EQ(hl_tool_copy("/tmp/src", NULL, NULL), -1);
}

UTEST(tool, rmdir_null_args)
{
    ASSERT_EQ(hl_tool_rmdir(NULL, NULL), -1);
}

/* ── audit 3 ───────────────────────────────────────────────────────── */

/* zig is admitted as a C driver; `zig run` / `zig build` / `zig test` run
 * code, so only the driver-ish subcommands may follow it. */
UTEST(tool, zig_runs_only_driver_subcommands)
{
    const char *ok_cc[]   = { "zig", "cc", "-c", "a.c", NULL };
    const char *ok_ver[]  = { "/opt/zig/zig", "version", NULL };
    const char *bad_run[] = { "zig", "run", "x.zig", NULL };
    const char *bad_bld[] = { "zig", "build", NULL };
    const char *bad_none[] = { "zig", NULL };
    EXPECT_EQ(hl_tool_validate_args(ok_cc), 0);
    EXPECT_EQ(hl_tool_validate_args(ok_ver), 0);
    EXPECT_NE(hl_tool_validate_args(bad_run), 0);
    EXPECT_NE(hl_tool_validate_args(bad_bld), 0);
    EXPECT_NE(hl_tool_validate_args(bad_none), 0);
}

/* --for-linker is -Xlinker spelled out; a linker spawned directly takes
 * its plugin options bare. */
UTEST(tool, linker_passthrough_and_plugins_are_refused)
{
    const char *a1[] = { "cc", "--for-linker", "--plugin=/tmp/x.so", NULL };
    const char *a2[] = { "cc", "--for-linker=--plugin=/tmp/x.so", NULL };
    const char *a3[] = { "ld.lld", "--plugin=/tmp/x.so", "a.o", NULL };
    const char *a4[] = { "ld.lld", "-plugin", "/tmp/x.so", "a.o", NULL };
    const char *a5[] = { "clang", "-fpass-plugin=/tmp/x.so", NULL };
    const char *a6[] = { "ld.lld", "--load-pass-plugin=/tmp/x.so", NULL };
    EXPECT_NE(hl_tool_validate_args(a1), 0);
    EXPECT_NE(hl_tool_validate_args(a2), 0);
    EXPECT_NE(hl_tool_validate_args(a3), 0);
    EXPECT_NE(hl_tool_validate_args(a4), 0);
    EXPECT_NE(hl_tool_validate_args(a5), 0);
    EXPECT_NE(hl_tool_validate_args(a6), 0);
}

UTEST_STATE();

int main(int argc, const char *const argv[])
{
    /* Resolved now, before any test changes directory: the spawn tests copy
     * this binary to run it as a child. */
    if (argc > 0 && argv[0] && !realpath(argv[0], g_self)) g_self[0] = '\0';
    return utest_main(argc, argv);
}
