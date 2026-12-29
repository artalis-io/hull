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
#include <libc/nt/struct/filetime.h>    /* GetProcessTimes */
#include <libc/nt/synchronization.h>    /* WaitForSingleObject */
#include <libc/nt/enum/wait.h>          /* kNtWaitTimeout */
#endif
#if defined(__APPLE__) && !defined(__COSMOPOLITAN__)
#include <sys/sysctl.h>   /* KERN_PROC_PID: a process's start time */
#include <sys/proc.h>     /* SZOMB */
#endif
#include <stdint.h>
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
/* The procfs root the identity probe reads (NULL = "/proc"). */
static const char *g_proc_root = NULL;
void hl_host_test_proc_root(const char *root) { g_proc_root = root; }
/* Model a host with no start-time source: only kill(pid, 0) is probed. */
static int g_no_start_source = 0;
void hl_host_test_no_start_source(int on) { g_no_start_source = on; }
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

/* -- Process identity (#1375) --------------------------------------- */

int hl_proc_id_format(const HlProcId *id, char *buf, size_t n)
{
    if (!id || !buf || n == 0) return -1;
    int w = snprintf(buf, n, "%ld-%ld-%llu", id->pid, id->native_pid, id->start);
    return (w < 0 || (size_t)w >= n) ? -1 : 0;
}

/* One run of 1-20 decimal digits from s[*i], into *v. */
static int proc_num(const char *s, size_t len, size_t *i, unsigned long long *v)
{
    size_t st = *i;
    unsigned long long x = 0;
    while (*i < len && s[*i] >= '0' && s[*i] <= '9') {
        unsigned d = (unsigned)(s[*i] - '0');
        if (x > (~0ULL - d) / 10) return -1;
        x = x * 10 + d;
        (*i)++;
    }
    if (*i == st || *i - st > 20) return -1;
    *v = x;
    return 0;
}

int hl_proc_id_parse(const char *s, size_t len, HlProcId *out)
{
    if (!s || !out) return -1;
    memset(out, 0, sizeof *out);
    unsigned long long pid = 0, nat = 0, st = 0;
    size_t i = 0;
    if (proc_num(s, len, &i, &pid) != 0 || pid == 0 || pid > INT_MAX) return -1;
    if (i == len) {                               /* legacy: a bare pid */
        out->pid = (long)pid;
        return 0;
    }
    if (s[i++] != '-' || proc_num(s, len, &i, &nat) != 0 || nat > UINT32_MAX ||
        i >= len || s[i++] != '-' || proc_num(s, len, &i, &st) != 0 || i != len)
        return -1;
    out->pid = (long)pid;
    out->native_pid = (long)nat;
    out->start = st;
    return 0;
}

HlProcState hl_proc_id_decide(const HlProcId *rec, const HlProcProbe *p)
{
    if (!rec || !p) return HL_PROC_UNKNOWN;
    if (p->exists == 0) return HL_PROC_DEAD;
    if (rec->start == 0) return HL_PROC_UNKNOWN;     /* insufficient record */
    if (p->exists != 1 || p->start == 0) return HL_PROC_UNKNOWN;
    if (p->start != rec->start) return HL_PROC_DEAD; /* the id was reused */
    if (p->active == 1) return HL_PROC_ALIVE;
    if (p->active == 0) return HL_PROC_DEAD;
    return HL_PROC_UNKNOWN;
}

#if defined(__COSMOPOLITAN__)
static unsigned long long proc_filetime(const struct NtFileTime *t)
{
    return ((unsigned long long)t->dwHighDateTime << 32) | t->dwLowDateTime;
}

/* Win32: the creation time and state of a Win32 process id. */
static void proc_probe_win32(long native, HlProcProbe *p)
{
    p->exists = -1; p->start = 0; p->active = -1;
    if (native <= 0 || native > (long)UINT32_MAX) return;
    /* SYNCHRONIZE lets the handle be waited on: an exit code of 259
     * (STILL_ACTIVE) is also a code a process can exit with. Where only the
     * query right is granted, 259 says nothing. */
    int sync = 1;
    int64_t h = OpenProcess(kNtProcessQueryLimitedInformation | kNtProcessSynchronize,
                            0, (uint32_t)native);
    if (!h && GetLastError() != kNtErrorInvalidParameter) {
        sync = 0;
        h = OpenProcess(kNtProcessQueryLimitedInformation, 0, (uint32_t)native);
    }
    if (!h) {
        /* ERROR_INVALID_PARAMETER: no process has this id. Anything else
         * (ACCESS_DENIED for a protected process) says nothing. */
        if (GetLastError() == kNtErrorInvalidParameter) p->exists = 0;
        return;
    }
    p->exists = 1;
    struct NtFileTime cr, ex, k, u;
    if (GetProcessTimes(h, &cr, &ex, &k, &u)) p->start = proc_filetime(&cr);
    if (sync) {
        uint32_t w = WaitForSingleObject(h, 0);
        if (w == 0) p->active = 0;                    /* WAIT_OBJECT_0: exited */
        else if (w == kNtWaitTimeout) p->active = 1;
    } else {
        uint32_t code = 0;
        if (GetExitCodeProcess(h, &code) && code != kNtStillActive) p->active = 0;
    }
    CloseHandle(h);
}
#endif

#if defined(__linux__) || defined(__COSMOPOLITAN__)
/* Linux 5.6+: /proc/<pid>/stat reports a start time shifted by the READER's
 * time-namespace boottime offset, so a reader in another time namespace sees
 * another value for the same process. Every start time Hull records or
 * compares has the reader's own offset taken off (this namespace's offset,
 * from <root>/self/timens_offsets), which makes it the same in every time
 * namespace. No file (an older kernel, no CONFIG_TIME_NS): offset 0. -1 when
 * the offset cannot be read or is not a whole number of clock ticks - the
 * start time is then not read, and the record reads unknown. */
static int proc_boottime_offset_ticks(const char *root, long long *ticks)
{
    char path[PATH_MAX], buf[256];
    *ticks = 0;
    /* timens_offsets describes the namespace this process's CHILDREN get.
     * After an unshare(CLONE_NEWTIME), until a fork - or, since Linux 6.0,
     * an exec - moves the process into it, that is not the namespace its
     * stat values are shifted by: the two links differ, and the offset does
     * not apply. Both links missing (ENOENT) means no time namespaces;
     * any other failure, or only one link, cannot be judged. */
    char l1[128], l2[128];
    snprintf(path, sizeof path, "%s/self/ns/time", root);
    ssize_t n1 = readlink(path, l1, sizeof l1);
    int e1 = errno;
    snprintf(path, sizeof path, "%s/self/ns/time_for_children", root);
    ssize_t n2 = readlink(path, l2, sizeof l2);
    int e2 = errno;
    if (n1 < 0 && n2 < 0 && e1 == ENOENT && e2 == ENOENT) {
        /* no time namespaces: the offsets file is checked below */
    } else if (n1 <= 0 || n2 <= 0 || n1 >= (ssize_t)sizeof l1 ||
               n2 >= (ssize_t)sizeof l2 || n1 != n2 ||
               memcmp(l1, l2, (size_t)n1) != 0) {
        return -1;
    }
    snprintf(path, sizeof path, "%s/self/timens_offsets", root);
    FILE *f = fopen(path, "r");
    if (!f) return errno == ENOENT ? 0 : -1;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    const char *l = strstr(buf, "boottime ");
    if (!l || (l != buf && l[-1] != '\n')) return -1;
    long long sec = 0, nsec = 0;
    if (sscanf(l + 9, "%lld %lld", &sec, &nsec) != 2) return -1;
    long tck = sysconf(_SC_CLK_TCK);
    if (tck <= 0 || tck > 1000000000L || nsec < 0 || nsec >= 1000000000LL) return -1;
    long long tick_ns = 1000000000LL / tck;
    if (1000000000LL % tck != 0 || nsec % tick_ns != 0) return -1;
    if (sec > LLONG_MAX / tck || sec < LLONG_MIN / tck) return -1;
    *ticks = sec * tck + nsec / tick_ns;
    return 0;
}

/* Linux: /proc/<pid>/stat - field 22 the start time in clock ticks since
 * boot, field 3 the state. -1 when /proc cannot answer. */
static int proc_probe_procfs(long pid, HlProcProbe *p)
{
    char path[PATH_MAX], buf[1024];
    const char *root = "/proc";
#ifdef HL_HOST_TEST_HOOKS
    if (g_proc_root) root = g_proc_root;
#endif
    snprintf(path, sizeof path, "%s/%ld/stat", root, pid);
    FILE *f = fopen(path, "r");
    if (!f) {
        /* ENOENT is "no such process" only when the kernel agrees: with no
         * /proc mounted (a minimal chroot or container) every pid reads
         * ENOENT, this process's own included. */
        if (errno == ENOENT && kill((pid_t)pid, 0) != 0 && errno == ESRCH) {
            p->exists = 0;
            return 0;
        }
        return -1;
    }
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    char *rp = strrchr(buf, ')');           /* comm may hold spaces, parens */
    if (!rp || rp[1] != ' ') return -1;
    char state = rp[2];
    char *q = rp + 2;
    for (int field = 3; field < 22; field++) {   /* skip to field 22 */
        q = strchr(q, ' ');
        if (!q) return -1;
        q++;
    }
    char *end = NULL;
    errno = 0;
    unsigned long long st = strtoull(q, &end, 10);
    if (errno || end == q) return -1;
    p->exists = 1;
    /* A zombie thread-group leader (main thread exited, others running)
     * also reads Z, so dead; Hull's recorded processes never do that. */
    p->active = (state == 'Z' || state == 'X' || state == 'x') ? 0 : 1;
    long long off = 0;
    /* A process that started before its reader's namespace "booted" (a
     * negative boottime offset larger than its age) is reported wrapped:
     * the kernel adds the s64 offset to a u64 start and the sum wraps, to a
     * value no real uptime reaches (2^63 ns is ~292 years) and that cannot
     * be taken back to the tick. Such a start is not read: unknown. */
    long tck = sysconf(_SC_CLK_TCK);
    const long long lim = 1LL << 62;                      /* st - off cannot wrap */
    if (tck > 0 && tck <= 1000000000L &&
        st <= (1ULL << 63) / (unsigned long long)(1000000000L / tck) &&
        proc_boottime_offset_ticks(root, &off) == 0 && st < (unsigned long long)lim &&
        off > -lim && off < lim && (long long)st - off > 0)
        p->start = (unsigned long long)((long long)st - off);
    return 0;                       /* start 0 = not read: unknown, not dead */
}
#endif

#if defined(__APPLE__) && !defined(__COSMOPOLITAN__)
static void proc_probe_darwin(long pid, HlProcProbe *p)
{
    p->exists = -1; p->start = 0; p->active = -1;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid };
    struct kinfo_proc kp;
    size_t len = sizeof kp;
    memset(&kp, 0, sizeof kp);
    if (sysctl(mib, 4, &kp, &len, NULL, 0) != 0) return;
    if (len == 0) { p->exists = 0; return; }
    p->exists = 1;
    p->start = (unsigned long long)kp.kp_proc.p_starttime.tv_sec * 1000000ULL +
               (unsigned long long)kp.kp_proc.p_starttime.tv_usec;
    p->active = kp.kp_proc.p_stat == SZOMB ? 0 : 1;
}
#endif

/* No start-time source: kill(pid, 0) can show a process gone (ESRCH), or
 * that SOME process has the id (0), never that it is the recorded one - so an
 * existing id reads unknown in hl_proc_id_decide (no start time). EPERM and
 * anything else say nothing. Not used on Windows. */
static void proc_probe_kill(long pid, HlProcProbe *p)
{
    p->exists = -1; p->start = 0; p->active = -1;
    if (kill((pid_t)pid, 0) == 0) p->exists = 1;
    else if (errno == ESRCH) p->exists = 0;
}

static void proc_probe(const HlProcId *id, HlProcProbe *p)
{
    p->exists = -1; p->start = 0; p->active = -1;
#ifdef HL_HOST_TEST_HOOKS
    /* Never on Windows, which is not probed with kill(2). */
    if (g_no_start_source && !hl_host_is_windows()) {
        proc_probe_kill(id->native_pid > 0 ? id->native_pid : id->pid, p);
        return;
    }
#endif
#if defined(__COSMOPOLITAN__)
    if (IsWindows()) {
        /* Only the Win32 id is probed. A record without one (written
         * before this, or by 4.0.2, whose pid may be either kind) cannot be
         * mapped and stays unknown. */
        if (id->native_pid > 0) proc_probe_win32(id->native_pid, p);
        return;
    }
    if (IsLinux() && proc_probe_procfs(id->native_pid > 0 ? id->native_pid : id->pid, p) == 0)
        return;
#elif defined(__linux__)
    if (proc_probe_procfs(id->native_pid > 0 ? id->native_pid : id->pid, p) == 0)
        return;
#elif defined(__APPLE__)
    proc_probe_darwin(id->native_pid > 0 ? id->native_pid : id->pid, p);
    if (p->exists != -1) return;
#endif
    proc_probe_kill(id->native_pid > 0 ? id->native_pid : id->pid, p);
}

int hl_proc_id_self(HlProcId *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    out->pid = (long)getpid();
    out->native_pid = out->pid;
#if defined(__COSMOPOLITAN__)
    if (IsWindows()) {
        out->native_pid = (long)GetCurrentProcessId();
        struct NtFileTime cr, ex, k, u;
        if (GetProcessTimes(GetCurrentProcess(), &cr, &ex, &k, &u))
            out->start = proc_filetime(&cr);
        return 0;
    }
#endif
    HlProcProbe p;
    proc_probe(out, &p);
    if (p.exists == 1) out->start = p.start;
    return 0;
}

HlProcState hl_proc_id_check(const HlProcId *id)
{
    if (!id || id->pid > INT_MAX || id->native_pid < 0) return HL_PROC_UNKNOWN;
    /* A non-positive pid is a malformed record, not a process shown absent. */
    if (id->pid <= 0) return HL_PROC_UNKNOWN;
#if defined(__COSMOPOLITAN__)
    int windows = IsWindows();
#else
    int windows = 0;
#endif
    /* Off Windows the native id is a pid_t: a larger one would probe a
     * negative pid (a process group, for kill). */
    if (!windows && id->native_pid > INT_MAX) return HL_PROC_UNKNOWN;
    /* No special case for a host without a start-time source (native BSDs,
     * a cosmo APE on macOS or a BSD): every record there has start 0, so an
     * existing id is unknown - never alive - and only an absent one (ESRCH)
     * is dead. On Windows a record without a Win32 id is never probed. */
    HlProcProbe p;
    proc_probe(id, &p);
    return hl_proc_id_decide(id, &p);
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

/* realpath in the rooted form ("C:\x" -> "/C/x"), trailing '/' dropped. */
static int host_realpath(const char *path, char *out)
{
    char norm[HL_HOST_PATH_MAX];
    if (!path || hl_host_normalize_path(path, norm, sizeof norm) < 0) return -1;
    if (!realpath(norm, out)) return -1;
    size_t n = strlen(out);
    while (n > 1 && out[n - 1] == '/') out[--n] = 0;
    return 0;
}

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

/* The conservative refusal predicate on two resolved paths: does @p rp reach
 * @p target? A root (hl_host_path_is_root, any drive in any spelling) reaches
 * every path; any other @p rp only its own subtree - same drive, component
 * boundary, case-insensitive on Windows. This is a security-policy answer,
 * not filesystem ancestry: "/C" is not an ancestor of "/V/x", but a caller
 * asking whether a grant of "/C" is too broad must not be told it is clear of
 * a home on V: (#1375). Use it only where 1 means REFUSE; never to allow. */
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

#ifdef HL_HOST_TEST_HOOKS
/* Test builds only: host_rp_covers on two given resolved paths, so the
 * Windows spellings can be checked on a host where they do not resolve. */
int hl_host_test_rp_covers(const char *rp, const char *target)
{
    return host_rp_covers(rp, target);
}
#endif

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
    return 0;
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
    /* The root, or a bare drive root: cosmo spells it "/C", a native build
     * "C:" / "C:/". host_realpath strips a trailing separator and never
     * answers a backslash or "\\?\" form, so the spellings the predicate adds
     * beyond this function's old inline test do not reach it here. */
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
