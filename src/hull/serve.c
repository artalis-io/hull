/*
 * serve.c - Hull's full app lifecycle: load → manifest → sandbox →
 *           module resolve → migrations → server-mode dispatch (Keel
 *           event loop) or CLI-mode dispatch (app.main).
 *
 * Split out of main.c so future HL_ENABLE_HTTP=0 builds can swap in a
 * Keel-free counterpart while leaving the subcommand dispatcher in
 * main.c untouched.
 *
 * Detects runtime from entry-point file extension (.lua → Lua,
 * .js → QuickJS). The actual server/CLI branch in
 * hl_serve_wire_and_start consults rt->vt->has_main.
 *
 * Compile-time selection:
 *   -DHL_ENABLE_JS   - include QuickJS runtime
 *   -DHL_ENABLE_LUA  - include Lua runtime
 *   Both may be defined simultaneously (default).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HL_ENABLE_JS
#include "hull/runtime/js.h"
#include "hull/shared/secret_env.h"   /* H9 */
#endif

#ifdef HL_ENABLE_LUA
#include "hull/runtime/lua.h"
#endif

/* Unconditional: hl_serve_init_logging always hands logging ownership over
 * from the CLI policy, on every runtime flavor. Must NOT sit inside a
 * runtime #ifdef - under RUNTIME=lua / HL_ENABLE_JS=0 the declaration would
 * disappear and the call become an implicit declaration (an error on GCC 14). */
#include "hull/shared/cli_log.h"
#include "hull/shared/lifecycle_stats.h"
#include "hull/shared/build_plugin.h"
#include "hull/shared/generation.h"
#include "hull/shared/app_entry.h"
#include "hull/shared/dev_session.h"   /* HL_DEV_SESSION_ENV (audit 36) */

#include "hull/utils/alloc.h"
#include "hull/app_context.h"
#include "hull/cap/body.h"
#ifdef HL_ENABLE_DB
#include "hull/cap/db_registry.h"
#include "hull/cap/db_internal.h"   /* hl_db_internal_startup (§7.2) */
#include "hull/cap/db_backend.h"    /* hl_db_backend_select (runtime default-DSN probe) */
#endif
#include "hull/shared/async_backend.h"
#include "hull/shared/log_lock.h"
#include "hull/shared/thread_affinity.h"
#include "hull/async/keel.h"
#include "hull/net_backend.h"
#include "hull/net/keel.h"
#include "hull/cacert.h"
#include "hull/cap/policy_seal.h"
#include "hull/cap/unix_sock.h"   /* net.unix_socket (hull/net/unix-socket) */
#include "hull/ca_trust.h"
#include "hull/utils/csp.h"
#include <sh_seal_arena.h>
#include "hull/utils/seal_dup.h"
#ifdef HL_ENABLE_DB
#include "hull/worker_db.h"
#include "hull/cap/db.h"
#include "hull/cap/db_budget.h"   /* hl_db_op_shutdown */
#include "hull/cap/db_duckdb.h"   /* hl_db_duckdb_set_fs_policy (mode B) */
#include "hull/migrate.h"
#endif
#include "hull/cap/audit.h"
#include "hull/cap/env.h"
#include "hull/cap/fs.h"
#include "hull/cap/fs_resolve.h"   /* hl_fs_reserve_root_path (audit 42) */
#include "sh_json.h"
#include "hull/cap/http.h"
#include "hull/cap/smtp.h"
#include "hull/cap/smtp_async.h"

#include <keel/http_client_pool.h>
#include <compress_miniz.h>
#include <decompress_miniz.h>
#include "hull/vfs.h"

#include "hull/tls_transport.h"
#include "hull/commands/dispatch.h"
#include "hull/commands/version.h"
#include "hull/agent_api.h"
#include "hull/utils/limits.h"
#include "hull/manifest.h"
#include "hull/wasm_config.h"
#include "hull/module_resolver.h"
#include "hull/utils/parse_size.h"
#include "hull/sandbox.h"
#include "hull/posture.h"
#include "hull/signature.h"
#include "hull/runtime_flags.h"
#include "hull/cap/run_watchdog.h"   /* --max-run-ms */
#include "hull/shared/main_signal.h" /* app.main's interrupt (gap 7) */
#include "hull/shared/state_dir.h"   /* the @state/ root (gap 3) */
#include "hull/shared/host.h"        /* hl_host_path_too_broad */
#include "hull/cap/vm_thread.h"     /* --vm-thread */
#ifdef HL_ENABLE_WASM
#include "hull/cap/wasm_watchdog.h"
#endif
#include "hull/static.h"
#include "hull/tool.h"
#include "hull/shared/fs_util.h"   /* hl_default_db_path_check */
#include "hull/shared/term_escape.h"   /* hl_eprintf_line (audit 34) */
#ifdef HL_ENABLE_WASM
#include "hull/cap/wasm.h"
#endif
#include "hull/cap/gpu.h"
#include "hull/cap/gpu_helper.h"
#include "hull/cap/self.h"
#include "hull/cap/exec_broker.h"
#include "hull/runtime/cache_common.h"   /* hl_runtime_cache_code_off */

#include <keel/http_cors.h>
#include <keel/http_connection.h>  /* kl_http_conn_peer_addr */
#include <keel/sockaddr.h>
#include "hull/shared/req_limit.h"  /* per-client / per-route concurrency */
#include "hull/host_match.h"        /* limits.trusted_proxies */
#include "hull/cap/conn_limit.h"     /* per-client connections + deadlines */
#include <errno.h>                   /* EAGAIN: a bounded accept call */
#include <keel/socket.h>            /* the decorating socket provider */
#include <keel/timer.h>
#include <keel/clock.h>
#include <sys/socket.h>             /* shutdown */
#include <keel/keel.h>
#include <keel/thread_pool.h>

#include "log.h"

#include <sh_arena.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <fcntl.h>     /* open (last_error.json) */
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ── Default Content-Security-Policy ───────────────────────────────── */

#define HL_DEFAULT_CSP \
    "default-src 'none'; style-src 'self'; " \
    "img-src 'self'; form-action 'self'; frame-ancestors 'none'"

/* ── Logging ───────────────────────────────────────────────────────── */

/* The record format itself is hl_log_install_line_callback's (cli_log.c),
 * shared with the app.main runner. */
static int hl_parse_log_level(const char *s) {
    if (strcmp(s, "trace") == 0) return LOG_TRACE;
    if (strcmp(s, "debug") == 0) return LOG_DEBUG;
    if (strcmp(s, "info")  == 0) return LOG_INFO;
    if (strcmp(s, "warn")  == 0) return LOG_WARN;
    if (strcmp(s, "error") == 0) return LOG_ERROR;
    if (strcmp(s, "fatal") == 0) return LOG_FATAL;
    return -1;
}

/* Bridge: routes Keel KlHttpServerLogFn through rxi/log.c with [keel] prefix.
 * `fmt` comes from Keel's logging callback API, not a literal, so
 * -Wformat-nonliteral is suppressed locally. */
static void hl_keel_log_bridge(int level, const char *fmt, va_list ap,
                                void *user_data) {
    (void)user_data;
    char buf[512];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
    vsnprintf(buf, sizeof(buf), fmt, ap);
#pragma GCC diagnostic pop
    log_log(level, "keel", 0, "[keel] %s", buf);
}

/* ── Route allocation arena (freed on shutdown) ────────────────────── */

static SHArena *route_arena;

static void *track_route_alloc(size_t size)
{
    return sh_arena_calloc(route_arena, 1, size);
}

static void free_route_allocs(HlAllocator *a)
{
    hl_arena_free(a, route_arena);
    route_arena = NULL;
}

/* ── WASM/GPU statics (persist across hull_serve calls) ────────────── */

#ifdef HL_ENABLE_WASM
static HlWasmCache wasm_cache;
static int wasm_cache_ok = 0;
#endif
/* Base-resident: the GPU context is populated from a composed feature
 * backend (or a monolithic HL_ENABLE_GPU build); unavailable otherwise. */
/* Page-allocated (hl_policy_page_alloc) so its device-allowlist span can be
 * sealed; NULL until GPU init. */
static HlGpuCtx *gpu_ctx;
static int gpu_ctx_ok = 0;

/* ── Runtime selection ──────────────────────────────────────────────── */

typedef enum {
    HL_RUNTIME_LUA = 0,
    HL_RUNTIME_JS  = 1,
} HlRuntimeType;

static HlRuntimeType detect_runtime(const char *entry_point)
{
    const char *ext = strrchr(entry_point, '.');
    if ((ext && strcmp(ext, ".js") == 0) || hl_app_entry_is_ts(entry_point))
        return HL_RUNTIME_JS;
    return HL_RUNTIME_LUA; /* default */
}

/* ── Auto-detect entry point ───────────────────────────────────────── */

/* A `hull build` binary embeds its app; the hull toolchain embeds none. */
static int embedded_app_present(void)
{
    extern const HlEntry hl_app_entries[];
    return hl_app_entry_embedded(hl_app_entries) != NULL;
}

/* Set when the working directory's entry is ambiguous (already reported). */
static int g_entry_ambiguous;

static const char *auto_detect_entry(void)
{
    /* Check embedded app entries first (hull build binaries) */
    extern const HlEntry hl_app_entries[];
    const char *embedded = hl_app_entry_embedded(hl_app_entries);
    if (embedded)
        return embedded;

    /* Filesystem fallback (development mode) */
#ifdef HL_ENABLE_JS
    /* A TypeScript entry, refused beside another entry (shared/
     * app_entry.h). */
    static char ts_entry[64];
    char ts_err[512];
    int ts = hl_app_entry_ts(NULL, ts_entry, sizeof ts_entry, ts_err,
                             sizeof ts_err);
    if (ts < 0) {
        hl_eprintf_line("hull: %s", ts_err);
        g_entry_ambiguous = 1;
        return NULL;
    }
    if (ts > 0)
        return ts_entry + 2;   /* "./app.ts" -> "app.ts" */
    FILE *f = fopen("app.js", "r");
    if (f) { fclose(f); return "app.js"; }
#endif
#ifdef HL_ENABLE_LUA
    FILE *f2 = fopen("app.lua", "r");
    if (f2) { fclose(f2); return "app.lua"; }
#endif

    return NULL;
}

/* ── Usage ──────────────────────────────────────────────────────────── */

static void usage(const char *prog)
{
    fprintf(stderr, "Usage: %s [options] <app.js|app.ts|app.lua>\n"
            "\n"
            "Options:\n"
            "  -p PORT              Listen port (default: 3000)\n"
            "  -b ADDR              Bind address (default: 127.0.0.1)\n"
            "  -d FILE              SQLite database file (default: data.db)\n"
            "  -m SIZE              Runtime heap limit (default: 64m)\n"
            "  -M SIZE              Process memory limit (default: unlimited)\n"
            "  -s SIZE              JS stack size limit (default: 1m)\n"
            "  -l LEVEL             Log level: trace|debug|info|warn|error|fatal (default: info)\n"
            "  --tls-cert PATH      TLS certificate file (PEM)\n"
            "  --tls-key PATH       TLS private key file (PEM)\n"
            "  --verify-sig PUBKEY  Verify app signature before startup\n"
            "  --no-verify-platform Skip gethull platform-sig check (v0.1.3+; for\n"
            "                       dev hulls or forks signing with their own key)\n"
            "  --drain-timeout MS   Graceful shutdown drain timeout (default: 5000)\n"
            "  --interrupt-grace-ms MS  How long app.main may go on after SIGINT /\n"
            "                       SIGTERM before the process exits 128+signal\n"
            "                       (default: 5000)\n"
            "  --no-migrate         Skip auto-run migrations on startup\n"
            "  --no-ca-bundle       Skip TLS certificate verification (dev mode)\n"
            "  --ca-bundle PATH     Use custom CA bundle (overrides system + embedded)\n"
            "  --max-instructions N Set runtime instruction limit per request (default: 100m)\n"
            "  --max-run-ms MS      Wall-clock limit per uninterrupted script run (default:\n"
            "                       60000; app.main 600000; 0 = none; env HULL_MAX_RUN_MS)\n"
            "  --vm-thread          Run handlers on a VM thread of their own: a run stuck\n"
            "                       in a native call past its deadline is answered 503\n"
            "                       and the server keeps answering (manifest\n"
            "                       limits.vm_thread; default off)\n"
            "  --vm-thread-grace-ms MS    Wait past a run's deadline before abandoning it\n"
            "                       (default: 1000)\n"
            "  --vm-thread-ceiling-ms MS  Exit (status 75) when an abandoned run is still\n"
            "                       stuck after this long (default: 60000; 0 = never)\n"
            "  --audit              Enable capability audit logging (JSON to stderr)\n"
            "  --max-connections N  Max concurrent connections (default: 256)\n"
            "  --max-requests-per-ip N\n"
            "                       Requests in flight per client address (default:\n"
            "                       manifest limits.per_ip_concurrency, else half of\n"
            "                       --max-connections; 0 = no cap)\n"
            "  --max-connections-per-ip N\n"
            "                       Open connections per client address, idle and\n"
            "                       WebSocket ones included (default: manifest\n"
            "                       limits.per_ip_connections, else half of\n"
            "                       --max-connections; 0 = no cap)\n"
            "  --header-timeout MS  Time a connection has to send a whole request head\n"
            "                       (default: 10000; 0 = none)\n"
            "  --keepalive-timeout MS  Idle time before a keep-alive connection is\n"
            "                       closed (default: 5000; 0 = none)\n"
            "  --body-max-size SIZE Max request body size (default: 1m)\n"
            "  --read-timeout MS    Read timeout in milliseconds (default: 30000)\n"
            "  --workers N          Thread pool worker count (default: 4)\n"
            "  --queue-capacity N   Thread pool queue capacity (default: 64)\n"
            "  --no-compress        Disable response compression\n"
            "  --allow-degraded-sandbox\n"
            "                       Allow seccomp + capability enforcement when Linux\n"
            "                       Landlock filesystem confinement is unavailable\n"
            "  --allow-core-dumps   Keep core dumps and debugger attach (the process\n"
            "                       memory holds the app's secrets; debug only)\n"
            "  --require-kernel-sandbox\n"
            "                       Refuse to start unless a kernel sandbox applies\n"
            "                       with nothing DEGRADED (or HULL_REQUIRE_SANDBOX=1)\n"
            "  --no-sandbox         Disable kernel sandbox (dev/debug only)\n"
            "\n", prog);
    /* Two strings: one literal would pass the 4095 bytes C11 guarantees. */
    fputs("WASM compute options:\n"
            "  --wasm-heap SIZE     WASM instance heap ceiling (default: 2m, max: ~4g)\n"
            "  --wasm-stack SIZE    WASM stack size ceiling (default: 64k, max: 8m)\n"
            "  --wasm-gas N         WASM instruction gas ceiling (default: 10m, max: 100b)\n"
            "  --wasm-timeout-ms N  WASM wall-clock ceiling per call (default: 10000, max: 3600000)\n"
            "  --wasm-max-input SIZE  Max compute input size (default: 1m, max: 256m)\n"
            "  --wasm-max-output SIZE Max compute output size (default: 1m, max: 256m)\n"
            "\n"
            "GPU compute options:\n"
            "  --gpu-device N       Default GPU device index (default: 0)\n"
            "\n"
            "  -h                   Show this help\n"
            "\n"
            "Subcommands:\n"
            "  keygen [prefix]      Generate Ed25519 keypair\n"
            "  build [options] dir  Build standalone binary\n"
            "  verify [dir]         Verify hull.sig signature\n"
            "  inspect [dir]        Display app capabilities\n"
            "  manifest [dir]       Extract app manifest\n"
            "  test [options] dir   Run app tests\n"
            "  new <name>           Scaffold new project\n"
            "  dev [app] [options]  Hot-reload development server\n"
            "  migrate [subcommand] Run/status/create SQL migrations\n"
            "  eject [dir] [-o out] Export standalone Makefile project\n"
            "\n"
            "SIZE accepts optional suffix: k (KB), m (MB), g (GB).\n"
            "\n"
            "Help:\n"
            "  hull --help / hull help    Full subcommand reference\n"
            "  hull --version             Print version and exit\n"
            "\n"
            "AI agents: bootstrap with\n"
            "  hull agent context --task=orientation --level=minimal\n",
            stderr);
}

/* ── Server configuration (parsed from CLI + env) ──────────────────── */

typedef struct {
    int port;
    const char *bind_addr;
    const char *db_path;
    int         db_path_is_default;   /* no -d: HL_DEFAULT_DB_PATH, resolved in phase 2 */
    const char *entry_point;
    const char *verify_sig_path;
    const char *tls_cert_path;
    const char *tls_key_path;
    long heap_limit;
    long stack_limit;
    long mem_limit;
    long instruction_limit;
    long wasm_heap, wasm_stack, wasm_max_input, wasm_max_output;
    long long wasm_gas;
    long long wasm_timeout_ms;
    int gpu_device;
    int log_level;
    int no_migrate;
    int keep_internal;   /* --keep-internal-in-app-db */
    int no_sandbox;
    int allow_degraded_sandbox;
    int allow_core_dumps;       /* --allow-core-dumps (a downgrade) */
    int require_sandbox;        /* --require-kernel-sandbox / HULL_REQUIRE_SANDBOX */
    const char *security_profile; /* --security-profile (NULL: HULL_SECURITY_PROFILE) */
    int security_receipt_fd;    /* --security-receipt-fd, -1 = none */
    int no_db;
    int no_compress;
    int no_verify_platform;  /* skip gethull platform-sig check on --verify-sig */
    int skip_ca_bundle;
    const char *ca_bundle_override; /* --ca-bundle=PATH */
    int agent_mode;
    /* The `hull dev --agent` session key (HL_DEV_SESSION_ENV, 64 hex), or
     * "": the MAC on .hull/last_error.json, so `hull agent errors` can tell a
     * record this session wrote from one a repo shipped or the app wrote
     * (audit 36 / 37). Held only here - never in the environment, a file or
     * a VM - and zeroed once the app has loaded. */
    char dev_session[65];
    int agent_api_mode;
    int drain_timeout;
    int interrupt_grace_ms;   /* --interrupt-grace-ms (shared/main_signal.h) */
    int max_connections;
    long max_req_per_ip;      /* --max-requests-per-ip; -1 = not given */
    long max_conn_per_ip;     /* --max-connections-per-ip; -1 = not given */
    long header_timeout;      /* --header-timeout MS; -1 = not given */
    long keepalive_timeout;   /* --keepalive-timeout MS; -1 = not given */
    long body_max_size;
    int read_timeout;
    int num_workers;
    int queue_capacity;
    /* --vm-thread (cap/vm_thread.h): 1 on the command line; the manifest's
     * limits.vm_thread turns it on too. Grace / ceiling: -1 = not given
     * (the manifest's, else the defaults). */
    int vm_thread;
    int64_t vm_thread_grace_ms;
    int64_t vm_thread_ceiling_ms;

    /* CLI mode (app.main): everything after `--` on the command line is
     * passed to main as ctx.args. Borrows pointers from argv; lifetime
     * matches the original argv (hl_parse_serve_args copies neither). */
    char **app_args;
    int    app_argc;
} HlServeConfig;

/* No SQLite default path on a build without SQLite: a postgres-only binary with
 * no -d runs DB-less (like a compute-only build) instead of failing to open a
 * SQLite file it can't. An explicit postgres:// -d or manifest.databases still
 * works; an explicit SQLite -d correctly errors at open. */
/* The default persistent DB file. NOT applied at compile time: this serve.o may
 * be the composed keel-feature copy (compiled HL_ENABLE_SQLITE=on) linked onto a
 * SQLite-LESS base, so a compile-time default would try to open a SQLite file
 * with no backend. The config default is NULL; the default is resolved at
 * RUNTIME against the actually-available backends (see hl_serve_init_state). */
#define HL_DEFAULT_DB_PATH "data.db"

#define HL_SERVE_CONFIG_DEFAULT { \
    .port = HL_DEFAULT_PORT, \
    .bind_addr = "127.0.0.1", \
    .db_path = NULL, \
    .gpu_device = -1, \
    .log_level = LOG_INFO, \
    .drain_timeout = HL_DEFAULT_DRAIN_TIMEOUT_MS, \
    .interrupt_grace_ms = HL_DEFAULT_DRAIN_TIMEOUT_MS, \
    .vm_thread_grace_ms = -1, \
    .vm_thread_ceiling_ms = -1, \
    .max_req_per_ip = -1, \
    .max_conn_per_ip = -1, \
    .header_timeout = -1, \
    .keepalive_timeout = -1, \
    .security_receipt_fd = -1, \
}

/* ── Argument parsing ──────────────────────────────────────────────── */

static int hl_parse_serve_args(int argc, char **argv, HlServeConfig *cfg)
{
    for (int i = 1; i < argc; i++) {
        /* --hull-<name> and the built-binary rule: include/hull/runtime_flags.h */
        int prefixed = hl_runtime_flag_unprefix(&argv[i]);
        if (prefixed < 0 ||
            hl_runtime_flag_check(argv[i], prefixed, embedded_app_present(),
                                  HL_RF_SERVE) != 0)
            return -1;
        /* An option the table does not give this runner is not Hull's: no
         * branch below may take it, so what the server parses and what it
         * reserves in a built binary cannot drift apart. */
        if (argv[i][0] == '-' && strcmp(argv[i], "--") != 0 &&
            !hl_runtime_flag_takes(argv[i], HL_RF_SERVE))
            goto not_ours;
        if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            char *end;
            long p = strtol(argv[++i], &end, 10);
            if (*end != '\0' || p < 1 || p > 65535) {
                fprintf(stderr, "hull: invalid port: %s\n", argv[i]);
                return -1;
            }
            cfg->port = (int)p;
        } else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) {
            cfg->bind_addr = argv[++i];
        } else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            cfg->db_path = argv[++i];
        } else if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) {
            cfg->heap_limit = hl_parse_size(argv[++i]);
            if (cfg->heap_limit <= 0) {
                fprintf(stderr, "hull: invalid heap size: %s\n", argv[i]);
                return -1;
            }
        } else if (strcmp(argv[i], "-M") == 0 && i + 1 < argc) {
            cfg->mem_limit = hl_parse_size(argv[++i]);
            if (cfg->mem_limit <= 0) {
                fprintf(stderr, "hull: invalid memory limit: %s\n", argv[i]);
                return -1;
            }
        } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            cfg->stack_limit = hl_parse_size(argv[++i]);
            if (cfg->stack_limit <= 0) {
                fprintf(stderr, "hull: invalid stack size: %s\n", argv[i]);
                return -1;
            }
        } else if (strcmp(argv[i], "-l") == 0 && i + 1 < argc) {
            cfg->log_level = hl_parse_log_level(argv[++i]);
            if (cfg->log_level < 0) {
                fprintf(stderr, "hull: invalid log level: %s\n", argv[i]);
                return -1;
            }
        } else if (strcmp(argv[i], "--tls-cert") == 0 && i + 1 < argc) {
            cfg->tls_cert_path = argv[++i];
        } else if (strcmp(argv[i], "--tls-key") == 0 && i + 1 < argc) {
            cfg->tls_key_path = argv[++i];
        } else if (strcmp(argv[i], "--verify-sig") == 0 && i + 1 < argc) {
            cfg->verify_sig_path = argv[++i];
        } else if (strcmp(argv[i], "--no-migrate") == 0) {
            cfg->no_migrate = 1;
        } else if (strcmp(argv[i], "--keep-internal-in-app-db") == 0) {
            cfg->keep_internal = 1;
        } else if (strcmp(argv[i], "--no-sandbox") == 0) {
            cfg->no_sandbox = 1;
        } else if (strcmp(argv[i], "--allow-degraded-sandbox") == 0) {
            cfg->allow_degraded_sandbox = 1;
        } else if (strcmp(argv[i], "--allow-core-dumps") == 0) {
            cfg->allow_core_dumps = 1;
        } else if (strcmp(argv[i], "--require-kernel-sandbox") == 0) {
            cfg->require_sandbox = 1;
        } else if (strcmp(argv[i], "--security-profile") == 0 && i + 1 < argc) {
            cfg->security_profile = argv[++i];
        } else if (strcmp(argv[i], "--security-receipt-fd") == 0 && i + 1 < argc) {
            if (hl_posture_receipt_fd_parse(argv[++i], &cfg->security_receipt_fd) != 0)
                return -1;
        } else if (strcmp(argv[i], "--no-verify-platform") == 0) {
            cfg->no_verify_platform = 1;
        } else if (strcmp(argv[i], "--no-db") == 0) {
            cfg->no_db = 1;
        } else if (strcmp(argv[i], "--no-compress") == 0) {
            cfg->no_compress = 1;
        } else if (strcmp(argv[i], "--no-ca-bundle") == 0 ||
                   strcmp(argv[i], "--skip-ca-bundle") == 0) {
            /* --skip-ca-bundle accepted as deprecated alias (one cycle) */
            cfg->skip_ca_bundle = 1;
        } else if (strcmp(argv[i], "--ca-bundle") == 0 && i + 1 < argc) {
            cfg->ca_bundle_override = argv[++i];
        } else if (strncmp(argv[i], "--ca-bundle=", 12) == 0) {
            cfg->ca_bundle_override = argv[i] + 12;
        } else if (strcmp(argv[i], "--agent") == 0) {
            cfg->agent_mode = 1;
        } else if (strcmp(argv[i], "--agent-api") == 0) {
            cfg->agent_api_mode = 1;
        } else if (strcmp(argv[i], "--audit") == 0) {
            hl_audit_enabled = 1;
        } else if (strcmp(argv[i], "--max-instructions") == 0 && i + 1 < argc) {
            char *end;
            cfg->instruction_limit = strtol(argv[++i], &end, 10);
            if (*end != '\0' || cfg->instruction_limit < 0) {
                fprintf(stderr, "hull: invalid instruction limit: %s\n", argv[i]);
                return -1;
            }
        } else if (strcmp(argv[i], "--max-run-ms") == 0 && i + 1 < argc) {
            /* The run watchdog's wall-clock deadline (cap/run_watchdog.h). */
            int64_t ms;
            if (hl_run_watchdog_parse_ms(argv[++i], &ms) != 0) {
                fprintf(stderr, "hull: invalid max-run-ms: %s\n", argv[i]);
                return -1;
            }
            hl_run_watchdog_configure(ms);
        } else if (strcmp(argv[i], "--interrupt-grace-ms") == 0 && i + 1 < argc) {
            /* How long app.main may go on after SIGINT / SIGTERM
             * (shared/main_signal.h). */
            if (hl_main_signal_parse_ms(argv[++i], &cfg->interrupt_grace_ms) != 0) {
                fprintf(stderr, "hull: invalid interrupt-grace-ms: %s\n", argv[i]);
                return -1;
            }
        } else if (strcmp(argv[i], "--vm-thread") == 0) {
            cfg->vm_thread = 1;
        } else if ((strcmp(argv[i], "--vm-thread-grace-ms") == 0 ||
                    strcmp(argv[i], "--vm-thread-ceiling-ms") == 0) &&
                   i + 1 < argc) {
            /* Milliseconds, parsed as --max-run-ms is (clamped to 24 h). */
            int grace = argv[i][12] == 'g';
            int64_t ms;
            if (hl_run_watchdog_parse_ms(argv[++i], &ms) != 0) {
                fprintf(stderr, "hull: invalid %s: %s\n",
                        grace ? "vm-thread-grace-ms" : "vm-thread-ceiling-ms",
                        argv[i]);
                return -1;
            }
            if (grace) cfg->vm_thread_grace_ms = ms;
            else       cfg->vm_thread_ceiling_ms = ms;
        } else if (strcmp(argv[i], "--max-connections") == 0 && i + 1 < argc) {
            char *end;
            long v = strtol(argv[++i], &end, 10);
            if (*end != '\0' || v < 1 || v > 100000) {
                fprintf(stderr, "hull: invalid max-connections: %s\n", argv[i]);
                return -1;
            }
            cfg->max_connections = (int)v;
        } else if (strcmp(argv[i], "--max-requests-per-ip") == 0 && i + 1 < argc) {
            char *end;
            long v = strtol(argv[++i], &end, 10);
            if (*end != '\0' || v < 0 || v > (long)HL_REQ_PER_IP_CEIL) {
                fprintf(stderr, "hull: invalid max-requests-per-ip: %s\n", argv[i]);
                return -1;
            }
            cfg->max_req_per_ip = v;
        } else if (strcmp(argv[i], "--max-connections-per-ip") == 0 && i + 1 < argc) {
            char *end;
            long v = strtol(argv[++i], &end, 10);
            if (*end != '\0' || v < 0 || v > (long)HL_REQ_PER_IP_CEIL) {
                fprintf(stderr, "hull: invalid max-connections-per-ip: %s\n", argv[i]);
                return -1;
            }
            cfg->max_conn_per_ip = v;
        } else if ((strcmp(argv[i], "--header-timeout") == 0 ||
                    strcmp(argv[i], "--keepalive-timeout") == 0) && i + 1 < argc) {
            int hdr = argv[i][2] == 'h';
            char *end;
            long v = strtol(argv[++i], &end, 10);
            if (*end != '\0' || v < 0 || v > (long)HL_CONN_TIMEOUT_CEIL_MS) {
                fprintf(stderr, "hull: invalid %s: %s\n",
                        hdr ? "header-timeout" : "keepalive-timeout", argv[i]);
                return -1;
            }
            if (hdr) cfg->header_timeout = v;
            else     cfg->keepalive_timeout = v;
        } else if (strcmp(argv[i], "--body-max-size") == 0 && i + 1 < argc) {
            cfg->body_max_size = hl_parse_size(argv[++i]);
            if (cfg->body_max_size <= 0) {
                fprintf(stderr, "hull: invalid body-max-size: %s\n", argv[i]);
                return -1;
            }
        } else if (strcmp(argv[i], "--read-timeout") == 0 && i + 1 < argc) {
            char *end;
            long v = strtol(argv[++i], &end, 10);
            if (*end != '\0' || v < 0 || v > 600000) {
                fprintf(stderr, "hull: invalid read-timeout: %s\n", argv[i]);
                return -1;
            }
            cfg->read_timeout = (int)v;
        } else if (strcmp(argv[i], "--workers") == 0 && i + 1 < argc) {
            char *end;
            long v = strtol(argv[++i], &end, 10);
            if (*end != '\0' || v < 1 || v > 128) {
                fprintf(stderr, "hull: invalid workers: %s\n", argv[i]);
                return -1;
            }
            cfg->num_workers = (int)v;
        } else if (strcmp(argv[i], "--queue-capacity") == 0 && i + 1 < argc) {
            char *end;
            long v = strtol(argv[++i], &end, 10);
            if (*end != '\0' || v < 1 || v > 10000) {
                fprintf(stderr, "hull: invalid queue-capacity: %s\n", argv[i]);
                return -1;
            }
            cfg->queue_capacity = (int)v;
        } else if (strcmp(argv[i], "--drain-timeout") == 0 && i + 1 < argc) {
            char *end;
            long dt = strtol(argv[++i], &end, 10);
            if (*end != '\0' || dt < 0 || dt > 300000) {
                fprintf(stderr, "hull: invalid drain timeout: %s\n", argv[i]);
                return -1;
            }
            cfg->drain_timeout = (int)dt;
        } else if (strcmp(argv[i], "--wasm-heap") == 0 && i + 1 < argc) {
            /* L1: validate hl_parse_size; previously a typo like "128MB"
             * silently set wasm_heap=-1 and was then masked by a
             * downstream `> 0` check that printed nothing. */
            long v = hl_parse_size(argv[++i]);
            if (v <= 0) {
                fprintf(stderr, "hull: invalid --wasm-heap: %s\n", argv[i]);
                return -1;
            }
            cfg->wasm_heap = v;
        } else if (strcmp(argv[i], "--wasm-stack") == 0 && i + 1 < argc) {
            long v = hl_parse_size(argv[++i]);
            if (v <= 0) {
                fprintf(stderr, "hull: invalid --wasm-stack: %s\n", argv[i]);
                return -1;
            }
            cfg->wasm_stack = v;
        } else if (strcmp(argv[i], "--wasm-gas") == 0 && i + 1 < argc) {
            char *end;
            long long v = strtoll(argv[++i], &end, 10);
            if (*end != '\0' || v <= 0) {
                fprintf(stderr, "hull: invalid --wasm-gas: %s\n", argv[i]);
                return -1;
            }
            cfg->wasm_gas = v;
        } else if (strcmp(argv[i], "--wasm-timeout-ms") == 0 && i + 1 < argc) {
            char *end;
            long long v = strtoll(argv[++i], &end, 10);
            if (*end != '\0' || v <= 0) {
                fprintf(stderr, "hull: invalid --wasm-timeout-ms: %s\n", argv[i]);
                return -1;
            }
            cfg->wasm_timeout_ms = v;
        } else if (strcmp(argv[i], "--wasm-max-input") == 0 && i + 1 < argc) {
            long v = hl_parse_size(argv[++i]);
            if (v <= 0) {
                fprintf(stderr, "hull: invalid --wasm-max-input: %s\n", argv[i]);
                return -1;
            }
            cfg->wasm_max_input = v;
        } else if (strcmp(argv[i], "--wasm-max-output") == 0 && i + 1 < argc) {
            long v = hl_parse_size(argv[++i]);
            if (v <= 0) {
                fprintf(stderr, "hull: invalid --wasm-max-output: %s\n", argv[i]);
                return -1;
            }
            cfg->wasm_max_output = v;
        } else if (strcmp(argv[i], "--gpu-device") == 0 && i + 1 < argc) {
            char *end;
            long v = strtol(argv[++i], &end, 10);
            if (*end != '\0' || v < 0 || v > 15) {
                fprintf(stderr, "hull: invalid gpu-device: %s\n", argv[i]);
                return -1;
            }
            cfg->gpu_device = (int)v;
        } else if (!embedded_app_present() &&
                   (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)) {
            /* Under hull only: a built binary's app owns its --help, and it
             * reaches it below as an option Hull does not take. */
            usage(argv[0]);
            return 1; /* signal help shown, exit 0 */
        } else if (!embedded_app_present() &&
                   strcmp(argv[i], "--verbose") == 0) {
            /* The dispatcher's global flag; here it also shows Hull's DEBUG
             * step notes (sandbox applied, manifest counts, app.main). */
            cfg->log_level = LOG_DEBUG;
        } else if (!embedded_app_present() &&
                   (strcmp(argv[i], "--json") == 0 ||
                    strncmp(argv[i], "--app-dir=", 10) == 0)) {
            /* Global flags: the command dispatcher reads them, then hands
             * this parser the same argv. Nothing to do here. A built binary
             * has no dispatcher, so there they are the app's. */
        } else if (!embedded_app_present() &&
                   strcmp(argv[i], "--app-dir") == 0 && i + 1 < argc) {
            i++;   /* its value is not an entry point */
        } else if (strcmp(argv[i], "--") == 0) {
            /* Everything past `--` is app argv (CLI mode). */
            cfg->app_args = &argv[i + 1];
            cfg->app_argc = argc - i - 1;
            break;
        } else if (argv[i][0] != '-') {
            if (embedded_app_present()) {
                /* A built binary takes no entry argument: this word and
                 * everything after it are the app's (`./app world`), as if
                 * they followed `--`. It used to be taken as an entry path,
                 * so a built CLI tool failed on its first argument. */
                cfg->app_args = &argv[i];
                cfg->app_argc = argc - i;
                break;
            }
            if (cfg->entry_point) {
                /* Each bare word used to REPLACE the entry, so
                 * `hull app.lua world` tried to load "world" and failed with
                 * no reason given. */
                fprintf(stderr,
                    "hull: unexpected argument '%s' - arguments for the app "
                    "go after --:\n  hull %s -- %s\n",
                    argv[i], cfg->entry_point, argv[i]);
                return -1;
            }
            cfg->entry_point = argv[i];
        } else {
            goto not_ours;
        }
        continue;
    not_ours:
        if (prefixed)
            return hl_runtime_flag_unknown(argv[i]);
        if (embedded_app_present()) {
            /* An option Hull does not take starts the app's arguments, as a
             * bare word does: `./tool --help` reaches the tool. */
            cfg->app_args = &argv[i];
            cfg->app_argc = argc - i;
            break;
        }
        /* It used to be skipped without a word, so a misspelt option
         * (--no-sandbx) or one missing its value (a trailing -p) did nothing
         * and said nothing. */
        fprintf(stderr,
            "hull: unknown option '%s' (or it needs a value) - see "
            "`hull --help`; options for the app go after --:\n"
            "  hull %s -- %s\n",
            argv[i], cfg->entry_point ? cfg->entry_point : "app.lua",
            argv[i]);
        return -1;
    }

    /* Check HULL_AUDIT env var */
    {
        const char *audit_env = getenv("HULL_AUDIT");
        if (audit_env && strcmp(audit_env, "1") == 0)
            hl_audit_enabled = 1;
    }

    /* Check HULL_MAX_INSTRUCTIONS env var */
    if (cfg->instruction_limit == 0) {
        const char *il_env = getenv("HULL_MAX_INSTRUCTIONS");
        if (il_env) {
            char *end;
            long val = strtol(il_env, &end, 10);
            if (*end == '\0' && val >= 0)
                cfg->instruction_limit = val;
        }
    }

    return 0;
}

/* ── Manifest processing ──────────────────────────────────────────── */

/* Gated as a WHOLE: the only call site (hl_serve_wire_caps) is itself inside
 * `#ifdef HL_ENABLE_WASM`, so on a WASM-less build the definition must ALSO be
 * compiled out - otherwise it is defined-but-unused (-Werror=unused-function).
 * Surfaced by the nightly rare-configs job (HL_ENABLE_WASM=0), a combo the normal
 * CI matrix does not build. */
#ifdef HL_ENABLE_WASM
static void hl_resolve_wasm_config(HlRuntime *rt, const HlManifest *manifest,
                                    const HlServeConfig *cfg)
{
    /* The shared resolver (include/hull/wasm_config.h): the app.main runner
     * and the app context apply the same ceilings. */
    HlWasmCliLimits cli = {
        .heap       = cfg->wasm_heap,
        .stack      = cfg->wasm_stack,
        .gas        = cfg->wasm_gas,
        .timeout_ms = cfg->wasm_timeout_ms,
        .max_input  = cfg->wasm_max_input,
        .max_output = cfg->wasm_max_output,
    };
    hl_wasm_config_resolve(rt, manifest, &cli);
}
#endif

/* ── Server state (persists for server lifetime) ──────────────────── */

typedef struct {
    /* Configuration (parsed from CLI + env) */
    HlServeConfig        cfg;

    /* Entry point resolution */
    const char          *entry_point;  /* may alias entry_abs or argv string */
    char                 entry_abs[4096];
    char                 app_dir[4096];
    char                 default_db[4096 + 16];   /* <app_dir>/data.db */

    /* Runtime type (detected from extension) */
    HlRuntimeType        runtime;

    /* Logging + allocator (must outlive everything) */
    HlAllocator          alloc;
    KlAllocator          kl_alloc;

    /* Core app context (VFS + DB + runtime) - replaces individual
     * app_vfs, platform_vfs, db, stmt_cache, rt_storage, rt fields */
    HlAppContext        *app;

    /* Server + TLS */
    KlHttpServer             server;
    KlTlsConfig          server_tls_config;
    KlTlsCtx            *server_tls_ctx;

    /* Backend wrap around server.ev. Created in init_infra (so the
     * thread pool can go through the backend vtable), borrowed by the
     * runtime via rt->async_ctx, unwrapped in cleanup. */
    HlAsyncBackendCtx   *async_ctx;

    /* HlNetBackend wrap around the KlHttpServer. Created in init_server
     * (server must exist first), lent to rt->net_ctx in wire_caps,
     * unwrapped in teardown. Lets vtable consumers route async-op
     * suspend/complete through the backend instead of touching
     * Keel directly. */
    HlNetBackendCtx     *net_ctx;

    /* Infrastructure (thread pool, client pool, compression) */
    HlAsyncBackendPool  *thread_pool;
    KlHttpClientPool         client_pool;
    int                  cpool_ok;
    KlCompressCtx       *comp_ctx;
    KlCompressConfig     compress_cfg;
    KlDecompressConfig   decompress_cfg;

    /* Manifest + wired capability configs */
    HlManifest           manifest;
    /* Page-backed RO storage for the sealed manifest's strings. The
     * manifest itself stays as an embedded value above (no pointer
     * indirection through HlRuntime / cap-config consumers required);
     * after hl_manifest_seal(), every const char * inside `manifest`
     * points into this arena, and the arena is mprotect()'d RO. The
     * attacker we're defending against has a heap memory-write bug
     * and is trying to expand fs.write / hosts / env allowlists
     * post-boot; sealing turns that into SIGSEGV.
     *
     * Sized for the bounded manifest fields (HL_MANIFEST_MAX_PATHS +
     * MODULES + HOSTS times reasonable path lengths) plus headroom;
     * one page (4 KiB) is enough today, we round up to a few for
     * future-proofing without measurable cost (~unused mmap pages
     * never get faulted in). */
    ShSealArena          seal_arena;
    int                  manifest_sealed; /* 1 after successful seal */
    /* The sealed copy of the manifest STRUCT (in seal_arena): its pointer
     * arrays and counts are the allowlists, so every lasting pointer into the
     * manifest (cap configs, kv / ssh policy, the db registry) points here.
     * `manifest` above is the pre-seal working value, read only while wiring. */
    const HlManifest    *policy;
    /* The cap configs the runtime reads per call, sealed at the end of
     * wire_caps (policy_seal.h). */
    ShSealArena          cfg_arena;
    int                  cfg_sealed;
    HlResolvedModuleSet  module_set; /* frozen after resolver; consulted by gating */
    HlFsConfig           fs_cfg_storage;
    HlFsPolicy           fs_policy_storage; /* compiled fs authorization policy */
    /* The app's per-user state directory (shared/state_dir.h), resolved from
     * manifest state.name before the fs policy compiles and the sandbox
     * applies; "" = none declared. */
    char                 state_dir[PATH_MAX];
    HlEnvConfig          env_cfg_storage;
    HlHttpConfig         http_cfg_storage;
    /* net.unix_socket.paths, resolved (cap/unix_sock.h); rt->unix_sockets points
     * here until the cap configs are sealed. */
    HlUnixSockSet        unix_sock_storage;
    HlSmtpConfig         smtp_cfg_storage;
    HlSmtpServerCtx      smtp_async_storage;   /* model-2 async SMTP ctx */
    int                  smtp_async_ok;        /* 1 once the registry is initialised */
    KlTlsConfig          client_tls_config;
    KlTlsCtx            *client_tls_ctx;
    /* What the runtime is handed: a borrowed view of client_tls_config, so
     * every outbound consumer shares the one resolved trust anchor. */
    HlClientTls          client_tls;
    /* CORS config - allocated INSIDE the seal arena (RO after seal)
     * so the origin allowlist a heap-write primitive could otherwise
     * mutate is mprotect-locked.  NULL when the manifest doesn't
     * declare a cors section. */
    KlHttpCorsConfig        *cors_cfg;

    /* Agent API context */
    HlAgentApiCtx        agent_api_ctx;

    /* Request concurrency (audit convergence §6.4, hull/shared/req_limit.h):
     * per client address and per route, admitted by hl_serve_conc_mw and
     * released by the access-log hook. */
    HlReqLimiter         req_limiter;
    int                  req_limiter_on;

    /* Open connections per client and the header / idle deadlines
     * (hull/cap/conn_limit.h), kept by a socket provider decorating Keel's
     * own (hl_serve_conn_*): installed at server init, active once the
     * manifest is known (hl_serve_wire_conn_limit). */
    HlConnLimit          conn_limit;
    int                  conn_limit_on;
    KlSocketProvider     conn_provider;
    KlSocketOps          conn_ops;
    int64_t              conn_sweep_timer;   /* -1 = none */

    /* Init flags for cleanup ordering */
    int                  server_init;  /* kl_http_server_init succeeded */
    /* The listener Hull bound before phase 2 (#1226), handed to Keel as an
     * adopted listen_fd; Keel owns it once kl_http_server_run was entered. */
    KlSocketHandle       prebound_fd;
    int                  prebound;     /* prebound_fd is set */
    int                  run_entered;  /* kl_http_server_run was called */
    int                  app_loaded;   /* rt->vt->load_app() succeeded */
    int                  manifest_extracted; /* extract_manifest called */

    /* CLI mode (app.main) state */
    int                  app_main_only;  /* 1 = app registered main + no
                                          *     server handlers; serve loop
                                          *     is skipped and the process
                                          *     exits with cli_exit_code. */
    int                  cli_exit_code; /* main's return value (0..255) */
    int                  main_signal;   /* SIGINT / SIGTERM that arrived
                                         * while main ran, else 0 */

    /* --vm-thread (cap/vm_thread.h): NULL when off. */
    HlVmThread          *vm_thread;

    /* The security posture (posture.h, M3): prepared before phase 2,
     * observed and admitted after it. */
    HlSecurityProfile    profile;
    HlPosture            posture;
} HlServerState;

/* ── Phase functions ─────────────────────────────────────────────────
 *
 * Each phase receives HlServerState *s and returns 0 on success, -1 on
 * error (or a positive value for special cases like help).  The phases
 * must run in the order listed - later phases depend on earlier ones.
 *
 * Ordering constraints documented at each phase.
 * ─────────────────────────────────────────────────────────────────── */

/* Phase 1: Parse CLI args into s->cfg.
 * Returns 0 on success, -1 on parse error, 1 if help was shown. */
static int hl_serve_parse_args(HlServerState *s, int argc, char **argv)
{
    s->cfg = (HlServeConfig)HL_SERVE_CONFIG_DEFAULT;
    int rc = hl_parse_serve_args(argc, argv, &s->cfg);
    if (rc != 0) return rc;
    /* The security profile (M3): `hardened` contradicts the downgrade flags
     * and requires the kernel sandbox, checked with it below. */
    if (hl_security_profile_resolve(s->cfg.security_profile, &s->profile) != 0 ||
        hl_security_profile_check(s->profile, s->cfg.no_sandbox,
                                  s->cfg.allow_degraded_sandbox,
                                  s->cfg.allow_core_dumps) != 0)
        return -1;
    if (s->profile == HL_PROFILE_HARDENED)
        s->cfg.require_sandbox = 1;
    /* Before any app code loads: a host with no kernel sandbox, or a flag
     * that contradicts the requirement, stops here. */
    if (hl_sandbox_require_resolve(s->cfg.require_sandbox, s->cfg.no_sandbox,
                                   s->cfg.allow_degraded_sandbox,
                                   &s->cfg.require_sandbox) != 0)
        return -1;
#ifdef HL_ENABLE_DB
    /* Resolve the default DB path at RUNTIME: when the user gave no -d, default
     * to the persistent SQLite file ONLY if a scheme-less DSN actually has a
     * backend. On a SQLite-less base (this composed serve.o linked onto a SLIM
     * base) that probe returns NULL, so the server runs DB-less -- matching the
     * app.main / serve_cli path -- instead of failing app-context init trying to
     * open a SQLite file with no engine. An explicit -d still errors loudly if it
     * names an unavailable backend. */
    if (!s->cfg.no_db && !s->cfg.db_path
        && hl_db_backend_select(HL_DEFAULT_DB_PATH, NULL)) {
        s->cfg.db_path = HL_DEFAULT_DB_PATH;   /* made <app_dir>/data.db in phase 2 */
        s->cfg.db_path_is_default = 1;
    }
#endif
    return rc; /* 0 = ok, -1 = error, 1 = help shown */
}

/* Phase 2: Resolve entry_point to absolute path, derive app_dir.
 * Depends on: parse_args (s->cfg.entry_point). */
static int hl_serve_resolve_entry(HlServerState *s, const char *argv0)
{
    s->entry_point = s->cfg.entry_point;

    if (!s->entry_point) {
        /* A built binary (it takes no entry argument) runs its EMBEDDED
         * entry, and its app directory is its working directory. The
         * embedded name is never resolved on disk: realpath("app.lua")
         * followed a symlink planted beside the binary, so the loader ran
         * another file as the app (its basename missed the embedded key and
         * the loader fell back to disk), or moved app_dir - the sandbox
         * grant, data.db, migrations and the fs root - to wherever a
         * same-named link pointed (audit 40). */
        const char *embedded = auto_detect_entry();
        if (embedded && embedded_app_present()) {
            if (realpath(".", s->app_dir) == NULL) {
                fprintf(stderr, "hull: cannot resolve the working directory\n");
                return -1;
            }
            int n = snprintf(s->entry_abs, sizeof(s->entry_abs), "%s/%s",
                             s->app_dir, embedded);
            if (n < 0 || (size_t)n >= sizeof(s->entry_abs)) {
                fprintf(stderr, "hull: working directory path too long\n");
                return -1;
            }
            s->entry_point = s->entry_abs;
            goto default_db;
        }
        s->entry_point = embedded;
    }

    if (!s->entry_point && g_entry_ambiguous)
        return -1;
    if (!s->entry_point) {
        fprintf(stderr, "hull: no entry point found (app.js, app.ts or app.lua)\n");
        usage(argv0);
        return -1;
    }

    /* Resolve entry point to absolute path.  This ensures app_dir (derived
     * below) is also absolute, so realpath() inside the sandbox doesn't need
     * to stat the CWD - which may be outside the sandbox's allowed paths. */
    if (realpath(s->entry_point, s->entry_abs) != NULL)
        s->entry_point = s->entry_abs;

    /* Derive app directory from entry point (needed for migrations + static files + sandbox) */
    {
        const char *slash = strrchr(s->entry_point, '/');
        if (slash) {
            size_t len = (size_t)(slash - s->entry_point);
            if (len >= sizeof(s->app_dir)) {
                fprintf(stderr, "hull: entry point path too long (max %zu chars)\n",
                        sizeof(s->app_dir) - 1);
                return -1;
            }
            memcpy(s->app_dir, s->entry_point, len);
            s->app_dir[len] = '\0';
        } else {
            /* No slash means either dev mode with cwd entry (`hull
             * app.lua`) or a built standalone binary whose entry
             * is the embedded "./app". In both cases the app_dir
             * "is" cwd. We MUST canonicalize to an absolute path:
             * downstream consumers (hl_cap_blob_init,
             * hl_cap_fs_validate) require base_dir to be absolute,
             * otherwise blob_store_open rejects with -1 and the
             * app's blob.init silently fails. realpath(".")
             * resolves to the actual cwd at startup, which is
             * what dev mode would produce if the file path had
             * had a slash. */
            if (realpath(".", s->app_dir) == NULL) {
                /* Pathological: cwd unreadable or too long. Fall
                 * back to "." so existing code paths still work
                 * for the common dev case where everything's
                 * cwd-relative anyway. */
                s->app_dir[0] = '.';
                s->app_dir[1] = '\0';
            }
        }
    }

default_db:
    /* The default database is the app's <app_dir>/data.db - the one `hull
     * migrate` and `hull agent db|migrate` open. It was "data.db" in the
     * WORKING directory, so `hull myapp/app.lua` from a parent directory
     * served a database `hull migrate myapp` never touched. (A built binary
     * takes its app directory from its working directory: no change there.)
     *
     * Except a BUILT binary run from / or the user's home or above (gap 3,
     * PR 3): either it is a rootless tool, whose manifest names its default
     * database (under "@state/") and which is granted nothing there, or the
     * sandbox refuses that directory below. Neither wants a data.db made in
     * / or ~, so the implicit default is in-memory there until the manifest
     * says otherwise. */
    if (s->cfg.db_path && strcmp(s->cfg.db_path, HL_DEFAULT_DB_PATH) == 0 &&
        s->cfg.db_path_is_default && embedded_app_present() &&
        (strcmp(s->app_dir, "/") == 0 || hl_host_path_too_broad(s->app_dir))) {
        s->cfg.db_path = ":memory:";
    } else if (s->cfg.db_path && strcmp(s->cfg.db_path, HL_DEFAULT_DB_PATH) == 0 &&
        s->cfg.db_path_is_default) {
        int n = snprintf(s->default_db, sizeof(s->default_db), "%s/%s",
                         s->app_dir, HL_DEFAULT_DB_PATH);
        if (n > 0 && (size_t)n < sizeof(s->default_db))
            s->cfg.db_path = s->default_db;
        /* The implicit default only (an explicit -d is the operator's): a
         * cloned app committing data.db -> ../other.sqlite had it opened,
         * migrated and served (audit 25). */
        char why[sizeof(s->default_db) + 160];
        if (hl_default_db_path_check(s->cfg.db_path, why, sizeof why) != 0) {
            hl_eprintf_line("hull: %s", why);
            return -1;
        }
    }

    /* Register the app root so `.hull` is reserved from the disk loaders
     * from here on, with or without an fs policy (audit 42). */
    (void)hl_fs_reserve_root_path(s->app_dir);

    return 0;
}

/* Phase 3 (VFS init) - now handled inside hl_app_context_init. */

/* Phase 4: Validate TLS pair, detect and check runtime type.
 * Depends on: parse_args (TLS paths), resolve_entry (entry_point). */
static int hl_serve_validate_config(HlServerState *s)
{
    /* Validate TLS cert/key pair */
    if ((s->cfg.tls_cert_path != NULL) != (s->cfg.tls_key_path != NULL)) {
        fprintf(stderr, "hull: --tls-cert and --tls-key must be provided together\n");
        return -1;
    }

    s->runtime = detect_runtime(s->entry_point);

    /* Validate that the requested runtime is compiled in */
#ifndef HL_ENABLE_JS
    if (s->runtime == HL_RUNTIME_JS) {
        fprintf(stderr, "hull: QuickJS runtime not enabled in this build\n");
        return -1;
    }
#endif
#ifndef HL_ENABLE_LUA
    if (s->runtime == HL_RUNTIME_LUA) {
        fprintf(stderr, "hull: Lua runtime not enabled in this build\n");
        return -1;
    }
#endif

    return 0;
}

/* Phase 5: Set log level, init tracking allocator, create route arena.
 * Depends on: parse_args (log_level, mem_limit). */
static int hl_serve_init_logging(HlServerState *s)
{
    /* Take sole ownership of logging. A subcommand may reach hull_serve
     * IN-PROCESS (`hull jobs worker`, commands/jobs.c), in which case the
     * dispatcher already installed the CLI policy; log.c invokes EVERY
     * registered callback and cannot unregister one, so without this each
     * record would print twice in two formats. Must precede the
     * make-threadsafe + pool_create below, so the flag is written while still
     * single-threaded. */
    hl_cli_log_suspend();

    hl_log_make_threadsafe();  /* workers (db/wasm/gpu) log concurrently */
    hl_log_install_line_callback(s->cfg.log_level);

    /* Initialize tracking allocator */
    hl_alloc_init(&s->alloc, (size_t)s->cfg.mem_limit);
    s->kl_alloc = hl_alloc_kl(&s->alloc);

    /* Create route allocation arena (256 routes x 64 bytes = 16KB) */
    route_arena = hl_arena_create(&s->alloc, HL_MAX_ROUTES * 64);
    if (!route_arena) {
        log_error("[hull:c] route arena allocation failed");
        return -1;
    }

    return 0;
}

/* Phase 6 (DB init) - now handled inside hl_app_context_init. */

/* ── Connections per client and connection deadlines (audit convergence
 *    §6.4, hull/cap/conn_limit.h) ───────────────────────────────────── */

/* Keel counts admitted requests nowhere and caps connections only globally,
 * and the request limiter runs after the headers arrive: one client holding
 * every connection - idle after one request each, or sending its headers a
 * byte at a time - refused every other client. So the server's sockets go
 * through a provider decorating Keel's built-in one (keel/socket.h; Keel
 * documents this decorator pattern): accept admits a connection or closes it
 * on the spot when its client is at the cap, recv notes bytes arriving on an
 * idle connection, close forgets it. The copied ops take the built-in
 * provider's own context (NULL on POSIX), so the table is reached through
 * this pointer - one server per process. */
static HlServerState          *g_conn_state;
static const KlSocketProvider *g_conn_base;

/* The client key of @p peer for the connection cap, or -1 when the peer is
 * not counted: no IP address, or one of the manifest's trusted proxies
 * (every client behind it shares its address; the request limiter keys
 * those requests by X-Forwarded-For instead). */
static int hl_serve_conn_key(HlServerState *s, const KlSockAddr *peer, HlReqKey *key)
{
    KlAddrFamily fam = kl_sockaddr_family(peer);
    if (fam != KL_AF_INET && fam != KL_AF_INET6) return -1;
    char ip[KL_SOCKADDR_STRLEN];
    if (kl_sockaddr_format_ip(peer, ip, sizeof ip) < 0) return -1;
    if (hl_req_key_from_ip(ip, key) != 0) return -1;
    if (s->manifest.limits.trusted_proxy_count > 0) {
        /* A dual-stack listener reports an IPv4 peer IPv4-mapped. */
        char v4[KL_SOCKADDR_STRLEN];
        if (hl_host_match_any(s->manifest.limits.trusted_proxies,
                              s->manifest.limits.trusted_proxy_count,
                              hl_conn_peer_ip(ip, v4, sizeof v4)))
            return -1;
    }
    return 0;
}

/* A connection over the cap: say why when the listener speaks plain HTTP
 * (best effort, one non-blocking write), then close it. */
static void hl_serve_conn_refuse(HlServerState *s, void *ctx, KlSocketHandle fd)
{
    if (!s->cfg.tls_cert_path && g_conn_base->ops->send) {
        static const char msg[] =
            "HTTP/1.1 429 Too Many Requests\r\n"
            "Content-Type: text/plain; charset=utf-8\r\n"
            "Retry-After: 1\r\n"
            "Connection: close\r\n"
            "Content-Length: 56\r\n"
            "\r\n"
            "Too Many Requests: this client has too many connections\n";
        (void)g_conn_base->ops->send(ctx, fd, msg, sizeof msg - 1);
    }
    g_conn_base->ops->close(ctx, fd);
    /* One line a second at most: a client at its cap may be retrying fast. */
    static uint64_t last_log_ms;
    uint64_t now = kl_monotonic_ms();
    if (now - last_log_ms >= 1000) {
        last_log_ms = now;
        log_warn("[hull:c] connection refused: a client is at its limit of %u open "
                 "connections (%llu refused so far)",
                 (unsigned)s->conn_limit.per_ip,
                 (unsigned long long)s->conn_limit.refused);
    }
}

static KlSocketHandle hl_serve_conn_accept(void *ctx, KlSocketHandle lfd, KlSockAddr *peer)
{
    for (int refused = 0;; refused++) {
        /* Bounded: a refusal takes no pool credit, so a client arriving
         * faster than it is refused kept the event loop in this call. After
         * HL_CONN_ACCEPT_REFUSE_MAX refusals report would-block; Keel's
         * accept loop then stops, re-arms the level-triggered listen socket
         * and takes the rest of the backlog on a later tick. */
        if (refused >= HL_CONN_ACCEPT_REFUSE_MAX) {
            errno = EAGAIN;
            return KL_INVALID_SOCKET;
        }
        KlSocketHandle fd = g_conn_base->ops->accept(ctx, lfd, peer);
        HlServerState *s = g_conn_state;
        if (!kl_handle_valid(fd) || !s || !s->conn_limit_on) return fd;
        HlReqKey key;
        int counted = peer && hl_serve_conn_key(s, peer, &key) == 0;
        if (hl_conn_limit_open(&s->conn_limit, (int)fd, counted ? &key : NULL,
                               kl_monotonic_ms()) == HL_CONN_ADMIT)
            return fd;
        hl_serve_conn_refuse(s, ctx, fd);
        /* Next in the backlog; the last accept's would-block ends the loop. */
    }
}

static kl_ssize_t hl_serve_conn_recv(void *ctx, KlSocketHandle fd, void *buf, size_t len)
{
    kl_ssize_t r = g_conn_base->ops->recv(ctx, fd, buf, len);
    HlServerState *s = g_conn_state;
    if (r > 0 && s && s->conn_limit_on)
        hl_conn_limit_bytes_in(&s->conn_limit, (int)fd, kl_monotonic_ms());
    return r;
}

static int hl_serve_conn_close(void *ctx, KlSocketHandle fd)
{
    HlServerState *s = g_conn_state;
    if (s && s->conn_limit_on)
        hl_conn_limit_close(&s->conn_limit, (int)fd);
    return g_conn_base->ops->close(ctx, fd);
}

/* Install the decorating provider in @p config. The table itself starts
 * with the manifest (hl_serve_wire_conn_limit); until then every op passes
 * straight through. Not installed (the cap and deadlines then unavailable,
 * logged at wiring) when the built-in provider lacks an op it wraps. */
static void hl_serve_conn_provider_install(HlServerState *s, KlHttpServerConfig *config)
{
    s->conn_sweep_timer = -1;
#ifdef _WIN32
    const KlSocketProvider *base = kl_socket_provider_winsock();
#else
    const KlSocketProvider *base = kl_socket_provider_posix();
#endif
    if (!base || !base->ops || !base->ops->accept || !base->ops->recv ||
        !base->ops->close)
        return;
    g_conn_base = base;
    g_conn_state = s;
    s->conn_ops = *base->ops;
    s->conn_ops.accept = hl_serve_conn_accept;
    s->conn_ops.recv = hl_serve_conn_recv;
    s->conn_ops.close = hl_serve_conn_close;
    s->conn_ops.destroy = NULL;              /* the built-in provider is static */
    s->conn_ops.name = "hull-conn-limit";
    s->conn_provider = *base;
    s->conn_provider.ops = &s->conn_ops;
    config->sockets = &s->conn_provider;
}

/* A connection past its deadline: shut its socket down. Keel then reads the
 * end of stream and closes the connection the ordinary way (through
 * hl_serve_conn_close); the descriptor is not closed here, so it cannot be
 * reused under Keel. */
static void hl_serve_conn_expire(int fd, int why, void *user)
{
    (void)why; (void)user;
    if (g_conn_base && g_conn_base->ops->shutdown)
        (void)g_conn_base->ops->shutdown(g_conn_base->context, (KlSocketHandle)fd,
                                         KL_SHUT_RDWR);
    else
        (void)shutdown(fd, SHUT_RDWR);
}

static void hl_serve_conn_sweep(void *user)
{
    HlServerState *s = (HlServerState *)user;
    s->conn_sweep_timer = -1;
    if (!s->conn_limit_on) return;
    hl_conn_limit_sweep(&s->conn_limit, kl_monotonic_ms(), hl_serve_conn_expire, s);
    s->conn_sweep_timer = kl_timer_add(&s->server.ev, HL_CONN_SWEEP_MS,
                                       hl_serve_conn_sweep, s);
}

/* The descriptor of the connection serving @p req, or -1. */
static int hl_serve_req_fd(const KlHttpRequest *req)
{
    KlHttpConn *conn = kl_http_request_conn(req);
    const KlHttpResponse *res = conn ? kl_http_conn_response_const(conn) : NULL;
    return res && kl_handle_valid(res->conn_fd) ? (int)res->conn_fd : -1;
}

/* Pre-body middleware, registered first: the request head is complete, so
 * the header deadline is met and the request is being handled. */
static int hl_serve_conn_mw(KlHttpRequest *req, KlHttpResponse *res, void *user_data)
{
    (void)res;
    HlServerState *s = (HlServerState *)user_data;
    if (s && s->conn_limit_on)
        hl_conn_limit_request(&s->conn_limit, hl_serve_req_fd(req));
    return 0;
}

/* Start the table once the manifest is known: the cap (--max-connections-
 * per-ip, else the manifest's limits.per_ip_connections, else half the
 * connection limit), the deadlines (--header-timeout / --keepalive-timeout,
 * else the defaults), the middleware and the sweep. */
static int hl_serve_wire_conn_limit(HlServerState *s)
{
    int cap = s->cfg.max_connections > 0 ? s->cfg.max_connections : HL_DEFAULT_MAX_CONN;
    uint32_t per_ip = hl_req_per_ip_default(cap);
    if (s->cfg.max_conn_per_ip >= 0)
        per_ip = (uint32_t)s->cfg.max_conn_per_ip;
    else if (s->manifest.limits.per_ip_conn_set)
        per_ip = s->manifest.limits.per_ip_conn;
    uint32_t header_ms = s->cfg.header_timeout >= 0 ? (uint32_t)s->cfg.header_timeout
                                                    : HL_CONN_HEADER_TIMEOUT_MS_DEFAULT;
    uint32_t idle_ms = s->cfg.keepalive_timeout >= 0 ? (uint32_t)s->cfg.keepalive_timeout
                                                     : HL_CONN_KEEPALIVE_TIMEOUT_MS_DEFAULT;
    if (per_ip == 0 && header_ms == 0 && idle_ms == 0) {
        log_info("[hull:c] connections: no per-client cap, no header / idle deadline");
        return 0;
    }
    if (s->server.ev.sockets != &s->conn_provider) {
        /* A completion backend adopted its own provider, or the built-in one
         * could not be wrapped: Keel's global limit and read timeout only. */
        log_warn("[hull:c] connections: the per-client cap and header / idle "
                 "deadlines are unavailable with this event backend");
        return 0;
    }
    if (hl_conn_limit_init(&s->conn_limit, cap, per_ip, header_ms, idle_ms) != 0) {
        log_error("[hull:c] out of memory for the connection table");
        return -1;
    }
    s->conn_limit_on = 1;
    if (kl_http_server_use(&s->server, "*", "/*", hl_serve_conn_mw, s) != 0) {
        log_error("[hull:c] could not register the connection limit; refusing to start");
        return -1;
    }
    if (header_ms || idle_ms) {
        s->conn_sweep_timer = kl_timer_add(&s->server.ev, HL_CONN_SWEEP_MS,
                                           hl_serve_conn_sweep, s);
        if (s->conn_sweep_timer < 0) {
            log_error("[hull:c] could not start the connection deadline timer; "
                      "refusing to start");
            return -1;
        }
    }
    log_info("[hull:c] connections: %u per client%s, request head within %u ms, "
             "keep-alive idle %u ms (0 = none)",
             (unsigned)per_ip, per_ip ? "" : " (off)",
             (unsigned)header_ms, (unsigned)idle_ms);
    return 0;
}

/* The table goes after the server: kl_http_server_free closes every
 * connection still open through hl_serve_conn_close. */
static void hl_serve_conn_limit_free(HlServerState *s)
{
    s->conn_limit_on = 0;
    hl_conn_limit_free(&s->conn_limit);
    if (g_conn_state == s) g_conn_state = NULL;
}


/* Keel's access-log hook, called once for every HTTP/1.x response whose
 * head was committed, when its transmission ends - sent
 * (KL_HTTP_ACCESS_COMPLETED) or not (KL_HTTP_ACCESS_FAILED: a failed send, a
 * connection ended under a committed response, kl_http_server_free) - the one
 * per-request end Keel reports, including the 404 / 405 it answers itself
 * after the pre-body middleware ran. Not reported: a response never
 * committed (a client gone before the head), HTTP/2 streams, upgrades; those
 * slots are released by the sweep or the connection's next request. What it
 * releases is released whatever the outcome (Keel 4.0: a failed committed
 * response was not reported before). The runtime drops what it kept for the
 * request (a middleware's req.ctx): freed only where a handler or a
 * middleware short-circuit ran, a ctx stored for a request that never
 * reached its handler stayed until that connection slot was reused. */
static void hl_serve_request_done(const KlHttpRequest *req, int status,
                                  KlHttpAccessOutcome outcome,
                                  size_t body_bytes, double duration_ms,
                                  void *user_data)
{
    (void)outcome; (void)body_bytes; (void)duration_ms;
    HlServerState *s = (HlServerState *)user_data;
    if (s && s->req_limiter_on)
        hl_req_limit_release(&s->req_limiter, kl_http_request_conn(req));
    if (s && s->conn_limit_on)
        hl_conn_limit_response_done(&s->conn_limit, hl_serve_req_fd(req), status,
                                    kl_monotonic_ms());
    HlRuntime *rt = s && s->app ? hl_app_context_runtime(s->app) : NULL;
    if (rt && rt->vt && rt->vt->request_done)
        rt->vt->request_done(rt, req);
}

/* Phase 7: Create KlHttpServer with optional TLS.
 * Depends on: init_logging (kl_alloc), parse_args (port, bind, TLS paths). */
static int hl_serve_init_server(HlServerState *s)
{
    KlHttpServerConfig config = {
        .port = s->cfg.port,
        .bind_addr = s->cfg.bind_addr,
        .max_connections = s->cfg.max_connections > 0 ? s->cfg.max_connections : HL_DEFAULT_MAX_CONN,
        .read_timeout_ms = s->cfg.read_timeout > 0 ? s->cfg.read_timeout : HL_DEFAULT_READ_TIMEOUT_MS,
        .max_body_size = s->cfg.body_max_size > 0 ? (size_t)s->cfg.body_max_size : HL_BODY_MAX_SIZE,
        .install_signal_handlers = 1,
        .drain_timeout_ms = s->cfg.drain_timeout,
        .alloc = &s->kl_alloc,
        .log_fn = hl_keel_log_bridge,
        .log_user_data = NULL,
        .access_log = hl_serve_request_done,
        .access_log_data = s,
    };
    /* Connections per client + deadlines (hull/cap/conn_limit.h). */
    hl_serve_conn_provider_install(s, &config);

    /* Streaming-multipart routes bypass max_body_size; their unset
     * max_total_size defaults to the same limit (audit 34). */
    hl_cap_multipart_set_body_limit(config.max_body_size);

    /* Set up server TLS if cert/key provided */
    memset(&s->server_tls_config, 0, sizeof(s->server_tls_config));
    s->server_tls_ctx = NULL;

    if (s->cfg.tls_cert_path && s->cfg.tls_key_path) {
        s->server_tls_ctx = hl_tls_server_ctx_create(
            s->cfg.tls_cert_path, s->cfg.tls_key_path, &s->kl_alloc);
        if (!s->server_tls_ctx) {
            log_error("[hull:c] failed to create server TLS context "
                      "(cert=%s, key=%s) -- TLS not composed into this build?",
                      s->cfg.tls_cert_path, s->cfg.tls_key_path);
            return -1;
        }
        hl_tls_config_wire(&s->server_tls_config, s->server_tls_ctx);
        config.tls = &s->server_tls_config;
    }

    if (kl_http_server_init(&s->server, &config) != 0) {
        log_error("[hull:c] server init failed: %s",
                  kl_strerror(s->server.last_error));
        /* Keel never took it: the only place Hull destroys it. Once init
         * succeeds the server owns the context (it copied the KlTlsConfig,
         * ctx_destroy included) and kl_http_server_free destroys it - after
         * the close_notify of every TLS connection still open. Hull
         * destroying it too was a double free on every HTTPS shutdown
         * (audit 15). */
        if (s->server_tls_ctx) {
            hl_tls_ctx_destroy(s->server_tls_ctx);
            s->server_tls_ctx = NULL;
        }
        return -1;
    }
    s->server_init = 1;

    return 0;
}

/* Phase 8: Thread pool, client pool, compression (all non-fatal).
 * Depends on: init_server (server.ev for thread pool + client pool). */
static void hl_serve_init_infra(HlServerState *s)
{
    /* Wrap the server's event loop so the thread pool + later
     * consumers go through the async backend vtable. The wrap is
     * borrowed - KlHttpServer still owns the underlying KlEventCtx. */
    if (!s->async_ctx)
        s->async_ctx = hl_async_backend_keel_wrap(&s->server.ev);

    /* Wrap the server itself so net-backend consumers can route
     * connection-bound async-op suspend/complete through the vtable
     * instead of calling kl_async_* directly. Same borrowed-pointer
     * pattern as async_ctx. */
    if (!s->net_ctx)
        s->net_ctx = hl_net_backend_keel_wrap(&s->server);

    /* Create thread pool for async work (db queries, file I/O) via
     * the vtable. With the keel backend this still ends up calling
     * kl_thread_pool_create under the hood, just routed through
     * HlAsyncBackend so future backends slot in - but on the first submit,
     * not here: this runs before both sandbox phases, and a worker started
     * now would carry neither the seccomp filter nor the Landlock domain,
     * which the kernel attaches per thread (audit 42, async/keel.c). */
    const HlAsyncBackend *be = hl_async_backend();
    int num_workers    = s->cfg.num_workers > 0 ? s->cfg.num_workers : HL_THREAD_POOL_WORKERS;
    int queue_capacity = s->cfg.queue_capacity > 0 ? s->cfg.queue_capacity : HL_THREAD_POOL_CAPACITY;
    if (be->pool_create(&s->thread_pool, s->async_ctx,
                         num_workers, queue_capacity) != 0) {
        s->thread_pool = NULL;
        log_warn("[hull:c] thread pool creation failed - async work unavailable");
    }
    /* thread_pool may be NULL if creation fails - non-fatal, async work
     * will simply be unavailable */

    /* Create client connection pool for HTTP keep-alive reuse */
    s->cpool_ok = kl_http_client_pool_init(&s->client_pool, NULL, &s->kl_alloc, &s->server.ev);
    if (s->cpool_ok != 0)
        log_warn("[hull:c] client pool creation failed - connection reuse disabled");

    /* Create compression context for server responses and client decompression */
    s->comp_ctx = NULL;
    memset(&s->compress_cfg, 0, sizeof(s->compress_cfg));
    memset(&s->decompress_cfg, 0, sizeof(s->decompress_cfg));

    if (!s->cfg.no_compress) {
        s->comp_ctx = kl_compress_miniz_ctx_create(6, &s->kl_alloc);
        if (s->comp_ctx) {
            s->compress_cfg.ctx = s->comp_ctx;
            s->compress_cfg.factory = (KlCompressFactory)kl_compress_miniz_create;
            s->compress_cfg.ctx_destroy =
                (void (*)(KlCompressCtx *))kl_compress_miniz_ctx_destroy;
            /* Note: config is local to init_server, but compress_cfg is used
             * by the runtime for client-side decompression.  The server's
             * KlHttpServerConfig.compress is only read during kl_http_server_init, which has
             * already returned.  We wire rt->compress below instead. */

            s->decompress_cfg.ctx = s->comp_ctx;
            s->decompress_cfg.factory =
                (KlDecompressFactory)kl_decompress_miniz_create;
        } else {
            log_warn("[hull:c] compression init failed - responses uncompressed");
        }
    }
}

/* Phase 9: Create HlAppContext (VFS + DB + runtime), with deferred app
 * loading so that Phase 10 can verify signatures and apply phase-1
 * sandbox between init and load.
 * Depends on: init_server, init_infra (thread_pool, comp_ctx). */
static int hl_serve_init_app_context(HlServerState *s)
{
    /* RT-01: verify the app signature before ANYTHING of the app runs - its
     * migrations included. Verified in phase 10, the context had already
     * applied migrations/ *.sql to the -d database (a tampered DROP TABLE
     * committed before "signature verification failed"). The embedded
     * entries are what a built binary runs; an unbuilt app is verified on
     * disk (as serve_cli.c does). */
    if (s->cfg.verify_sig_path) {
        extern const HlEntry hl_app_entries[];
        HlVfs vfs;
        hl_vfs_init(&vfs, hl_app_entries, s->app_dir);
        if (hl_verify_startup(s->cfg.verify_sig_path, s->entry_point, &vfs,
                              s->cfg.no_verify_platform) != 0) {
            log_error("[hull:c] signature verification failed - refusing to start");
            return -1;
        }
        log_info("[hull:c] signature verified OK");
    }

#ifdef HL_ENABLE_WASM
    /* Initialize WAMR compute runtime (static cache persists across calls).
     * Wired to context via opts so module registration in init() can see it.
     * If the manifest later declares compute: false, we NULL it out. */
    if (!wasm_cache_ok) {
        int wrc = hl_cap_wasm_init(&wasm_cache);
        if (wrc == 0) {
            /* A built binary's AOT modules are mapped now: the phase-1
             * sandbox below refuses executable memory, and a module first
             * loaded after it killed the process (hl_cap_wasm_preload_aot). */
            extern const HlEntry hl_app_entries[];
            HlVfs wvfs;
            hl_vfs_init(&wvfs, hl_app_entries, s->app_dir);
            wasm_cache_ok = 1;
            (void)hl_cap_wasm_preload_aot(&wasm_cache, &wvfs);
        } else if (wrc < 0) {
            log_warn("[hull:c] WAMR init failed - compute.call() unavailable");
        }
        /* wrc > 0 (HL_CAP_WASM_ABSENT): WASM feature not composed - quiet. */
    }
#endif

    /* GPU compute (cap/gpu_setup.c): the composed --with=gpu backend, else
     * the compiled-in one; none -> gpu.* stays unavailable. The shader
     * policy holds from here, before the context reaches the runtime and
     * the app's top level runs (audit convergence §7.3 confirming audit): a
     * built binary compiles only its embedded shaders/, and
     * gpu.dynamic_shaders is raised once the manifest is applied
     * (hl_serve_wire_caps). The VFS is static: it must outlive the
     * context. */
    if (!gpu_ctx_ok) {
        extern const HlEntry hl_app_entries[];
        static HlVfs gpu_shader_vfs;
        hl_vfs_init(&gpu_shader_vfs, hl_app_entries, s->app_dir);
        gpu_ctx = hl_gpu_ctx_open(s->cfg.gpu_device, &gpu_shader_vfs);
        gpu_ctx_ok = gpu_ctx != NULL;
    }

    /* The shader compile helper (audit convergence §7.3, cap/gpu_helper.c):
     * a built binary with a GPU device may opt into runtime WGSL source
     * (gpu.dynamic_shaders), which is compiled first in a helper process.
     * The phase-1 sandbox below forbids spawning and the manifest is not
     * known yet, so the supervisor is spawned now and stopped once the
     * manifest is applied if the app did not opt in. */
    if (gpu_ctx_ok) {
        extern const HlEntry hl_app_entries[];
        HlVfs hvfs;
        hl_vfs_init(&hvfs, hl_app_entries, s->app_dir);
        if (hl_vfs_embedded(&hvfs) && hl_gpu_helper_start(NULL) != 0)
            log_warn("[hull:c] GPU compile helper did not start: runtime "
                     "WGSL source (gpu.dynamic_shaders) will be refused");
    }

    /* app.binary()'s executable (cap/self.h): a built binary opens its own
     * file now, before any sandbox; it is hashed only if the app asks. */
    {
        extern const HlEntry hl_app_entries[];
        HlVfs svfs;
        hl_vfs_init(&svfs, hl_app_entries, s->app_dir);
        if (hl_vfs_embedded(&svfs) && hl_cap_self_binary_open() != 0)
            log_warn("[hull:c] cannot open the running executable: "
                     "app.binary() will report no sha256");
    }

    /* The command broker (docs/design/exec_broker.md): spawned now for the
     * same reason as the compile helper (phase 1 forbids spawning, the
     * manifest is not known yet), and stopped once the manifest is applied
     * if it declares no commands. A host without one is handled then. */
    (void)hl_exec_broker_start();

    /* No core dumps, no same-user ptrace / /proc/<pid>/mem: the process will
     * hold every secret the app uses. Before phase 1, whose pledge refuses
     * the prctl. */
    if (!s->cfg.allow_core_dumps)
        (void)hl_sandbox_no_core_dumps();

    /* Phase 1 sandbox (exec/proc/fork blocked) before the context runs any
     * of the app's SQL or code; after the WAMR / GPU device init above. */
    if (!s->cfg.no_sandbox) {
        if (hl_sandbox_apply_pledge() != 0) {
            log_error("[hull:c] failed to apply phase 1 sandbox");
            return -1;
        }
    }

    HlAppContextOpts app_opts = {
        .app_dir           = s->app_dir,
        .entry_point       = s->entry_point,
        .db_path           = s->cfg.no_db ? NULL : s->cfg.db_path,
        .db_path_explicit  = !s->cfg.db_path_is_default,
        .manifest_default_db = 1,
        .no_migrate        = s->cfg.no_migrate,
        .keep_internal_in_app_db = s->cfg.keep_internal,
        .no_db             = s->cfg.no_db,
        .sandbox           = 1,
        .alloc             = &s->alloc,
        .thread_pool       = s->thread_pool,
        .worker_db_path    = s->cfg.no_db ? NULL : s->cfg.db_path,
        .compress          = s->comp_ctx ? &s->compress_cfg : NULL,
        .heap_limit        = s->cfg.heap_limit,
        .stack_limit       = s->cfg.stack_limit,
        .instruction_limit = s->cfg.instruction_limit,
        .no_load           = 1,  /* deferred: Phase 10 loads after sig verify */
#ifdef HL_ENABLE_WASM
        .wasm_cache        = wasm_cache_ok ? &wasm_cache : NULL,
#endif
        .gpu_ctx           = gpu_ctx_ok ? gpu_ctx : NULL,
        .gpu_device        = s->cfg.gpu_device,
    };

    if (hl_app_context_init(&s->app, &app_opts) != 0) {
        log_error("[hull:c] app context init failed");
        return -1;
    }

    return 0;
}

/* --verify-sig: the policy the app runs with must be the one that was
 * signed (the manifest is re-derived by running app code, which could
 * declare a wider one when served than when built). */
typedef struct { const HlResolvedModuleSet *set; } SigModuleSet;

static int sig_has_module(void *ud, const char *name)
{
    return hl_module_set_contains_name(((SigModuleSet *)ud)->set, name);
}

static int hl_check_signed_policy(HlRuntime *rt)
{
    char *mj = NULL;
    size_t ml = 0;
    if (!rt->vt->manifest_json || rt->vt->manifest_json(rt, &mj, &ml) != 0) {
        log_error("[hull:c] --verify-sig: cannot read the app's manifest");
        return -1;
    }
    char err[256];
    SigModuleSet ms = { rt->module_set };
    int rc = hl_sig_check_runtime_policy(
        mj, ml, rt->module_set ? sig_has_module : NULL, &ms,
        rt->module_set ? hl_module_set_count(rt->module_set) : 0, err, sizeof err);
    free(mj);
    if (rc != 0) {
        log_error("[hull:c] --verify-sig: %s - refusing to start", err);
        return -1;
    }
    return 0;
}

/* Phase 10: Verify signature, apply phase-1 sandbox, load app code.
 * Depends on: init_app_context (runtime initialized, app not yet loaded). */
static int hl_serve_load_app(HlServerState *s)
{
    /* The signature was verified and the phase-1 sandbox applied in phase 9,
     * before the context ran migrations. */

    /* Load and evaluate the app (runs under phase 1 pledge) */
    if (hl_app_context_load(s->app, s->entry_point) != 0) {
        log_error("[hull:c] failed to load %s", s->entry_point);
        if (s->cfg.agent_mode) {
            /* The supervisor is our parent (dev.c spawns us). */
            char msg[512];
            snprintf(msg, sizeof(msg), "failed to load %s", s->entry_point);
            hl_dev_last_error_write(s->app_dir, s->cfg.dev_session,
                                    (long)getppid(), msg);
        }
        hl_secure_zero(s->cfg.dev_session, sizeof s->cfg.dev_session);
        return -1;
    }
    s->app_loaded = 1;
    /* The session key's only use is the load-failure record above. */
    hl_secure_zero(s->cfg.dev_session, sizeof s->cfg.dev_session);

    /* Clear previous error file on successful load */
    if (s->cfg.agent_mode) {
        char err_path[4096];
        int np = snprintf(err_path, sizeof(err_path),
                          "%s/.hull/last_error.json", s->app_dir);
        struct stat dst;
        char err_dir[4096];
        int nd = snprintf(err_dir, sizeof(err_dir), "%s/.hull", s->app_dir);
        if (np > 0 && (size_t)np < sizeof(err_path) &&
            nd > 0 && (size_t)nd < sizeof(err_dir) &&
            lstat(err_dir, &dst) == 0 && S_ISDIR(dst.st_mode))
            unlink(err_path);
    }

    /* A pure CLI (app.main, no handlers) prints its output and Hull's real
     * warnings, as the app.main runner does (serve_cli.c): Hull's own notes
     * - the CA bundle in use, ... - need --log-level debug / --verbose.
     * hscli printed "INFO [hull:c] using CA bundle" before every command,
     * --version included. A web app's log is unchanged. Set before any
     * worker thread exists (the pool starts after phase 2). */
    HlRuntime *lrt = hl_app_context_runtime(s->app);
    if (s->cfg.log_level == LOG_INFO && lrt && lrt->vt
        && lrt->vt->has_main && lrt->vt->has_main(lrt)
        && (!lrt->vt->has_server_handlers || !lrt->vt->has_server_handlers(lrt)))
        hl_log_line_native_min_set(LOG_WARN);

    return 0;
}

/* Phase 11: Extract manifest, wire caps, phase-2 sandbox, CORS, routes,
 * static, agent API, run event loop, post-run cleanup.
 * Depends on: load_app (app code loaded). WASM/GPU destroy happens here
 * on the success path only - not on error gotos. */
/* ── hl_serve_wire_and_start - orchestrates phases below ───────────────
 *
 * Phases (each a small static helper):
 *   1. hl_serve_wire_caps              - extract manifest, wire fs/env/http/
 *                                        smtp + TLS client context + CSP
 *   2. hl_serve_apply_sandbox          - build HlSandboxPolicy, apply
 *   3. hl_serve_wire_routes            - CORS, vtable route wiring, static
 *                                        middleware, agent diagnostic API
 *   4. hl_serve_run                    - kl_http_server_run event loop
 *   5. hl_serve_teardown_after_serve   - success-path resource teardown
 *
 * Split out of a 296-line monolith as roadmap item H.
 */

#ifdef HL_ENABLE_DUCKDB
/* An fs grant as the directory DuckDB may use: the entry must name a whole
 * directory - bare, or with a trailing "/**" - that exists INSIDE the app
 * root. 0 and the absolute path in @p out, or -1 (a file, a pattern, a
 * missing path, an absolute grant, or one that resolves outside the root).
 *
 * The fs capability resolves a subtree grant contained-follow: a symlink's
 * target is clamped inside the app root. realpath() follows it anywhere, so
 * a `data -> /srv/shared` link would hand DuckDB /srv/shared (audit 5 L4).
 * The resolved directory must therefore lie under realpath(app_dir), and an
 * absolute grant - which the fs policy refuses to parse - is refused here too.
 * DuckDB's own check is a string prefix, so a symlink INSIDE a granted
 * directory is still followed by DuckDB (the kernel unveil bounds it). */
static int duckdb_grant_dir(const char *app_dir, const char *e,
                            char *out, size_t out_sz)
{
    char work[4096];
    int n = snprintf(work, sizeof work, "%s", e);
    if (n <= 0 || (size_t)n >= sizeof work) return -1;
    size_t len = (size_t)n;
    if (len >= 3 && strcmp(work + len - 3, "/**") == 0) work[len - 3] = '\0';
    while ((len = strlen(work)) > 1 && work[len - 1] == '/') work[len - 1] = '\0';
    if (!work[0] || work[0] == '/' || strpbrk(work, "*?[")) return -1;
    char abs[4096];
    n = snprintf(abs, sizeof abs, "%s/%s", app_dir, work);
    if (n <= 0 || (size_t)n >= sizeof abs) return -1;
    char real[PATH_MAX];
    char root[PATH_MAX];
    struct stat st;
    if (!realpath(app_dir, root) || !realpath(abs, real) ||
        stat(real, &st) != 0 || !S_ISDIR(st.st_mode))
        return -1;
    size_t rlen = strlen(root);
    if (rlen > 1 && (strncmp(real, root, rlen) != 0 ||
                     (real[rlen] != '\0' && real[rlen] != '/')))
        return -1;   /* resolves outside the app root */
    n = snprintf(out, out_sz, "%s", real);
    return (n > 0 && (size_t)n < out_sz) ? 0 : -1;
}

/* Whether the granted directory @p real (canonical) is the app's reserved
 * `.hull` (@p reserved) or inside it - by name in any letter case, or by
 * inode, so a `data -> .hull` link the tree ships is caught too (audit
 * convergence §7.2). */
static int duckdb_dir_is_reserved(const char *real, const char *reserved)
{
    size_t rl = strlen(reserved);
    if (strncasecmp(real, reserved, rl) == 0 &&
        (real[rl] == '\0' || real[rl] == '/'))
        return 1;
    struct stat a, b;
    return stat(real, &a) == 0 && stat(reserved, &b) == 0 &&
           a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

/* Root-split collection (hl_db_duckdb_split_root's callback): malloc'd
 * copies, sealed by the caller. */
typedef struct {
    char *dirs[HL_DUCK_ROOT_ENTRIES_MAX];
    int   ndirs;
    char *files[HL_DUCK_ROOT_ENTRIES_MAX];
    int   nfiles;
    size_t bytes;
} DuckRootSplit;

static int duckdb_split_cb(void *ud, const char *path, int is_dir)
{
    DuckRootSplit *rs = ud;
    char *c = strdup(path);
    if (!c) return -1;
    if (is_dir) {
        if (rs->ndirs >= HL_DUCK_ROOT_ENTRIES_MAX) { free(c); return -1; }
        rs->dirs[rs->ndirs++] = c;
    } else {
        if (rs->nfiles >= HL_DUCK_ROOT_ENTRIES_MAX) { free(c); return -1; }
        rs->files[rs->nfiles++] = c;
    }
    rs->bytes += strlen(path) + 1 + sizeof(char *) + 16;
    return 0;
}

static void duckdb_split_free(DuckRootSplit *rs)
{
    for (int i = 0; i < rs->ndirs; i++) free(rs->dirs[i]);
    for (int i = 0; i < rs->nfiles; i++) free(rs->files[i]);
    rs->ndirs = rs->nfiles = 0;
}

/* Whether some fs.read grant resolves to the app root itself. */
static int duckdb_grants_root(const HlManifest *m, const char *app_dir,
                              const char *root)
{
    for (int r = 0; r < m->fs_read_count; r++) {
        char rdir[PATH_MAX];
        if (m->fs_read[r] && m->fs_read[r][0] &&
            duckdb_grant_dir(app_dir, m->fs_read[r], rdir, sizeof rdir) == 0 &&
            strcmp(rdir, root) == 0)
            return 1;
    }
    return 0;
}

/* Seal-arena bytes the DuckDB policy's root split needs (0 when no grant is
 * the root): sized before the arena is made, which cannot grow. */
static size_t hl_serve_duckdb_split_bytes(const HlManifest *m,
                                          const char *app_dir)
{
    char root[PATH_MAX];
    if (m->fs_read_count <= 0 || !realpath(app_dir, root) ||
        !duckdb_grants_root(m, app_dir, root))
        return 0;
    DuckRootSplit *rs = calloc(1, sizeof *rs);
    if (!rs) return 0;
    size_t bytes = 0;
    if (hl_db_duckdb_split_root(root, duckdb_split_cb, rs) >= 0)
        bytes = rs->bytes;
    duckdb_split_free(rs);
    free(rs);
    /* Room for entries made between this count and the split. */
    return bytes + bytes / 4 + 4096;
}

/* DuckDB's allowed_directories grants read AND write, recursively. So a
 * directory goes in only when the manifest grants it whole for both: one in
 * fs.read and in fs.write. Before, read and write grants were merged, a file
 * widened to its parent and a leading glob ("*.csv") to all of app_dir - an
 * fs.read = {"*.csv"} app could COPY over app.lua or read data.db raw through
 * a duckdb:// connection. Any other grant is left out (logged), never widened.
 *
 * The app's reserved `.hull` directory holds Hull's internal database
 * (sessions, roles, TOTP secrets), and allowed_directories has no exclusion
 * (audit convergence §7.2): a grant of the app root itself is granted as the
 * root's top-level entries instead - each directory in allowed_directories,
 * each regular file in allowed_paths, `.hull` (any letter case, by inode)
 * and symbolic links left out - and a grant that resolves into `.hull` is
 * refused. DuckDB's lists cannot change once its configuration is locked, so
 * a file or directory made at the root after startup is not reachable from
 * DuckDB SQL (keep DuckDB's files in a subdirectory). The SQL scan's `.hull`
 * checks (hl_cap_db_sql_reaches_db_files_ex) stay as defence in depth.
 *
 * The strings live in the (about-to-be-sealed) policy arena; with nothing
 * usable DuckDB stays in full lockdown (mode A). Must run before the arena is
 * sealed and before any DuckDB connection opens. */
static void hl_serve_install_duckdb_fs_policy(HlServerState *s)
{
    const HlManifest *m = &s->manifest;
    if (m->fs_read_count + m->fs_write_count <= 0) return;

    char root[PATH_MAX];
    char reserved[PATH_MAX + 8];
    if (!realpath(s->app_dir, root) ||
        (size_t)snprintf(reserved, sizeof reserved, "%s/.hull",
                         strcmp(root, "/") == 0 ? "" : root) >= sizeof reserved)
        return;   /* fail closed: mode A */
    const char *sealed_reserved = sh_seal_arena_strdup(&s->seal_arena, reserved);
    if (!sealed_reserved) return;

    const char *uniq[HL_MANIFEST_MAX_PATHS];
    int nuniq = 0;
    int skipped = 0;
    int split = 0;

    for (int r = 0; r < m->fs_read_count; r++) {
        const char *re = m->fs_read[r];
        char rdir[PATH_MAX];
        if (!re || !re[0] || duckdb_grant_dir(s->app_dir, re, rdir, sizeof rdir) != 0) {
            skipped++;
            continue;
        }
        int writable = 0;
        for (int w = 0; w < m->fs_write_count && !writable; w++) {
            char wdir[PATH_MAX];
            const char *we = m->fs_write[w];
            if (we && we[0] &&
                duckdb_grant_dir(s->app_dir, we, wdir, sizeof wdir) == 0 &&
                strcmp(wdir, rdir) == 0)
                writable = 1;
        }
        if (!writable) { skipped++; continue; }
        if (duckdb_dir_is_reserved(rdir, reserved)) {
            log_warn("[hull:c] duckdb: fs grant '%s' resolves into the app's "
                     ".hull directory; it gives a duckdb:// connection no "
                     "file access", re);
            continue;
        }
        if (strcmp(rdir, root) == 0) { split = 1; continue; }

        int dup = 0;
        for (int j = 0; j < nuniq; j++)
            if (strcmp(uniq[j], rdir) == 0) { dup = 1; break; }
        if (dup) continue;
        if (nuniq >= (int)(sizeof uniq / sizeof uniq[0])) break;

        char *sealed = sh_seal_arena_strdup(&s->seal_arena, rdir);
        if (!sealed) return;   /* arena OOM -> fail closed (mode A) */
        uniq[nuniq++] = sealed;
    }
    if (skipped)
        log_warn("[hull:c] duckdb: %d fs grant(s) give a duckdb:// connection no "
                 "file access - only a whole directory granted in BOTH fs.read "
                 "and fs.write is usable (DuckDB cannot limit a directory to "
                 "reading, or to some of its files)", skipped);

    DuckRootSplit *rs = NULL;
    if (split) {
        rs = calloc(1, sizeof *rs);
        if (!rs) return;
        if (hl_db_duckdb_split_root(root, duckdb_split_cb, rs) < 0) {
            log_warn("[hull:c] duckdb: the app root could not be granted as "
                     "its entries (unreadable, or more than %d of them); the "
                     "root grant gives a duckdb:// connection no file access",
                     HL_DUCK_ROOT_ENTRIES_MAX);
            duckdb_split_free(rs);
        }
    }

    int maxd = nuniq + (rs ? rs->ndirs : 0);
    int maxf = rs ? rs->nfiles : 0;
    const char **darr = NULL, **farr = NULL;
    int nd = 0, nf = 0;
    if (maxd > 0) {
        darr = sh_seal_arena_alloc(&s->seal_arena, (size_t)maxd * sizeof(char *),
                                   _Alignof(char *));
        if (!darr) goto oom;
        for (int i = 0; i < nuniq; i++) darr[nd++] = uniq[i];
        for (int i = 0; rs && i < rs->ndirs; i++) {
            int dup = 0;
            for (int j = 0; j < nuniq; j++)
                if (strcmp(uniq[j], rs->dirs[i]) == 0) { dup = 1; break; }
            if (dup) continue;
            char *sealed = sh_seal_arena_strdup(&s->seal_arena, rs->dirs[i]);
            if (!sealed) goto oom;
            darr[nd++] = sealed;
        }
    }
    if (maxf > 0) {
        farr = sh_seal_arena_alloc(&s->seal_arena, (size_t)maxf * sizeof(char *),
                                   _Alignof(char *));
        if (!farr) goto oom;
        for (int i = 0; i < rs->nfiles; i++) {
            char *sealed = sh_seal_arena_strdup(&s->seal_arena, rs->files[i]);
            if (!sealed) goto oom;
            farr[nf++] = sealed;
        }
    }
    if (rs) { duckdb_split_free(rs); free(rs); }
    hl_db_duckdb_set_fs_policy_ex(darr, nd, farr, nf, sealed_reserved);
    return;
oom:
    log_warn("[hull:c] duckdb: policy arena full; a duckdb:// connection gets "
             "no file access");
    if (rs) { duckdb_split_free(rs); free(rs); }
}
#endif /* HL_ENABLE_DUCKDB */

#ifdef HL_ENABLE_DUCKDB
#define HL_SERVE_DUCKDB_SPLIT_BYTES(s) \
    (PATH_MAX + 64 + hl_serve_duckdb_split_bytes(&(s)->manifest, (s)->app_dir))
#else
#define HL_SERVE_DUCKDB_SPLIT_BYTES(s) ((size_t)0)
#endif

/* Phase 1: extract manifest + resolve module set + wire per-capability configs.
 *
 * Returns 0 on success, -1 if module resolution fails (unknown name,
 * version mismatch, missing capability, undeclared dep). Module
 * resolution failures are fatal because they indicate the manifest
 * doesn't match what the runtime is about to be configured to expose. */
/* A failure while the seal arena is being filled: destroy it and drop every
 * alias into it (I5) - s->policy, the CORS config, the registry's manifest
 * borrow and the runtime's module set (put back to @p prev_set) - so no later
 * cleanup can read the destroyed pages. */
static void hl_serve_seal_abort(HlServerState *s, HlRuntime *rt,
                                const HlResolvedModuleSet *prev_set)
{
#ifdef HL_ENABLE_DB
    if (s->policy && rt->db_registry)
        hl_db_registry_set_manifest(rt->db_registry, NULL);
#endif
    rt->module_set = prev_set;
    s->policy = NULL;
    s->cors_cfg = NULL;
    sh_seal_arena_destroy(&s->seal_arena);
}

static int hl_serve_wire_caps(HlServerState *s)
{
    HlRuntime *rt = hl_app_context_runtime(s->app);
    const HlResolvedModuleSet *prev_set = rt->module_set;

    /* The server's event loop was wrapped in init_infra (so the thread
     * pool could go through the backend); just lend the existing wrap
     * to the runtime so its consumers reach the loop via the vtable. */
    rt->async_ctx = s->async_ctx;
    /* Same pattern for the net backend wrap - runtime borrows it so
     * connection-bound async-op suspend/complete go through the vtable
     * instead of touching KlHttpServer directly. */
    rt->net_ctx = s->net_ctx;

    /* Extract manifest and configure capabilities */
    memset(&s->manifest, 0, sizeof(s->manifest));
    int xrc = rt->vt->extract_manifest(rt, &s->manifest);
    if (xrc == -2) {
        /* The extraction failed part-way (logged): the app declared a
         * manifest this process could not read, so it does not start under
         * the no-manifest floor instead (audit 51). */
        log_error("[hull:c] cannot read the app's manifest; refusing to start");
        return -1;
    }
    if (xrc == 0) {
        s->manifest_extracted = 1;
        log_debug("[hull:c] manifest: fs_read=%d fs_write=%d env=%d hosts=%d modules=%d",
                 s->manifest.fs_read_count, s->manifest.fs_write_count,
                 s->manifest.env_count, s->manifest.hosts_count,
                 s->manifest.modules_count);

        /* Seal the manifest's strings into a read-only mmap arena BEFORE
         * the resolver / sandbox / capability layer start consuming it.
         * From this point on, every fs_read[i] / fs_write[i] / hosts[i]
         * / env[i] / csp / cors_* / modules[i].name points into a
         * mprotect(PROT_READ) page. An attacker with a heap memory-
         * write bug who tries to expand the allowlists post-boot gets
         * SIGSEGV instead of a silent capability escalation.
         *
         * Sealing failure is FATAL - the alternative is shipping with
         * unsealed policy, which silently weakens the hardening
         * guarantee. See docs/security.md §Sealed runtime tables. */
        char ref_err[512];
        if (hl_manifest_check_env_refs(&s->manifest, ref_err, sizeof ref_err) != 0) {
            log_error("[hull:c] %s", ref_err);
            return -1;
        }
        /* H9: the declared secrets leave the environment for a sealed,
         * dump-excluded store that every "$VAR" resolver reads. */
        if (hl_secret_env_capture(s->manifest.secrets, s->manifest.secrets_count) != 0) {
            log_error("[hull:c] could not seal the manifest's secrets");
            return -1;
        }
        /* The per-user state directory (shared/state_dir.h, gap 3): resolved,
         * made 0700 and trusted here, before the registry's "@state/" DSNs
         * resolve, the policy compiles against it and the sandbox grants it;
         * an app that declared one and cannot have it does not start.
         * Registered as a root like the app directory (its .hull is reserved
         * from app code, audit 37 / 42). */
        s->state_dir[0] = '\0';
        if (s->manifest.state_invalid) {
            log_error("[hull:c] the manifest's `state` is not usable (see above); "
                      "refusing to start");
            return -1;
        }
        /* The `exec` section (docs/design/exec_broker.md): present but
         * refused by its validation, which logged why. */
        if (s->manifest.exec_invalid) {
            log_error("[hull:c] the manifest's `exec` section is not usable (see "
                      "above); refusing to start");
            return -1;
        }
        if (s->manifest.state_name) {
            if (hl_state_dir_resolve(s->manifest.state_name, s->state_dir,
                                     sizeof s->state_dir) != 0) {
                log_error("[hull:c] the state directory for state.name %s is not usable",
                          s->manifest.state_name);
                return -1;
            }
            (void)hl_fs_reserve_root_path(s->state_dir);
            log_debug("[hull:c] state directory: %s", s->state_dir);
        }
        /* The manifest's databases (gap 3, PR 2): the state root for its
         * "@state/" DSNs and, with no -d, its own default database - before
         * the registry takes the sealed manifest and the internal-table move
         * runs on the default. The sandbox grants follow the new default. */
        if (hl_app_context_manifest_db(s->app, &s->manifest,
                                       s->state_dir[0] ? s->state_dir : NULL) != 0)
            return -1;
        if (!s->cfg.no_db && hl_app_context_default_db_path(s->app))
            s->cfg.db_path = hl_app_context_default_db_path(s->app);
        /* Sized to the manifest: a fixed 16 KiB refused a large legitimate
         * one at startup. The 16 KiB stays for the module set, the DuckDB
         * policy and the struct copy that follow. */
        if (sh_seal_arena_init(&s->seal_arena,
                                16 * 1024 + sizeof(HlManifest) +
                                hl_manifest_seal_bytes(&s->manifest) +
                                /* the DuckDB policy's absolute fs paths */
                                (size_t)(s->manifest.fs_read_count +
                                         s->manifest.fs_write_count) *
                                    (strlen(s->app_dir) + 32) +
                                HL_SERVE_DUCKDB_SPLIT_BYTES(s),
                                "manifest-policy") != 0) {
            log_error("[hull:c] seal arena init failed (mmap)");
            return -1;
        }
        /* The app's run deadlines (cap/run_watchdog.h, manifest limits). */
        hl_run_watchdog_set_app_limits(s->manifest.limits_request_ms,
                                       s->manifest.limits_callback_ms);
        HlManifest sealed;
        if (hl_manifest_seal(&sealed, &s->manifest, &s->seal_arena) != 0) {
            log_error("[hull:c] manifest seal failed (arena OOM?)");
            sh_seal_arena_destroy(&s->seal_arena);
            return -1;
        }
        /* Swap: free the original allocator-backed strings, then
         * bitwise-copy the sealed struct in. sealed.alloc is NULL so
         * subsequent hl_manifest_free(&s->manifest) is a safe no-op
         * for strings (the arena owns them; destroyed at shutdown). */
        hl_manifest_free(&s->manifest);
        s->manifest = sealed;
        s->policy = HL_SEAL_DUP(&s->seal_arena, &sealed, HlManifest);
        if (!s->policy) {
            log_error("[hull:c] seal arena alloc(manifest) failed");
            hl_serve_seal_abort(s, rt, prev_set);
            return -1;
        }

        /* Point the connection registry at the now-sealed databases map so
         * db.connect("<name>") can resolve declared named connections. Until
         * this runs only the seeded "default" resolves. The sealed manifest
         * lives for the process, satisfying the registry's borrow. */
#ifdef HL_ENABLE_DB
        if (rt->db_registry) {
            hl_db_registry_set_manifest(rt->db_registry, s->policy);
            /* On Postgres / MySQL the _hull_* guard is a check of the SQL
             * text, which SQL that builds a table name at run time gets
             * past. A database role is the real separation. */
            if (!hl_db_registry_has_internal(rt->db_registry) &&
                hl_db_registry_default_is_network(rt->db_registry))
                log_warn("[hull:c] the stdlib's _hull_* tables share the app's "
                         "database role: declare databases.internal (a role "
                         "the app's connection has no grants on) to keep app "
                         "SQL away from them - see docs/security.md");
        }
#endif

        /* CORS config - build it INSIDE the seal arena alongside the
         * manifest strings, BEFORE the mprotect.  Previously the
         * KlHttpCorsConfig was a stack-local in hl_serve_wire_routes;
         * kl_http_server_use stored the pointer, which dangled the moment
         * wire_routes returned.  Allocating in the arena (a) fixes
         * the dangling-pointer UAF, and (b) means the origin allowlist
         * is mprotect-RO for the rest of process lifetime - a heap-
         * write primitive can no longer punch a new origin into it. */
        if (s->manifest.cors_set) {
            KlHttpCorsConfig *cc = sh_seal_arena_alloc(
                &s->seal_arena, sizeof(*cc), _Alignof(KlHttpCorsConfig));
            if (!cc) {
                log_error("[hull:c] seal arena alloc(cors) failed");
                hl_serve_seal_abort(s, rt, prev_set);
                return -1;
            }
            kl_http_cors_init(cc);
            for (int i = 0; i < s->manifest.cors_origin_count; i++)
                kl_http_cors_add_origin(cc, s->manifest.cors_origins[i]);
            /* The cors_methods/cors_headers strings already live in
             * the seal arena (sealed manifest pointers); cc just
             * aliases them. */
            if (s->manifest.cors_methods)
                cc->allowed_methods = s->manifest.cors_methods;
            if (s->manifest.cors_headers)
                cc->allowed_headers = s->manifest.cors_headers;
            cc->allow_credentials = s->manifest.cors_credentials;
            if (s->manifest.cors_max_age > 0)
                cc->max_age_seconds = s->manifest.cors_max_age;
            s->cors_cfg = cc;
        }

        /* Resolve the module set BEFORE sealing the arena.  The
         * resolver writes its module set (admitted + optional-absent
         * bitsets) to s->module_set as a
         * scratch buffer, then we memdup it into the arena so the
         * sealed copy is what the runtime consults on every
         * require/import.  This closes the "manifest declared ->
         * resolved set sealed -> per-import check" loop:
         * a heap-write primitive that flips a bit in the bitset to
         * admit an undeclared module hits the mprotect-RO page and
         * faults. */
        {
            char err[HL_MODULE_RESOLVER_ERR_MAX] = {0};
            if (hl_module_resolver_resolve(&s->manifest, &s->module_set,
                                            err, sizeof(err)) != 0) {
                log_error("[hull:c] %s", err);
                hl_serve_seal_abort(s, rt, prev_set);
                return -1;
            }
            /* Aligned alloc + copy, NOT memdup: the set is a uint64_t bitset
             * needing 8-byte alignment, but memdup bump-allocates byte-aligned
             * (align=1). In this already-populated seal arena that lands the set
             * at an arbitrary offset, so every get_bit/count would do a
             * misaligned uint64_t load (UB; UBSan flags it on load). */
            HlResolvedModuleSet *resolved =
                sh_seal_arena_alloc(&s->seal_arena,
                                    sizeof(HlResolvedModuleSet),
                                    _Alignof(HlResolvedModuleSet));
            if (!resolved) {
                log_error("[hull:c] seal arena alloc(module_set) failed");
                hl_serve_seal_abort(s, rt, prev_set);
                return -1;
            }
            memcpy(resolved, &s->module_set, sizeof(HlResolvedModuleSet));
            rt->module_set = resolved;
        }

#ifdef HL_ENABLE_DUCKDB
        /* Install DuckDB's bounded file-access policy from the sealed manifest's
         * fs paths (mode B), into the arena, before it is mprotect-RO'd. */
        hl_serve_install_duckdb_fs_policy(s);
#endif

        if (sh_seal_arena_seal(&s->seal_arena) != 0) {
            log_error("[hull:c] seal arena mprotect failed");
            hl_serve_seal_abort(s, rt, prev_set);
            return -1;
        }
        s->manifest_sealed = 1;
        hl_posture_note_sealed();
        /* exec.run reads the declared commands from the sealed copy. */
        rt->exec_policy = s->manifest.exec.data;
        rt->exec_policy_len = s->manifest.exec.data ? s->manifest.exec.len : 0;

        log_debug("[hull:c] modules resolved: %d admitted",
                 hl_module_set_count(rt->module_set));
    } else {
        /* No manifest: resolve admits only the intrinsic core.  No
         * arena exists in this branch (nothing else to seal); the
         * resolved bitset stays in the heap-resident s->module_set.
         * That's fine because the attack surface a bitset seal
         * defends - flipping bits to admit an undeclared module -
         * needs a manifest with declarations to escalate FROM.
         * "intrinsics only" is already the floor. */
        char err[HL_MODULE_RESOLVER_ERR_MAX] = {0};
        if (hl_module_resolver_resolve(NULL, &s->module_set,
                                        err, sizeof(err)) != 0) {
            log_error("[hull:c] %s", err);
            return -1;
        }
        rt->module_set = &s->module_set;
        log_debug("[hull:c] modules resolved: %d admitted",
                 hl_module_set_count(rt->module_set));
    }

    if (s->cfg.verify_sig_path && hl_check_signed_policy(rt) != 0)
        return -1;
    /* hl_verify_startup passed at load, the signed policy now. */
    if (s->cfg.verify_sig_path)
        hl_posture_note_signature(!s->cfg.no_verify_platform);

    /* Validate the pre-manifest import tracker against the resolved
     * set.  Top-level Lua require / JS import statements run before
     * the gate is wired, so the gate records the canonical names it
     * let through during that window into rt->import_tracker_*.
     * Walking them here catches the silent-bypass case where an app
     * imports e.g. hull:db but never declares hull/db@1.  Reads
     * only - works against either the sealed (manifest path) or
     * unsealed (no-manifest path) bitset. */
    {
        char itrack_err[256] = {0};
        if (hl_import_tracker_validate(rt, rt->module_set,
                                        itrack_err, sizeof(itrack_err)) != 0) {
            log_error("[hull:c] %s", itrack_err);
            return -1;
        }
    }

    /* A build plugin runs under its preset: no capability section and only
     * pure modules (docs/buildcontext_design.md §9.1). */
    if (hl_build_plugin_fd() >= 0) {
        char bp_err[256] = "a build plugin must declare a manifest";
        if (!s->manifest_extracted ||
            hl_build_plugin_preset_check(&s->manifest, bp_err, sizeof bp_err) != 0) {
            log_error("[hull:c] build plugin: %s", bp_err);
            return -1;
        }
    }

    /* The manifest is applied: only now may the app take the terminal, and
     * only when it declared both `tui = true` and hull/tui (audit 31). */
    hl_tui_admit_resolved(s->manifest_sealed ? &s->manifest : NULL,
                          rt->module_set);

#ifdef HL_ENABLE_DB
    /* The stdlib's _hull_* tables move into the Hull-owned internal database
     * (or back, under --keep-internal-in-app-db): once the module set is
     * resolved and the signed policy checked, before the phase-2 sandbox
     * narrows file access (audit convergence §7.2). --no-migrate skips the
     * move, so it refuses to start while the tables have not been moved:
     * the stdlib would read an empty internal database (sessions, roles,
     * and TOTP enrolments gone - a password alone signed in). */
    if (rt->db_registry &&
        (s->cfg.no_migrate
             ? hl_db_internal_check_unmoved(rt->db_registry, s->cfg.keep_internal)
             : hl_db_internal_startup(rt->db_registry, s->cfg.keep_internal,
                                      hl_module_set_uses_internal_db(rt->module_set))) != 0)
        return -1;
#endif

    /* Wire CSP policy to runtime.
     * Default CSP is always active - even without app.manifest().
     * Explicit csp="custom" overrides; csp=false disables.
     * csp="<preset>" expands at startup; unknown names pass through
     * as literal CSP strings (see hl_csp_resolve docs above). */
    /* The input ceilings (manifest `limits`, hull/limits/input.h): JSON
     * depth / keys in both runtimes, RegExp source and normalize input in
     * QuickJS. Defaults when the app declared no manifest. */
    hl_runtime_apply_input_limits(rt, s->manifest_extracted ? &s->manifest : NULL);

    if (s->manifest.csp_set)
        rt->csp_policy = hl_csp_resolve(s->manifest.csp);
    else
        rt->csp_policy = HL_DEFAULT_CSP;  /* default */

#ifdef HL_ENABLE_WASM
    /* WASM gating. Two paths:
     *   - Modern: app declares `modules.compute = "1"` → admit.
     *   - Legacy: app declares `compute = true` (without modules block) → admit.
     * If the modules block is present, it is authoritative - the legacy
     * `compute = true` field is ignored. Otherwise fall back to legacy. */
    if (wasm_cache_ok) {
        int admit;
        if (s->manifest.modules_declared)
            admit = hl_module_set_contains_name(&s->module_set, "hull/compute");
        else
            admit = !s->manifest.present || s->manifest.compute;
        if (!admit) {
            rt->wasm_cache = NULL;
            /* The AOT mapped before the sandbox will not be used. */
            hl_cap_wasm_preload_drop(&wasm_cache);
            log_debug("[hull:c] compute not declared - compute.* disabled");
        }
    }

    /* Resolve three-tier WASM config: CLI > manifest > compile-time defaults */
    hl_resolve_wasm_config(rt, &s->manifest, &s->cfg);
#endif

    /* GPU gating mirrors the WASM rule above (runtime, on gpu_ctx_ok). */
    /* One decision with the app context (hl_gpu_manifest_admit, audit 46):
     * an invalid gpu.devices list refuses gpu even when `modules` names
     * hull/gpu. */
    int gpu_admit = hl_gpu_manifest_admit(&s->manifest, &s->module_set);
    if (gpu_ctx_ok && !gpu_admit) {
        rt->gpu_ctx = NULL;
        log_info("[hull:c] gpu not admitted (not declared, or gpu.devices "
                 "names no valid device) - gpu.* disabled");
    }
    /* The manifest's device allowlist and gpu.dynamic_shaders opt-in,
     * sealed with the rest of the policy below. */
    if (gpu_ctx_ok) {
        const HlVfs *shader_vfs = hl_app_context_app_vfs(s->app);
        int embedded = hl_vfs_embedded(shader_vfs);
        /* Only for an app admitted gpu.* (audit 46: the helper stayed up
         * for one that set the opt-in without hull/gpu). */
        int dynamic = hl_gpu_manifest_dynamic_shaders(&s->manifest,
                                                      &s->module_set);
        hl_gpu_ctx_apply_manifest(gpu_ctx, &s->manifest, gpu_admit,
                                  shader_vfs);
        if (embedded && dynamic)
            log_info("[hull:c] gpu.dynamic_shaders: runtime WGSL source is "
                     "compiled first in a helper process%s",
                     hl_gpu_helper_running() ? ""
                         : " (not running: such source is refused)");
        else
            hl_gpu_helper_stop();   /* no runtime source to check */
    } else {
        hl_gpu_helper_stop();
    }

    /* The declared commands: the one POLICY frame, from the sealed copy,
     * before the phase-2 sandbox (exec_broker.h). */
    if (hl_exec_broker_apply(s->manifest.exec.data,
                             s->manifest.exec.data ? s->manifest.exec.len : 0,
                             s->cfg.allow_degraded_sandbox, s->cfg.no_sandbox,
                             s->app_dir, s->state_dir[0] ? s->state_dir : NULL,
                             s->cfg.no_db ? NULL : rt->db_registry,
                             s->cfg.no_db ? NULL : s->cfg.db_path) != 0)
        return -1;

    /* Wire fs_cfg from manifest (if app declares fs.read OR fs.write
     * paths - both blob.* and fs.mmap need the cfg). The fs.read/fs.write grants
     * are COMPILED into the path-authorization policy (sec. 6): the
     * cap layer selects from it per op and opens under a held anchor. A no-grant
     * app leaves rt->fs_cfg NULL -> fs denied (unchanged fail-closed behavior). */
    memset(&s->fs_cfg_storage, 0, sizeof(s->fs_cfg_storage));
    s->fs_policy_storage = HL_FS_POLICY_INIT;
    /* s->state_dir was resolved with the manifest, above (the registry's
     * "@state/" DSNs needed it first). */
    if (s->manifest.fs_read_count > 0 || s->manifest.fs_write_count > 0) {
        const char *perr = NULL;
        if (hl_fs_policy_compile_manifest_ex(
                s->app_dir, s->state_dir[0] ? s->state_dir : NULL, &s->alloc,
                s->manifest.fs_read,  (size_t)s->manifest.fs_read_count,
                s->manifest.fs_write, (size_t)s->manifest.fs_write_count,
                &s->fs_policy_storage, &perr) != 0) {
            log_error("[hull:c] fs policy compile failed: %s", perr ? perr : "unknown");
            return -1;
        }
        s->fs_cfg_storage.base_dir = s->app_dir;
        s->fs_cfg_storage.base_len = strlen(s->app_dir);
        s->fs_cfg_storage.policy   = &s->fs_policy_storage;
        if (s->state_dir[0]) {
            s->fs_cfg_storage.state_dir = s->state_dir;
            s->fs_cfg_storage.state_len = strlen(s->state_dir);
        }
        rt->fs_cfg = &s->fs_cfg_storage;
    }

    /* Wire the kv.open allowlist policy (manifest kv.dynamic). Borrowed pointer
     * into the sealed manifest; the cap validator reads ->declared and fails
     * closed when absent. */
    if (!s->policy) {
        /* No manifest: the deny-everything policy, in read-only data. */
        static const HlManifest no_manifest;
        s->policy = &no_manifest;
    }
    rt->kv_policy = &s->policy->kv.dynamic;

    /* Wire the ssh.connect allowlist policy (manifest ssh). Same borrowed
     * pointer discipline as kv above; the check reads ->declared and fails
     * closed when absent. */
    rt->ssh_policy = &s->policy->ssh;

    /* Wire env_cfg from manifest (if app declares env vars) */
    memset(&s->env_cfg_storage, 0, sizeof(s->env_cfg_storage));
    if (s->manifest.env_count > 0) {
        s->env_cfg_storage.allowed = s->policy->env;
        s->env_cfg_storage.count   = s->manifest.env_count;
        rt->env_cfg = &s->env_cfg_storage;
    }

    /* Wire http_cfg from manifest (if app declares hosts) */
    memset(&s->http_cfg_storage, 0, sizeof(s->http_cfg_storage));
    memset(&s->client_tls_config, 0, sizeof(s->client_tls_config));
    s->client_tls_ctx = NULL;

    /* The outbound TLS trust anchor, resolved ONCE for every consumer.
     *
     * It used to be resolved inside the `hosts` block, which made it a
     * property of http.fetch. It is not: an SSH connection through a relay
     * (ssh.tunnel) is TLS to a host that has nothing to do with the
     * http.fetch allowlist, so a fleet tool that declares only `ssh` would
     * have had no trust anchor and no way to ask for one. Resolving it here
     * means --ca-bundle, --no-ca-bundle and the system/embedded ladder mean
     * the same thing for every outbound connection Hull makes. */
    /* A database or KV backend that dials out needs the anchor too - its
     * verify-full handshake reads it back through hl_ca_bundle_active - even
     * though it takes no context from here. */
    int wants_ctx  = s->manifest.hosts_count > 0 || s->manifest.ssh.tunnel.declared;
    int dials_data = hl_sandbox_manifest_has_network_db(&s->manifest)
                  || (!s->cfg.no_db && hl_sandbox_dsn_is_network(s->cfg.db_path));
    if (wants_ctx || dials_data) {
        /* The ladder (--no-ca-bundle, --ca-bundle, system store, embedded
         * bundle) is shared with serve_cli.c; see ca_trust.h. It also
         * publishes the anchor for the per-connection clients. */
        s->client_tls_ctx = hl_ca_trust_resolve(s->cfg.skip_ca_bundle,
                                                s->cfg.ca_bundle_override,
                                                &s->kl_alloc, NULL);
        if (!wants_ctx && s->client_tls_ctx) {
            hl_tls_ctx_destroy(s->client_tls_ctx);
            s->client_tls_ctx = NULL;
        }

        if (s->client_tls_ctx) {
            hl_tls_config_wire(&s->client_tls_config, s->client_tls_ctx);
            s->client_tls.cfg      = &s->client_tls_config;
            s->client_tls.verifies = !s->cfg.skip_ca_bundle;
            rt->client_tls         = &s->client_tls;
        }
    }
    /* The anchor is final: seal it before any connection reads it. */
    if (hl_ca_bundle_seal_active() != 0) {
        log_error("[hull:c] could not seal the CA trust anchor");
        return -1;
    }

    if (s->manifest.unix_socket_path_count > 0) {
        /* net.unix_socket.paths (hull/net/unix-socket): resolved against the
         * app and state directories now; sealed with the cap configs below. */
        char uerr[256];
        if (hl_unix_sock_resolve(&s->unix_sock_storage, s->policy->unix_socket_paths,
                                 s->policy->unix_socket_path_count, s->app_dir,
                                 s->state_dir[0] ? s->state_dir : NULL,
                                 uerr, sizeof uerr) != 0) {
            log_error("[hull:c] %s", uerr);
            return -1;
        }
        rt->unix_sockets = &s->unix_sock_storage;
    }
    if (s->manifest.hosts_count > 0 || s->manifest.http_unix_socket_count > 0) {
        /* http.unix_sockets (#1228): resolved against the app and state
         * directories now; the config, and so the set, is sealed below. */
        char uerr[256];
        if (hl_http_unix_resolve(&s->http_cfg_storage.unix_sockets,
                                 s->policy->http_unix_sockets,
                                 s->policy->http_unix_socket_count, s->app_dir,
                                 s->state_dir[0] ? s->state_dir : NULL,
                                 uerr, sizeof uerr) != 0) {
            log_error("[hull:c] %s", uerr);
            return -1;
        }
        s->http_cfg_storage.allowed_hosts     = s->policy->hosts;
        s->http_cfg_storage.count             = s->manifest.hosts_count;
        /* The app-wide default (manifest http.timeout_ms); 0 = 30 s. Each
         * call resolves it against its own option + ceiling. */
        s->http_cfg_storage.timeout_ms        = (int)s->manifest.http_timeout_ms;
        s->http_cfg_storage.max_response_size = KL_HTTP_CLIENT_DEFAULT_MAX_RESP;
        s->http_cfg_storage.tls               = s->client_tls_ctx
                                                ? &s->client_tls_config : NULL;

        /* Enable connection pooling and redirect following */
        if (s->cpool_ok == 0)
            s->http_cfg_storage.pool = &s->client_pool;
        s->http_cfg_storage.follow_redirects = 1;

        /* Enable client-side response decompression */
        if (s->comp_ctx)
            s->http_cfg_storage.decompress = &s->decompress_cfg;

        rt->http_cfg = &s->http_cfg_storage;
    }

    /* Wire smtp_cfg - shares same host allowlist and TLS context as HTTP */
    memset(&s->smtp_cfg_storage, 0, sizeof(s->smtp_cfg_storage));
    if (s->manifest.hosts_count > 0) {
        s->smtp_cfg_storage.allowed_hosts = s->policy->hosts;
        s->smtp_cfg_storage.host_count    = s->manifest.hosts_count;
        s->smtp_cfg_storage.timeout_ms    = HL_SMTP_DEFAULT_TIMEOUT_MS;
        s->smtp_cfg_storage.tls           = s->client_tls_ctx ? &s->client_tls_config : NULL;
        rt->smtp_cfg = &s->smtp_cfg_storage;
    }

    /* Model-2 async SMTP: admission cap from the pool worker count W (known at
     * wiring), the in-flight registry, and the immutable CA trust for per-worker
     * TLS: the anchor this invocation resolved (hl_ca_bundle_active - the
     * embedded bundle unless --ca-bundle or the system store was chosen). Its
     * bytes are static .rodata or owned by cacert.c for the process, so they
     * outlive pool_free() with no lifetime work. With no usable anchor ca_buf
     * stays NULL: a message that asks for TLS then fails closed
     * (tls_config_missing) rather than trusting a different anchor. */
#ifdef HL_ENABLE_HTTP_CLIENT
    {
        int workers = s->cfg.num_workers > 0 ? s->cfg.num_workers
                                             : HL_THREAD_POOL_WORKERS;
        const unsigned char *ca_buf = NULL; size_t ca_len = 0;
        if (hl_ca_bundle_active(&ca_buf, &ca_len) != 0) {
            ca_buf = NULL;
            ca_len = 0;
        }
        hl_smtp_server_ctx_init(&s->smtp_async_storage, workers,
                                ca_buf, ca_len, &s->kl_alloc);
        s->smtp_async_ok = 1;
        rt->smtp_async = &s->smtp_async_storage;
    }
#endif

    /* Every cap config is wired: copy them into sealed memory and point the
     * runtime there (policy_seal.h). Fatal like every other policy seal. */
    if (hl_policy_seal_cap_configs(rt, &s->cfg_arena) != 0) {
        log_error("[hull:c] could not seal the capability configs");
        return -1;
    }
    s->cfg_sealed = 1;

    /* Then the roots that point at all of it: the runtime's policy span and
     * the GPU device allowlist (cap/policy_seal.h). */
    if (hl_policy_seal_runtime(rt) != 0) {
        log_error("[hull:c] could not seal the runtime's policy");
        return -1;
    }
    if (gpu_ctx_ok && hl_policy_page_seal(gpu_ctx) != 0) {
        log_error("[hull:c] could not seal the GPU device allowlist");
        return -1;
    }
#ifdef HL_ENABLE_DB
    if (rt->db_registry && hl_db_registry_seal(rt->db_registry) != 0) {
        log_error("[hull:c] could not seal the database registry's policy");
        return -1;
    }
#endif

    return 0;
}

/* Cleanup if a phase fails after wire_caps has succeeded. */
static void hl_serve_undo_caps(HlServerState *s)
{
    /* Close the fs policy's held anchor fds + free its entries (idempotent;
     * resets to HL_FS_POLICY_INIT). Uses &s->alloc, still live here. */
    hl_fs_policy_free(&s->fs_policy_storage);
    /* hl_manifest_free is a safe no-op on a sealed manifest (the
     * `sealed` flag short-circuits the per-string free walk). */
    hl_manifest_free(&s->manifest);
    s->manifest_extracted = 0;
    /* client_tls_ctx is left to hl_serve_cleanup, which frees it after the
     * runtime that may still hold a stream on it. */
    /* The sealed manifest arena is NOT unmapped here: hl_serve_cleanup,
     * which always runs after this, still frees the pool and the server
     * while rt->module_set and the cap configs point into it. It is
     * destroyed last, at the end of hl_serve_cleanup. */
}

/* Phase 2: apply the OS-level sandbox built from the resolved manifest. */
static int hl_serve_prebind_listener(HlServerState *s);   /* #1226 */

static int hl_serve_apply_sandbox(HlServerState *s)
{
#ifdef HL_ENABLE_WASM
    /* A WASM watchdog the top level started is stopped, so only this thread
     * exists when phase 2 applies (audit 43); the next arm restarts it. */
    hl_wasm_watchdog_quiesce();
#endif
    {
        /* An app that will serve binds its listener now, before phase 2
         * (#1226); a main-only CLI binds nothing. */
        HlRuntime *prt = hl_app_context_runtime(s->app);
        int serves = !(prt && prt->vt && prt->vt->has_main && prt->vt->has_main(prt)
                       && (!prt->vt->has_server_handlers
                           || !prt->vt->has_server_handlers(prt)));
        if (serves && hl_serve_prebind_listener(s) != 0) return -1;
    }
    /* Step 1 of the security posture, while /proc and the prctl reads are
     * still allowed (M3). The executable is hashed only when a receipt or
     * the hardened profile will name it. */
    hl_posture_init(&s->posture);
    hl_posture_prepare(&s->posture, 1,
                       s->cfg.security_receipt_fd >= 0 ||
                       s->profile == HL_PROFILE_HARDENED);
    if (!s->cfg.no_sandbox) {
        HlSandboxPolicy sandbox_policy;
        hl_sandbox_policy_from_manifest(&sandbox_policy, &s->manifest);
        sandbox_policy.allow_degraded = s->cfg.allow_degraded_sandbox;
        sandbox_policy.require_kernel = s->cfg.require_sandbox;

        /* The `-d` default DSN lives in cfg, not the manifest, so
         * hl_sandbox_policy_from_manifest can't see it. A `-d postgres://...`
         * (or `-d $DATABASE_URL`) app needs outbound network to reach its DB;
         * grant it here so a DB-only app isn't SIGKILLed on connect. */
        hl_sandbox_policy_add_default_dsn(&sandbox_policy,
                                          s->cfg.no_db ? NULL : s->cfg.db_path);
#ifdef HL_ENABLE_HTTP_CLIENT
        /* http.unix_sockets, resolved (#1228): the sockets the kernel grant
         * names. The pointers into the sealed config outlive the apply. */
        const char *usock[HL_HTTP_UNIX_MAX];
        {
            HlRuntime *urt = hl_app_context_runtime(s->app);
            const HlHttpUnixSet *us = urt && urt->http_cfg ? &urt->http_cfg->unix_sockets : NULL;
            int un = us ? us->count : 0;
            for (int k = 0; k < un; k++) usock[k] = us->resolved[k];
            sandbox_policy.unix_sockets      = un ? usock : NULL;
            sandbox_policy.unix_socket_count = un;
        }
#endif
        /* net.unix_socket.paths, resolved: the sockets the kernel grant names (a
         * wildcard entry as a pattern). The sealed set outlives the apply. */
        const char *lsock[HL_UNIX_SOCK_MAX];
        {
            HlRuntime *lrt = hl_app_context_runtime(s->app);
            const HlUnixSockSet *ls = lrt ? lrt->unix_sockets : NULL;
            int ln = ls ? ls->count : 0;
            for (int k = 0; k < ln; k++) lsock[k] = ls->resolved[k];
            sandbox_policy.local_sockets      = ln ? lsock : NULL;
            sandbox_policy.local_socket_count = ln;
        }
#ifdef HL_ENABLE_DB
        {
            HlRuntime *irt = hl_app_context_runtime(s->app);
            sandbox_policy.internal_db_path =
                irt ? hl_db_internal_sandbox_path(irt->db_registry) : NULL;
        }
#endif
        sandbox_policy.state_dir = s->state_dir[0] ? s->state_dir : NULL;

        /* CLI-mode apps (app.main registered) never accept inbound
         * connections - narrow the sandbox accordingly. The runtime
         * vtable's has_main was populated in mod_app.c at app-load time,
         * so this check is purely informational here. */
        HlRuntime *rt = hl_app_context_runtime(s->app);
        int has_main_only = rt && rt->vt
            && rt->vt->has_main && rt->vt->has_main(rt)
            && (!rt->vt->has_server_handlers
                || !rt->vt->has_server_handlers(rt));
        if (has_main_only) {
            /* Pure CLI app (main, no handlers) doesn't accept inbound
             * connections. Init-then-serve apps still need bind+listen
             * so the server loop can run after main returns. */
            sandbox_policy.network_inbound = 0;
        }
        /* A built app.main tool that keeps everything under its state
         * directory needs nothing from its working directory (gap 3, PR 3):
         * run it from anywhere, ~ and / included. Never in dev mode, which
         * reads the source from disk. */
        sandbox_policy.rootless = has_main_only &&
                                  hl_vfs_embedded(hl_app_context_app_vfs(s->app)) &&
                                  hl_sandbox_manifest_rootless_ok(&s->manifest) &&
                                  hl_sandbox_rootless_db_ok(s->cfg.no_db ? NULL : s->cfg.db_path,
                                                            s->app_dir,
                                                            s->state_dir[0] ? s->state_dir : NULL);
        if (sandbox_policy.rootless)
            log_debug("[hull:c] rootless: nothing is granted on %s", s->app_dir);

        if (hl_sandbox_apply(&sandbox_policy, s->app_dir,
                              s->cfg.no_db ? NULL : hl_sandbox_db_path(s->cfg.db_path),
                              s->cfg.tls_cert_path, s->cfg.tls_key_path) != 0) {
            log_error("[hull:c] sandbox enforcement failed");
            return -1;
        }
    } else {
        log_warn("[hull:c] kernel sandbox disabled (--no-sandbox)");
    }
    /* Step 2: what took effect, read back; `hardened` refuses here, before
     * any request or app.main and before any thread is started. */
    hl_sandbox_posture(&s->posture);
    if (hl_posture_admit_or_refuse(&s->posture, s->profile,
                                   s->cfg.security_receipt_fd) != 0)
        return -1;
    /* Watchdog threads from here on are born inside the sandbox. */
    hl_run_watchdog_release();
    hl_async_pool_release();
    return 0;
}

/* ── Request concurrency (audit convergence §6.4) ────────────────────── */

/* A connection whose entry is still recorded: Keel frees its response's
 * header buffer when it releases the slot and allocates it again only when
 * the slot's next request starts, so a released (closed) connection reads
 * NULL here until then - and a new request on the slot replaces the entry
 * anyway. */
static int hl_serve_conc_alive(const void *conn, void *user)
{
    (void)user;
    const KlHttpResponse *res = kl_http_conn_response_const((const KlHttpConn *)conn);
    return res && res->hdr_buf != NULL;
}

/* The client key of @p req: the TCP peer, or - when the peer is one of the
 * manifest's limits.trusted_proxies - the last X-Forwarded-For entry (the
 * stdlib's _request.client_ip rule). Returns -1 when there is no address
 * (a UNIX socket, a closed connection): not limited. */
static int hl_serve_conc_key(HlServerState *s, const KlHttpRequest *req, HlReqKey *key)
{
    KlHttpConn *conn = kl_http_request_conn(req);
    const KlSockAddr *pa = conn ? kl_http_conn_peer_addr(conn) : NULL;
    if (!pa) return -1;
    KlAddrFamily fam = kl_sockaddr_family(pa);
    if (fam != KL_AF_INET && fam != KL_AF_INET6) return -1;
    char peer[KL_SOCKADDR_STRLEN];
    if (kl_sockaddr_format_ip(pa, peer, sizeof peer) < 0) return -1;
    char peer_v4[KL_SOCKADDR_STRLEN];   /* a dual-stack listener maps IPv4 peers */
    if (s->manifest.limits.trusted_proxy_count > 0 &&
        hl_host_match_any(s->manifest.limits.trusted_proxies,
                          s->manifest.limits.trusted_proxy_count,
                          hl_conn_peer_ip(peer, peer_v4, sizeof peer_v4))) {
        /* The last X-Forwarded-For header: a proxy appends to it. */
        const char *xff = NULL;
        size_t xff_len = 0;
        for (int i = 0; i < req->num_headers; i++) {
            if (req->headers[i].name_len == 15 &&
                kl_ascii_strncasecmp(req->headers[i].name, "x-forwarded-for", 15) == 0) {
                xff = req->headers[i].value;
                xff_len = req->headers[i].value_len;
            }
        }
        char client[64];
        if (xff && hl_req_xff_last(xff, xff_len, client, sizeof client) &&
            hl_req_key_from_ip(client, key) == 0)
            return 0;
    }
    return hl_req_key_from_ip(peer, key);
}

/* The manifest route limit that covers @p req, or -1. The pattern is the
 * app's own route pattern ("/users/:id", matched through Keel's router) or
 * a path prefix ending in slash-star. */
static int hl_serve_conc_route(HlServerState *s, const KlHttpRequest *req,
                               const KlHttpRoute *route)
{
    for (int i = 0; i < s->manifest.limits.route_count; i++) {
        const char *pat = s->manifest.limits.route_patterns[i];
        if (route && route->pattern && strcmp(route->pattern, pat) == 0)
            return i;
        if (hl_req_route_match(pat, req->path, req->path_len))
            return i;
    }
    return -1;
}

/* Pre-body middleware, registered first: admit the request or answer it
 * 429 (the client is at its per-IP limit) / 503 (the route is at its limit)
 * with Retry-After, before the body is read or any script runs. A
 * WebSocket upgrade to a WebSocket route is not counted: after its 101 the
 * connection is the socket's, not a request in flight. */
static int hl_serve_conc_mw(KlHttpRequest *req, KlHttpResponse *res, void *user_data)
{
    HlServerState *s = (HlServerState *)user_data;
    KlHttpConn *conn = kl_http_request_conn(req);
    if (!s || !s->req_limiter_on || !conn) return 0;

    KlHttpRoute *route = NULL;
    KlHttpParam params[KL_HTTP_ROUTER_MAX_PARAMS];
    int nparams = 0;
    kl_http_router_match(&s->server.router, req->method, req->method_len,
                         req->path, req->path_len, &route, params, &nparams);
    if (route && route->ws_config) {
        const char *up = kl_http_request_header(req, "upgrade");
        if (up && kl_ascii_strncasecmp(up, "websocket", 9) == 0) {
            hl_req_limit_release(&s->req_limiter, conn);
            return 0;
        }
    }

    HlReqKey key;
    if (hl_serve_conc_key(s, req, &key) != 0) {
        hl_req_limit_release(&s->req_limiter, conn);
        return 0;
    }
    int rc = hl_req_limit_admit(&s->req_limiter, conn, &key,
                                hl_serve_conc_route(s, req, route));
    if (rc == HL_REQ_ADMIT) return 0;

    const char *msg = rc == HL_REQ_REFUSE_CLIENT
        ? "Too Many Requests: this client has too many requests in flight\n"
        : "Service Unavailable: this route has too many requests in flight\n";
    char retry[16];
    snprintf(retry, sizeof retry, "%d", HL_REQ_RETRY_AFTER_S);
    kl_http_response_status(res, rc == HL_REQ_REFUSE_CLIENT ? 429 : 503);
    kl_http_response_header(res, "Retry-After", retry);
    kl_http_response_header(res, "Content-Type", "text/plain; charset=utf-8");
    kl_http_response_body_borrow(res, msg, strlen(msg));
    return 1;
}

/* Size the table and register the middleware, first in the chain. The per-IP
 * cap: --max-requests-per-ip, else the manifest's limits.per_ip_concurrency,
 * else half the connection limit (hl_req_per_ip_default); 0 turns it off. */
static int hl_serve_wire_concurrency(HlServerState *s)
{
    int cap = s->cfg.max_connections > 0 ? s->cfg.max_connections : HL_DEFAULT_MAX_CONN;
    uint32_t per_ip = hl_req_per_ip_default(cap);
    if (s->cfg.max_req_per_ip >= 0)
        per_ip = (uint32_t)s->cfg.max_req_per_ip;
    else if (s->manifest.limits.per_ip_set)
        per_ip = s->manifest.limits.per_ip;
    int routes = s->manifest.limits.route_count;
    if (per_ip == 0 && routes == 0) {
        log_info("[hull:c] request concurrency: no per-client cap");
        return 0;
    }
    if (hl_req_limit_init(&s->req_limiter, cap, per_ip,
                          s->manifest.limits.route_max, routes) != 0) {
        log_error("[hull:c] out of memory for the request concurrency table");
        return -1;
    }
    s->req_limiter.alive = hl_serve_conc_alive;
    s->req_limiter_on = 1;
    if (kl_http_server_use(&s->server, "*", "/*", hl_serve_conc_mw, s) != 0) {
        log_error("[hull:c] could not register the concurrency limit; refusing to start");
        return -1;
    }
    log_info("[hull:c] request concurrency: %u per client%s, %d route limit(s)%s",
             (unsigned)per_ip, per_ip ? "" : " (off)", routes,
             s->manifest.limits.trusted_proxy_count
                 ? ", X-Forwarded-For from trusted proxies" : "");
    return 0;
}

/* Phase 3: CORS + route wiring + static + agent API. */
static int hl_serve_wire_routes(HlServerState *s)
{
    /* The connection middleware first: it marks the request head complete
     * before the concurrency middleware may answer 429 / 503. */
    if (hl_serve_wire_conn_limit(s) != 0)
        return -1;
    if (hl_serve_wire_concurrency(s) != 0)
        return -1;
    HlRuntime *rt = hl_app_context_runtime(s->app);
    const HlVfs *app_vfs = hl_app_context_app_vfs(s->app);
    if (s->cors_cfg) {
        /* CORS config was built and sealed in hl_serve_wire_caps -
         * the pointer is mprotect-RO and outlives the server.  Earlier
         * versions stack-allocated this struct here and passed its
         * address to kl_http_server_use; the moment this function returned
         * the pointer dangled (Keel later dereferenced into whatever
         * the stack had been reused for). */
        if (kl_http_server_use(&s->server, "*", "/*", kl_http_cors_middleware,
                               s->cors_cfg) != 0) {
            /* A CORS middleware that did not register would leave the
             * app answering without its policy: refuse to start. */
            log_error("[hull:c] could not register the CORS middleware; refusing to start");
            return -1;
        }
        log_info("[hull:c] CORS enabled (%d origin(s), sealed)",
                 s->manifest.cors_origin_count);
    }

    /* Wire routes into Keel (after sandbox is applied) */
    if (rt->vt->wire_routes_server(rt, &s->server, track_route_alloc) != 0) {
        return -1;
    }

    /* Auto-register static file serving (after sandbox is applied).
     *
     * The middleware activates when the app has any static/ content
     * OR the platform VFS ships stdlib assets under static/hull/
     * (e.g. when an htmx widget module is linked in). Either trigger
     * is enough - the lookup tries app VFS first, then stdlib VFS,
     * then dev-mode filesystem. */
    {
        const HlVfs *platform_vfs = hl_app_context_platform_vfs(s->app);
        int has_app_static = hl_vfs_has_prefix(app_vfs, "static/");
        if (!has_app_static) {
            char static_dir[4096];
            snprintf(static_dir, sizeof(static_dir), "%s/static", s->app_dir);
            struct stat sdir;
            if (stat(static_dir, &sdir) == 0 && S_ISDIR(sdir.st_mode))
                has_app_static = 1;
        }
        int has_stdlib_static = platform_vfs
            && hl_vfs_has_prefix(platform_vfs, "static/hull/");
        if (has_app_static || has_stdlib_static) {
            HlStaticCtx *sctx = track_route_alloc(sizeof(HlStaticCtx));
            if (!sctx) {
                log_error("[hull:c] out of memory registering static file serving");
                return -1;
            }
            sctx->vfs = hl_app_context_app_vfs(s->app);
            sctx->stdlib_vfs = has_stdlib_static ? platform_vfs : NULL;
            if (kl_http_server_use(&s->server, "GET", "/static/*",
                                   hl_static_middleware, sctx) != 0) {
                log_error("[hull:c] could not register static file serving; refusing to start");
                return -1;
            }
        }
    }

    /* Register agent diagnostic endpoints (opt-in via --agent-api) */
    s->agent_api_ctx = (HlAgentApiCtx){ .app_dir = s->app_dir,
                                        .db_path = s->cfg.no_db ? NULL : s->cfg.db_path,
                                        .app     = s->app };
    if (s->cfg.agent_api_mode) {
        /* Unauthenticated (schema, migrate, errors): loopback only. With
         * -b 0.0.0.0 they were reachable from the network. */
        const char *b = s->cfg.bind_addr ? s->cfg.bind_addr : "";
        if (strcmp(b, "127.0.0.1") != 0 && strcmp(b, "::1") != 0 &&
            strcmp(b, "localhost") != 0 && strncmp(b, "127.", 4) != 0) {
            log_error("[hull:c] --agent-api serves unauthenticated endpoints "
                      "and needs a loopback bind (got -b %s)", b);
            return -1;
        }
        if (hl_agent_api_register(&s->server, &s->agent_api_ctx) != 0) {
            log_error("[hull:c] could not register the agent API; refusing to start");
            return -1;
        }
    }
    return 0;
}

/* The VM thread runs a frame's Hull code while the loop thread waits in it:
 * Keel's execution context is handed over and back with the baton (Keel 4:
 * a kl_async_* call from a thread that does not hold it is a contract
 * violation, asserted in KEEL_DEBUG builds). One VM thread, one hand-off at
 * a time: the previous owner is kept here between enter and leave. */
static KlHttpServerExecOwner serve_vmt_exec_prev;
static void serve_vmt_exec_enter(void *ud)
{
    serve_vmt_exec_prev = kl_http_server_exec_transfer_in((KlHttpServer *)ud);
}
static void serve_vmt_exec_leave(void *ud)
{
    kl_http_server_exec_transfer_out((KlHttpServer *)ud, serve_vmt_exec_prev);
}

/* --vm-thread (cap/vm_thread.h): the runtime's thread_switch hook, in the
 * shape the VM thread calls it. */
static void serve_vmt_thread_switch(void *ud)
{
    HlRuntime *rt = (HlRuntime *)ud;
    if (rt->vt->thread_switch) rt->vt->thread_switch(rt);
}

/* Start the VM thread when --vm-thread or the manifest's limits.vm_thread
 * asks for it. Runs after the kernel sandbox is applied (a thread inherits
 * the seccomp filter and the Landlock domain only from the thread that
 * creates it) and after the routes are wired, right before the loop. -1
 * only when it was asked for and could not be started. */
static int hl_serve_start_vm_thread(HlServerState *s)
{
    /* HULL_VM_THREAD=1 is --vm-thread for a whole environment (an operator's
     * knob, and how `make e2e-vm-thread-all` runs every suite with it). */
    const char *env = getenv("HULL_VM_THREAD");
    int env_on = env && *env && strcmp(env, "0") != 0;
    if (!s->cfg.vm_thread && !s->manifest.vm_thread && !env_on) return 0;
    HlRuntime *rt = hl_app_context_runtime(s->app);
    HlRunWatch *watch = rt->vt->run_watch ? rt->vt->run_watch(rt) : NULL;
    if (!watch) {
        log_error("[hull:vm-thread] the %s runtime has no run watch; "
                  "--vm-thread is not available", rt->vt->name);
        return -1;
    }
    HlVmThreadConfig vc;
    memset(&vc, 0, sizeof vc);
    vc.watch = watch;
    vc.grace_ms = s->cfg.vm_thread_grace_ms >= 0
        ? (uint32_t)s->cfg.vm_thread_grace_ms
        : s->manifest.vm_thread_grace_ms;          /* 0 = the default */
    if (vc.grace_ms == 0) vc.grace_ms = HL_VMT_DEFAULT_GRACE_MS;
    if (s->cfg.vm_thread_ceiling_ms >= 0)
        vc.ceiling_ms = (uint32_t)s->cfg.vm_thread_ceiling_ms;   /* 0 = never */
    else if (s->manifest.vm_thread_ceiling_ms > 0)
        vc.ceiling_ms = s->manifest.vm_thread_ceiling_ms;
    else
        vc.ceiling_ms = HL_VMT_DEFAULT_CEILING_MS;
    /* Standby answers new connections only on a plaintext listener. */
    vc.listen_fd = s->server_tls_ctx ? NULL : &s->server.listen_fd;
    vc.server_running = &s->server.running;
    vc.server_draining = &s->server.draining;
    vc.drain_ms = s->cfg.drain_timeout > 0 ? (uint32_t)s->cfg.drain_timeout : 0;
    vc.thread_switch = serve_vmt_thread_switch;
    vc.switch_ud = rt;
    vc.exec_enter = serve_vmt_exec_enter;
    vc.exec_leave = serve_vmt_exec_leave;
    vc.exec_ud = &s->server;
    if (hl_vmt_create(&s->vm_thread, &vc) != 0) {
        log_error("[hull:vm-thread] could not start the VM thread");
        return -1;
    }
    rt->vm_thread = s->vm_thread;
    log_info("[hull:c] VM thread on: a run stuck %u ms past its deadline is "
             "abandoned (503); exit after %u ms stuck%s",
             vc.grace_ms, vc.ceiling_ms,
             vc.ceiling_ms ? "" : " (never)");
    return 0;
}

/* Join the VM thread (idempotent). The loop has returned, so no run is in
 * progress; teardown then runs every VM callback on this thread, exactly as
 * without --vm-thread. */
static void hl_serve_stop_vm_thread(HlServerState *s)
{
    if (!s->vm_thread) return;
    HlRuntime *rt = s->app ? hl_app_context_runtime(s->app) : NULL;
    if (rt) rt->vm_thread = NULL;
    hl_vmt_destroy(s->vm_thread);
    s->vm_thread = NULL;
}

/* The "listening" line, from the loop's first turn: kl_http_server_run binds
 * and listens before it loops, so this runs only once the server really is
 * listening, and names the bound port (a -p 0 included). Logged before the
 * run, it claimed a server that then failed to bind. */
static void hl_serve_log_listening(void *user)
{
    HlServerState *s = (HlServerState *)user;
    HlRuntime *rt = hl_app_context_runtime(s->app);
    int port = kl_http_server_bound_port(&s->server);
    log_info("[hull:c] listening on %s://%s:%d (%s runtime)",
             s->server_tls_ctx ? "https" : "http",
             s->cfg.bind_addr, port > 0 ? port : s->cfg.port, rt->vt->name);
}

/* The socket provider the server uses: the conn-limit decorator when it is
 * installed, else the built-in one. */
static const KlSocketProvider *hl_serve_sockets(HlServerState *s)
{
    if (s->server.config.sockets) return s->server.config.sockets;
#ifdef _WIN32
    return kl_socket_provider_winsock();
#else
    return kl_socket_provider_posix();
#endif
}

/* Bind and listen on -b / -p before the phase-2 sandbox (#1226) and hand the
 * socket to Keel as an adopted listen_fd, read by kl_http_server_run. Keel
 * itself binds only when the run starts, after phase 2, so without this the
 * sandbox had to allow bind(2) - any address, any port - for the server's
 * whole life. With it nothing binds after phase 2, and the sandbox refuses
 * every bind (HlSandboxPolicy.allow_bind 0). Mirrors Keel's own TCP bind
 * (kl_http_server_bind_tcp): close-on-exec, SO_REUSEADDR, best-effort
 * SO_REUSEPORT, dual-stack on an IPv6 address, backlog 128. Called only for
 * an app that will serve: a main-only CLI binds no port. */
static int hl_serve_prebind_listener(HlServerState *s)
{
    if (s->prebound) return 0;
    const KlSocketProvider *sp = hl_serve_sockets(s);
    const KlSocketOps *o = sp ? sp->ops : NULL;
    if (!o || !o->socket || !o->bind || !o->listen || !o->close) {
        log_error("[hull:c] the socket provider cannot bind a listener");
        return -1;
    }
    const char *addr = s->cfg.bind_addr ? s->cfg.bind_addr : "127.0.0.1";
    KlSockAddr sa;
    if (s->cfg.port < 0 || s->cfg.port > 65535 ||
        kl_sockaddr_parse(&sa, addr, (uint16_t)s->cfg.port) != 0) {
        log_error("[hull:c] invalid bind address '%s'", addr);
        return -1;
    }
    int v6 = kl_sockaddr_family(&sa) == KL_AF_INET6;
    KlSocketHandle fd = o->socket(sp->context, v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
    if (!kl_handle_valid(fd)) {
        log_error("[hull:c] socket: %s", strerror(errno));
        return -1;
    }
    /* Keel adopts only listen_fd > 0 (0 means "none"): started with stdin
     * closed, the socket is descriptor 0 and Keel would bind its own after
     * the sandbox, where the bind is refused. Move it up (audit). */
    if (fd == 0) {
        int up = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        (void)o->close(sp->context, fd);
        if (up < 0) {
            log_error("[hull:c] socket: %s", strerror(errno));
            return -1;
        }
        fd = (KlSocketHandle)up;
    }
    if (o->set_cloexec) o->set_cloexec(sp->context, fd);
    if (o->set_reuseaddr) (void)o->set_reuseaddr(sp->context, fd, 1);
    if (o->set_reuseport) (void)o->set_reuseport(sp->context, fd, 1);
    if (v6 && o->set_ipv6only) (void)o->set_ipv6only(sp->context, fd, 0);
    if (o->bind(sp->context, fd, &sa) != 0) {
        log_error("[hull:c] bind failed on %s:%d: %s", addr, s->cfg.port, strerror(errno));
        (void)o->close(sp->context, fd);
        return -1;
    }
    if (o->listen(sp->context, fd, 128) != 0) {
        log_error("[hull:c] listen %s:%d: %s", addr, s->cfg.port, strerror(errno));
        (void)o->close(sp->context, fd);
        return -1;
    }
    s->prebound_fd = fd;
    s->prebound = 1;
    s->server.config.listen_fd = fd;
    return 0;
}

/* Phase 4: enter the event loop until the server stops. -1 when the server
 * could not start (the bind failed, the port is taken) or the loop failed,
 * so the process exits non-zero instead of 0 for a server that never ran. */
static int hl_serve_run(HlServerState *s)
{
    if (kl_timer_add(&s->server.ev, 0, hl_serve_log_listening, s) < 0)
        hl_serve_log_listening(s);   /* no timer: say it now, as before */

    s->run_entered = 1;   /* Keel owns the adopted listener from here */
    int rc = kl_http_server_run(&s->server);
    /* A run that ended before Keel adopted the listener (a stop asked for
     * during start-up, a failed getsockname) leaves it Hull's: Keel sets
     * bound_port only once it has adopted it, and closes only the listener
     * it holds (audit). */
    if (s->prebound && s->server.bound_port == 0 &&
        s->server.listen_fd != s->prebound_fd) {
        const KlSocketProvider *sp = hl_serve_sockets(s);
        if (sp && sp->ops && sp->ops->close)
            (void)sp->ops->close(sp->context, s->prebound_fd);
        s->prebound = 0;
    }
    if (rc < 0)
        log_error("[hull:c] server exited with error: %s",
                  kl_strerror(s->server.last_error));

    log_info("[hull:c] server stopped");
    return rc < 0 ? -1 : 0;
}

/* Teardown step one (audit 14 G1 / audit 15): stop what the runtime holds on
 * the loop outside a request - detached ops, WebSocket clients - while the
 * runtime, the loop and the server are all alive. Idempotent. */
static void hl_serve_stop_runtime_async(HlServerState *s)
{
    HlRuntime *rt = s->app ? hl_app_context_runtime(s->app) : NULL;
    if (rt && rt->vt && rt->vt->stop_async)
        rt->vt->stop_async(rt);
}

/* Free the Keel server BEFORE the runtime (audit 14 G1 / audit 15). Its
 * teardown cancels every op still suspended on a connection (a handler
 * parked on hull.sleep or a fetch past the drain deadline) and closes every
 * connection still open, a WebSocket's on_close included: all of it calls
 * into the runtime, which hl_app_context_free used to have freed already.
 * It also destroys the server TLS context it owns, after the connections'
 * close_notify. The async / net wraps lent to the runtime are orphaned
 * first, so a finalizer that later deregisters a watcher or cancels a timer
 * reaches no freed loop. */
static void hl_serve_free_server(HlServerState *s)
{
    if (!s->server_init) return;
    hl_serve_stop_runtime_async(s);
    if (s->async_ctx) hl_async_backend_keel_orphan(s->async_ctx);
    if (s->net_ctx) hl_net_backend_keel_orphan(s->net_ctx);
    /* A listener bound for a run that never started is still Hull's
     * (#1226); once the run was entered Keel adopted and closes it. */
    if (s->prebound && !s->run_entered) {
        const KlSocketProvider *sp = hl_serve_sockets(s);
        if (sp && sp->ops && sp->ops->close)
            (void)sp->ops->close(sp->context, s->prebound_fd);
        s->server.config.listen_fd = 0;
    }
    s->prebound = 0;
    kl_http_server_free(&s->server);
    s->server_init = 0;
    s->server_tls_ctx = NULL;   /* the server destroyed it */
    s->req_limiter_on = 0;
    hl_req_limit_free(&s->req_limiter);
    s->conn_sweep_timer = -1;   /* the server freed its timers */
    hl_serve_conn_limit_free(s);
}

/* Free the worker pool with every running db.async op told to stop: its
 * budget trips at the next charge, so an op waiting on a silent server does
 * not hold the join (audit 27). */
static void serve_pool_free(HlAsyncBackendPool *pool)
{
#ifdef HL_ENABLE_DB
    hl_db_op_shutdown(1);
#endif
    hl_async_backend()->pool_free(pool);
#ifdef HL_ENABLE_DB
    hl_db_op_shutdown(0);
#endif
}

/* Phase 5: tear down all resources after the event loop returns. */
static void hl_serve_teardown_after_serve(HlServerState *s)
{
    /* Step 0 (--vm-thread): the VM comes back to this thread before
     * anything below calls into it. */
    hl_serve_stop_vm_thread(s);

    /* Model-2 async SMTP shutdown, PASS 1 (before pool_free): stop new SMTP
     * submissions and request cancellation of every in-flight op, so a running
     * transport observes the shutdown and terminates promptly instead of blocking
     * the join for its full network deadline. Registry-preserving. Runs while the
     * runtime + net/server contexts are still valid. */
#ifdef HL_ENABLE_HTTP_CLIENT
    if (s->smtp_async_ok)
        hl_smtp_server_request_cancel_all(&s->smtp_async_storage);
#endif

    /* Free thread pool BEFORE server - join workers, drain queues while
     * server infrastructure (connections, event loop) is still valid. A
     * finished op's done_fn runs here (its continuation resumes), a queued
     * one's cancel_fn releases it; the runtime stops seeing the pool first,
     * so code resumed now cannot submit to a pool being freed, and is marked
     * shutting down first, so a cancelled timer handler is not rescheduled
     * onto a loop that is going away (audit 16). */
    /* The command broker while the loop is alive (its watcher is on it):
     * it kills its children; a pending exec.run is cancelled below with its
     * connection or detached op (design §7, step 1). */
    hl_exec_broker_stop();
    if (s->thread_pool) {
        HlRuntime *rt = s->app ? hl_app_context_runtime(s->app) : NULL;
        if (rt) { rt->thread_pool = NULL; rt->shutting_down = 1; }
        serve_pool_free(s->thread_pool);
        s->thread_pool = NULL;
    }

    /* PASS 2 (after pool_free): workers are joined + terminals published. Unlink
     * and release each remaining SMTP op exactly once (cancel the parked
     * continuation via the net/async seam, drop the retained runtime ref). Still
     * before hl_app_context_free below, so cont->cancel touches a live runtime. */
#ifdef HL_ENABLE_HTTP_CLIENT
    if (s->smtp_async_ok)
        hl_smtp_server_sweep(&s->smtp_async_storage);
#endif

    /* Detached fetches go before the client pool their connections came
     * from. */
    hl_serve_stop_runtime_async(s);

    /* Free client connection pool (closes idle connections) */
    if (s->cpool_ok == 0) {
        kl_http_client_pool_free(&s->client_pool);
        s->cpool_ok = -1; /* mark freed */
    }

    /* The server, with the runtime still alive (see hl_serve_free_server). */
    hl_serve_free_server(s);

    /* Free compression context (shared by compress + decompress) - after
     * the server, whose connections may still hold compressors. */
    if (s->comp_ctx) {
        kl_compress_miniz_ctx_destroy(s->comp_ctx);
        s->comp_ctx = NULL;
    }

    /* Cleanup - free manifest AFTER server stops (env_cfg and
     * http_cfg reference its strings during runtime). For a sealed
     * manifest hl_manifest_free is a no-op for strings (alloc=NULL);
     * the actual memory is released when the seal arena is destroyed
     * MUCH later - after hl_app_context_free, after WASM/GPU caches,
     * after TLS contexts. Runtime shutdown still touches the cap
     * configs (fs_cfg/http_cfg/env_cfg) which alias manifest string
     * pointers, so the mapping must remain live until every consumer
     * has had its turn. Without that ordering, the runtime's
     * shutdown callbacks dereference into munmap'd pages and crash
     * with SIGSEGV/SIGABRT mid-shutdown. */
    if (s->manifest_extracted) {
        hl_manifest_free(&s->manifest);
        s->manifest_extracted = 0;
    }

    /* Detach the borrowed async_ctx + net_ctx pointers from the runtime
     * before app_context_free destroys the runtime - the wraps themselves
     * are owned by HlServerState and unwrapped further down. */
    {
        HlRuntime *rt = hl_app_context_runtime(s->app);
        if (rt) {
            rt->async_ctx = NULL;
            rt->net_ctx = NULL;
        }
    }

    /* Free app context (runtime + DB + VFS + stmt cache).
     * WASM/GPU static caches are external - freed separately below. */
    hl_app_context_free(s->app);
    s->app = NULL;

    /* Free the fs authorization policy AFTER the runtime is gone: the cap layer
     * (rt->fs_cfg->policy) may touch it during runtime shutdown, so it must
     * outlive the runtime. Closes the held anchor fds; idempotent. */
    hl_fs_policy_free(&s->fs_policy_storage);

    /* Now unwrap the async-backend wrap - borrowed, doesn't destroy
     * KlHttpServer's KlEventCtx (server's own free does that). */
    if (s->async_ctx) {
        hl_async_backend_keel_unwrap(s->async_ctx);
        s->async_ctx = NULL;
    }

    /* Same for the net-backend wrap - borrowed, doesn't destroy
     * KlHttpServer (server's own free does that). */
    if (s->net_ctx) {
        hl_net_backend_keel_unwrap(s->net_ctx);
        s->net_ctx = NULL;
    }

    /* Destroy WASM cache AFTER runtime destroy - GC finalizers
     * (WasmBuffer WASM-kind and WasmInstance) need WAMR alive */
#ifdef HL_ENABLE_WASM
    if (wasm_cache_ok)
        hl_cap_wasm_destroy(&wasm_cache);
#endif
    /* Base-resident, symmetric with the init above: a composed --with=gpu app
     * binary links the base serve.c (no HL_ENABLE_GPU) but still sets
     * gpu_ctx_ok via the feature hook, so the destroy must NOT be
     * #ifdef-gated or the GPU context leaks on shutdown. hl_cap_gpu_destroy
     * lives in base-resident gpu.c and is NULL-safe + idempotent. */
    hl_gpu_helper_stop();
    hl_exec_broker_stop();
    if (gpu_ctx_ok) {
        hl_gpu_ctx_close(gpu_ctx);
        gpu_ctx = NULL;
        gpu_ctx_ok = 0;
    }
    /* After the runtime: an SSH / TLS stream it held does its close_notify
     * through this context. The server TLS context is not Hull's to free:
     * hl_serve_free_server's kl_http_server_free destroyed it. */
    if (s->client_tls_ctx) {
        hl_tls_ctx_destroy(s->client_tls_ctx);
        s->client_tls_ctx = NULL;
    }

    /* The sealed manifest arena is unmapped at the end of
     * hl_serve_cleanup (always run after this), not here: the pool and
     * the server it frees first still alias policy in the arena. */

    /* Everything per-request is gone by now (tests: HULL_TEST_LIFECYCLE=1). */
    hl_lifecycle_report_exit();
}

/* Build a NULL-terminated env_allowlist from the manifest. The returned
 * array points into manifest storage (no allocation), so it's valid only
 * for the lifetime of the manifest. Caller frees the outer array. */
static const char **hl_build_env_allowlist(const HlManifest *m)
{
    if (!m || m->env_count <= 0) return NULL;
    const char **arr = calloc((size_t)m->env_count + 1, sizeof(char *));
    if (!arr) return NULL;
    for (int i = 0; i < m->env_count; i++)
        arr[i] = m->env[i];
    arr[m->env_count] = NULL;
    return arr;
}

/* CLI-mode dispatch: instead of starting Keel, invoke app.main(ctx)
 * once and exit with its return code. Called after wire_caps +
 * apply_sandbox when the runtime reports has_main(). For Phase 1, app
 * args are empty (no positional pass-through wired in yet - covered in
 * Phase 2 by `hull run`). */
static int hl_serve_run_main(HlServerState *s)
{
    HlRuntime *rt = hl_app_context_runtime(s->app);
    const char **env_allow = hl_build_env_allowlist(&s->manifest);
    log_debug("[hull:c] running app.main (%s runtime)", rt->vt->name);

    /* SIGINT / SIGTERM reach the app while main runs (shared/main_signal.h,
     * gap 7): Keel's own handler is installed only by kl_http_server_run,
     * after this window. Removed before the serve loop can start. */
    (void)hl_main_signal_install(rt->async_ctx, rt, s->cfg.interrupt_grace_ms);
    int rc = 1;
    int run = rt->vt->run_main(rt, &s->server,
                                s->cfg.app_argc, s->cfg.app_args,
                                env_allow, &rc);
    hl_main_signal_remove();
    free((void *)env_allow);

    s->cli_exit_code = rc;
    s->main_signal   = hl_main_signal_received();
    if (run != 0)
        return -1;

    log_debug("[hull:c] app.main exited with code %d", rc);
    return 0;
}

static int hl_serve_wire_and_start(HlServerState *s)
{
    if (hl_serve_wire_caps(s) != 0) {
        hl_serve_undo_caps(s);
        return -1;
    }
    if (hl_serve_apply_sandbox(s) != 0) {
        hl_serve_undo_caps(s);
        return -1;
    }

    /* Lifecycle (one rule covers all three modes):
     *
     *   1. If app.main is registered, run it once on the event loop
     *      thread. Non-zero return = fatal → exit with that code.
     *   2. If any server handlers (routes, middleware, timers, ws,
     *      sse) are registered, enter the HTTP serve loop until
     *      SIGINT.
     *   3. Otherwise return - the app had nothing left to do.
     *
     * Pure CLI (main, no handlers) and pure web (handlers, no main)
     * are the special cases; init-then-serve (both registered) is
     * the unified case. */
    HlRuntime *rt = hl_app_context_runtime(s->app);
    int has_main = rt->vt->has_main && rt->vt->has_main(rt);
    int has_handlers = rt->vt->has_server_handlers
                       && rt->vt->has_server_handlers(rt);

    if (has_main) {
        s->app_main_only = !has_handlers;
        int main_rc = hl_serve_run_main(s);
        if (main_rc != 0) {
            /* run_main returned non-zero - either an internal error
             * (-1) or main itself exited non-zero. Either way, don't
             * enter the server loop. */
            hl_serve_teardown_after_serve(s);
            return main_rc;
        }
        if (s->cli_exit_code != 0) {
            /* main returned non-zero - short-circuit even if handlers
             * are registered. Matches the shell-style "main exit code
             * wins" rule. */
            hl_serve_teardown_after_serve(s);
            return 0;        /* hl_serve_wire_and_start success; the
                              * outer caller reads s->cli_exit_code. */
        }
        if (has_handlers && s->main_signal) {
            /* A SIGINT / SIGTERM arrived while main ran and main returned
             * 0 (it handled the interrupt, or returned before it was
             * delivered). Keel's own handler is not installed yet, so the
             * stop request would be lost and the process would serve until
             * SIGKILL (audit 44). The signal ends the process: no serve
             * loop, exit 128 + the signal. */
            log_info("[hull:main] %s during app.main; not starting the server",
                     hl_main_signal_name(s->main_signal));
            s->cli_exit_code = 128 + s->main_signal;
            hl_serve_teardown_after_serve(s);
            return 0;
        }
        if (!has_handlers) {
            /* Pure CLI - main was the whole program. */
            hl_serve_teardown_after_serve(s);
            return 0;
        }
        /* Fall through: main succeeded and handlers exist. The HTTP
         * serve loop takes over below as if main had been a startup
         * hook. */
    }

    if (hl_serve_wire_routes(s) != 0) {
        hl_serve_undo_caps(s);
        return -1;
    }

    /* Keel's server body limit bounds every route, streaming multipart ones
     * too (keel 32533580). A multipart route may take more than
     * --body-max-size (its own max_total_size, or a max_part_size past it),
     * so raise the server limit to the largest one now that every route is
     * wired, before serving (kl_http_server_set_max_body_size refuses once a
     * run has begun). Buffered routes keep their own reader cap, at most
     * --body-max-size (hl_cap_body_factory), and app.sse routes refuse any
     * body (hl_cap_body_refuse_factory). What the raised limit still reaches
     * is the drain of a body sent to a path with no reader (a 404, a
     * WebSocket upgrade path, a middleware-only path), so it is capped at
     * HL_MULTIPART_SERVER_LIMIT_MAX: a route's caps are app values with no
     * ceiling (a max_part_size of 2^62 saturates to SIZE_MAX). */
    {
        size_t limit = s->cfg.body_max_size > 0 ? (size_t)s->cfg.body_max_size
                                                : (size_t)HL_BODY_MAX_SIZE;
        size_t need = hl_cap_multipart_max_route_total();
        if (need > HL_MULTIPART_SERVER_LIMIT_MAX) {
            log_warn("[hull] a multipart route takes up to %zu bytes; the server "
                     "body limit is raised only to %zu, so a larger upload is "
                     "answered 413", need, (size_t)HL_MULTIPART_SERVER_LIMIT_MAX);
            need = HL_MULTIPART_SERVER_LIMIT_MAX;
        }
        if (need > limit) {
            if (kl_http_server_set_max_body_size(&s->server, need) != 0) {
                log_error("[hull] could not raise the server body limit to %zu "
                          "for a multipart route", need);
                hl_serve_undo_caps(s);
                return -1;
            }
            log_info("[hull] server body limit raised to %zu for a multipart route "
                     "(--body-max-size is %zu; buffered routes keep it)", need, limit);
        }
    }

    /* Close the registration bindings (app.get / use / use_post / ws /
     * sse / every / daily).  From here on, calls into those bindings
     * (e.g. from a request handler that mistakenly tries dynamic route
     * registration) throw a structured error instead of silently
     * dropping the request into a table no consumer reads.  This is the
     * script-side half of "no registration after the serve loop starts".
     *
     * NOTE: the C-side half - the mprotect-RO router freeze
     * (kl_server_freeze; routing + middleware tables sealed read-only so a
     * heap-write primitive can't overwrite a handler pointer or relax a
     * middleware gate) - was a Keel v2.3.0-v2.7.1 hardening that Keel
     * REMOVED in v2.8.0 (the F2 connection/router opacity work); Keel 3.x
     * ships no server/router freeze. The routing tables are still correct
     * but are no longer mprotect-RO. See docs/security.md § 4e; a Hull-side
     * re-seal (via hl_seal_arena) is a possible future follow-up. */
    {
        HlRuntime *rt_close = hl_app_context_runtime(s->app);
        if (rt_close) rt_close->registration_closed = 1;
    }

    if (hl_serve_start_vm_thread(s) != 0) {
        hl_serve_teardown_after_serve(s);
        return -1;
    }

    int run_rc = hl_serve_run(s);
    hl_serve_teardown_after_serve(s);
    return run_rc;
}

/* ── Cleanup (checks init flags before freeing) ──────────────────────
 * Called on any failure path.  Tears down resources in reverse init
 * order, checking flags to avoid double-free or use-before-init.
 * WASM/GPU are NOT destroyed here - they're only destroyed on the
 * success path (in hl_serve_wire_and_start, after kl_http_server_run). */
static void hl_serve_cleanup(HlServerState *s)
{
    hl_serve_stop_vm_thread(s);   /* idempotent; normally joined already */

    /* Free manifest if extracted but wire_and_start didn't finish.
     * For a sealed manifest this is a no-op (sealed flag short-circuits);
     * the actual mapping is destroyed at the END of this function, AFTER
     * every consumer that may hold aliased pointers into it (cap configs
     * on the runtime, TLS ctxs, server's route table). */
    if (s->manifest_extracted)
        hl_manifest_free(&s->manifest);

    /* Model-2 async SMTP two-pass retirement around pool_free, guarded on the
     * registry stage having been initialised (partial-init may reach cleanup
     * before the async ctx was wired). Runs while the runtime + net/server
     * contexts are still valid (hl_app_context_free is below), regardless of
     * whether Keel's own server-free cancellation would also run. */
#ifdef HL_ENABLE_HTTP_CLIENT
    if (s->smtp_async_ok)
        hl_smtp_server_request_cancel_all(&s->smtp_async_storage);
#endif

    /* Free thread pool BEFORE server (via the backend vtable) */
    if (s->thread_pool) {
        HlRuntime *rt = s->app ? hl_app_context_runtime(s->app) : NULL;
        if (rt) { rt->thread_pool = NULL; rt->shutting_down = 1; }
        serve_pool_free(s->thread_pool);
        s->thread_pool = NULL;
    }

#ifdef HL_ENABLE_HTTP_CLIENT
    if (s->smtp_async_ok)
        hl_smtp_server_sweep(&s->smtp_async_storage);
#endif

    hl_serve_stop_runtime_async(s);

    /* Free client connection pool */
    if (s->cpool_ok == 0) {
        kl_http_client_pool_free(&s->client_pool);
        s->cpool_ok = -1;
    }

    /* The server before the runtime; it destroys the server TLS context it
     * owns (hl_serve_free_server). A context with no server - init failed -
     * was destroyed by hl_serve_init_server. */
    hl_serve_free_server(s);

    /* Free compression context */
    if (s->comp_ctx) {
        kl_compress_miniz_ctx_destroy(s->comp_ctx);
        s->comp_ctx = NULL;
    }

    /* Detach the borrowed async_ctx + net_ctx from the runtime before
     * app_context_free destroys the runtime - both wraps are owned by
     * HlServerState. */
    if (s->app) {
        HlRuntime *rt = hl_app_context_runtime(s->app);
        if (rt) {
            rt->async_ctx = NULL;
            rt->net_ctx = NULL;
        }
    }

    /* Free app context (runtime + DB + VFS + stmt cache) */
    if (s->app) {
        hl_app_context_free(s->app);
        s->app = NULL;
    }

    /* Client TLS context after the runtime (a stream it held may still
     * close_notify through it). */
    if (s->client_tls_ctx) {
        hl_tls_ctx_destroy(s->client_tls_ctx);
        s->client_tls_ctx = NULL;
    }

    /* Unwrap the async-backend wrap (borrowed - does not destroy
     * KlHttpServer's KlEventCtx). */
    if (s->async_ctx) {
        hl_async_backend_keel_unwrap(s->async_ctx);
        s->async_ctx = NULL;
    }

    /* Same for the net-backend wrap. */
    if (s->net_ctx) {
        hl_net_backend_keel_unwrap(s->net_ctx);
        s->net_ctx = NULL;
    }

    free_route_allocs(&s->alloc);

    /* Sealed manifest arena: LAST to be destroyed. Cap configs
     * (env_cfg.allowed = manifest.env, http_cfg.allowed_hosts =
     * manifest.hosts) and TLS contexts alias the sealed strings;
     * unmapping the arena earlier would turn those aliases into
     * faults during runtime/server cleanup above. */
    if (s->cfg_sealed) {
        sh_seal_arena_destroy(&s->cfg_arena);
        s->cfg_sealed = 0;
    }
    if (s->manifest_sealed) {
        sh_seal_arena_destroy(&s->seal_arena);
        s->manifest_sealed = 0;
        s->policy = NULL;
    }

    log_debug("[hull:c] peak memory: %zu bytes", hl_alloc_peak(&s->alloc));
}

/* ── Server mode (default) ──────────────────────────────────────────── */

int hull_serve(int argc, char **argv)
{
    /* The shader compile helper (cap/gpu_helper.c) is this same binary,
     * spawned with this argv[1] by the server before its sandbox. Taken
     * before any argument parsing or app loading. */
    if (argc >= 2 && strcmp(argv[1], HL_GPU_HELPER_ARGV1) == 0) {
        /* exec made this process dumpable again: not the server's secrets,
         * but no core files or same-user ptrace for the helper either. */
        (void)hl_sandbox_no_core_dumps();
        return hl_gpu_helper_main(argc >= 3 ? argv[2] : NULL);
    }
    /* The command broker (cap/exec_broker.c), the same way. */
    if (argc >= 2 && strcmp(argv[1], HL_EXEC_BROKER_ARGV1) == 0) {
        (void)hl_sandbox_no_core_dumps();
        return hl_exec_broker_main();
    }

    HlServerState s;
    memset(&s, 0, sizeof(s));
    /* fds default -1 so a teardown before the policy is compiled never close(0)s
     * stdin (HL_FS_POLICY_INIT, not the memset's all-zero base_fd == 0). */
    s.fs_policy_storage = HL_FS_POLICY_INIT;

    /* Phase 1: parse CLI args */
    int rc = hl_serve_parse_args(&s, argc, argv);
    if (rc != 0) return rc < 0 ? 1 : 0; /* -1 = error, 1 = help shown */

    /* The dev supervisor's session key: kept (in C memory only) for the
     * last_error.json MAC, and taken out of the environment - its bytes in
     * the process's environment block overwritten - before any app code
     * runs (audit 37). */
    hl_dev_session_take_env(s.cfg.dev_session);
    if (!s.cfg.agent_mode)
        hl_secure_zero(s.cfg.dev_session, sizeof s.cfg.dev_session);

    /* A build plugin's channel to its host (shared/build_plugin.h): taken,
     * like the session key, before any app code runs. */
    if (hl_build_plugin_take_env() < 0) {
        log_error("[hull:c] " HL_BUILD_PLUGIN_ENV " is set but fd 3 is not "
                  "a build channel");
        return 1;
    }

    /* A pipeline generation the parent handed over (shared/generation.h):
     * read and its descriptor closed here, before any app code runs or any
     * child (the GPU compile helper) is spawned; installed by the app
     * context once --verify-sig is known. A built binary consults none. */
    {
        extern const HlEntry hl_app_entries[];
        if (hl_generation_take_env(hl_app_entries[0].name != NULL) < 0) {
            log_error("[hull:c] %s", hl_generation_error());
            return 1;
        }
    }

    /* --verify-sig: no bytecode or compiled template from the shared code
     * cache. Its entries are sealed under ~/.hull/cache.key, which every app
     * process of the user holds, and the signature + disk gate hash SOURCE:
     * a cache hit would run bytecode a sibling app could have forged after
     * every check passed (audit 31). Set before any VM or worker exists. */
    if (s.cfg.verify_sig_path) hl_runtime_cache_code_off(1);

    /* Phase 2: resolve entry point + app_dir */
    if (hl_serve_resolve_entry(&s, argv[0]) != 0) return 1;

    /* No generation handed over: an app with build plugins runs its build
     * pipeline in a child now, before any sandbox forbids spawning
     * (docs/dev_pipeline_generations_design.md §4.3). */
    {
        extern const HlEntry hl_app_entries[];
        if (hl_generation_take_ex(hl_app_entries[0].name != NULL, s.app_dir,
                                  s.cfg.verify_sig_path != NULL) < 0) {
            log_error("[hull:c] %s", hl_generation_error());
            return 1;
        }
    }

    /* Phase 3 (VFS) + Phase 6 (DB) are now handled by hl_app_context_init */

    /* Phase 4: validate TLS pair, detect runtime */
    if (hl_serve_validate_config(&s) != 0) return 1;

    /* Phase 5: logging, allocator, route arena */
    if (hl_serve_init_logging(&s) != 0) return 1;

    /* Phase 7: Keel server + TLS */
    if (hl_serve_init_server(&s) != 0) { hl_serve_cleanup(&s); return 1; }

    /* Mark this (the server's main) thread as the event-loop thread
     * before the worker pool is created, so thread-affinity assertions on
     * the loop-only paths (segment mutation, async submit, GPU compile)
     * have a happens-before edge to every worker. Compiled out in release. */
    hl_event_loop_mark_current();

    /* Phase 8: thread pool, client pool, compression (non-fatal) */
    hl_serve_init_infra(&s);

    /* The `-d` database opens in phase 9, before the manifest and the full
     * trust resolve (phase 11); a network DSN needs its anchor published now
     * or its verify-full handshake would not see --ca-bundle. */
    if (!s.cfg.no_db && hl_sandbox_dsn_is_network(s.cfg.db_path))
        hl_ca_trust_publish(s.cfg.skip_ca_bundle, s.cfg.ca_bundle_override);

    /* No watchdog thread before the phase-2 sandbox (audit 43): a cosmo
     * APE's libc pledge / unveil reach only the calling thread, so a thread
     * started while the app loads would keep phase-1 permissions. The top
     * level's deadline is polled meanwhile (cap/run_watchdog.h). */
    hl_run_watchdog_defer();
    /* Nor a worker-pool thread (C audit L4; shared/async_backend.h). */
    hl_async_pool_hold();

    /* Phase 9: signature verify, phase-1 sandbox, then VFS + DB + migrations +
     * runtime init via HlAppContext (deferred app load) */
    if (hl_serve_init_app_context(&s) != 0) { hl_serve_cleanup(&s); return 1; }

    /* Phase 10: load app */
    if (hl_serve_load_app(&s) != 0) { hl_serve_cleanup(&s); return 1; }

    /* Phase 11: manifest, caps, phase-2 sandbox, routes, event loop */
    int wire_rc = hl_serve_wire_and_start(&s);
    int ret;
    if (s.app_main_only) {
        /* Pure CLI (app.main only, no handlers) - main's return value
         * is the process exit code. */
        ret = s.cli_exit_code;
    } else if (s.cli_exit_code != 0) {
        /* Init-then-serve, but main short-circuited with a non-zero
         * exit. Honour main's exit code; the serve loop was never
         * entered. */
        ret = s.cli_exit_code;
    } else {
        /* Either handlers-only (no main) or main-then-serve where
         * main succeeded; defer to whether the server loop finished
         * cleanly. */
        ret = (wire_rc == 0) ? 0 : 1;
    }

    /* Final cleanup (handles any resources not freed by wire_and_start) */
    hl_serve_cleanup(&s);
    return ret;
}
