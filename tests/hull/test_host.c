/*
 * test_host.c - host-OS facts and user-facing command rendering.
 *
 * Covers src/hull/shared/host.c: the single place Hull decides what host it is
 * on, what suffix a produced executable needs there, how to spell "run this"
 * in the host's shell, and how to split PATH.
 *
 * Two of these are REGRESSION tests for shipped Windows defects:
 *
 *   - PATH search used to split on ':' and join with '/', which shredded the
 *     drive letters in a Windows PATH and made every compiler probe in
 *     `hull doctor` report "not found" regardless of what was installed.
 *   - `hull build` produced an extensionless APE, which Windows will not
 *     execute; the artifact needs the ".com" suffix.
 *
 * The host is fixed at process level, so the platform-specific expectations
 * are asserted for whichever host the suite is compiled/run on, and the
 * host-INDEPENDENT invariants (which are the ones that actually protect the
 * cross-platform contract) are asserted unconditionally.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "utest.h"
#include "hull/shared/host.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>
#include <dirent.h>
#include "test_tmpdir.h"

/* ── Host identity ─────────────────────────────────────────────────── */

UTEST(host, is_windows_is_stable)
{
    /* Cached after the first call; a flapping answer would make artifact
     * naming non-deterministic within one build. */
    int a = hl_host_is_windows();
    int b = hl_host_is_windows();
    ASSERT_EQ(a, b);
    ASSERT_TRUE(a == 0 || a == 1);
}

UTEST(host, os_label_matches_is_windows)
{
    const char *os = hl_host_os();
    ASSERT_TRUE(os != NULL);
    if (hl_host_is_windows())
        ASSERT_STREQ("windows", os);
    else
        ASSERT_STRNE("windows", os);
}

UTEST(host, separators_follow_host)
{
    if (hl_host_is_windows()) {
        ASSERT_EQ(';',  hl_host_path_list_sep());
        ASSERT_EQ('\\', hl_host_dir_sep());
    } else {
        ASSERT_EQ(':', hl_host_path_list_sep());
        ASSERT_EQ('/', hl_host_dir_sep());
    }
}

/* ── Executable suffix ─────────────────────────────────────────────── */

UTEST(host, exe_suffix_is_com_on_windows_empty_elsewhere)
{
    const char *sfx = hl_host_exe_suffix();
    ASSERT_TRUE(sfx != NULL);          /* never NULL - callers concatenate it */
    if (hl_host_is_windows())
        ASSERT_STREQ(".com", sfx);
    else
        ASSERT_STREQ("", sfx);         /* POSIX naming must not regress */
}

/* ── Command rendering ─────────────────────────────────────────────── */

UTEST(host, render_exec_adds_a_current_directory_prefix)
{
    /* Neither PowerShell nor a POSIX shell searches the current directory,
     * so a bare name must never be printed as a runnable command. */
    char out[256];
    ASSERT_EQ(0, hl_host_render_exec("app", out, sizeof(out)));
    if (hl_host_is_windows())
        ASSERT_STREQ(".\\app", out);
    else
        ASSERT_STREQ("./app", out);
}

UTEST(host, render_exec_never_emits_a_bare_relative_name)
{
    /* The host-independent invariant: whatever the host, the rendered form is
     * not the bare input, and it carries an explicit prefix. */
    static const char *inputs[] = { "app", "app.com", "build/app", NULL };
    for (const char **p = inputs; *p; p++) {
        char out[256];
        ASSERT_EQ(0, hl_host_render_exec(*p, out, sizeof(out)));
        ASSERT_STRNE(*p, out);
        ASSERT_EQ('.', out[0]);
        ASSERT_TRUE(out[1] == '/' || out[1] == '\\');
    }
}

UTEST(host, render_exec_keeps_an_existing_prefix)
{
    char out[256];
    ASSERT_EQ(0, hl_host_render_exec("./app", out, sizeof(out)));
    if (hl_host_is_windows())
        ASSERT_STREQ(".\\app", out);   /* separators normalised, not doubled */
    else
        ASSERT_STREQ("./app", out);
}

UTEST(host, render_exec_passes_absolute_paths_through)
{
    char out[256];
    ASSERT_EQ(0, hl_host_render_exec("/usr/local/bin/app", out, sizeof(out)));
    /* An absolute path needs no current-directory prefix on either host. */
    ASSERT_TRUE(out[0] == '/' || out[0] == '\\');
    ASSERT_TRUE(strstr(out, "app") != NULL);
}

UTEST(host, render_exec_windows_uses_backslashes)
{
    char out[256];
    ASSERT_EQ(0, hl_host_render_exec("build/app.com", out, sizeof(out)));
    if (hl_host_is_windows()) {
        ASSERT_TRUE(strchr(out, '/') == NULL);
        ASSERT_STREQ(".\\build\\app.com", out);
    } else {
        ASSERT_STREQ("./build/app.com", out);
    }
}

UTEST(host, render_exec_rejects_bad_arguments)
{
    char out[8];
    ASSERT_EQ(-1, hl_host_render_exec(NULL, out, sizeof(out)));
    ASSERT_STREQ("", out);             /* never left uninitialised */
    ASSERT_EQ(-1, hl_host_render_exec("app", NULL, 16));
    ASSERT_EQ(-1, hl_host_render_exec("app", out, 0));
    /* Overflow is reported, not truncated into a wrong command. */
    ASSERT_EQ(-1, hl_host_render_exec("a-very-long-artifact-name", out,
                                      sizeof(out)));
    ASSERT_STREQ("", out);
}

UTEST(host, render_exec_quotes_a_path_with_spaces)
{
    /* REGRESSION: the rendering was printed bare, so a perfectly ordinary
     * Windows home directory produced `C:\Users\Jane Doe\myapp\app.com` -
     * which is not a command, it is two words. */
    char out[256];
    ASSERT_EQ(0, hl_host_render_exec("myapp/my app", out, sizeof(out)));
    if (hl_host_is_windows())
        /* PowerShell executes a quoted string only via the call operator. */
        ASSERT_STREQ("& '.\\myapp\\my app'", out);
    else
        ASSERT_STREQ("'./myapp/my app'", out);
}

UTEST(host, render_exec_quotes_an_absolute_path_with_spaces)
{
    char out[256];
    if (hl_host_is_windows()) {
        ASSERT_EQ(0, hl_host_render_exec("C:/Users/Jane Doe/myapp/app.com",
                                         out, sizeof(out)));
        ASSERT_STREQ("& 'C:\\Users\\Jane Doe\\myapp\\app.com'", out);
    } else {
        ASSERT_EQ(0, hl_host_render_exec("/home/jane doe/myapp/app",
                                         out, sizeof(out)));
        ASSERT_STREQ("'/home/jane doe/myapp/app'", out);
    }
}

UTEST(host, render_exec_escapes_an_embedded_quote)
{
    /* A single quote is legal in a filename on both hosts, and it is the one
     * byte that could break OUT of the quoting we just added. */
    char out[256];
    ASSERT_EQ(0, hl_host_render_exec("o'brien/my app", out, sizeof(out)));
    if (hl_host_is_windows())
        ASSERT_STREQ("& '.\\o''brien\\my app'", out);   /* doubled */
    else
        ASSERT_STREQ("'./o'\\''brien/my app'", out);    /* close-escape-reopen */
}

UTEST(host, render_exec_leaves_ordinary_paths_unquoted)
{
    /* Quoting is only for paths that need it: the common case must stay
     * exactly as it reads today, or every "run it with" line in the docs and
     * the e2e assertions would change shape. */
    static const char *inputs[] = {
        "app", "app.com", "build/app", "firstrun/app.com",
        "/tmp/hull-e2e.XYZ/app/app", "my-app_v2.0/app", NULL
    };
    for (const char **p = inputs; *p; p++) {
        char out[256];
        ASSERT_EQ(0, hl_host_render_exec(*p, out, sizeof(out)));
        ASSERT_TRUE(strchr(out, '\'') == NULL);
        ASSERT_TRUE(strchr(out, '&') == NULL);
    }
}

UTEST(host, render_exec_reports_overflow_when_quoting)
{
    /* The quoted form is longer than the input, so the bound must be checked
     * against what is actually emitted - never truncated into a command that
     * names a different file (or has an unterminated quote). */
    char out[12];
    ASSERT_EQ(-1, hl_host_render_exec("a directory/with a long name/app",
                                      out, sizeof(out)));
    ASSERT_STREQ("", out);
}

/* ── PATH search ───────────────────────────────────────────────────── */

UTEST(host, tool_name_takes_the_basename_on_either_separator)
{
    char out[64];
    /* The defect: splitting on '/' alone leaves a Windows path whole, so the
     * "name" recorded in package.sig was an absolute path off one machine. */
    ASSERT_EQ(0, hl_host_tool_name("C:\\msys64\\ucrt64\\bin\\gcc.exe", out, sizeof(out)));
    ASSERT_STREQ("gcc", out);
    ASSERT_EQ(0, hl_host_tool_name("/usr/bin/gcc", out, sizeof(out)));
    ASSERT_STREQ("gcc", out);
    ASSERT_EQ(0, hl_host_tool_name("/C/Users/x/.hull/tools/cosmocc/bin/cosmocc", out, sizeof(out)));
    ASSERT_STREQ("cosmocc", out);
    /* Mixed separators: the LAST one wins, whichever it is. */
    ASSERT_EQ(0, hl_host_tool_name("C:/tools\\bin/cc", out, sizeof(out)));
    ASSERT_STREQ("cc", out);
}

UTEST(host, tool_name_drops_only_a_trailing_exe_or_com)
{
    char out[64];
    ASSERT_EQ(0, hl_host_tool_name("cc.exe", out, sizeof(out)));
    ASSERT_STREQ("cc", out);
    ASSERT_EQ(0, hl_host_tool_name("hull.com", out, sizeof(out)));
    ASSERT_STREQ("hull", out);
    /* Not an extension, not stripped. */
    ASSERT_EQ(0, hl_host_tool_name("gcc-14", out, sizeof(out)));
    ASSERT_STREQ("gcc-14", out);
    ASSERT_EQ(0, hl_host_tool_name("exe", out, sizeof(out)));
    ASSERT_STREQ("exe", out);
    ASSERT_EQ(0, hl_host_tool_name(".exe", out, sizeof(out)));
    ASSERT_STREQ(".exe", out);      /* nothing would be left; leave it alone */
    /* Mid-string, not trailing. */
    ASSERT_EQ(0, hl_host_tool_name("cc.exe.bak", out, sizeof(out)));
    ASSERT_STREQ("cc.exe.bak", out);
    /* Case-sensitive, matching the comparisons this feeds. */
    ASSERT_EQ(0, hl_host_tool_name("CC.EXE", out, sizeof(out)));
    ASSERT_STREQ("CC.EXE", out);
}

UTEST(host, tool_name_rejects_rather_than_truncates)
{
    /* A truncated name could match a DIFFERENT tool, so an over-long one is
     * refused and the caller decides what to do. */
    char small[4];
    ASSERT_EQ(-1, hl_host_tool_name("/usr/bin/clang", small, sizeof(small)));
    ASSERT_STREQ("", small);

    char out[64];
    ASSERT_EQ(-1, hl_host_tool_name(NULL, out, sizeof(out)));
    ASSERT_STREQ("", out);
    ASSERT_EQ(-1, hl_host_tool_name("cc", NULL, 16));
    ASSERT_EQ(-1, hl_host_tool_name("cc", out, 0));
}

UTEST(host, tool_name_handles_a_trailing_separator)
{
    /* Degenerate but must not read past the end: the basename is empty. */
    char out[64];
    ASSERT_EQ(0, hl_host_tool_name("/usr/bin/", out, sizeof(out)));
    ASSERT_STREQ("", out);
}

UTEST(host, find_in_path_rejects_bad_arguments)
{
    char out[64];
    ASSERT_EQ(0, hl_host_find_in_path(NULL, out, sizeof(out)));
    ASSERT_EQ(0, hl_host_find_in_path("", out, sizeof(out)));
    ASSERT_EQ(0, hl_host_find_in_path("x", NULL, 16));
    ASSERT_EQ(0, hl_host_find_in_path("x", out, 0));
}

UTEST(host, find_in_path_misses_cleanly)
{
    char out[512];
    out[0] = 'X';
    ASSERT_EQ(0, hl_host_find_in_path(
        "hull-definitely-not-a-real-binary-zzz", out, sizeof(out)));
    ASSERT_STREQ("", out);             /* miss clears the buffer */
}

/* Create a temp directory holding an executable probe file. Returns 1 on
 * success, 0 if the environment will not allow it (the caller then skips).
 *
 * Deliberately POSIX calls rather than system("mkdir -p") / system("chmod +x"):
 * a Cosmopolitan APE on Windows has no /bin/sh, so every shelling-out test
 * SKIPPED there - on the one platform whose PATH handling these tests exist to
 * pin. mkdir/fopen/chmod work on every host Hull runs on. */
static int host_make_probe(const char *tag, char *dir, size_t dir_sz,
                           const char *leaf)
{
    if (hl_test_path(dir, dir_sz, "hull-host-%s", tag) != 0) return 0;

    if (mkdir(dir, 0755) != 0 && errno != EEXIST) return 0;

    char exe[700];
    snprintf(exe, sizeof(exe), "%s/%s", dir, leaf);
    FILE *f = fopen(exe, "w");
    if (!f) return 0;
    fputs("#!/bin/sh\nexit 0\n", f);
    fclose(f);
    return chmod(exe, 0755) == 0;
}

/* Best-effort teardown for host_make_probe. */
static void host_drop_probe(const char *dir, const char *leaf)
{
    char exe[700];
    snprintf(exe, sizeof(exe), "%s/%s", dir, leaf);
    (void)unlink(exe);
    (void)rmdir(dir);
}

UTEST(host, find_in_path_finds_a_real_executable)
{
    /* Use a directory we control, joined with the HOST separator, so the test
     * does not depend on what happens to be installed. The point is that
     * splitting/joining works AT ALL: the shipped bug made this return 0 for
     * everything on Windows. hl_host_find_in_path_ex takes the search list
     * explicitly, so no environment mutation is needed. */
    char dir[512];
    if (!host_make_probe("test", dir, sizeof(dir), "hulltestprobe"))
        UTEST_SKIP("cannot create a temp probe");

    char list[2048];
    snprintf(list, sizeof(list), "%s%c%s", dir, hl_host_path_list_sep(),
             "/nonexistent-hull-dir");

    char out[700];
    int found = hl_host_find_in_path_ex(list, "hulltestprobe",
                                        out, sizeof(out));
    host_drop_probe(dir, "hulltestprobe");

    ASSERT_EQ(1, found);
    ASSERT_TRUE(strstr(out, "hulltestprobe") != NULL);
}

/* Audit 24: a spawned tool inherited the raw PATH, and searches it itself
 * (gcc runs `as` / collect2 through it, an empty entry meaning ./; clang
 * honours "."). The child's PATH keeps only the absolute components. */
UTEST(host, path_absolute_only_drops_cwd_relative_components)
{
    char *p = hl_host_path_absolute_only("/usr/bin:.::rel/bin:/opt/x/bin:");
    ASSERT_TRUE(p != NULL);
    EXPECT_STREQ(p, "/usr/bin:/opt/x/bin");
    free(p);
    p = hl_host_path_absolute_only(".:..:bin:");
    ASSERT_TRUE(p != NULL);
    EXPECT_STREQ(p, "");
    free(p);
    p = hl_host_path_absolute_only("");
    ASSERT_TRUE(p != NULL);
    EXPECT_STREQ(p, "");
    free(p);
    p = hl_host_path_absolute_only("/a");
    ASSERT_TRUE(p != NULL);
    EXPECT_STREQ(p, "/a");
    free(p);
    EXPECT_TRUE(hl_host_path_absolute_only(NULL) == NULL);
    /* A ';' list keeps its separator (a Windows-shaped PATH). */
    p = hl_host_path_absolute_only("/a;.;;/b");
    ASSERT_TRUE(p != NULL);
    EXPECT_STREQ(p, "/a;/b");
    free(p);
}

UTEST(host, is_batch_file_only_on_windows)
{
    /* audit 18: a .bat / .cmd spawn runs under cmd.exe, which re-parses the
     * arguments. Only Windows treats the extension that way. */
    int win = hl_host_is_windows();
    ASSERT_EQ(win, hl_host_is_batch_file("cc.bat"));
    ASSERT_EQ(win, hl_host_is_batch_file("C:\\tools\\CC.CMD"));
    ASSERT_EQ(win, hl_host_is_batch_file("/C/tools/cc.Bat. "));
    ASSERT_EQ(0, hl_host_is_batch_file("cc.exe"));
    ASSERT_EQ(0, hl_host_is_batch_file("cc"));
    ASSERT_EQ(0, hl_host_is_batch_file("bat"));
    ASSERT_EQ(0, hl_host_is_batch_file("cc.batx"));
    ASSERT_EQ(0, hl_host_is_batch_file(NULL));
}

UTEST(host, find_in_path_never_resolves_a_batch_file)
{
    /* audit 18: on Windows the walker tried ".bat" / ".cmd" after ".exe" /
     * ".com", so a spawn of `cc` could run cc.bat through cmd.exe. Now a
     * batch file is never a hit - by its bare name or named outright. */
    char dir[512];
    if (!host_make_probe("batch", dir, sizeof(dir), "hullbatprobe.bat"))
        UTEST_SKIP("cannot create a temp probe");
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "%s/hullbatprobe.cmd", dir);
    FILE *f = fopen(cmd, "w");
    if (f) { fputs("@exit 0\r\n", f); fclose(f); (void)chmod(cmd, 0755); }

    char out[700];
    int bare_bat = hl_host_find_in_path_ex(dir, "hullbatprobe", out, sizeof(out));
    int named    = hl_host_find_in_path_ex(dir, "hullbatprobe.bat", out, sizeof(out));
    int named_c  = hl_host_find_in_path_ex(dir, "hullbatprobe.cmd", out, sizeof(out));
    (void)unlink(cmd);
    host_drop_probe(dir, "hullbatprobe.bat");

    ASSERT_EQ(0, bare_bat);           /* no extension probing reaches it */
    if (hl_host_is_windows()) {
        ASSERT_EQ(0, named);
        ASSERT_EQ(0, named_c);
    } else {
        /* Off Windows the extension means nothing: an exact name is a file. */
        ASSERT_EQ(1, named);
        ASSERT_EQ(1, named_c);
    }
}

UTEST(host, find_in_path_splits_a_posix_shaped_list_on_any_host)
{
    /* THE WINDOWS BUG, in one assertion. A Cosmopolitan APE on Windows is
     * handed a POSIX-shaped PATH by its own runtime - measured on Windows 11:
     *
     *   PATH=/C/Users/.../ft_gcc:/C/Program Files (x86)/.../bin:...
     *
     * Inferring ';' from the host collapsed that entire list into one nonsense
     * component, so `hull doctor` reported every compiler missing however many
     * were installed. The separator has to come from the list, not the host,
     * which is what makes this pass on Windows as well as POSIX. */
    char dir[512];
    if (!host_make_probe("posixlist", dir, sizeof(dir), "hullprobeposix"))
        UTEST_SKIP("cannot create a temp probe");

    /* Colon-separated, forward slashes, and a component with a space in it -
     * the exact shape measured above. */
    char list[2048];
    snprintf(list, sizeof(list), "/C/Program Files (x86)/nowhere:%s", dir);

    char out[700];
    int found = hl_host_find_in_path_ex(list, "hullprobeposix",
                                        out, sizeof(out));

    host_drop_probe(dir, "hullprobeposix");
    ASSERT_EQ(1, found);
    /* Composed with the COMPONENT's separator, so it stays POSIX-shaped. */
    ASSERT_TRUE(strstr(out, "hull-host-posixlist/hullprobeposix") != NULL);
}

UTEST(host, find_in_path_splits_a_win32_shaped_list_on_semicolons)
{
    /* The mirror: a genuine Win32 list must still split on ';', and its ':'
     * drive letters must survive. Nothing here exists, so the assertion is
     * about not crashing and not reporting a bogus hit - the components are
     * the point, not the miss. */
    char out[512];
    ASSERT_EQ(0, hl_host_find_in_path_ex(
        "C:\\tools;C:\\Program Files\\LLVM\\bin;D:\\bin",
        "hull-definitely-not-a-real-binary-zzz", out, sizeof(out)));
    ASSERT_STREQ("", out);
}

UTEST(host, find_in_path_keeps_a_single_win32_component_whole)
{
    /* A one-entry Win32 PATH carries no ';' but does carry the drive letter's
     * ':'. Splitting on ':' there would shred `C:\tools` into `C` and
     * `\tools`, so a lone drive-prefixed entry must be left whole. Again a
     * clean miss is the observable; the point is that it does not split. */
    char out[512];
    ASSERT_EQ(0, hl_host_find_in_path_ex(
        "C:\\tools", "hull-definitely-not-a-real-binary-zzz",
        out, sizeof(out)));
    ASSERT_STREQ("", out);
}

UTEST(host, find_in_path_skips_empty_components)
{
    /* A leading / duplicated / trailing separator (very common on Windows)
     * must not abort the walk or probe the current directory. */
    char sep = hl_host_path_list_sep();
    char list[256];
    snprintf(list, sizeof(list), "%c%c/nonexistent-hull-dir%c", sep, sep, sep);

    char out[512];
    ASSERT_EQ(0, hl_host_find_in_path_ex(
        list, "hull-definitely-not-a-real-binary-zzz", out, sizeof(out)));
    ASSERT_STREQ("", out);
}

/* audit 8 c_caps L3: "." and relative components name directories under the
 * cwd - the app directory a build runs in - so a repo shipping `cc` ran as
 * the compiler for anyone whose PATH held ".". Skipped like empty ones; the
 * same directory spelled absolute is still searched. */
UTEST(host, find_in_path_skips_relative_components)
{
    char dir[512];
    if (!host_make_probe("rel", dir, sizeof(dir), "hullrelprobe"))
        UTEST_SKIP("cannot create a temp probe");
    char saved[1024];
    if (!getcwd(saved, sizeof saved) || chdir(dir) != 0) {
        host_drop_probe(dir, "hullrelprobe");
        UTEST_SKIP("cannot enter the probe directory");
    }

    char sep = hl_host_path_list_sep();
    char list[256];
    char out[700];
    snprintf(list, sizeof(list), ".%c./%c..%c/nonexistent-hull-dir", sep, sep, sep);
    int rel = hl_host_find_in_path_ex(list, "hullrelprobe", out, sizeof(out));
    int abs_found = hl_host_find_in_path_ex(dir, "hullrelprobe", out, sizeof(out));

    if (chdir(saved) != 0) { /* nothing better to do */ }
    host_drop_probe(dir, "hullrelprobe");
    EXPECT_EQ(0, rel);
    EXPECT_EQ(1, abs_found);
}

UTEST(host, find_in_path_ex_handles_an_empty_or_null_list)
{
    char out[64];
    ASSERT_EQ(0, hl_host_find_in_path_ex(NULL, "sh", out, sizeof(out)));
    ASSERT_EQ(0, hl_host_find_in_path_ex("",   "sh", out, sizeof(out)));
}

UTEST(host, find_in_path_ex_does_not_shred_windows_style_components)
{
    /* The shipped defect in one assertion. A Windows-shaped search list whose
     * components embed a colon must not make the walk crash or report a bogus
     * hit. On Windows the ';' split keeps `C:\tools` whole; on a POSIX host
     * ':' is the separator and the same string legitimately splits - either
     * way the answer for a name that does not exist is a clean miss. */
    char out[512];
    int rc = hl_host_find_in_path_ex("C:\\tools;C:\\other",
                                     "hull-definitely-not-a-real-binary-zzz",
                                     out, sizeof(out));
    ASSERT_EQ(0, rc);
    ASSERT_STREQ("", out);
}

UTEST(host, find_in_path_has_no_fixed_length_cap)
{
    /* An earlier revision copied PATH into a fixed 8 KB stack buffer, which
     * silently dropped everything past the cap. A Windows user PATH is a
     * registry value that can legitimately run to tens of KB, so a real
     * toolchain in a late entry would report as "not found" - the very bug
     * this function exists to fix. Bury a findable directory past 32 KB of
     * padding and require it to still resolve. */
    char dir[512];
    if (!host_make_probe("longpath", dir, sizeof(dir), "hulllongprobe"))
        UTEST_SKIP("cannot create a temp probe");

    size_t cap = 40000;
    char *list = (char *)malloc(cap);
    ASSERT_TRUE(list != NULL);
    char sep = hl_host_path_list_sep();
    size_t n = 0;
    /* ~32 KB of decoy components, then the real one LAST. */
    while (n < 32000) {
        int w = snprintf(list + n, cap - n, "/nonexistent-hull-pad-%zu%c", n, sep);
        if (w <= 0 || (size_t)w >= cap - n) break;
        n += (size_t)w;
    }
    snprintf(list + n, cap - n, "%s", dir);

    char out[700];
    int found = hl_host_find_in_path_ex(list, "hulllongprobe", out, sizeof(out));

    free(list);
    host_drop_probe(dir, "hulllongprobe");

    ASSERT_EQ(1, found);
    ASSERT_TRUE(strstr(out, "hulllongprobe") != NULL);
}

UTEST(host, find_in_path_never_probes_the_current_directory)
{
    /* An empty PATH component must not be joined into a cwd-relative
     * candidate: a file dropped in the process's working directory could
     * otherwise shadow a real toolchain binary. Build a list that is nothing
     * BUT empty components and assert a name that exists in the cwd is not
     * resolved through them. */
    FILE *f = fopen("hullcwdprobe", "w");
    if (!f) { UTEST_SKIP("cannot write into the working directory"); }
    fputs("#!/bin/sh\nexit 0\n", f);
    fclose(f);
    (void)chmod("hullcwdprobe", 0755);

    char sep = hl_host_path_list_sep();
    char list[32];
    snprintf(list, sizeof(list), "%c%c%c", sep, sep, sep);

    char out[512];
    int found = hl_host_find_in_path_ex(list, "hullcwdprobe", out, sizeof(out));

    remove("hullcwdprobe");

    ASSERT_EQ(0, found);
    ASSERT_STREQ("", out);
}

UTEST(host, find_in_path_leaves_out_empty_when_the_buffer_is_too_small)
{
    /* Contract: a 0 return means "not resolved" and MUST leave `out` empty.
     * snprintf writes a truncated string before reporting overflow, so the
     * too-small-buffer path has to clear it explicitly - otherwise a caller
     * that ignores the return value (or logs the buffer on a miss) gets a
     * truncated path, which names a DIFFERENT file than the one found. */
    char dir[512];
    if (!host_make_probe("small", dir, sizeof(dir), "hullsmallprobe"))
        UTEST_SKIP("cannot create a temp probe");

    /* Deliberately far too small to hold the resolved path. */
    char small[8];
    memset(small, 'X', sizeof(small));
    int found = hl_host_find_in_path_ex(dir, "hullsmallprobe",
                                        small, sizeof(small));

    host_drop_probe(dir, "hullsmallprobe");

    ASSERT_EQ(0, found);          /* cannot report a path that does not fit */
    ASSERT_STREQ("", small);      /* and must not leave a truncated one */
}

/* -- Path form (drive letter -> rooted) ---------------------------- */

/*
 * REGRESSION: an MSYS2 / Git Bash shell rewrites a POSIX argument handed to
 * a native program into "D:/a/app/data.db". The OS layer accepts that form
 * (measured: open/stat/mkdir all succeed), but SQLite's unix VFS tests for a
 * leading '/' to decide absolute-vs-relative, so it prepended the cwd and
 * failed with "cannot open database D:/a/app/data.db" on a path that exists.
 * Five e2e suites failed this way on Windows before the rewrite landed.
 */

UTEST(host, normalize_path_rejects_bad_arguments)
{
    char buf[64];
    ASSERT_EQ(-1, hl_host_normalize_path(NULL, buf, sizeof buf));
    ASSERT_STREQ("", buf);
    ASSERT_EQ(-1, hl_host_normalize_path("/tmp/x", NULL, sizeof buf));
    ASSERT_EQ(-1, hl_host_normalize_path("/tmp/x", buf, 0));
}

UTEST(host, normalize_path_reports_overflow_rather_than_truncating)
{
    char small[4];
    ASSERT_EQ(-1, hl_host_normalize_path("/a/much/longer/path", small, sizeof small));
    ASSERT_STREQ("", small);
}

UTEST(host, normalize_path_passes_posix_paths_through_on_every_host)
{
    /* Host-INDEPENDENT: a rooted POSIX path is already the target form, and
     * a relative one has no drive letter to rewrite. Neither may change on
     * ANY host - this is the invariant that protects Linux and macOS. */
    char buf[HL_HOST_PATH_MAX];
    ASSERT_EQ(0, hl_host_normalize_path("/var/db/data.db", buf, sizeof buf));
    ASSERT_STREQ("/var/db/data.db", buf);
    ASSERT_EQ(0, hl_host_normalize_path("data.db", buf, sizeof buf));
    ASSERT_STREQ("data.db", buf);
    ASSERT_EQ(0, hl_host_normalize_path("./sub/data.db", buf, sizeof buf));
    ASSERT_STREQ("./sub/data.db", buf);
    ASSERT_EQ(0, hl_host_normalize_path("", buf, sizeof buf));
    ASSERT_STREQ("", buf);
}

UTEST(host, normalize_path_never_touches_a_uri_scheme)
{
    /* A drive letter is ONE character before the ':'. Every real URI scheme
     * is longer, so a DSN must survive verbatim on every host - otherwise
     * this helper would corrupt the postgres/mysql connection strings that
     * flow through the same open path. */
    char buf[HL_HOST_PATH_MAX];
    static const char *const dsns[] = {
        "postgres://user@host/db", "postgresql://h/db", "mysql://h/db",
        "mariadb://h/db", "sqlite://relative.db", "file:data.db",
        "duckdb://x.duckdb", ":memory:",
    };
    for (size_t i = 0; i < sizeof dsns / sizeof *dsns; i++) {
        ASSERT_EQ(0, hl_host_normalize_path(dsns[i], buf, sizeof buf));
        ASSERT_STREQ(dsns[i], buf);
    }
}

UTEST(host, normalize_path_rewrites_a_drive_letter_on_windows_only)
{
    char buf[HL_HOST_PATH_MAX];
    int rc = hl_host_normalize_path("D:/a/app/data.db", buf, sizeof buf);
    if (hl_host_is_windows()) {
        ASSERT_EQ(1, rc);
        ASSERT_STREQ("/D/a/app/data.db", buf);
    } else {
        /* Off Windows the mixed form is not a path; rewriting it would
         * corrupt a legal (if odd) relative filename. */
        ASSERT_EQ(0, rc);
        ASSERT_STREQ("D:/a/app/data.db", buf);
    }
}

UTEST(host, normalize_path_folds_backslashes_in_the_drive_case)
{
    char buf[HL_HOST_PATH_MAX];
    int rc = hl_host_normalize_path("D:\\a\\app\\data.db", buf, sizeof buf);
    if (hl_host_is_windows()) {
        ASSERT_EQ(1, rc);
        ASSERT_STREQ("/D/a/app/data.db", buf);
    } else {
        ASSERT_EQ(0, rc);
    }
}

UTEST(host, normalize_path_leaves_a_lone_backslash_name_alone)
{
    /* Backslashes are folded ONLY in the drive-letter case. A POSIX file may
     * legitimately contain one, and silently rewriting it would address a
     * different file. */
    char buf[HL_HOST_PATH_MAX];
    const char *odd = "/tmp/we\\ird/name.db";
    ASSERT_EQ(0, hl_host_normalize_path(odd, buf, sizeof buf));
    ASSERT_STREQ(odd, buf);
}

UTEST(host, normalize_path_accepts_either_drive_letter_case)
{
    if (!hl_host_is_windows()) return;   /* rewrite is Windows-only */
    char buf[HL_HOST_PATH_MAX];
    ASSERT_EQ(1, hl_host_normalize_path("c:/x/y", buf, sizeof buf));
    ASSERT_STREQ("/C/x/y", buf);
    ASSERT_EQ(1, hl_host_normalize_path("C:/x/y", buf, sizeof buf));
    ASSERT_STREQ("/C/x/y", buf);
}

/* -- Process identity (#1375) -- */

/* A child that sends its own identity up a pipe, then waits for a byte (or
 * EOF) before exiting with @p code. */
static pid_t spawn_identified(HlProcId *out, int *release_fd, int code)
{
    int up[2], down[2];
    if (pipe(up) != 0) return -1;
    if (pipe(down) != 0) { close(up[0]); close(up[1]); return -1; }
    pid_t c = fork();
    if (c < 0) return -1;
    if (c == 0) {
        close(up[0]); close(down[1]);
        HlProcId me;
        hl_proc_id_self(&me);
        ssize_t w = write(up[1], &me, sizeof me); (void)w;
        close(up[1]);
        char b;
        ssize_t r = read(down[0], &b, 1); (void)r;
        _exit(code);
    }
    close(up[1]); close(down[0]);
    ssize_t r = read(up[0], out, sizeof *out);
    close(up[0]);
    *release_fd = down[1];
    return r == (ssize_t)sizeof *out ? c : -1;
}

/* The dev-session check behind `hull agent errors` / `inspect`: a killed
 * supervisor's record must stop verifying. Checked on the recorded identity:
 * under Cosmopolitan 5.x on Windows getpid() is not the Win32 id, and every
 * host reuses pids. */
UTEST(host, pid_alive_tells_a_running_process_from_a_gone_one)
{
    HlProcId self;
    ASSERT_EQ(0, hl_proc_id_self(&self));
    EXPECT_EQ((long)getpid(), self.pid);
    EXPECT_GT(self.native_pid, 0);
    EXPECT_EQ(HL_PROC_ALIVE, hl_proc_id_check(&self));

    HlProcId none = { 0, 0, 0 }, neg = { -5, 0, 0 };
    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&none));   /* malformed */
    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&neg));

    /* Normal termination: alive while it runs, dead once reaped. */
    HlProcId kid;
    int rel = -1;
    pid_t c = spawn_identified(&kid, &rel, 0);
    ASSERT_GT(c, 0);
    EXPECT_EQ((long)c, kid.pid);
    EXPECT_EQ(HL_PROC_ALIVE, hl_proc_id_check(&kid));   /* another process */
    close(rel);
    int st = 0;
    ASSERT_EQ(c, waitpid(c, &st, 0));
    EXPECT_EQ(HL_PROC_DEAD, hl_proc_id_check(&kid));
}

UTEST(host, proc_id_forced_termination_is_dead)
{
    HlProcId kid;
    int rel = -1;
    pid_t c = spawn_identified(&kid, &rel, 0);
    ASSERT_GT(c, 0);
    EXPECT_EQ(HL_PROC_ALIVE, hl_proc_id_check(&kid));
    ASSERT_EQ(0, kill(c, SIGKILL));
    int st = 0;
    ASSERT_EQ(c, waitpid(c, &st, 0));
    close(rel);
    EXPECT_EQ(HL_PROC_DEAD, hl_proc_id_check(&kid));
}

/* PID reuse: the same id with another creation time is another process. */
UTEST(host, proc_id_reused_id_is_dead)
{
    HlProcId self;
    ASSERT_EQ(0, hl_proc_id_self(&self));
    if (self.start == 0) UTEST_SKIP("no process start-time source on this host");
    HlProcId other = self;
    other.start = self.start + 1;
    EXPECT_EQ(HL_PROC_DEAD, hl_proc_id_check(&other));
    other.start = self.start - 1;
    EXPECT_EQ(HL_PROC_DEAD, hl_proc_id_check(&other));
}

/* A record written before identities were recorded (a bare pid): it can be
 * shown dead, never alive - on Windows not even dead, since a bare pid may
 * be a Cosmopolitan or a Win32 id. */
UTEST(host, proc_id_legacy_record_is_never_alive)
{
    HlProcId legacy;
    ASSERT_EQ(0, hl_proc_id_parse("12345", 5, &legacy));
    EXPECT_EQ(12345, legacy.pid);
    EXPECT_EQ(0, legacy.native_pid);
    EXPECT_EQ(0ULL, legacy.start);

    HlProcId self_legacy = { (long)getpid(), 0, 0 }, me;
    ASSERT_EQ(0, hl_proc_id_self(&me));
    /* Where a start-time source exists a start-less record is insufficient;
     * where none exists (native BSDs, cosmo on macOS / a BSD) the pid is the
     * identity and kill(pid, 0) decides. */
    EXPECT_EQ(me.start != 0 ? HL_PROC_UNKNOWN : HL_PROC_ALIVE, hl_proc_id_check(&self_legacy));

    HlProcId kid;
    int rel = -1;
    pid_t c = spawn_identified(&kid, &rel, 0);
    ASSERT_GT(c, 0);
    close(rel);
    int st = 0;
    ASSERT_EQ(c, waitpid(c, &st, 0));
    HlProcId kid_legacy = { kid.pid, 0, 0 };
    if (hl_host_is_windows())
        EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&kid_legacy));
    else
        EXPECT_EQ(HL_PROC_DEAD, hl_proc_id_check(&kid_legacy));
}

/* The decision table, platform-neutral: an inaccessible process (it exists,
 * nothing more can be read) is unknown, never alive or dead. */
/* A Linux host with no /proc mounted: every stat file reads ENOENT. That is
 * never "dead" unless kill(pid, 0) agrees (ESRCH), so a live process is not
 * read as gone and nothing is cleaned up for it. */
UTEST(host, proc_id_without_procfs_is_not_dead)
{
#if defined(__linux__) || defined(__COSMOPOLITAN__)
    HlProcId self, kid;
    ASSERT_EQ(0, hl_proc_id_self(&self));
    if (self.start == 0) UTEST_SKIP("no /proc start-time source here");
    int rel = -1;
    pid_t c = spawn_identified(&kid, &rel, 0);
    ASSERT_GT(c, 0);
    char empty[HL_TEST_PATH_MAX];
    ASSERT_TRUE(hl_test_mkdtemp(empty, sizeof empty, "hull_noproc") != NULL);
    hl_host_test_proc_root(empty);
    EXPECT_NE(HL_PROC_DEAD, hl_proc_id_check(&self));
    EXPECT_NE(HL_PROC_DEAD, hl_proc_id_check(&kid));     /* alive, uninspectable */
    close(rel);
    int st = 0;
    ASSERT_EQ(c, waitpid(c, &st, 0));
    EXPECT_EQ(HL_PROC_DEAD, hl_proc_id_check(&kid));     /* ESRCH: gone */
    hl_host_test_proc_root(NULL);
    rmdir(empty);
#else
    UTEST_SKIP("no procfs probe on this host");
#endif
}

/* Linux reports a start time shifted by the READER's time-namespace
 * boottime offset. Hull takes its own offset off every start time it reads,
 * so a record compares the same from any time namespace; an offset it cannot
 * read exactly leaves the start unread - unknown, never dead. Modelled with a
 * fake /proc holding this process's stat and a self/timens_offsets. */
#if defined(__linux__) || defined(__COSMOPOLITAN__)
static int fake_proc_write_st(const char *root, const char *off,
                              unsigned long long start)
{
    char d[HL_TEST_PATH_MAX], f[HL_TEST_PATH_MAX];
    snprintf(d, sizeof d, "%s/%ld", root, (long)getpid());
    if (mkdir(d, 0700) != 0 && errno != EEXIST) return -1;
    snprintf(f, sizeof f, "%s/stat", d);
    FILE *fp = fopen(f, "w");
    if (!fp) return -1;
    fprintf(fp, "%ld (a) b) S", (long)getpid());
    for (int i = 4; i < 22; i++) fprintf(fp, " 0");
    fprintf(fp, " %llu 0 0\n", start);
    fclose(fp);
    snprintf(d, sizeof d, "%s/self", root);
    if (mkdir(d, 0700) != 0 && errno != EEXIST) return -1;
    snprintf(f, sizeof f, "%s/self/timens_offsets", root);
    if (!off) { unlink(f); return 0; }
    if (!(fp = fopen(f, "w"))) return -1;
    fputs(off, fp);
    fclose(fp);
    return 0;
}

static int fake_proc_write(const char *root, const char *off)
{
    return fake_proc_write_st(root, off, 50000);
}
#endif

UTEST(host, proc_id_start_time_is_time_namespace_independent)
{
#if defined(__linux__) || defined(__COSMOPOLITAN__)
    if (hl_host_is_windows()) UTEST_SKIP("not probed through /proc");
    HlProcId self;
    ASSERT_EQ(0, hl_proc_id_self(&self));
    if (self.start == 0) UTEST_SKIP("no /proc start-time source here");
    long tck = sysconf(_SC_CLK_TCK);
    ASSERT_GT(tck, 0);
    char root[HL_TEST_PATH_MAX];
    ASSERT_TRUE(hl_test_mkdtemp(root, sizeof root, "hull_timens") != NULL);
    hl_host_test_proc_root(root);
    long me = (long)getpid();
    HlProcId raw = { me, me, 50000 };
    HlProcId shifted = { me, me, (unsigned long long)(50000 - 3 * tck) };

    ASSERT_EQ(0, fake_proc_write(root, NULL));              /* no time namespaces */
    EXPECT_EQ(HL_PROC_ALIVE, hl_proc_id_check(&raw));
    ASSERT_EQ(0, fake_proc_write(root, "monotonic 0 0\nboottime 0 0\n"));
    EXPECT_EQ(HL_PROC_ALIVE, hl_proc_id_check(&raw));
    /* A reader whose namespace boots 3 s later sees 50000 for the process a
     * reader with no offset recorded as 50000 - 3 s: the same instance. */
    ASSERT_EQ(0, fake_proc_write(root, "monotonic 0 0\nboottime 3 0\n"));
    EXPECT_EQ(HL_PROC_ALIVE, hl_proc_id_check(&shifted));
    HlProcId now;
    ASSERT_EQ(0, hl_proc_id_self(&now));                    /* what it records */
    EXPECT_EQ(shifted.start, now.start);
    EXPECT_EQ(HL_PROC_DEAD, hl_proc_id_check(&raw));        /* another instance */
    ASSERT_EQ(0, fake_proc_write(root, "monotonic 0 0\nboottime -3 0\n"));
    HlProcId ahead = { me, me, (unsigned long long)(50000 + 3 * tck) };
    EXPECT_EQ(HL_PROC_ALIVE, hl_proc_id_check(&ahead));
    /* An offset that is not a whole tick, or unreadable: unknown, not dead. */
    if (1000000000L % tck == 0 && 1000000000L / tck > 1) {
        ASSERT_EQ(0, fake_proc_write(root, "monotonic 0 0\nboottime 0 1\n"));
        EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&raw));
        EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&shifted));
    }
    ASSERT_EQ(0, fake_proc_write(root, "garbage\n"));
    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&raw));
    /* A process older than its reader's namespace's boot (offset -3 s, the
     * process 1 s old): the kernel's u64 sum wrapped. Unknown, not reused. */
    unsigned long long tick_ns = 1000000000ULL / (unsigned long long)tck;
    unsigned long long wrapped = (~0ULL - 2000000000ULL) / tick_ns;
    ASSERT_EQ(0, fake_proc_write_st(root, "monotonic 0 0\nboottime -3 0\n", wrapped));
    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&raw));
    HlProcId small = { me, me, 100 };
    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&small));
    /* An unshare(CLONE_NEWTIME) not yet followed by a fork: the offsets file
     * names the children's namespace, not this one. Unknown. */
    char nsd[HL_TEST_PATH_MAX], l1[HL_TEST_PATH_MAX], l2[HL_TEST_PATH_MAX];
    snprintf(nsd, sizeof nsd, "%s/self/ns", root);
    ASSERT_EQ(0, mkdir(nsd, 0700));
    snprintf(l1, sizeof l1, "%s/time", nsd);
    snprintf(l2, sizeof l2, "%s/time_for_children", nsd);
    ASSERT_EQ(0, symlink("time:[4026531834]", l1));
    ASSERT_EQ(0, symlink("time:[4026532999]", l2));
    ASSERT_EQ(0, fake_proc_write(root, "monotonic 0 0\nboottime 3 0\n"));
    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&shifted));
    ASSERT_EQ(0, unlink(l2));                               /* one link: */
    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&shifted)); /* cannot judge */
    ASSERT_EQ(0, symlink("time:[4026531834]", l2));        /* same: applies */
    EXPECT_EQ(HL_PROC_ALIVE, hl_proc_id_check(&shifted));
    unlink(l1); unlink(l2); rmdir(nsd);
    hl_host_test_proc_root(NULL);
    char f[HL_TEST_PATH_MAX];
    snprintf(f, sizeof f, "%s/self/timens_offsets", root); unlink(f);
    snprintf(f, sizeof f, "%s/self", root); rmdir(f);
    snprintf(f, sizeof f, "%s/%ld/stat", root, me); unlink(f);
    snprintf(f, sizeof f, "%s/%ld", root, me); rmdir(f);
    EXPECT_EQ(0, rmdir(root));
#else
    UTEST_SKIP("no procfs probe on this host");
#endif
}

UTEST(host, proc_id_decision_table)
{
    HlProcId rec = { 100, 200, 555 };
    HlProcProbe p;
    p = (HlProcProbe){ 0, 0, -1 };     EXPECT_EQ(HL_PROC_DEAD, hl_proc_id_decide(&rec, &p));
    p = (HlProcProbe){ -1, 0, -1 };    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_decide(&rec, &p));
    p = (HlProcProbe){ 1, 0, -1 };     EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_decide(&rec, &p));
    p = (HlProcProbe){ 1, 555, -1 };   EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_decide(&rec, &p));
    p = (HlProcProbe){ 1, 556, 1 };    EXPECT_EQ(HL_PROC_DEAD, hl_proc_id_decide(&rec, &p));
    p = (HlProcProbe){ 1, 555, 0 };    EXPECT_EQ(HL_PROC_DEAD, hl_proc_id_decide(&rec, &p));
    p = (HlProcProbe){ 1, 555, 1 };    EXPECT_EQ(HL_PROC_ALIVE, hl_proc_id_decide(&rec, &p));
    /* A record without a start time (legacy, or a host with no source): an
     * existing id is unknown however the probe reads it; only absence is
     * dead; a probe that cannot answer (permission, no /proc) is unknown. */
    HlProcId legacy = { 100, 0, 0 };
    p = (HlProcProbe){ 1, 555, 1 };    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_decide(&legacy, &p));
    p = (HlProcProbe){ 1, 0, -1 };     EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_decide(&legacy, &p));
    p = (HlProcProbe){ 1, 555, 0 };    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_decide(&legacy, &p));
    p = (HlProcProbe){ -1, 0, -1 };    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_decide(&legacy, &p));
    p = (HlProcProbe){ 0, 0, -1 };     EXPECT_EQ(HL_PROC_DEAD, hl_proc_id_decide(&legacy, &p));
    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_decide(NULL, &p));
}

UTEST(host, proc_id_token_round_trips_and_refuses_junk)
{
    HlProcId self, back;
    ASSERT_EQ(0, hl_proc_id_self(&self));
    char tok[HL_PROC_ID_TOKEN_MAX];
    ASSERT_EQ(0, hl_proc_id_format(&self, tok, sizeof tok));
    for (const char *q = tok; *q; q++) EXPECT_TRUE((*q >= '0' && *q <= '9') || *q == '-');
    ASSERT_EQ(0, hl_proc_id_parse(tok, strlen(tok), &back));
    EXPECT_EQ(self.pid, back.pid);
    EXPECT_EQ(self.native_pid, back.native_pid);
    EXPECT_EQ(self.start, back.start);
    char small[4];
    EXPECT_EQ(-1, hl_proc_id_format(&self, small, sizeof small));
    static const char *const bad[] = { "", "0", "-1", "1-2", "1-2-", "1--3", "a",
        "1-2-3-4", "1 -2-3", "99999999999", "1-2-3x", "1-99999999999-3",
        "1-2-999999999999999999999" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        EXPECT_EQ(-1, hl_proc_id_parse(bad[i], strlen(bad[i]), &back));
}

/* A host with no start-time source (native BSDs, a cosmo APE on macOS or a
 * BSD; modelled with only kill(pid, 0)): a running process's record is
 * unknown, never alive; a permission failure (EPERM) is unknown; only a
 * conclusively absent pid (ESRCH) is dead. */
UTEST(host, proc_id_without_start_source_is_never_alive)
{
    if (hl_host_is_windows()) UTEST_SKIP("Windows has a start-time source");
    int rel = -1;
    HlProcId kid;
    pid_t c = spawn_identified(&kid, &rel, 0);
    ASSERT_GT(c, 0);
    hl_host_test_no_start_source(1);
    HlProcId bare = { kid.pid, kid.pid, 0 };
    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&bare));      /* running */
    HlProcId self = { (long)getpid(), (long)getpid(), 0 };
    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&self));
    if (geteuid() != 0) {
        HlProcId init = { 1, 1, 0 };                          /* EPERM */
        EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&init));
    }
    close(rel);
    int st = 0;
    EXPECT_EQ(c, waitpid(c, &st, 0));
    EXPECT_EQ(HL_PROC_DEAD, hl_proc_id_check(&bare));         /* ESRCH */
    hl_host_test_no_start_source(0);
}

/* Off Windows a native id past INT_MAX is not a pid_t: probing it would
 * probe a negative pid (kill(-N, 0) names a process group). Unknown, never
 * dead, so a planted token cannot be swept as gone. */
UTEST(host, proc_id_native_id_past_int_max_is_unknown)
{
    if (hl_host_is_windows()) UTEST_SKIP("a Win32 id is 32-bit unsigned");
    HlProcId self, id;
    ASSERT_EQ(0, hl_proc_id_self(&self));
    ASSERT_EQ(0, hl_proc_id_parse("5-4294967295-1", 14, &id));
    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&id));
    id = self; id.native_pid = (long)INT_MAX + 1;
    EXPECT_EQ(HL_PROC_UNKNOWN, hl_proc_id_check(&id));
}

/* The dev-session record: nonce + identity, and the nonce-only form that came
 * before, which names no identity (#1375). */
#include "hull/shared/dev_session.h"
UTEST(host, dev_session_record_carries_the_supervisor_identity)
{
    char nonce[HL_DEV_SESSION_NONCE_LEN + 1];
    memset(nonce, 'a', HL_DEV_SESSION_NONCE_LEN);
    nonce[HL_DEV_SESSION_NONCE_LEN] = '\0';
    char rec[HL_DEV_SESSION_RECORD_MAX + 1];
    int n = hl_dev_session_record_format(nonce, rec, sizeof rec);
    ASSERT_GT(n, HL_DEV_SESSION_NONCE_LEN);
    char got[HL_DEV_SESSION_NONCE_LEN + 1];
    HlProcId id;
    ASSERT_EQ(0, hl_dev_session_record_parse(rec, (size_t)n, (long)getpid(), got, &id));
    EXPECT_STREQ(nonce, got);
    EXPECT_EQ(HL_PROC_ALIVE, hl_proc_id_check(&id));
    /* Named by another pid than the one it records: refused. */
    EXPECT_EQ(-1, hl_dev_session_record_parse(rec, (size_t)n, (long)getpid() + 1, got, &id));
    EXPECT_STREQ("", got);
    /* Legacy: exactly the nonce. Parsed, identity-less, never alive. */
    ASSERT_EQ(0, hl_dev_session_record_parse(nonce, HL_DEV_SESSION_NONCE_LEN,
                                             (long)getpid(), got, &id));
    EXPECT_EQ(0ULL, id.start);
    EXPECT_NE(HL_PROC_ALIVE, hl_proc_id_check(&id));
    /* Malformed. */
    EXPECT_EQ(-1, hl_dev_session_record_parse("zz", 2, 1, got, &id));
    char bad[HL_DEV_SESSION_RECORD_MAX + 1];
    memcpy(bad, nonce, HL_DEV_SESSION_NONCE_LEN);
    memcpy(bad + HL_DEV_SESSION_NONCE_LEN, "\n1-2-3", 6);   /* no final newline */
    EXPECT_EQ(-1, hl_dev_session_record_parse(bad, HL_DEV_SESSION_NONCE_LEN + 6, 1, got, &id));
}

/* `hull dev --agent`'s start-up prune of ~/.hull/dev-sessions (#1375): only a
 * record whose supervisor is CONFIRMED gone is removed. A live supervisor's,
 * a legacy (nonce-only) record of a pid that exists, and anything that is not
 * a record are kept. */
static int dev_rec_write(const char *dir, long name_pid, const HlProcId *id)
{
    char path[HL_TEST_PATH_MAX], tok[HL_PROC_ID_TOKEN_MAX];
    snprintf(path, sizeof path, "%s/%ld", dir, name_pid);
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    for (int i = 0; i < HL_DEV_SESSION_NONCE_LEN; i++) fputc('b', f);
    if (id) {
        if (hl_proc_id_format(id, tok, sizeof tok) != 0) { fclose(f); return -1; }
        fprintf(f, "\n%s\n", tok);
    }
    return fclose(f);
}

static int dev_rec_exists(const char *dir, long name_pid)
{
    char path[HL_TEST_PATH_MAX];
    snprintf(path, sizeof path, "%s/%ld", dir, name_pid);
    struct stat st;
    return lstat(path, &st) == 0;
}

UTEST(host, dev_session_prune_removes_only_confirmed_dead_records)
{
    char dir[HL_TEST_PATH_MAX];
    ASSERT_TRUE(hl_test_mkdtemp(dir, sizeof dir, "hull_devsess") != NULL);
    int win = hl_host_is_windows();
    HlProcId live, gone1, gone2, self;
    int rel = -1, r1 = -1, r2 = -1, st = 0;
    pid_t c = spawn_identified(&live, &rel, 0);
    ASSERT_GT(c, 0);
    pid_t d1 = spawn_identified(&gone1, &r1, 0);
    ASSERT_GT(d1, 0);
    pid_t d2 = spawn_identified(&gone2, &r2, 0);
    ASSERT_GT(d2, 0);
    close(r1); close(r2);
    ASSERT_EQ(d1, waitpid(d1, &st, 0));
    ASSERT_EQ(d2, waitpid(d2, &st, 0));
    ASSERT_EQ(0, hl_proc_id_self(&self));
    HlProcId reused = self;
    reused.start = self.start + 1;               /* this pid, another instance */

    ASSERT_EQ(0, dev_rec_write(dir, live.pid, &live));     /* live: kept */
    ASSERT_EQ(0, dev_rec_write(dir, 1, NULL));             /* legacy, exists */
    ASSERT_EQ(0, dev_rec_write(dir, gone1.pid, &gone1));   /* gone: removed */
    ASSERT_EQ(0, dev_rec_write(dir, gone2.pid, NULL));     /* legacy, gone */
    ASSERT_EQ(0, dev_rec_write(dir, self.pid, self.start ? &reused : NULL));
    char junk[HL_TEST_PATH_MAX];
    snprintf(junk, sizeof junk, "%s/%ld", dir, (long)INT_MAX);  /* not a record */
    FILE *jf = fopen(junk, "w");
    ASSERT_TRUE(jf != NULL);
    fputs("not a record\n", jf);
    fclose(jf);

    /* gone2's record has no start time: it is removable only while no other
     * process holds its pid, probed before and after the prune. */
    int gone2_free = win || (kill((pid_t)gone2.pid, 0) != 0 && errno == ESRCH);
    int removed = hl_dev_session_prune_dir(dir, -1);
    gone2_free = gone2_free && (win || (kill((pid_t)gone2.pid, 0) != 0 && errno == ESRCH));
    EXPECT_TRUE(dev_rec_exists(dir, live.pid));
    EXPECT_TRUE(dev_rec_exists(dir, 1));
    EXPECT_FALSE(dev_rec_exists(dir, gone1.pid));
    /* A legacy record carries no Win32 id, so Windows never probes it. */
    if (gone2_free) EXPECT_EQ(win, dev_rec_exists(dir, gone2.pid));
    /* A record of this pid with another start time names another instance:
     * dead where there is a start-time source; a legacy one stays. */
    EXPECT_EQ(self.start == 0, dev_rec_exists(dir, self.pid));
    EXPECT_TRUE(dev_rec_exists(dir, (long)INT_MAX));
    if (gone2_free) EXPECT_EQ(1 + !win + (self.start != 0), removed);
    /* The caller's own record is never considered. */
    ASSERT_EQ(0, dev_rec_write(dir, gone1.pid, &gone1));
    EXPECT_EQ(0, hl_dev_session_prune_dir(dir, gone1.pid));
    EXPECT_TRUE(dev_rec_exists(dir, gone1.pid));
    EXPECT_EQ(-1, hl_dev_session_prune_dir("/nonexistent/hull-dev-sessions", -1));

    close(rel);
    ASSERT_EQ(c, waitpid(c, &st, 0));
    long names[] = { live.pid, 1, gone1.pid, gone2.pid, self.pid, (long)INT_MAX };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char pth[HL_TEST_PATH_MAX];
        snprintf(pth, sizeof pth, "%s/%ld", dir, names[i]);
        unlink(pth);
    }
    EXPECT_EQ(0, rmdir(dir));
}


UTEST(host, canon_drive_upper_cases_a_rooted_drive_on_windows)
{
    /* An MSYS shell spells drive D "/d", Hull's own argument handling "/D":
     * one directory, which a DSN check and the dev-session MAC compared as
     * two (the Windows e2e: named DSN refused, live session read as forged). */
    hl_host_test_force_windows(1);
    char a[] = "/d/a/_temp/app", b[] = "/d", c[] = "/dd/x", d[] = "/D/x";
    char e[] = "relative/d";
    hl_host_canon_drive(a); hl_host_canon_drive(b); hl_host_canon_drive(c);
    hl_host_canon_drive(d); hl_host_canon_drive(e); hl_host_canon_drive(NULL);
    char buf[HL_HOST_PATH_MAX];
    int rc = hl_host_normalize_path("/d/a/app/data.db", buf, sizeof buf);
    hl_host_test_force_windows(-1);
    EXPECT_STREQ("/D/a/_temp/app", a);
    EXPECT_STREQ("/D", b);
    EXPECT_STREQ("/dd/x", c);   /* not a drive: two letters */
    EXPECT_STREQ("/D/x", d);
    EXPECT_STREQ("relative/d", e);
    EXPECT_EQ(1, rc);
    EXPECT_STREQ("/D/a/app/data.db", buf);
}

UTEST(host, canon_drive_is_a_no_op_off_windows)
{
    hl_host_test_force_windows(0);
    char a[] = "/d/a/app";
    hl_host_canon_drive(a);
    char buf[HL_HOST_PATH_MAX];
    int rc = hl_host_normalize_path("/d/a/app", buf, sizeof buf);
    hl_host_test_force_windows(-1);
    EXPECT_STREQ("/d/a/app", a);
    EXPECT_EQ(0, rc);
    EXPECT_STREQ("/d/a/app", buf);
}

UTEST(host, normalize_path_ignores_a_drive_letter_without_a_separator)
{
    /* "D:foo" is a Win32 drive-RELATIVE path, not an absolute one. Rewriting
     * it to "/Dfoo" would invent a location, so it is left for the OS. */
    char buf[HL_HOST_PATH_MAX];
    ASSERT_EQ(0, hl_host_normalize_path("D:foo", buf, sizeof buf));
    ASSERT_STREQ("D:foo", buf);
}

/* ── Directory breadth (sandbox grants) ───────────────────────────── */

typedef struct {
    char dir[HL_TEST_PATH_MAX];
    char home[1024], prof[1024];
    int  had_home, had_prof;
} BroadEnv;

static int broad_enter(BroadEnv *e)
{
    if (!hl_test_mkdtemp(e->dir, sizeof e->dir, "hull_broad")) return -1;
    const char *h = getenv("HOME"), *p = getenv("USERPROFILE");
    e->had_home = h != NULL;
    e->had_prof = p != NULL;
    snprintf(e->home, sizeof e->home, "%s", h ? h : "");
    snprintf(e->prof, sizeof e->prof, "%s", p ? p : "");
    setenv("HOME", e->dir, 1);
    unsetenv("USERPROFILE");
    return 0;
}

static void broad_leave(BroadEnv *e)
{
    char p[HL_TEST_PATH_MAX + 32];
    snprintf(p, sizeof p, "%s/proj", e->dir);       rmdir(p);
    snprintf(p, sizeof p, "%s/.hull/keys", e->dir); rmdir(p);
    snprintf(p, sizeof p, "%s/.hull", e->dir);      rmdir(p);
    rmdir(e->dir);
    if (e->had_home) setenv("HOME", e->home, 1); else unsetenv("HOME");
    if (e->had_prof) setenv("USERPROFILE", e->prof, 1); else unsetenv("USERPROFILE");
}

/* The root, the home directory and everything above it are too broad to
 * grant; a directory of its own below home is not. The app sandbox used a
 * $HOME-only, case-sensitive copy of this rule (audit 9). */
UTEST(host, path_too_broad_root_and_home)
{
    BroadEnv e;
    ASSERT_EQ(broad_enter(&e), 0);
    char sub[HL_TEST_PATH_MAX + 32];
    snprintf(sub, sizeof sub, "%s/proj", e.dir);
    ASSERT_EQ(mkdir(sub, 0755), 0);

    EXPECT_EQ(hl_host_path_too_broad("/"), 1);
    EXPECT_EQ(hl_host_path_too_broad(e.dir), 1);
    EXPECT_EQ(hl_host_path_too_broad(sub), 0);
    EXPECT_EQ(hl_host_path_too_broad(NULL), 1);
    EXPECT_EQ(hl_host_path_too_broad("/no/such/dir/hull_broad"), 1);

    /* No $HOME: $USERPROFILE is the home. */
    unsetenv("HOME");
    setenv("USERPROFILE", e.dir, 1);
    EXPECT_EQ(hl_host_path_too_broad(e.dir), 1);
    EXPECT_EQ(hl_host_path_too_broad(sub), 0);
    unsetenv("USERPROFILE");
    setenv("HOME", e.dir, 1);

    if (hl_host_is_windows()) {
        /* The home spelled in another case is still the home. */
        char other[HL_TEST_PATH_MAX];
        snprintf(other, sizeof other, "%s", e.dir);
        for (char *c = other; *c; c++) {
            if (*c >= 'a' && *c <= 'z') *c = (char)(*c - 'a' + 'A');
            else if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
        }
        EXPECT_EQ(hl_host_path_too_broad(other), 1);
        /* A bare drive root is a root. */
        char drive[4] = { '/', 0, 0, 0 };
        char cwd[HL_TEST_PATH_MAX];
        if (getcwd(cwd, sizeof cwd) && cwd[0] == '/' && cwd[1] && cwd[2] == '/') {
            drive[1] = cwd[1];
            EXPECT_EQ(hl_host_path_too_broad(drive), 1);
        }
    }
    broad_leave(&e);
}

/* ~/.hull and every directory above it hold the cache keys; a directory
 * below it does not cover it. ~/.hull need not exist. */
UTEST(host, path_covers_home_sub)
{
    BroadEnv e;
    ASSERT_EQ(broad_enter(&e), 0);
    char sub[HL_TEST_PATH_MAX + 32], dot[HL_TEST_PATH_MAX + 32];
    char keys[HL_TEST_PATH_MAX + 32];
    snprintf(sub, sizeof sub, "%s/proj", e.dir);
    snprintf(dot, sizeof dot, "%s/.hull", e.dir);
    snprintf(keys, sizeof keys, "%s/.hull/keys", e.dir);
    ASSERT_EQ(mkdir(sub, 0755), 0);

    EXPECT_EQ(hl_host_path_covers_home(e.dir, ".hull"), 1);
    EXPECT_EQ(hl_host_path_covers_home("/", ".hull"), 1);
    EXPECT_EQ(hl_host_path_covers_home(sub, ".hull"), 0);
    ASSERT_EQ(mkdir(dot, 0700), 0);
    ASSERT_EQ(mkdir(keys, 0700), 0);
    EXPECT_EQ(hl_host_path_covers_home(dot, ".hull"), 1);
    EXPECT_EQ(hl_host_path_covers_home(keys, ".hull"), 0);
    EXPECT_EQ(hl_host_path_covers_home(e.dir, NULL), 1);
    EXPECT_EQ(hl_host_path_covers_home(sub, NULL), 0);
    broad_leave(&e);
}

/* ~/.hull and every directory inside it (keys, the tool store) are under
 * it; home, its siblings and the root are not (audit 10: HULL_CACHE_DIR). */
UTEST(host, path_under_home_sub)
{
    BroadEnv e;
    ASSERT_EQ(broad_enter(&e), 0);
    char sub[HL_TEST_PATH_MAX + 32], dot[HL_TEST_PATH_MAX + 32];
    char keys[HL_TEST_PATH_MAX + 32];
    snprintf(sub, sizeof sub, "%s/proj", e.dir);
    snprintf(dot, sizeof dot, "%s/.hull", e.dir);
    snprintf(keys, sizeof keys, "%s/.hull/keys", e.dir);
    ASSERT_EQ(mkdir(sub, 0755), 0);
    ASSERT_EQ(mkdir(dot, 0700), 0);
    ASSERT_EQ(mkdir(keys, 0700), 0);

    EXPECT_EQ(hl_host_path_under_home(dot, ".hull"), 1);
    EXPECT_EQ(hl_host_path_under_home(keys, ".hull"), 1);
    EXPECT_EQ(hl_host_path_under_home(sub, ".hull"), 0);
    EXPECT_EQ(hl_host_path_under_home(e.dir, ".hull"), 0);
    EXPECT_EQ(hl_host_path_under_home("/", ".hull"), 0);
    EXPECT_EQ(hl_host_path_under_home(sub, NULL), 1);
    /* A path that does not exist yet resolves through its nearest existing
     * ancestor: HULL_CACHE_DIR=~/.hull/keys/new is refused before anything
     * is made (audit 12). */
    char fresh[HL_TEST_PATH_MAX + 48];
    snprintf(fresh, sizeof fresh, "%s/.hull/keys/new/deeper", e.dir);
    EXPECT_EQ(hl_host_path_under_home(fresh, ".hull"), 1);
    snprintf(fresh, sizeof fresh, "%s/proj/new", e.dir);
    EXPECT_EQ(hl_host_path_under_home(fresh, ".hull"), 0);
    snprintf(fresh, sizeof fresh, "%s/.hull/keys/../../proj", e.dir);
    EXPECT_EQ(hl_host_path_under_home(fresh, ".hull"), 0);
    /* A '..' in the part that does not exist cannot be resolved: both checks
     * fail closed. They answered 0, and HULL_CACHE_DIR=~/.hull/x/../keys/y
     * was made inside ~/.hull/keys before the later check refused it
     * (audit 14). */
    snprintf(fresh, sizeof fresh, "%s/.hull/nosuch/../keys/new", e.dir);
    EXPECT_EQ(hl_host_path_under_home(fresh, ".hull"), 1);
    EXPECT_EQ(hl_host_path_covers_home(fresh, ".hull"), 1);
    snprintf(fresh, sizeof fresh, "%s/proj/nosuch/./x", e.dir);
    EXPECT_EQ(hl_host_path_under_home(fresh, ".hull"), 1);
    broad_leave(&e);
}

/* -- Roots and the conservative refusal predicate (#1375) ------------
 *
 * On Windows every drive has a root, and cosmo's realpath spells the one "/"
 * opens as "/C". Refusal predicates treat ANY root as reaching every path on
 * every drive; ordinary containment (same drive, component boundary) is
 * unchanged. The simulated tests force the host and pass resolved spellings
 * straight to the predicates (they do not resolve here); the cross-volume
 * tests below need a real Windows host whose temp directory is on a volume
 * other than the system drive, and say so when they skip. */

UTEST(host, path_is_root_recognizes_every_drive_root_spelling_on_windows)
{
    hl_host_test_force_windows(1);
    static const char *const roots[] = {
        "/", "/C", "/c", "/V", "/z", "/C/", "/C\\", "C:", "c:", "C:/", "V:/",
        "C:\\", "\\\\?\\C:\\", "\\\\?\\v:", "//?/C:/", "//?/D:",
    };
    for (size_t i = 0; i < sizeof roots / sizeof roots[0]; i++)
        EXPECT_EQ_MSG(1, hl_host_path_is_root(roots[i]), roots[i]);
    static const char *const not_roots[] = {
        "", "/C/x", "/C/x/", "/CD", "/C:", "/1", "//", "C", "C:x", "C:/x",
        "C:\\x", "CD:/", "\\\\?\\C:\\x", "//?/C:/x", "\\\\?\\", "//?/",
        "\\\\server\\share", "/C//", "relative",
    };
    for (size_t i = 0; i < sizeof not_roots / sizeof not_roots[0]; i++)
        EXPECT_EQ_MSG(0, hl_host_path_is_root(not_roots[i]), not_roots[i]);
    EXPECT_EQ(0, hl_host_path_is_root(NULL));
    hl_host_test_force_windows(-1);
}

UTEST(host, path_is_root_is_only_slash_off_windows)
{
    hl_host_test_force_windows(0);
    EXPECT_EQ(1, hl_host_path_is_root("/"));
    static const char *const not_roots[] = {
        "", "/C", "/c", "/C/", "C:", "C:/", "C:\\", "//?/C:/", "\\\\?\\C:\\",
        "//", "/tmp", "/C/x",
    };
    for (size_t i = 0; i < sizeof not_roots / sizeof not_roots[0]; i++)
        EXPECT_EQ_MSG(0, hl_host_path_is_root(not_roots[i]), not_roots[i]);
    hl_host_test_force_windows(-1);
}

/* hl_host_path_too_broad's root test before #1375, verbatim but for the
 * empty-string guard: it ran only on a realpath answer, never "", and read
 * rp[1] unconditionally (ASan: past the end of ""). */
static int old_too_broad_root(const char *rp, int windows)
{
    if (!rp[0]) return 0;
    if (strcmp(rp, "/") == 0) return 1;
    if (windows) {
        int letter = (rp[1] >= 'A' && rp[1] <= 'Z') || (rp[1] >= 'a' && rp[1] <= 'z');
        if (rp[0] == '/' && letter && rp[2] == '\0') return 1;
        letter = (rp[0] >= 'A' && rp[0] <= 'Z') || (rp[0] >= 'a' && rp[0] <= 'z');
        if (letter && rp[1] == ':' && (rp[2] == '\0' || (rp[2] == '/' && rp[3] == '\0')))
            return 1;
    }
    return 0;
}

/* too_broad now asks hl_host_path_is_root. Every spelling the old test took
 * is still a root, and the only additions carry a trailing separator after
 * "/X", a backslash or an extended-length prefix - none of which
 * host_realpath can answer (it strips trailing separators and the cosmo
 * shim answers "/X/..."), so too_broad's answer is unchanged. */
UTEST(host, path_is_root_keeps_too_broads_old_root_rule)
{
    static const char *const s[] = {
        "/", "/C", "/c", "/C/", "/C\\", "C:", "c:", "C:/", "C:\\", "//?/C:/",
        "\\\\?\\C:\\", "/C/x", "/CD", "C:x", "C:/x", "", "//", "/1", "C",
    };
    for (int w = 0; w < 2; w++) {
        hl_host_test_force_windows(w);
        for (size_t i = 0; i < sizeof s / sizeof s[0]; i++) {
            int was = old_too_broad_root(s[i], w), now = hl_host_path_is_root(s[i]);
            if (was) EXPECT_EQ_MSG(1, now, s[i]);
            if (now && !was) {
                size_t n = strlen(s[i]);
                int unreachable = strchr(s[i], '\\') != NULL || strchr(s[i], '?') != NULL ||
                                  (n > 1 && s[i][n - 1] == '/');
                EXPECT_TRUE_MSG(unreachable, s[i]);
            }
        }
    }
    hl_host_test_force_windows(-1);
}

/* Conservative refusal: a root reaches every path, on every drive. */
UTEST(host, rp_covers_root_reaches_every_drive_on_windows)
{
    hl_host_test_force_windows(1);
    EXPECT_EQ(1, hl_host_test_rp_covers("/C", "/V/Users/u/.hull"));
    EXPECT_EQ(1, hl_host_test_rp_covers("/c", "/V/Users/u/.hull"));
    EXPECT_EQ(1, hl_host_test_rp_covers("/V", "/C/Users/u/.hull"));
    EXPECT_EQ(1, hl_host_test_rp_covers("/", "/V/Users/u/.hull"));
    EXPECT_EQ(1, hl_host_test_rp_covers("C:/", "/V/x"));
    EXPECT_EQ(1, hl_host_test_rp_covers("C:", "/V/x"));
    EXPECT_EQ(1, hl_host_test_rp_covers("//?/C:/", "/V/x"));
    EXPECT_EQ(1, hl_host_test_rp_covers("/C", "/C/Users/u/.hull"));   /* same drive */
    hl_host_test_force_windows(-1);
}

/* Ordinary containment is not widened: a non-root directory reaches only
 * its own subtree on its own drive, case-insensitively. */
UTEST(host, rp_covers_keeps_ordinary_containment_on_windows)
{
    hl_host_test_force_windows(1);
    EXPECT_EQ(1, hl_host_test_rp_covers("/C/Users/u", "/C/Users/u/.hull"));
    EXPECT_EQ(1, hl_host_test_rp_covers("/C/Users/U", "/c/users/u/.hull"));
    EXPECT_EQ(1, hl_host_test_rp_covers("/C/Users/u", "/C/Users/u"));
    /* no cross-volume containment */
    EXPECT_EQ(0, hl_host_test_rp_covers("/C/Users/u", "/V/Users/u/.hull"));
    EXPECT_EQ(0, hl_host_test_rp_covers("/C/x", "/V/x"));
    EXPECT_EQ(0, hl_host_test_rp_covers("/V/tmp", "/C/tmp/.hull"));
    /* component boundary, and a child never covers its parent */
    EXPECT_EQ(0, hl_host_test_rp_covers("/C/Users/u", "/C/Users/uu/.hull"));
    EXPECT_EQ(0, hl_host_test_rp_covers("/C/Users/u/.hull/keys", "/C/Users/u/.hull"));
    EXPECT_EQ(0, hl_host_test_rp_covers("/C/x/", "/V/x"));
    hl_host_test_force_windows(-1);
}

UTEST(host, rp_covers_is_unchanged_off_windows)
{
    hl_host_test_force_windows(0);
    EXPECT_EQ(1, hl_host_test_rp_covers("/", "/home/u/.hull"));
    EXPECT_EQ(1, hl_host_test_rp_covers("/home", "/home/u/.hull"));
    EXPECT_EQ(0, hl_host_test_rp_covers("/C", "/V/x"));       /* not a root here */
    EXPECT_EQ(0, hl_host_test_rp_covers("C:", "/V/x"));
    EXPECT_EQ(0, hl_host_test_rp_covers("/home", "/HOME/u"));  /* case-sensitive */
    EXPECT_EQ(0, hl_host_test_rp_covers("/home/u", "/home/uu"));
    EXPECT_EQ(0, hl_host_test_rp_covers("/home/u/.hull", "/home/u"));
    hl_host_test_force_windows(-1);
}

/* The system drive's root ("/C") as Hull resolves "/", and a non-root
 * directory on that drive, when the temp directory is on another volume.
 * Returns 0 and fills both, or names why the test cannot run. */
static const char *xvol_layout(const char *tmp_real, char *sysroot, size_t sn,
                               char *sysdir, size_t dn)
{
    if (!hl_host_is_windows()) return "not a Windows host";
    if (!realpath("/", sysroot) || sysroot[0] != '/' || strlen(sysroot) != 2)
        return "realpath(\"/\") is not a drive root";
    (void)sn;
    if (tmp_real[0] != '/' || !tmp_real[1] || tmp_real[2] != '/')
        return "temp directory is not drive-qualified";
    char a = sysroot[1], b = tmp_real[1];
    if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
    if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
    if (a == b) return "single volume: the temp directory is on the system drive";
    const char *sr = getenv("SystemRoot");
    if (!sr || !*sr) sr = getenv("SYSTEMROOT");
    if (!sr || !*sr) sr = getenv("windir");
    char norm[HL_HOST_PATH_MAX];
    if (!sr || hl_host_normalize_path(sr, norm, sizeof norm) < 0 ||
        !realpath(norm, sysdir) || strlen(sysdir) + 1 > dn)
        return "no SystemRoot directory to use as the non-root control";
    if (strlen(sysdir) <= 3) return "SystemRoot is a root";
    return NULL;
}

/* Real cross-volume: the home (and so ~/.hull) on another volume than the
 * system drive - the hosted Windows runner's D:, edge's V:. Uses only the
 * public predicates, so it runs unchanged against the pre-#1375 tree. */
UTEST(host, cross_volume_drive_roots_cover_home)
{
    BroadEnv e;
    ASSERT_EQ(broad_enter(&e), 0);
    char real[PATH_MAX], sysroot[PATH_MAX], sysdir[PATH_MAX];
    ASSERT_TRUE(realpath(e.dir, real) != NULL);
    const char *why = xvol_layout(real, sysroot, sizeof sysroot, sysdir, sizeof sysdir);
    if (why) {
        broad_leave(&e);
        UTEST_SKIP(why);
    }
    printf("[cross-volume] executed: system root %s, home %s\n", sysroot, real);
    char tmproot[3] = { '/', real[1], '\0' };
    char sub[HL_TEST_PATH_MAX + 32];
    snprintf(sub, sizeof sub, "%s/proj", e.dir);
    ASSERT_EQ(mkdir(sub, 0755), 0);

    /* conservative refusal: every root covers the home, on any drive */
    EXPECT_EQ(1, hl_host_path_covers_home("/", ".hull"));
    EXPECT_EQ(1, hl_host_path_covers_home(sysroot, ".hull"));
    EXPECT_EQ(1, hl_host_path_covers_home(sysroot, NULL));
    EXPECT_EQ(1, hl_host_path_covers_home(tmproot, ".hull"));  /* same drive */
    EXPECT_EQ(1, hl_host_path_too_broad(sysroot));
    EXPECT_EQ(1, hl_host_path_too_broad(tmproot));
    /* ordinary containment: a directory on the other drive does not */
    EXPECT_EQ(0, hl_host_path_covers_home(sysdir, ".hull"));
    EXPECT_EQ(0, hl_host_path_covers_home(sysdir, NULL));
    EXPECT_EQ(0, hl_host_path_under_home(sysdir, ".hull"));
    EXPECT_EQ(0, hl_host_path_under_home(sysroot, ".hull"));
    /* same-drive controls */
    EXPECT_EQ(1, hl_host_path_covers_home(e.dir, ".hull"));
    EXPECT_EQ(0, hl_host_path_covers_home(sub, ".hull"));
    broad_leave(&e);
}

/* Neither HOME nor USERPROFILE set: off Windows the home comes from the
 * password database, so the home and above are still too broad; where no
 * home can be found at all, every grant is (audit 15: an unknown home made
 * nothing too broad but the root). */
UTEST(host, unknown_home_falls_back_or_fails_closed)
{
    BroadEnv e;
    ASSERT_EQ(broad_enter(&e), 0);
    char sub[HL_TEST_PATH_MAX + 32];
    snprintf(sub, sizeof sub, "%s/proj", e.dir);
    ASSERT_EQ(mkdir(sub, 0755), 0);
    unsetenv("HOME");
    unsetenv("USERPROFILE");

    const char *home = hl_host_home();
    if (home) {
        EXPECT_FALSE(hl_host_is_windows());
        EXPECT_EQ(hl_host_path_too_broad("/"), 1);
        struct stat hst;
        if (stat(home, &hst) == 0 && S_ISDIR(hst.st_mode))
            EXPECT_EQ(hl_host_path_too_broad(home), 1);
    } else {
        /* No home known: the ~/.hull checks cannot be shown to stay clear of
         * it and fail closed; an ordinary directory is still not "too
         * broad" for the app sandbox (tool mode refuses on its own,
         * hl_tool_path_too_broad). */
        EXPECT_EQ(hl_host_path_too_broad(sub), 0);
        EXPECT_EQ(hl_host_path_too_broad("/"), 1);
        EXPECT_EQ(hl_host_path_covers_home(sub, ".hull"), 1);
        EXPECT_EQ(hl_host_path_under_home(sub, ".hull"), 1);
    }
    broad_leave(&e);
}

/* A relative HOME is not a home: it resolved against the working directory,
 * which made an ordinary app directory "the home" and the app sandbox
 * refused to start (a test script had overwritten HOME with a page body). */
UTEST(host, relative_home_is_ignored)
{
    BroadEnv e;
    ASSERT_EQ(broad_enter(&e), 0);
    char sub[HL_TEST_PATH_MAX + 32], cwd[HL_TEST_PATH_MAX];
    snprintf(sub, sizeof sub, "%s/proj", e.dir);
    ASSERT_EQ(mkdir(sub, 0755), 0);
    ASSERT_TRUE(getcwd(cwd, sizeof cwd) != NULL);
    ASSERT_EQ(chdir(e.dir), 0);

    setenv("HOME", "proj", 1);
    const char *home = hl_host_home();
    EXPECT_TRUE(home == NULL || strcmp(home, "proj") != 0);
    EXPECT_EQ(hl_host_path_too_broad(sub), 0);
    setenv("HOME", "<html><body>x</body></html>", 1);
    EXPECT_EQ(hl_host_path_too_broad(sub), 0);

    EXPECT_EQ(chdir(cwd), 0);
    broad_leave(&e);
}

/* A symlinked ~/.hull (-> another directory) is matched through its target
 * too: HULL_CACHE_DIR set to the target's keys directory, or spelled through
 * the link, resolved outside the plain $HOME/.hull and passed (audit 12). */
UTEST(host, symlinked_home_sub_is_matched_through_its_target)
{
    if (hl_host_is_windows()) { UTEST_SKIP("symlinks"); }
    BroadEnv e;
    ASSERT_EQ(broad_enter(&e), 0);
    char real[HL_TEST_PATH_MAX + 32], rkeys[HL_TEST_PATH_MAX + 48];
    char dot[HL_TEST_PATH_MAX + 32], lkeys[HL_TEST_PATH_MAX + 48];
    char fresh[HL_TEST_PATH_MAX + 64];
    snprintf(real, sizeof real, "%s/proj", e.dir);
    snprintf(rkeys, sizeof rkeys, "%s/proj/keys", e.dir);
    snprintf(dot, sizeof dot, "%s/.hull", e.dir);
    snprintf(lkeys, sizeof lkeys, "%s/.hull/keys", e.dir);
    snprintf(fresh, sizeof fresh, "%s/proj/keys/new", e.dir);
    ASSERT_EQ(mkdir(real, 0700), 0);
    ASSERT_EQ(mkdir(rkeys, 0700), 0);
    ASSERT_EQ(symlink(real, dot), 0);

    EXPECT_EQ(hl_host_path_under_home(rkeys, ".hull"), 1);
    EXPECT_EQ(hl_host_path_under_home(lkeys, ".hull"), 1);
    EXPECT_EQ(hl_host_path_under_home(real, ".hull"), 1);
    EXPECT_EQ(hl_host_path_under_home(fresh, ".hull"), 1);
    EXPECT_EQ(hl_host_path_covers_home(real, ".hull"), 1);
    EXPECT_EQ(hl_host_path_covers_home(rkeys, ".hull"), 0);

    unlink(dot);
    rmdir(rkeys);
    broad_leave(&e);
}

/* ── The home directory has one reader (audit 20 / 21) ─────────────── */

/* Every path under ~/.hull comes from hl_host_home(): an absolute $HOME or
 * $USERPROFILE, else the password database. Read raw, a relative HOME
 * (`HOME=.` in a unit file) put the cache key (audit 20) and then the cosmocc
 * driver hull runs, the libc floor it links and the -B dirs it trusts
 * (audit 21) under the working directory - a cloned app's own tree. Any
 * src/hull/ file but shared/host.c reading HOME or USERPROFILE fails this. */
static int home_reads_in(const char *dir, char *bad, size_t badsz)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    int found = 0;
    struct dirent *e;
    while (!found && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            found = home_reads_in(path, bad, badsz);
            continue;
        }
        size_t n = strlen(e->d_name);
        if (n < 2 || strcmp(e->d_name + n - 2, ".c") != 0) continue;
        if (strstr(path, "shared/host.c")) continue;
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        char line[4096];
        while (fgets(line, sizeof line, f)) {
            if (strstr(line, "getenv(\"HOME\")") ||
                strstr(line, "getenv(\"USERPROFILE\")")) {
                snprintf(bad, badsz, "%s: %s", path, line);
                found = 1;
                break;
            }
        }
        fclose(f);
    }
    closedir(d);
    return found;
}

UTEST(host, home_is_read_only_through_hl_host_home)
{
    struct stat st;
    if (stat("src/hull/shared/host.c", &st) != 0)
        UTEST_SKIP("not run from the source tree");
    char bad[2048] = "";
    EXPECT_EQ(home_reads_in("src/hull", bad, sizeof bad), 0);
    if (bad[0]) printf("  raw home read: %s\n", bad);
}

UTEST_MAIN()
