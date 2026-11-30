/*
 * migrate.h - SQL migration runner
 *
 * Convention-based migrations: discovers *.sql files from embedded
 * entries or filesystem, tracks applied migrations in _hull_migrations,
 * executes pending ones in filename order.
 *
 * Takes HlDbHandle * (not raw sqlite3 *). The tracking table and all SQL flow
 * through the HlDbBackend vtable, so the runner is backend-portable: the
 * dialect-neutral _hull_migrations table (VARCHAR name PK, host-generated
 * applied_at) and the pending/apply path work on SQLite, Postgres, and MySQL
 * alike. Multi-statement migration files run through exec_script.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_MIGRATE_H
#define HL_MIGRATE_H

#include "hull/entry.h"
#include <stddef.h>

/* Forward declarations */
typedef struct HlVfs       HlVfs;
typedef struct HlDbHandle  HlDbHandle;

/* Return codes for hl_migrate_run() */
#define HL_MIGRATE_ERR    (-1)   /* SQL error during migration */
#define HL_MIGRATE_NO_DIR (-2)   /* no migrations dir and no embedded entries */

/*
 * Discover and apply pending SQL migrations.
 *
 * Uses vfs for O(log n) lookup of "migrations/" entries (embedded in built
 * binaries). If no embedded entries found and vfs->root_dir is set, falls
 * back to scanning root_dir/migrations/ for .sql files.
 * Migrations are sorted by filename and executed in order.
 * Each migration runs in its own BEGIN IMMEDIATE / COMMIT.
 *
 * Returns: count of applied migrations (>=0), HL_MIGRATE_ERR, or HL_MIGRATE_NO_DIR.
 */
int hl_migrate_run(HlDbHandle *handle, const HlVfs *vfs);

/*
 * The "applied" notes of a run whose database may yet be thrown away: the
 * implicit default database, migrated at startup before the manifest can
 * name the app's own default (databases.named.default). They are held
 * here, not logged; hl_migrate_log_flush logs them at INFO once that
 * database is kept, hl_migrate_log_drop forgets them once it is replaced.
 * A built app.main tool with its default under "@state/" then printed six
 * "[hull:migrate] applied" lines on every run, all of them about a
 * database it removed a moment later. Errors and warnings are logged at
 * once, as by hl_migrate_run.
 */
#define HL_MIGRATE_LOG_BYTES 2048
typedef struct HlMigrateLog {
    char     buf[HL_MIGRATE_LOG_BYTES];   /* NUL-separated notes */
    size_t   len;
    unsigned held;                        /* notes in buf */
    unsigned dropped;                     /* notes that did not fit */
} HlMigrateLog;

/* hl_migrate_run, its "applied" notes held in `log` (NULL: logged at once). */
int hl_migrate_run_ex(HlDbHandle *handle, const HlVfs *vfs, HlMigrateLog *log);
void hl_migrate_log_flush(HlMigrateLog *log);
void hl_migrate_log_drop(HlMigrateLog *log);

/*
 * Whether an embedded "migrations/..." entry is a migration: a top-level
 * .sql file, as development reads them. Returns its name past the prefix, or
 * NULL to skip it (a nested "migrations/down/001.sql", a non-.sql file).
 * Every reader of embedded migrations takes the same set (audit 27: the
 * agent's schema-diff still read the nested ones).
 */
const char *hl_migrate_embedded_name(const HlEntry *e);

/* ── Status query ──────────────────────────────────────────────────── */

typedef struct {
    const char *name;       /* migration filename (e.g. "001_init.sql") */
    int         applied;    /* 1 = applied, 0 = pending */
    const char *applied_at; /* datetime string or NULL if pending */
} HlMigrationStatus;

/*
 * Query migration status: lists all discovered migrations with
 * their applied/pending state.
 *
 * Caller must free with hl_migrate_status_free().
 * Returns 0 on success, -1 on error.
 */
int hl_migrate_status(HlDbHandle *handle, const HlVfs *vfs,
                      HlMigrationStatus **out, int *out_count);

void hl_migrate_status_free(HlMigrationStatus *entries, int count);

#endif /* HL_MIGRATE_H */
