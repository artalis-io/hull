/*
 * serve_cli.c - `hull run` driver for HL_ENABLE_HTTP_SERVER=0 builds.
 *
 * Replaces serve.c on CLI builds. The flow:
 *   1. Parse CLI args (`-d <path>`, `--no-migrate`, `--no-sandbox`,
 *      `--` separator for app args).
 *   2. Load app via HlAppContext (migrations run here if HL_ENABLE_DB
 *      and -d points at a real file).
 *   3. Wire fs / env / http (incl. TLS for HL_ENABLE_HTTP_CLIENT=1)
 *      configs from manifest.
 *   4. Apply sandbox.
 *   5. Create the async backend ctx + thread pool so app.main can
 *      use hull.sleep, db.async, compute.async, gpu.async, http.fetch
 *      (async ops on a CLI build run on the poll backend's loop).
 *   6. Invoke app.main(ctx); return its exit code.
 *
 * Limitations vs the full serve.c:
 *   - No HTTP server (HL_ENABLE_HTTP_SERVER=0 → no Keel server, no
 *     routing, no middleware/ws/sse). Apps must use app.main as the
 *     entry point.
 *   - HTTP client (http.fetch) only available when
 *     HL_ENABLE_HTTP_CLIENT=1; otherwise the binding is filtered out
 *     of the runtime.
 *   - In-process HTTP test harness (cap/test.c, test_runner.c) is
 *     dropped along with the server, so `hull test` is unavailable.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/shared/generation.h"
#include "hull/shared/secret_env.h"   /* H9 */
#include "hull/shared/app_entry.h"
#include "hull/shared/term_escape.h"  /* hl_eprintf_line */
#include "hull/app_context.h"
#include "hull/entry.h"        /* HlEntry / hl_app_entries[] (embedded apps) */
#include "hull/utils/alloc.h"  /* HlAllocator + hl_alloc_kl (Keel-free KlAllocator) */
#include "hull/shared/async_backend.h"
#include "hull/shared/log_lock.h"
#include "hull/shared/cli_log.h"   /* hl_log_install_line_callback */
#include "hull/shared/thread_affinity.h"
#include "hull/manifest.h"
#include <sh_seal_arena.h>
#include "hull/utils/seal_dup.h"
#include "hull/module_resolver.h"
#include "hull/runtime.h"
#include "hull/sandbox.h"
#include "hull/posture.h"
#include "hull/serve.h"
#include "hull/cap/fs.h"
#include "hull/cap/fs_resolve.h"   /* hl_fs_reserve_root_path (audit 42) */
#include "hull/cap/env.h"
#include "hull/cap/audit.h"
#include "hull/cap/unix_sock.h"     /* net.unix_socket (hull/net/unix-socket) */
#include "hull/cap/policy_seal.h"   /* hl_policy_seal_* - every build seals its policy */
#include "hull/cap/gpu.h"           /* hl_gpu_ctx_open (cap/gpu_setup.c) */
#include "hull/cap/gpu_helper.h"
#include "hull/cap/self.h"
#include "hull/cap/exec_broker.h"    /* the shader compile helper */
#include "hull/signature.h"
#include "hull/runtime_flags.h"
#include "hull/cap/run_watchdog.h"   /* --max-run-ms */
#include "hull/shared/main_signal.h" /* app.main's interrupt (gap 7) */
#include "hull/limits/core.h"         /* HL_DEFAULT_DRAIN_TIMEOUT_MS */
#ifdef HL_ENABLE_WASM
#include "hull/cap/wasm.h"
#include "hull/cap/wasm_watchdog.h"
#endif
#include "hull/vfs.h"
#ifdef HL_ENABLE_WASM
#include "hull/wasm_config.h"
#endif
#ifdef HL_ENABLE_DB
#include "hull/cap/db_registry.h"
#include "hull/cap/db_internal.h"   /* hl_db_internal_startup (§7.2) */
#include "hull/cap/db_budget.h"   /* hl_db_op_shutdown */
#endif

#ifdef HL_ENABLE_HTTP_CLIENT
#include "hull/cap/http.h"
#include "hull/ca_trust.h"
#include "hull/cacert.h"
#include <keel/http_client.h>
#include "hull/tls_transport.h"
#endif
#include "hull/runtime/cache_common.h"   /* hl_runtime_cache_code_off */

#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

#include "hull/shared/dev_session.h"   /* HL_DEV_SESSION_ENV */
#include "hull/shared/build_plugin.h"  /* a build plugin's channel */

static const char **build_env_allowlist(const HlManifest *m)
{
    if (!m || m->env_count <= 0) return NULL;
    const char **arr = calloc((size_t)m->env_count + 1, sizeof(char *));
    if (!arr) return NULL;
    for (int i = 0; i < m->env_count; i++)
        arr[i] = m->env[i];
    arr[m->env_count] = NULL;
    return arr;
}

/* A `hull build` binary embeds its app; the hull toolchain embeds none. */
static int embedded_app_present(void)
{
    extern const HlEntry hl_app_entries[];
    return hl_app_entry_embedded(hl_app_entries) != NULL;
}

/* Extract entry point (first positional arg) and the `--` separator.
 * Returns the entry point's argv index, fills app_argc/app_argv pointers
 * to the slice past `--`. Returns -1 if no entry point given, -2 on a stray
 * argument (reported here). A built binary takes no entry argument: its
 * first bare word starts the app's argv. */
/* Startup options this runner shares with serve.c beyond the ones above. */
typedef struct {
    const char *verify_sig;          /* --verify-sig PUBKEY */
    int         no_verify_platform;  /* --no-verify-platform */
    int         keep_internal;       /* --keep-internal-in-app-db */
    int         allow_core_dumps;    /* --allow-core-dumps (a downgrade) */
    int         require_sandbox;     /* --require-kernel-sandbox / HULL_REQUIRE_SANDBOX */
    const char *security_profile;    /* --security-profile (NULL: HULL_SECURITY_PROFILE) */
    int         security_receipt_fd; /* --security-receipt-fd, -1 = none */
    long        instruction_limit;   /* --max-instructions N (0 = default) */
    int         interrupt_grace_ms;  /* --interrupt-grace-ms N (gap 7) */
    int         verbose;             /* --verbose under hull: DEBUG records */
#ifdef HL_ENABLE_WASM
    HlWasmCliLimits wasm;            /* --wasm-* ceilings, as serve.c takes them */
#endif
} CliOpts;

static int cli_parse_args(int argc, char **argv,
                          int *out_app_argc, char ***out_app_argv,
                          int *out_no_migrate, int *out_no_sandbox,
                          int *out_allow_degraded_sandbox,
                          const char **out_db_path,
                          int *out_skip_ca, const char **out_ca_override,
                          CliOpts *x)
{
    int entry_idx = -1;
    *out_app_argc = 0;
    *out_app_argv = NULL;
    *out_no_migrate = 0;
    *out_no_sandbox = 0;
    *out_allow_degraded_sandbox = 0;
    *out_db_path = NULL;
    *out_skip_ca = 0;
    *out_ca_override = NULL;

    for (int i = 1; i < argc; i++) {
        /* --hull-<name> and the built-binary rule: include/hull/runtime_flags.h.
         * Only the downgrade options this runner takes are reserved; the rest
         * (-s, -m, --tls-cert, ...) are a built app's own arguments. */
        int prefixed = hl_runtime_flag_unprefix(&argv[i]);
        if (prefixed < 0 ||
            hl_runtime_flag_check(argv[i], prefixed, embedded_app_present(),
                                  HL_RF_CLI) != 0)
            return -2;
        if (strcmp(argv[i], "--") == 0) {
            *out_app_argv = &argv[i + 1];
            *out_app_argc = argc - i - 1;
            break;
        }
        /* An option the table does not give this runner is not Hull's: no
         * branch below may take it, so what the runner parses and what it
         * reserves cannot drift apart. */
        if (argv[i][0] == '-' && !hl_runtime_flag_takes(argv[i], HL_RF_CLI))
            goto not_ours;
        if (strcmp(argv[i], "--no-migrate") == 0) {
            *out_no_migrate = 1;
            continue;
        }
        if (strcmp(argv[i], "--no-sandbox") == 0) {
            *out_no_sandbox = 1;
            continue;
        }
        if (strcmp(argv[i], "--allow-degraded-sandbox") == 0) {
            *out_allow_degraded_sandbox = 1;
            continue;
        }
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            *out_db_path = argv[++i];
            continue;
        }
        /* Same spellings serve.c accepts, because a flag that works on one
         * entry point and is silently ignored on the other is worse than one
         * that does not exist. An app.main app took neither before this, so
         * --ca-bundle looked accepted and did nothing. */
        if (strcmp(argv[i], "--no-ca-bundle") == 0 ||
            strcmp(argv[i], "--skip-ca-bundle") == 0) {
            *out_skip_ca = 1;
            continue;
        }
        if (strcmp(argv[i], "--ca-bundle") == 0 && i + 1 < argc) {
            *out_ca_override = argv[++i];
            continue;
        }
        if (strncmp(argv[i], "--ca-bundle=", 12) == 0) {
            *out_ca_override = argv[i] + 12;
            continue;
        }
        /* --verify-sig was serve.c's alone: every app built without HTTP runs
         * here, so `./tool --verify-sig dev.pub` handed both words to the app
         * as its argv and started it unverified - silently, exactly when the
         * operator asked for verification. */
        if (strcmp(argv[i], "--verify-sig") == 0 && i + 1 < argc) {
            x->verify_sig = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--no-verify-platform") == 0) {
            x->no_verify_platform = 1;
            continue;
        }
        if (strcmp(argv[i], "--keep-internal-in-app-db") == 0) {
            x->keep_internal = 1;
            continue;
        }
        if (strcmp(argv[i], "--allow-core-dumps") == 0) {
            x->allow_core_dumps = 1;
            continue;
        }
        if (strcmp(argv[i], "--require-kernel-sandbox") == 0) {
            x->require_sandbox = 1;
            continue;
        }
        if (strcmp(argv[i], "--security-profile") == 0 && i + 1 < argc) {
            x->security_profile = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--security-receipt-fd") == 0 && i + 1 < argc) {
            if (hl_posture_receipt_fd_parse(argv[++i], &x->security_receipt_fd) != 0)
                return -2;
            continue;
        }
        if (strcmp(argv[i], "--audit") == 0) {
            hl_audit_enabled = 1;
            continue;
        }
        if (strcmp(argv[i], "--max-instructions") == 0 && i + 1 < argc) {
            char *end;
            long v = strtol(argv[++i], &end, 10);
            if (*end != '\0' || v < 0) {
                fprintf(stderr, "hull: invalid instruction limit: %s\n", argv[i]);
                return -2;
            }
            x->instruction_limit = v;
            continue;
        }
        if (strcmp(argv[i], "--max-run-ms") == 0 && i + 1 < argc) {
            /* The run watchdog's wall-clock deadline (cap/run_watchdog.h). */
            int64_t ms;
            if (hl_run_watchdog_parse_ms(argv[++i], &ms) != 0) {
                fprintf(stderr, "hull: invalid max-run-ms: %s\n", argv[i]);
                return -2;
            }
            hl_run_watchdog_configure(ms);
            continue;
        }
        if (strcmp(argv[i], "--interrupt-grace-ms") == 0 && i + 1 < argc) {
            /* How long app.main may go on after SIGINT / SIGTERM
             * (shared/main_signal.h). */
            if (hl_main_signal_parse_ms(argv[++i], &x->interrupt_grace_ms) != 0) {
                fprintf(stderr, "hull: invalid interrupt-grace-ms: %s\n", argv[i]);
                return -2;
            }
            continue;
        }
#ifdef HL_ENABLE_WASM
        {
            int w = hl_wasm_cli_flag(argc, argv, &i, &x->wasm);
            if (w < 0) return -2;
            if (w > 0) continue;
        }
#endif
    not_ours:
        if (prefixed) {
            (void)hl_runtime_flag_unknown(argv[i]);
            return -2;
        }
        if (argv[i][0] == '-') {
            /* Global flags the command dispatcher already read - under hull.
             * A built binary has no dispatcher: they are the app's, like any
             * option Hull does not take (`./tool --verbose`). */
            if (!embedded_app_present()) {
                if (strcmp(argv[i], "--verbose") == 0) { x->verbose = 1; continue; }
                if (strcmp(argv[i], "--json") == 0 ||
                    strncmp(argv[i], "--app-dir=", 10) == 0)
                    continue;
                if (strcmp(argv[i], "--app-dir") == 0 && i + 1 < argc) { i++; continue; }
            }
            /* Any other option: a built binary's app takes it (`./tool
             * --help`); under hull it is an error. It used to be skipped
             * silently, so a misspelt option did nothing and said nothing. */
            if (embedded_app_present()) {
                *out_app_argv = &argv[i];
                *out_app_argc = argc - i;
                break;
            }
            fprintf(stderr,
                "hull: unknown option '%s' (or it needs a value) - see "
                "`hull --help`; options for the app go after --\n",
                argv[i]);
            return -2;
        }
        if (embedded_app_present()) {
            /* `./app world`: this word and the rest are the app's. It used
             * to be taken as an entry path, so a built CLI tool failed on
             * its first argument. */
            *out_app_argv = &argv[i];
            *out_app_argc = argc - i;
            break;
        }
        if (entry_idx >= 0) {
            fprintf(stderr,
                "hull: unexpected argument '%s' - arguments for the app go "
                "after --:\n  hull %s -- %s\n",
                argv[i], argv[entry_idx], argv[i]);
            return -2;
        }
        entry_idx = i;
    }
    return entry_idx;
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
        log_error("[hull:cli] --verify-sig: cannot read the app's manifest");
        return -1;
    }
    char err[256];
    SigModuleSet ms = { rt->module_set };
    int rc = hl_sig_check_runtime_policy(
        mj, ml, rt->module_set ? sig_has_module : NULL, &ms,
        rt->module_set ? hl_module_set_count(rt->module_set) : 0, err, sizeof err);
    free(mj);
    if (rc != 0) {
        log_error("[hull:cli] --verify-sig: %s - refusing to start", err);
        return -1;
    }
    return 0;
}

/* The GPU context (cap/gpu_setup.c), opened before the phase-1 sandbox as
 * serve.c opens the server's - a backend initialised under the pledge would
 * need syscalls it does not grant - and closed after the app context (its
 * runtime's finalizers release GPU objects) and the pool. NULL without a
 * composed --with=gpu backend or without a device. */
static HlGpuCtx *cli_gpu;
#ifdef HL_ENABLE_WASM
/* The WASM cache, made before phase 1 so a built binary's AOT modules are
 * mapped before the sandbox refuses executable memory (as serve.c does);
 * handed to the app context, which does not destroy an external cache. */
static HlWasmCache cli_wasm;
static int cli_wasm_ok;
#endif

/* Releases what was set up before phase 1: the compile helper, the command
 * broker, the GPU context and the WASM cache. After the app context is
 * freed, or before it exists. */
static void cli_gpu_close(void)
{
    hl_gpu_helper_stop();
    hl_exec_broker_stop();
    hl_gpu_ctx_close(cli_gpu);
    cli_gpu = NULL;
#ifdef HL_ENABLE_WASM
    if (cli_wasm_ok) {
        hl_cap_wasm_destroy(&cli_wasm);
        cli_wasm_ok = 0;
    }
#endif
}

/* Free the worker pool with every running db.async op told to stop: its
 * budget trips at the next charge, so an op waiting on a silent server does
 * not hold the join (audit 27). */
static void cli_pool_free(const HlAsyncBackend *be, HlAsyncBackendPool *pool)
{
#ifdef HL_ENABLE_DB
    hl_db_op_shutdown(1);
#endif
    be->pool_free(pool);
#ifdef HL_ENABLE_DB
    hl_db_op_shutdown(0);
#endif
}

/* Every error exit after the app context exists, in the one order teardown
 * may run in. The runtime's async pointers are detached while the runtime
 * still exists (it lives in a page hl_app_context_free unmaps, so writing it
 * afterwards was a use-after-free); the pool goes before the context and the
 * backend after it (the runtime's finalizers still use the loop); the seal
 * arenas go LAST, because the runtime's module_set, and the cap configs and
 * policy roots, point into them until the context is gone. NULL arenas /
 * manifest are skipped. Always returns 1 (the exit code). */
static int cli_fail(HlAppContext *ctx, HlRuntime *rt,
                    const HlAsyncBackend *be, HlAsyncBackendCtx *async_ctx,
                    HlAsyncBackendPool *pool, HlManifest *manifest,
                    ShSealArena *cfg_arena, ShSealArena *seal_arena)
{
    /* Shutting down from here on, before the pool: a cancel_fn it runs must
     * not reschedule a timer or reach the loop (audit 16). */
    if (rt) { rt->thread_pool = NULL; rt->shutting_down = 1; }
    if (pool) cli_pool_free(be, pool);
    /* What the runtime still holds on the loop, released while both are
     * alive (audit 14 G1). */
    if (rt && rt->vt && rt->vt->stop_async) rt->vt->stop_async(rt);
    if (rt) rt->async_ctx = NULL;
    if (manifest) hl_manifest_free(manifest);
    hl_app_context_free(ctx);
    cli_gpu_close();
    be->free(async_ctx);
    if (cfg_arena) sh_seal_arena_destroy(cfg_arena);
    if (seal_arena) sh_seal_arena_destroy(seal_arena);
    return 1;
}

/* Weak default: the Keel-free app.main runner. serve.c provides a STRONG
 * hull_serve() (the full KlHttpServer serve loop) that wins whenever serve.o is
 * linked -- in the http feature, composed on needs_http (docs/keel_feature.md).
 * A compute app links only this weak runner and never touches Keel.
 * hull_serve is the ONLY external symbol serve.c and serve_cli.c share, so the
 * weak/strong pick is unambiguous. Byte-identical today (only one of serve.o /
 * serve_cli.o is built per config; a lone weak def resolves like a strong one). */
__attribute__((weak))
int hull_serve(int argc, char **argv)
{
    /* The shader compile helper (cap/gpu_helper.c) is this same binary,
     * spawned with this argv[1] before the sandbox, as serve.c takes it.
     * Before any argument parsing or app loading. */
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

    /* No agent sidecars here: the dev session nonce is not the app's to read
     * (audit 36). */
    {
        char ds[HL_DEV_SESSION_NONCE_LEN + 1];
        hl_dev_session_take_env(ds);   /* value scrubbed in place too */
        hl_secure_zero(ds, sizeof ds);
    }
    /* A build plugin's channel to its host (shared/build_plugin.h): taken,
     * like the session key, before any app code runs - as serve.c does. */
    if (hl_build_plugin_take_env() < 0) {
        fprintf(stderr, "hull: " HL_BUILD_PLUGIN_ENV " is set but fd 3 is not a build channel\n");
        return 1;
    }
    /* A pipeline generation the parent handed over: taken here, installed
     * by the app context - as serve.c does. */
    {
        extern const HlEntry hl_app_entries[];
        if (hl_generation_take_env(hl_app_entries[0].name != NULL) < 0) {
            hl_eprintf_line("hull: %s", hl_generation_error());
            return 1;
        }
    }
    int app_argc = 0;
    char **app_argv = NULL;
    int no_migrate = 0, no_sandbox = 0, allow_degraded_sandbox = 0;
    const char *db_path = NULL;
    int skip_ca_bundle = 0;
    const char *ca_bundle_override = NULL;

    CliOpts xo = { 0 };
    xo.interrupt_grace_ms = HL_DEFAULT_DRAIN_TIMEOUT_MS;
    xo.security_receipt_fd = -1;
    int entry_idx = cli_parse_args(argc, argv, &app_argc, &app_argv,
                                    &no_migrate, &no_sandbox,
                                    &allow_degraded_sandbox, &db_path,
                                    &skip_ca_bundle, &ca_bundle_override, &xo);
    if (entry_idx == -2) return 1;
    /* The security profile (M3), as serve.c. */
    HlSecurityProfile profile = HL_PROFILE_DEFAULT;
    if (hl_security_profile_resolve(xo.security_profile, &profile) != 0 ||
        hl_security_profile_check(profile, no_sandbox, allow_degraded_sandbox,
                                  xo.allow_core_dumps) != 0)
        return 1;
    if (profile == HL_PROFILE_HARDENED)
        xo.require_sandbox = 1;
    /* Before any app code loads (as serve.c). */
    if (hl_sandbox_require_resolve(xo.require_sandbox, no_sandbox,
                                   allow_degraded_sandbox,
                                   &xo.require_sandbox) != 0)
        return 1;
    /* --verify-sig loads no code from the shared cache (serve.c; audit 31). */
    if (xo.verify_sig) hl_runtime_cache_code_off(1);
    if (!db_path) db_path = getenv("HULL_DB");
    /* Same environment fallbacks as serve.c. */
    {
        const char *a = getenv("HULL_AUDIT");
        if (a && strcmp(a, "1") == 0) hl_audit_enabled = 1;
        const char *il = getenv("HULL_MAX_INSTRUCTIONS");
        if (xo.instruction_limit == 0 && il) {
            char *end;
            long v = strtol(il, &end, 10);
            if (*end == '\0' && v >= 0) xo.instruction_limit = v;
        }
    }

    /* Resolve the entry point. A `hull build` binary embeds its app and is run
     * with no argv entry, so when none is given fall back to the embedded
     * entry the same way serve.c does (serve.c is not compiled in this
     * HTTP-server-less flavor, so the scan is replicated here). The embedded
     * Lua entry is registered as "./app", the JS entry as "./app.js".
     *
     * A built binary's app directory is its WORKING directory, and its entry
     * name is never resolved on disk: realpath("app.lua") followed a symlink
     * planted beside the binary, so the loader ran another file as the app
     * or moved app_dir - the sandbox grant, data.db, migrations and the fs
     * root - to wherever a same-named link pointed (audit 40). */
    const char *entry;
    char entry_abs[4096];
    char app_dir[4096];
    if (entry_idx >= 0) {
        entry = argv[entry_idx];

        /* Derive app_dir from the entry point path (parent directory of
         * the .lua/.js file, or "." if no slash). app_context needs both. */
        if (realpath(entry, entry_abs) != NULL)
            entry = entry_abs;

        const char *slash = strrchr(entry, '/');
        if (slash) {
            size_t len = (size_t)(slash - entry);
            if (len >= sizeof(app_dir)) {
                fprintf(stderr, "hull: entry path too long\n");
                return 1;
            }
            memcpy(app_dir, entry, len);
            app_dir[len] = '\0';
        } else {
            app_dir[0] = '.';
            app_dir[1] = '\0';
        }
    } else {
        extern const HlEntry hl_app_entries[];
        const char *embedded = hl_app_entry_embedded(hl_app_entries);
        if (!embedded) {
            fprintf(stderr,
                "hull: no entry point given. Usage: hull run <app.lua|app.js> "
                "[-- args...]\n");
            return 1;
        }
        if (realpath(".", app_dir) == NULL) {
            fprintf(stderr, "hull: cannot resolve the working directory\n");
            return 1;
        }
        int n = snprintf(entry_abs, sizeof entry_abs, "%s/%s", app_dir, embedded);
        if (n < 0 || (size_t)n >= sizeof entry_abs) {
            fprintf(stderr, "hull: working directory path too long\n");
            return 1;
        }
        entry = entry_abs;
    }

    /* `.hull` is reserved from the disk loaders whether or not the app's
     * manifest compiles an fs policy (audit 42). */
    (void)hl_fs_reserve_root_path(app_dir);

    /* No generation handed over: an app with build plugins runs its build
     * pipeline in a child now, before the sandbox forbids spawning - as
     * serve.c does. */
    {
        extern const HlEntry hl_app_entries[];
        if (hl_generation_take_ex(hl_app_entries[0].name != NULL, app_dir,
                                  xo.verify_sig != NULL) < 0) {
            hl_eprintf_line("hull: %s", hl_generation_error());
            return 1;
        }
    }

    /* Verify the app signature BEFORE any app code is loaded (serve.c's
     * RT-01): a tampered app never runs. The embedded entries are what a
     * built binary runs; an unbuilt app is verified on disk. */
    if (xo.verify_sig) {
        extern const HlEntry hl_app_entries[];
        HlVfs vfs;
        hl_vfs_init(&vfs, hl_app_entries, app_dir);
        if (hl_verify_startup(xo.verify_sig, entry, &vfs, xo.no_verify_platform) != 0) {
            fprintf(stderr, "hull: signature verification failed - refusing to start\n");
            return 1;
        }
    }

    /* Create the async event loop + worker pool object before the app
     * context, so the runtime registers hull.worker (it does only when a pool
     * exists); the pool is assigned onto the runtime once it exists, below.
     * Its worker THREADS start on the first submit, after the phase-2 sandbox,
     * so they are born inside it (audit 42, async/poll.c pool_start_workers):
     * created here they had neither the seccomp filter nor the Landlock
     * domain, both of which the kernel attaches per thread. (A thread created
     * under the sandbox can register glibc's rseq area: vendor/pledge patch
     * 0001.) */
    const HlAsyncBackend *be = hl_async_backend();
    HlAsyncBackendCtx *async_ctx = NULL;
    if (be->init(&async_ctx, NULL) != 0) {
        fprintf(stderr, "[hull:cli] failed to init async backend\n");
        return 1;
    }
    /* Make log.c thread-safe + mark this as the event-loop thread before the
     * worker threads spawn: workers (db/compute/gpu async) log concurrently,
     * and the loop-only thread-affinity assertions must be live, not inert. */
    /* One escaped line per record, as serve.c's: log.c's default callback
     * printed app text (an uncaught error's message) raw, so a newline in it
     * forged a record (audit 28). Sole owner, as in serve.c, if a subcommand
     * reached this in-process with the CLI policy installed. A built CLI's
     * run prints only the app's output and real warnings: the app's records
     * at INFO, Hull's own (the CA bundle in use, the sandbox applied, ...)
     * at WARN, all of them shown by `hull --verbose app.lua`. */
    hl_cli_log_suspend();
    hl_log_install_line_callback_ex(xo.verbose ? LOG_DEBUG : LOG_INFO,
                                    xo.verbose ? LOG_DEBUG : LOG_WARN);
    hl_log_make_threadsafe();
    hl_event_loop_mark_current();
    HlAsyncBackendPool *pool = NULL;
    if (be->pool_create(&pool, async_ctx, 4, 64) != 0) {
        pool = NULL;
        fprintf(stderr, "[hull:cli] thread pool init failed - async ops unavailable\n");
    }

    /* GPU before the phase-1 sandbox, with the init-time shader policy over
     * the embedded app files (static: it must outlive the context). The app
     * context applies the manifest's part once the app has loaded. */
    {
        extern const HlEntry hl_app_entries[];
        static HlVfs gpu_shader_vfs;
        hl_vfs_init(&gpu_shader_vfs, hl_app_entries, app_dir);
        cli_gpu = hl_gpu_ctx_open(-1, &gpu_shader_vfs);
        /* The compile helper for gpu.dynamic_shaders, as serve.c starts it:
         * the phase-1 sandbox forbids spawning and the manifest is not known
         * yet, so it starts now and stops below unless the app opted in. */
        if (cli_gpu && hl_vfs_embedded(&gpu_shader_vfs) &&
            hl_gpu_helper_start(NULL) != 0)
            log_warn("[hull:cli] GPU compile helper did not start: runtime "
                     "WGSL source (gpu.dynamic_shaders) will be refused");
    }

    /* app.binary()'s executable, as serve.c opens it (before phase 1). */
    {
        extern const HlEntry hl_app_entries[];
        HlVfs svfs;
        hl_vfs_init(&svfs, hl_app_entries, app_dir);
        if (hl_vfs_embedded(&svfs) && hl_cap_self_binary_open() != 0)
            log_warn("[hull:cli] cannot open the running executable: "
                     "app.binary() will report no sha256");
    }

    /* The command broker, as serve.c starts it (before phase 1). */
    (void)hl_exec_broker_start();

#ifdef HL_ENABLE_WASM
    /* WAMR, and a built binary's AOT modules mapped before phase 1 (the
     * sandbox refuses executable memory after it). */
    if (!cli_wasm_ok) {
        int wrc = hl_cap_wasm_init(&cli_wasm);
        if (wrc == 0) {
            extern const HlEntry hl_app_entries[];
            HlVfs wvfs;
            hl_vfs_init(&wvfs, hl_app_entries, app_dir);
            cli_wasm_ok = 1;
            (void)hl_cap_wasm_preload_aot(&cli_wasm, &wvfs);
        }
    }
#endif

    /* No core dumps, no same-user ptrace (as serve.c): before phase 1. */
    if (!xo.allow_core_dumps)
        (void)hl_sandbox_no_core_dumps();

    /* Phase 1 sandbox: block exec/proc/fork before loading user code.
     * No-op on macOS (seatbelt is a single irreversible phase-2 profile). */
    if (!no_sandbox) {
        if (hl_sandbox_apply_pledge() != 0) {
            fprintf(stderr, "hull: failed to apply phase 1 sandbox\n");
            if (pool) be->pool_free(pool);
            cli_gpu_close();
            be->free(async_ctx);
            return 1;
        }
    }

    /* No watchdog thread before the phase-2 sandbox (audit 43): a cosmo
     * APE's libc pledge / unveil reach only the calling thread, so a thread
     * started while the app loads would keep phase-1 permissions. The top
     * level's deadline is polled meanwhile (cap/run_watchdog.h). */
    hl_run_watchdog_defer();
    /* Nor a worker-pool thread (C audit L4; shared/async_backend.h). */
    hl_async_pool_hold();

    /* Init app context - runs migrations + loads the app. */
    HlAppContext *ctx = NULL;
    HlAppContextOpts opts = {
        .app_dir         = app_dir,
        .entry_point     = entry,
        .db_path         = db_path,        /* NULL → ":memory:" */
        .db_path_explicit = db_path != NULL,
        .manifest_default_db = 1,          /* databases.named.default, gap 3 */
        .worker_db_path  = db_path,        /* worker-thread sqlite connection */
        .thread_pool     = pool,           /* worker imports register during init */
        .no_migrate      = no_migrate,
        .sandbox         = !no_sandbox,
        .gate_modules    = 1,
        .gpu_ctx         = cli_gpu,        /* hull/gpu, opened above */
        .keep_internal_in_app_db = xo.keep_internal,
        .instruction_limit = xo.instruction_limit,
#ifdef HL_ENABLE_WASM
        .wasm_cli        = &xo.wasm,
        .wasm_cache      = cli_wasm_ok ? &cli_wasm : NULL,
#endif
    };
#ifdef HL_ENABLE_HTTP_CLIENT
    /* The -d database opens here, before the manifest and the full trust
     * resolve below; a network DSN needs its anchor published first or its
     * verify-full handshake would not see --ca-bundle. */
    if (hl_sandbox_dsn_is_network(db_path))
        hl_ca_trust_publish(skip_ca_bundle, ca_bundle_override);
#endif
    if (hl_app_context_init(&ctx, &opts) != 0) {
        fprintf(stderr, "hull: failed to initialize app context\n");
        if (pool) be->pool_free(pool);
        cli_gpu_close();
        be->free(async_ctx);
        return 1;
    }

    /* The manifest's default database replaced the implicit :memory: (gap
     * 3): the sandbox grants below follow it. */
    if (hl_app_context_default_db_path(ctx))
        db_path = hl_app_context_default_db_path(ctx);

    HlRuntime *rt = hl_app_context_runtime(ctx);
    if (!rt || !rt->vt) {
        fprintf(stderr, "hull: no runtime available\n");
        if (pool) be->pool_free(pool);
        hl_app_context_free(ctx);
        cli_gpu_close();
        be->free(async_ctx);
        return 1;
    }
    /* The pool/async loop were created before the sandbox (above); hand them
     * to the runtime now that it exists. run_main drives the loop. */
    rt->async_ctx = async_ctx;
    rt->thread_pool = pool;

    /* CLI mode requires app.main - server routes can't be registered
     * on HL_ENABLE_HTTP_SERVER=0 builds (the bindings are dropped). */
    if (!rt->vt->has_main || !rt->vt->has_main(rt)) {
        fprintf(stderr,
            "hull: app did not register app.main(). This build was "
            "compiled with HL_ENABLE_HTTP_SERVER=0 and cannot serve "
            "HTTP. Either add app.main(fn) to your app, or rebuild "
            "hull with HL_ENABLE_HTTP_SERVER=1.\n");
        return cli_fail(ctx, rt, be, async_ctx, pool, NULL, NULL, NULL);
    }

    /* Sandbox: extract manifest + apply policy. The runtime gates were
     * already applied via gate_modules; this is the OS-level sandbox. */
    HlManifest manifest = {0};
    int xrc = rt->vt->extract_manifest(rt, &manifest);
    int manifest_ok = xrc == 0;
    if (xrc == -2) {
        /* Failed part-way (logged): not run under the no-policy floor
         * (audit 51). */
        log_error("[hull:cli] cannot read the app's manifest; refusing to start");
        return cli_fail(ctx, rt, be, async_ctx, pool, NULL, NULL, NULL);
    }
    if (!manifest_ok)
        log_warn("[hull:cli] manifest extraction failed; running without policy");
    /* A build plugin runs under its preset: no capability section and only
     * pure modules (docs/buildcontext_design.md §9.1), as in serve.c. */
    if (hl_build_plugin_fd() >= 0) {
        char bp_err[256] = "a build plugin must declare a manifest";
        if (!manifest_ok ||
            hl_build_plugin_preset_check(&manifest, bp_err, sizeof bp_err) != 0) {
            log_error("[hull:cli] build plugin: %s", bp_err);
            return cli_fail(ctx, rt, be, async_ctx, pool, &manifest, NULL, NULL);
        }
    }
    /* No runtime WGSL source to check: the helper goes (the app context
     * applied gpu.dynamic_shaders to the GPU context already). The same
     * decision the app context took: an app not admitted gpu.* has none
     * (audit 46). */
    if (!hl_gpu_manifest_dynamic_shaders(&manifest,
                                         rt->module_set))
        hl_gpu_helper_stop();

    /* The declared commands: the one POLICY frame, before the phase-2
     * sandbox. The app context refused an unusable section already. */
    if (hl_exec_broker_apply(manifest.exec.data,
                             manifest.exec.data ? manifest.exec.len : 0,
                             allow_degraded_sandbox, no_sandbox, app_dir,
                             hl_app_context_state_dir(ctx), rt->db_registry,
                             db_path) != 0)
        return cli_fail(ctx, rt, be, async_ctx, pool, &manifest, NULL, NULL);

    /* Seal the manifest, exactly as serve.c does for the server build.
     *
     * Every capability on this path reads its allowlist straight out of
     * `manifest` on each call - env names, http hosts, the fs policy, and now
     * ssh.connect's hosts / ports / users. Left in ordinary heap memory those
     * lists are one out-of-bounds write away from being extended, which is a
     * silent capability escalation rather than a crash.
     *
     * This used to be server-only, which was defensible while app.main was
     * the small path. It no longer is: a fleet tool IS an app.main program,
     * so the mode that reaches other machines over the network was the one
     * mode running its grants unprotected.
     *
     * Sealing failure is FATAL. The alternative is running with unsealed
     * policy, which silently weakens the guarantee the rest of the hardening
     * assumes. See docs/security.md, Sealed runtime tables. */
    char ref_err[512];
    if (hl_manifest_check_env_refs(&manifest, ref_err, sizeof ref_err) != 0) {
        log_error("[hull:cli] %s", ref_err);
        return cli_fail(ctx, rt, be, async_ctx, pool, &manifest, NULL, NULL);
    }
    /* H9: the declared secrets leave the environment (shared/secret_env.h). */
    if (hl_secret_env_capture(manifest.secrets, manifest.secrets_count) != 0) {
        log_error("[hull:cli] could not seal the manifest's secrets");
        return cli_fail(ctx, rt, be, async_ctx, pool, &manifest, NULL, NULL);
    }
    ShSealArena seal_arena;
    if (sh_seal_arena_init(&seal_arena,
                           2 * sizeof(HlManifest) + 16 * 1024 +   /* see serve.c */
                           hl_manifest_seal_bytes(&manifest),
                           "manifest-policy") != 0) {
        log_error("[hull:cli] seal arena init failed (mmap)");
        return cli_fail(ctx, rt, be, async_ctx, pool, &manifest, NULL, NULL);
    }
    /* An app with no manifest runs with the zeroed, deny-everything policy:
     * there are no strings to seal (hl_manifest_seal refuses an absent one,
     * which used to stop every manifest-less app.main program here). */
    /* The app's run deadlines (cap/run_watchdog.h, manifest limits). */
    hl_run_watchdog_set_app_limits(manifest.limits_request_ms,
                                   manifest.limits_callback_ms);
    if (manifest.present) {
        HlManifest sealed;
        if (hl_manifest_seal(&sealed, &manifest, &seal_arena) != 0) {
            log_error("[hull:cli] manifest seal failed (arena OOM?)");
            return cli_fail(ctx, rt, be, async_ctx, pool, &manifest,
                            NULL, &seal_arena);
        }
        /* Free the allocator-backed strings, then take the sealed copy. Its
         * `alloc` is NULL, so the hl_manifest_free below is a safe no-op for
         * strings: the arena owns them until it is destroyed. */
        hl_manifest_free(&manifest);
        manifest = sealed;
    }
    /* The resolved module set too, as serve.c seals it: it decides which
     * modules require/import admit, and in the CLI build it was left in the
     * app context's heap, where one flipped bit admits an undeclared module.
     * Aligned alloc for the uint64_t bitset (see serve.c). */
    if (rt->module_set) {
        HlResolvedModuleSet *resolved =
            sh_seal_arena_alloc(&seal_arena, sizeof(HlResolvedModuleSet),
                                _Alignof(HlResolvedModuleSet));
        if (!resolved) {
            log_error("[hull:cli] seal arena alloc(module_set) failed");
            return cli_fail(ctx, rt, be, async_ctx, pool, &manifest,
                            NULL, &seal_arena);
        }
        memcpy(resolved, rt->module_set, sizeof(HlResolvedModuleSet));
        rt->module_set = resolved;
    }
    if (xo.verify_sig && hl_check_signed_policy(rt) != 0)
        return cli_fail(ctx, rt, be, async_ctx, pool, &manifest,
                        NULL, &seal_arena);
    if (xo.verify_sig)
        hl_posture_note_signature(!xo.no_verify_platform);
    /* The manifest STRUCT as well, not only its strings: its pointer arrays
     * and counts are the allowlists (hosts[], hosts_count, ...), and a copy
     * on the stack let a write re-count or repoint one. Everything wired
     * below that keeps a pointer into the manifest points into this copy;
     * the stack value is read once, while wiring, and never again. */
    const HlManifest *policy = HL_SEAL_DUP(&seal_arena, &manifest, HlManifest);
    if (!policy) {
        log_error("[hull:cli] seal arena alloc(manifest) failed");
        return cli_fail(ctx, rt, be, async_ctx, pool, &manifest,
                        NULL, &seal_arena);
    }
    if (sh_seal_arena_seal(&seal_arena) != 0) {
        log_error("[hull:cli] manifest seal (mprotect) failed");
        return cli_fail(ctx, rt, be, async_ctx, pool, &manifest,
                        NULL, &seal_arena);
    }
    hl_posture_note_sealed();

    /* Wire per-capability configs from the manifest. serve.c does this in
     * `wire_caps` for the server build; in CLI mode we do the same dance inline
     * for env allowlist + http hosts/TLS below. The FS capability (fs.read/write
     * grants -> the compiled authorization policy) is already wired
     * onto rt->fs_cfg by hl_app_context_load, so we do NOT overwrite it here (a
     * base_dir-only HlFsConfig would clobber the policy and deny every op). */

    HlEnvConfig env_cfg = {0};
    if (policy->env_count > 0) {
        env_cfg.allowed = policy->env;
        env_cfg.count   = policy->env_count;
        rt->env_cfg = &env_cfg;
    }

    /* ssh.connect allowlist policy. Wired HERE and not only in serve.c because
     * a fleet tool is an app.main program: this is the path it actually runs
     * on, so leaving it unwired would fail every connect closed in the one mode
     * that matters. `manifest` is function-scope and outlives the app.main run,
     * the same lifetime http_cfg and env_cfg above rely on. */
    rt->ssh_policy = &policy->ssh;

    /* kv.open's allowlist and the named / dynamic database policy, as serve.c
     * wires them. Unwired, kv.open, db.connect(name) and db.open were denied
     * in every app.main program however the manifest declared them. Same
     * borrowed lifetime as ssh_policy. */
    rt->kv_policy = &policy->kv.dynamic;
#ifdef HL_ENABLE_DB
    if (rt->db_registry) {
        hl_db_registry_set_manifest(rt->db_registry, policy);
        /* Move the stdlib's _hull_* tables into the Hull-owned internal
         * database (or back, under --keep-internal-in-app-db) before the
         * sandbox narrows file access (audit convergence §7.2). --no-migrate
         * skips the move, so it refuses while the tables are not moved
         * (hl_db_internal_check_unmoved). */
        if ((no_migrate
                 ? hl_db_internal_check_unmoved(rt->db_registry, xo.keep_internal)
                 : hl_db_internal_startup(rt->db_registry, xo.keep_internal,
                                          hl_module_set_uses_internal_db(rt->module_set))) != 0)
            return cli_fail(ctx, rt, be, async_ctx, pool, &manifest,
                            NULL, &seal_arena);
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

#ifdef HL_ENABLE_HTTP_CLIENT
    /* http.fetch needs allowlisted hosts + a TLS client for https://.
     * The embedded Mozilla CA bundle is the default trust anchor -
     * matches the resolution order in serve.c minus the system-store
     * probe (which adds platform-specific cruft we don't need for CLI). */
    HlHttpConfig http_cfg = {0};
    /* Hull's tracking allocator (uncapped: limit 0 = track, no cap), bridged to
     * a KlAllocator for the composed HTTPS client. Mirrors serve.c's
     * `s->kl_alloc = hl_alloc_kl(&s->alloc)`. This replaces kl_allocator_default(),
     * which lives in libkeel.a: routing the base app.main runner through Hull's
     * own allocator (hl_alloc_kl references only the KlAllocator *type*, no kl_*
     * symbol) keeps serve_cli.o Keel-free, the prerequisite for a Keel-less base
     * (docs/keel_feature.md). http_alloc must outlive tls_ctx; both are
     * function-scope and live for the whole app.main run. */
    HlAllocator http_alloc;
    hl_alloc_init(&http_alloc, 0);
    KlAllocator kalloc    = hl_alloc_kl(&http_alloc);
    KlTlsConfig tls_cfg   = {0};
    KlTlsCtx *tls_ctx     = NULL;
    HlClientTls client_tls = {0};

    /* The outbound TLS trust anchor, resolved ONCE for every consumer.
     *
     * Gated on `hosts` OR `ssh.tunnel`, not on `hosts` alone: reaching a host
     * through a relay is TLS to a machine that has nothing to do with the
     * http.fetch allowlist, and a fleet tool declaring only `ssh` would
     * otherwise have had no anchor and no way to ask for one. This is the
     * path such a tool actually runs on. Mirrors serve.c. */
    /* A database or KV backend that dials out needs the anchor too: its
     * verify-full handshake reads it back through hl_ca_bundle_active. */
    int wants_ctx  = manifest.hosts_count > 0 || manifest.ssh.tunnel.declared;
    int dials_data = hl_sandbox_manifest_has_network_db(&manifest)
                  || hl_sandbox_dsn_is_network(db_path);
    if (wants_ctx || dials_data) {
        /* The SAME ladder serve.c walks - one copy, in ca_trust.c. Before it
         * was shared, the CLI path took only the embedded bundle, so an
         * app.main app could reach a PUBLIC-CA host and nothing else, and
         * --ca-bundle appeared to be accepted while doing nothing. A fleet
         * tool is an app.main program, which made this the entry point where
         * it mattered most. */
        tls_ctx = hl_ca_trust_resolve(skip_ca_bundle, ca_bundle_override,
                                      &kalloc, NULL);
        if (!wants_ctx && tls_ctx) {
            hl_tls_ctx_destroy(tls_ctx);
            tls_ctx = NULL;
        }

        if (tls_ctx) {
            hl_tls_config_wire(&tls_cfg, tls_ctx);
            client_tls.cfg      = &tls_cfg;
            client_tls.verifies = !skip_ca_bundle;
            rt->client_tls = &client_tls;
        }
    }
    /* The anchor is final: seal it before any connection reads it. */
    if (hl_ca_bundle_seal_active() != 0) {
        log_error("[hull:cli] could not seal the CA trust anchor");
        if (tls_ctx) hl_tls_ctx_destroy(tls_ctx);
        return cli_fail(ctx, rt, be, async_ctx, pool, &manifest,
                        NULL, &seal_arena);
    }

    if (manifest.hosts_count > 0 || manifest.http_unix_socket_count > 0) {
        /* http.unix_sockets (#1228): resolved against the app and state
         * directories now; sealed with the config below. */
        char uerr[256];
        if (hl_http_unix_resolve(&http_cfg.unix_sockets, policy->http_unix_sockets,
                                 policy->http_unix_socket_count,
                                 hl_app_context_app_dir(ctx),
                                 hl_app_context_state_dir(ctx),
                                 uerr, sizeof uerr) != 0) {
            log_error("[hull:cli] %s", uerr);
            if (tls_ctx) hl_tls_ctx_destroy(tls_ctx);
            return cli_fail(ctx, rt, be, async_ctx, pool, &manifest,
                            NULL, &seal_arena);
        }
        http_cfg.allowed_hosts     = policy->hosts;
        http_cfg.count             = policy->hosts_count;
        /* The app-wide default (manifest http.timeout_ms); 0 = 30 s. Each
         * call resolves it against its own option + ceiling. */
        http_cfg.timeout_ms        = (int)manifest.http_timeout_ms;
        http_cfg.max_response_size = KL_HTTP_CLIENT_DEFAULT_MAX_RESP;
        http_cfg.follow_redirects  = 1;
        http_cfg.tls               = tls_ctx ? &tls_cfg : NULL;
        rt->http_cfg = &http_cfg;
    }
#endif

    /* Every cap config is wired: copy them into sealed memory and point the
     * runtime there (policy_seal.h). */
    ShSealArena cfg_arena;
    if (hl_policy_seal_cap_configs(rt, &cfg_arena) != 0) {
        log_error("[hull:cli] could not seal the capability configs");
#ifdef HL_ENABLE_HTTP_CLIENT
        if (tls_ctx) hl_tls_ctx_destroy(tls_ctx);
#endif
        return cli_fail(ctx, rt, be, async_ctx, pool, &manifest,
                        NULL, &seal_arena);
    }
    /* Then the roots that point at all of it (cap/policy_seal.h). */
    if (hl_policy_seal_runtime(rt) != 0
#ifdef HL_ENABLE_DB
        || (rt->db_registry && hl_db_registry_seal(rt->db_registry) != 0)
#endif
        /* The GPU device allowlist and shader policy, as serve.c seals them. */
        || (cli_gpu && hl_policy_page_seal(cli_gpu) != 0)
        ) {
        log_error("[hull:cli] could not seal the runtime's policy");
#ifdef HL_ENABLE_HTTP_CLIENT
        if (tls_ctx) hl_tls_ctx_destroy(tls_ctx);
#endif
        return cli_fail(ctx, rt, be, async_ctx, pool, &manifest,
                        &cfg_arena, &seal_arena);
    }

#ifdef HL_ENABLE_WASM
    /* A WASM watchdog the top level started is stopped, so only this thread
     * exists when phase 2 applies (audit 43); the next arm restarts it. */
    hl_wasm_watchdog_quiesce();
#endif
    /* Step 1 of the security posture (M3), as serve.c. */
    HlPosture posture;
    hl_posture_init(&posture);
    hl_posture_prepare(&posture, 1,
                       xo.security_receipt_fd >= 0 ||
                       profile == HL_PROFILE_HARDENED);
    if (!no_sandbox) {
        HlSandboxPolicy sandbox_policy;
        hl_sandbox_policy_from_manifest(&sandbox_policy, &manifest);
        sandbox_policy.allow_degraded = allow_degraded_sandbox;
        sandbox_policy.require_kernel = xo.require_sandbox;
        /* CLI mode → no inbound network. */
        sandbox_policy.network_inbound = 0;
        /* A built tool that keeps everything under its state directory needs
         * nothing from its working directory (gap 3, PR 3): run it from
         * anywhere, ~ and / included. */
        sandbox_policy.rootless = embedded_app_present() &&
                                  hl_sandbox_manifest_rootless_ok(&manifest) &&
                                  hl_sandbox_rootless_db_ok(db_path, app_dir,
                                                            hl_app_context_state_dir(ctx));
        if (sandbox_policy.rootless)
            log_debug("[hull:cli] rootless: nothing is granted on %s", app_dir);
        /* A `-d postgres://...` (or `-d $DATABASE_URL`) database dials out:
         * db.async's worker connection and a reconnect need the socket
         * (audit 25 - serve.c granted it, this runner did not). */
        hl_sandbox_policy_add_default_dsn(&sandbox_policy, db_path);
#ifdef HL_ENABLE_HTTP_CLIENT
        /* http.unix_sockets, resolved (#1228): the sockets the kernel grant
         * names. The pointers into the sealed config outlive the apply. */
        const char *usock[HL_HTTP_UNIX_MAX];
        {
            HlRuntime *urt = rt;
            const HlHttpUnixSet *us = urt && urt->http_cfg ? &urt->http_cfg->unix_sockets : NULL;
            int un = us ? us->count : 0;
            for (int k = 0; k < un; k++) usock[k] = us->resolved[k];
            sandbox_policy.unix_sockets      = un ? usock : NULL;
            sandbox_policy.unix_socket_count = un;
        }
#endif
        /* net.unix_socket.paths, resolved by the app context: the
         * sockets the kernel grant names. The sealed set outlives the apply. */
        const char *lsock[HL_UNIX_SOCK_MAX];
        {
            const HlUnixSockSet *ls = rt->unix_sockets;
            int ln = ls ? ls->count : 0;
            for (int k = 0; k < ln; k++) lsock[k] = ls->resolved[k];
            sandbox_policy.local_sockets      = ln ? lsock : NULL;
            sandbox_policy.local_socket_count = ln;
        }
#ifdef HL_ENABLE_DB
        sandbox_policy.internal_db_path =
            hl_db_internal_sandbox_path(rt->db_registry);
#endif
        /* The per-user state directory (shared/state_dir.h), resolved by the
         * app context with the fs policy. */
        sandbox_policy.state_dir = hl_app_context_state_dir(ctx);

        /* The file the DSN names, never the DSN: a network one carries its
         * password into unveil and the sandbox's log lines (audit 10). */
        if (hl_sandbox_apply(&sandbox_policy, app_dir,
                             hl_sandbox_db_path(db_path),
                             NULL, NULL) != 0) {
            log_error("[hull:cli] sandbox enforcement failed");
#ifdef HL_ENABLE_HTTP_CLIENT
            if (tls_ctx) hl_tls_ctx_destroy(tls_ctx);
#endif
            return cli_fail(ctx, rt, be, async_ctx, pool, &manifest,
                            &cfg_arena, &seal_arena);
        }
    }

    /* Step 2: what took effect, read back; `hardened` refuses before
     * app.main runs (M3). */
    hl_sandbox_posture(&posture);
    if (hl_posture_admit_or_refuse(&posture, profile,
                                   xo.security_receipt_fd) != 0) {
#ifdef HL_ENABLE_HTTP_CLIENT
        if (tls_ctx) hl_tls_ctx_destroy(tls_ctx);
#endif
        return cli_fail(ctx, rt, be, async_ctx, pool, &manifest,
                        &cfg_arena, &seal_arena);
    }

    /* Watchdog threads from here on are born inside the sandbox. */
    hl_run_watchdog_release();
    hl_async_pool_release();

    const char **env_allow = build_env_allowlist(&manifest);

    /* async_ctx + pool were created up top, before the sandbox (see the rseq
     * note there), and assigned onto rt after app-context init. */
    /* SIGINT / SIGTERM reach the app while main runs (shared/main_signal.h,
     * gap 7); before, they killed the process with no teardown and no flush.
     * A failed install is logged and main runs as before. */
    (void)hl_main_signal_install(async_ctx, rt, xo.interrupt_grace_ms);
    int rc = 1;
    int run = rt->vt->run_main(rt, NULL, app_argc, app_argv, env_allow, &rc);
    hl_main_signal_remove();

    /* main has returned; what it left running is retired while the runtime,
     * its cap configs and the loop are all still in place (audit 14 G1).
     * The pool first: a finished op's done_fn resumes its continuation, a
     * queued one's cancel_fn releases it - the runtime stops seeing the pool
     * before, so code resumed then cannot submit to it. Then the detached
     * ops and WebSocket clients (stop_async). An unawaited worker.dispatch,
     * db.async or compute.async used to leave its continuation behind, and
     * QuickJS aborted in JS_FreeRuntime (exit 134). */
    rt->thread_pool = NULL;
    rt->shutting_down = 1;   /* before the pool's done / cancel fns (audit 16) */
    if (pool) cli_pool_free(be, pool);
    if (rt->vt->stop_async) rt->vt->stop_async(rt);

    /* Detach borrowed pointers before tearing down (mirrors serve.c). The
     * policy span is read-only since wiring; writable again for this. */
    hl_policy_unseal_runtime(rt);
    rt->async_ctx = NULL;
    rt->fs_cfg = NULL;
    rt->env_cfg = NULL;
    rt->ssh_policy = NULL;   /* points into `manifest`, freed just below */
    rt->kv_policy  = NULL;
#ifdef HL_ENABLE_HTTP_CLIENT
    rt->http_cfg   = NULL;
    rt->client_tls = NULL;
#endif

    free((void *)env_allow);
    hl_manifest_free(&manifest);
    hl_app_context_free(ctx);
    cli_gpu_close();
#ifdef HL_ENABLE_HTTP_CLIENT
    /* After the runtime, as in serve.c: a TLS stream it held (an SSH tunnel
     * collected with it) does its close_notify through this context, which
     * the runtime used to outlive (audit 15). */
    if (tls_ctx) hl_tls_ctx_destroy(tls_ctx);
#endif
    be->free(async_ctx);   /* last: the runtime's finalizers still use it */

    /* Destroyed LAST: the cap configs above borrow strings out of it, so
     * unmapping earlier would leave them pointing at nothing. */
    sh_seal_arena_destroy(&cfg_arena);
    sh_seal_arena_destroy(&seal_arena);

    return (run == 0) ? rc : (rc ? rc : 1);
}
