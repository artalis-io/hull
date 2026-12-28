/*
 * cap/tool.c - Pure-C tool capability (controlled process + filesystem access)
 *
 * All process execution uses fork/execv with an allowlisted set of
 * compiler binaries. All filesystem operations validate paths against
 * an unveil table. No shell invocation (system/popen) anywhere.
 *
 * The Lua bindings that expose this capability as the `tool` global live
 * in src/hull/runtime/lua/mod_tool.c (moved out as part of architectural
 * roadmap item F - restores the cap-layer "no runtime knowledge" invariant).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/cap/tool.h"
#include "hull/shared/host.h"
#include "hull/cap/audit.h"
#include "hull/build_assets.h"
#include "hull/compiler.h"
#include "hull/utils/alloc.h"

#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <limits.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

/* ── Unveil path table ─────────────────────────────────────────────── */

void hl_tool_unveil_init(HlToolUnveilCtx *ctx)
{
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
}

static int tool_canonical_path(const char *path, char out[PATH_MAX]);

int hl_tool_unveil_add(HlToolUnveilCtx *ctx, const char *path, const char *perms)
{
    if (!ctx || !path || !perms) return -1;
    if (ctx->sealed) return -1;
    if (ctx->count >= HL_TOOL_MAX_UNVEILED) return -1;

    /* A grant is stored in exactly the form hl_tool_unveil_check compares
     * against: the canonical path from the same function (realpath when it
     * exists, else its nearest existing ancestor's realpath plus a tail with
     * no "." / ".." / symlink). A grant that cannot be canonicalised is not
     * stored, so it permits nothing.
     *
     * This used to store realpath() when the grant existed and the RAW
     * spelling when it did not, plus the raw spelling beside a resolved one.
     * A missing grant's raw spelling then never matched a checked path below
     * it whenever the existing ancestor resolved to another spelling: the
     * check canonicalises through that ancestor (/tmp -> /private/tmp on
     * macOS; under cosmocc 5.x on Windows "/" -> "/C", so a missing "/tmp"
     * grant - C:\tmp - denied "/tmp/foo", which is "/C/tmp/foo"). And a raw
     * spelling naming a symlink would match its own path again once the link
     * was replaced by a directory, a location the grant never resolved to. */
    char canon[PATH_MAX];
    if (tool_canonical_path(path, canon) != 0) return -1;

    char *dup = strdup(canon);
    if (!dup) return -1;
    char *perms_dup = strdup(perms);
    if (!perms_dup) { free(dup); return -1; }

    ctx->entries[ctx->count].path = dup;
    ctx->entries[ctx->count].perms = perms_dup;
    ctx->count++;
    return 0;
}

void hl_tool_unveil_free(HlToolUnveilCtx *ctx)
{
    if (!ctx) return;
    for (int i = 0; i < ctx->count; i++) {
        hl_free_const(ctx->entries[i].path);
        hl_free_const(ctx->entries[i].perms);
    }
    memset(ctx, 0, sizeof(*ctx));
}

void hl_tool_unveil_seal(HlToolUnveilCtx *ctx)
{
    if (ctx) ctx->sealed = 1;
}

/* Is @p comp - one '/'-delimited component of the part of a path that does
 * not exist yet - unsafe to append to a resolved ancestor? Windows splits on
 * '\\' too and resolves the result when it opens it, so
 * "<grant>/nx\..\..\secret" (nx missing, so realpath fails) passed the
 * prefix check and opened a file outside every grant (audit 8). So a piece
 * between backslashes may not be "." or "..", on EVERY host: on a POSIX one
 * '\\' is an ordinary byte and such a name harmless, but refusing it costs
 * nothing (no tool writes one) and keeps the check host-independent.
 * Windows also drops trailing dots and spaces ("..." and ".. " are "..") and
 * reads ':' as a drive or a stream, so a piece there may not end in either
 * or contain ':'. */
static int tool_tail_comp_unsafe(const char *comp, int win)
{
    if (comp[0] == '\0') return 1;
    for (const char *p = comp;;) {
        const char *bs = strchr(p, '\\');
        size_t len = bs ? (size_t)(bs - p) : strlen(p);
        if ((len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.'))
            return 1;
        if (win && len > 0 &&
            (p[len - 1] == '.' || p[len - 1] == ' ' || memchr(p, ':', len)))
            return 1;
        if (!bs) return 0;
        p = bs + 1;
    }
}

/* Canonical form of @p path into @p out: realpath when it exists; else the
 * realpath of its nearest existing ancestor plus the remaining components,
 * none of which may be "." or ".." in any spelling (tool_tail_comp_unsafe)
 * or a symbolic link (audit 32).
 * -1 when that cannot be done. The check used to fall back to the RAW path
 * when realpath failed (a leaf not yet created): "/tmp/../home/u/x" then
 * passed the "/tmp" prefix. */
static int tool_canonical_path(const char *path, char out[PATH_MAX])
{
    if (realpath(path, out) != NULL) return 0;
    int win = hl_host_is_windows();
    char work[PATH_MAX];
    if (hl_host_normalize_path(path, work, sizeof work) < 0 || !work[0])
        return -1;
    /* A new Windows output has no realpath yet. Split the same separators
     * Windows opens, including relative backslash paths, before walking to
     * its existing ancestor. Keep the missing-tail traversal checks below. */
    if (win)
        for (char *p = work; *p; p++) if (*p == '\\') *p = '/';
    size_t work_len = strlen(work);
    while (work_len > 1 && work[work_len - 1] == '/')
        work[--work_len] = '\0';
    /* Split off trailing components until the rest resolves. */
    char tail[PATH_MAX];
    tail[0] = '\0';
    for (;;) {
        char *slash = strrchr(work, '/');
        const char *comp = slash ? slash + 1 : work;
        if (tool_tail_comp_unsafe(comp, win))
            return -1;
        /* A tail component realpath could not resolve may still EXIST: a
         * dangling symlink (or one whose target's parent is missing). The
         * write through it lands at the target, wherever that is, while the
         * nominal spelling passed the prefix check - a cloned app's
         * `app -> ~/.local/bin/git` had `hull build` link the app there
         * (audit 32). So no component of the tail may be a symlink. */
        {
            struct stat lst;
            if (lstat(work, &lst) == 0 && S_ISLNK(lst.st_mode))
                return -1;
        }
        char nt[PATH_MAX];
        int m = tail[0] ? snprintf(nt, sizeof nt, "%s/%s", comp, tail)
                        : snprintf(nt, sizeof nt, "%s", comp);
        if (m < 0 || (size_t)m >= sizeof nt) return -1;
        memcpy(tail, nt, (size_t)m + 1);
        const char *base;
        if (!slash)            base = ".";
        else if (slash == work) base = "/";
        else { *slash = '\0'; base = work; }
        char res[PATH_MAX];
        if (realpath(base, res) != NULL) {
            int k = strcmp(res, "/") == 0
                ? snprintf(out, PATH_MAX, "/%s", tail)
                : snprintf(out, PATH_MAX, "%s/%s", res, tail);
            return (k < 0 || k >= PATH_MAX) ? -1 : 0;
        }
        if (!slash || slash == work) return -1;
    }
}

int hl_tool_unveil_check(const HlToolUnveilCtx *ctx, const char *path, char needed)
{
    if (!ctx || !path) return -1;

    /* Resolve the path being checked */
    char resolved[PATH_MAX];
    if (tool_canonical_path(path, resolved) != 0)
        return -1;
    const char *check_path = resolved;
    int win = hl_host_is_windows();

    for (int i = 0; i < ctx->count; i++) {
        const char *unveiled = ctx->entries[i].path;
        size_t ulen = strlen(unveiled);

        /* Check if path is under unveiled prefix. Without regard to case on
         * Windows: its filesystem ignores case, and cosmo's realpath keeps
         * the caller's spelling ("/c/users/x" vs "/C/Users/x"). */
        if ((win ? strncasecmp(check_path, unveiled, ulen)
                 : strncmp(check_path, unveiled, ulen)) != 0)
            continue;

        /* Must be exact match or have a / separator */
        if (check_path[ulen] != '\0' && check_path[ulen] != '/')
            continue;

        /* Check permission */
        if (strchr(ctx->entries[i].perms, needed) != NULL)
            return 0;
    }

    return -1;
}

/* ── Compiler allowlist ────────────────────────────────────────────── */

static const char *const allowed_prefixes[] = {
    "cc", "gcc", "clang", "cosmocc", "cosmoar", "ar", "wamrc", "hull",
    "ld",
    /* lld personalities spawned DIRECTLY (not via a cc driver) by
     * `hull build --linker=lld-static` (Tier B): `ld.lld` on ELF, `ld64.lld`
     * on Mach-O. The bare "ld" prefix above does not admit them - the match
     * requires the next char to be '\0' or a "-<digit>" version suffix, and
     * "ld.lld" has a '.'. docs/toolchain_free_build.md. */
    "ld.lld", "ld64.lld",
    /* zig: `hull build --linker=zig` drives `zig cc` as a toolchain-free +
     * cross-compiling link driver (docs/toolchain_free_build.md). */
    "zig",
    /* nm: read-only symbol lister. `hull build` probes the resolved platform lib
     * for hl_db_backend_sqlite to decide whether to auto-compose the SQLite
     * feature onto a SQLite-less base (docs/sqlite_feature.md). */
    "nm",
    /* The TypeScript compilers `hull check --types` runs (tsgo, or tsc), from
     * the app's node_modules/.bin or PATH; only ever with --noEmit -p DIR. */
    "tsc", "tsgo",
    NULL
};

int hl_tool_check_allowlist(const char *binary)
{
    if (!binary) return -1;

    /* Reduce the invocation to a tool NAME before matching: basename on either
     * separator, minus a trailing ".com" / ".exe". Both halves are load-bearing
     * on Windows, where a resolved path is "C:\tools\gcc.exe" - splitting on
     * '/' alone leaves the whole string as the "basename", and the match below
     * accepts only an exact name or a `-<digit>` version suffix, so every tool
     * `hull build` spawns there was denied (hull#471).
     *
     * The rule is narrow by construction: only those two suffixes, only
     * trailing, and only the SUFFIX is removed - what remains still has to be
     * on the list, so no name is admitted that was not already allowed. It is
     * case-SENSITIVE, matching the comparison it feeds: "CC.EXE" stays denied
     * exactly as bare "CC" is, a limitation carried over rather than
     * introduced.
     *
     * A name too long for the buffer falls back to the raw basename, which
     * then fails the match - never a truncation, which could match something
     * else. */
    char named[64];
    const char *base;
    if (hl_host_tool_name(binary, named, sizeof(named)) == 0) {
        base = named;
    } else {
        base = binary;
        for (const char *c = binary; *c; c++)
            if (*c == '/' || *c == '\\') base = c + 1;
    }

    for (const char *const *p = allowed_prefixes; *p; p++) {
        size_t plen = strlen(*p);
        if (strncmp(base, *p, plen) == 0) {
            /* Exact match or versioned variant (e.g. clang-18, gcc-12) */
            char next = base[plen];
            if (next == '\0')
                return 0;
            if (next == '-' && base[plen + 1] >= '0' && base[plen + 1] <= '9')
                return 0;
        }
    }

    return -1;
}

/* ── Dangerous flag validation ─────────────────────────────────────── */

/* Only these linker options may follow -Wl,. An entry ending in '=' takes a
 * value and matches as a prefix; any other entry matches exactly. */
static const char *const safe_linker_flags[] = {
    "--no-entry", "--export=", "--export-all", "--allow-undefined",
    "--initial-memory=", "--max-memory=", "--stack-first",
    "--import-memory", "--export-memory", "--shared-memory",
    /* Composable-feature whole-archive linking (`hull build
     * --with=<feature>` for a whole_archive feature like tui). These
     * only control WHICH members of an archive are pulled -- no
     * plugin load, no codegen, no code execution (contrast the
     * blocked -load / -Xlinker / @response). build.lua emits them
     * solely for the trusted FEATURE_SPECS feature archive, whose
     * path it controls; the build sandbox's unveil bounds the path. */
    "-force_load",        /* macOS ld64: -Wl,-force_load,<archive> */
    "--whole-archive", "--no-whole-archive",  /* GNU ld / lld bracket */
    /* GNU ld archive-interdependency group, emitted by build.lua when
     * composing a DB wire feature (postgres/mysql) whose archive
     * references base symbols (tls_client) in the platform lib. Only
     * affects archive resolution order -- no code execution. */
    "--start-group", "--end-group",
    /* Dead-code section stripping, emitted by the zig linker backend
     * (linker_zig.c) per target format: --gc-sections on ELF,
     * -dead_strip on Mach-O. Pure size optimization (drops unreferenced
     * sections) -- no plugin, no codegen, no code execution. */
    "--gc-sections", "-dead_strip",
    NULL
};

/* The keywords "-z" may take after -Wl, (the hardening the linker backends
 * ask for on ELF, H5): each only tightens the image. A "-z" that could loosen
 * it (execstack, norelro, lazy) or do anything else is refused. */
static const char *const safe_z_keywords[] = { "relro", "now", "noexecstack", NULL };

static int safe_z_keyword(const char *f, size_t n)
{
    for (const char *const *k = safe_z_keywords; *k; k++)
        if (n == strlen(*k) && strncmp(f, *k, n) == 0) return 1;
    return 0;
}

static int safe_linker_flag(const char *f, size_t n)
{
    for (const char *const *sf = safe_linker_flags; *sf; sf++) {
        size_t sflen = strlen(*sf);
        if ((*sf)[sflen - 1] == '=') {
            if (n >= sflen && strncmp(f, *sf, sflen) == 0) return 1;
        } else if (n == sflen && strncmp(f, *sf, sflen) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Every comma-separated piece of a -Wl, argument is its own linker argument,
 * so every piece is checked. Only the first used to be, by prefix:
 * -Wl,--export=x,--plugin=/tmp/evil.so passed on its "--export=". The pieces
 * that are not flags are the archive after -force_load and the keyword after
 * -z (one of safe_z_keywords). */
static int check_wl(const char *wl)
{
    int want_path = 0, want_z = 0;
    for (const char *p = wl;;) {
        const char *comma = strchr(p, ',');
        size_t n = comma ? (size_t)(comma - p) : strlen(p);
        if (want_path) {
            if (n == 0 || p[0] == '-') return -1;
            want_path = 0;
        } else if (want_z) {
            if (!safe_z_keyword(p, n)) return -1;
            want_z = 0;
        } else if (n == 2 && strncmp(p, "-z", 2) == 0) {
            want_z = 1;
        } else {
            if (!safe_linker_flag(p, n)) return -1;
            if (n == 11 && strncmp(p, "-force_load", 11) == 0) want_path = 1;
        }
        if (!comma) break;
        p = comma + 1;
    }
    return want_path || want_z ? -1 : 0;
}

/* A linker's own plugin options - for ld / ld.lld / ld64.lld spawned
 * directly, where they are not behind -Wl, (and an LTO pass plugin through
 * the driver). Each loads and runs a shared object. */
static int is_linker_plugin_flag(const char *a)
{
    static const char *const exact[] = {
        "-plugin", "--plugin", "--load-pass-plugin", "-load-pass-plugin", NULL
    };
    static const char *const prefix[] = {
        "-plugin=", "--plugin=", "--load-pass-plugin=", "-load-pass-plugin=",
        "-fplugin-arg-", NULL
    };
    for (const char *const *p = exact; *p; p++)
        if (strcmp(a, *p) == 0) return 1;
    for (const char *const *p = prefix; *p; p++)
        if (strncmp(a, *p, strlen(*p)) == 0) return 1;
    return 0;
}

/* zig is admitted as a C driver and linker; most of its other subcommands
 * run code (`zig run`, `zig build` runs build.zig, `zig test`), so only
 * these may follow it. */
static int zig_subcommand_ok(const char *sub)
{
    static const char *const ok[] = {
        "cc", "c++", "ar", "ranlib", "version", "env", "targets", NULL
    };
    if (!sub) return 0;
    for (const char *const *p = ok; *p; p++)
        if (strcmp(sub, *p) == 0) return 1;
    return 0;
}

/* @p dir, canonical, is a $PATH entry or under $HOME/.hull/tools - where
 * Hull's lld lookup finds ld.lld - and holds an ld.lld / ld64.lld. */
static int tool_bdir_trusted(const char *dir)
{
    char real[PATH_MAX];
    if (!dir || !*dir || !realpath(dir, real)) return 0;

    int trusted = 0;
    const char *home = hl_host_home();
    if (home && *home) {
        char tools[PATH_MAX], rtools[PATH_MAX];
        int n = snprintf(tools, sizeof tools, "%s/.hull/tools", home);
        if (n > 0 && (size_t)n < sizeof tools && realpath(tools, rtools)) {
            size_t tl = strlen(rtools);
            if (strncmp(real, rtools, tl) == 0 &&
                (real[tl] == '/' || real[tl] == '\0'))
                trusted = 1;
        }
    }
    const char *path = getenv("PATH");
    while (!trusted && path && *path) {
        const char *end = strchr(path, ':');
        size_t len = end ? (size_t)(end - path) : strlen(path);
        /* Only an absolute entry: "." or a relative one names a directory
         * relative to the cwd (the app directory), which made `-B.` trusted
         * whenever that directory held an ld.lld. */
        if (len > 0 && len < PATH_MAX && path[0] == '/') {
            char comp[PATH_MAX], rcomp[PATH_MAX];
            memcpy(comp, path, len);
            comp[len] = '\0';
            if (realpath(comp, rcomp) && strcmp(rcomp, real) == 0)
                trusted = 1;
        }
        path = end ? end + 1 : NULL;
    }
    if (!trusted) return 0;

    static const char *const lld[] = { "ld.lld", "ld64.lld", NULL };
    for (const char *const *l = lld; *l; l++) {
        char f[PATH_MAX];
        struct stat st;
        int n = snprintf(f, sizeof f, "%s/%s", real, *l);
        if (n > 0 && (size_t)n < sizeof f && stat(f, &st) == 0 &&
            S_ISREG(st.st_mode))
            return 1;
    }
    return 0;
}

/* @p a is long option @p full, or a GNU-style abbreviation of it at least
 * @p min_len characters long, optionally followed by "=value". gcc accepts any
 * unambiguous prefix of a long option ("--pref=/x" is "--prefix=/x"), so an
 * exact-match filter is not enough. */
static int long_opt_abbrev(const char *a, const char *full, size_t min_len)
{
    size_t n = strcspn(a, "=");
    return n >= min_len && n <= strlen(full) && strncmp(a, full, n) == 0;
}

int hl_tool_validate_args(const char *const argv[])
{
    if (!argv) return -1;
    if (argv[0]) {
        char named[64];
        /* A versioned zig ("zig-0.13") is admitted by the allowlist too, and
         * escaped the subcommand rule: `zig-0.13 build` ran build.zig. */
        if (hl_host_tool_name(argv[0], named, sizeof named) == 0 &&
            (strcmp(named, "zig") == 0 || strncmp(named, "zig-", 4) == 0) &&
            !zig_subcommand_ok(argv[1]))
            return -1;
    }
    for (int i = 1; argv[i]; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-load") == 0)          return -1; /* Clang plugin */
        if (strcmp(a, "-fplugin") == 0)       return -1; /* GCC plugin */
        if (strncmp(a, "-fplugin=", 9) == 0)  return -1; /* GCC plugin= */
        if (strncmp(a, "-fpass-plugin=", 14) == 0) return -1; /* Clang pass plugin */
        if (strcmp(a, "-Xlinker") == 0)       return -1; /* linker pass */
        if (long_opt_abbrev(a, "--for-linker", 6)) return -1; /* -Xlinker, spelled out */
        if (is_linker_plugin_flag(a))          return -1;
        if (strcmp(a, "-wrapper") == 0)       return -1; /* runs a program around each tool */
        /* GCC spec file: arbitrary commands. Joined or as a separate
         * argument ("-specs FILE"), and --specs in any abbreviation gcc
         * accepts ("--spec=", "--sp FILE"; audit 15). */
        if (strcmp(a, "-specs") == 0 ||
            strncmp(a, "-specs=", 7) == 0 ||
            long_opt_abbrev(a, "--specs", 4)) return -1;
        if (strncmp(a, "--ld-path=", 10) == 0) return -1; /* linker named by path */
        /* -B<dir>: gcc / clang look up cc1, as and ld there - another way to
         * run a chosen program as part of the compile. Only the lld
         * backend's own form passes: a directory already trusted to run
         * programs from, holding the lld it resolved. */
        if (strncmp(a, "-B", 2) == 0 && !tool_bdir_trusted(a + 2)) return -1;
        /* -B's other spellings: gcc and clang alias --prefix / --prefix= to
         * it (gcc also takes an abbreviation, "--pref="), and clang's
         * -ccc-install-dir names where it finds its own tools. Neither form
         * is one Hull's backends use, so they are refused outright. */
        if (long_opt_abbrev(a, "--prefix", 6)) return -1;
        if (strncmp(a, "-ccc-install-dir", 16) == 0) return -1;
        if (strncmp(a, "--gcc-toolchain", 15) == 0 ||
            strncmp(a, "-gcc-toolchain", 14) == 0) return -1;
        /* -fuse-ld=lld picks a linker by name (Hull's lld backend uses it);
         * -fuse-ld=/tmp/x runs that file as the linker. */
        if (strncmp(a, "-fuse-ld=", 9) == 0 &&
            (strchr(a + 9, '/') || strchr(a + 9, '\\'))) return -1;
        if (strncmp(a, "-Wl,", 4) == 0 && check_wl(a + 4) != 0) return -1;
        /* -Wp,<opts>: each comma piece goes to the preprocessor (cc1)
         * unchecked, so "-Wp,-load,evil.so" and "-Wp,-fplugin=evil.so"
         * loaded a plugin past every check above (audit 9). No backend
         * passes preprocessor options this way. */
        if (strncmp(a, "-Wp,", 4) == 0)        return -1;
        /* -Xclang=<arg>: clang's joined spelling hands <arg> to cc1 as one
         * piece, so "-Xclang=-load" got past the "-load" check above (audit
         * 10). The separate form passes each argument through that check. */
        if (strncmp(a, "-Xclang=", 8) == 0)    return -1;
        if (a[0] == '@')                       return -1; /* response file */
        /* clang configuration files (--config <f>, --config=<f>, and
         * clang 16's --config-system-dir= / --config-user-dir=): the file's
         * contents are more driver options - -B, -fplugin, -Xclang -load,
         * --ld-path - read past every check above (round-6 L4). */
        if (strncmp(a, "--config", 8) == 0)    return -1;
    }
    return 0;
}

/* ── Process spawning ──────────────────────────────────────────────── */

#ifdef __COSMOPOLITAN__
/* cosmo/Windows: transparently reroute a cosmocc spawn through the bundled
 * busybox (cosmocc's #!/bin/sh driver can't be execvp'd on Windows). Defined
 * after the shell-argv builder + spawn cores below; forward-declared here so the
 * spawn entry points can call them. Return 1 = handled (result out), 0 = not a
 * cosmocc call → proceed normally. */
static int cosmocc_reroute_exec(const char *const argv[],
                                const char *const envadd[], int *rc);
static int cosmocc_reroute_read(const char *const argv[],
                                char **out, size_t *out_len);
static int cosmo_spawn_start(pid_t *pid, const char *const argv[],
                             const char *const envadd[], int out_fd,
                             int close_fd);
static int cosmo_spawn_wait(const char *const argv[], const char *const envadd[]);
#endif

/* The file a spawn executes for @p name, in @p out. A name with a separator
 * is a path and is used as given (tool_spawn_argv checks those against the
 * sandbox). A bare name is resolved through hl_host_find_in_path, which
 * searches only the ABSOLUTE PATH entries: exec's own search (execvp /
 * posix_spawnp, and a shell running "$0") takes an empty entry or "." as the
 * working directory - usually the app directory - so a repo shipping `nm` or
 * `clang` ran it during `hull build` for anyone whose PATH held one (audit
 * 17). A miss is -1: nothing is run. A Windows batch file is refused, named
 * or found: cmd.exe would re-parse its arguments (audit 18). */
static int tool_exec_path(const char *name, char *out, size_t outsz)
{
    if (!name || !*name || hl_host_is_batch_file(name)) return -1;
    if (strchr(name, '/') || strchr(name, '\\')) {
        int n = snprintf(out, outsz, "%s", name);
        return (n > 0 && (size_t)n < outsz) ? 0 : -1;
    }
    return hl_host_find_in_path(name, out, outsz) == 1 ? 0 : -1;
}

/* Audit a spawn whose program was not found on PATH. */
static void tool_audit_not_found(const char *what, const char *const argv[])
{
    ShJsonWriter w = hl_audit_begin(what);
    sh_json_write_key(&w, "argv");
    sh_json_write_array_start(&w);
    for (int i = 0; argv[i]; i++)
        sh_json_write_string(&w, argv[i]);
    sh_json_write_array_end(&w);
    sh_json_write_kv_string(&w, "result", "not_found");
    hl_audit_end(&w);
}

/* Same variable? Keys compare up to '='; without case on Windows, where
 * the environment is case-insensitive ("Path" is PATH). */
static int tool_env_key_eq(const char *a, const char *b)
{
    int win = hl_host_is_windows();
    for (;; a++, b++) {
        int ea = (*a == '=' || *a == '\0'), eb = (*b == '=' || *b == '\0');
        if (ea || eb) return ea && eb;
        char ca = *a, cb = *b;
        if (win) {
            if (ca >= 'a' && ca <= 'z') ca = (char)(ca - 'a' + 'A');
            if (cb >= 'a' && cb <= 'z') cb = (char)(cb - 'a' + 'A');
        }
        if (ca != cb) return 0;
    }
}

/* The environment a spawned tool runs with (audit 24): @p envadd (already
 * vetted by tool_env_ok), then PATH reduced to its absolute components
 * (hl_host_path_absolute_only), then the rest of environ minus PATH and the
 * keys envadd sets. tool_exec_path finds the program only through absolute
 * entries, but the child inherited the raw PATH and searches it itself: gcc
 * runs `as` and collect2 through it (an empty entry meaning ./), clang
 * honours ".", so a repo shipping `as` or `ld` ran during `hull build`.
 * Built BEFORE fork (no allocation in the child of a threaded process).
 * Returns a calloc'd array the caller frees with tool_child_env_free, or
 * NULL on allocation failure. */
extern char **environ;
static char **tool_child_env(const char *const envadd[], char **path_kv)
{
    *path_kv = NULL;
    size_t nenv = 0, nadd = 0;
    for (char **e = environ; e && *e; e++) nenv++;
    while (envadd && envadd[nadd]) nadd++;
    char **envp = (char **)calloc(nenv + nadd + 2, sizeof(char *));
    if (!envp) return NULL;
    size_t i = 0;
    for (size_t j = 0; j < nadd; j++) envp[i++] = (char *)(uintptr_t)envadd[j];
    int path_done = 0;
    for (char **e = environ; e && *e; e++) {
        if (tool_env_key_eq(*e, "PATH")) {
            if (path_done) continue;          /* getenv reads the first one */
            path_done = 1;
            const char *eq = strchr(*e, '=');
            char *abs_path = hl_host_path_absolute_only(eq ? eq + 1 : "");
            if (!abs_path) { free(envp); return NULL; }
            size_t klen = eq ? (size_t)(eq - *e) : strlen(*e);
            size_t vlen = strlen(abs_path);
            char *kv = malloc(klen + 1 + vlen + 1);
            if (!kv) { free(abs_path); free(envp); return NULL; }
            memcpy(kv, *e, klen);
            kv[klen] = '=';
            memcpy(kv + klen + 1, abs_path, vlen + 1);
            free(abs_path);
            *path_kv = kv;
            envp[i++] = kv;
            continue;
        }
        int overridden = 0;
        for (size_t j = 0; j < nadd && !overridden; j++)
            if (tool_env_key_eq(*e, envadd[j])) overridden = 1;
        if (!overridden) envp[i++] = *e;
    }
    envp[i] = NULL;
    return envp;
}

static void tool_child_env_free(char **envp, char *path_kv)
{
    free(envp);
    free(path_kv);
}

int hl_tool_spawn(const char *const argv[])
{
    return hl_tool_spawn_env(argv, NULL);
}

/* fork + (env) + execv + wait + audit (posix_spawn on cosmo - see
 * cosmo_spawn_start). NO allowlist/arg validation: callers
 * validate BEFORE calling (hl_tool_spawn_env on argv[0]; the shell-driver path
 * on its shell + driver + args). */
static int spawn_and_wait(const char *const argv[], const char *const envadd[])
{
#ifdef __COSMOPOLITAN__
    return cosmo_spawn_wait(argv, envadd);
#else
    char exe[PATH_MAX];
    if (tool_exec_path(argv[0], exe, sizeof(exe)) != 0) {
        tool_audit_not_found("tool.spawn", argv);
        return -1;
    }
    char *path_kv;
    char **envp = tool_child_env(envadd, &path_kv);
    if (!envp) return -1;
    pid_t pid = fork();
    if (pid < 0) { tool_child_env_free(envp, path_kv); return -1; }

    if (pid == 0) {
        /* Child: exec with the environment built above (envadd + PATH
         * reduced to absolute entries + the rest). */
        execve(exe, (char *const *)(uintptr_t)argv, envp);  /* POSIX execve takes char*const[] but does not modify argv */
        _exit(127);
    }
    tool_child_env_free(envp, path_kv);

    /* Parent: wait */
    int status;
    if (waitpid(pid, &status, 0) < 0) return -1;

    int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

    {
        ShJsonWriter w = hl_audit_begin("tool.spawn");
        sh_json_write_key(&w, "argv");
        sh_json_write_array_start(&w);
        for (int i = 0; argv[i]; i++)
            sh_json_write_string(&w, argv[i]);
        sh_json_write_array_end(&w);
        sh_json_write_kv_int(&w, "exit_code", exit_code);
        hl_audit_end(&w);
    }
    return exit_code;
#endif
}

/* The variables a tool spawn may set. Any key was accepted - and putenv'd
 * in the child - so LD_PRELOAD / DYLD_INSERT_LIBRARIES, clang's
 * CCC_OVERRIDE_OPTIONS (+-fplugin=...), COMPILER_PATH or GCC_EXEC_PREFIX
 * ran chosen code past the flag filter. */
static int tool_env_ok(const char *kv)
{
    static const char *const ok[] = {
        "ZIG_GLOBAL_CACHE_DIR=", "ZIG_LOCAL_CACHE_DIR=",
        "TMPDIR=", "TMP=", "TEMP=", "SOURCE_DATE_EPOCH=", NULL
    };
    for (const char *const *p = ok; *p; p++)
        if (strncmp(kv, *p, strlen(*p)) == 0) return 1;
    return 0;
}

int hl_tool_spawn_env(const char *const argv[], const char *const envadd[])
{
    if (!argv || !argv[0]) return -1;
    int env_bad = 0;
    for (int i = 0; envadd && envadd[i]; i++)
        if (!tool_env_ok(envadd[i])) env_bad = 1;
    if (env_bad || hl_tool_check_allowlist(argv[0]) != 0 ||
        hl_tool_validate_args(argv) != 0) {
        ShJsonWriter w = hl_audit_begin("tool.spawn");
        sh_json_write_key(&w, "argv");
        sh_json_write_array_start(&w);
        for (int i = 0; argv[i]; i++)
            sh_json_write_string(&w, argv[i]);
        sh_json_write_array_end(&w);
        sh_json_write_kv_string(&w, "result", "denied");
        hl_audit_end(&w);
        return -1;
    }
#ifdef __COSMOPOLITAN__
    { int rc; if (cosmocc_reroute_exec(argv, envadd, &rc)) return rc; }
#endif
    return spawn_and_wait(argv, envadd);
}

#ifdef __COSMOPOLITAN__
/* Is @p base one of the accepted shell basenames? */
static int is_shell_basename(const char *base)
{
    return strcmp(base, "sh") == 0 || strcmp(base, "sh.exe") == 0 ||
           strcmp(base, "busybox") == 0 || strcmp(base, "busybox.exe") == 0;
}

/* Build the scoped shell-driver argv (malloc'd; caller frees). Validates the
 * shell basename (sh/busybox) and the driver (allowlist + dangerous-flag), so a
 * NULL return means "rejected". The -c program is a COMPILE-TIME LITERAL; the
 * driver is $0 and args are $@ (all positional), so no app byte is shell code.
 * When @p tmpdir is non-NULL (the cosmo/Windows path) the shell EXPORTS it as
 * TMPDIR/TMP/TEMP itself (a forward-slash path passed as a positional, then
 * shift'd off) - a cosmo hull's setenv does not survive the exec to native
 * busybox as forward-slash, so busybox must set it in its own env (§0.6).
 * Shared by the cosmocc reroutes of hl_tool_spawn_env and hl_tool_spawn_read,
 * which check the env additions first. (A public hl_tool_spawn_driver_shell,
 * which skipped that check and had no caller, was removed in audit 18.) */
static const char **build_shell_argv(const char *shell, const char *driver,
                                     const char *const args[],
                                     const char *tmpdir)
{
    if (!shell || !driver) return NULL;
    if (hl_tool_check_allowlist(driver) != 0) return NULL;
    const char *base = strrchr(shell, '/');
    base = base ? base + 1 : shell;
    { const char *bs = strrchr(base, '\\'); if (bs) base = bs + 1; }
    if (!is_shell_basename(base)) return NULL;
    int is_busybox = (strcmp(base, "busybox") == 0 ||
                      strcmp(base, "busybox.exe") == 0);

    size_t nargs = 0;
    if (args) while (args[nargs]) nargs++;

    /* Dangerous-flag-validate the driver's args as { driver, args... }
     * (hl_tool_validate_args skips index 0, so the driver goes in slot 0). */
    const char **checkv = (const char **)calloc(nargs + 2, sizeof(*checkv));
    if (!checkv) return NULL;
    checkv[0] = driver;
    for (size_t j = 0; j < nargs; j++) checkv[j + 1] = args[j];
    int bad = hl_tool_validate_args(checkv);
    free((void *)(uintptr_t)checkv);
    if (bad != 0) return NULL;

    /* argv: shell [sh] "-c" PROG [tmpdir] driver args... NULL. With a tmpdir the
     * PROG exports $1 (=tmpdir) then shift's it so $0=driver, $@=args; both PROGs
     * are compile-time literals. Max fixed slots: shell+sh+-c+PROG+tmpdir+driver
     * +NULL = 7. */
    /* The shell runs "$0" through ITS OWN PATH search, which takes "." and
     * empty entries as the cwd, so a bare driver goes in resolved. The path
     * is kept in the same allocation, after the pointer slots. */
    const char **argv = (const char **)calloc(1, (nargs + 7) * sizeof(*argv) + PATH_MAX);
    if (!argv) return NULL;
    char *drv = (char *)(argv + nargs + 7);
    if (tool_exec_path(driver, drv, PATH_MAX) != 0) {
        free((void *)(uintptr_t)argv);
        return NULL;
    }
    driver = drv;
    size_t i = 0;
    argv[i++] = shell;
    if (is_busybox) argv[i++] = "sh";
    argv[i++] = "-c";
    if (tmpdir) {
        /* Normalize $1 backslashes -> '/', mkdir -p it (busybox creates the dir
         * itself, sidestepping cosmo's mkdir + guaranteeing it exists before the
         * driver's mktemper writes there - the E2E's actual failure was a MISSING
         * ~/.hull/tmp), then export it as TMPDIR/TMP/TEMP. All positional; the
         * program stays a compile-time literal (no app byte is shell code). */
        /* Run the driver as a CHILD (no `exec`): exec-replacing busybox with
         * cosmocc's #!/bin/sh shebang script breaks the grandchild stdio so the
         * driver's out2=$(mktemper) capture comes back empty on Windows. Running
         * it as a child (as §0.6's working recipe did) keeps busybox as the
         * parent + the pipes intact. The sh exit code is the driver's (last
         * command), so the return still propagates. */
        /* `unset _COSMO_FDS_V2 _COSMO_FDS` first: a cosmocc 5.x parent (this
         * hull) hands its child its fd table in _COSMO_FDS_V2, busybox is not a
         * cosmo program and passes it on, and the driver's mktemper - a cosmo
         * APE - then trusts the stale table and writes to hull's stdout instead
         * of busybox's $(...) pipe: out2=$(mktemper) came back empty and every
         * fat compile failed ("can't create : nonexistent directory"). 4.0.2
         * parents were not affected. Measured on Windows 11, both mktemper
         * versions.
         * Upstream: jart/cosmopolitan#1559. Scope: a cosmo hull on a Windows
         * host running the cosmocc driver through busybox (the only route to
         * here, hl_tool_cosmo_shell); the two variables mean nothing to the
         * native busybox, so unsetting them has no other effect. Remove when a
         * cosmocc release (as the Makefile pins it) passes the issue's repro -
         * a spawner built with that cosmocc, busybox sh -c, and a cosmo APE in
         * $(...) captures the APE's output - and the Windows source build's
         * "builds + runs an app" job and the cosmocc Windows E2E's `hull build`
         * steps pass without the unset. */
        argv[i++] = "unset _COSMO_FDS_V2 _COSMO_FDS; "
                    "D=$(printf '%s' \"$1\" | tr '\\\\' /); mkdir -p \"$D\"; "
                    "export TMPDIR=\"$D\" TMP=\"$D\" TEMP=\"$D\"; shift; "
                    "\"$0\" \"$@\"";
        argv[i++] = driver;
        argv[i++] = tmpdir;
    } else {
        argv[i++] = "unset _COSMO_FDS_V2 _COSMO_FDS; \"$0\" \"$@\"";
        argv[i++] = driver;
    }
    for (size_t j = 0; j < nargs; j++) argv[i++] = args[j];
    argv[i] = NULL;
    return argv;
}
#endif /* __COSMOPOLITAN__ */

/* fork + pipe + read child stdout (posix_spawn on cosmo - see
 * cosmo_spawn_start). NO allowlist check (callers validate first, or route a
 * validated shell-driver argv here). Returns malloc'd output or NULL (child
 * failed / OOM). */
static char *spawn_read_argv(const char *const argv[], size_t *out_len)
{
#ifndef __COSMOPOLITAN__
    char exe[PATH_MAX];
    if (tool_exec_path(argv[0], exe, sizeof(exe)) != 0) {
        tool_audit_not_found("tool.spawn_read", argv);
        return NULL;
    }
#endif
    int pipefd[2];
    if (pipe(pipefd) < 0) return NULL;

#ifdef __COSMOPOLITAN__
    pid_t pid;
    if (cosmo_spawn_start(&pid, argv, NULL, pipefd[1], pipefd[0]) != 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return NULL;
    }
#else
    char *path_kv;
    char **envp = tool_child_env(NULL, &path_kv);
    if (!envp) {
        close(pipefd[0]);
        close(pipefd[1]);
        return NULL;
    }
    pid_t pid = fork();
    if (pid < 0) {
        tool_child_env_free(envp, path_kv);
        close(pipefd[0]);
        close(pipefd[1]);
        return NULL;
    }

    if (pid == 0) {
        /* Child: redirect stdout to pipe */
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        execve(exe, (char *const *)(uintptr_t)argv, envp);  /* POSIX execve takes char*const[] but does not modify argv */
        _exit(127);
    }
    tool_child_env_free(envp, path_kv);
#endif

    /* Parent: read from pipe */
    close(pipefd[1]);

    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        close(pipefd[0]);
        waitpid(pid, NULL, 0);
        return NULL;
    }

    ssize_t n;
    while ((n = read(pipefd[0], buf + len, cap - len)) > 0) {
        len += (size_t)n;
        if (len >= cap) {
            if (cap > SIZE_MAX / 2) { free(buf); close(pipefd[0]); waitpid(pid, NULL, 0); return NULL; }
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); close(pipefd[0]); waitpid(pid, NULL, 0); return NULL; }
            buf = nb;
        }
    }
    close(pipefd[0]);

    int status;
    waitpid(pid, &status, 0);

    /* Return NULL if child failed (exec not found, non-zero exit) */
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        free(buf);
        return NULL;
    }

    /* Null-terminate */
    char *result = realloc(buf, len + 1);
    if (!result) result = buf;
    result[len] = '\0';

    if (out_len) *out_len = len;
    return result;
}

/* ── cosmo/Windows: drive cosmocc through the bundled busybox ───────── */

int hl_tool_cosmo_shell(const char *driver, char *out, size_t outsz)
{
    if (!out || outsz == 0) return -1;
#ifdef __COSMOPOLITAN__
    /* Only on Windows: elsewhere cosmocc's #!/bin/sh driver runs via the
     * loader shebang and is execvp'd directly. Detect Windows by its
     * always-present env (no cosmo-API include needed). */
    if (!getenv("SystemRoot") && !getenv("SYSTEMROOT") && !getenv("windir"))
        return -1;

    /* FIRST: busybox.exe beside the driver we were actually given. The cosmocc
     * bundle ships bin/cosmocc and bin/busybox.exe as siblings, so this holds
     * wherever the bundle lives, whatever $HOME says, and however the driver
     * was resolved (PATH, --compiler=<path>, ~/.hull/tools).
     *
     * The $HOME probes below cannot cover that. Under MSYS2 - the shell a
     * Windows source build runs in - $HOME is /home/<user>, i.e.
     * C:\msys64\home\<user>, while `hull tools install cosmocc` from
     * PowerShell put the bundle under C:\Users\<user>. So a HOME-only search
     * missed a perfectly good busybox sitting right next to the cosmocc it had
     * just resolved, and cosmocc's #!/bin/sh driver could not be run at all. */
    if (driver && *driver) {
        char dir[512];
        int n = snprintf(dir, sizeof(dir), "%s", driver);
        if (n > 0 && (size_t)n < sizeof(dir)) {
            char *cut = NULL;
            for (char *c = dir; *c; c++)
                if (*c == '/' || *c == '\\') cut = c;
            if (cut) {
                *cut = '\0';
                char p[512];
                n = snprintf(p, sizeof(p), "%s/busybox.exe", dir);
                if (n > 0 && (size_t)n < sizeof(p) && access(p, X_OK) == 0) {
                    n = snprintf(out, outsz, "%s", p);
                    return (n > 0 && (size_t)n < outsz) ? 0 : -1;
                }
            }
        }
    }

    const char *home = hl_host_home();
    if (!home || !*home) return -1;
    /* busybox rides inside the cosmocc bundle (item E: bin/busybox.exe). */
    static const char *rel[] = {
        "/.hull/tools/cosmocc/bin/busybox.exe",   /* the installed bundle */
        "/.cosmocc/bin/busybox.exe",              /* a manual cosmocc tree */
        NULL,
    };
    for (const char **r = rel; *r; r++) {
        char p[512];
        int n = snprintf(p, sizeof(p), "%s%s", home, *r);
        if (n > 0 && (size_t)n < sizeof(p) && access(p, X_OK) == 0) {
            n = snprintf(out, outsz, "%s", p);
            return (n > 0 && (size_t)n < outsz) ? 0 : -1;
        }
    }
    return -1;
#else
    (void)driver; (void)out; (void)outsz;
    return -1;
#endif
}

/* The one shared, FORWARD-SLASH temp dir hull's build tempdir + cosmocc +
 * busybox all use on cosmo/Windows (empty = unset). Read by hl_tool_cosmo_tmpdir
 * (which threads it into the busybox `-c` as an exported TMPDIR - a cosmo hull's
 * setenv does NOT survive as forward-slash across the exec to native busybox, so
 * busybox must export it itself, §0.6). */
static char g_cosmo_tmpdir[512] = "";

int hl_tool_cosmo_tmpdir(char *out, size_t outsz)
{
    if (!out || outsz == 0 || g_cosmo_tmpdir[0] == '\0') return -1;
    int n = snprintf(out, outsz, "%s", g_cosmo_tmpdir);
    return (n > 0 && (size_t)n < outsz) ? 0 : -1;
}

void hl_tool_cosmo_prepare_tmpdir(void)
{
#ifdef __COSMOPOLITAN__
    /* Point TMPDIR/TMP/TEMP at ONE real dir that hull's own build tempdir,
     * cosmocc, and busybox all agree on. Load-bearing on Windows: cosmo maps
     * `/tmp` via $TMPDIR, so this MUST run before hull creates its build tempdir
     * (via tool.tmpdir) - otherwise hull writes app_registry.c under the old
     * /tmp while cosmocc (spawned later, with TMPDIR set) resolves /tmp
     * elsewhere and can't find it. Also fixes the driver's final `.dbg` rename,
     * whose /tmp otherwise differs between busybox and the APEs (§0.6). Windows
     * only; idempotent; no-op on a native build or a POSIX host. */
    static int done = 0;
    if (done) return;
    if (!getenv("SystemRoot") && !getenv("SYSTEMROOT") && !getenv("windir")) {
        done = 1;
        return;
    }
    const char *home = hl_host_home();
    if (home && *home) {
        /* Normalize the home path to DRIVE-COLON form (C:/Users/me), the one
         * form BOTH cosmo and the bundled busybox-w64 accept:
         *  - cosmo's $HOME on Windows is unix-style /C/Users/me (drive mapped to
         *    /C/); busybox does NOT understand /C/... so its mkdir + redirects
         *    would hit a different place than cosmo's mktemper -> the driver's
         *    "nonexistent directory". Convert a leading /X/ to X:/.
         *  - $USERPROFILE is backslash C:\Users\me; the #!/bin/sh driver mangles
         *    backslashes. Convert '\\' to '/'.
         * Result C:/Users/me works for cosmo AND busybox. */
        char h[512];
        size_t i = 0, k = 0;
        if (home[0] == '/' && home[1] && home[2] == '/') {   /* /C/... -> C:/... */
            h[i++] = home[1];
            h[i++] = ':';
            k = 2;                                            /* keep the '/' at [2] */
        }
        for (; home[k] && i < sizeof(h) - 1; k++)
            h[i++] = (home[k] == '\\') ? '/' : home[k];
        h[i] = '\0';
        char hull[512], tmp[512];
        int n = snprintf(tmp, sizeof(tmp), "%s/.hull/tmp", h);
        if (n > 0 && (size_t)n < sizeof(tmp)) {
            (void)snprintf(hull, sizeof(hull), "%s/.hull", h);
            (void)mkdir(hull, 0700);
            (void)mkdir(tmp, 0700);
            (void)snprintf(g_cosmo_tmpdir, sizeof(g_cosmo_tmpdir), "%s", tmp);
            setenv("TMPDIR", tmp, 1);
            setenv("TMP", tmp, 1);
            setenv("TEMP", tmp, 1);
        }
    }
    done = 1;
#endif
}

#ifdef __COSMOPOLITAN__
/* Raw file copy (best-effort /bin/sh plant). Returns 0 / -1. */
static int cosmo_copy(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    if (!in) return -1;
    FILE *o = fopen(dst, "wb");
    if (!o) { fclose(in); return -1; }
    char b[8192];
    size_t n;
    int rc = 0;
    while ((n = fread(b, 1, sizeof(b), in)) > 0)
        if (fwrite(b, 1, n, o) != n) { rc = -1; break; }
    if (ferror(in)) rc = -1;
    if (fclose(o) != 0) rc = -1;
    fclose(in);
    return rc;
}

/* Best-effort plant /bin/sh.exe = busybox so cosmocc's #!/bin/sh driver + its
 * symlinked sub-tools resolve their shebang; ignored on failure (busybox's own
 * shebang routing covers the common case, and the drive root is not always
 * writable). Once per process. */
/* 1 when @p a and @p b have the same bytes. */
static int cosmo_same_file(const char *a, const char *b)
{
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    int same = fa && fb;
    char x[8192], y[8192];
    while (same) {
        size_t na = fread(x, 1, sizeof x, fa), nb = fread(y, 1, sizeof y, fb);
        if (na != nb || memcmp(x, y, na) != 0) same = 0;
        else if (na == 0) break;
    }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    return same;
}

static void cosmo_plant_sh(const char *shell)
{
    static int planted = 0;
    if (planted) return;
    planted = 1;
    (void)mkdir("/bin", 0755);
    (void)cosmo_copy(shell, "/bin/sh.exe");   /* best-effort */
    /* The drive root is shared: any user can create C:\bin, and cosmocc's
     * "#!/bin/sh" then runs whatever sh.exe is there - planted or not. When
     * it is not hull's busybox (the copy was refused), say so. */
    if (access("/bin/sh.exe", F_OK) == 0 && !cosmo_same_file(shell, "/bin/sh.exe"))
        fprintf(stderr, "hull: warning: /bin/sh.exe is not hull's busybox and "
                "could not be replaced - cosmocc's #!/bin/sh scripts run it. "
                "Check who controls C:\\bin.\n");
}

static void cosmo_prepare(const char *shell)
{
    hl_tool_cosmo_prepare_tmpdir();
    cosmo_plant_sh(shell);
}

/* Start a child with posix_spawn - never fork()+execvp() - on cosmo. On
 * Windows cosmo's fork() is EMULATED: a CreateProcess plus a copy of this
 * process's memory. That child can fault before it reaches exec (measured:
 * the compiler probe's child died in RtlAllocateHeap in about one `hull build`
 * in 30 on a fresh $HOME); it then sat in cosmo's crash handler holding any
 * pipe it had inherited, so a parent reading that pipe blocked for good. The
 * emulated fork also loses the pipe handles cosmocc's driver needs for
 * out2=$(mktemper) (the capture comes back empty). posix_spawn is a direct
 * CreateProcess, which inherits the standard handles cleanly. A bare argv[0]
 * is resolved by tool_exec_path (absolute PATH entries only), not by
 * posix_spawnp's own search, which takes "." as the cwd. envp is
 * tool_child_env's (envadd + PATH reduced to absolute entries + environ).
 * When @p out_fd >= 0 it becomes the child's stdout, and it and @p close_fd
 * (>= 0) are closed in the child. Returns 0, or an errno value. */
static int cosmo_spawn_start(pid_t *pid, const char *const argv[],
                             const char *const envadd[], int out_fd,
                             int close_fd)
{
    /* Freed by ownership, never by comparing with environ: posix_spawn can
     * replace environ itself (cosmo on a GitHub Windows runner does), and
     * "envp != environ" then freed the process's own environment array. */
    char exe[PATH_MAX];
    if (tool_exec_path(argv[0], exe, sizeof(exe)) != 0) {
        tool_audit_not_found("tool.spawn", argv);
        return ENOENT;
    }
    char *path_kv;
    char **envp = tool_child_env(envadd, &path_kv);
    if (!envp) return ENOMEM;

    posix_spawn_file_actions_t fa;
    int have_fa = 0, rc = 0;
    if (out_fd >= 0) {
        rc = posix_spawn_file_actions_init(&fa);
        if (rc == 0) {
            have_fa = 1;
            rc = posix_spawn_file_actions_adddup2(&fa, out_fd, STDOUT_FILENO);
            if (rc == 0 && out_fd != STDOUT_FILENO)
                rc = posix_spawn_file_actions_addclose(&fa, out_fd);
            if (rc == 0 && close_fd >= 0)
                rc = posix_spawn_file_actions_addclose(&fa, close_fd);
        }
    }
    if (rc == 0)
        rc = posix_spawn(pid, exe, have_fa ? &fa : NULL, NULL,
                          (char *const *)(uintptr_t)argv, envp);
    if (have_fa) posix_spawn_file_actions_destroy(&fa);
    tool_child_env_free(envp, path_kv);
    return rc;
}

/* Spawn + wait (cosmo_spawn_start). Same audit + return-code contract as
 * spawn_and_wait, except that a child that could not be started at all is
 * -1 rather than an exit of 127. */
static int cosmo_spawn_wait(const char *const argv[], const char *const envadd[])
{
    pid_t pid;
    if (cosmo_spawn_start(&pid, argv, envadd, -1, -1) != 0) return -1;

    int status;
    if (waitpid(pid, &status, 0) < 0) return -1;
    int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    {
        ShJsonWriter w = hl_audit_begin("tool.spawn");
        sh_json_write_key(&w, "argv");
        sh_json_write_array_start(&w);
        for (int k = 0; argv[k]; k++) sh_json_write_string(&w, argv[k]);
        sh_json_write_array_end(&w);
        sh_json_write_kv_int(&w, "exit_code", exit_code);
        hl_audit_end(&w);
    }
    return exit_code;
}

/* basename(argv[0]) starts with "cosmocc"? (hull only ever spawns the driver
 * itself, never the arch-cc symlinks its script invokes internally.) */
static int argv_is_cosmocc(const char *const argv[])
{
    const char *b = strrchr(argv[0], '/');
    b = b ? b + 1 : argv[0];
    { const char *bs = strrchr(b, '\\'); if (bs) b = bs + 1; }
    return strncmp(b, "cosmocc", 7) == 0;
}

static int cosmocc_reroute_exec(const char *const argv[],
                                const char *const envadd[], int *rc)
{
    if (!argv_is_cosmocc(argv)) return 0;
    char shell[512];
    if (hl_tool_cosmo_shell(argv[0], shell, sizeof(shell)) != 0) return 0;
    cosmo_prepare(shell);
    char td[512];
    const char *tmpdir = (hl_tool_cosmo_tmpdir(td, sizeof(td)) == 0) ? td : NULL;
    const char **sv = build_shell_argv(shell, argv[0], argv + 1, tmpdir);
    if (!sv) { *rc = -1; return 1; }
    *rc = cosmo_spawn_wait(sv, envadd);
    free((void *)(uintptr_t)sv);
    return 1;
}

static int cosmocc_reroute_read(const char *const argv[],
                                char **out, size_t *out_len)
{
    if (!argv_is_cosmocc(argv)) return 0;
    char shell[512];
    if (hl_tool_cosmo_shell(argv[0], shell, sizeof(shell)) != 0) return 0;
    cosmo_prepare(shell);
    char td[512];
    const char *tmpdir = (hl_tool_cosmo_tmpdir(td, sizeof(td)) == 0) ? td : NULL;
    const char **sv = build_shell_argv(shell, argv[0], argv + 1, tmpdir);
    *out = sv ? spawn_read_argv(sv, out_len) : NULL;
    free((void *)(uintptr_t)sv);
    return 1;
}
#endif  /* __COSMOPOLITAN__ */

/* Re-exec the RUNNING binary. See the header for why this does not consult
 * the tool allowlist.
 *
 * Spawns inline rather than reusing spawn_and_wait / cosmo_spawn_wait because
 * those collapse "could not start" and "died on a signal" into the same -1,
 * and the caller must tell them apart: retrying an ABORTED extraction in-process
 * would reproduce the very crash the child exists to contain (#427), while
 * refusing to retry one that never started would break builds for no reason.
 *
 * On cosmo this takes the posix_spawn path rather than fork()+execvp(): cosmo's
 * emulated fork is the mechanism Hull already had to route around on Windows
 * (see cosmo_spawn_wait), and posix_spawn maps to a direct CreateProcess. That
 * is also why argv[0] must be a real path - posix_spawn does no PATH search. */
static uint64_t spawn_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

int hl_tool_spawn_self(const char *const argv[], unsigned timeout_ms)
{
    if (!argv || !argv[0] || !*argv[0]) return HL_TOOL_SPAWN_NOSTART;
    if (hl_tool_validate_args(argv) != 0) {
        ShJsonWriter w = hl_audit_begin("tool.spawn_self");
        sh_json_write_kv_string(&w, "argv0", argv[0]);
        sh_json_write_kv_string(&w, "result", "denied");
        hl_audit_end(&w);
        return HL_TOOL_SPAWN_NOSTART;
    }

    char exe[PATH_MAX];
    if (tool_exec_path(argv[0], exe, sizeof(exe)) != 0)
        return HL_TOOL_SPAWN_NOSTART;
    char *path_kv;
    char **envp = tool_child_env(NULL, &path_kv);
    if (!envp) return HL_TOOL_SPAWN_NOSTART;
    pid_t pid;
#ifdef __COSMOPOLITAN__
    {
        int src = posix_spawn(&pid, exe, NULL, NULL,
                              (char *const *)(uintptr_t)argv, envp);
        tool_child_env_free(envp, path_kv);
        if (src != 0) return HL_TOOL_SPAWN_NOSTART;
    }
#else
    pid = fork();
    if (pid < 0) {
        tool_child_env_free(envp, path_kv);
        return HL_TOOL_SPAWN_NOSTART;
    }
    if (pid == 0) {
        /* execve failure exits 127 - a NORMAL exit, so the caller sees "ran
         * and returned 127" rather than "never started". That is the right
         * reading: it did start, it just could not become the target. */
        execve(exe, (char *const *)(uintptr_t)argv, envp);
        _exit(127);
    }
    tool_child_env_free(envp, path_kv);
#endif

    int status = 0;
    if (timeout_ms == 0) {
        if (waitpid(pid, &status, 0) < 0) return -1;
    } else {
        /* Bounded: a child that never exits (a hung JS runtime) must not hang
         * `hull build` with it. Poll, and kill it once the deadline passes. */
        uint64_t deadline = spawn_now_ms() + timeout_ms;
        for (;;) {
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid) break;
            if (r < 0) return -1;
            if (spawn_now_ms() >= deadline) {
                (void)kill(pid, SIGKILL);
                (void)waitpid(pid, &status, 0);
                ShJsonWriter w = hl_audit_begin("tool.spawn_self");
                sh_json_write_kv_string(&w, "argv0", argv[0]);
                sh_json_write_kv_string(&w, "result", "timeout");
                hl_audit_end(&w);
                return HL_TOOL_SPAWN_TIMEOUT;
            }
            struct timespec nap = { 0, 10 * 1000 * 1000 };   /* 10 ms */
            (void)nanosleep(&nap, NULL);
        }
    }
    int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    {
        ShJsonWriter w = hl_audit_begin("tool.spawn_self");
        sh_json_write_key(&w, "argv");
        sh_json_write_array_start(&w);
        for (int k = 0; argv[k]; k++) sh_json_write_string(&w, argv[k]);
        sh_json_write_array_end(&w);
        sh_json_write_kv_int(&w, "exit_code", exit_code);
        hl_audit_end(&w);
    }
    return exit_code;
}

char *hl_tool_spawn_read(const char *const argv[], size_t *out_len)
{
    if (!argv || !argv[0]) return NULL;
    if (hl_tool_check_allowlist(argv[0]) != 0 ||
        hl_tool_validate_args(argv) != 0) {
        ShJsonWriter w = hl_audit_begin("tool.spawn_read");
        sh_json_write_key(&w, "argv");
        sh_json_write_array_start(&w);
        for (int i = 0; argv[i]; i++)
            sh_json_write_string(&w, argv[i]);
        sh_json_write_array_end(&w);
        sh_json_write_kv_string(&w, "result", "denied");
        hl_audit_end(&w);
        return NULL;
    }
#ifdef __COSMOPOLITAN__
    { char *out; if (cosmocc_reroute_read(argv, &out, out_len)) return out; }
#endif
    return spawn_read_argv(argv, out_len);
}

/* ── File discovery ────────────────────────────────────────────────── */

/* Skip list for directory names */
/* Whether a dir is unconditionally skipped during recursion.
 * `include_vendor` lets static-asset walks opt out of the
 * vendor-skip default (which is correct for source walks but
 * wrong for `static/vendor/`, where apps legitimately put
 * vendored CSS/JS that must be embedded). */
/* `extra`: an optional NULL-terminated list of directory names to prune DURING
 * traversal (in addition to the built-in dot/vendor/node_modules skips), so a large
 * excluded tree (e.g. build/) is never walked. */
static int should_skip_dir(const char *name, int include_vendor,
                           const char *const *extra)
{
    if (include_vendor & HL_TOOL_FIND_ALL)
        return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
    if (name[0] == '.') return 1;
    if (strcmp(name, "node_modules") == 0) return 1;
    if (!include_vendor && strcmp(name, "vendor") == 0) return 1;
    for (const char *const *e = extra; e && *e; e++)
        if (strcmp(name, *e) == 0) return 1;
    return 0;
}

/* How deep find_files walks below its root: each level holds a PATH_MAX
 * buffer on the stack, and a ~2000-deep tree overflowed it (audit 23). In
 * HL_TOOL_FIND_ALL mode (hull verify) the bound is the --verify-sig scan's
 * (sig_scan_unsigned, 16), so the two cannot disagree about a tree. */
#define HL_TOOL_FIND_MAX_DEPTH     64
#define HL_TOOL_FIND_ALL_MAX_DEPTH 16

/* Recursive helper for find_files */
static int find_files_recurse(const char *dir, const char *pattern,
                               char ***results, size_t *count, size_t *cap,
                               int include_vendor, const char *const *extra,
                               int depth)
{
    int all = (include_vendor & HL_TOOL_FIND_ALL) != 0;
    if (depth > (all ? HL_TOOL_FIND_ALL_MAX_DEPTH : HL_TOOL_FIND_MAX_DEPTH)) {
        errno = ELOOP;
        return -1;
    }
    DIR *d = opendir(dir);
    if (!d) {
        /* ENOENT = the directory does not exist / raced away: an explicitly-classified
         * benign skip (also lets callers probe an optional dir). Any other failure --
         * notably EACCES (an unreadable dir), at the root or nested -- is a real
         * traversal error and must fail closed, never a partial "clean" scan. */
        return (errno == ENOENT) ? 0 : -1;
    }

    int rc = 0;
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(d);
        if (!ent) break;                    /* end-of-dir (errno 0) OR a readdir error */
        if (should_skip_dir(ent->d_name, include_vendor, extra)) continue;

        /* Build full path */
        size_t dlen = strlen(dir);
        size_t nlen = strlen(ent->d_name);
        /* An entry whose path does not fit: skipped by a build walk, but a
         * verify walk must see every entry, as --verify-sig fails on one. */
        if (dlen + 1 + nlen + 1 > PATH_MAX) {
            if (all) { rc = -1; break; }
            continue;
        }

        char path[PATH_MAX];
        int pn = snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        if (pn < 0 || (size_t)pn >= sizeof(path)) {
            if (all) { rc = -1; break; }
            continue;
        }

        struct stat st;
        if (lstat(path, &st) != 0) {
            if (errno == ENOENT) continue;  /* entry raced away after readdir: benign */
            rc = -1; break;                 /* a real lstat failure -> fail closed */
        }

        if (S_ISDIR(st.st_mode)) {
            /* Propagate a subdirectory failure (traversal OR allocation): never return
             * a partial "success". */
            if (find_files_recurse(path, pattern, results, count, cap,
                                   include_vendor, extra, depth + 1) < 0) {
                rc = -1;
                break;
            }
        } else if (S_ISREG(st.st_mode) || (include_vendor & HL_TOOL_FIND_ALL)) {
            if (fnmatch(pattern, ent->d_name, 0) == 0) {
                /* Add to results */
                if (*count >= *cap) {
                    if (*cap > SIZE_MAX / (2 * sizeof(char *))) { rc = -1; break; }
                    size_t newcap = *cap * 2;
                    char **nr = realloc(*results, newcap * sizeof(char *));
                    if (!nr) { rc = -1; break; }
                    *results = nr;
                    *cap = newcap;
                }
                char *dup = strdup(path);
                if (!dup) { rc = -1; break; }   /* fail closed, not a silent drop */
                (*results)[(*count)++] = dup;
            }
        }
    }
    /* readdir() returns NULL at end-of-dir AND on error; distinguish via errno (reset
     * before each call above). Only meaningful when the loop ended normally (rc == 0). */
    if (rc == 0 && errno != 0) rc = -1;

    closedir(d);
    return rc;
}

/* String comparison for qsort */
static int str_compare(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

char **hl_tool_find_files_ex(const char *dir, const char *pattern,
                             const HlToolUnveilCtx *ctx,
                             int include_vendor, const char *const *extra)
{
    if (!dir || !pattern) return NULL;

    /* Validate path against unveil if context provided */
    if (ctx && hl_tool_unveil_check(ctx, dir, 'r') != 0)
        return NULL;

    size_t cap = 64, count = 0;
    char **results = malloc(cap * sizeof(char *));
    if (!results) return NULL;

    /* An allocation failure anywhere in the walk returns NULL (an error), never a
     * partial or unpruned "success" -- callers must fail closed on NULL. */
    if (find_files_recurse(dir, pattern, &results, &count, &cap,
                           include_vendor, extra, 0) < 0) {
        for (size_t i = 0; i < count; i++) free(results[i]);
        free(results);
        return NULL;
    }

    /* Sort alphabetically for deterministic ordering */
    if (count > 1)
        qsort(results, count, sizeof(char *), str_compare);

    /* NULL-terminate (a failed grow here would leave the array one short, so the
     * old `final = results` fallback wrote past its end -- treat it as an error). */
    char **final = realloc(results, (count + 1) * sizeof(char *));
    if (!final) {
        for (size_t i = 0; i < count; i++) free(results[i]);
        free(results);
        return NULL;
    }
    final[count] = NULL;

    return final;
}

char **hl_tool_find_files(const char *dir, const char *pattern,
                          const HlToolUnveilCtx *ctx)
{
    /* Back-compat: default behavior skips vendor (correct for
     * source walks, where vendor/ is third-party noise). New
     * callers that need vendor included use hl_tool_find_files_ex
     * with include_vendor=1. */
    return hl_tool_find_files_ex(dir, pattern, ctx, 0, NULL);
}

/* ── File copy ─────────────────────────────────────────────────────── */

int hl_tool_copy(const char *src, const char *dst,
                 const HlToolUnveilCtx *ctx)
{
    if (!src || !dst) return -1;

    if (ctx) {
        if (hl_tool_unveil_check(ctx, src, 'r') != 0) return -1;
        if (hl_tool_unveil_check(ctx, dst, 'w') != 0) return -1;
    }

    FILE *in = fopen(src, "rb");
    if (!in) return -1;

    /* Not through a symlink at the destination: in an app tree it was
     * planted by the repo, and pointed the write anywhere. */
    int ofd = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    FILE *out = ofd >= 0 ? fdopen(ofd, "wb") : NULL;
    if (!out) { if (ofd >= 0) close(ofd); fclose(in); return -1; }

    char buf[8192];
    size_t n;
    int ok = 0;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = -1; break; }
    }
    if (ferror(in)) ok = -1;

    fclose(in);
    fclose(out);
    return ok;
}

/* ── Recursive directory creation ──────────────────────────────────── */

/* Does `path` already exist as a directory? Distinguishes "already there"
 * from a real mkdir failure, without trusting a specific errno. */
static int dir_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

int hl_tool_mkdir(const char *path, const HlToolUnveilCtx *ctx)
{
    if (!path) return -1;

    if (ctx && hl_tool_unveil_check(ctx, path, 'w') != 0)
        return -1;

    /* Walk the path creating each component */
    char buf[PATH_MAX];
    size_t len = strlen(path);
    if (len >= sizeof(buf)) return -1;
    memcpy(buf, path, len + 1);

    /* An ALREADY-EXISTING component is not a failure, whatever errno the
     * platform reports for it. EEXIST alone is not enough: on Windows a
     * drive root answers EACCES. Cosmopolitan spells absolute paths
     * "/C/Users/...", so the first component of this walk is "/C" -
     * mkdir("/C") returns EACCES(5), the walk aborted, and every
     * hl_tool_mkdir under a drive root failed. "C:/Users/..." and
     * "/tmp/..." were unaffected because their first component answers
     * EEXIST, which is why this only bit some paths.
     *
     * Concretely: `hull build` could not create <app>/.hull/build, so it
     * left cosmocc's debug sidecars in the app root. */
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(buf, 0755) != 0 && errno != EEXIST
                && !dir_exists(buf))
                return -1;
            *p = '/';
        }
    }
    if (mkdir(buf, 0755) != 0 && errno != EEXIST && !dir_exists(buf))
        return -1;

    return 0;
}

/* ── Recursive directory removal ───────────────────────────────────── */

static int rmdir_recurse(const char *path)
{
    DIR *d = opendir(path);
    if (!d) return -1;

    struct dirent *ent;
    int ret = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;

        size_t plen = strlen(path);
        size_t nlen = strlen(ent->d_name);
        if (plen + 1 + nlen + 1 > PATH_MAX) { ret = -1; continue; }

        char child[PATH_MAX];
        int cn = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (cn < 0 || (size_t)cn >= sizeof(child)) { ret = -1; continue; }

        struct stat st;
        if (lstat(child, &st) != 0) { ret = -1; continue; }

        if (S_ISDIR(st.st_mode)) {
            if (rmdir_recurse(child) != 0) ret = -1;
        } else {
            if (unlink(child) != 0) ret = -1;
        }
    }

    closedir(d);
    if (rmdir(path) != 0) ret = -1;
    return ret;
}

int hl_tool_rmdir(const char *path, const HlToolUnveilCtx *ctx)
{
    if (!path) return -1;

    if (ctx && hl_tool_unveil_check(ctx, path, 'w') != 0)
        return -1;

    return rmdir_recurse(path);
}

