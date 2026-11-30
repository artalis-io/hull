/**
 * @file manifest.h
 * @brief App-declared manifest: capability extraction + signing input.
 *
 * Apps declare their capability surface via `app.manifest({...})`.
 * This module extracts the declaration from the runtime state into a
 * C struct (#HlManifest) which:
 *   1. Configures the cap layer's allowlists at startup.
 *   2. Is hashed and signed for `package.sig` integrity checks.
 *
 * @par Memory:
 *   All strings in #HlManifest are Hull-owned copies (allocated via
 *   the stored allocator). Call @ref hl_manifest_free to release them.
 *
 * @par Limits (compile-time):
 *   - `HL_MANIFEST_MAX_PATHS` = 32 (`fs.read` / `fs.write` patterns)
 *   - `HL_MANIFEST_MAX_ENVS` = 32 (env var names)
 *   - `HL_MANIFEST_MAX_SECRETS` = 32 (env vars reachable only via "$VAR")
 *   - `HL_MANIFEST_MAX_HOSTS` = 32 (HTTP/WS hosts)
 *   - `HL_MANIFEST_MAX_NET_HOSTS` = 32, `HL_MANIFEST_MAX_NET_PORTS` = 16,
 *     `HL_MANIFEST_MAX_SSH_USERS` = 16
 *   - `HL_MANIFEST_MAX_CORS_ORIGINS` = 16
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_MANIFEST_H
#define HL_MANIFEST_H

#include <stddef.h>
#include <stdint.h>

#include "hull/limits/gpu.h"  /* HL_GPU_MAX_DEVICES */
#include "hull/limits/input.h" /* HL_MANIFEST_MAX_ROUTE_LIMITS, ... */
#include "hull/cap/exec.h"     /* HlExecBuf: the encoded `exec` section */

/* Forward declarations */
typedef struct lua_State lua_State;
typedef struct HlAllocator HlAllocator;

/* ── Limits ────────────────────────────────────────────────────────── */

#define HL_MANIFEST_MAX_PATHS  32
#define HL_MANIFEST_MAX_ENVS   32
#define HL_MANIFEST_MAX_SECRETS 32
#define HL_MANIFEST_MAX_HOSTS  32
#define HL_MANIFEST_MAX_NET_HOSTS  32
#define HL_MANIFEST_MAX_NET_PORTS  16
#define HL_MANIFEST_MAX_SSH_USERS  16
#define HL_MANIFEST_MAX_CORS_ORIGINS 16
#define HL_MANIFEST_MAX_HTTP_UNIX 16
#define HL_MANIFEST_MAX_UNIX_SOCKETS 16
#define HL_MANIFEST_MAX_MODULES 32
#define HL_MANIFEST_MAX_DATABASES 16
#define HL_MANIFEST_MAX_DB_HOSTS   16
#define HL_MANIFEST_MAX_DB_SCHEMES  8

/* One declared module: `modules = { crypto = "1" }` → name="crypto", api_major=1.
 * Names are stored as the app wrote them (short alias or full canonical) -
 * the resolver normalizes via hl_module_registry_find_short(). */
typedef struct HlManifestModule {
    const char *name;       /* allocator-owned copy */
    uint8_t     api_major;  /* parsed from version string (e.g. "1" → 1) */
    uint8_t     optional;   /* trailing '?' in the spec ("hull/gpu@1?"): if the
                             * module needs a build cap this binary lacks, the
                             * resolver SKIPS it (no error) and require/import
                             * yields nil/null so the app can fall back. */
} HlManifestModule;

/* One declared named database connection:
 *   databases = { named = { cache = "./cache.db", primary = "$DATABASE_URL" } }
 * `dsn` is the value as written. A value of exactly "$NAME" or "${NAME}" is an
 * env reference resolved at connection-open time (so credentials never sit in
 * app source); anything else is a literal DSN (a value that merely CONTAINS a
 * '$', e.g. a password, is left alone). Connections open lazily on first use;
 * the one named "default" is what db.default() and the stdlib target. */
typedef struct HlManifestDbNamed {
    const char *name;       /* allocator-owned copy */
    const char *dsn;        /* DSN as written; "$VAR"/"${VAR}" = env ref */
    /* `{ dsn = "...", session_control = true }`: the connection may run
     * session-altering SQL (LOCK TABLES, SET autocommit, GET_LOCK,
     * pg_advisory_lock, ...) that every other connection refuses, and the
     * stdlib refuses it. Its session is still reset at every entry boundary.
     * Never "default" (hl_manifest_check_env_refs refuses that). */
    int         session_control;
} HlManifestDbNamed;

/* Dynamic-open policy (`databases.dynamic = { hosts = {...}, schemes = {...} }`):
 * the allowlist db.open(dsn) validates a runtime DSN against. `hosts` entries
 * are host_match patterns (exact / "*.suffix" glob / CIDR), each possibly a
 * "$VAR" env ref resolved at check time. `schemes` restricts which backends
 * db.open may select. A network scheme is gated by `hosts`; a file scheme by
 * manifest.fs. `declared` distinguishes "no dynamic key" from an empty one. */
typedef struct HlManifestDbDynamic {
    const char *hosts[HL_MANIFEST_MAX_DB_HOSTS];
    int         host_count;
    const char *schemes[HL_MANIFEST_MAX_DB_SCHEMES];
    int         scheme_count;
    int         declared;
} HlManifestDbDynamic;

/* The whole `databases = { named = {...}, dynamic = {...} }` config: the named
 * connections (opened lazily by name; the "default" entry is the stdlib /
 * db.default() target) plus the dynamic-open policy. `declared` distinguishes
 * "no databases key" (0) from a present one (1). */
typedef struct HlManifestDatabase {
    HlManifestDbNamed   named[HL_MANIFEST_MAX_DATABASES];
    int                 named_count;
    int                 declared;
    HlManifestDbDynamic dynamic;
    /* `databases.internal`: an optional DSN (or "$VAR") for the stdlib's own
     * _hull_* tables (sessions, auth state, rbac, ...), so they can live
     * under a database role the app's connection has no grants on. NULL =
     * they share the app's default connection. */
    const char         *internal;
} HlManifestDatabase;

/* KV dynamic-open policy (`kv = { dynamic = { hosts = {...}, schemes = {...} } }`):
 * the allowlist kv.open{backend="valkey", dsn=...} validates a runtime DSN
 * against, mirroring databases.dynamic. `hosts` are host_match patterns (exact /
 * "*.suffix" glob / CIDR / "$VAR" env ref); `schemes` restricts which KV schemes
 * may be opened (redis / rediss / valkey / valkeys). Every KV scheme is a network
 * scheme gated by `hosts`. Fails closed: no policy (or an empty one) denies every
 * kv.open. `declared` distinguishes "no kv key" from an empty one. */
typedef struct HlManifestKvDynamic {
    const char *hosts[HL_MANIFEST_MAX_DB_HOSTS];
    int         host_count;
    const char *schemes[HL_MANIFEST_MAX_DB_SCHEMES];
    int         scheme_count;
    int         declared;
} HlManifestKvDynamic;

/* The whole `kv = { dynamic = {...} }` config. `declared` distinguishes "no kv
 * key" (0) from a present one (1). KV has no named-connection map in this
 * milestone: apps pass the DSN to kv.open directly, validated against dynamic. */
typedef struct HlManifestKv {
    HlManifestKvDynamic dynamic;
    int                 declared;
} HlManifestKv;

/* A host/port reach grant. Generic on purpose: it says "these destinations are
 * permitted" and nothing about what will be spoken to them, so the same shape
 * can gate a second protocol later without being rewritten. `hosts` are
 * host_match patterns (exact / "*.suffix" glob / CIDR for IP literals / "$VAR"
 * env ref), the same matcher http / ws / smtp / databases.dynamic / kv.dynamic
 * already share.
 *
 * `ports` is REQUIRED and has no default. A protocol capability could imply its
 * own port, but declaring it costs one line and keeps the grant readable
 * without knowing the protocol's conventions: an app that wants 22 says 22.
 *
 * Fails closed: an empty host list or an empty port list denies everything.
 * `declared` distinguishes "absent" (0) from "present" (1) so a denial can say
 * which of the two it was. */
typedef struct HlManifestNetConnect {
    const char *hosts[HL_MANIFEST_MAX_NET_HOSTS];
    int         host_count;
    int         ports[HL_MANIFEST_MAX_NET_PORTS];
    int         port_count;
    int         declared;
} HlManifestNetConnect;

/* SSH connect policy (`ssh = { connect = { hosts, ports, users } }`).
 *
 * This is the ONLY manifest key that grants outbound stream authority, and it
 * grants it to the SSH stdlib rather than to the application: the app asks
 * hull/ssh for a connection and never receives a socket. So the declared
 * authority reads as what the program actually does. "may reach *.local:22 as
 * operator" rather than "may open TCP".
 *
 * `connect.users` additionally constrains WHICH login the app may authenticate
 * as, which a pure reach grant cannot express. Empty denies every user: a fleet
 * tool that should only ever act as `operator` says so, and a compromised
 * script cannot promote itself to root over a connection it is otherwise
 * allowed to make. */
/* `ssh.tunnel = { hosts, ports }` grants the SEPARATE fact that a tunnel
 * introduces: which machine may be DIALLED, when that is not the machine
 * being reached.
 *
 * Reaching a host through a Cloudflare Access tunnel (or any WebSocket-over-
 * TLS relay) splits one destination into two. The TCP connection goes to the
 * edge on 443; the SSH session, the host key and the login all belong to the
 * target behind it. `connect` keeps meaning the target, so a tunnel never
 * widens which machine the app may reach or which login it may use. `tunnel`
 * says which relay it may go through to get there.
 *
 * Both are checked, and both fail closed. Collapsing them into one list would
 * have made `hosts = {"ssh.example.com"}, ports = {443}` authorise SSH to
 * EVERY host behind that edge, since the target travels inside the tunnel's
 * own headers and never appears in the socket address. */
typedef struct HlManifestSsh {
    HlManifestNetConnect connect;   /* the SSH target: host, port, login   */
    HlManifestNetConnect tunnel;    /* the relay that is actually dialled  */
    const char          *users[HL_MANIFEST_MAX_SSH_USERS];
    int                  user_count;
    int                  declared;
} HlManifestSsh;

/* ── Manifest struct ───────────────────────────────────────────────── */

typedef struct HlManifest {
    /* Allocator used for all owned strings (NULL = use raw malloc/free) */
    HlAllocator *alloc;

    /* Filesystem capabilities */
    const char *fs_read[HL_MANIFEST_MAX_PATHS];
    int         fs_read_count;
    const char *fs_write[HL_MANIFEST_MAX_PATHS];
    int         fs_write_count;

    /* Environment variable allowlist */
    const char *env[HL_MANIFEST_MAX_ENVS];
    int         env_count;

    /* Environment variables a "$VAR" / "${VAR}" reference may name
     * (`secrets = {"DATABASE_URL"}`) WITHOUT making them readable by env.get:
     * the value reaches only the connection or allowlist that names it, never
     * a script. A "$VAR" must be listed here or in `env`, otherwise the app
     * fails to load (hl_manifest_check_env_refs). */
    const char *secrets[HL_MANIFEST_MAX_SECRETS];
    int         secrets_count;

    /* Outbound HTTP host allowlist */
    const char *hosts[HL_MANIFEST_MAX_HOSTS];
    int         hosts_count;

    /* Content-Security-Policy for HTML responses */
    const char *csp;        /* Custom CSP string (NULL if not set or disabled) */
    int         csp_set;    /* 1 if app explicitly set csp key in manifest */

    /* CORS configuration */
    const char *cors_origins[HL_MANIFEST_MAX_CORS_ORIGINS];
    int         cors_origin_count;
    const char *cors_methods;     /* NULL = Keel default */
    const char *cors_headers;     /* NULL = Keel default */
    int         cors_credentials; /* 0 or 1 */
    int         cors_max_age;     /* 0 = Keel default (86400) */
    int         cors_set;         /* 1 if cors key present in manifest */

    /* WASM compute limits (from manifest "wasm" key) */
    uint32_t    wasm_heap;        /* 0 = not set */
    uint32_t    wasm_stack;
    int64_t     wasm_gas;
    uint32_t    wasm_timeout_ms;  /* wall-clock bound per compute call */
    uint32_t    wasm_max_input;
    uint32_t    wasm_max_output;

    /* Outbound HTTP client (from manifest "http" key): the app-wide
     * whole-request timeout for http.fetch / http.get / ... in ms.
     * 0 = not set (HL_HTTP_DEFAULT_TIMEOUT_MS). See hull/limits/http.h. */
    uint32_t    http_timeout_ms;
    /* http.unix_sockets (JS http.unixSockets, #1228): the AF_UNIX sockets
     * http.fetch / http.* may dial with an http+unix:// URL. Each is an
     * absolute path (used as given), "@state/<rel>" (under the state
     * directory) or "<rel>" (under the app directory); checked at load by
     * hl_manifest_check_env_refs, resolved by hl_http_unix_resolve. */
    const char *http_unix_sockets[HL_MANIFEST_MAX_HTTP_UNIX];
    int         http_unix_socket_count;
    int         http_unix_invalid;  /* the extractor found the list not a
                                       list of at most HL_MANIFEST_MAX_HTTP_UNIX
                                       strings (or, JS, both spellings): the
                                       load check refuses the app */
    /* net.unix_socket.paths (JS net.unixSocket.paths; hull/net/unix-socket):
     * the AF_UNIX sockets unixSocket.exchange may dial for one request /
     * response exchange. Each entry is shaped as an http.unix_sockets one, and
     * may also hold "*" as a whole component standing for one path component
     * (shared/unix_path.h); checked at load by hl_manifest_check_env_refs,
     * resolved by hl_unix_sock_resolve (cap/unix_sock.h). A non-empty list is
     * what admits hull/net/unix-socket. */
    const char *unix_socket_paths[HL_MANIFEST_MAX_UNIX_SOCKETS];
    int         unix_socket_path_count;
    int         unix_socket_invalid; /* not a list of at most
                                        HL_MANIFEST_MAX_UNIX_SOCKETS strings:
                                        the load check refuses the app */

    /* Run limits (from manifest "limits" key). limits.vm_thread turns on
     * --vm-thread (cap/vm_thread.h); the grace and ceiling are in ms, 0 =
     * not set (the CLI's, else the defaults). */
    int         vm_thread;
    uint32_t    vm_thread_grace_ms;
    uint32_t    vm_thread_ceiling_ms;
    /* Run deadlines (from manifest "limits"): the wall-clock bound of one
     * uninterrupted run of an HTTP handler (request_ms) and of a timer /
     * WebSocket / SSE callback (callback_ms), in ms. 0 = not set (Hull's
     * defaults, cap/run_watchdog.h). */
    uint32_t    limits_request_ms;
    uint32_t    limits_callback_ms;
    /* Input ceilings and request concurrency (manifest "limits", see
     * hull/limits/input.h). Every number 0 = not set (the default). */
    struct {
        uint32_t    json_max_depth;
        uint32_t    json_max_keys;
        uint32_t    regexp_max_source;
        uint32_t    normalize_max_input;
        int         per_ip_set;      /* 1 = per_ip came from the manifest */
        uint32_t    per_ip;          /* 0 (with per_ip_set) = cap off */
        int         per_ip_conn_set; /* 1 = per_ip_conn came from the manifest */
        uint32_t    per_ip_conn;     /* open connections per client; 0 = off */
        const char *route_patterns[HL_MANIFEST_MAX_ROUTE_LIMITS];
        uint32_t    route_max[HL_MANIFEST_MAX_ROUTE_LIMITS];
        int         route_count;
        const char *trusted_proxies[HL_MANIFEST_MAX_TRUSTED_PROXIES];
        int         trusted_proxy_count;
    } limits;

    /* Capability flags */
    int         gpu;              /* 1 if app declares gpu: true or gpu: {...} */
    int         gpu_devices[HL_GPU_MAX_DEVICES]; /* allowed device indices */
    int         gpu_device_count; /* 0 = all devices allowed (backward compat) */
    int         gpu_devices_invalid; /* gpu.devices was given but names no
                                   * valid device (not a list, or every entry
                                   * refused): gpu is refused on every entry
                                   * point, whatever `modules` says
                                   * (hl_gpu_manifest_admit; audit 46) */
    int         gpu_dynamic_shaders; /* gpu.dynamic_shaders = true (JS
                                   * gpu.dynamicShaders): a built binary may
                                   * compile source not embedded from shaders/
                                   * (audit convergence §7.3) */
    int         compute;          /* 1 if app declares compute: true */
    int         tui;              /* 1 if app declares tui: true (terminal UI) */

    /* `state = { name = "hsctl" }` (JS `state: { name }`): the app's per-user
     * STATE directory (shared/state_dir.h, platform gap 3), reached through
     * the second fs root "@state/". NULL = none declared. The name is checked
     * (hl_state_dir_name_valid) by the extractor; an invalid one is refused
     * at load. Allocator-owned copy. */
    const char *state_name;
    /* 1 when the manifest's `state` was present but not usable (not a table,
     * or a name hl_state_dir_name_valid refuses). The extractors report it
     * here rather than by failing the extraction, which the app.main runner
     * takes as "no manifest" and runs on without a policy; every entry point
     * refuses to start on it. */
    int         state_invalid;

    /* `exec = { name = { path, argv, ... } }`: the declared commands
     * (docs/design/exec_broker.md §3), encoded by the extractor through
     * cap/exec.h's builder and validated in full (hl_exec_policy_validate).
     * exec.data is NULL when there is no section or it was refused.
     * exec_invalid = the section was present but refused (the reason was
     * logged); every entry point refuses to start on it, as on
     * state_invalid. Sealed with the manifest as one memdup. */
    HlExecBuf   exec;
    int         exec_declared;
    int         exec_invalid;

    /* Declared first-party module set.
     *
     * `modules = { crypto = "1", fs = "1" }` in the manifest. Names
     * stored as written; the resolver in `module_resolver.h` normalizes
     * short aliases to canonical `hull/<name>` form. An app that does
     * not include a `modules` key at all (or has the key absent) has
     * `modules_declared = 0`; one that sets `modules = {}` has
     * `modules_declared = 1` with `modules_count = 0`.
     *
     * Both states are valid - the resolver still seeds the intrinsic
     * core (hull/app, hull/log, hull/json) automatically.
     */
    HlManifestModule modules[HL_MANIFEST_MAX_MODULES];
    int              modules_count;
    int              modules_declared;

    /* Database config: named connections + the dynamic-open policy
     * (`databases = { named = {...}, dynamic = {...} }`). */
    HlManifestDatabase databases;

    /* KV (Valkey/Redis) config: the dynamic-open policy
     * (`kv = { dynamic = { hosts = {...}, schemes = {...} } }`). */
    HlManifestKv kv;

    /* Outbound byte-stream policy (`net = { connect = {...} }`). Gates
     * hull/net, and through it hull/ssh. See HlManifestNet above. */
    HlManifestSsh ssh;

    /* W^X / no runtime dynamic code - opt-in escape hatches.
     * Both default to 0 (deny). Setting either to 1 in a manifest is
     * rejected by `hl_sandbox_apply` unless the user opts out of the
     * kernel sandbox entirely via `--no-sandbox` (development only).
     * Surfaced by `hull inspect` with a risk marker when true. */
    int         allow_dynamic_code;       /* opt-in: JIT / runtime codegen */
    int         allow_dynamic_libraries;  /* opt-in: dlopen() native libs */

    /* Whether app.manifest() was called */
    int         present;

    /* 1 when this manifest's strings live in a sealed arena (see
     * hl_manifest_seal). When set, hl_manifest_free skips the per-
     * string free walk - the arena owns the memory and is RO-mapped,
     * so free() would fault. */
    int         sealed;
} HlManifest;

/* ── API ───────────────────────────────────────────────────────────── */

/*
 * Extract manifest from Lua registry key "__hull_manifest".
 * All strings are copied into Hull-owned allocations via `alloc`.
 * Returns 0 on success, -1 if no manifest was declared.
 */
int hl_manifest_extract_lua(lua_State *L, HlManifest *out, HlAllocator *alloc);

/*
 * hl_manifest_extract_lua under lua_pcall, for a caller with no protected
 * frame of its own: a raise part-way (out of memory) frees what the
 * extraction had copied, leaves `out` zeroed, logs the error and returns -2.
 * Otherwise as hl_manifest_extract_lua (0, or -1 when none was declared).
 */
int hl_manifest_extract_lua_protected(lua_State *L, HlManifest *out,
                                      HlAllocator *alloc);

/*
 * Free all owned strings in the manifest.
 * Safe to call on a zeroed or partially-populated manifest.
 */
void hl_manifest_free(HlManifest *m);

#ifdef HL_ENABLE_JS

/* Forward declaration */
typedef struct JSContext JSContext;

/*
 * Extract the manifest app.manifest() stored (HlJS.manifest, a frozen copy
 * held in C; @p ctx's opaque must be its HlJS). Fields are read as OWN data
 * properties only, and a field that must be an object is ignored when it is
 * an array - nothing is inherited from Object.prototype / Array.prototype.
 * All strings are copied into Hull-owned allocations via `alloc`.
 * Returns 0 on success, -1 if no manifest was declared.
 */
int hl_manifest_extract_js(JSContext *ctx, HlManifest *out, HlAllocator *alloc);

/*
 * The declared manifest (the same HlJS.manifest value) as JSON, encoded in C
 * from OWN data properties only - for --verify-sig's policy check and for
 * the manifest `hull build` signs. JSON.stringify consults `toJSON` through
 * the prototype chain, so an app that set Object.prototype.toJSON after
 * declaring its manifest changed the JSON the runtime compared.
 * 0 with *out = malloc'd JSON (caller frees), or *out = NULL when no
 * manifest was declared; -1 on an unencodable value (an accessor, a
 * function, a non-finite number, nesting deeper than 32, a key holding a
 * NUL byte).
 */
int hl_manifest_json_js(JSContext *ctx, char **out, size_t *out_len);

#endif /* HL_ENABLE_JS */

/* Forward decl for the sealed-arena helper below. */
typedef struct ShSealArena ShSealArena;

/*
 * Copy a fully-extracted manifest into a sealed arena.
 *
 * The manifest is the canonical example of "boot-built then read-only
 * for the rest of the process": fs/hosts/env allowlists, declared
 * modules, CSP, CORS policy - all derived from `app.manifest({...})`
 * at startup, then read on every request by the capability layer.
 * After this call returns 0:
 *
 *   - All of `dst`'s string pointers point into the arena.
 *   - The integer / flag fields are copied by value.
 *   - The HlManifest struct itself stays where the CALLER put it
 *     (typically embedded in HlRuntime or HlServerState). If the
 *     caller wants the struct ALSO in the arena, they can allocate
 *     it via sh_seal_arena_alloc first and pass the in-arena address
 *     as `dst`. Otherwise the parent struct's mutability is the
 *     caller's responsibility.
 *
 * The caller is responsible for:
 *   - Calling `sh_seal_arena_seal(arena)` ONCE after all desired
 *     seal-into-arena work is complete (sealing this manifest, any
 *     sandbox-policy derived from it, etc.). The seal flips the
 *     arena RO; subsequent writes to anything allocated here fault.
 *   - Freeing the SOURCE manifest's strings (`hl_manifest_free(src)`)
 *     after this returns 0 - dst no longer aliases them.
 *
 * `dst->alloc` is set to NULL after sealing, since the strings are
 * no longer allocator-owned. Calling `hl_manifest_free(dst)` after
 * this is therefore a no-op for the strings (which is what we want
 * - the arena owns them, lifetime is process-lifetime).
 *
 * Returns 0 on success, -1 on failure (arena out of space, NULL
 * inputs, src not present). On -1 `dst` is zero-initialized.
 */
int hl_manifest_seal(HlManifest *dst, const HlManifest *src, ShSealArena *arena);

/** Bytes hl_manifest_seal will take from an arena for @p src's strings
 *  (with alignment slack) - to size the arena to the manifest. */
size_t hl_manifest_seal_bytes(const HlManifest *src);

/*
 * Check every "$VAR" / "${VAR}" reference in the manifest names a variable the
 * manifest declares, in `secrets` or `env`.
 *
 * A reference reads the environment on the app's behalf: in a DSN the value
 * becomes the database location (an SQLite file name can be read back with
 * PRAGMA database_list), and in a host allowlist it decides where the app may
 * connect. Without this check a reference could name ANY variable, and the
 * `env` allowlist would not describe what the app can reach.
 *
 * Fields that resolve references: hosts, databases.named[].dsn,
 * databases.dynamic.hosts, kv.dynamic.hosts, ssh.connect.hosts,
 * ssh.tunnel.hosts. Returns 0 when every reference is declared; otherwise -1,
 * with the first offender described in @p err. Also the load-time check that
 * no session_control connection is named "default" (the stdlib's connection).
 */
int hl_manifest_check_env_refs(const HlManifest *m, char *err, size_t err_size);

/* The "$VAR" / "${VAR}" full-value env-reference parser moved to the neutral
 * util header hull/utils/env_ref.h (hl_env_ref) so a domain-free leaf like
 * utils/host_match.c can use it without including manifest.h (§2.7). */

#endif /* HL_MANIFEST_H */
