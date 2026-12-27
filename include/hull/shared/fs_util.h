/**
 * @file fs_util.h
 * @brief Tiny, zero-dependency filesystem helpers shared across Hull.
 *
 * Just directory creation for now. These were copy-pasted (three times) into
 * blob_store.c, cache_dir.c, and tools_install.c; this is the single home. No
 * Hull dependencies (pure libc), so it links into any target for free.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_SHARED_FS_UTIL_H
#define HL_SHARED_FS_UTIL_H

#include <stddef.h>     /* size_t */
#include <sys/stat.h>   /* mode_t */

/**
 * @brief mkdir @p path if absent; success if it already exists as a directory.
 * @returns 0 on success, -1 (errno set) if it exists as a non-directory or
 *          mkdir failed.
 */
int hl_ensure_dir(const char *path, mode_t mode);

/**
 * @brief mkdir every component of @p path (parents included), @p mode each.
 *        An existing directory component is not an error.
 * @returns 0 on success, -1 on failure (errno set; ENAMETOOLONG if @p path
 *          is empty or exceeds PATH_MAX).
 */
int hl_mkdir_p(const char *path, mode_t mode);

/**
 * @brief Check the IMPLICIT default database file (`<app_dir>/data.db`, no
 *        `-d`) and its SQLite sidecars (`-wal`, `-shm`, `-journal`) before
 *        anything opens it.
 *
 * Each must be absent or a regular file, judged by lstat: SQLite follows a
 * symbolic link, so a cloned repository that commits `data.db ->
 * ../../other.sqlite` had `hull migrate` run the repo's migrations against
 * that database (audit 25). An explicit `-d` path is the operator's choice
 * and is not checked here.
 *
 * @param path   the default database path.
 * @param err    receives a one-line reason on refusal (may be NULL).
 * @returns 0 when the path may be opened, -1 when it must be refused.
 */
int hl_default_db_path_check(const char *path, char *err, size_t err_sz);

/* The local file a database DSN names, or NULL (network, :memory:, empty).
 * hl_sandbox_db_path is this. */
const char *hl_dsn_file_path(const char *dsn);

/* The real path @p path names, or would name once created: made absolute
 * against the working directory, then its longest existing prefix resolved
 * (symbolic links followed) and the rest appended as written ("." dropped).
 * -1 when it cannot be worked out (a ".." in the part that does not exist,
 * too long). @p out holds PATH_MAX bytes. */
int hl_path_resolve_partial(const char *path, char *out);

/**
 * @brief The open(2) flag that asks the RUNNING kernel not to update a file's
 *        access time on read, or 0 where no kernel facility with that meaning
 *        is requested.
 *
 * Linux `O_NOATIME` only, and only on a Linux kernel: a native Linux build, or
 * a Cosmopolitan APE whose host is Linux (`IsLinux()`). Everywhere else 0, so
 * the open is a plain one. Under cosmocc 5.x the flag is defined on every host
 * and Windows refuses it with EINVAL (#1375); under 4.0.2 it was 0. On a host
 * where this is 0, whether a read moves the access time is the filesystem's
 * own policy (on Windows, the volume's last-access setting), not something
 * Hull asked for - see docs/blob.md "Access time and track_access".
 *
 * A non-zero flag still needs the EPERM fallback: Linux refuses O_NOATIME on a
 * file the caller does not own unless it has CAP_FOWNER.
 */
int hl_fs_open_noatime_flag(void);

#endif /* HL_SHARED_FS_UTIL_H */
