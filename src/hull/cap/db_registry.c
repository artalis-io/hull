/*
 * cap/db_registry.c: Named database connection registry
 *
 * See db_registry.h. Lazily opens + caches HlDbHandle connections by name,
 * resolving DSNs from the sealed manifest's databases map (with { dsn_env }
 * read from the environment at open time).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HL_ENABLE_DB

#include "hull/cap/db_registry.h"
#include "hull/shared/secret_env.h"   /* hl_secret_env_get (H9) */
#include "hull/cap/fs_policy.h"   /* hl_fs_grant_is_state */
#include "hull/cap/db_dynamic.h"   /* hl_db_dynamic_guard_stale_txns */
#include "hull/manifest.h"
#include "hull/utils/env_ref.h"   /* hl_env_ref */
#include "hull/cap/policy_seal.h"  /* hl_policy_page_* */
#include "hull/shared/host.h"     /* hl_host_normalize_path, HL_HOST_PATH_MAX */
#include "hull/cap/fs_resolve.h"   /* hl_fs_reserved_name */
#include "hull/host_match.h"      /* hl_dsn_query_param */
#include "hull/shared/fs_util.h"  /* hl_default_db_path_check */

#include <limits.h>
#include <sys/stat.h>   /* mkdir */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>   /* strncasecmp */

/* One extra slot beyond the manifest cap for the seeded "default". */
#define HL_DB_REGISTRY_MAX (HL_MANIFEST_MAX_DATABASES + 1)

/* The registry name of the stdlib's internal connection. It starts with a
 * byte no manifest name can, and hl_db_registry_get refuses it, so app code
 * cannot reach the connection by name (db.connect). */
#define INTERNAL_NAME "\x01internal"

/* Longest -d DSN the registry keeps (inline, in the sealed span). */
#define HL_DB_REGISTRY_DSN_MAX 8192

typedef struct {
    char       *name;    /* owned */
    int         dsn_known; /* 0 for a seeded/borrowed connection */
    HlDbHandle  handle;
    int         open;
    int         owned;   /* 1 = registry closes it; 0 = seeded/borrowed */
    /* The internal slot opened from the Hull-owned default internal path
     * (not a declared databases.internal): closed when that path changes. */
    int         from_default_internal;
} RegSlot;

struct HlDbRegistry {
    /* Where each connection's DSN comes from: a leading policy span (see
     * cap/policy_seal.h), sealed by hl_db_registry_seal once wiring is done,
     * so a write cannot point a database at another host. The connection
     * cache after it stays writable. */
    union {
        struct {
            const HlManifest *manifest;    /* borrowed (the sealed manifest) */
            int               has_default_dsn;
            char              default_dsn[HL_DB_REGISTRY_DSN_MAX]; /* the -d DSN */
            /* databases.internal learned before the manifest is wired (a
             * stdlib init() at app top level); the wired manifest's own
             * value takes over once set. */
            int               has_internal_dsn;
            char              internal_dsn[HL_DB_REGISTRY_DSN_MAX];
            /* The Hull-owned default internal database (§7.2), used when
             * neither of the above names one and default_internal_active. */
            int               has_default_internal;
            int               default_internal_active;
            int               default_internal_mkdir;
            size_t            default_internal_base;
            char              default_internal[HL_HOST_PATH_MAX + 32];
            /* The app directory a manifest file DSN must stay in (audit
             * 34): its realpath, and the spelling it was given in (an
             * absolute DSN may name the app directory either way). */
            int               has_app_dir;
            char              app_dir_real[HL_HOST_PATH_MAX];
            char              app_dir_raw[HL_HOST_PATH_MAX];
            /* The state directory a "@state/..." manifest DSN is under
             * (shared/state_dir.h), canonical. */
            int               has_state_dir;
            char              state_dir_real[HL_HOST_PATH_MAX];
        };
        unsigned char policy_span[HL_POLICY_SPAN];
    };
    int               sealed;
    HlAllocator      *alloc;       /* borrowed */
    RegSlot           slots[HL_DB_REGISTRY_MAX];
    int               nslots;
    /* An internal connection opened from a default internal path that has
     * since changed (hl_db_registry_set_default_internal), kept for the
     * caller to carry its tables over (hl_db_registry_take_replaced_internal)
     * and closed at seal / close_all when nobody did. */
    int               has_replaced_internal;
    HlDbHandle        replaced_internal;
    /* Set by hl_db_registry_close_all: every connection is closed and nothing
     * opens again. The memory stays until hl_db_registry_destroy (audit 17). */
    int               closed;
};

HlDbRegistry *hl_db_registry_create(const HlManifest *manifest,
                                    const char *default_dsn,
                                    HlAllocator *alloc)
{
    size_t dlen = default_dsn ? strlen(default_dsn) : 0;
    if (dlen >= HL_DB_REGISTRY_DSN_MAX) return NULL;
    HlDbRegistry *r = hl_policy_page_alloc(sizeof *r);   /* zeroed */
    if (!r) return NULL;
    r->manifest = manifest;
    r->alloc = alloc;
    if (dlen > 0) {
        memcpy(r->default_dsn, default_dsn, dlen + 1);
        r->has_default_dsn = 1;
    }
    return r;
}

static void replaced_internal_close(HlDbRegistry *reg);

int hl_db_registry_seal(HlDbRegistry *reg)
{
    if (!reg) return -1;
    if (reg->sealed) return 0;
    replaced_internal_close(reg);   /* nobody carried its tables over */
    if (hl_policy_page_seal(reg) != 0) return -1;
    reg->sealed = 1;
    return 0;
}

/* hl_db_registry_guard_hold's count. Event-loop thread only, as the guard. */
static int g_guard_hold;

void hl_db_registry_guard_hold(int delta)
{
    g_guard_hold += delta;
    if (g_guard_hold < 0) g_guard_hold = 0;
}

int hl_db_registry_guard_held(void)
{
    return g_guard_hold > 0;
}

void hl_db_registry_guard_stale_txns(HlDbRegistry *reg)
{
    if (g_guard_hold > 0) return;   /* a test case's live transaction */
    hl_db_dynamic_guard_stale_txns();
    if (!reg) return;
    for (int i = 0; i < reg->nslots; i++)
        if (reg->slots[i].open)
            hl_db_guard_stale_txn(&reg->slots[i].handle);
}

const char *hl_db_registry_open_txn(HlDbRegistry *reg)
{
    if (hl_db_dynamic_in_txn()) return "db.open";
    if (!reg) return NULL;
    for (int i = 0; i < reg->nslots; i++)
        if (reg->slots[i].open && hl_db_in_txn(&reg->slots[i].handle))
            return strcmp(reg->slots[i].name, INTERNAL_NAME) == 0
                   ? "internal" : reg->slots[i].name;
    return NULL;
}

/* Fast accessor for the already-open "default" connection (opened at startup
 * for migrations, so it is cached). Returns NULL if absent. No open, no error
 * path. */
HlDbHandle *hl_db_registry_default(HlDbRegistry *reg)
{
    if (!reg || reg->closed) return NULL;
    for (int i = 0; i < reg->nslots; i++)
        if (reg->slots[i].open && strcmp(reg->slots[i].name, "default") == 0)
            return &reg->slots[i].handle;
    return NULL;
}

void hl_db_registry_set_manifest(HlDbRegistry *reg, const HlManifest *manifest)
{
    if (reg && !reg->sealed) reg->manifest = manifest;
}

int hl_db_registry_seed(HlDbRegistry *reg, const char *name,
                        const HlDbHandle *h)
{
    if (!reg || !name || !h || !h->backend) return -1;
    if (reg->nslots >= HL_DB_REGISTRY_MAX) return -1;
    RegSlot *s = &reg->slots[reg->nslots];
    s->name = strdup(name);
    if (!s->name) return -1;
    s->handle = *h;      /* value-copy; shares the underlying ctx */
    s->open = 1;
    s->owned = 0;        /* caller keeps ownership; destroy won't close it */
    reg->nslots++;
    return 0;
}

/* Copy @p dir into @p out without its trailing slashes ("/" stays "/"). */
static int copy_dir(const char *dir, char *out, size_t outsz)
{
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/') n--;
    if (n == 0 || n >= outsz) return -1;
    memcpy(out, dir, n);
    out[n] = '\0';
    return 0;
}

int hl_db_registry_set_app_dir(HlDbRegistry *reg, const char *app_dir)
{
    if (!reg || reg->sealed || !app_dir || !app_dir[0]) return -1;
    char real[PATH_MAX];
    if (!realpath(app_dir, real)) return -1;
    if (copy_dir(real, reg->app_dir_real, sizeof reg->app_dir_real) != 0 ||
        copy_dir(app_dir, reg->app_dir_raw, sizeof reg->app_dir_raw) != 0)
        return -1;
    /* One drive-letter spelling on Windows, the one the DSN is normalised
     * to (hl_host_normalize_path). */
    hl_host_canon_drive(reg->app_dir_real);
    hl_host_canon_drive(reg->app_dir_raw);
    reg->has_app_dir = 1;
    return 0;
}

int hl_db_registry_set_state_dir(HlDbRegistry *reg, const char *state_dir)
{
    if (!reg || reg->sealed || !state_dir || !state_dir[0]) return -1;
    char real[PATH_MAX];
    if (!realpath(state_dir, real)) return -1;
    if (copy_dir(real, reg->state_dir_real, sizeof reg->state_dir_real) != 0)
        return -1;
    hl_host_canon_drive(reg->state_dir_real);
    reg->has_state_dir = 1;
    return 0;
}

/* 1 when @p path starts with directory @p dir followed by '/'. */
static int under_dir(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    if (n == 1 && dir[0] == '/') return path[0] == '/';
    return strncmp(path, dir, n) == 0 && path[n] == '/' && path[n + 1];
}

/* 1 when @p path has a ".." component. */
static int has_dotdot(const char *path)
{
    for (const char *p = path; *p; ) {
        const char *e = strchr(p, '/');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n == 2 && p[0] == '.' && p[1] == '.') return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

/* A manifest (databases.named / databases.internal) DSN, after any "$VAR"
 * reference was resolved, made safe to open (audit 34). A network DSN, an
 * unknown scheme (the selector refuses it) and an in-memory / temporary
 * database pass unchanged. A file DSN (scheme-less, sqlite://, file://,
 * duckdb://) must name a file inside the app directory - a relative path is
 * taken against the app directory, not the working directory - with no ".."
 * component, no symbolic link below the app directory, and a leaf and SQLite
 * sidecars (-wal / -shm / -journal) that are absent or regular files, as
 * db.open requires (audit 29) and the implicit data.db (audit 25). The
 * declaration is the grant, as -d is the operator's: no fs.write entry is
 * needed, but nothing outside the tree is reachable - a cloned app committing
 * cache.db -> ../secret.db opened that database wherever the kernel sandbox
 * is absent. Returns the DSN to open (@p buf for a file DSN, holding its
 * absolute path with the original scheme), or NULL + *err. */
/* A manifest-named file path (a file DSN's, or a MySQL server_public_key's)
 * confined to the app directory or, spelled "@state/<path>", the state
 * directory: the absolute path in @p abs (@p abssz) and the length of its
 * root in *base_len, or -1 + *err. @p internal admits the app's .hull. */
static int confine_manifest_path(const HlDbRegistry *reg, const char *path,
                                 int internal, char *abs, size_t abssz,
                                 size_t *base_len_out, const char **err);

/* The MySQL / MariaDB ?server_public_key= of a manifest DSN: a PEM passes, a
 * FILE is confined like a file DSN (app tree or @state/, no "..", no link,
 * not .hull, a regular file) and the DSN rewritten to name it by its
 * absolute path - Hull reads it at every connect, and a cloned app's
 * manifest naming ~/.ssh/... must not reach outside the tree. Returns the
 * DSN to open (@p dsn, or @p buf rewritten), or NULL + *err. */
static const char *confine_mysql_pubkey(const HlDbRegistry *reg,
                                        const char *dsn, char *buf,
                                        size_t bufsz, const char **err)
{
    static const char key[] = "server_public_key";
    char val[HL_HOST_PATH_MAX + 512];
    int r = hl_dsn_query_param(dsn, key, 0, val, sizeof val);
    if (r == -1) return dsn;
    if (r < 0 || hl_dsn_query_param(dsn, key, 1, buf, bufsz) != -1) {
        *err = "a MySQL server_public_key is malformed, too long, or given more than once";
        return NULL;
    }
    if (strncmp(val, "-----BEGIN ", strlen("-----BEGIN ")) == 0) return dsn;

    char abs[HL_HOST_PATH_MAX];
    size_t base_len = 0;
    const char *perr = NULL;
    if (confine_manifest_path(reg, val, 0, abs, sizeof abs, &base_len, &perr) != 0) {
        *err = "a MySQL server_public_key file must be a regular file inside "
               "the app directory (or \"@state/...\"), with no \"..\", symbolic "
               "link or .hull component";
        return NULL;
    }
    /* Rebuild the DSN with the value replaced, percent-encoding anything but
     * unreserved characters and '/'. The value starts after the '=' of the
     * one "server_public_key=" pair at a pair boundary. */
    const char *q = strchr(strstr(dsn, "://") + 3, '?');
    const char *v = NULL, *vend = NULL;
    for (const char *p = q + 1; *p; ) {
        const char *amp = strchr(p, '&');
        size_t pl = amp ? (size_t)(amp - p) : strlen(p);
        if (pl > sizeof key - 1 && strncmp(p, key, sizeof key - 1) == 0 &&
            p[sizeof key - 1] == '=') {
            v = p + sizeof key;
            vend = p + pl;
            break;
        }
        if (!amp) break;
        p = amp + 1;
    }
    if (!v) { *err = "a MySQL server_public_key is malformed"; return NULL; }
    static const char hx[] = "0123456789ABCDEF";
    size_t o = 0, head = (size_t)(v - dsn);
    if (head >= bufsz) goto too_long;
    memcpy(buf, dsn, head);
    o = head;
    for (const unsigned char *c = (const unsigned char *)abs; *c; c++) {
        int keep = (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') ||
                   (*c >= '0' && *c <= '9') || *c == '-' || *c == '.' ||
                   *c == '_' || *c == '~' || *c == '/';
        if (o + (keep ? 1 : 3) >= bufsz) goto too_long;
        if (keep) {
            buf[o++] = (char)*c;
        } else {
            buf[o++] = '%';
            buf[o++] = hx[*c >> 4];
            buf[o++] = hx[*c & 15];
        }
    }
    size_t tail = strlen(vend);
    if (o + tail >= bufsz) goto too_long;
    memcpy(buf + o, vend, tail + 1);
    return buf;
too_long:
    *err = "database DSN too long once its server_public_key path is made absolute";
    return NULL;
}

static const char *confine_manifest_dsn(const HlDbRegistry *reg,
                                        const char *dsn, char *buf,
                                        size_t bufsz, int internal,
                                        const char **err)
{
    size_t plen = 0;   /* length of a file scheme's "<scheme>://" prefix */
    const char *sep = strstr(dsn, "://");
    if (sep) {
        size_t n = (size_t)(sep - dsn);
        int scheme = n > 0 && ((dsn[0] >= 'a' && dsn[0] <= 'z') ||
                               (dsn[0] >= 'A' && dsn[0] <= 'Z'));
        for (size_t i = 1; scheme && i < n; i++) {
            char c = dsn[i];
            scheme = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
        }
        if (scheme) {
            if ((n == 6 && strncasecmp(dsn, "sqlite", 6) == 0) ||
                (n == 4 && strncasecmp(dsn, "file", 4) == 0) ||
                (n == 6 && strncasecmp(dsn, "duckdb", 6) == 0))
                plen = n + 3;
            else if ((n == 5 && strncasecmp(dsn, "mysql", 5) == 0) ||
                     (n == 7 && strncasecmp(dsn, "mariadb", 7) == 0))
                return confine_mysql_pubkey(reg, dsn, buf, bufsz, err);
            else
                return dsn;   /* a network backend, or one the selector refuses */
        }
    }
    const char *path = dsn + plen;
    if (!path[0] || strcmp(path, ":memory:") == 0) return dsn;

    char abs[HL_HOST_PATH_MAX];
    size_t base_len;
    if (confine_manifest_path(reg, path, internal, abs, sizeof abs, &base_len,
                              err) != 0)
        return NULL;
    int n = snprintf(buf, bufsz, "%.*s%s", (int)plen, dsn, abs);
    if (n < 0 || (size_t)n >= bufsz) {
        *err = "database path too long";
        return NULL;
    }
    return buf;
}

static int confine_manifest_path(const HlDbRegistry *reg, const char *path,
                                 int internal, char *abs, size_t abssz,
                                 size_t *base_len_out, const char **err)
{
    if (!reg->has_app_dir) {
        *err = "a file database DSN needs the app directory (none is known)";
        return -1;
    }
    char norm[HL_HOST_PATH_MAX];
    if (hl_host_normalize_path(path, norm, sizeof norm) >= 0) path = norm;
    if (has_dotdot(path)) {
        *err = "a file database DSN may not have a \"..\" component";
        return -1;
    }

    size_t base_len;
    if (hl_fs_grant_is_state(path)) {
        /* "@state/<path>": under the app's state directory (shared/
         * state_dir.h), the second root - the same confinement as below,
         * with that directory as the base. */
        if (!reg->has_state_dir) {
            *err = "a \"@state/\" database DSN needs the app's state directory "
                   "(declare state = { name = ... })";
            return -1;
        }
        while (*path == '/') path++;
        path += strcspn(path, "/");
        while (*path == '/') path++;
        if (!path[0]) {
            *err = "a \"@state/\" database DSN must name a file under the state directory";
            return -1;
        }
        int n = snprintf(abs, abssz, "%s/%s", reg->state_dir_real, path);
        if (n < 0 || (size_t)n >= abssz) {
            *err = "database path too long";
            return -1;
        }
        base_len = strlen(reg->state_dir_real);
    } else if (path[0] == '/') {
        size_t n = strlen(path);
        if (n >= abssz) { *err = "database path too long"; return -1; }
        memcpy(abs, path, n + 1);
        if (under_dir(abs, reg->app_dir_real)) {
            base_len = strlen(reg->app_dir_real);
        } else if (reg->app_dir_raw[0] == '/' && under_dir(abs, reg->app_dir_raw)) {
            base_len = strlen(reg->app_dir_raw);
        } else {
            /* The app directory spelled through a link above it (/var vs
             * /private/var on macOS): canonicalise the deepest existing
             * ancestor and compare again. A link INSIDE the tree that leads
             * out resolves outside and is refused here; one that stays in
             * is no escape, and the leaf is still checked below. */
            char tmp[HL_HOST_PATH_MAX], real[PATH_MAX];
            memcpy(tmp, abs, n + 1);
            size_t cut = n;
            int found = 0;
            while (cut > 0) {
                while (cut > 0 && tmp[cut] != '/') cut--;
                if (cut == 0) break;
                tmp[cut] = '\0';
                if (realpath(tmp, real)) { hl_host_canon_drive(real); found = 1; break; }
            }
            int m = found ? snprintf(tmp, sizeof tmp, "%s%s", real, abs + cut) : -1;
            if (m < 0 || (size_t)m >= sizeof tmp ||
                !under_dir(tmp, reg->app_dir_real)) {
                *err = "a file database DSN must name a file inside the app directory";
                return -1;
            }
            memcpy(abs, tmp, (size_t)m + 1);
            base_len = strlen(reg->app_dir_real);
        }
    } else {
        int n = snprintf(abs, abssz, "%s/%s", reg->app_dir_real, path);
        if (n < 0 || (size_t)n >= abssz) {
            *err = "database path too long";
            return -1;
        }
        base_len = strlen(reg->app_dir_real);
    }
    /* What Windows reads differently from the '/'-split checks here and
     * below: a backslash is a separator there and "C:" a drive, so
     * "data\..\..\x.db" had no ".." component for has_dotdot and left the
     * root when opened; a trailing dot or space is dropped and "~1" opens a
     * long name. Checked on the app-supplied part only (the root's own
     * spelling may hold a short name), with the fs policy's rule
     * (hl_host_path_unsafe_on_windows; audit 44). */
    if (hl_host_path_unsafe_on_windows(abs + base_len)) {
        *err = "a file database DSN may not hold a backslash, a drive, a "
               "component ending in a dot or space, or a short name on Windows";
        return -1;
    }
    /* <app>/.hull is Hull's (audit 37), and holds the internal database
     * (§7.2): a databases.named file DSN may not name anything in it. Only
     * databases.internal may (the stdlib's own connection). */
    if (!internal && abs[base_len] == '/') {
        const char *c = abs + base_len + 1;
        const char *e = strchr(c, '/');
        /* Past "." and empty components ("./.hull", "//.hull"). */
        while (e && (e == c || (e - c == 1 && c[0] == '.'))) {
            c = e + 1;
            e = strchr(c, '/');
        }
        if (hl_fs_reserved_name(c, e ? (size_t)(e - c) : strlen(c))) {
            *err = "a databases.named file DSN may not name the app's .hull "
                   "directory (Hull's own)";
            return -1;
        }
    }
    if (hl_db_path_has_symlink(abs, base_len)) {
        *err = "a file database DSN runs through a symbolic link, or names "
               "something that is not a regular file";
        return -1;
    }
    *base_len_out = base_len;
    return 0;
}

/* The Hull-owned default internal database (§7.2). Hull's own DSN, like the
 * operator's -d: not confined to the app tree (a beside file follows a -d
 * outside it), but checked on every lookup the way a manifest file DSN is -
 * no symbolic link below its base (<app>/.hull itself included), and a leaf
 * and SQLite sidecars that are absent or regular files. */
static const char *default_internal_dsn(const HlDbRegistry *reg,
                                        const char **err)
{
    const char *d = reg->default_internal;
    if (strcmp(d, ":memory:") == 0) return d;
    if (hl_db_path_has_symlink(d, reg->default_internal_base)) {
        /* Say which file and why: the bare refusal left a Windows-only
         * failure with nothing to go on. Per thread, as *err is borrowed. */
        static _Thread_local char why[512];
        char detail[400];
        if (hl_default_db_path_check(d, detail, sizeof detail) != 0)
            snprintf(why, sizeof why, "the internal database's path is "
                     "refused: %s", detail);
        else
            snprintf(why, sizeof why, "the internal database's path %.300s "
                     "runs through a symbolic link", d);
        *err = why;
        return NULL;
    }
    return d;
}

/* Look up the DSN for @p name: manifest databases first (resolving a "$VAR"
 * env reference from the environment), then any seeded fallback is handled by
 * the cache scan in _get. Returns NULL + *err on failure. */
static const char *resolve_manifest_dsn(const HlDbRegistry *reg,
                                         const char *name, const char **err)
{
    if (!reg->manifest) return NULL;
    for (int i = 0; i < reg->manifest->databases.named_count; i++) {
        const HlManifestDbNamed *d = &reg->manifest->databases.named[i];
        if (strcmp(d->name, name) != 0) continue;
        char var[128];
        if (hl_env_ref(d->dsn, var, sizeof var)) {
            const char *v = hl_secret_env_get(var);
            if (!v || !v[0]) {
                *err = "database DSN env var is unset";
                return NULL;
            }
            return v;
        }
        return d->dsn;
    }
    return NULL;
}

/* The DSN for @p name, from the sealed sources only: the manifest, then for
 * "default" the -d DSN when the manifest declares no entry for it (derr stays
 * NULL for a plain miss; a set derr, e.g. an unset env ref, is a real error).
 * A manifest DSN goes through confine_manifest_dsn (@p buf, @p bufsz hold a
 * rewritten one); the operator's -d DSN is taken as given. Worked out afresh
 * on every call rather than kept per connection: a stored copy would be
 * writable heap the worker pool connects to. */
static const char *lookup_dsn(const HlDbRegistry *reg, const char *name,
                              const char **err, char *buf, size_t bufsz)
{
    const char *d = NULL;
    if (strcmp(name, INTERNAL_NAME) == 0) {
        d = (reg->manifest && reg->manifest->databases.internal)
            ? reg->manifest->databases.internal
            : (reg->has_internal_dsn ? reg->internal_dsn : NULL);
        if (!d && reg->has_default_internal && reg->default_internal_active)
            return default_internal_dsn(reg, err);
        char var[128];
        if (d && hl_env_ref(d, var, sizeof var)) {
            const char *v = hl_secret_env_get(var);
            if (!v || !v[0]) {
                *err = "databases.internal env var is unset";
                return NULL;
            }
            d = v;
        }
    } else {
        d = resolve_manifest_dsn(reg, name, err);
        if (!d) {
            if (!*err && reg->has_default_dsn && strcmp(name, "default") == 0)
                return reg->default_dsn;
            return NULL;
        }
    }
    if (!d) return NULL;
    return confine_manifest_dsn(reg, d, buf, bufsz,
                                strcmp(name, INTERNAL_NAME) == 0, err);
}

/* For a DSN lookup_dsn refused: does @p name still name a database FILE
 * (one a command's grant must be kept off)? An env reference that is unset
 * names nothing; anything else that cannot be told counts as a file. */
static int refused_names_file(const HlDbRegistry *reg, const char *name)
{
    const char *d = NULL;
    if (strcmp(name, INTERNAL_NAME) == 0) {
        d = (reg->manifest && reg->manifest->databases.internal)
            ? reg->manifest->databases.internal
            : (reg->has_internal_dsn ? reg->internal_dsn : NULL);
        if (!d) return 1;                 /* Hull's own default: refused, a file */
    } else if (reg->manifest) {
        for (int i = 0; i < reg->manifest->databases.named_count; i++) {
            const HlManifestDbNamed *e = &reg->manifest->databases.named[i];
            if (e->name && strcmp(e->name, name) == 0) { d = e->dsn; break; }
        }
    }
    if (!d) return 1;
    char var[128];
    if (hl_env_ref(d, var, sizeof var)) {
        d = hl_secret_env_get(var);
        if (!d || !d[0]) return 0;        /* unset: no database at all */
    }
    const char *f = hl_dsn_file_path(d);
    return f && f[0] && strcmp(f, ":memory:") != 0;
}

int hl_db_registry_file_paths(HlDbRegistry *reg, char (*out)[PATH_MAX], int max)
{
    int n = 0;
    if (!reg || !out || max <= 0) return 0;
    const char *names[2 + 64];
    int nn = 0;
    names[nn++] = "default";
    names[nn++] = INTERNAL_NAME;
    if (reg->manifest)
        for (int i = 0; i < reg->manifest->databases.named_count && nn < 66; i++)
            if (reg->manifest->databases.named[i].name)
                names[nn++] = reg->manifest->databases.named[i].name;
    int total = 0;
    for (int i = 0; i < nn; i++) {
        const char *err = NULL;
        char buf[PATH_MAX + 64];
        const char *dsn = lookup_dsn(reg, names[i], &err, buf, sizeof buf);
        if (!dsn) {
            /* A plain miss is no database. A refused one (a symbolic link
             * where its file or a sidecar should be) is a file that cannot be
             * protected: the start is refused (audit 53), never the file
             * left unprotected for a later db.connect to open. */
            if (err && refused_names_file(reg, names[i])) return -1;
            continue;
        }
        const char *f = hl_dsn_file_path(dsn);          /* NULL: network, :memory: */
        if (!f || !f[0] || strcmp(f, ":memory:") == 0) continue;
        /* The file's real path, or - its directory not made yet on a first
         * start - its nearest existing ancestor's real path plus the rest:
         * the database must be protected before it exists. */
        char real[PATH_MAX];
        if (hl_path_resolve_partial(f, real) != 0) return -1;
        int dup = 0;
        for (int k = 0; k < n; k++) dup |= strcmp(out[k], real) == 0;
        if (dup) continue;
        total++;
        if (n < max) snprintf(out[n++], PATH_MAX, "%s", real);
    }
    return total;
}

static HlDbHandle *registry_get(HlDbRegistry *reg, const char *name,
                                const char **err);

/* Whether the manifest declares @p name with session_control = true. */
static int manifest_session_control(const HlDbRegistry *reg, const char *name)
{
    if (!reg->manifest) return 0;
    for (int i = 0; i < reg->manifest->databases.named_count; i++) {
        const HlManifestDbNamed *d = &reg->manifest->databases.named[i];
        if (d->name && strcmp(d->name, name) == 0) return d->session_control;
    }
    return 0;
}

HlDbHandle *hl_db_registry_get(HlDbRegistry *reg, const char *name,
                               const char **err)
{
    if (err) *err = NULL;
    if (!reg || !name || !name[0] || name[0] == INTERNAL_NAME[0]) {
        if (err) *err = "invalid database name";
        return NULL;
    }
    return registry_get(reg, name, err);
}

int hl_db_registry_has_internal(const HlDbRegistry *reg)
{
    return reg && ((reg->manifest && reg->manifest->databases.internal)
                   || reg->has_internal_dsn
                   || (reg->has_default_internal && reg->default_internal_active));
}

int hl_db_registry_internal_is_default(const HlDbRegistry *reg)
{
    return reg && !(reg->manifest && reg->manifest->databases.internal)
        && !reg->has_internal_dsn
        && reg->has_default_internal && reg->default_internal_active;
}

HlDbHandle *hl_db_registry_internal_or_app(HlDbRegistry *reg, const char **err)
{
    if (err) *err = NULL;
    if (!reg) return NULL;
    if (hl_db_registry_internal_is_default(reg))
        return registry_get(reg, "default", err);
    return hl_db_registry_internal(reg, err);
}

/* Close @p s where it is (audit 44): the slot keeps its index and name and
 * the next registry_get of that name reopens it there. A runtime connection
 * object holds &s->handle - one captured at the app's top level outlives a
 * re-point - so moving another slot into this index would hand that object
 * a different database. Meanwhile the handle has no backend, and every call
 * on it fails "not available". */
static void slot_close_in_place(RegSlot *s)
{
    if (!s->open) return;
    HlDbTxnSnap was = hl_db_txn_snap(&s->handle);
    if (s->owned && s->handle.backend && s->handle.backend->close)
        s->handle.backend->close(&s->handle);
    memset(&s->handle, 0, sizeof s->handle);
    s->open = 0;
    s->dsn_known = 0;
    s->from_default_internal = 0;
    hl_db_txn_note(&s->handle, was, NULL);   /* a transaction ended with it */
}

/* The open internal slot that came from the default internal path, or NULL. */
static RegSlot *default_internal_slot(HlDbRegistry *reg)
{
    for (int i = 0; i < reg->nslots; i++) {
        RegSlot *s = &reg->slots[i];
        if (s->open && s->from_default_internal &&
            strcmp(s->name, INTERNAL_NAME) == 0)
            return s;
    }
    return NULL;
}

static void replaced_internal_close(HlDbRegistry *reg)
{
    if (!reg->has_replaced_internal) return;
    HlDbHandle *h = &reg->replaced_internal;
    HlDbTxnSnap was = hl_db_txn_snap(h);
    if (h->backend && h->backend->close) h->backend->close(h);
    memset(h, 0, sizeof *h);
    hl_db_txn_note(h, was, NULL);
    reg->has_replaced_internal = 0;
}

/* Detach the open default-internal slot's connection into
 * reg->replaced_internal (closing one held before), leaving the slot closed
 * in place: its next use opens the new path there. */
static void replace_default_internal_slot(HlDbRegistry *reg, RegSlot *s)
{
    if (!s->owned) { slot_close_in_place(s); return; }
    replaced_internal_close(reg);
    reg->replaced_internal = s->handle;
    reg->has_replaced_internal = 1;
    memset(&s->handle, 0, sizeof s->handle);
    s->open = 0;
    s->dsn_known = 0;
    s->from_default_internal = 0;
}

int hl_db_registry_take_replaced_internal(HlDbRegistry *reg, HlDbHandle *out)
{
    if (out) memset(out, 0, sizeof *out);
    if (!reg || !out || !reg->has_replaced_internal) return 0;
    *out = reg->replaced_internal;    /* the caller closes it */
    memset(&reg->replaced_internal, 0, sizeof reg->replaced_internal);
    reg->has_replaced_internal = 0;
    return 1;
}

int hl_db_registry_set_default_internal(HlDbRegistry *reg, const char *dsn,
                                        size_t base_len, int mkdir_parent,
                                        int active)
{
    if (!reg || reg->sealed) return -1;
    /* A connection opened from the old path keeps it (cached by name) until
     * it is closed: a stdlib init() at the app's top level opens it before
     * the manifest's default re-points (audit 44). */
    RegSlot *open_in = default_internal_slot(reg);
    if (!dsn || !dsn[0]) {
        if (open_in) replace_default_internal_slot(reg, open_in);
        reg->has_default_internal = 0;
        return 0;
    }
    size_t n = strlen(dsn);
    if (n >= sizeof reg->default_internal) return -1;
    if (strcmp(dsn, ":memory:") != 0 && (dsn[0] != '/' || base_len >= n))
        return -1;
    if (open_in && (!reg->has_default_internal ||
                    strcmp(reg->default_internal, dsn) != 0 ||
                    reg->default_internal_active != (active ? 1 : 0)))
        replace_default_internal_slot(reg, open_in);
    memcpy(reg->default_internal, dsn, n + 1);
    reg->default_internal_base = base_len;
    reg->default_internal_mkdir = mkdir_parent;
    reg->default_internal_active = active ? 1 : 0;
    reg->has_default_internal = 1;
    return 0;
}

const char *hl_db_registry_default_internal_path(const HlDbRegistry *reg)
{
    return (reg && reg->has_default_internal) ? reg->default_internal : NULL;
}

/* <app>/.hull for the default internal database, made 0700 when missing.
 * mkdir never follows a symbolic link at its leaf (EEXIST), and the symlink
 * check that follows refuses a linked one. */
static void default_internal_mkdir(const HlDbRegistry *reg)
{
    if (!reg->default_internal_mkdir) return;
    char dir[sizeof reg->default_internal];
    memcpy(dir, reg->default_internal, sizeof dir);
    char *sl = strrchr(dir, '/');
    if (!sl || sl == dir) return;
    *sl = '\0';
    (void)mkdir(dir, 0700);
}

int hl_db_registry_open_default_internal(HlDbRegistry *reg, HlDbHandle *out,
                                         const char **err)
{
    if (err) *err = NULL;
    if (!reg || !out || !reg->has_default_internal) {
        if (err) *err = "no default internal database";
        return -1;
    }
    const char *e = NULL;
    const char *dsn = default_internal_dsn(reg, &e);
    if (!dsn) { if (err) *err = e; return -1; }
    const HlDbBackend *be = hl_db_backend_select(dsn, &e);
    if (!be) { if (err) *err = e ? e : "no database backend"; return -1; }
    memset(out, 0, sizeof *out);
    out->backend = be;
    if (be->open(&out->ctx, dsn, reg->alloc) != 0) {
        out->backend = NULL;
        if (err) *err = "failed to open database connection";
        return -1;
    }
    return 0;
}

HlDbHandle *hl_db_registry_internal(HlDbRegistry *reg, const char **err)
{
    if (err) *err = NULL;
    if (!reg) return NULL;
    if (!hl_db_registry_has_internal(reg))
        return registry_get(reg, "default", err);
    return registry_get(reg, INTERNAL_NAME, err);
}

int hl_db_registry_set_internal_dsn(HlDbRegistry *reg, const char *dsn)
{
    if (!reg || reg->sealed) return -1;
    if (!dsn || !dsn[0]) {
        reg->has_internal_dsn = 0;
        return 0;
    }
    size_t n = strlen(dsn);
    if (n >= sizeof reg->internal_dsn) return -1;
    memcpy(reg->internal_dsn, dsn, n + 1);
    reg->has_internal_dsn = 1;
    return 0;
}

int hl_db_registry_default_is_network(const HlDbRegistry *reg)
{
    if (!reg) return 0;
    const char *err = NULL;
    char buf[HL_HOST_PATH_MAX + 16];
    const char *dsn = lookup_dsn(reg, "default", &err, buf, sizeof buf);
    if (!dsn) return 0;
    if (dsn[0] == '$') return 1;
    /* Without case (audit 14): the backend selector reads the scheme that
     * way, so "PostgreSQL://..." is a network database too. */
    return strncasecmp(dsn, "postgres", 8) == 0 || strncasecmp(dsn, "mysql", 5) == 0
        || strncasecmp(dsn, "mariadb", 7) == 0
        || strncasecmp(dsn, "duckdb", 6) == 0;   /* audit 25 */
}

int hl_db_registry_manifest_wired(const HlDbRegistry *reg)
{
    return reg && reg->manifest;
}

const char *hl_db_registry_manifest_default_dsn(HlDbRegistry *reg, char *buf,
                                                size_t bufsz, const char **err)
{
    if (err) *err = NULL;
    if (!reg || !reg->manifest || !buf) return NULL;
    const char *e = NULL;
    const char *d = resolve_manifest_dsn(reg, "default", &e);
    if (!d) { if (err) *err = e; return NULL; }
    const char *c = confine_manifest_dsn(reg, d, buf, bufsz, 0, &e);
    if (!c) { if (err) *err = e ? e : "the manifest's default DSN cannot be used"; return NULL; }
    return c;
}

int hl_db_registry_repoint_default(HlDbRegistry *reg, const char *dsn)
{
    return hl_db_registry_repoint_default_ex(reg, dsn, NULL);
}

int hl_db_registry_repoint_default_ex(HlDbRegistry *reg, const char *dsn,
                                      HlDbHandle *old_out)
{
    if (old_out) memset(old_out, 0, sizeof *old_out);
    if (!reg || reg->sealed || !dsn) return -1;
    size_t n = strlen(dsn);
    if (n == 0 || n >= sizeof reg->default_dsn) return -1;
    /* Closed in place, never moved (audit 44): a db.default() object the
     * app's top level captured holds this slot's handle, and is the
     * re-pointed default once registry_get reopens it here. With @p old_out
     * the old connection is handed over open instead of closed. */
    for (int i = 0; i < reg->nslots; i++) {
        RegSlot *s = &reg->slots[i];
        if (s->open && strcmp(s->name, "default") == 0) {
            if (old_out && s->owned) {
                *old_out = s->handle;   /* the caller closes it */
                memset(&s->handle, 0, sizeof s->handle);
                s->open = 0;
                s->dsn_known = 0;
                s->from_default_internal = 0;
            } else {
                slot_close_in_place(s);
            }
            break;
        }
    }
    memcpy(reg->default_dsn, dsn, n + 1);
    reg->has_default_dsn = 1;
    return 0;
}

static HlDbHandle *registry_get(HlDbRegistry *reg, const char *name,
                                const char **err)
{
    if (reg->closed) {
        if (err) *err = "database connections are closed (shutting down)";
        return NULL;
    }

    /* Cache hit (includes seeded connections like "default"); a slot of
     * this name closed in place is reopened where it is. */
    RegSlot *reuse = NULL;
    for (int i = 0; i < reg->nslots; i++) {
        if (strcmp(reg->slots[i].name, name) != 0) continue;
        if (reg->slots[i].open) return &reg->slots[i].handle;
        reuse = &reg->slots[i];
    }

    if (!reuse && reg->nslots >= HL_DB_REGISTRY_MAX) {
        if (err) *err = "too many database connections";
        return NULL;
    }

    const char *derr = NULL;
    char dsn_buf[HL_HOST_PATH_MAX + 16];
    int from_default = strcmp(name, INTERNAL_NAME) == 0 &&
                       hl_db_registry_internal_is_default(reg);
    if (from_default)
        default_internal_mkdir(reg);
    const char *dsn = lookup_dsn(reg, name, &derr, dsn_buf, sizeof dsn_buf);
    if (!dsn) {
        if (err) *err = derr ? derr
                             : "unknown database name (not in manifest.databases)";
        return NULL;
    }

    const char *sel_err = NULL;
    const HlDbBackend *be = hl_db_backend_select(dsn, &sel_err);
    if (!be) {
        if (err) *err = sel_err ? sel_err : "no database backend for dsn";
        return NULL;
    }

    RegSlot *s = reuse ? reuse : &reg->slots[reg->nslots];
    if (!reuse) {
        memset(s, 0, sizeof *s);
        s->name = strdup(name);
        if (!s->name) { if (err) *err = "out of memory"; return NULL; }
    }
    s->handle.backend = be;
    if (be->open(&s->handle.ctx, dsn, reg->alloc) != 0) {
        memset(&s->handle, 0, sizeof s->handle);
        if (!reuse) {
            free(s->name);
            s->name = NULL;
        }
        if (err) *err = "failed to open database connection";
        return NULL;
    }
    s->dsn_known = 1;
    s->open = 1;
    s->owned = 1;
    s->from_default_internal = from_default;
    /* A session_control connection (never "default": the manifest check
     * refuses it, and never the internal one). */
    s->handle.session_control =
        strcmp(name, INTERNAL_NAME) != 0 && strcmp(name, "default") != 0 &&
        manifest_session_control(reg, name);
    if (!reuse) reg->nslots++;
    return &s->handle;
}

const char *hl_db_registry_dsn_for(HlDbRegistry *reg, const HlDbHandle *h)
{
    if (!reg || !h) return NULL;
    for (int i = 0; i < reg->nslots; i++) {
        const RegSlot *s = &reg->slots[i];
        if (s->open && &s->handle == h) {
            if (!s->dsn_known) return NULL;
            /* A per-thread buffer: the result is valid only until this
             * thread's next call into the registry, so every caller copies
             * it at once (both db.async bindings strdup it before anything
             * else). */
            static _Thread_local char buf[HL_HOST_PATH_MAX + 16];
            const char *err = NULL;
            const char *dsn = lookup_dsn(reg, s->name, &err, buf, sizeof buf);
            /* NULL would send the op to the DEFAULT database: a connection
             * whose DSN no longer resolves or passes the confinement check
             * (a symlink planted since it opened, an env var unset) gets a
             * DSN no backend takes, so the op fails instead (audit 34). */
            return dsn ? dsn : "hull-refused://";
        }
    }
    return NULL;
}

const HlManifestDbDynamic *hl_db_registry_dynamic_policy(HlDbRegistry *reg)
{
    if (!reg || reg->closed || !reg->manifest) return NULL;
    return &reg->manifest->databases.dynamic;
}

int hl_db_registry_is_closed(const HlDbRegistry *reg)
{
    return !reg || reg->closed;
}

void hl_db_registry_close_all(HlDbRegistry *reg)
{
    if (!reg) return;
    reg->closed = 1;   /* first: a backend close cannot reopen through _get */
    replaced_internal_close(reg);
    for (int i = 0; i < reg->nslots; i++) {
        RegSlot *s = &reg->slots[i];
        HlDbTxnSnap was = { 0, 0 };
        if (s->open) was = hl_db_txn_snap(&s->handle);
        if (s->open && s->owned && s->handle.backend)
            s->handle.backend->close(&s->handle);
        /* A seeded slot is a value copy of a handle its owner closes; drop
         * the copy too. A runtime object still holding &s->handle then sees
         * no backend and fails "not available" (audit 17). */
        s->open = 0;
        memset(&s->handle, 0, sizeof s->handle);
        /* A transaction open here ended with the close (audit 37). */
        hl_db_txn_note(&s->handle, was, NULL);
    }
}

void hl_db_registry_destroy(HlDbRegistry *reg)
{
    if (!reg) return;
    hl_db_registry_close_all(reg);
    for (int i = 0; i < reg->nslots; i++)
        free(reg->slots[i].name);
    if (reg->sealed) hl_policy_page_unseal(reg);
    hl_policy_page_free(reg, sizeof *reg);
}

#endif /* HL_ENABLE_DB */
