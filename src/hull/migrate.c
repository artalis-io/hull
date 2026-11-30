/*
 * migrate.c - SQL migration runner
 *
 * Discovers .sql files from embedded entries or filesystem,
 * tracks applied migrations in _hull_migrations table,
 * executes pending ones in filename order.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HL_ENABLE_DB

#include "hull/migrate.h"
#include "hull/utils/alloc.h"
#include "hull/vfs.h"
#include "hull/cap/db_backend.h"
#include "hull/cap/db.h"       /* hl_cap_db_check_namespace */
#include "hull/cap/db_budget.h"
#include "hull/cap/db_session_sql.h"  /* the migration lock is Hull's own */
#include "hull/cap/crypto.h"   /* hl_cap_crypto_sha256 */
#include "utils/hex.h"        /* hl_hex_encode */

#include <dirent.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "log.h"

/* ── Tracking table ───────────────────────────────────────────────── */

/* Portable across SQLite, Postgres, and MySQL: `name` is the primary key (the
 * runner dedupes by name and orders by filename, so no surrogate id is
 * needed), and `applied_at` is written explicitly by the runner instead of
 * via a backend-specific DEFAULT. `name` is VARCHAR(255), not TEXT: MySQL
 * cannot index a TEXT/BLOB primary key without a prefix length, and a
 * migration name is a short filename. VARCHAR carries TEXT affinity on SQLite
 * and is directly comparable to text on Postgres, so the `WHERE name = ?`
 * lookup is unaffected. Existing databases created with the older id/
 * AUTOINCREMENT (or TEXT-PK) schema keep working: CREATE IF NOT EXISTS is a
 * no-op and the INSERT below names its columns. */
static const char *CREATE_TABLE_SQL =
    "CREATE TABLE IF NOT EXISTS _hull_migrations ("
    "  name VARCHAR(255) NOT NULL PRIMARY KEY,"
    "  applied_at TEXT NOT NULL,"
    "  checksum VARCHAR(64)"
    ")";

static int noop_row_cb(void *ctx, HlColumn *cols, int ncols)
{
    (void)ctx; (void)cols; (void)ncols;
    return 1;
}

static int ensure_tracking_table(HlDbHandle *h)
{
    if (hl_db_exec(h, CREATE_TABLE_SQL, NULL, 0) < 0) {
        log_error("[hull:migrate] cannot create tracking table: %s",
                  hl_db_errmsg(h));
        return -1;
    }
    /* A table made before the checksum column existed gets it (nullable;
     * such rows are backfilled from the SQL as it is now). */
    static const char probe[] = "SELECT checksum FROM _hull_migrations WHERE 1 = 0";
    if (hl_db_query(h, probe, NULL, 0, noop_row_cb, NULL, NULL) != 0 &&
        hl_db_exec(h, "ALTER TABLE _hull_migrations ADD COLUMN checksum VARCHAR(64)",
                   NULL, 0) < 0) {
        /* Two processes on one database at their first start after an
         * upgrade (a server and a jobs worker) both try the ALTER; the
         * loser's fails with "duplicate column". The column exists either
         * way - probe again before refusing to start. */
        if (hl_db_query(h, probe, NULL, 0, noop_row_cb, NULL, NULL) == 0)
            return 0;
        log_error("[hull:migrate] cannot add the checksum column: %s",
                  hl_db_errmsg(h));
        return -1;
    }
    return 0;
}

/* sha256 hex of a migration's SQL. */
static void sql_checksum(const char *sql, size_t len, char hex[65])
{
    uint8_t d[32];
    if (hl_cap_crypto_sha256(sql, len, d) != 0) { hex[0] = '\0'; return; }
    hl_hex_encode(d, 32, hex, 65);
}

/* ── Check if a migration has been applied ────────────────────────── */

typedef struct {
    int  found;
    int  has_sum;
    char sum[65];
} AppliedRow;

static int migrate_found_cb(void *ctx, HlColumn *cols, int ncols)
{
    AppliedRow *r = (AppliedRow *)ctx;
    r->found = 1;
    if (ncols > 0 && (cols[0].value.type == HL_TYPE_TEXT ||
                      cols[0].value.type == HL_TYPE_BLOB) &&
        cols[0].value.len == 64) {
        memcpy(r->sum, cols[0].value.s, 64);
        r->sum[64] = '\0';
        r->has_sum = 1;
    }
    return 1;   /* one row is enough; stop the scan */
}

/* 1 applied, 0 not, -1 when the lookup itself failed. A failed lookup read
 * as "not applied" and ran the migration again - on a dropped connection, a
 * locked database, a timeout - against a schema that already had it. */
/* An applied migration's SQL is compared with what was applied: an edit
 * used to be skipped without a word, so the schema the code expects and
 * the one the database has drifted apart silently. Not re-run (that is
 * what a new migration is for) - reported. A row from before checksums is
 * backfilled. */
static int is_applied(HlDbHandle *h, const char *name, const char *sql, size_t len)
{
    HlValue p = { .type = HL_TYPE_TEXT, .s = name, .len = strlen(name) };
    AppliedRow r = { 0, 0, { 0 } };
    if (hl_db_query(h, "SELECT checksum FROM _hull_migrations WHERE name = ?",
                    &p, 1, migrate_found_cb, &r, NULL) != 0) {
        log_error("[migrate] could not check whether %s is applied: %s",
                  name, hl_db_errmsg(h));
        return -1;
    }
    if (!r.found) return 0;
    char now[65];
    sql_checksum(sql, len, now);
    if (!r.has_sum) {
        HlValue up[2] = {
            { .type = HL_TYPE_TEXT, .s = now,  .len = strlen(now) },
            { .type = HL_TYPE_TEXT, .s = name, .len = strlen(name) },
        };
        (void)hl_db_exec(h, "UPDATE _hull_migrations SET checksum = ? "
                            "WHERE name = ? AND checksum IS NULL", up, 2);
    } else if (strcmp(now, r.sum) != 0) {
        log_warn("[hull:migrate] %s was CHANGED after it was applied - the "
                 "change is NOT applied (applied migrations never re-run). "
                 "Put schema changes in a new migration.", name);
    }
    return 1;
}

/* ── Record a migration as applied ────────────────────────────────── */

/* ISO-8601 UTC, generated host-side so the stored value is identical on
 * every backend (no datetime('now') / now() dialect split). */
static void iso_now(char *buf, size_t len)
{
    time_t t = time(NULL);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    if (strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tmv) == 0 && len > 0)
        buf[0] = '\0';
}

static int record_migration(HlDbHandle *h, const char *name,
                            const char *sql, size_t len)
{
    char ts[32], sum[65];
    iso_now(ts, sizeof ts);
    sql_checksum(sql, len, sum);
    HlValue params[3] = {
        { .type = HL_TYPE_TEXT, .s = name, .len = strlen(name) },
        { .type = HL_TYPE_TEXT, .s = ts,   .len = strlen(ts) },
        { .type = HL_TYPE_TEXT, .s = sum,  .len = strlen(sum) },
    };
    if (hl_db_exec(h, "INSERT INTO _hull_migrations (name, applied_at, checksum) "
                      "VALUES (?, ?, ?)", params, 3) < 0)
        return -1;
    return 0;
}

/* ── Execute a single migration ───────────────────────────────────── */

/* The run's held notes (hl_migrate_run_ex), or NULL: logged at once. One
 * migration run at a time per thread. */
static _Thread_local HlMigrateLog *g_mig_log;

/* by_other: "NAME: applied by another process", else "applied: NAME". */
static void mig_note(const char *name, int by_other)
{
    char line[512];
    int n = by_other ? snprintf(line, sizeof line, "%s: applied by another process", name)
                     : snprintf(line, sizeof line, "applied: %s", name);
    if (n < 0) return;
    if (!g_mig_log) { log_info("[hull:migrate] %s", line); return; }
    log_debug("[hull:migrate] %s (held until the database is kept)", line);
    size_t len = strlen(line) + 1;
    if (len > sizeof g_mig_log->buf - g_mig_log->len) { g_mig_log->dropped++; return; }
    memcpy(g_mig_log->buf + g_mig_log->len, line, len);
    g_mig_log->len += len;
    g_mig_log->held++;
}

void hl_migrate_log_flush(HlMigrateLog *l)
{
    if (!l) return;
    for (size_t off = 0; off < l->len; off += strlen(l->buf + off) + 1)
        log_info("[hull:migrate] %s", l->buf + off);
    if (l->dropped) log_info("[hull:migrate] ... and %u more", l->dropped);
    hl_migrate_log_drop(l);
}

void hl_migrate_log_drop(HlMigrateLog *l)
{
    if (l) memset(l, 0, sizeof *l);
}

static int execute_migration(HlDbHandle *h, const char *name,
                             const char *sql, size_t sql_len)
{
    /* Skip empty migrations */
    if (sql_len == 0 || sql[0] == '\0') {
        log_warn("[hull:migrate] skipping empty migration: %s", name);
        return 0;
    }

    /* Always copy to ensure NUL-termination (avoids OOB read if VFS
     * entry isn't NUL-terminated).  Migration SQL is small and runs
     * once at startup, so the copy cost is negligible. */
    if (sql_len > SIZE_MAX / 2) return -1;
    char *sql_copy = malloc(sql_len + 1);
    if (!sql_copy) return -1;
    memcpy(sql_copy, sql, sql_len);
    sql_copy[sql_len] = '\0';

    /* Migration files are app SQL: held to the same _hull_* namespace check
     * as conn.exec (audit 9 M1). A migration could otherwise create a view
     * or trigger over _hull_sessions that app queries read freely. Hull's own
     * tracking statements (_hull_migrations) do not come through here. */
    if (hl_cap_db_check_namespace(sql_copy) != 0) {
        log_error("[hull:migrate] %s: refused - migrations may not reference "
                  "Hull's internal _hull_* tables", name);
        free(sql_copy);
        return -1;
    }

    if (hl_db_begin(h) != 0) {
        log_error("[hull:migrate] %s: cannot begin transaction: %s",
                  name, hl_db_errmsg(h));
        free(sql_copy);
        return -1;
    }

    /* Applied by another process since the caller looked? Two instances
     * starting together both saw the migration as pending; the second then
     * re-ran it once the first committed and failed ("table already
     * exists"), so it did not start. Checked again under the transaction:
     * SQLite's BEGIN IMMEDIATE holds the write lock; on Postgres the table
     * lock serialises the two. */
    if (h->backend && h->backend->name && strcmp(h->backend->name, "postgres") == 0 &&
        hl_db_exec(h, "LOCK TABLE _hull_migrations IN SHARE ROW EXCLUSIVE MODE",
                   NULL, 0) != 0) {
        log_error("[hull:migrate] %s: cannot lock _hull_migrations: %s",
                  name, hl_db_errmsg(h));
        hl_db_rollback(h);
        free(sql_copy);
        return -1;
    }
    {
        HlValue p = { .type = HL_TYPE_TEXT, .s = name, .len = strlen(name) };
        AppliedRow r = { 0, 0, { 0 } };
        if (hl_db_query(h, "SELECT checksum FROM _hull_migrations WHERE name = ?",
                        &p, 1, migrate_found_cb, &r, NULL) != 0) {
            log_error("[hull:migrate] %s: cannot re-check: %s",
                      name, hl_db_errmsg(h));
            hl_db_rollback(h);
            free(sql_copy);
            return -1;
        }
        if (r.found) {
            hl_db_rollback(h);
            free(sql_copy);
            mig_note(name, 1);
            return 0;
        }
    }

    /* Migration files can bundle several ;-separated statements, so use the
     * script path (sqlite3_exec / PG simple Query), not the single-statement
     * exec. */
    /* App SQL: a view or trigger it reaches may not touch a `_hull_*`
     * table either (the SQLite authorizer, audit 39). */
    int ns_prev = hl_cap_db_ns_trust(0);
    int rc = hl_db_exec_script(h, sql_copy);
    hl_cap_db_ns_restore(ns_prev);
    free(sql_copy);
    if (rc < 0) {
        log_error("[hull:migrate] %s: SQL error: %s", name, hl_db_errmsg(h));
        hl_db_rollback(h);
        return -1;
    }

    if (record_migration(h, name, sql, sql_len) != 0) {
        log_error("[hull:migrate] %s: failed to record migration", name);
        hl_db_rollback(h);
        return -1;
    }

    if (hl_db_commit(h) != 0) {
        log_error("[hull:migrate] %s: commit failed: %s",
                  name, hl_db_errmsg(h));
        hl_db_rollback(h);
        return -1;
    }

    mig_note(name, 0);
    return 1; /* 1 = applied */
}

/* ── String comparison for qsort ──────────────────────────────────── */

static int cmp_strings(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* ── Discover filesystem migrations ───────────────────────────────── */

typedef struct {
    char **names;   /* sorted filenames (allocated) */
    char **sqls;    /* SQL content for each (allocated) */
    int    count;
} MigrationList;

static void migration_list_free(MigrationList *ml)
{
    for (int i = 0; i < ml->count; i++) {
        free(ml->names[i]);
        if (ml->sqls)
            free(ml->sqls[i]);
    }
    free(ml->names);
    free(ml->sqls);
    ml->names = NULL;
    ml->sqls = NULL;
    ml->count = 0;
}

/* Open <root_dir>/migrations as a directory descriptor, relative to the app
 * root and without following a symlink: dev, `hull migrate`, `hull test` and
 * the agent run these files before the sandbox applies, so a cloned app's
 * `migrations -> /elsewhere` ran another tree's SQL (audit 26; `hull build`
 * already refused the layout, audit 20). The app root itself is followed
 * once, as the fs resolver does.
 * Returns the fd, -1 when there is no migrations directory, -2 on a refusal
 * or error (logged). */
static int open_migrations_dir(const char *root_dir)
{
    int rfd = open(root_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (rfd < 0)
        return -1;
    int dfd = openat(rfd, "migrations",
                     O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int oerr = errno;
    struct stat st;
    int is_link = dfd < 0 &&
                  fstatat(rfd, "migrations", &st, AT_SYMLINK_NOFOLLOW) == 0 &&
                  S_ISLNK(st.st_mode);
    close(rfd);
    if (dfd >= 0)
        return dfd;
    if (is_link) {
        log_error("[hull:migrate] %s/migrations is a symbolic link; "
                  "refusing to run migrations from outside the app "
                  "directory (make it a real directory)", root_dir);
        return -2;
    }
    if (oerr == ENOENT)
        return -1;
    log_error("[hull:migrate] cannot open %s/migrations: %s",
              root_dir, strerror(oerr));
    return -2;
}

/* Returns 0 (ml filled; count may be 0), -1 when there is no migrations
 * directory, -2 on a refusal / read error (logged). */
static int discover_fs_migrations(const char *root_dir, MigrationList *ml)
{
    int dfd = open_migrations_dir(root_dir);
    if (dfd < 0)
        return dfd;
    /* A second descriptor for the leaf opens: closedir() closes dfd. */
    int lfd = dup(dfd);
    if (lfd < 0) {
        close(dfd);
        return -2;
    }
    DIR *dir = fdopendir(dfd);
    if (!dir) {
        close(dfd);
        close(lfd);
        return -2;
    }

    /* Collect .sql filenames */
    int capacity = 16;
    ml->names = malloc((size_t)capacity * sizeof(char *));
    ml->sqls  = NULL;
    ml->count = 0;
    if (!ml->names) {
        closedir(dir);
        close(lfd);
        return -2;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        size_t len = strlen(name);
        if (len < 5 || strcmp(name + len - 4, ".sql") != 0)
            continue;

        if (ml->count >= capacity) {
            if ((size_t)capacity > SIZE_MAX / (2 * sizeof(char *))) {
                migration_list_free(ml);
                closedir(dir);
                close(lfd);
                return -2;
            }
            capacity *= 2;
            char **tmp = realloc(ml->names, (size_t)capacity * sizeof(char *));
            if (!tmp) {
                migration_list_free(ml);
                closedir(dir);
                close(lfd);
                return -2;
            }
            ml->names = tmp;
        }
        ml->names[ml->count] = strdup(name);
        if (!ml->names[ml->count]) {
            migration_list_free(ml);
            closedir(dir);
            close(lfd);
            return -2;
        }
        ml->count++;
    }
    closedir(dir);

    if (ml->count == 0) {
        free(ml->names);
        ml->names = NULL;
        close(lfd);
        return 0;
    }

    /* Sort by filename */
    qsort(ml->names, (size_t)ml->count, sizeof(char *), cmp_strings);

    /* Read SQL content for each */
    ml->sqls = calloc((size_t)ml->count, sizeof(char *));
    if (!ml->sqls) {
        migration_list_free(ml);
        close(lfd);
        return -2;
    }

    for (int i = 0; i < ml->count; i++) {
        char filepath[4096];
        snprintf(filepath, sizeof(filepath), "%s/migrations/%s",
                 root_dir, ml->names[i]);

        /* A pipeline generation entry shadows the file (shared/
         * generation.h): its checked bytes are the migration, the file
         * unread. */
        char orel[4096];
        int on = snprintf(orel, sizeof(orel), "migrations/%s", ml->names[i]);
        const HlEntry *ov = (on > 0 && (size_t)on < sizeof(orel))
                          ? hl_vfs_overlay_find(orel) : NULL;
        if (ov) {
            char *osql = malloc((size_t)ov->len + 1);
            if (!osql) {
                migration_list_free(ml);
                close(lfd);
                return -2;
            }
            memcpy(osql, ov->data, ov->len);
            osql[ov->len] = '\0';
            ml->sqls[i] = osql;
            continue;
        }

        /* A regular file only, opened without blocking (a FIFO named
         * NNN_x.sql hung startup in fopen), relative to the directory
         * descriptor and never through a symlink. */
        int mfd = openat(lfd, ml->names[i],
                         O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
        struct stat mst;
        FILE *f = NULL;
        if (mfd >= 0 && fstat(mfd, &mst) == 0 && S_ISREG(mst.st_mode))
            f = fdopen(mfd, "r");
        if (!f) {
            if (mfd >= 0) close(mfd);
            log_error("[hull:migrate] cannot read %s", filepath);
            migration_list_free(ml);
            close(lfd);
            return -2;
        }

        if (fseek(f, 0, SEEK_END) != 0) {
            fclose(f);
            migration_list_free(ml);
            close(lfd);
            return -2;
        }
        long flen = ftell(f);
        if (fseek(f, 0, SEEK_SET) != 0) {
            fclose(f);
            migration_list_free(ml);
            close(lfd);
            return -2;
        }

        if (flen < 0) {
            fclose(f);
            migration_list_free(ml);
            close(lfd);
            return -2;
        }

        char *sql = malloc((size_t)flen + 1);
        if (!sql) {
            fclose(f);
            migration_list_free(ml);
            close(lfd);
            return -2;
        }

        if (flen > 0) {
            size_t nread = fread(sql, 1, (size_t)flen, f);
            /* L3: distinguish short read from underlying read error. */
            int read_err = ferror(f);
            if (read_err || nread != (size_t)flen) {
                /* Logged before the list goes: migration_list_free clears
                 * ml->names, so the name was read through NULL (audit 20). */
                log_error("[migrate] %s on %s (%zu/%ld bytes)",
                          read_err ? "read error" : "short read",
                          ml->names[i], nread, flen);
                free(sql);
                fclose(f);
                migration_list_free(ml);
                close(lfd);
                return -2;
            }
            sql[flen] = '\0';
        } else {
            sql[0] = '\0';
        }
        fclose(f);

        /* --verify-sig: only a signed migration, as signed (the startup
         * check hashed it; this is the copy that will run). */
        char rel[4096];
        int rn = snprintf(rel, sizeof(rel), "migrations/%s", ml->names[i]);
        if (rn < 0 || (size_t)rn >= sizeof(rel) ||
            hl_vfs_disk_gate_check(rel, sql, (size_t)flen) != 0) {
            log_error("[hull:migrate] %s is not a signed file (--verify-sig)",
                      ml->names[i]);
            free(sql);
            migration_list_free(ml);
            close(lfd);
            return -2;
        }

        ml->sqls[i] = sql;
    }

    close(lfd);
    return 0;
}

/* ── Cross-process migration lock ─────────────────────────────────── */

/* Two instances starting together against one network database both saw a
 * migration pending. SQLite's BEGIN IMMEDIATE and Postgres' LOCK TABLE (in
 * execute_migration) serialise the per-migration re-check, but not on MySQL,
 * where the re-check is a non-locking consistent read and DDL commits
 * implicitly: the second instance re-ran the migration and failed to start
 * ("table exists", a duplicate key in _hull_migrations). Nor did anything
 * cover the first CREATE TABLE IF NOT EXISTS _hull_migrations, which two
 * Postgres sessions racing fail with a pg_type unique violation. So the whole
 * run holds a session-level named lock on the network backends (audit 5 L3):
 * Postgres pg_advisory_lock, MySQL GET_LOCK. Both are released with the
 * session if the process dies. */
#define HL_MIGRATE_PG_LOCK_KEY  "5216458419349063506"   /* "HULLMIGR" */
#define HL_MIGRATE_MY_LOCK_NAME "hull_migrate"
#define HL_MIGRATE_MY_LOCK_WAIT "300"                    /* seconds */

typedef enum { MIG_LOCK_NONE = 0, MIG_LOCK_PG, MIG_LOCK_MY } MigLockKind;

/* An embedded "migrations/<name>" entry that is a migration: a top-level
 * .sql file, as discover_fs_migrations reads them in development. `hull
 * build` embeds only those since audit 25, but a nested entry
 * ("migrations/down/001.sql") must never run in a built binary when the
 * same tree never ran it in dev / `hull test` / `hull migrate` (audit 25).
 * Returns the name past the prefix, or NULL to skip the entry. */
const char *hl_migrate_embedded_name(const HlEntry *e)
{
    const char *name = e->name + 11; /* strip "migrations/" */
    size_t len = strlen(name);
    if (len < 5 || strcmp(name + len - 4, ".sql") != 0)
        return NULL;
    if (strchr(name, '/') || strchr(name, '\\'))
        return NULL;
    return name;
}

static MigLockKind mig_lock_kind(const HlDbHandle *h)
{
    const char *n = h->backend ? h->backend->name : NULL;
    if (!n) return MIG_LOCK_NONE;
    if (strcmp(n, "postgres") == 0) return MIG_LOCK_PG;
    if (strcmp(n, "mysql") == 0)    return MIG_LOCK_MY;
    return MIG_LOCK_NONE;
}

/* GET_LOCK answers 1 (acquired), 0 (timed out) or NULL (error). */
static int mig_first_int_cb(void *ctx, HlColumn *cols, int ncols)
{
    int *out = (int *)ctx;
    if (ncols > 0) {
        if (cols[0].value.type == HL_TYPE_INT)
            *out = (int)cols[0].value.i;
        else if (cols[0].value.type == HL_TYPE_TEXT && cols[0].value.len == 1)
            *out = cols[0].value.s[0] == '1' ? 1 : 0;
    }
    return 1;
}

static int mig_lock_impl(HlDbHandle *h, MigLockKind kind);

/* Hull's own session lock: the backends refuse GET_LOCK / pg_advisory_lock
 * in app SQL (cap/db_session_sql.h) unless this thread's flag says the
 * statement is Hull's. The migration files run without it. */
static int mig_lock(HlDbHandle *h, MigLockKind kind)
{
    int prev = hl_db_session_sql_trust(1);
    int rc = mig_lock_impl(h, kind);
    hl_db_session_sql_trust(prev);
    return rc;
}

static int mig_lock_impl(HlDbHandle *h, MigLockKind kind)
{
    if (kind == MIG_LOCK_PG) {
        if (hl_db_query(h, "SELECT pg_advisory_lock(" HL_MIGRATE_PG_LOCK_KEY ")",
                        NULL, 0, noop_row_cb, NULL, NULL) != 0) {
            log_error("[hull:migrate] cannot take the migration lock: %s",
                      hl_db_errmsg(h));
            return -1;
        }
    } else if (kind == MIG_LOCK_MY) {
        int got = -1;
        if (hl_db_query(h, "SELECT GET_LOCK('" HL_MIGRATE_MY_LOCK_NAME "', "
                           HL_MIGRATE_MY_LOCK_WAIT ")",
                        NULL, 0, mig_first_int_cb, &got, NULL) != 0 || got != 1) {
            log_error("[hull:migrate] cannot take the migration lock%s%s",
                      got == 0 ? ": another instance held it for "
                                 HL_MIGRATE_MY_LOCK_WAIT "s" : ": ",
                      got == 0 ? "" : hl_db_errmsg(h));
            return -1;
        }
    }
    return 0;
}

static void mig_unlock(HlDbHandle *h, MigLockKind kind)
{
    int prev = hl_db_session_sql_trust(1);
    if (kind == MIG_LOCK_PG)
        (void)hl_db_query(h, "SELECT pg_advisory_unlock(" HL_MIGRATE_PG_LOCK_KEY ")",
                          NULL, 0, noop_row_cb, NULL, NULL);
    else if (kind == MIG_LOCK_MY)
        (void)hl_db_query(h, "SELECT RELEASE_LOCK('" HL_MIGRATE_MY_LOCK_NAME "')",
                          NULL, 0, noop_row_cb, NULL, NULL);
    hl_db_session_sql_trust(prev);
}

/* ── Public API: run migrations ───────────────────────────────────── */

static int migrate_run_locked(HlDbHandle *handle, const HlVfs *vfs);

int hl_migrate_run(HlDbHandle *handle, const HlVfs *vfs)
{
    return hl_migrate_run_ex(handle, vfs, NULL);
}

int hl_migrate_run_ex(HlDbHandle *handle, const HlVfs *vfs, HlMigrateLog *log)
{
    /* The tracking table + SQL all flow through the HlDbBackend vtable, so
     * the runner works on any wired backend (SQLite file or Postgres). No
     * backend at all (compute-only build / --no-db) means nothing to do. */
    if (!handle || !handle->backend)
        return 0;
    MigLockKind kind = mig_lock_kind(handle);
    if (mig_lock(handle, kind) != 0)
        return HL_MIGRATE_ERR;
    /* The lock belongs to the session: a transparent reconnect would run the
     * rest of the migrations without it (audit 6 L5). */
    int pinned = handle->session_pinned;
    if (kind != MIG_LOCK_NONE) handle->session_pinned = 1;
    /* Startup work, not an app run: a large data migration is not charged
     * to (nor stopped by) the budget the app's load left bound (H4). */
    HlDbBudgetBinding budget = hl_db_budget_swap(NULL, NULL);
    /* Hull's own statements on _hull_migrations are trusted by the SQLite
     * authorizer's `_hull_*` check; the migration files themselves run
     * untrusted (migration_apply, audit 39). */
    int ns_prev = hl_cap_db_ns_trust(1);
    HlMigrateLog *log_prev = g_mig_log;
    g_mig_log = log;
    int rc = migrate_run_locked(handle, vfs);
    g_mig_log = log_prev;
    hl_cap_db_ns_restore(ns_prev);
    hl_db_budget_restore(budget);
    mig_unlock(handle, kind);
    handle->session_pinned = pinned;
    return rc;
}

static int migrate_run_locked(HlDbHandle *handle, const HlVfs *vfs)
{
    if (ensure_tracking_table(handle) != 0)
        return HL_MIGRATE_ERR;

    /* Check for embedded migration entries via VFS prefix query */
    const HlEntry *first = NULL;
    size_t mig_count = hl_vfs_prefix(vfs, "migrations/", &first);

    if (mig_count > 0) {
        int applied = 0;
        for (size_t i = 0; i < mig_count; i++) {
            const char *mig_name = hl_migrate_embedded_name(&first[i]);
            if (!mig_name)
                continue;
            int ia = is_applied(handle, mig_name, (const char *)first[i].data,
                                first[i].len);
            if (ia < 0)
                return HL_MIGRATE_ERR;
            if (ia)
                continue;

            int rc = execute_migration(handle, mig_name,
                                       (const char *)first[i].data, first[i].len);
            if (rc < 0)
                return HL_MIGRATE_ERR;
            applied += rc;
        }
        return applied;
    }

    /* Fall back to filesystem discovery - in development only. A built binary
     * (its app files embedded) has exactly the migrations it was built with,
     * none included: reading <cwd>/migrations ran whatever unsigned SQL lay
     * beside the binary when it started, past --verify-sig. */
    if (!vfs->root_dir || hl_vfs_embedded(vfs))
        return HL_MIGRATE_NO_DIR;

    MigrationList ml = {0};
    int rc = discover_fs_migrations(vfs->root_dir, &ml);
    if (rc == -2)
        return HL_MIGRATE_ERR;   /* refused (a symlinked dir) or unreadable */
    if (rc < 0)
        return HL_MIGRATE_NO_DIR;

    if (ml.count == 0)
        return HL_MIGRATE_NO_DIR;

    int applied = 0;
    for (int i = 0; i < ml.count; i++) {
        int ia = is_applied(handle, ml.names[i], ml.sqls[i], strlen(ml.sqls[i]));
        if (ia < 0) {
            migration_list_free(&ml);
            return HL_MIGRATE_ERR;
        }
        if (ia)
            continue;

        rc = execute_migration(handle, ml.names[i],
                               ml.sqls[i], strlen(ml.sqls[i]));
        if (rc < 0) {
            migration_list_free(&ml);
            return HL_MIGRATE_ERR;
        }
        applied += rc;
    }

    migration_list_free(&ml);
    return applied;
}

/* ── Public API: query status ─────────────────────────────────────── */

/* Probe one migration's applied state: sets applied=1 and copies the
 * (length-tracked, possibly non-NUL-terminated) applied_at wire value. */
typedef struct { int applied; char *applied_at; } StatusProbe;

static int status_probe_cb(void *ctx, HlColumn *cols, int ncols)
{
    StatusProbe *p = (StatusProbe *)ctx;
    p->applied = 1;
    if (ncols > 0 && cols[0].value.type == HL_TYPE_TEXT && cols[0].value.s) {
        size_t l = cols[0].value.len;
        char *s = malloc(l + 1);
        if (s) { memcpy(s, cols[0].value.s, l); s[l] = '\0'; p->applied_at = s; }
    }
    return 1;   /* one row is enough */
}

static int migrate_status_impl(HlDbHandle *handle, const HlVfs *vfs,
                               HlMigrationStatus **out, int *out_count);

int hl_migrate_status(HlDbHandle *handle, const HlVfs *vfs,
                      HlMigrationStatus **out, int *out_count)
{
    /* Reads Hull's own _hull_migrations (audit 39: trusted by the SQLite
     * authorizer's `_hull_*` check). */
    int ns_prev = hl_cap_db_ns_trust(1);
    int rc = migrate_status_impl(handle, vfs, out, out_count);
    hl_cap_db_ns_restore(ns_prev);
    return rc;
}

static int migrate_status_impl(HlDbHandle *handle, const HlVfs *vfs,
                               HlMigrationStatus **out, int *out_count)
{
    if (!handle || !handle->backend) {
        /* Absent backend (compute-only / --no-db): report zero migrations. */
        if (out) *out = NULL;
        if (out_count) *out_count = 0;
        return 0;
    }
    if (ensure_tracking_table(handle) != 0)
        return -1;

    /* Check for embedded migration entries via VFS prefix query */
    const HlEntry *first = NULL;
    size_t mig_count = hl_vfs_prefix(vfs, "migrations/", &first);

    /* Build list of migration names */
    int count = 0;
    char **names = NULL;

    if (mig_count > 0) {
        count = (int)mig_count;

        names = calloc((size_t)count, sizeof(char *));
        if (!names)
            return -1;

        int kept = 0;
        for (int i = 0; i < count; i++) {
            const char *mig_name = hl_migrate_embedded_name(&first[i]);
            if (!mig_name)
                continue;
            names[kept] = strdup(mig_name);
            if (!names[kept]) {
                for (int j = 0; j < kept; j++) free(names[j]);
                free(names);
                return -1;
            }
            kept++;
        }
        count = kept;
        if (count == 0) {
            free(names);
            *out = NULL;
            *out_count = 0;
            return 0;
        }
    } else {
        /* Discover from filesystem */
        if (!vfs->root_dir) {
            *out = NULL;
            *out_count = 0;
            return 0;
        }

        MigrationList ml = {0};
        int drc = discover_fs_migrations(vfs->root_dir, &ml);
        if (drc == -2)
            return -1;   /* refused (a symlinked dir) or unreadable */
        if (drc < 0 || ml.count == 0) {
            *out = NULL;
            *out_count = 0;
            migration_list_free(&ml);
            return 0;
        }

        count = ml.count;
        names = calloc((size_t)count, sizeof(char *));
        if (!names) {
            migration_list_free(&ml);
            return -1;
        }

        for (int i = 0; i < count; i++) {
            names[i] = strdup(ml.names[i]);
            if (!names[i]) {
                for (int j = 0; j < i; j++) free(names[j]);
                free(names);
                migration_list_free(&ml);
                return -1;
            }
        }

        migration_list_free(&ml);
    }

    /* Build status entries */
    HlMigrationStatus *entries = calloc((size_t)count, sizeof(HlMigrationStatus));
    if (!entries) {
        for (int i = 0; i < count; i++)
            free(names[i]);
        free(names);
        return -1;
    }

    for (int i = 0; i < count; i++) {
        entries[i].name = names[i]; /* ownership transferred */

        /* Check if applied and capture the timestamp, via the vtable. */
        HlValue namep = { .type = HL_TYPE_TEXT,
                          .s = names[i], .len = strlen(names[i]) };
        StatusProbe probe = { 0, NULL };
        hl_db_query(handle,
            "SELECT applied_at FROM _hull_migrations WHERE name = ?",
            &namep, 1, status_probe_cb, &probe, NULL);
        entries[i].applied = probe.applied;
        entries[i].applied_at = probe.applied_at;
    }

    free(names); /* individual strings now owned by entries */

    *out = entries;
    *out_count = count;
    return 0;
}

void hl_migrate_status_free(HlMigrationStatus *entries, int count)
{
    if (!entries)
        return;
    for (int i = 0; i < count; i++) {
        hl_free_const(entries[i].name);
        hl_free_const(entries[i].applied_at);
    }
    free(entries);
}

#endif /* HL_ENABLE_DB */
