/*
 * manifest.c - Shared manifest helpers + free
 *
 * The per-runtime extractors live in sibling files:
 *   manifest_lua.c  - hl_manifest_extract_lua     (Lua registry → HlManifest)
 *   manifest_js.c   - hl_manifest_extract_js  (QuickJS globalThis → HlManifest)
 *
 * This file holds only what's runtime-free: the shared string helpers, the
 * CSP CR/LF guard, and hl_manifest_free (which knows nothing about the
 * source runtime - every owned pointer was allocated through the same
 * allocator regardless of extractor).
 *
 * Split as part of architectural roadmap item G.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/manifest.h"
#include "hull/host_match.h"
#include "hull/shared/http_unix.h"
#include "hull/utils/alloc.h"
#include "hull/utils/env_ref.h"   /* hl_env_ref, for hl_manifest_check_env_refs */
#include <sh_seal_arena.h>
#include "manifest_internal.h"
#include "log.h"
#include <stdio.h>
#include <string.h>

/* ── Helpers (shared with manifest_lua.c / manifest_js.c) ───────────── */

int hl_manifest_csp_is_valid(const char *s)
{
    if (!s) return 1;
    for (const char *p = s; *p; p++) {
        if (*p == '\r' || *p == '\n') {
            log_warn("[manifest] CSP string contains CR/LF - rejected");
            return 0;
        }
    }
    return 1;
}

const char *hl_manifest_strdup(HlAllocator *alloc, const char *s)
{
    if (!s) return NULL;
    size_t len = strlen(s) + 1;
    char *copy = hl_alloc_malloc(alloc, len);
    if (copy) memcpy(copy, s, len);
    return copy;
}

void hl_manifest_str_free(HlAllocator *alloc, const char **sp)
{
    if (*sp) {
        hl_alloc_free_const(alloc, *sp, strlen(*sp) + 1);
        *sp = NULL;
    }
}

/* ── hl_manifest_free ──────────────────────────────────────────────── */

void hl_manifest_free(HlManifest *m)
{
    if (!m) return;
    if (m->sealed) {
        /* Strings live in a sealed (RO-mapped) arena; the arena owns
         * them and will be unmapped by its destroy. Per-string free()
         * here would fault. Just zero the bookkeeping. */
        memset(m, 0, sizeof(*m));
        return;
    }
    HlAllocator *a = m->alloc;

    for (int i = 0; i < m->fs_read_count; i++)
        hl_manifest_str_free(a, &m->fs_read[i]);
    for (int i = 0; i < m->fs_write_count; i++)
        hl_manifest_str_free(a, &m->fs_write[i]);
    for (int i = 0; i < m->env_count; i++)
        hl_manifest_str_free(a, &m->env[i]);
    for (int i = 0; i < m->secrets_count; i++)
        hl_manifest_str_free(a, &m->secrets[i]);
    for (int i = 0; i < m->hosts_count; i++)
        hl_manifest_str_free(a, &m->hosts[i]);
    hl_manifest_str_free(a, &m->csp);
    hl_manifest_str_free(a, &m->state_name);
    m->exec.alloc = a;
    hl_exec_buf_free(&m->exec);
    for (int i = 0; i < m->cors_origin_count; i++)
        hl_manifest_str_free(a, &m->cors_origins[i]);
    hl_manifest_str_free(a, &m->cors_methods);
    hl_manifest_str_free(a, &m->cors_headers);
    for (int i = 0; i < m->modules_count; i++)
        hl_manifest_str_free(a, &m->modules[i].name);
    for (int i = 0; i < m->databases.named_count; i++) {
        hl_manifest_str_free(a, &m->databases.named[i].name);
        hl_manifest_str_free(a, &m->databases.named[i].dsn);
    }
    hl_manifest_str_free(a, &m->databases.internal);
    for (int i = 0; i < m->databases.dynamic.host_count; i++)
        hl_manifest_str_free(a, &m->databases.dynamic.hosts[i]);
    for (int i = 0; i < m->databases.dynamic.scheme_count; i++)
        hl_manifest_str_free(a, &m->databases.dynamic.schemes[i]);
    for (int i = 0; i < m->kv.dynamic.host_count; i++)
        hl_manifest_str_free(a, &m->kv.dynamic.hosts[i]);
    for (int i = 0; i < m->http_unix_socket_count; i++)
        hl_manifest_str_free(a, &m->http_unix_sockets[i]);
    for (int i = 0; i < m->unix_socket_path_count; i++)
        hl_manifest_str_free(a, &m->unix_socket_paths[i]);
    for (int i = 0; i < m->kv.dynamic.scheme_count; i++)
        hl_manifest_str_free(a, &m->kv.dynamic.schemes[i]);
    /* ssh = { connect = { hosts, users }, tunnel = { hosts } }. Missing here
     * meant the grant leaked; missing from hl_manifest_seal below meant
     * something worse. */
    for (int i = 0; i < m->ssh.connect.host_count; i++)
        hl_manifest_str_free(a, &m->ssh.connect.hosts[i]);
    for (int i = 0; i < m->ssh.tunnel.host_count; i++)
        hl_manifest_str_free(a, &m->ssh.tunnel.hosts[i]);
    for (int i = 0; i < m->ssh.user_count; i++)
        hl_manifest_str_free(a, &m->ssh.users[i]);
    for (int i = 0; i < m->limits.route_count; i++)
        hl_manifest_str_free(a, &m->limits.route_patterns[i]);
    for (int i = 0; i < m->limits.trusted_proxy_count; i++)
        hl_manifest_str_free(a, &m->limits.trusted_proxies[i]);

    memset(m, 0, sizeof(*m));
}

/* ── hl_manifest_seal ──────────────────────────────────────────────── */

/* Shared helper: copy one string into the arena, store the in-arena
 * pointer into *out, returning -1 on arena OOM. Treats NULL src as
 * success-with-NULL (some manifest fields are legitimately optional). */
/* Seal into `arena`, or - arena NULL - only add up what that would take
 * (hl_manifest_seal_bytes), so the caller sizes the arena to the manifest
 * rather than to a fixed 16 KiB a large legitimate one outgrew. */
typedef struct {
    ShSealArena *arena;
    size_t       need;
} SealCtx;

static int seal_str(SealCtx *arena, const char **out, const char *src)
{
    if (!src) { *out = NULL; return 0; }
    if (!arena->arena) {
        arena->need += strlen(src) + 1 + 16;   /* + alignment slack */
        *out = src;
        return 0;
    }
    char *dup = sh_seal_arena_strdup(arena->arena, src);
    if (!dup) return -1;
    *out = dup;
    return 0;
}

static int manifest_seal_impl(HlManifest *dst, const HlManifest *src, SealCtx *arena)
{

    /* Start with a value-copy of integer + bounded-array fields. We'll
     * overwrite the pointer fields below. The wasm_*, gpu_*, compute,
     * tui, allow_dynamic_*, present, *_count, *_set flags all travel
     * as scalars and are immutable-by-copy here. */
    *dst = *src;
    /* The sealed manifest is NOT allocator-owned for its strings; clear
     * the allocator pointer and set the `sealed` flag so hl_manifest_free
     * on dst short-circuits (the arena owns the strings; the arena's
     * destroy unmaps them). */
    dst->alloc = NULL;
    dst->sealed = 1;

    /* Strings: walk and dup each one into the arena. If any fails we
     * bail with -1; the arena's already-allocated portion stays put
     * (sealed-arena allocations can't be individually freed; the
     * caller is expected to destroy the arena and start over on
     * failure). */
    for (int i = 0; i < src->fs_read_count; i++)
        if (seal_str(arena, &dst->fs_read[i], src->fs_read[i]) != 0) goto fail;
    for (int i = 0; i < src->fs_write_count; i++)
        if (seal_str(arena, &dst->fs_write[i], src->fs_write[i]) != 0) goto fail;
    for (int i = 0; i < src->env_count; i++)
        if (seal_str(arena, &dst->env[i], src->env[i]) != 0) goto fail;
    for (int i = 0; i < src->secrets_count; i++)
        if (seal_str(arena, &dst->secrets[i], src->secrets[i]) != 0) goto fail;
    for (int i = 0; i < src->hosts_count; i++)
        if (seal_str(arena, &dst->hosts[i], src->hosts[i]) != 0) goto fail;
    if (seal_str(arena, &dst->csp, src->csp) != 0) goto fail;
    if (seal_str(arena, &dst->state_name, src->state_name) != 0) goto fail;
    /* exec: the declared commands. Position independent, so one copy. */
    dst->exec.alloc = NULL;
    dst->exec.data = NULL;
    dst->exec.cap = 0;
    if (src->exec.data && src->exec.len) {
        if (!arena->arena) {
            arena->need += src->exec.len + 16;
            dst->exec.data = src->exec.data;
        } else {
            dst->exec.data = sh_seal_arena_memdup(arena->arena, src->exec.data,
                                                  src->exec.len);
            if (!dst->exec.data) goto fail;
        }
        dst->exec.cap = src->exec.len;
    }
    for (int i = 0; i < src->cors_origin_count; i++)
        if (seal_str(arena, &dst->cors_origins[i], src->cors_origins[i]) != 0)
            goto fail;
    if (seal_str(arena, &dst->cors_methods, src->cors_methods) != 0) goto fail;
    if (seal_str(arena, &dst->cors_headers, src->cors_headers) != 0) goto fail;
    for (int i = 0; i < src->modules_count; i++)
        if (seal_str(arena, &dst->modules[i].name, src->modules[i].name) != 0)
            goto fail;
    for (int i = 0; i < src->databases.named_count; i++) {
        if (seal_str(arena, &dst->databases.named[i].name, src->databases.named[i].name) != 0)
            goto fail;
        if (seal_str(arena, &dst->databases.named[i].dsn, src->databases.named[i].dsn) != 0)
            goto fail;    }
    if (seal_str(arena, &dst->databases.internal, src->databases.internal) != 0)
        goto fail;
    for (int i = 0; i < src->databases.dynamic.host_count; i++)
        if (seal_str(arena, &dst->databases.dynamic.hosts[i], src->databases.dynamic.hosts[i]) != 0)
            goto fail;
    for (int i = 0; i < src->databases.dynamic.scheme_count; i++)
        if (seal_str(arena, &dst->databases.dynamic.schemes[i], src->databases.dynamic.schemes[i]) != 0)
            goto fail;
    /* kv.dynamic: read on every kv.open. Neither seal nor free knew about it,
     * so the sealed manifest kept pointing at allocator strings (which leaked,
     * and stayed writable) - a rewritten pattern would let kv.open reach any
     * host. */
    for (int i = 0; i < src->kv.dynamic.host_count; i++)
        if (seal_str(arena, &dst->kv.dynamic.hosts[i], src->kv.dynamic.hosts[i]) != 0)
            goto fail;
    for (int i = 0; i < src->kv.dynamic.scheme_count; i++)
        if (seal_str(arena, &dst->kv.dynamic.schemes[i], src->kv.dynamic.schemes[i]) != 0)
            goto fail;
    /* http.unix_sockets (#1228): read on every http+unix:// dial. */
    for (int i = 0; i < src->http_unix_socket_count; i++)
        if (seal_str(arena, &dst->http_unix_sockets[i], src->http_unix_sockets[i]) != 0)
            goto fail;
    /* net.unix_socket.paths (hull/net/unix-socket): read on every exchange. */
    for (int i = 0; i < src->unix_socket_path_count; i++)
        if (seal_str(arena, &dst->unix_socket_paths[i], src->unix_socket_paths[i]) != 0)
            goto fail;
    /* ssh.connect: the hosts an app may reach and the logins it may use.
     *
     * The value-copy above carries the struct's POINTERS across unchanged, so
     * without this the sealed manifest kept pointing at allocator-owned
     * strings - the one allowlist that grants outbound stream authority was
     * the one nothing sealed. It only escaped being a use-after-free because
     * hl_manifest_free did not know about these strings either, and leaked
     * them instead. */
    for (int i = 0; i < src->ssh.connect.host_count; i++)
        if (seal_str(arena, &dst->ssh.connect.hosts[i],
                     src->ssh.connect.hosts[i]) != 0) goto fail;
    /* ssh.tunnel: the relay that is actually dialled. Same reasoning, and the
     * same consequence if it is skipped - it is an allowlist, so an unsealed
     * entry is one an app could still be reading after the allocator that
     * owns it is gone. */
    for (int i = 0; i < src->ssh.tunnel.host_count; i++)
        if (seal_str(arena, &dst->ssh.tunnel.hosts[i],
                     src->ssh.tunnel.hosts[i]) != 0) goto fail;
    for (int i = 0; i < src->ssh.user_count; i++)
        if (seal_str(arena, &dst->ssh.users[i], src->ssh.users[i]) != 0)
            goto fail;
    /* limits: the route patterns the concurrency cap matches and the
     * proxies whose X-Forwarded-For it believes. */
    for (int i = 0; i < src->limits.route_count; i++)
        if (seal_str(arena, &dst->limits.route_patterns[i],
                     src->limits.route_patterns[i]) != 0) goto fail;
    for (int i = 0; i < src->limits.trusted_proxy_count; i++)
        if (seal_str(arena, &dst->limits.trusted_proxies[i],
                     src->limits.trusted_proxies[i]) != 0) goto fail;

    return 0;

fail:
    /* Don't zero dst - partial pointers into the arena are valid reads
     * (the arena is still mutable + alive); zeroing would also blow
     * away the integer fields. Caller treats -1 as "destroy the arena
     * and don't use dst". */
    return -1;
}

int hl_manifest_seal(HlManifest *dst, const HlManifest *src, ShSealArena *arena)
{
    if (!dst || !src || !arena) return -1;
    if (!src->present) {
        /* Nothing to seal - apps without a manifest declaration get
         * a deny-default policy elsewhere. Zero dst to be safe. */
        memset(dst, 0, sizeof(*dst));
        return -1;
    }
    if (sh_seal_arena_is_sealed(arena)) {
        /* Arena already sealed; can't allocate. Programming bug. */
        memset(dst, 0, sizeof(*dst));
        return -1;
    }
    SealCtx c = { arena, 0 };
    return manifest_seal_impl(dst, src, &c);
}

size_t hl_manifest_seal_bytes(const HlManifest *src)
{
    if (!src || !src->present) return 0;
    HlManifest scratch;
    SealCtx c = { NULL, 0 };
    (void)manifest_seal_impl(&scratch, src, &c);
    return c.need;
}

/* ── hl_manifest_check_env_refs ────────────────────────────────────── */

static int env_name_declared(const HlManifest *m, const char *var)
{
    for (int i = 0; i < m->secrets_count; i++)
        if (m->secrets[i] && strcmp(m->secrets[i], var) == 0) return 1;
    for (int i = 0; i < m->env_count; i++)
        if (m->env[i] && strcmp(m->env[i], var) == 0) return 1;
    return 0;
}

/* Check one list of values a "$VAR" may appear in. */
static int check_refs(const HlManifest *m, const char *field,
                      const char *const *vals, int n, char *err, size_t err_size)
{
    char var[128];
    for (int i = 0; i < n; i++) {
        if (!vals[i] || !hl_env_ref(vals[i], var, sizeof var)) continue;
        if (env_name_declared(m, var)) continue;
        if (err && err_size)
            snprintf(err, err_size,
                     "manifest: \"%s\" in %s reads the environment variable %s, "
                     "which the manifest does not declare. Add \"%s\" to "
                     "secrets (or to env, if scripts may also read it).",
                     vals[i], field, var, var);
        return -1;
    }
    return 0;
}

/* Every literal entry of a host list must be a well-formed pattern (#1227:
 * a "host:port" port is 1-65535, IPv6 takes one only in brackets). A
 * malformed entry matches nothing at run time; refusing it at load says why.
 * A "$VAR" entry is resolved, and so read, at match time. With @p no_port a
 * port is refused too (a list matched against peer addresses). */
static int check_patterns(const char *field, const char *const *vals, int n,
                          int no_port, char *err, size_t err_size)
{
    char var[128];
    for (int i = 0; i < n; i++) {
        if (!vals[i] || hl_env_ref(vals[i], var, sizeof var)) continue;
        const char *why = NULL;
        if (!hl_host_pattern_valid(vals[i]))
            why = "is not a host pattern (a port is 1-65535; an IPv6 address "
                  "takes one only in brackets, \"[::1]:8081\")";
        else if (no_port && hl_host_pattern_has_port(vals[i]))
            why = "names a port, which a peer address has none of here";
        if (!why) continue;
        if (err && err_size)
            snprintf(err, err_size, "manifest: \"%s\" in %s %s",
                     vals[i], field, why);
        return -1;
    }
    return 0;
}

int hl_manifest_check_env_refs(const HlManifest *m, char *err, size_t err_size)
{
    if (err && err_size) err[0] = '\0';
    if (!m) return 0;

    /* The default connection is the stdlib's and db.default()'s: it never
     * takes session-altering SQL (audit convergence phase 3). */
    for (int i = 0; i < m->databases.named_count; i++) {
        const HlManifestDbNamed *d = &m->databases.named[i];
        if (!d->session_control || !d->name || strcmp(d->name, "default") != 0)
            continue;
        if (err && err_size)
            snprintf(err, err_size,
                     "manifest: databases.named.default cannot have "
                     "session_control = true (the default connection is the "
                     "standard library's); declare a separate named "
                     "connection for session-altering SQL");
        return -1;
    }

    const char *dsns[HL_MANIFEST_MAX_DATABASES + 1];
    int ndsn = 0;
    for (int i = 0; i < m->databases.named_count && ndsn < HL_MANIFEST_MAX_DATABASES; i++)
        dsns[ndsn++] = m->databases.named[i].dsn;
    if (m->databases.internal)
        dsns[ndsn++] = m->databases.internal;

    if (check_refs(m, "hosts", m->hosts, m->hosts_count, err, err_size) != 0 ||
        check_refs(m, "databases.named", dsns, ndsn, err, err_size) != 0 ||
        check_refs(m, "databases.dynamic.hosts", m->databases.dynamic.hosts,
                   m->databases.dynamic.host_count, err, err_size) != 0 ||
        check_refs(m, "kv.dynamic.hosts", m->kv.dynamic.hosts,
                   m->kv.dynamic.host_count, err, err_size) != 0 ||
        check_refs(m, "ssh.connect.hosts", m->ssh.connect.hosts,
                   m->ssh.connect.host_count, err, err_size) != 0 ||
        check_refs(m, "ssh.connect.users", m->ssh.users,
                   m->ssh.user_count, err, err_size) != 0 ||
        check_refs(m, "ssh.tunnel.hosts", m->ssh.tunnel.hosts,
                   m->ssh.tunnel.host_count, err, err_size) != 0)
        return -1;
    if (check_patterns("hosts", m->hosts, m->hosts_count, 0, err, err_size) != 0 ||
        check_patterns("databases.dynamic.hosts", m->databases.dynamic.hosts,
                       m->databases.dynamic.host_count, 0, err, err_size) != 0 ||
        check_patterns("kv.dynamic.hosts", m->kv.dynamic.hosts,
                       m->kv.dynamic.host_count, 0, err, err_size) != 0 ||
        check_patterns("ssh.connect.hosts", m->ssh.connect.hosts,
                       m->ssh.connect.host_count, 0, err, err_size) != 0 ||
        check_patterns("ssh.tunnel.hosts", m->ssh.tunnel.hosts,
                       m->ssh.tunnel.host_count, 0, err, err_size) != 0 ||
        check_patterns("limits.trusted_proxies", m->limits.trusted_proxies,
                       m->limits.trusted_proxy_count, 1, err, err_size) != 0)
        return -1;
    /* http.unix_sockets (#1228): shape only; the paths are resolved (and the
     * "@state/" ones need a state directory) when the HTTP client is set up.
     * A list the extractor could not take whole is refused, not shortened. */
    if (m->http_unix_invalid) {
        if (err && err_size)
            snprintf(err, err_size, "manifest: http.unix_sockets (JS "
                     "http.unixSockets) must be a list of at most %d strings, "
                     "given once", HL_MANIFEST_MAX_HTTP_UNIX);
        return -1;
    }
    for (int i = 0; i < m->http_unix_socket_count; i++) {
        char why[64];
        if (!hl_http_unix_entry_valid(m->http_unix_sockets[i], why, sizeof why)) {
            if (err && err_size)
                snprintf(err, err_size, "manifest: \"%s\" in http.unix_sockets is "
                         "not a socket path (it holds %s)",
                         m->http_unix_sockets[i] ? m->http_unix_sockets[i] : "", why);
            return -1;
        }
    }
    /* net.unix_socket.paths (hull/net/unix-socket): the same shape, plus
     * whole "*" components. */
    if (m->unix_socket_invalid) {
        if (err && err_size)
            snprintf(err, err_size, "manifest: net.unix_socket.paths (JS "
                     "net.unixSocket.paths) must be a list of at most %d strings",
                     HL_MANIFEST_MAX_UNIX_SOCKETS);
        return -1;
    }
    for (int i = 0; i < m->unix_socket_path_count; i++) {
        char why[64];
        if (!hl_unix_entry_valid(m->unix_socket_paths[i], HL_UNIX_ENTRY_WILDCARD, why,
                                 sizeof why)) {
            if (err && err_size)
                snprintf(err, err_size, "manifest: \"%s\" in net.unix_socket.paths "
                         "is not a socket path (it holds %s)",
                         m->unix_socket_paths[i] ? m->unix_socket_paths[i] : "", why);
            return -1;
        }
    }
    return 0;
}
