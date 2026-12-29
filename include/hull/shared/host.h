/*
 * shared/host.h - host-OS facts and user-facing command rendering.
 *
 * Hull ships one binary that runs on POSIX hosts AND, as a Cosmopolitan APE,
 * on Windows. A handful of user-visible things differ per host and were
 * previously open-coded (or simply assumed POSIX) in doctor, build, and the
 * tool VM:
 *
 *   - the PATH list separator (':' vs ';') and the directory separator,
 *   - the executable suffix a produced artifact needs to be launchable,
 *   - how you spell "run the thing in this directory" in the host's shell.
 *
 * This is the ONE place those live. Everything user-facing (doctor hints,
 * `hull build`'s completion line, scaffolding next-steps) renders through
 * hl_host_render_exec() rather than hard-coding "./app".
 *
 * Detection: a native build knows its host at compile time. A cosmo APE does
 * not - the same bytes run on Linux, macOS, BSD, and Windows - so it probes
 * the environment for Windows' always-present variables. That idiom is
 * already load-bearing in cap/tool.c (hl_tool_cosmo_shell), and it is
 * centralized here so there is exactly one definition of "are we on Windows".
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_SHARED_HOST_H
#define HL_SHARED_HOST_H

#include <stddef.h>

/**
 * @brief Is this process running on Windows?
 *
 * 1 on Windows, 0 elsewhere. Constant-folded on native builds; probed from
 * the environment on a cosmo APE (which is the only build that reaches
 * Windows). The result is computed once and cached.
 */
int hl_host_is_windows(void);

/**
 * @brief Test builds only: force hl_host_is_windows() to @p v (0 / 1), or
 * back to the real host with -1. Defined only when host.c is compiled with
 * HL_HOST_TEST_HOOKS (the test binaries' host_th.o); a release build has no
 * such symbol.
 */
void hl_host_test_force_windows(int v);
/* Test builds only: read process stat files under @p root instead of /proc
 * (NULL = /proc), to model a host with no /proc mounted. */
void hl_host_test_proc_root(const char *root);
/* Test builds only: probe with kill(pid, 0) alone, as on a host with no
 * process start-time source (native BSDs, a cosmo APE on macOS / a BSD). */
void hl_host_test_no_start_source(int on);
/* Test builds only: the conservative refusal predicate behind
 * hl_host_path_covers_home / _under_home, applied to two already-resolved
 * paths (no realpath), so Windows drive spellings can be tested anywhere. */
int hl_host_test_rp_covers(const char *rp, const char *target);

/**
 * @brief Would the Windows OS read @p path (an app-supplied path relative to
 * a root, '/'-separated) differently from Hull?
 *
 * 1 on Windows when the path holds a backslash (a separator there) or a ':'
 * (a drive, "C:x" being drive-relative), or a component - other than "." and
 * ".." - that ends in a dot or a space (dropped by the OS: "a.db." opens
 * a.db) or holds "~<digit>" (an 8.3 short name opening its long name). 0
 * elsewhere, and on POSIX hosts, where those are ordinary name bytes.
 *
 * The ONE rule for every app-supplied path Hull checks lexically and then
 * joins with a root (the fs policy's caller paths, the fs resolver, file
 * DSNs from the manifest and db.open, blob roots): a new such check calls
 * this rather than its own copy (audit 44).
 */
int hl_host_path_unsafe_on_windows(const char *path);

/**
 * @brief Short host-OS label: "windows" | "darwin" | "linux" | "posix".
 *
 * For diagnostics and for the tool VM (`tool.host_os()`), which needs to
 * branch on the host rather than on the BUILD platform (`tool.platform_name()`
 * returns "cosmo" for every cosmo build regardless of where it runs).
 */
const char *hl_host_os(void);

/** @brief PATH list separator: ';' on Windows, ':' elsewhere. */
char hl_host_path_list_sep(void);

/** @brief Directory separator for DISPLAY: '\' on Windows, '/' elsewhere. */
char hl_host_dir_sep(void);

/**
 * @brief Suffix a produced executable needs to be launchable on this host.
 *
 * ".com" on Windows, "" elsewhere. Hull's build output is a Cosmopolitan
 * APE; Windows will not execute an extensionless file, and ".com" is the
 * APE convention (it is also how the installer names hull itself). Never
 * returns NULL.
 */
const char *hl_host_exe_suffix(void);

/**
 * @brief Render "run this executable" the way the host's shell needs it.
 *
 * A bare relative path is not runnable in either PowerShell or a POSIX shell
 * (neither searches the current directory), so both need an explicit prefix:
 *
 *   POSIX     ./app
 *   Windows   .\app.com
 *
 * @p path may be absolute (returned as-is, separators normalized for display),
 * relative with a directory part, or a bare name. Windows rendering converts
 * '/' to '\'. This function does NOT append @ref hl_host_exe_suffix - the
 * caller passes the real artifact path, which already carries it.
 *
 * A path carrying a space (or any other shell-significant byte) is QUOTED, so
 * the result stays ONE runnable command rather than several words:
 *
 *   POSIX     '/home/jane doe/myapp/app'
 *   Windows   & 'C:\Users\Jane Doe\myapp\app.com'
 *
 * PowerShell needs the call operator to execute a quoted string; an embedded
 * quote is escaped the way the host's shell expects. The result is a string
 * to PRINT, never a path to exec - callers that need the raw path have it.
 *
 * @returns 0 on success, -1 on a NULL/oversized argument (in which case @p out
 *          is set to an empty string when it is non-NULL and non-zero-sized).
 */
int hl_host_render_exec(const char *path, char *out, size_t out_sz);

/**
 * @brief Buffer size a caller needs for @ref hl_host_normalize_path.
 *
 * The rewrite grows a path by exactly one byte, so this is one over the
 * conventional 4096 POSIX limit.
 */
#define HL_HOST_PATH_MAX 4097

/**
 * @brief Rewrite a drive-letter path into the rooted form POSIX code needs.
 *
 * An MSYS2 / Git Bash shell rewrites a POSIX argument it passes to a NATIVE
 * program into the MIXED form "D:/a/app/data.db" - drive letter, colon,
 * forward slashes. A Cosmopolitan APE is a native program, so this is what
 * hull is handed. The OS layer coped: open(), stat() and mkdir() all accept
 * the mixed form (measured, cosmocc 4.0.2 on Windows 11).
 *
 * Vendored POSIX code does not. SQLite's unix VFS decides absolute-vs-relative
 * with a leading '/' (sqlite3.c: a zPath[0] != slash test), so it treated
 * "D:/a/app/data.db" as RELATIVE, prepended the cwd, and failed to open the
 * nonexistent result - surfacing as "cannot open database D:/a/app/data.db",
 * on a path that plainly exists.
 *
 * So the rewrite is to the one absolute form BOTH layers accept, which is
 * also what cosmo's own getcwd() returns:
 *
 *   D:/a/app/data.db   ->  /D/a/app/data.db
 *   D:\a\app\data.db   ->  /D/a/app/data.db
 *
 * Only a SINGLE letter followed by ':' and a separator is treated as a drive.
 * That cannot collide with a URI scheme (no real scheme is one character), so
 * a "postgres://" DSN passes through untouched, and it cannot collide with a
 * POSIX path, which never has a ':' at index 1. Backslashes are folded to '/'
 * only in the drive-letter case, so a POSIX filename that legitimately
 * contains a backslash is left alone.
 *
 * The drive letter is made upper case on Windows, in this form and in the
 * rooted one ("/d/a" -> "/D/a", hl_host_canon_drive).
 *
 * On a non-Windows host this is a verbatim copy: the mixed form is not a path
 * there, and rewriting it would corrupt a legal (if odd) relative filename.
 *
 * @returns 1 if @p out was rewritten, 0 if copied verbatim, -1 on a NULL or
 *          oversized argument (@p out is emptied when it can be).
 */
int hl_host_normalize_path(const char *path, char *out, size_t out_sz);

/**
 * @brief Make a rooted drive letter upper case, in place, on Windows.
 *
 * A Cosmopolitan APE names drive D as "/D" - and as "/d" when the path came
 * from an MSYS shell (its `cygpath -u` / mktemp spelling), which Windows reads
 * as the same directory. realpath() keeps whichever case it was given, so a
 * comparison or a MAC over the two spellings disagreed: a databases.named DSN
 * under the app directory was refused, and a live `hull dev --agent` session's
 * sidecars read as forged. "/d" and "/d/..." become "/D" and "/D/...". Only the
 * drive letter: the rest of a path keeps its case, so any other difference
 * still compares unequal (refused, not admitted). A no-op off Windows.
 */
void hl_host_canon_drive(char *path);

/* -- Process identity (#1375) ---------------------------------------- */

/**
 * @brief The identity of a process, as another process can verify it later.
 *
 * A pid alone does not identify a process across processes:
 *  - Under Cosmopolitan 5.x on Windows, getpid() is a Cosmopolitan pid (a
 *    random value reserved under C:\ProgramData\cosmo\sig), not the Win32
 *    process id. It is valid for the process's own children (waitpid,
 *    kill), and nothing maps it to a Win32 id. Under 4.0.2 it was the Win32
 *    id.
 *  - Every host reuses pids.
 * So a record that another process checks for liveness stores all three:
 *  - @c pid: getpid(), this platform's own id (what kill / waitpid take);
 *  - @c native_pid: the kernel's id (the Win32 id on Windows, else pid);
 *  - @c start: the kernel's creation time for that id (Windows FILETIME,
 *    Linux /proc start ticks, macOS start microseconds). 0 = not recorded.
 *    Linux start ticks are taken with the reader's own time-namespace
 *    boottime offset removed, so they compare the same from every time
 *    namespace sharing the pid namespace; a start that cannot be placed
 *    (an offset not read exactly, a namespace switch still pending, a
 *    value the kernel wrapped) is left unread (unknown).
 * The outcomes (hl_proc_id_check):
 *  - ALIVE: the id names a running process whose creation time equals the
 *    recorded one. Needs a recorded start time, so a legacy record (written
 *    before #1375) and every record on a host with no start-time source
 *    (native BSDs, a cosmo APE on macOS or a BSD, which record start 0) are
 *    never alive.
 *  - DEAD: the id is conclusively absent here (no such Win32 id, ESRCH, no
 *    /proc entry with the kernel agreeing), or it names a process created at
 *    another time (reused). Only DEAD makes a record eligible for cleanup.
 *  - UNKNOWN: everything else - a malformed id (pid <= 0 or past INT_MAX),
 *    an id that exists but without a start time to compare (legacy, no
 *    source, or a time-namespace offset that cannot be read), a permission
 *    failure, a probe that cannot answer (no /proc), a native id out of
 *    range, and on Windows a
 *    record with no Win32 id (pre-#1375 / 4.0.2: its pid may be either
 *    kind, so such records are kept for good, never aged out).
 * Every outcome is about THIS host, boot and pid namespace: a record carries
 * no host or boot identity, so the records Hull keeps under $HOME (dev
 * sessions, tools staging) require one host - and one pid namespace - per
 * $HOME. With a $HOME shared across hosts or containers with their own pid
 * namespace, a foreign live record can read as dead here; and Linux start
 * times count from boot, so after a reboot a reused pid with the same start
 * tick could read alive. Shared runtime state across such environments is
 * not supported.
 */
typedef struct HlProcId {
    long pid;
    long native_pid;
    unsigned long long start;
} HlProcId;

typedef enum {
    HL_PROC_UNKNOWN = -1,   /* cannot tell: never authorises cleanup or takeover */
    HL_PROC_DEAD    = 0,    /* confirmed gone (or its id now names another process) */
    HL_PROC_ALIVE   = 1     /* confirmed this very process, still running */
} HlProcState;

/** "<pid>-<native_pid>-<start>": digits and '-' only (a file-name component
 *  on every host). Fits HL_PROC_ID_TOKEN_MAX with its NUL. */
#define HL_PROC_ID_TOKEN_MAX 64

/** This process's identity. -1 (and @p out zeroed) only on bad args; a
 *  host with no start-time source gives start 0. */
int hl_proc_id_self(HlProcId *out);

/** Confirmed alive, confirmed dead, or unknown. Never signals the process
 *  (under Cosmopolitan on Windows kill(pid, 0) can terminate it). */
HlProcState hl_proc_id_check(const HlProcId *id);

/** Write the token form of @p id. 0, or -1 when it does not fit. */
int hl_proc_id_format(const HlProcId *id, char *buf, size_t n);

/** Parse a token of exactly @p len bytes. Also takes a bare "<pid>" (the
 *  format before this; native_pid and start 0 - insufficient). 0 / -1. */
int hl_proc_id_parse(const char *s, size_t len, HlProcId *out);

/** What the kernel said about a record's native id - the platform-neutral
 *  half of hl_proc_id_check, exposed for tests. */
typedef struct HlProcProbe {
    int exists;                 /* 1 yes, 0 no such process, -1 cannot tell */
    unsigned long long start;   /* its creation time, 0 = not read */
    int active;                 /* 1 running, 0 exited / zombie, -1 cannot tell */
} HlProcProbe;

/** The decision table: a record without a start time is DEAD only when the
 *  id names no process, else UNKNOWN; an id that names a process created at
 *  another time is DEAD (reused); otherwise the probe's answer. */
HlProcState hl_proc_id_decide(const HlProcId *rec, const HlProcProbe *probe);

/**
 * @brief Find @p name as an executable on PATH, honouring host conventions.
 *
 * Splits PATH on the separator the LIST ITSELF uses, not the one the host
 * nominally prefers: on Windows both a Win32 `C:\a;C:\b` and a POSIX-shaped
 * `/C/a:/C/b` occur, and the second is what a Cosmopolitan APE - the only Hull
 * build that runs there - is actually handed. Each hit is composed with the
 * separator its own PATH component uses, so a POSIX-shaped entry stays
 * POSIX-shaped. On Windows the ".exe" / ".com" forms are tried too; a batch
 * file (".bat" / ".cmd") is never a hit, since cmd.exe re-parses its
 * arguments (audit 18). Writes the resolved absolute-ish path to @p out.
 *
 * @returns 1 when found, 0 otherwise.
 */
int hl_host_find_in_path(const char *name, char *out, size_t out_sz);

/**
 * @brief 1 when @p path names a Windows batch file (".bat" / ".cmd", any
 *        case, trailing dots and spaces ignored) and this host is Windows.
 *
 * Running one goes through cmd.exe, which parses the command line a second
 * time (% expansion, quote handling), so no spawn takes one (audit 18).
 * Always 0 off Windows.
 */
int hl_host_is_batch_file(const char *path);

/**
 * @brief Reduce a toolchain invocation to the tool's NAME.
 *
 * Basename on EITHER separator, then a trailing ".com" / ".exe" removed, so
 * `C:\tools\gcc.exe`, `/usr/bin/gcc` and a bare `gcc` all yield "gcc".
 * Consumers compare against that name (build.lua matches `cosmocc` / `tcc`) or
 * record it (the `cc` field in package.sig), and neither wants the spelling it
 * arrived in - least of all an absolute path off a developer's machine.
 *
 * @returns 0 on success, -1 on a NULL/oversized argument (@p out is emptied).
 */
int hl_host_tool_name(const char *invocation, char *out, size_t out_sz);

/**
 * @brief hl_host_find_in_path over an EXPLICIT search list.
 *
 * Same splitting and extension rules, but @p path_list is supplied by the
 * caller instead of read from the environment. Exists so the splitter can be
 * unit-tested without mutating the process environment (and so a caller with
 * its own search list does not have to fake one through setenv).
 *
 * @returns 1 when found, 0 otherwise.
 */
int hl_host_find_in_path_ex(const char *path_list, const char *name,
                            char *out, size_t out_sz);

/**
 * @brief @p path_list with only its ABSOLUTE components, for a child's PATH.
 *
 * Splits and judges each component exactly as @ref hl_host_find_in_path_ex
 * does (the list's own separator; a quoted Windows component unquoted for
 * the test) and keeps the components it would search, joined by that
 * separator: an empty component, "." and every other relative one name the
 * working directory - usually the app directory - and a spawned driver
 * searches PATH itself (gcc runs `as` / collect2 through it, an empty entry
 * meaning ./; clang honours "."), so they are dropped (audit 24).
 *
 * @returns a malloc'd string (possibly empty), or NULL when @p path_list is
 *          NULL or on allocation failure.
 */
char *hl_host_path_absolute_only(const char *path_list);

/**
 * @brief The user's home directory: $HOME, else $USERPROFILE (a Windows
 *        shell that is not MSYS2 exports only the latter). NULL when neither
 *        is set.
 */
const char *hl_host_home(void);

/**
 * @brief 1 when the RESOLVED path @p resolved is a root: "/" on every host,
 *        and on Windows also a bare drive root in any spelling Hull meets -
 *        "/C" (cosmo's), "/C/", "C:", "C:/", C:\ (backslash), the
 *        extended-length \\?\C:\ and "//?/C:/", either letter case.
 *        NULL or empty is 0.
 *
 * Purely textual: nothing is resolved, so pass the answer of realpath (or
 * host_realpath). A trailing separator is accepted after the drive form
 * only. Used by the conservative refusal predicates (hl_host_path_too_broad,
 * hl_host_path_covers_home / _under_home, the DuckDB glob checks), where a
 * root counts as reaching every path on every drive. That is a
 * security-policy rule, not filesystem ancestry: on Windows "/C" contains
 * nothing on V:, and ordinary containment (same drive, component boundary)
 * still says so. Never use a root answer to ALLOW access (#1375).
 */
int hl_host_path_is_root(const char *resolved);

/**
 * @brief 1 when @p path names a directory a sandbox must never grant whole:
 *        the filesystem root, a bare drive root on Windows ("/C", "C:/"),
 *        or the user's home directory or any directory above it.
 *
 * Both sides are realpath'd; on Windows the compare ignores case (cosmo's
 * realpath keeps the caller's spelling, so "/c/users/mark" and
 * "/C/Users/Mark" are the same home). A path that does not resolve is
 * reported broad (1): the caller cannot tell what it would grant.
 */
int hl_host_path_too_broad(const char *path);

/**
 * @brief 1 when @p path is $HOME/<sub> or a directory above it (both
 *        realpath'd; a path that does not exist yet resolves through its
 *        nearest existing ancestor). With @p sub NULL, the home directory
 *        itself. $HOME/<sub> is tested both as spelled under the resolved
 *        home and, when it exists, resolved itself (a symlinked ~/.hull).
 *        Case-insensitive on Windows.
 *
 * A refusal predicate: any root (hl_host_path_is_root) covers every path,
 * on every drive - a drive root on C: covers a home on V:. Any other
 * directory covers only its own subtree on its own drive (#1375).
 */
int hl_host_path_covers_home(const char *path, const char *sub);

/**
 * @brief 1 when @p path is $HOME/<sub> or a directory below it (resolved as
 *        for hl_host_path_covers_home: @p path and <sub> need not exist, and
 *        a symlinked $HOME/<sub> is matched through its target too).
 *        Case-insensitive on Windows.
 */
int hl_host_path_under_home(const char *path, const char *sub);

/* The number of threads in this process, from /proc/self/task: -1 where it
 * cannot be read (not Linux, /proc not mounted). Used to check that only the
 * main thread exists when the phase-2 sandbox applies (audit 43). */
int hl_host_thread_count(void);

/* Wait (up to @p max_ms) until hl_host_thread_count() is at most @p want: a
 * joined thread stays listed for a moment after pthread_join returns. The
 * last count read (-1 unreadable). */
int hl_host_wait_thread_count(int want, int max_ms);

#endif /* HL_SHARED_HOST_H */
