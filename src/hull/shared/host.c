/*
 * shared/host.c - host-OS facts and user-facing command rendering.
 *
 * See include/hull/shared/host.h for the rationale. Leaf module: libc only,
 * no Hull headers beyond its own, so it links into every flavor (it rides
 * CAP_OBJS like host_match.o / hex.o) and is cheap to unit-test.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/shared/host.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
#include <dirent.h>
#include <time.h>
#include <errno.h>
#include <signal.h>
#if defined(__COSMOPOLITAN__)
/* IsWindows (cosmo's __hostos: the real host, never an environment value a
 * caller could set) is declared only under _COSMO_SOURCE. */
#ifndef _COSMO_SOURCE
#define _COSMO_SOURCE
#define HL_HOST_UNDEF_COSMO_SOURCE
#endif
#include <libc/dce.h>
#ifdef HL_HOST_UNDEF_COSMO_SOURCE
#undef _COSMO_SOURCE
#undef HL_HOST_UNDEF_COSMO_SOURCE
#endif
#include <libc/nt/accounting.h>         /* GetExitCodeProcess */
#include <libc/nt/enum/processaccess.h>
#include <libc/nt/enum/status.h>        /* kNtStillActive */
#include <libc/nt/errors.h>
#include <libc/nt/process.h>            /* OpenProcess */
#include <libc/nt/runtime.h>            /* CloseHandle, GetLastError */
#endif
#if !defined(_WIN32)
#include <pwd.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* ── Host detection ─────────────────────────────────────────────────
 *
 * A native build knows its host at compile time. A cosmo APE is the ONLY
 * build that reaches Windows, and the same bytes also run on Linux/macOS/BSD,
 * so it must decide at runtime. Windows always exports SystemRoot (and
 * windir); no POSIX host does. This is the same probe cap/tool.c uses to
 * decide whether to route cosmocc through the bundled busybox - kept
 * byte-identical in meaning, but defined once here.
 */
static int detect_windows(void)
{
#if defined(_WIN32)
    return 1;
#elif defined(__COSMOPOLITAN__)
    const char *v = getenv("SystemRoot");
    if (v && *v) return 1;
    v = getenv("SYSTEMROOT");
    if (v && *v) return 1;
    v = getenv("windir");
    if (v && *v) return 1;
    return 0;
#else
    return 0;
#endif
}

#ifdef HL_HOST_TEST_HOOKS
/* Test builds only (mk/tests.mk links host_th.o): -1 = the real host. */
static int g_force_windows = -1;
void hl_host_test_force_windows(int v) { g_force_windows = v; }
#endif

int hl_host_is_windows(void)
{
#ifdef HL_HOST_TEST_HOOKS
    if (g_force_windows >= 0) return g_force_windows;
#endif
    /* Cache: this is consulted per rendered hint and per PATH probe. The
     * host cannot change mid-process. -1 = not yet computed. */
    static int cached = -1;
    if (cached < 0) cached = detect_windows();
    return cached;
}

const char *hl_host_os(void)
{
    if (hl_host_is_windows()) return "windows";
#if defined(__APPLE__)
    return "darwin";
#elif defined(__linux__)
    return "linux";
#elif defined(__COSMOPOLITAN__)
    /* A cosmo APE on a non-Windows host: we know it is POSIX but not which
     * one without probing further, and nothing needs the distinction. */
    return "posix";
#else
    return "posix";
#endif
}

char hl_host_path_list_sep(void) { return hl_host_is_windows() ? ';' : ':'; }
char hl_host_dir_sep(void)       { return hl_host_is_windows() ? '\\' : '/'; }

const char *hl_host_exe_suffix(void)
{
    /* Windows will not execute an extensionless file. Hull's build output is
     * a Cosmopolitan APE, whose Windows-facing convention is ".com" (which is
     * also how install.ps1 names hull itself: hull.com). */
    return hl_host_is_windows() ? ".com" : "";
}

/* Would a shell need this rendering quoted to be runnable as one word?
 *
 * Conservative allowlist; anything outside it gets quoted. A space is the
 * case that matters in practice - `C:\Users\Jane Doe\myapp\app.com` printed
 * bare is not a command, it is two words. */
static int host_exec_needs_quoting(const char *s)
{
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9'))
            continue;
        switch (c) {
        case '_': case '-': case '.': case '/': case '\\':
        case ':': case '+': case '=': case '@': case ',': case '~':
            continue;
        default:
            return 1;
        }
    }
    return 0;
}

int hl_host_render_exec(const char *path, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return -1;
    out[0] = '\0';
    if (!path || !*path) return -1;

    int win = hl_host_is_windows();

    /* Already absolute? Emit as-is (with display separators normalized on
     * Windows). Absolute paths need no "current directory" prefix. */
    int absolute = (path[0] == '/') || (path[0] == '\\') ||
                   (win && path[0] && path[1] == ':');

    /* A path that already carries an explicit relative prefix keeps it; we
     * only normalize separators. Otherwise we add one, because NEITHER
     * PowerShell NOR a POSIX shell searches the current directory. */
    int has_prefix = (strncmp(path, "./", 2) == 0) ||
                     (strncmp(path, ".\\", 2) == 0) ||
                     (strncmp(path, "../", 3) == 0) ||
                     (strncmp(path, "..\\", 3) == 0);

    const char *prefix = "";
    if (!absolute && !has_prefix) prefix = win ? ".\\" : "./";

    /* A path carrying a space (or any other shell-significant byte) is not a
     * runnable instruction unquoted, so quote the whole rendering:
     *
     *   POSIX        '/home/jane doe/myapp/app'
     *   PowerShell   & 'C:\Users\Jane Doe\myapp\app.com'
     *
     * PowerShell needs the call operator to execute a quoted string, and
     * escapes an embedded single quote by doubling it; sh closes the quote,
     * emits an escaped one, and reopens. */
    int quote = host_exec_needs_quoting(path) || host_exec_needs_quoting(prefix);

    size_t n = 0;
#define HOST_PUT(ch) do {                                       \
        if (n + 1 >= out_sz) { out[0] = '\0'; return -1; }       \
        out[n++] = (char)(ch);                                  \
    } while (0)

    if (quote) {
        if (win) { HOST_PUT('&'); HOST_PUT(' '); }
        HOST_PUT('\'');
    }
    for (const char *p = prefix; *p; p++) HOST_PUT(*p);
    for (const char *p = path; *p; p++) {
        char c = *p;
        if (win && c == '/') c = '\\';
        if (quote && c == '\'') {
            if (win) {
                HOST_PUT('\'');        /* '' inside a PowerShell literal */
            } else {
                HOST_PUT('\'');        /* close  */
                HOST_PUT('\\');        /* escape */
                HOST_PUT('\'');        /* reopen */
            }
        }
        HOST_PUT(c);
    }
    if (quote) HOST_PUT('\'');
#undef HOST_PUT

    out[n] = '\0';
    return 0;
}

/* ── Tool naming ────────────────────────────────────────────────────
 *
 * Reduce a toolchain INVOCATION to the tool's NAME: take the basename, then
 * drop a host executable suffix. `C:\msys64\ucrt64\bin\gcc.exe`, `/usr/bin/cc`
 * and a bare `cosmocc` all name the same thing, and every consumer wants that
 * thing rather than the spelling it arrived in.
 *
 * Both separators, because a resolved path on Windows carries backslashes and
 * splitting on '/' alone leaves the whole string as the "basename". That was a
 * live defect: hull#471 fixed it for the spawn allowlist, where every tool was
 * denied; the compiler and linker vtables kept splitting on '/' only, so on
 * Windows `hull build` printed "compiling with C:\...\cc.exe" and recorded that
 * absolute path as the `cc` field inside package.sig - a developer's directory
 * layout baked into a build artifact, and a value that differs per machine for
 * what is supposed to be the same toolchain.
 *
 * The suffix strip is what makes the name host-independent, which is what the
 * consumers actually compare against: build.lua matches `cosmocc` and `tcc`,
 * and test_compiler asserts a plain `cc`. Narrow by construction - only
 * ".com" and ".exe", only trailing, only the suffix removed.
 *
 * Case-SENSITIVE, matching the comparisons it feeds. "CC.EXE" keeps its
 * suffix, exactly as a bare "CC" is not "cc" today; folding case would be a
 * real behaviour change and wrong on POSIX, where case is significant.
 *
 * @returns 0 on success, -1 on a NULL/oversized argument (out is emptied).
 */
int hl_host_tool_name(const char *invocation, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return -1;
    out[0] = '\0';
    if (!invocation) return -1;

    const char *base = invocation;
    for (const char *c = invocation; *c; c++)
        if (*c == '/' || *c == '\\') base = c + 1;

    size_t blen = strlen(base);
    static const char *const sfx[] = { ".com", ".exe", NULL };
    for (const char *const *s = sfx; *s; s++) {
        size_t slen = strlen(*s);
        if (blen > slen && memcmp(base + blen - slen, *s, slen) == 0) {
            blen -= slen;
            break;
        }
    }

    if (blen >= out_sz) return -1;   /* a truncated name would match nothing */
    memcpy(out, base, blen);
    out[blen] = '\0';
    return 0;
}

/* ── PATH search ────────────────────────────────────────────────────
 *
 * The previous (doctor-local) implementation split on ':' and joined with
 * '/', which cannot work on Windows: PATH is ';'-separated and components
 * are `C:\...`, so ':' splitting shreds the drive letters and every probe
 * reports "not found" regardless of what is installed.
 */
/* Join one PATH component - passed as a (pointer, length) slice INTO the
 * caller's PATH string, so the component is never copied out - with `name` +
 * `ext`, and test it for executability.
 *
 * Composing in a SINGLE buffer keeps the frame at one PATH_MAX. This runs on
 * the tool VM's stack alongside the build machinery, so three chained
 * PATH_MAX buffers (component + leaf + candidate) was worth collapsing. An
 * over-long join is rejected rather than truncated - a truncated path could
 * name a different, existing file. */
/* Does `s` begin with a Windows drive prefix (`C:\` or `C:/`)? */
static int looks_like_drive_prefix(const char *s)
{
    if (!s || !s[0] || s[1] != ':') return 0;
    if (!((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z'))) return 0;
    return s[2] == '\\' || s[2] == '/';
}

/* Which character separates entries in THIS search list?
 *
 * Not a property of the host, which is what an earlier revision assumed. On
 * Windows both shapes occur, and the host does not tell you which you were
 * handed:
 *
 *   Win32   C:\tools;C:\Program Files\LLVM\bin      (';', backslashes)
 *   POSIX   /C/tools:/C/Program Files/LLVM/bin      (':', forward slashes)
 *
 * The POSIX shape is not an edge case there - it is what the ONLY Hull build
 * that runs on Windows actually sees. A Cosmopolitan APE is handed a
 * POSIX-ified PATH by its own runtime (measured on Windows 11:
 * `/C/Users/...:/C/Program Files (x86)/...`), and an MSYS2 or Git-Bash shell
 * exports the same shape. Splitting that on ';' yields ONE nonsense component,
 * so every probe missed whatever was installed - the exact failure this
 * resolver was written to end.
 *
 * Detect from the string:
 *   - any ';' means Win32. A ';' cannot appear inside a Windows path
 *     component, and a POSIX list would not carry one either.
 *   - otherwise a leading drive prefix means a SINGLE Win32 component, where
 *     the ':' belongs to the drive letter and must not split. Returning ';'
 *     for it leaves the string whole, which is the right answer.
 *   - otherwise ':'.
 *
 * On a POSIX host neither Windows shape can arise, so this is a no-op there. */
static char detect_list_sep(const char *path_env)
{
    if (strchr(path_env, ';'))          return ';';
    if (looks_like_drive_prefix(path_env)) return ';';
    return ':';
}

/* Which separator should join this PATH component to the leaf?
 *
 * The component's own, so the composed path reads the way whoever set PATH
 * wrote it: `C:\tools\gcc.exe` from a native Windows PATH, `/c/msys64/usr/bin/
 * gcc` from the POSIX-shaped PATH an MSYS2 shell exports inside a Windows
 * process. Windows file APIs accept either separator, so this is presentation
 * rather than function - but these paths are printed (hull doctor, hull tools
 * list) and a mixed `/c/msys64/usr/bin\gcc` reads like a bug. A component with
 * no separator at all (a bare `C:`, or a relative directory) has no convention
 * to preserve, so the host's own is used. */
static char component_sep(const char *dir, size_t dlen)
{
    for (size_t i = 0; i < dlen; i++) {
        if (dir[i] == '\\') return '\\';
        if (dir[i] == '/')  return '/';
    }
    return hl_host_dir_sep();
}

/* An absolute PATH component: "/..." anywhere; on Windows also "\\..." and a
 * drive form "X:\\..." / "X:/..." (a bare "X:" is drive-relative). */
static int component_is_absolute(const char *dir, size_t dlen, int win)
{
    if (dir[0] == '/') return 1;
    if (!win) return 0;
    if (dir[0] == '\\') return 1;
    return dlen >= 3 &&
           ((dir[0] >= 'A' && dir[0] <= 'Z') || (dir[0] >= 'a' && dir[0] <= 'z')) &&
           dir[1] == ':' && (dir[2] == '\\' || dir[2] == '/');
}

static int try_candidate(const char *dir, size_t dlen, char sep,
                         const char *name, const char *ext,
                         char *out, size_t out_sz)
{
    char candidate[PATH_MAX];
    /* Bound dlen BEFORE narrowing it for "%.*s". A precision argument is an
     * int, and a negative one means "precision omitted" - so a component
     * longer than INT_MAX would silently print past the intended slice, to
     * the NUL. Any component that cannot fit the buffer anyway is rejected
     * here, which makes the cast provably in range. */
    if (dlen >= sizeof(candidate)) return 0;

    int n = snprintf(candidate, sizeof(candidate), "%.*s%c%s%s",
                     (int)dlen, dir, sep, name, ext);
    if (n <= 0 || (size_t)n >= sizeof(candidate)) return 0;
    if (access(candidate, X_OK) != 0) return 0;

    n = snprintf(out, out_sz, "%s", candidate);
    if (n <= 0 || (size_t)n >= out_sz) {
        /* The caller's buffer is too small for the resolved path. snprintf has
         * ALREADY written a truncated string, so clearing it is not optional:
         * this function's contract is that a 0 return leaves `out` empty, and
         * a truncated path is worse than none - it names a different file. */
        out[0] = '\0';
        return 0;
    }
    return 1;
}

int hl_host_is_batch_file(const char *path)
{
    if (!path || !hl_host_is_windows()) return 0;
    size_t len = strlen(path);
    /* Windows drops trailing dots and spaces from a file name, so
     * "x.bat. " opens x.bat. */
    while (len > 0 && (path[len - 1] == '.' || path[len - 1] == ' ')) len--;
    if (len < 4 || path[len - 4] != '.') return 0;
    char ext[4];
    for (int i = 0; i < 3; i++) {
        char c = path[len - 3 + i];
        ext[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    ext[3] = '\0';
    return strcmp(ext, "bat") == 0 || strcmp(ext, "cmd") == 0;
}

int hl_host_find_in_path(const char *name, char *out, size_t out_sz)
{
    return hl_host_find_in_path_ex(getenv("PATH"), name, out, out_sz);
}

int hl_host_find_in_path_ex(const char *path_env, const char *name,
                            char *out, size_t out_sz)
{
    if (!name || !*name || !out || out_sz == 0) return 0;
    out[0] = '\0';

    if (!path_env || !*path_env) return 0;

    int  win      = hl_host_is_windows();
    char list_sep = detect_list_sep(path_env);

    /* The PATHEXT forms worth probing for a toolchain binary. An entry with
     * an explicit extension already (e.g. "busybox.exe") still tries the bare
     * form first, so an exact name always wins. Never ".bat" / ".cmd": a
     * batch file runs under cmd.exe, which parses its arguments again (% and
     * " expansion: BatBadBut), and every caller of this walker either spawns
     * the hit or reports what a spawn would run (audit 18). */
    if (hl_host_is_batch_file(name)) return 0;
    static const char *win_ext[] = { "", ".exe", ".com", NULL };
    static const char *posix_ext[] = { "", NULL };
    const char **exts = win ? win_ext : posix_ext;

    /* Scan PATH IN PLACE, copying only one component at a time.
     *
     * The obvious implementation - copy the whole PATH into a fixed stack
     * buffer and tokenize destructively - silently loses entries: a Windows
     * user PATH is a registry value that may legitimately run to tens of KB,
     * so any fixed cap can drop the tail and make a genuinely installed
     * toolchain report as "not found" (the exact failure mode this function
     * exists to fix). Scanning in place has no cap, and drops ~8 KB of stack.
     *
     * try_candidate composes straight from the (pointer, length) slice, so no
     * per-component copy happens either. */
    for (const char *dir = path_env; dir; ) {
        const char *sep = strchr(dir, list_sep);
        size_t dlen = sep ? (size_t)(sep - dir) : strlen(dir);

        /* Windows PATH components are frequently quoted; strip a pair. */
        const char *d = dir;
        if (dlen >= 2 && d[0] == '"' && d[dlen - 1] == '"') {
            d++;
            dlen -= 2;
        }

        /* Skip empty components (a leading, doubled or trailing separator -
         * very common on Windows). An empty component must NOT be probed:
         * joining it would yield a current-directory-relative candidate, so
         * a file in the process's cwd could shadow a real toolchain binary. */
        /* Likewise "." and every other RELATIVE component: it names a
         * directory relative to the cwd - usually the app directory - so a
         * repo shipping `cc` was run as the compiler for anyone whose PATH
         * held "." (the same hole tool_bdir_trusted closed for -B). */
        if (dlen > 0 && component_is_absolute(d, dlen, win)) {
            for (const char **e = exts; *e; e++)
                if (try_candidate(d, dlen, component_sep(d, dlen),
                                  name, *e, out, out_sz))
                    return 1;
        }

        dir = sep ? sep + 1 : NULL;
    }
    return 0;
}

char *hl_host_path_absolute_only(const char *path_env)
{
    if (!path_env) return NULL;
    size_t total = strlen(path_env);
    char *out = malloc(total + 1);       /* the result is never longer */
    if (!out) return NULL;
    size_t olen = 0;
    int  win      = hl_host_is_windows();
    char list_sep = detect_list_sep(path_env);
    for (const char *dir = path_env; dir; ) {
        const char *sep = strchr(dir, list_sep);
        size_t dlen = sep ? (size_t)(sep - dir) : strlen(dir);
        const char *d = dir;
        size_t tlen = dlen;
        if (tlen >= 2 && d[0] == '"' && d[tlen - 1] == '"') {
            d++;
            tlen -= 2;
        }
        if (tlen > 0 && component_is_absolute(d, tlen, win)) {
            if (olen > 0) out[olen++] = list_sep;
            memcpy(out + olen, dir, dlen);   /* as written, quotes kept */
            olen += dlen;
        }
        dir = sep ? sep + 1 : NULL;
    }
    out[olen] = '\0';
    return out;
}

/* -- Path form ----------------------------------------------------- */

/* A "~<digit>" in a component: the shape of an 8.3 short name. */
static int has_short_name_tilde(const char *s, size_t l)
{
    for (size_t i = 0; i + 1 < l; i++)
        if (s[i] == '~' && s[i + 1] >= '0' && s[i + 1] <= '9') return 1;
    return 0;
}

int hl_host_path_unsafe_on_windows(const char *path)
{
    if (!path || !hl_host_is_windows()) return 0;
    if (strpbrk(path, "\\:")) return 1;
    for (const char *p = path; *p; ) {
        const char *e = strchr(p, '/');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        int dots = (l == 1 && p[0] == '.') || (l == 2 && p[0] == '.' && p[1] == '.');
        if (l > 0 && !dots &&
            (p[l - 1] == '.' || p[l - 1] == ' ' || has_short_name_tilde(p, l)))
            return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}


int hl_host_normalize_path(const char *path, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return -1;
    out[0] = 0;
    if (!path) return -1;

    size_t len = strlen(path);
    if (len + 1 > out_sz) return -1;

    /* A drive letter is exactly ONE alphabetic character, a ':', and a
     * separator. Anything longer before the ':' is a URI scheme and must be
     * left alone (a 'postgres://' DSN reaches this function too). */
    int drive = hl_host_is_windows() &&
                ((path[0] >= 'A' && path[0] <= 'Z') ||
                 (path[0] >= 'a' && path[0] <= 'z')) &&
                path[1] == ':' &&
                (path[2] == '/' || path[2] == '\\');

    if (!drive) {
        memcpy(out, path, len + 1);
        hl_host_canon_drive(out);
        return len >= 2 && out[1] != path[1]; /* 1: "/d..." became "/D..." */
    }

    /* '/' + letter + the rest, which already starts with its own separator:
     * "D:/a/x" -> "/D" + "/a/x". One byte longer than the input, so the
     * length check above is re-run against the real output size. */
    if (len + 2 > out_sz) return -1;

    size_t n = 0;
    out[n++] = '/';
    out[n++] = (path[0] >= 'a' && path[0] <= 'z') ? (char)(path[0] - 'a' + 'A')
                                                   : path[0];
    for (size_t i = 2; i < len; i++)
        out[n++] = (path[i] == '\\') ? '/' : path[i];
    out[n] = 0;
    return 1;
}

void hl_host_canon_drive(char *path)
{
    if (!path || !hl_host_is_windows()) return;
    if (path[0] == '/' && path[1] >= 'a' && path[1] <= 'z' &&
        (path[2] == '/' || path[2] == '\0'))
        path[1] = (char)(path[1] - 'a' + 'A');
}

int hl_host_pid_alive(long pid)
{
    if (pid <= 0 || pid > INT_MAX) return 0;
#if defined(__COSMOPOLITAN__)
    /* The REAL host, never the test hook: these are Win32 calls. */
    if (IsWindows()) {
        int64_t h = OpenProcess(kNtProcessQueryLimitedInformation, 0,
                                (uint32_t)pid);
        if (!h)
            return GetLastError() == kNtErrorInvalidParameter ? 0 : -1;
        uint32_t code = 0;
        int got = GetExitCodeProcess(h, &code) != 0;
        CloseHandle(h);
        if (!got) return -1;
        return code == kNtStillActive ? 1 : 0;
    }
#endif
    if (kill((pid_t)pid, 0) == 0) return 1;
    return errno == ESRCH ? 0 : -1;
}

/* -- How much a directory grant covers ------------------------------ */

/* Only an absolute value names a home ("C:\Users\x" counts, in its rooted
 * form). A relative one would resolve against the working directory - the
 * app directory - and make it "the home". */
static int home_value_usable(const char *h)
{
    char norm[HL_HOST_PATH_MAX];
    return h && *h && hl_host_normalize_path(h, norm, sizeof norm) >= 0 &&
           norm[0] == '/';
}

const char *hl_host_home(void)
{
    const char *home = getenv("HOME");
    if (home_value_usable(home)) return home;
    home = getenv("USERPROFILE");
    if (home_value_usable(home)) return home;
#if !defined(_WIN32)
    /* Neither set (a service started with an empty environment): the
     * account's home from the password database. Without it every "is this
     * $HOME or above" check had nothing to compare with and answered no
     * (audit 15). Copied: getpwuid's record is overwritten by the next
     * call. */
    if (!hl_host_is_windows()) {
        static char pw_home[PATH_MAX];
        if (!pw_home[0]) {
            struct passwd *pw = getpwuid(geteuid());
            if (pw && pw->pw_dir && pw->pw_dir[0] == '/' &&
                strlen(pw->pw_dir) < sizeof pw_home)
                memcpy(pw_home, pw->pw_dir, strlen(pw->pw_dir) + 1);
        }
        if (pw_home[0]) return pw_home;
    }
#endif
    return NULL;
}

#ifdef HL_HOST_TEST_HOOKS
/* Test builds only: a realpath stand-in (a toolchain's spelling of a
 * drive-less path), and the working directory's drive (0 = the real one,
 * -1 = none can be determined, else the letter). */
static char *(*g_test_realpath)(const char *, char *);
static int g_test_cwd_drive;
void hl_host_test_realpath(char *(*fn)(const char *, char *)) { g_test_realpath = fn; }
void hl_host_test_cwd_drive(int letter) { g_test_cwd_drive = letter; }
#endif

static int host_alpha(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

int hl_host_path_is_root(const char *resolved)
{
    const char *p = resolved;
    if (!p || !p[0]) return 0;
    if (p[0] == '/' && p[1] == '\0') return 1;
    if (!hl_host_is_windows()) return 0;
    /* "\\?\X:\" and "//?/X:/": the drive spelling after the prefix. */
    if ((p[0] == '\\' || p[0] == '/') && (p[1] == '\\' || p[1] == '/') &&
        p[2] == '?' && (p[3] == '\\' || p[3] == '/'))
        p += 4;
    else if (p[0] == '/' && host_alpha(p[1]) &&                /* "/X", "/X/" */
             (p[2] == '\0' || ((p[2] == '/' || p[2] == '\\') && p[3] == '\0')))
        return 1;
    return host_alpha(p[0]) && p[1] == ':' &&                  /* "X:", "X:/" */
           (p[2] == '\0' || ((p[2] == '/' || p[2] == '\\') && p[3] == '\0'));
}

/* The drive letter (upper case) of the working directory, or -1 when it
 * cannot be determined. A drive-less absolute path ("/x") is opened on that
 * drive, as Win32 does. */
static int host_cwd_drive(void)
{
#ifdef HL_HOST_TEST_HOOKS
    if (g_test_cwd_drive < 0) return -1;
    if (g_test_cwd_drive > 0)
        return g_test_cwd_drive >= 'a' ? g_test_cwd_drive - 'a' + 'A' : g_test_cwd_drive;
#endif
    char cwd[PATH_MAX], norm[HL_HOST_PATH_MAX];
    if (!getcwd(cwd, sizeof cwd) ||
        hl_host_normalize_path(cwd, norm, sizeof norm) < 0)
        return -1;
    if (norm[0] == '/' && host_alpha(norm[1]) &&
        (norm[2] == '/' || norm[2] == '\0'))
        return norm[1] >= 'a' ? norm[1] - 'a' + 'A' : norm[1];
    return -1;
}

/* Windows: give a resolved path the drive the filesystem will use for it.
 * A toolchain whose realpath answers a drive-less absolute path drive-less
 * ("/x", cosmocc 4.0.2) leaves it to be compared with drive-qualified ones
 * (HOME, the working directory: "/C/..."), which then never match. The
 * path is opened on the working directory's drive, so it is spelled with
 * that drive. A root stays as it is (it reaches every drive). With no drive
 * to give it: -1, which every caller treats as "refuse". */
static int host_qualify_drive(char *out)
{
    if (!hl_host_is_windows() || hl_host_path_is_root(out)) return 0;
    if (out[0] != '/') return host_alpha(out[0]) && out[1] == ':' ? 0 : -1;
    if (host_alpha(out[1]) && (out[2] == '/' || out[2] == '\0')) return 0;
    int d = host_cwd_drive();
    size_t n = strlen(out);
    if (d < 0 || n + 2 + 1 > PATH_MAX) return -1;
    memmove(out + 2, out, n + 1);
    out[0] = '/';
    out[1] = (char)d;
    return 0;
}

/* realpath in the rooted form ("C:\x" -> "/C/x"), trailing '/' dropped, and
 * on Windows always drive-qualified (host_qualify_drive). */
static int host_realpath(const char *path, char *out)
{
    char norm[HL_HOST_PATH_MAX];
    if (!path || hl_host_normalize_path(path, norm, sizeof norm) < 0) return -1;
#ifdef HL_HOST_TEST_HOOKS
    if (g_test_realpath) {
        if (!g_test_realpath(norm, out)) return -1;
    } else
#endif
    if (!realpath(norm, out)) return -1;
    size_t n = strlen(out);
    while (n > 1 && out[n - 1] == '/') out[--n] = 0;
    return host_qualify_drive(out);
}

/* The conservative refusal predicate on two resolved paths: does @p rp reach
 * @p target? A root (hl_host_path_is_root, any drive in any spelling) reaches
 * every path; any other @p rp only its own subtree - same drive, component
 * boundary, case-insensitive on Windows. Use it only where 1 means REFUSE. */
static int host_rp_covers(const char *rp, const char *target)
{
    if (hl_host_path_is_root(rp)) return 1;
    size_t l = strlen(rp);
    int same;
    if (hl_host_is_windows()) {
        same = 1;
        for (size_t i = 0; i < l; i++) {
            char a = rp[i], b = target[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b || !target[i]) { same = 0; break; }
        }
    } else {
        same = strncmp(rp, target, l) == 0;
    }
    return same && (target[l] == '\0' || target[l] == '/');
}

/* host_realpath for a path that need not exist yet: its nearest existing
 * ancestor resolved, the rest appended. A '.' or '..' in the part that does
 * not exist cannot be resolved without it, so that fails. */
static int host_realpath_loose(const char *path, char *out, int depth)
{
    if (host_realpath(path, out) == 0) return 0;
    if (depth > 64) return -1;
    char buf[HL_HOST_PATH_MAX];
    if (!path || hl_host_normalize_path(path, buf, sizeof buf) < 0) return -1;
    size_t n = strlen(buf);
    while (n > 1 && buf[n - 1] == '/') buf[--n] = 0;
    char *slash = strrchr(buf, '/');
    const char *tail = slash ? slash + 1 : buf;
    if (!tail[0] || strcmp(tail, ".") == 0 || strcmp(tail, "..") == 0)
        return -1;
    char parent[HL_HOST_PATH_MAX];
    if (!slash)            snprintf(parent, sizeof parent, ".");
    else if (slash == buf) snprintf(parent, sizeof parent, "/");
    else                   snprintf(parent, sizeof parent, "%.*s",
                                    (int)(slash - buf), buf);
    if (host_realpath_loose(parent, out, depth + 1) != 0) return -1;
    size_t ol = strlen(out), tl = strlen(tail);
    if (ol + 1 + tl + 1 > PATH_MAX) return -1;
    if (strcmp(out, "/") != 0) out[ol++] = '/';
    memcpy(out + ol, tail, tl + 1);
    /* An ancestor that resolved to the root leaves the result drive-less. */
    return host_qualify_drive(out);
}

/* Resolve @p path (need not exist) and $HOME/<sub> (sub may be NULL, and need
 * not exist) in two forms: @p hr spelled under the resolved home, and @p hr2
 * with $HOME/<sub> itself resolved where it exists. With a symlinked ~/.hull
 * (-> /data/hull) the plain form missed every path through the link:
 * HULL_CACHE_DIR=~/.hull/keys resolves to /data/hull/keys, which is not under
 * /home/u/.hull (audit 12). Callers test both forms. */
static int host_rp_and_home(const char *path, const char *sub,
                            char rp[PATH_MAX], char hr[PATH_MAX],
                            char hr2[PATH_MAX])
{
    const char *home = hl_host_home();
    if (!home || host_realpath_loose(path, rp, 0) != 0 ||
        host_realpath_loose(home, hr, 0) != 0)
        return -1;
    if (sub && *sub) {
        size_t n = strlen(hr);
        if (n + 1 + strlen(sub) + 1 > PATH_MAX) return -1;
        if (strcmp(hr, "/") != 0) hr[n++] = '/';
        memcpy(hr + n, sub, strlen(sub) + 1);
    }
    if (host_realpath_loose(hr, hr2, 0) != 0)
        memcpy(hr2, hr, strlen(hr) + 1);
    return 0;
}

/* Both fail closed (1): a home that is unknown, or a path that cannot be
 * resolved (a '.' / '..' in the part that does not exist yet), cannot be
 * shown to stay clear of it. They answered 0, so HULL_CACHE_DIR=~/.hull/x/..
 * /keys/y passed the pre-mkdir check and its directories were made inside
 * ~/.hull/keys (audit 14). */
int hl_host_path_covers_home(const char *path, const char *sub)
{
    char rp[PATH_MAX], hr[PATH_MAX], hr2[PATH_MAX];
    if (host_rp_and_home(path, sub, rp, hr, hr2) != 0) return 1;
    return host_rp_covers(rp, hr) || host_rp_covers(rp, hr2);
}

int hl_host_path_under_home(const char *path, const char *sub)
{
    char rp[PATH_MAX], hr[PATH_MAX], hr2[PATH_MAX];
    if (host_rp_and_home(path, sub, rp, hr, hr2) != 0) return 1;
    return host_rp_covers(hr, rp) || host_rp_covers(hr2, rp);
}

int hl_host_path_too_broad(const char *path)
{
    char rp[PATH_MAX];
    if (host_realpath(path, rp) != 0) return 1;
    /* "/", and on Windows a bare drive root ("/C", "C:", "C:/"). */
    if (hl_host_path_is_root(rp)) return 1;
    /* No home known at all: only the root is known to be too broad here.
     * The app sandbox's app-directory check must still accept an ordinary
     * directory; tool mode's write grants refuse on an unknown home
     * themselves (hl_tool_path_too_broad). */
    if (!hl_host_home()) return 0;
    return hl_host_path_covers_home(rp, NULL);
}

int hl_host_thread_count(void)
{
    DIR *d = opendir("/proc/self/task");
    if (!d) return -1;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL)
        if (de->d_name[0] >= '0' && de->d_name[0] <= '9') n++;
    closedir(d);
    return n > 0 ? n : -1;
}

int hl_host_wait_thread_count(int want, int max_ms)
{
    int n = hl_host_thread_count();
    for (int i = 0; n > want && i < max_ms; i++) {
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
        n = hl_host_thread_count();
    }
    return n;
}
