/*
 * sandbox.h - Kernel-level sandbox enforcement
 *
 * Applies pledge/unveil (or platform equivalents) based on the
 * application manifest.  After hl_sandbox_apply(), the process
 * can only access the filesystem paths and syscall families that
 * the manifest declares.
 *
 * Platform support:
 *   OpenBSD      - native pledge + unveil
 *   Cosmopolitan - pledge + unveil (built-in)
 *   Linux 5.13+  - Landlock (unveil), seccomp-bpf (pledge)
 *   macOS        - Seatbelt (sandbox_init_with_parameters)
 *   other        - no-op (C-level cap validation is the defense)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_SANDBOX_H
#define HL_SANDBOX_H

#include "hull/manifest.h"
#include "hull/cap/tool.h"

/* ── HlSandboxPolicy ────────────────────────────────────────────────── */

/*
 * Pre-resolved sandbox policy. Decouples the sandbox enforcer from
 * HlManifest layout: the enforcer reads only this struct, so a manifest
 * field rename or addition no longer drags sandbox.c with it.
 *
 * All string/array pointers are BORROWED - they must outlive the
 * HlSandboxPolicy. For policies built from HlManifest via
 * hl_sandbox_policy_from_manifest(), this means the manifest must
 * stay alive for the policy's lifetime (trivially the case in main.c
 * where they share the process lifetime).
 *
 * Building a policy by hand (e.g. for tests) is also supported - just
 * populate the fields directly.
 */
typedef struct HlSandboxPolicy {
    /* Filesystem read allowlist */
    const char *const *fs_read;
    int                fs_read_count;

    /* Filesystem write allowlist */
    const char *const *fs_write;
    int                fs_write_count;

    /* Network: 1 if the app declares any outbound HTTP hosts.
     * The host allowlist itself is enforced in cap/http.c - the sandbox
     * only decides whether to unveil network syscalls at all. */
    int network_outbound;

    /* Network-inbound: 1 if the app may need to accept connections
     * (i.e. it's a server app, not a CLI app.main). Defaults to 1 from
     * the manifest builder - overridden to 0 by serve.c right before
     * applying the sandbox when the loaded app registered app.main
     * with no routes. When 0, pledge's `inet` promise is dropped
     * entirely (unless network_outbound is also 1, in which case
     * outbound sockets still need it). */
    int network_inbound;

    /* 1 lets the process bind sockets after the sandbox applies. The two
     * runners leave it 0: their listener is bound before phase 2 (the
     * server init), so nothing in the process binds after it and a second
     * listener on any port is refused - Seatbelt drops network-bind, Linux
     * Landlock ABI 4+ handles LANDLOCK_ACCESS_NET_BIND_TCP with no rule
     * (vendor/pledge HULL PATCH 0006; #1226). An embedder that may bind
     * after hl_embed_seal keeps it (embed.c sets it from net_inbound). */
    int allow_bind;

    /* http.unix_sockets, resolved (#1228): the AF_UNIX sockets the app may
     * connect to. With no outbound grant otherwise, Seatbelt allows
     * network-outbound to exactly these paths and Linux adds the `unix`
     * promise (Landlock cannot restrict connect(2) by path, so on Linux the
     * capability layer's check is the boundary). Paths must outlive the
     * apply call. */
    const char *const *unix_sockets;
    int                unix_socket_count;

    /* net.unix_socket.paths, resolved (hull/net/unix-socket, cap/unix_sock.h): granted as the
     * http ones are - Seatbelt network-outbound to exactly these sockets (an
     * entry holding a "*" component as a regex in which it stands for one
     * component not starting with '.'), the Linux `unix` promise. Paths must
     * outlive the apply call. */
    const char *const *local_sockets;
    int                local_socket_count;

    /* GPU access. If gpu == 0, no GPU paths are unveiled.
     * If gpu == 1 and gpu_device_count == 0, all devices are allowed.
     * If gpu_device_count > 0, gpu_devices[0..gpu_device_count) lists
     * the specific allowed device minor numbers. */
    int        gpu;
    const int *gpu_devices;
    int        gpu_device_count;

    /* Terminal UI. When 1, the sandbox unveils /dev/tty and adds the
     * Seatbelt clauses needed for tcsetattr / TIOCGWINSZ. Mirrors
     * manifest.tui - the cap layer's hl_cap_tui_acquire requires this
     * bit to be set. */
    int tui;

    /* ── W^X / no runtime dynamic code ────────────────────────────────
     *
     * wx_enforced - when 1, the sandbox refuses to start unless the
     *   platform can enforce the W^X invariant: no guest-controlled
     *   memory is ever executable, and no W→X transition is possible.
     *   On platforms where this cannot be enforced (no kernel sandbox
     *   support, or manifest opts into dynamic code), startup fails.
     *   Default: 1.
     *
     * allow_dynamic_code - mirrored from manifest.allow_dynamic_code.
     *   When 0, the manifest declares no need for JIT/runtime codegen
     *   and `hl_sandbox_apply` rejects any conflicting request.
     *
     * allow_dynamic_libraries - mirrored from
     *   manifest.allow_dynamic_libraries. When 0, the manifest declares
     *   no need to dlopen() native libraries at runtime. */
    int wx_enforced;
    int allow_dynamic_code;
    int allow_dynamic_libraries;

    /* Linux only: permit the seccomp + capability-layer fallback when the
     * running kernel has no Landlock filesystem LSM.  This is deliberately
     * operator policy rather than a manifest capability: application code
     * must not be able to downgrade its own kernel confinement. */
    int allow_degraded;

    /* --require-kernel-sandbox / HULL_REQUIRE_SANDBOX=1 (operator policy, as
     * allow_degraded): refuse to start unless a kernel sandbox applies with
     * nothing reported DEGRADED. Resolved by hl_sandbox_require_resolve,
     * which also forces allow_degraded to 0. */
    int require_kernel;

    /* 1 when the default (-d) database is a DuckDB file (a duckdb:// DSN).
     * Set by hl_sandbox_policy_add_default_dsn. DuckDB's sidecars are not
     * SQLite's: <db>.wal (unlinked at every checkpoint and recreated by the
     * next commit), <db>.wal.checkpoint, <db>.wal.recovery and the <db>.tmp/
     * spill directory - see hl_sandbox_duckdb_dir_grant (audit 43). */
    int db_duckdb;

    /* The Hull-owned default internal database (cap/db_internal.h, audit
     * convergence §7.2): an absolute path, or NULL. Hull reads and writes it
     * and its -wal / -shm / -journal; app code reaches it by no capability
     * (it is in the reserved <app>/.hull, or beside a -d database outside
     * the app directory). On macOS the four files are allowed AFTER the
     * <app>/.hull deny (the last matching SBPL rule wins), so the rest of
     * .hull stays denied. Not set by hl_sandbox_policy_from_manifest: the
     * entry point fills it from the registry. */
    const char *internal_db_path;

    /* The app's per-user STATE directory (shared/state_dir.h, platform gap
     * 3): an absolute path Hull made 0700 before this, or NULL. Granted
     * read-write-create whole (Seatbelt subpath / unveil rwc), as the app
     * directory is granted read - the root is the app's own - with its
     * `.hull` denied after, like the app directory's. The "@state/..." fs
     * grants are then not walked under the app directory. Not set by
     * hl_sandbox_policy_from_manifest (the manifest holds a NAME; the entry
     * point resolves it). */
    const char *state_dir;

    /* ROOTLESS (platform gap 3, PR 3): a BUILT app.main binary whose manifest
     * keeps everything under "@state/" - every fs grant, every file database,
     * the default included - needs nothing from its working directory (the
     * embedded VFS holds the app). The app directory is then granted nothing
     * and may be / or the home or above: the refusal of such a directory
     * and its read grant are skipped. Decided by the entry point
     * (hl_sandbox_manifest_rootless_ok + hl_sandbox_rootless_db_ok, an
     * embedded VFS and app.main only); never for a dev-mode app, which reads
     * its source from disk. */
    int rootless;
} HlSandboxPolicy;

/*
 * Populate `policy` from the resolved capability fields of `manifest`.
 * Borrows pointers - manifest must outlive policy.
 *
 * `policy` is fully overwritten; no need to pre-zero. Always returns
 * successfully (no allocation, no failure modes).
 */
/**
 * True if a DSN names a network database or KV backend (it dials out), or is a
 * "$VAR" env-ref whose scheme cannot be known until connect. A bare path is a
 * local SQLite file.
 */
int hl_sandbox_dsn_is_network(const char *dsn);

/* The local file a database DSN names, for the sandbox to gate - NULL for an
 * in-memory or network database (never the DSN itself, which may carry a
 * password). Points into @p dsn. */
const char *hl_sandbox_db_path(const char *dsn);

/**
 * True if the manifest declares a connection that may dial a network database
 * or KV backend: a named connection with a network (or env-ref) DSN, or a
 * databases.dynamic / kv.dynamic policy admitting a network scheme. The one
 * definition behind both the sandbox's network_outbound grant and the entry
 * points' decision to resolve a TLS trust anchor.
 */
int hl_sandbox_manifest_has_network_db(const HlManifest *m);

/* Whether the manifest lets a BUILT app.main binary run ROOTLESS (gap 3, PR
 * 3): it declares a state directory, and every fs grant and every file
 * database DSN (databases.named, databases.internal) is under "@state/" (a
 * network or :memory: DSN is fine). The caller adds the other conditions: an
 * embedded VFS, app.main only, and the default database
 * (hl_sandbox_rootless_db_ok). */
int hl_sandbox_manifest_rootless_ok(const HlManifest *m);

/* Whether the DEFAULT database DSN @p dsn (NULL = none) needs nothing from
 * the app directory @p app_dir: none, :memory:, a network DSN, an absolute
 * file under the state directory @p state_dir (NULL = none), or an absolute
 * file outside an app directory that is itself a real directory (not / or
 * the home, under which everything lies). A relative file is the app
 * directory's. */
int hl_sandbox_rootless_db_ok(const char *dsn, const char *app_dir,
                              const char *state_dir);

void hl_sandbox_policy_from_manifest(HlSandboxPolicy *policy,
                                     const HlManifest *manifest);


/*
 * Phase 1: pledge-only sandbox (no unveil) - blocks exec/proc/fork.
 * Call before load_app() to limit syscalls during module loading.
 * On unsupported platforms, logs a warning and returns 0.
 *
 * Returns 0 on success, -1 on error (logged).
 */
int hl_sandbox_apply_pledge(void);

/*
 * Keep the process's memory out of core dumps and away from other processes
 * of the same user: RLIMIT_CORE 0 (soft and hard), and on Linux
 * PR_SET_DUMPABLE 0, which also makes /proc/<pid>/mem, environ and the like
 * owned by root and refuses ptrace attach. The process holds every secret
 * the app uses (secrets, DSN passwords, TLS keys, cache.key). Both runners
 * call it before phase 1 (whose pledge refuses the prctl); --allow-core-dumps
 * skips it. Children exec'd later (the command broker, the GPU compile
 * helper) are dumpable again after exec and set their own core limit.
 *
 * Returns 0 when everything applied, -1 otherwise (logged at WARN).
 */
int hl_sandbox_no_core_dumps(void);

/* Load the local time zone before a sandbox makes the zone file unreadable,
 * so log timestamps stay local time for the whole process. Called by both
 * phases and by hl_tool_sandbox_init. */
void hl_sandbox_preload_tz(void);

/* Whether standard fd @p fd (0-2) was a terminal when hl_sandbox_apply_pledge
 * probed it, before any filter: 1 / 0, or -1 before that probe. Code that runs
 * sandboxed asks this instead of isatty(): without a terminal at startup the
 * pledge carries no `tty`, and isatty's ioctl is then fatal on Linux. */
int hl_sandbox_std_tty(int fd);

/* 1 once a pledge is in force in this process (phase 1 applied on Linux /
 * OpenBSD / a cosmo APE there), else 0. The pledge grants no chown: code
 * that would make one asks this first. */
int hl_sandbox_pledged(void);

/*
 * Phase 2: full sandbox based on a resolved policy.
 *
 *   policy         - pre-resolved capability bundle (see HlSandboxPolicy)
 *   app_dir        - application directory (always unveiled read-only)
 *   db_path        - SQLite database path (always allowed rw)
 *   tls_cert_path  - TLS certificate file (unveiled read-only, may be NULL)
 *   tls_key_path   - TLS private key file (unveiled read-only, may be NULL)
 *
 * The sandbox always applies (default-deny).  The app directory is
 * always unveiled for reading (templates, static assets, source files).
 * The CA bundle gets no grant (audit 29): every outbound anchor is read
 * into memory before this runs (ca_trust.c).
 * Returns 0 on success, -1 on error (logged).
 */
int hl_sandbox_apply(const HlSandboxPolicy *policy, const char *app_dir,
                      const char *db_path,
                      const char *tls_cert_path,
                      const char *tls_key_path);

/*
 * The tool sandbox's grants, computed once. hl_tool_sandbox_init applies the
 * SAME plan to both lists - the userspace allowlist the tool bindings check
 * (the only tool sandbox on macOS, Windows and the other BSDs) and the kernel
 * unveil (OpenBSD, Linux with Landlock) - so the two cannot drift: grants
 * that reached only one of them were how a feature archive under
 * ~/.hull/feature, or a key under ~/.hull/keys, went unreadable on one host
 * family and not the other. grant[0] is always "/tmp" (the kernel probe).
 */
#define HL_TOOL_SANDBOX_MAX_GRANTS 40
#define HL_TOOL_SANDBOX_MAX_FILES  8

typedef struct {
    char *path;       /* as granted (resolved where it exists); owned */
    char  perms[8];   /* "r", "rx", "rwc", "rwcx" */
    int   optional;   /* kernel: skipped when the path does not exist */
} HlToolGrant;

typedef struct {
    HlToolGrant g[HL_TOOL_SANDBOX_MAX_GRANTS];
    int         n;
} HlToolSandboxPlan;

/*
 * Compute the plan (no side effects beyond the cache-dir mkdir that
 * hl_hull_cache_dir always does).
 *
 *   app_dir       - application source directory the caller NAMED (read);
 *                   NULL when none was. Dropped when it is "/" or the
 *                   user's home or above.
 *   output_dir    - directory written into (read-write-create): `-o`'s
 *                   directory, a named app directory, or the scaffold
 *                   target; NULL for none. Refused (-1) when it is "/" or
 *                   the user's home or above.
 *   platform_dir  - directory containing libhull_platform.a (read+exec);
 *                   dropped when it is that broad
 *   read_files    - NULL-terminated list of single FILES named on the
 *                   command line (signing keys, --platform-sig, --binary),
 *                   granted read-only each; a path that is not a regular
 *                   file is not granted. At most HL_TOOL_SANDBOX_MAX_FILES.
 *
 * The invocation directory is granted read-write-create unless it is "/" or
 * the user's home or above. Returns 0, or -1 (nothing allocated).
 */
int  hl_tool_sandbox_plan(HlToolSandboxPlan *plan,
                          const char *app_dir,
                          const char *output_dir,
                          const char *platform_dir,
                          const char *const *read_files);
void hl_tool_sandbox_plan_free(HlToolSandboxPlan *plan);

/*
 * Initialize tool-mode unveil context for `hull build` and the other tool
 * commands: compute the plan above, load it into ctx (sealed), and apply it
 * as kernel unveil on hosts that enforce one. Same arguments as the plan.
 *
 * Returns 0 on success, -1 on error.
 */
int hl_tool_sandbox_init(HlToolUnveilCtx *ctx,
                         const char *app_dir,
                         const char *output_dir,
                         const char *platform_dir,
                         const char *const *read_files);

/*
 * Is `path` (resolved) the filesystem root, or the user's home directory
 * ($HOME, else %USERPROFILE%) or one of its ancestors? Compared without
 * regard to case on a Windows host, whose filesystem ignores it. An
 * unresolvable path counts as broad.
 */
int hl_tool_path_too_broad(const char *path);


/*
 * Does THIS host have a kernel sandbox backend behind pledge()/unveil()?
 *
 * Not a compile-time fact for a Cosmopolitan build: the same APE runs on hosts
 * that enforce (Linux, OpenBSD) and hosts where both calls return 0 and do
 * nothing (Windows, macOS, the other BSDs). Exposed so `hull doctor` can report
 * the state BEFORE an app is run, rather than leaving it to a warning at
 * startup. Returns 1 when a backend is present, 0 when the C capability layer
 * is the only boundary.
 */
int hl_sandbox_kernel_available(void);

/* Fill the sandbox entries of a security posture (include/hull/posture.h)
 * from what hl_sandbox_apply actually applied: the kernel sandbox, TCP
 * bind / connect handling, Landlock scopes, MDWE (read back with
 * PR_GET_MDWE). Entries stay "not applied" before phase 2. */
struct HlPosture;
void hl_sandbox_posture(struct HlPosture *p);

/* Resolve --require-kernel-sandbox (@p flag) and HULL_REQUIRE_SANDBOX against
 * the runner's other sandbox options, before any app code loads. Required:
 * --no-sandbox and --allow-degraded-sandbox are errors, and so is a host with
 * no kernel sandbox backend. Returns 0 (and *@p out_required 0 / 1) or -1
 * after logging why the process must not start. */
int hl_sandbox_require_resolve(int flag, int no_sandbox, int allow_degraded,
                               int *out_required);

/*
 * The absolute path the kernel grant for a manifest fs.read (@p for_write 0)
 * or fs.write (1) entry covers, resolved against @p app_dir: a glob's literal
 * directory, a "dir/" grant (created if absent), a file write grant's parent
 * directory - or the file alone when that parent is app_dir itself and the
 * file exists, so one top-level grant does not make the app directory
 * writable - else the path, or its parent when absent. No component may be a
 * symlink. Exposed for tests; hl_sandbox_apply is the caller. 0, or -1 when
 * the entry is refused (absolute, "..", a symlink, too long).
 */
int hl_sandbox_resolve_grant(const char *app_dir, const char *relpath,
                             char *out_abs, size_t out_cap, int for_write);

/*
 * The process's own terminal devices (audit 25). A TUI app's macOS Seatbelt
 * profile grants /dev/tty plus ONLY these - it used to grant every
 * /dev/ttys[0-9]+ and an unrestricted file-ioctl, so a TUI app could open
 * and read / write any pty the user owns (another Terminal tab).
 *
 * hl_sandbox_tty_path_ok: 1 when @p path is "/dev/tty" followed by 1..16
 * ASCII letters / digits (e.g. /dev/ttys003), else 0.
 *
 * hl_sandbox_own_ttys: ttyname() of stdin, stdout and stderr, each kept only
 * when hl_sandbox_tty_path_ok, duplicates dropped. Returns the count (0..3).
 */
#define HL_SANDBOX_TTY_MAX       3
#define HL_SANDBOX_TTY_PATH_MAX  32
int hl_sandbox_tty_path_ok(const char *path);
int hl_sandbox_own_ttys(char out[HL_SANDBOX_TTY_MAX][HL_SANDBOX_TTY_PATH_MAX]);

/*
 * The Seatbelt regex for a resolved net.unix_socket.paths entry that holds a "*"
 * component: anchored, every regex metacharacter escaped, each "*" component
 * as "[^/.][^/]*". 1 with the regex in @p out, 0 when @p path has no
 * wildcard (grant it by literal), -1 on overflow or a byte a validated entry
 * never holds ('"', '\\', a control character).
 */
int hl_sandbox_unix_socket_regex(const char *path, char *out, size_t out_size);

/*
 * Test seam: build the macOS Seatbelt profile for @p policy (no app dir, no
 * database, no TLS files) with @p ttys as the TUI's own terminals, into
 * @p buf, and the SBPL parameters into @p params (NULL-terminated). 0, or -1
 * on overflow or on a platform without Seatbelt.
 */
int hl_sandbox_seatbelt_profile_for_test(const HlSandboxPolicy *policy,
                                         const char *const *ttys, int tty_count,
                                         char *buf, size_t buf_size,
                                         const char **params, size_t max_params);

/* Test seam: the same with @p app_dir (no database, no TLS files, no
 * terminals) - the app-directory read, the <app>/.hull deny and the internal
 * database grant (HlSandboxPolicy.internal_db_path) after it. The parameter
 * values stay valid until the next call. */
int hl_sandbox_seatbelt_app_profile_for_test(const HlSandboxPolicy *policy,
                                             const char *app_dir,
                                             char *buf, size_t buf_size,
                                             const char **params,
                                             size_t max_params);

/*
 * OR the `-d` default database into @p policy: a DSN that dials out (network
 * scheme or "$VAR" env-ref) needs outbound network. The default DSN lives in
 * the entry point's config, not the manifest, so
 * hl_sandbox_policy_from_manifest cannot see it; serve.c and the app.main
 * runner (serve_cli.c) both call this (audit 25: the runner did not, so
 * db.async / a reconnect to a `-d postgres://` database died in the sandbox).
 * NULL @p dsn (no database) is a no-op. A duckdb:// DSN also sets
 * policy->db_duckdb (audit 43).
 */
void hl_sandbox_policy_add_default_dsn(HlSandboxPolicy *policy, const char *dsn);

/*
 * The directory a DuckDB `-d` database's sidecars live in, for the Linux
 * (Landlock) grant (audit 43). DuckDB unlinks <db>.wal at every checkpoint and
 * the next commit creates it again, and it makes <db>.wal.checkpoint /
 * <db>.wal.recovery and the <db>.tmp/ spill directory on demand; Landlock
 * grants existing inodes and directory trees only, never a name that does not
 * exist yet, so the only grant that keeps those working is the database's
 * directory, read + write + create.
 *
 * Returns 0 and writes the canonical directory to @p out when that grant is
 * acceptable; 1 when it is not - the directory is `/`, $HOME or above, the app
 * directory or an ancestor of it (the app tree stays read-only), inside the
 * app's reserved .hull, or world-writable; -1 when it cannot be resolved.
 */
int hl_sandbox_duckdb_dir_grant(const char *app_dir, const char *db_path,
                                char *out, size_t out_sz);

/* Test seam: the Seatbelt profile for a policy plus app / database paths
 * (NULL off macOS: returns -1). */
int hl_sandbox_seatbelt_profile_db_for_test(const HlSandboxPolicy *policy,
                                            const char *app_dir,
                                            const char *db_path,
                                            char *buf, size_t buf_size,
                                            const char **params,
                                            size_t max_params);

/* Test seam: the Seatbelt profile for @p policy built on a scratch whose
 * state-directory path holds stale bytes (as an uninitialised one would);
 * the profile must not depend on them (audit 44). */
int hl_sandbox_seatbelt_profile_stale_scratch_for_test(const HlSandboxPolicy *policy,
                                                       char *buf, size_t buf_size,
                                                       const char **params,
                                                       size_t max_params);

#endif /* HL_SANDBOX_H */
