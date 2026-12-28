/*
 * hull_cap_fs.c - Shared filesystem capability
 *
 * All file I/O goes through these functions with path validation.
 * Rejects "..", absolute paths, and paths outside the declared base_dir.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/shared/dispatch_meter.h"   /* hl_meter_fsync */
#include "hull/cap/fs.h"
#include "hull/cap/fs_policy.h"   /* hl_fs_grant_is_state */
#include "hull/cap/db_live_files.h"
#include "hull/shared/host.h"
#include "hull/cap/fs_resolve.h"
#include "hull/utils/alloc.h"
#include "hull/cap/audit.h"
#include "hull/shared/work_charge.h"   /* fs.list charges (audit 37) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>   /* pthread_once: the umask read */
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>

/* ── Path validation ────────────────────────────────────────────────── */

/* A realpath of @p path: a lookup per component (audit 39). */
static uint64_t validate_realpath_units(const char *path)
{
    uint64_t comps = 1;
    for (const char *p = path; *p; p++)
        if (*p == '/') comps++;
    return comps * HL_WORK_FS_LOOKUP_UNITS;
}

/* Is the canonical path @p real @p base itself or below it? */
static int validate_inside(const char *real, const char *base, size_t base_len)
{
    return strncmp(real, base, base_len) == 0 &&
           (real[base_len] == '/' || real[base_len] == '\0');
}

/* The component walk of hl_cap_fs_validate. @p base is the canonical root
 * (length @p base_len), @p path the relative path already checked lexically.
 * Each existing component is lstat'ed: a symlink must resolve (realpath, so
 * relative targets are read against the link's directory, and a chain or a
 * loop past the kernel's SYMLOOP_MAX fails) to an existing path inside the
 * root, else "symlink_escape". A link whose target does not exist is refused
 * even when the target would lie inside the root: there is nothing to
 * resolve, and the target made later is not checked here. A component that
 * does not exist (a file about to be created), or sits under a non-directory
 * (ENOTDIR), ends the walk, accepted: nothing below it exists either. Every lstat / realpath is charged before
 * it runs. */
static int validate_components(const char *base, size_t base_len,
                               const char *path, const char **err_msg)
{
    char cur[PATH_MAX];
    if (base_len >= sizeof(cur)) {
        if (err_msg) *err_msg = "validate_failed";
        return -1;
    }
    memcpy(cur, base, base_len + 1);

    const char *q = path;
    while (*q) {
        size_t n = strcspn(q, "/");
        if (n == 0 || (n == 1 && q[0] == '.')) {   /* "" or "." */
            q += n;
            if (*q == '/') q++;
            continue;
        }
        char cand[PATH_MAX];
        int w = snprintf(cand, sizeof(cand), "%s/%.*s", cur, (int)n, q);
        if (w < 0 || (size_t)w >= sizeof(cand)) {
            if (err_msg) *err_msg = "validate_failed";
            return -1;
        }
        if (hl_fs_charge(HL_WORK_FS_LOOKUP_UNITS)) {
            if (err_msg) *err_msg = "budget_exhausted";
            return -1;
        }
        struct stat st;
        if (lstat(cand, &st) != 0) {
            /* Not there, or under a non-directory: nothing below exists
             * either. Any other failure (EACCES, ELOOP, EIO) leaves the
             * component uninspected - it may be a link - so it is refused. */
            if (errno == ENOENT || errno == ENOTDIR) return 0;
            if (err_msg) *err_msg = "validate_failed";
            return -1;
        }
        if (S_ISLNK(st.st_mode)) {
            if (hl_fs_charge(HL_WORK_FS_SYMLINK_UNITS +
                             validate_realpath_units(cand))) {
                if (err_msg) *err_msg = "budget_exhausted";
                return -1;
            }
            char real[PATH_MAX];
            if (realpath(cand, real) == NULL ||
                !validate_inside(real, base, base_len)) {
                if (err_msg) *err_msg = "symlink_escape";
                return -1;
            }
            memcpy(cur, real, strlen(real) + 1);
        } else {
            memcpy(cur, cand, (size_t)w + 1);
        }
        q += n;
        if (*q == '/') q++;
    }
    return 0;
}

int hl_cap_fs_root_for(const HlFsConfig *cfg, const char *path,
                       const char **root, size_t *root_len,
                       const char **rest, const char **err)
{
    if (err) *err = NULL;
    if (!cfg || !path || !cfg->base_dir || !root || !root_len || !rest) {
        if (err) *err = "invalid_args";
        return -1;
    }
    if (hl_fs_grant_is_state(path)) {
        if (!cfg->state_dir) { if (err) *err = "no_state_dir"; return -1; }
        while (*path == '/') path++;
        path += strcspn(path, "/");            /* past "@state" */
        while (*path == '/') path++;
        *root = cfg->state_dir;
        *root_len = cfg->state_len;
        *rest = path;
        return 0;
    }
    *root = cfg->base_dir;
    *root_len = cfg->base_len;
    *rest = path;
    return 0;
}

int hl_cap_fs_validate(const HlFsConfig *cfg, const char *path,
                       const char **err_msg)
{
    if (!cfg || !path || !cfg->base_dir) {
        if (err_msg) *err_msg = "invalid_args";
        return -1;
    }

    /* Reject empty path */
    if (path[0] == '\0') {
        if (err_msg) *err_msg = "empty_path";
        return -1;
    }

    /* The root the path is under (the state directory for "@state/...").
     * The state root itself ("@state") is a valid, existing directory. */
    const char *root = NULL, *rest = NULL, *rerr = NULL;
    size_t root_len = 0;
    if (hl_cap_fs_root_for(cfg, path, &root, &root_len, &rest, &rerr) != 0) {
        if (err_msg) *err_msg = rerr ? rerr : "invalid_args";
        return -1;
    }
    if (rest != path) {
        if (rest[0] == '\0') return 0;
        path = rest;
    }

    /* What Windows reads differently - a backslash, a drive, a trailing dot
     * or space, an 8.3 short name (shared/host.h, the one rule; audit 44). */
    if (hl_host_path_unsafe_on_windows(path)) {
        if (err_msg) *err_msg = "invalid_path";
        return -1;
    }

    /* Reject absolute paths */
    if (path[0] == '/') {
        if (err_msg) *err_msg = "absolute_path";
        return -1;
    }

    /* Reject ".." components - walk the path */
    const char *p = path;
    while (*p) {
        /* Check for ".." at start or after "/" */
        if (p[0] == '.' && p[1] == '.') {
            /* Must be followed by '/' or '\0' to be a component */
            if (p[2] == '/' || p[2] == '\0') {
                if (err_msg) *err_msg = "path_traversal";
                return -1;
            }
        }
        /* Advance to next component */
        const char *slash = strchr(p, '/');
        if (!slash)
            break;
        p = slash + 1;
    }

    /* The root's reserved `.hull` (Hull's dev sidecars, its internal
     * database): refused as the first real component in any letter case, as
     * the fs policy refuses it (`reserved_path`). The callers select through
     * the policy too; this is defence in depth for one that does not
     * (audit 50). "." and empty components are skipped to reach it. */
    {
        const char *q = path;
        for (;;) {
            size_t n = strcspn(q, "/");
            if (n == 0 || (n == 1 && q[0] == '.')) {
                if (q[n] == '\0') break;
                q += n + 1;
                continue;
            }
            if (hl_fs_reserved_name(q, n)) {
                if (err_msg) *err_msg = "reserved_path";
                return -1;
            }
            break;
        }
    }

    /* Each realpath below walks its whole path, a lookup per component:
     * charged to the thread's charge scope before it runs (audit 39 - a
     * deep blob.init / db.open path was O(depth^2) lookups a call, and a
     * fresh one strips a missing component per realpath). No scope (Hull's
     * own callers) charges nothing; a trip fails the validation. */
    if (hl_fs_charge(validate_realpath_units(root))) {
        if (err_msg) *err_msg = "budget_exhausted";
        return -1;
    }
    /* Resolve the base directory (must exist) */
    char resolved_base[PATH_MAX];
    if (realpath(root, resolved_base) == NULL) {
        if (err_msg) *err_msg = "validate_failed";
        return -1; /* base dir must exist */
    }

    /* Build full path */
    char full[PATH_MAX];
    int n = snprintf(full, sizeof(full), "%s/%s", resolved_base, path);
    if (n < 0 || (size_t)n >= sizeof(full)) {
        if (err_msg) *err_msg = "validate_failed";
        return -1;
    }

    /* Walk up the path to find the deepest existing ancestor,
     * resolve it, and verify it's under base_dir. */
    char probe[PATH_MAX];
    strncpy(probe, full, sizeof(probe) - 1);
    probe[sizeof(probe) - 1] = '\0';

    char resolved[PATH_MAX];
    for (;;) {
        if (hl_fs_charge(validate_realpath_units(probe))) {
            if (err_msg) *err_msg = "budget_exhausted";
            return -1;
        }
        if (realpath(probe, resolved) != NULL) break;
        char *slash = strrchr(probe, '/');
        if (!slash || slash == probe) {
            if (err_msg) *err_msg = "validate_failed";
            return -1; /* exhausted all ancestors */
        }
        *slash = '\0';
    }

    /* Verify the resolved ancestor starts with resolved base */
    size_t base_len = strlen(resolved_base);
    if (strncmp(resolved, resolved_base, base_len) != 0) {
        if (err_msg) *err_msg = "symlink_escape";
        return -1;
    }

    /* Must be followed by '/' or be exactly the base dir */
    if (resolved[base_len] != '/' && resolved[base_len] != '\0') {
        if (err_msg) *err_msg = "symlink_escape";
        return -1;
    }

    /* The deepest-ancestor check above sees only what realpath can resolve:
     * a symbolic link below the root whose target does not exist made
     * realpath fail, the walk stepped past it, and the link was accepted
     * whatever it named ("plink -> /nonexistent/x"). So every component is
     * looked at in turn, from the resolved root down. */
    return validate_components(resolved_base, base_len, path, err_msg);
}

#ifndef HL_FS_PATH_MAX
#define HL_FS_PATH_MAX 4096   /* residual scratch for policy selection */
#endif

/* ── Descriptor-relative resolution + path authorization ──
 * read/write/mmap resolve through the virtual-root resolver (fs_resolve.c) AND
 * the compiled path-authorization policy (fs_policy.c, docs/hull_fs_design.md
 * sec. 6). The op SELECTS an authorization entry from the policy for (path, mode)
 * - read/mmap from the READ set, write from the WRITE set - then opens the
 * LITERAL residual under the selected entry's HELD anchor fd (never a
 * reconstructed host path), with a per-kind symlink policy: a SUBTREE follows
 * in-root symlinks (contained within its anchor), while EXACT/CREATE/PATTERN
 * REFUSE any symlink so a symlink cannot alias a non-authorized target. No
 * matching grant -> "permission" (fail closed).
 *
 * SCOPE: read/write/mmap/stat/list route through the policy, and so do
 * exists (via stat) and delete (the WRITE set). The direct
 * hl_cap_fs_validate consumers (blob.init, db.open) get its one-shot
 * component walk against their root, which applies no allowlist; each
 * checks its fs.write grant itself (blob_dir_granted, and
 * hl_fs_policy_select in db_dynamic.c). */
/* The authorization for `path` in `mode`: the selected grant's held anchor fd,
 * the residual under it (written into `scratch`), and the grant's symlink
 * policy. Returns 0, or -1 with *err_msg set. */
typedef struct {
    int          anchor_fd;
    const char  *residual;
    HlFsSymlink  sym;
} FsTarget;

static int fs_select(const HlFsConfig *cfg, const char *path, HlFsOpenMode mode,
                     char *scratch, size_t scratch_sz, FsTarget *out,
                     const char **err_msg)
{
    if (!cfg || !path || !cfg->base_dir) {
        if (err_msg) *err_msg = "invalid_args";
        return -1;
    }
    /* No policy -> deny (fail closed). The config is only wired when the app
     * declares fs grants, so a no-grant app never gets here with a live cfg. */
    if (!cfg->policy) {
        if (err_msg) *err_msg = "permission";
        return -1;
    }

    HlFsSelection sel = hl_fs_policy_select(cfg->policy, path, mode,
                                            scratch, scratch_sz);
    if (!sel.entry) {
        if (err_msg) *err_msg = sel.err ? sel.err : "permission";
        return -1;
    }

    /* SUBTREE follows in-root symlinks (contained within its anchor);
     * EXACT/CREATE/PATTERN refuse every symlink. */
    out->anchor_fd = sel.entry->anchor_fd;
    out->residual  = sel.residual;
    out->sym = (sel.entry->kind == HL_FS_ENTRY_SUBTREE)
                   ? HL_FS_SYMLINK_FOLLOW : HL_FS_SYMLINK_REFUSE;
    return 0;
}

/* The policy's view of an open mode: KEEP / EXCL are WRITE authority, and
 * the HL_FS_OPEN_PRIVATE_DIRS flag (the resolver's, not the policy's) is
 * stripped - the selector fails closed on a mode it does not know. */
static HlFsOpenMode fs_select_mode(HlFsOpenMode mode)
{
    unsigned bare = (unsigned)mode & ~(unsigned)HL_FS_OPEN_PRIVATE_DIRS;
    if (bare == HL_FS_OPEN_WRITE_KEEP || bare == HL_FS_OPEN_WRITE_EXCL)
        return HL_FS_OPEN_WRITE;
    return (HlFsOpenMode)bare;
}

static int fs_resolve_fd(const HlFsConfig *cfg, const char *path,
                         HlFsOpenMode mode, mode_t cmode, const char **err_msg)
{
    char scratch[HL_FS_PATH_MAX];
    FsTarget t;
    if (fs_select(cfg, path, fs_select_mode(mode), scratch, sizeof(scratch), &t,
                  err_msg) != 0)
        return -1;
    const char *e = NULL;
    int fd = hl_fs_open_at_ex(t.anchor_fd, t.residual, mode, t.sym, cmode, &e);
    if (fd < 0 && err_msg) *err_msg = e ? e : "open_failed";
    return fd;
}

/* As fs_resolve_fd, and @p leaf receives the name of the file actually opened
 * (after every symlink; see hl_fs_open_at_leaf). */
static int fs_resolve_fd_leaf(const HlFsConfig *cfg, const char *path,
                              HlFsOpenMode mode, mode_t cmode,
                              char *leaf, size_t leaf_sz, const char **err_msg)
{
    char scratch[HL_FS_PATH_MAX];
    FsTarget t;
    if (fs_select(cfg, path, fs_select_mode(mode), scratch, sizeof(scratch), &t,
                  err_msg) != 0)
        return -1;
    const char *e = NULL;
    int fd = hl_fs_open_at_leaf(t.anchor_fd, t.residual, mode, t.sym, cmode,
                                leaf, leaf_sz, &e);
    if (fd < 0 && err_msg) *err_msg = e ? e : "open_failed";
    return fd;
}

/* ── Public API ─────────────────────────────────────────────────────── */

int hl_cap_fs_open_read_fd(const HlFsConfig *cfg, const char *path,
                           const char **err_msg)
{
    return fs_resolve_fd(cfg, path, HL_FS_OPEN_READ, 0, err_msg);
}

int hl_fs_setid_fchmod_failure_ok(int err, int euid_is_root)
{
    return err == EPERM && !euid_is_root;
}

/* Drop setuid / setgid from a file about to get new content. The kernel
 * clears them on a write only when the writer lacks CAP_FSETID, so a Hull run
 * as root kept them - a setuid executable of the app's choosing (audit 23).
 * -1 when they are set and cannot be cleared: the caller must not write.
 * A non-root writer of a file it does not own cannot fchmod it (EPERM) and
 * may still write it (audit 26: refusing regressed such writes): the kernel
 * clears the bits on its write, and they confer nothing on that writer. */
int hl_fs_strip_setid(int fd)
{
    struct stat st;
    if (fstat(fd, &st) != 0)
        return -1;
    if (!(st.st_mode & (S_ISUID | S_ISGID)))
        return 0;
    if (fchmod(fd, st.st_mode & 01777) == 0)
        return 0;
    return hl_fs_setid_fchmod_failure_ok(errno, geteuid() == 0) ? 0 : -1;
}

/* Every in-place writer opens through here or fs_write_in_place, so neither
 * can leave the bits on (audit 25: compute.stream's output did). The leaf is
 * opened without O_TRUNC and truncated only once the bits are gone: opened
 * O_TRUNC, a write refused for bits it could not clear had already emptied
 * the file (audit 27). */
/* A file SQLite holds open is not truncated or rewritten (audit 33): its
 * WAL index (`-shm`) is mapped MAP_SHARED by every connection, outside the
 * SIGBUS guard, so truncating it killed the process at the next query. The
 * opened file is compared by device and inode with every registered database
 * and its sidecars (db_live_files), checked BEFORE the truncate; a leaf named
 * like a sidecar is refused whatever it is (the name check needs no live
 * connection - another process's database, one opened later), and so is a
 * leaf an in-root symlink reaches whose own name is a sidecar's (audit 34:
 * `fs.write("data/alias", ...)` with `alias -> app.db-shm`).
 *
 * The match and the truncate run under the live-file registry's lock
 * (audit 34): a connection registers (under that lock) before SQLite maps
 * its -shm, so either it registered first and the match refuses, or the
 * truncate finished before it mapped anything. Checked then truncated
 * without the lock, a connection opened in between was truncated under. */
/* Test seam: the next mode fchmod of a write fails with @p err (0 = off). */
static int fs_fchmod_fail_errno;

void hl_cap_fs_fail_mode_fchmod_for_test(int err)
{
    fs_fchmod_fail_errno = err;
}

static int fs_mode_fchmod(int fd, mode_t mode)
{
    if (fs_fchmod_fail_errno) {
        errno = fs_fchmod_fail_errno;
        fs_fchmod_fail_errno = 0;
        return -1;
    }
    return fchmod(fd, mode);
}

/* A write whose mode has no group or other bit makes the parents it creates
 * 0700 (HL_FS_OPEN_PRIVATE_DIRS); 0 = the resolver's 0755. */
static unsigned fs_private_dirs_flag(mode_t mode)
{
    return (mode && !(mode & 0077)) ? HL_FS_OPEN_PRIVATE_DIRS : 0u;
}

/* @p cmode is the mode a file created here gets (under the umask); @p oflags
 * is HL_FS_OPEN_PRIVATE_DIRS or 0 (the parents the open creates). A non-zero
 * @p set_mode is given to the file exactly BEFORE the truncate (it holds no
 * setuid / setgid bit, so it also clears those): a target the process may
 * write but does not own fails that fchmod (EPERM), and the write is then
 * refused with the content intact (audit 44: fchmod'ed after the truncate,
 * the refusal had already emptied the file). */
static int fs_open_write_fd(const HlFsConfig *cfg, const char *path,
                            mode_t cmode, unsigned oflags, mode_t set_mode,
                            const char **err_msg)
{
    if (hl_db_sidecar_name(path)) {
        if (err_msg) *err_msg = HL_DB_LIVE_FILE_ERR;
        return -1;
    }
    char leaf[NAME_MAX + 1];
    int fd = fs_resolve_fd_leaf(cfg, path,
                                (HlFsOpenMode)(HL_FS_OPEN_WRITE_KEEP | oflags),
                                cmode, leaf, sizeof leaf, err_msg);
    if (fd < 0)
        return -1;
    if (hl_db_sidecar_name(leaf)) {
        close(fd);
        if (err_msg) *err_msg = HL_DB_LIVE_FILE_ERR;
        return -1;
    }
    const char *fail = NULL;
    struct stat st;
    hl_db_live_files_lock();
    if (fstat(fd, &st) != 0 || hl_db_live_file_match_locked(&st))
        fail = HL_DB_LIVE_FILE_ERR;
    else if ((set_mode ? fs_mode_fchmod(fd, set_mode)
                       : hl_fs_strip_setid(fd)) != 0
             || ftruncate(fd, 0) != 0)
        fail = "write_failed";
    hl_db_live_files_unlock();
    if (fail) {
        close(fd);
        if (err_msg) *err_msg = fail;
        return -1;
    }
    return fd;
}

int hl_cap_fs_open_write_fd(const HlFsConfig *cfg, const char *path,
                            const char **err_msg)
{
    return fs_open_write_fd(cfg, path, 0644, 0, 0, err_msg);
}

int64_t hl_cap_fs_read(const HlFsConfig *cfg, const char *path,
                         char *buf, size_t buf_size,
                         const char **err_msg)
{
    int64_t result = -1;

    int fd = fs_resolve_fd(cfg, path, HL_FS_OPEN_READ, 0, err_msg);
    if (fd < 0)
        goto audit;

    FILE *f = fdopen(fd, "rb");
    if (!f) {
        close(fd);
        if (err_msg) *err_msg = "open_failed";
        goto audit;
    }

    /* Get file size */
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        if (err_msg) *err_msg = "read_failed";
        goto audit;
    }
    long size = ftell(f);
    if (size < 0) {
        fclose(f);
        if (err_msg) *err_msg = "read_failed";
        goto audit;
    }

    /* If buf is NULL, just return the size */
    if (!buf) {
        fclose(f);
        result = (int64_t)size;
        goto audit;
    }

    if ((size_t)size > buf_size) {
        fclose(f);
        if (err_msg) *err_msg = "read_failed";
        goto audit; /* buffer too small */
    }

    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        if (err_msg) *err_msg = "read_failed";
        goto audit;
    }
    size_t nread = fread(buf, 1, (size_t)size, f);
    int read_err = ferror(f);
    fclose(f);

    if (read_err || nread != (size_t)size) {
        if (err_msg) *err_msg = "read_failed";
        goto audit;
    }

    result = (int64_t)nread;

audit:
    {
        ShJsonWriter w = hl_audit_begin("fs.read");
        sh_json_write_kv_string(&w, "path", path);
        if (result >= 0)
            sh_json_write_kv_int(&w, "bytes", result);
        sh_json_write_kv_int(&w, "result", result >= 0 ? 0 : -1);
        hl_audit_end(&w);
    }
    return result;
}

/* Write all of `len` bytes to `fd`, retrying short writes and EINTR. */
static int fs_write_all(int fd, const char *data, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, data, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        data += n;
        len -= (size_t)n;
    }
    return 0;
}

/* The old write: open the leaf O_TRUNC through the resolver and rewrite it in
 * place. Kept for the one case rename cannot serve - a target that is an
 * in-root symlink under a SUBTREE grant, where the write has always gone
 * THROUGH the link to its target, and a rename would replace the link. */
static int fs_write_in_place(const HlFsConfig *cfg, const char *path,
                             const char *data, size_t len, unsigned flags,
                             mode_t mode, const char **err_msg)
{
    /* Not setuid / setgid on new content, as the atomic replace already
     * drops them (audit 22); fs_open_write_fd strips them (audit 23, fail
     * closed since audit 25). With a mode given a file created here starts
     * 0600 and gets its bits, exactly, before the open truncates it - a
     * mode that cannot be set refuses the write with the file untouched
     * (audit 44). */
    int fd = fs_open_write_fd(cfg, path, mode ? 0600 : 0644,
                              fs_private_dirs_flag(mode), mode, err_msg);
    if (fd < 0)
        return -1;
    int rc = (len > 0 && data) ? fs_write_all(fd, data, len) : 0;
    if (rc == 0 && !(flags & HL_FS_WRITE_NO_SYNC) && hl_meter_fsync(fd) != 0)
        rc = -1;
    if (close(fd) != 0)
        rc = -1;
    if (rc != 0 && err_msg) *err_msg = "write_failed";
    return rc;
}

/* Remove a temp file left by a failed atomic write, best effort. */
static void fs_unlink_temp(int parent_fd, const char *name)
{
    if (parent_fd >= 0) (void)unlinkat(parent_fd, name, 0);
}

/* The bits a NEW file gets when the write names no mode: 0644 under the
 * process umask, as the kernel would give an open(O_CREAT, 0644). The temp
 * is created 0600 (so the bytes are the owner's alone until the rename), so
 * the umask is applied by hand. Reading it is a set-and-restore, done ONCE
 * per process: Hull never changes its umask, and no other Hull thread
 * creates a file in that first microsecond. */
static mode_t fs_umask_cached;
static pthread_once_t fs_umask_once = PTHREAD_ONCE_INIT;
static void fs_umask_read(void)
{
    mode_t u = umask(0);
    (void)umask(u);
    fs_umask_cached = u;
}
static mode_t fs_default_file_mode(void)
{
    /* Not on Windows: cosmo's open there does not apply the umask (it only
     * shapes the st_mode it makes up), so an open(O_CREAT, 0644) is a
     * writable file, and the umask taken off by hand could leave no owner
     * write bit - which fchmod turns into the read-only attribute, and the
     * file's next write was refused. */
    if (hl_host_is_windows()) return 0644;
    pthread_once(&fs_umask_once, fs_umask_read);
    return (mode_t)(0644 & ~fs_umask_cached);
}

static void (*fs_observe_fn)(int fd, void *ud);
static void *fs_observe_ud;

void hl_cap_fs_write_observe_for_test(void (*fn)(int fd, void *ud), void *ud)
{
    fs_observe_fn = fn;
    fs_observe_ud = ud;
}

enum { FS_ATOMIC_OK = 0, FS_ATOMIC_FAILED = -1, FS_ATOMIC_IN_PLACE = 1 };

/* Write to a temp file beside the target, then rename it over the target, so a
 * reader - or the file after a crash - sees the old contents or the new, never
 * a mix. Both the temp and the rename go through the same grant, anchor and
 * symlink policy as the target: the temp is created by the descriptor-relative
 * resolver (which also makes missing parents), and the rename is relative to
 * the target's held parent directory, after checking that the temp IS in that
 * directory. */
static int fs_write_atomic(const HlFsConfig *cfg, const char *path,
                           const char *data, size_t len, unsigned flags,
                           mode_t mode, const char **err_msg)
{
    char scratch[HL_FS_PATH_MAX];
    FsTarget t;
    if (fs_select(cfg, path, HL_FS_OPEN_WRITE, scratch, sizeof(scratch), &t,
                  err_msg) != 0)
        return FS_ATOMIC_FAILED;
    if (strcmp(t.residual, ".") == 0) {        /* the grant root: a directory */
        if (err_msg) *err_msg = "not_a_regular_file";
        return FS_ATOMIC_FAILED;
    }

    /* A name unique on this host: pid, a per-process counter and the clock. It
     * starts with a dot and names nothing a caller asked for, and is gone
     * again - renamed or removed - before this returns. */
    static unsigned long counter;
    unsigned long seq = __atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED);
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    char tmpname[80];
    snprintf(tmpname, sizeof(tmpname), ".hull-tmp-%lx-%lx-%lx-%lx",
             (unsigned long)getpid(), seq, (unsigned long)now.tv_sec,
             (unsigned long)now.tv_nsec);

    char tmprel[HL_FS_PATH_MAX];
    const char *slash = strrchr(t.residual, '/');
    int w = slash
        ? snprintf(tmprel, sizeof(tmprel), "%.*s/%s",
                   (int)(slash - t.residual), t.residual, tmpname)
        : snprintf(tmprel, sizeof(tmprel), "%s", tmpname);
    if (w < 0 || (size_t)w >= sizeof(tmprel)) {
        if (err_msg) *err_msg = "invalid_path";
        return FS_ATOMIC_FAILED;
    }

    const char *e = NULL;
    /* O_CREAT|O_EXCL|O_NOFOLLOW (audit 42): the temp is always a new file -
     * a file or symlink already at the name (planted, or another writer's)
     * is never opened, truncated or written through. Created 0600 whatever
     * the final bits are: a secret is never world-readable for the write's
     * duration (the bits are set right before the rename, below). */
    int tfd = hl_fs_open_at_ex(t.anchor_fd, tmprel,
                               (HlFsOpenMode)(HL_FS_OPEN_WRITE_EXCL
                                              | fs_private_dirs_flag(mode)),
                               t.sym, 0600, &e);
    if (tfd < 0) {
        /* The directory refuses a new file (read-only, or not writable) -
         * but the target itself may be writable, as with an EXACT grant on
         * a file in a read-only directory. Written in place, as before the
         * atomic write: refusing broke writes that used to work. (Policy
         * denials fail before here.) */
        int oserr = errno;
        if ((e && strcmp(e, "permission") == 0) || oserr == EROFS)
            return FS_ATOMIC_IN_PLACE;
        if (err_msg) *err_msg = e ? e : "open_failed";
        return FS_ATOMIC_FAILED;
    }

    /* The target's directory, held. Its parents exist now (the temp's open
     * made them), so this cannot fail for a missing directory. */
    HlFsParent par;
    if (hl_fs_resolve_parent(t.anchor_fd, t.residual, t.sym, &par, &e) != 0) {
        close(tfd);
        /* The temp is removed even when the run's budget stopped the walk
         * above (audit 38): the cleanup's resolution is not charged. */
        HlFsChargeScope off = hl_fs_charge_begin(NULL, NULL);
        HlFsParent tp;
        const char *ce = NULL;
        if (hl_fs_resolve_parent(t.anchor_fd, tmprel, t.sym, &tp, &ce) == 0) {
            fs_unlink_temp(tp.parent_fd, tmpname);
            close(tp.parent_fd);
        }
        (void)hl_fs_charge_end(off);
        if (err_msg) *err_msg = e ? e : "open_failed";
        return FS_ATOMIC_FAILED;
    }

    const char *fail = NULL;
    int status = FS_ATOMIC_FAILED;
    struct stat target, tmp_fd_st, tmp_dir_st;
    int have_target = fstatat(par.parent_fd, par.leaf, &target,
                              AT_SYMLINK_NOFOLLOW) == 0;
    if (have_target && S_ISLNK(target.st_mode)) {
        if (t.sym == HL_FS_SYMLINK_REFUSE) {
            fail = "symlink_denied";
        } else {
            status = FS_ATOMIC_IN_PLACE;       /* write through it, as always */
        }
        goto out;
    }
    if (have_target && !S_ISREG(target.st_mode)) {
        fail = "not_a_regular_file";
        goto out;
    }
    /* Nor replaced (audit 33): a live database or sidecar renamed over
     * leaves the connections on the old inode while a later one builds a
     * second WAL index beside theirs. */
    if (have_target && hl_db_live_file_match(&target)) {
        fail = HL_DB_LIVE_FILE_ERR;
        goto out;
    }
    /* The temp must be the file of that name in the target's directory, or the
     * rename below would move something else. */
    if (fstat(tfd, &tmp_fd_st) != 0
        || fstatat(par.parent_fd, tmpname, &tmp_dir_st, AT_SYMLINK_NOFOLLOW) != 0
        || tmp_fd_st.st_dev != tmp_dir_st.st_dev
        || tmp_fd_st.st_ino != tmp_dir_st.st_ino) {
        fail = "io_error";
        goto out;
    }
    if ((len > 0 && data && fs_write_all(tfd, data, len) != 0)
        || (!(flags & HL_FS_WRITE_NO_SYNC) && hl_meter_fsync(tfd) != 0)) {
        fail = "write_failed";
        goto out;
    }
    if (fs_observe_fn) fs_observe_fn(tfd, fs_observe_ud);
    /* The final bits, now that the data is on the 0600 temp. A mode the
     * caller gave is applied exactly - the umask does not touch it, and a
     * replaced file's bits are replaced, not merged - and a mode that cannot
     * be applied fails the write. Otherwise a replaced file keeps its
     * permission bits (a 0600 secret stays 0600), not setuid / setgid: an
     * in-place write had the kernel clear them, so copied onto new content
     * they made it a setuid executable of the app's choosing (audit 22); a
     * new file gets 0644 under the umask. Those two are best effort: a
     * failed fchmod leaves the file 0600, tighter than meant, never looser. */
    if (mode) {
        if (fchmod(tfd, mode) != 0) {
            fail = "write_failed";
            goto out;
        }
    } else if (have_target) {
        (void)fchmod(tfd, target.st_mode & 01777);
    } else {
        (void)fchmod(tfd, fs_default_file_mode());
    }
    if (close(tfd) != 0) {
        tfd = -1;
        fail = "write_failed";
        goto out;
    }
    tfd = -1;
    /* The live check again, atomic with the rename (audit 34): the one above
     * is the early refusal, before the data is written; this one holds the
     * registry's lock from the target's stat through renameat, so a
     * connection that registered meanwhile is seen. The data write and fsync
     * stay outside the lock. */
    int ren_rc, ren_err = 0;
    {
        struct stat tgt;
        hl_db_live_files_lock();
        if (fstatat(par.parent_fd, par.leaf, &tgt, AT_SYMLINK_NOFOLLOW) == 0
            && S_ISREG(tgt.st_mode) && hl_db_live_file_match_locked(&tgt)) {
            hl_db_live_files_unlock();
            fail = HL_DB_LIVE_FILE_ERR;
            goto out;
        }
        ren_rc = renameat(par.parent_fd, tmpname, par.parent_fd, par.leaf);
        if (ren_rc != 0) ren_err = errno;
        hl_db_live_files_unlock();
    }
    if (ren_rc != 0) {
        /* The target cannot be replaced, only rewritten: a bind-mounted
         * single file (EBUSY), or another filesystem (EXDEV). In place. */
        if (ren_err == EBUSY || ren_err == EXDEV) {
            status = FS_ATOMIC_IN_PLACE;
            goto out;
        }
        fail = "write_failed";
        goto out;
    }
    /* Make the rename itself durable. Not every platform can fsync a
     * directory; the replace has happened either way. */
    if (!(flags & HL_FS_WRITE_NO_SYNC))
        (void)hl_meter_fsync(par.parent_fd);
    status = FS_ATOMIC_OK;

out:
    if (tfd >= 0) close(tfd);
    if (status != FS_ATOMIC_OK) fs_unlink_temp(par.parent_fd, tmpname);
    close(par.parent_fd);
    if (fail && err_msg) *err_msg = fail;
    return status;
}

int hl_cap_fs_write_mode(const HlFsConfig *cfg, const char *path,
                         const char *data, size_t len, unsigned flags,
                         mode_t mode, const char **err_msg)
{
    int result = -1;
    if (mode & ~(mode_t)HL_FS_WRITE_MODE_MASK) {
        /* No execute, setuid, setgid or sticky bit from app code, whatever
         * the binding let through. */
        if (err_msg) *err_msg = "invalid_mode";
        goto audit;
    }
    {
        int status = fs_write_atomic(cfg, path, data, len, flags, mode, err_msg);
        if (status == FS_ATOMIC_OK)
            result = 0;
        else if (status == FS_ATOMIC_IN_PLACE)
            result = fs_write_in_place(cfg, path, data, len, flags, mode, err_msg);
    }

audit:
    {
        ShJsonWriter w = hl_audit_begin("fs.write");
        sh_json_write_kv_string(&w, "path", path);
        sh_json_write_kv_int(&w, "len", (int64_t)len);
        if (mode) sh_json_write_kv_int(&w, "mode", (int64_t)mode);
        sh_json_write_kv_int(&w, "result", result);
        hl_audit_end(&w);
    }
    return result;
}

int hl_cap_fs_write_ex(const HlFsConfig *cfg, const char *path,
                       const char *data, size_t len, unsigned flags,
                       const char **err_msg)
{
    return hl_cap_fs_write_mode(cfg, path, data, len, flags, 0, err_msg);
}

/* A number is not taken at all (the bindings refuse it before this): a
 * decimal 600 is the classic mistake, and an octal string cannot be one. */
int hl_fs_parse_mode_string(const char *s, size_t n, mode_t *out,
                            const char **err)
{
    if (!s || (n != 3 && n != 4)) {
        *err = "mode must be an octal string of 3 or 4 digits, such as \"600\"";
        return 0;
    }
    unsigned v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '7') {
            *err = "mode must be an octal string of 3 or 4 digits, such as \"600\"";
            return 0;
        }
        v = v * 8 + (unsigned)(s[i] - '0');
    }
    if (v & ~HL_FS_WRITE_MODE_MASK) {
        *err = "mode may set only read and write bits (within 0666): "
               "no execute, setuid, setgid or sticky bit";
        return 0;
    }
    if (v == 0) {
        *err = "mode 000 would leave the file unreadable";
        return 0;
    }
    *out = (mode_t)v;
    return 1;
}

int hl_cap_fs_write(const HlFsConfig *cfg, const char *path,
                      const char *data, size_t len,
                      const char **err_msg)
{
    return hl_cap_fs_write_ex(cfg, path, data, len, 0, err_msg);
}

/* Both go through the fs policy now, as read / write / stat do: they used
 * the old base_dir path join (a realpath of a host path), so the manifest's
 * fs grants did not gate them - an embedder's exists() saw, and delete()
 * removed, anything under the base dir. */
int hl_cap_fs_exists(const HlFsConfig *cfg, const char *path,
                     const char **err_msg)
{
    HlFsStatInfo info;
    int rc = hl_cap_fs_stat(cfg, path, &info, err_msg);
    if (rc == 0) return 1;
    if (rc == 1) return 0;      /* absent - a missing parent too - is not an error */
    return -1;
}

int hl_cap_fs_delete(const HlFsConfig *cfg, const char *path,
                     const char **err_msg)
{
    int result = -1;

    char scratch[HL_FS_PATH_MAX];
    FsTarget t;
    if (fs_select(cfg, path, HL_FS_OPEN_WRITE, scratch, sizeof(scratch), &t,
                  err_msg) != 0)
        goto audit;
    if (strcmp(t.residual, ".") == 0) {        /* the grant root: a directory */
        if (err_msg) *err_msg = "not_a_regular_file";
        goto audit;
    }
    {
        HlFsParent par;
        const char *e = NULL;
        if (hl_fs_resolve_parent(t.anchor_fd, t.residual, t.sym, &par, &e) != 0) {
            if (err_msg) *err_msg = e ? e : "delete_failed";
            goto audit;
        }
        /* The leaf itself, never followed: a symlink is removed, not its
         * target; a directory is not a file to delete.
         * Nor is a live database file removed (audit 33): a deleted -wal
         * takes committed transactions with it, a deleted -shm splits the WAL
         * index. A symlink to one is only a name and may go. The stat, the
         * match and the unlink hold the registry's lock (audit 34), so a
         * connection registering meanwhile is seen. */
        struct stat st;
        int saved = 0, refuse = 0;
        hl_db_live_files_lock();
        int rc = fstatat(par.parent_fd, par.leaf, &st, AT_SYMLINK_NOFOLLOW);
        if (rc != 0)
            saved = errno;
        else if (S_ISDIR(st.st_mode))
            refuse = 1;
        else if (S_ISREG(st.st_mode) && hl_db_live_file_match_locked(&st))
            refuse = 2;
        else if (unlinkat(par.parent_fd, par.leaf, 0) != 0)
            rc = -1, saved = errno;
        hl_db_live_files_unlock();
        if (refuse) {
            close(par.parent_fd);
            if (err_msg)
                *err_msg = refuse == 1 ? "not_a_regular_file" : HL_DB_LIVE_FILE_ERR;
            goto audit;
        }
        if (rc != 0) {
            close(par.parent_fd);
            if (err_msg)
                *err_msg = saved == ENOENT ? "not_found"
                         : (saved == EACCES || saved == EPERM) ? "permission"
                         : "delete_failed";
            goto audit;
        }
        close(par.parent_fd);
    }

    result = 0;

audit:
    {
        ShJsonWriter w = hl_audit_begin("fs.delete");
        sh_json_write_kv_string(&w, "path", path);
        sh_json_write_kv_int(&w, "result", result);
        hl_audit_end(&w);
    }
    return result;
}

/* ── Metadata (stat) + enumeration (list) ─────── */

/* Map an lstat'd mode to the public node type (symlink reported as a link). */
static HlFsNodeType fs_node_type(mode_t m)
{
    if (S_ISREG(m))  return HL_FS_NODE_FILE;
    if (S_ISDIR(m))  return HL_FS_NODE_DIR;
    if (S_ISLNK(m))  return HL_FS_NODE_SYMLINK;
    return HL_FS_NODE_OTHER;   /* FIFO, socket, device, ... */
}

int hl_cap_fs_stat(const HlFsConfig *cfg, const char *path,
                   HlFsStatInfo *out, const char **err_msg)
{
    int result = -1;   /* -1 error, 0 present, 1 absent */
    /* Clear the caller's error slot up front so an ABSENT result (return 1) leaves
     * *err_msg == NULL even when the caller reuses a pointer that held a prior
     * token (contract: absent -> no error). */
    if (err_msg) *err_msg = NULL;
    if (!cfg || !path || !cfg->base_dir || !out) {
        if (err_msg) *err_msg = "invalid_args";
        return -1;
    }
    if (!cfg->policy) { if (err_msg) *err_msg = "permission"; return -1; }

    char scratch[HL_FS_PATH_MAX];
    /* stat selection also authorizes the app root itself ("."). */
    HlFsSelection sel = hl_fs_policy_select_stat(cfg->policy, path,
                                                 scratch, sizeof(scratch));
    if (!sel.entry) { if (err_msg) *err_msg = sel.err ? sel.err : "permission"; goto audit; }

    {
        /* SUBTREE follows in-root symlinks (intermediates only); EXACT/CREATE/PATTERN
         * refuse them. The terminal is NEVER followed - lstat reports a link. */
        HlFsSymlink sym = (sel.entry->kind == HL_FS_ENTRY_SUBTREE)
                              ? HL_FS_SYMLINK_FOLLOW : HL_FS_SYMLINK_REFUSE;
        HlFsParent pr;
        const char *e = NULL;
        if (hl_fs_resolve_parent(sel.entry->anchor_fd, sel.residual, sym, &pr, &e) != 0) {
            /* A "not_found" from resolution means an intermediate (e.g. a read-set
             * CREATE's missing ancestor) does not exist -> the authorized path is
             * ABSENT, not an error. Any other token is a genuine failure. */
            if (e && strcmp(e, "not_found") == 0) { result = 1; goto audit; }
            if (err_msg) *err_msg = e ? e : "io_error";
            goto audit;
        }

        struct stat st;
        int rc = (pr.leaf[0] == '\0')
                     ? fstat(pr.parent_fd, &st)
                     : fstatat(pr.parent_fd, pr.leaf, &st, AT_SYMLINK_NOFOLLOW);
        int saved = errno;
        close(pr.parent_fd);
        if (rc != 0) {
            if (saved == ENOENT) { result = 1; goto audit; }   /* ABSENT (not an error) */
            if (err_msg)
                *err_msg = (saved == EACCES || saved == EPERM) ? "permission" : "io_error";
            goto audit;
        }
        if (st.st_size < 0 || (uint64_t)st.st_size > HL_FS_SIZE_MAX) {
            if (err_msg) *err_msg = "size_unrepresentable";
            goto audit;
        }
        out->type  = fs_node_type(st.st_mode);
        out->size  = (uint64_t)st.st_size;
        out->mode  = (uint32_t)(st.st_mode & 0777);
        out->mtime = (int64_t)st.st_mtime;
        out->uid   = (uint32_t)st.st_uid;
        out->gid   = (uint32_t)st.st_gid;
        result = 0;
    }

audit:
    {
        ShJsonWriter w = hl_audit_begin("fs.stat");
        sh_json_write_kv_string(&w, "path", path);
        sh_json_write_kv_int(&w, "result", result);
        hl_audit_end(&w);
    }
    return result;
}

/* Sort comparator: unsigned-byte lexicographic, shorter-prefix-first. */
static int fs_direntry_cmp(const void *pa, const void *pb)
{
    const HlFsDirEntry *a = (const HlFsDirEntry *)pa;
    const HlFsDirEntry *b = (const HlFsDirEntry *)pb;
    size_t la = strlen(a->name), lb = strlen(b->name);
    size_t m = la < lb ? la : lb;
    int c = memcmp(a->name, b->name, m);   /* memcmp = unsigned-byte comparison */
    if (c) return c;
    if (la != lb) return la < lb ? -1 : 1; /* shorter prefix precedes */
    return 0;
}

int hl_cap_fs_list(const HlFsConfig *cfg, const char *path,
                   HlFsDirEntry **out_entries, size_t *out_count,
                   HlAllocator *alloc, const char **err_msg)
{
    return hl_cap_fs_list_ex(cfg, path, out_entries, out_count, alloc,
                             NULL, NULL, err_msg);
}

int hl_cap_fs_list_ex(const HlFsConfig *cfg, const char *path,
                      HlFsDirEntry **out_entries, size_t *out_count,
                      HlAllocator *alloc, HlFsChargeFn charge, void *charge_ud,
                      const char **err_msg)
{
    if (out_entries) *out_entries = NULL;
    if (out_count)   *out_count = 0;
    if (!cfg || !path || !cfg->base_dir || !out_entries || !out_count) {
        if (err_msg) *err_msg = "invalid_args";
        return -1;
    }
    if (!cfg->policy) { if (err_msg) *err_msg = "permission"; return -1; }

    int result = -1;
    HlFsDirEntry *arr = NULL;
    size_t count = 0, cap = 0, total_bytes = 0;
    DIR *dirp = NULL;
    int list_root = 0;

    char scratch[HL_FS_PATH_MAX];
    HlFsListSelection sel = hl_fs_policy_select_list(cfg->policy, path,
                                                     scratch, sizeof(scratch));
    if (!sel.entry) { if (err_msg) *err_msg = sel.err ? sel.err : "permission"; goto audit; }

    {
        const char *e = NULL;
        /* The directory's resolution is charged to @p charge too, step by
         * step (audit 38): a deep path was 26 directory opens, uncharged. */
        HlFsChargeScope cs = { NULL, NULL, 0 };
        if (charge) cs = hl_fs_charge_begin(charge, charge_ud);
        int dfd = hl_fs_open_at_ex(sel.entry->anchor_fd, sel.residual, HL_FS_OPEN_DIR,
                                   sel.sympol, 0, &e);
        if (charge) (void)hl_fs_charge_end(cs);
        if (dfd < 0) { if (err_msg) *err_msg = e ? e : "io_error"; goto audit; }

        list_root = hl_fs_is_reserved_root(dfd);
        dirp = fdopendir(dfd);   /* takes ownership of dfd; closedir closes it */
        if (!dirp) { close(dfd); if (err_msg) *err_msg = "io_error"; goto audit; }
    }

    {
        struct dirent *de;
        errno = 0;
        while ((de = readdir(dirp)) != NULL) {
            const char *name = de->d_name;
            if (name[0] == '.' &&
                (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
                continue;   /* skip "." and ".." */

            /* BOUNDED name-length check: scan at most HL_FS_LIST_MAX_NAME_BYTES + 1
             * bytes (<= the struct-dirent d_name field on every platform) for the
             * terminator. A name with no NUL in that window is malformed / over-long
             * and FAILS the op - never a silent skip, and never an unbounded strlen
             * that could read past the entry's name storage. */
            const void *nul = memchr(name, '\0', HL_FS_LIST_MAX_NAME_BYTES + 1);
            if (!nul) { if (err_msg) *err_msg = "name_too_long"; goto fail_mid; }
            size_t nlen = (size_t)((const char *)nul - name);
            if (nlen == 0) { if (err_msg) *err_msg = "io_error"; goto fail_mid; }

            /* Every entry read is charged, kept or not (audit 37): a pattern
             * that matches nothing still reads the whole directory. */
            if (charge && charge(charge_ud, hl_work_dirent_units(nlen))) {
                if (err_msg) *err_msg = "budget_exhausted";
                goto fail_mid;
            }

            /* An app root's .hull is not the app's: not listed either (audit 37). */
            if (list_root && hl_fs_reserved_name(name, nlen)) continue;

            /* PATTERN filter: only the terminal-pattern matches are exposed. A
             * non-match is filtered out (NOT a failure). */
            if (sel.filter &&
                !hl_fs_pattern_match(sel.filter, strlen(sel.filter), name, nlen))
                continue;

            if (count >= HL_FS_LIST_MAX_ENTRIES) {
                if (err_msg) *err_msg = "too_many_entries";
                goto fail_mid;
            }
            if (nlen > HL_FS_LIST_MAX_TOTAL_BYTES - total_bytes) {
                if (err_msg) *err_msg = "listing_too_large";
                goto fail_mid;
            }

            if (charge && charge(charge_ud, HL_WORK_FS_LIST_STAT_UNITS)) {
                if (err_msg) *err_msg = "budget_exhausted";
                goto fail_mid;
            }
            struct stat st;
            if (fstatat(dirfd(dirp), name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                /* An entry that vanished mid-enumeration is a hard failure, not a
                 * silent skip - the whole list rolls back. */
                if (err_msg) *err_msg = "io_error";
                goto fail_mid;
            }
            if (st.st_size < 0 || (uint64_t)st.st_size > HL_FS_SIZE_MAX) {
                if (err_msg) *err_msg = "size_unrepresentable";
                goto fail_mid;
            }

            if (count == cap) {
                size_t ncap = cap ? cap * 2 : 16;
                HlFsDirEntry *na =
                    (HlFsDirEntry *)hl_alloc_calloc(alloc, ncap, sizeof(HlFsDirEntry));
                if (!na) { if (err_msg) *err_msg = "io_error"; goto fail_mid; }
                if (arr) {
                    memcpy(na, arr, cap * sizeof(HlFsDirEntry));
                    hl_alloc_free(alloc, arr, cap * sizeof(HlFsDirEntry));
                }
                arr = na;
                cap = ncap;
            }

            char *ncopy = (char *)hl_alloc_malloc(alloc, nlen + 1);
            if (!ncopy) { if (err_msg) *err_msg = "io_error"; goto fail_mid; }
            memcpy(ncopy, name, nlen);
            ncopy[nlen] = '\0';
            arr[count].name = ncopy;
            arr[count].type = fs_node_type(st.st_mode);
            arr[count].size = (uint64_t)st.st_size;
            count++;
            total_bytes += nlen;
            errno = 0;
        }
        if (errno != 0) {   /* readdir() failure (not end-of-stream) */
            if (err_msg) *err_msg = "io_error";
            goto fail_mid;
        }
    }

    closedir(dirp);   /* closes the held dir fd */
    dirp = NULL;

    if (count > 1)
        qsort(arr, count, sizeof(HlFsDirEntry), fs_direntry_cmp);

    /* Shrink the (doubling-grown) buffer to EXACTLY `count` so the caller's
     * hl_cap_fs_list_free(entries, count, alloc) frees the exact allocated size -
     * the tracked allocator requires matching sizes. Past this point `cap` is no
     * longer read (success falls straight to `audit`), so it is not re-tracked. */
    if (count > 0 && cap != count) {
        HlFsDirEntry *shrunk =
            (HlFsDirEntry *)hl_alloc_calloc(alloc, count, sizeof(HlFsDirEntry));
        if (!shrunk) { if (err_msg) *err_msg = "io_error"; goto fail_mid; }
        memcpy(shrunk, arr, count * sizeof(HlFsDirEntry));
        hl_alloc_free(alloc, arr, cap * sizeof(HlFsDirEntry));
        arr = shrunk;
    } else if (count == 0 && arr) {
        hl_alloc_free(alloc, arr, cap * sizeof(HlFsDirEntry));
        arr = NULL;
    }

    *out_entries = arr;
    *out_count = count;
    result = 0;
    goto audit;

fail_mid:
    /* Complete-result rollback: NO partial result is ever observable. */
    for (size_t k = 0; k < count; k++)
        hl_alloc_free(alloc, arr[k].name, strlen(arr[k].name) + 1);
    if (arr) hl_alloc_free(alloc, arr, cap * sizeof(HlFsDirEntry));
    if (dirp) closedir(dirp);
    *out_entries = NULL;
    *out_count = 0;
    result = -1;

audit:
    {
        ShJsonWriter w = hl_audit_begin("fs.list");
        sh_json_write_kv_string(&w, "path", path);
        sh_json_write_kv_int(&w, "entries", result == 0 ? (int64_t)count : -1);
        sh_json_write_kv_int(&w, "result", result);
        hl_audit_end(&w);
    }
    return result;
}

void hl_cap_fs_list_free(HlFsDirEntry *entries, size_t count, HlAllocator *alloc)
{
    if (!entries) return;
    for (size_t i = 0; i < count; i++)
        if (entries[i].name)
            hl_alloc_free(alloc, entries[i].name, strlen(entries[i].name) + 1);
    hl_alloc_free(alloc, entries, count * sizeof(HlFsDirEntry));
}

/* ── Truncation guard ───────────────────────────────────────────────
 *
 * A mapping outlives the file's size: when the file shrinks (an fs.write
 * through a symlink under a SUBTREE grant truncates the same inode, and so
 * can any other process), a read of a page past the new end raises SIGBUS and
 * the whole server died - a WASM span guest reading the mapping included.
 * Every mapping this file makes is registered here, and a SIGBUS whose address
 * falls inside one has the missing page replaced by an anonymous zero page,
 * so the read completes (with zeros) and the process lives. A SIGBUS anywhere
 * else goes to the previous disposition, so a real fault still crashes.
 *
 * The registry is a fixed table of atomics: the handler only loads, and maps
 * one page. A mapping that finds the table full is refused
 * (`too_many_mappings`): it used to be made unguarded, so past 256 live
 * mappings a shrinking file crashed the server again (audit 20). */

#define MMAP_GUARD_SLOTS 256
static _Atomic uintptr_t g_guard_base[MMAP_GUARD_SLOTS];
static _Atomic size_t    g_guard_len[MMAP_GUARD_SLOTS];
static _Atomic int       g_guard_hit[MMAP_GUARD_SLOTS];
static _Atomic int       g_guard_state;   /* 0 none, 1 installing, 2 on, -1 failed */
static struct sigaction  g_prev_sigbus;
static uintptr_t         g_guard_page;
/* A slot's base while its registrar fills it in: never a mapping address. */
#define GUARD_CLAIMED ((uintptr_t)1)

static void mmap_guard_sigbus(int sig, siginfo_t *si, void *uc)
{
    uintptr_t a = (uintptr_t)si->si_addr;
    for (int i = 0; i < MMAP_GUARD_SLOTS; i++) {
        uintptr_t b = atomic_load(&g_guard_base[i]);
        if (b <= GUARD_CLAIMED) continue;        /* free, or being filled */
        size_t l = atomic_load(&g_guard_len[i]);
        if (a >= b && a - b < l) {
            void *pg = (void *)(a & ~(g_guard_page - 1));
            if (mmap(pg, (size_t)g_guard_page, PROT_READ,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED) {
                atomic_store(&g_guard_hit[i], 1);
                return;                 /* the read retries and sees zeros */
            }
            break;
        }
    }
    if ((g_prev_sigbus.sa_flags & SA_SIGINFO) && g_prev_sigbus.sa_sigaction) {
        g_prev_sigbus.sa_sigaction(sig, si, uc);
        return;
    }
    if (!(g_prev_sigbus.sa_flags & SA_SIGINFO) &&
        g_prev_sigbus.sa_handler != SIG_DFL && g_prev_sigbus.sa_handler != SIG_IGN) {
        g_prev_sigbus.sa_handler(sig);
        return;
    }
    /* Default action: re-raised on return, when the faulting read retries. */
    signal(SIGBUS, SIG_DFL);
    raise(SIGBUS);
}

static void mmap_guard_install(void)
{
    int expect = 0;
    if (!atomic_compare_exchange_strong(&g_guard_state, &expect, 1))
        return;
    long ps = sysconf(_SC_PAGESIZE);
    g_guard_page = ps > 0 ? (uintptr_t)ps : 4096;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = mmap_guard_sigbus;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    atomic_store(&g_guard_state,
                 sigaction(SIGBUS, &sa, &g_prev_sigbus) == 0 ? 2 : -1);
}

static int mmap_guard_register(void *base, size_t len)
{
    mmap_guard_install();
    for (int i = 0; i < MMAP_GUARD_SLOTS; i++) {
        uintptr_t zero = 0;
        /* Claim the slot FIRST, then fill it, then publish the base. Two
         * threads used to store their lengths into the same free slot
         * before racing for its base, so a winner could be published with
         * the loser's length - and the handler then mapped zero pages over
         * whatever memory followed the real mapping. */
        if (!atomic_compare_exchange_strong(&g_guard_base[i], &zero, GUARD_CLAIMED))
            continue;
        atomic_store(&g_guard_len[i], len);
        atomic_store(&g_guard_hit[i], 0);
        atomic_store(&g_guard_base[i], (uintptr_t)base);   /* now live */
        return i;
    }
    return -1;
}

/* Before the munmap. Returns 1 when a fault was absorbed in this mapping. */
static int mmap_guard_unregister(int slot)
{
    if (slot < 0 || slot >= MMAP_GUARD_SLOTS) return 0;
    atomic_store(&g_guard_base[slot], 0);
    return atomic_exchange(&g_guard_hit[slot], 0);
}

/* ── Memory-mapped file ────────────────────────────────────────────── */

HlMappedBuffer *hl_cap_fs_mmap(const HlFsConfig *cfg, const char *path,
                                HlAllocator *alloc, const char **err_msg)
{
    HlMappedBuffer *buf = NULL;

    int fd = fs_resolve_fd(cfg, path, HL_FS_OPEN_READ, 0, err_msg);
    if (fd < 0)
        goto audit;

    struct stat st;
    if (fstat(fd, &st) != 0) {
        /* Do NOT read st here - it is uninitialized when fstat fails. */
        close(fd);
        if (err_msg) *err_msg = "mmap_failed";
        goto audit;
    }
    if (st.st_size <= 0) {
        close(fd);
        if (err_msg) *err_msg = st.st_size == 0 ? "empty_file" : "mmap_failed";
        goto audit;
    }

    void *addr = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd); /* mapping survives close */

    if (addr == MAP_FAILED) {
        if (err_msg) *err_msg = "mmap_failed";
        goto audit;
    }

    buf = hl_alloc_malloc(alloc, sizeof(HlMappedBuffer));
    if (!buf) {
        munmap(addr, (size_t)st.st_size);
        if (err_msg) *err_msg = "mmap_failed";
        goto audit;
    }

    buf->addr = addr;
    buf->len = (size_t)st.st_size;
    buf->closed = 0;
    buf->alloc = alloc;
    atomic_init(&buf->refs, 1);          /* the owner's reference */
    atomic_init(&buf->borrow_count, 0);
    atomic_init(&buf->pending_free, 0);
    /* Whole-file mmap: the window IS the whole mapping. */
    buf->map_base = addr;
    buf->map_len = (size_t)st.st_size;
    buf->foffset = 0;
    buf->guard_slot = mmap_guard_register(addr, (size_t)st.st_size);
    if (buf->guard_slot < 0) {
        munmap(addr, (size_t)st.st_size);
        hl_alloc_free(alloc, buf, sizeof(HlMappedBuffer));
        buf = NULL;
        if (err_msg) *err_msg = "too_many_mappings";
    }

audit:
    {
        ShJsonWriter w = hl_audit_begin("fs.mmap");
        sh_json_write_kv_string(&w, "path", path);
        sh_json_write_kv_int(&w, "size", buf ? (int64_t)buf->len : -1);
        hl_audit_end(&w);
    }
    return buf;
}

int hl_cap_fs_mmap_window_geometry(uint64_t offset, uint64_t length,
                                   uint64_t file_size, uint64_t page_size,
                                   uint64_t *out_map_off, uint64_t *out_map_len,
                                   uint64_t *out_slop, uint64_t *out_eff_len,
                                   const char **err)
{
    /* page_size need only be > 0. The modulo/division arithmetic below makes NO
     * power-of-two assumption (POSIX page sizes are powers of two, but we do not
     * rely on it -- so an exotic page size neither misbehaves nor is rejected). */
    if (page_size == 0) {
        if (err) *err = "bad_page_size";
        return -1;
    }
    if (length == 0) {
        if (err) *err = "empty_window";
        return -1;
    }
    /* The cap is on the LOGICAL requested window length; see the header note. */
    if (length > HL_FS_MMAP_MAX_WINDOW_BYTES) {
        if (err) *err = "window_too_large";
        return -1;
    }
    /* offset must be strictly inside the file; offset == file_size maps nothing. */
    if (offset >= file_size) {
        if (err) *err = "offset_past_eof";
        return -1;
    }

    /* Clamp the window to end-of-file (a short final window is normal when
     * scanning a large file in fixed windows). offset < file_size, so avail >= 1
     * and eff_len >= 1: the EOF clamp can NEVER produce a zero-length mapping. */
    uint64_t avail = file_size - offset;
    uint64_t eff_len = length < avail ? length : avail;

    uint64_t slop = offset % page_size;   /* 0 <= slop < page_size */
    uint64_t map_off = offset - slop;     /* page-aligned; no underflow (slop<=offset) */

    /* need = slop + eff_len, then round UP to a whole number of pages, with fully
     * overflow-safe arithmetic (never `a + b <= LIMIT`, never an a*b that wraps). */
    if (slop > UINT64_MAX - eff_len) {
        if (err) *err = "align_overflow";
        return -1;
    }
    uint64_t need = slop + eff_len;
    uint64_t pages = need / page_size;
    if (need % page_size != 0) {
        if (pages == UINT64_MAX) { if (err) *err = "align_overflow"; return -1; }
        pages += 1;
    }
    if (pages > UINT64_MAX / page_size) {
        if (err) *err = "align_overflow";
        return -1;
    }
    uint64_t map_len = pages * page_size;

    /* The mmap region must not wrap the address space and its LENGTH must fit
     * size_t (the mmap/munmap length type) on this host. map_off's off_t
     * representability is enforced by the caller (see hl_cap_fs_mmap_window). */
    if (map_off > UINT64_MAX - map_len || map_len > (uint64_t)SIZE_MAX) {
        if (err) *err = "align_overflow";
        return -1;
    }

    if (out_map_off) *out_map_off = map_off;
    if (out_map_len) *out_map_len = map_len;
    if (out_slop) *out_slop = slop;
    if (out_eff_len) *out_eff_len = eff_len;
    return 0;
}

uint64_t hl_cap_fs_mmap_granularity(void)
{
    long pg = sysconf(_SC_PAGESIZE);
    uint64_t gran = (pg > 0) ? (uint64_t)pg : 4096u;
    /* Windows MapViewOfFile takes the file offset in multiples of the
     * allocation granularity, which is 64 KiB and independent of the 4 KiB
     * page size sysconf reports. Measured on Windows 11 + cosmocc 4.0.2:
     *   mmap(off=4096)  -> EINVAL
     *   mmap(off=16384) -> EINVAL
     * A larger granularity is always a valid page alignment too, so this
     * only ever widens the mapping. */
    if (hl_host_is_windows() && gran < 65536u) gran = 65536u;
    return gran;
}

HlMappedBuffer *hl_cap_fs_mmap_window(const HlFsConfig *cfg, const char *path,
                                      uint64_t offset, uint64_t length,
                                      HlAllocator *alloc, const char **err_msg)
{
    HlMappedBuffer *buf = NULL;
    uint64_t map_off = 0, map_len = 0, slop = 0, eff_len = 0;

    int fd = fs_resolve_fd(cfg, path, HL_FS_OPEN_READ, 0, err_msg);
    if (fd < 0)
        goto audit;

    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        if (err_msg) *err_msg = "mmap_failed";
        goto audit;
    }
    if (st.st_size <= 0) {
        close(fd);
        if (err_msg) *err_msg = st.st_size == 0 ? "empty_file" : "mmap_failed";
        goto audit;
    }

    uint64_t gran = hl_cap_fs_mmap_granularity();

    if (hl_cap_fs_mmap_window_geometry(offset, length, (uint64_t)st.st_size,
                                       gran, &map_off, &map_len, &slop,
                                       &eff_len, err_msg) != 0) {
        close(fd);
        goto audit;
    }

    /* Reject before the narrowing (off_t)map_off cast. map_off <= offset <
     * file_size == st.st_size, itself a valid non-negative off_t, so this cannot
     * fire on a file-derived size; the explicit guard documents the invariant and
     * fails closed should a future change ever break it. (map_len's size_t fit is
     * enforced inside the geometry helper.) */
    off_t off_t_max =
        (off_t)((((uintmax_t)1) << (sizeof(off_t) * CHAR_BIT - 1)) - 1);
    if (map_off > (uint64_t)off_t_max) {
        close(fd);
        if (err_msg) *err_msg = "window_too_large";
        goto audit;
    }

    /* The geometry helper rounds map_len UP to a whole granule. Windows
     * refuses a view that extends past end-of-file (measured: mapping
     * 40960 bytes of a 40000-byte file fails, win32 error 8), so clamp to
     * what the file actually holds. Safe everywhere: mmap does not require
     * a page-multiple length, and the bytes past EOF were never readable
     * anyway. The window itself still fits - slop + eff_len never exceeds
     * file_size - map_off.
     *
     * Windows-only ON PURPOSE. The rounded tail past EOF is unusable
     * everywhere (SIGBUS on POSIX), so clamping would arguably be more
     * correct in general - but map_len is what the WASM span layer reserves
     * in guest address space and asserts on (tests/hull/cap/test_wasm_spans.c),
     * and that path is compiled out on the host this was fixed on. Not
     * changing memory geometry that cannot be re-validated here. */
    if (hl_host_is_windows() && map_len > (uint64_t)st.st_size - map_off)
        map_len = (uint64_t)st.st_size - map_off;

    void *base = mmap(NULL, (size_t)map_len, PROT_READ, MAP_PRIVATE, fd,
                      (off_t)map_off);
    close(fd); /* mapping survives close */
    if (base == MAP_FAILED) {
        if (err_msg) *err_msg = "mmap_failed";
        goto audit;
    }

    buf = hl_alloc_malloc(alloc, sizeof(HlMappedBuffer));
    if (!buf) {
        munmap(base, (size_t)map_len);
        if (err_msg) *err_msg = "mmap_failed";
        goto audit;
    }

    buf->map_base = base;
    buf->map_len = (size_t)map_len;
    buf->addr = (char *)base + slop;
    buf->len = (size_t)eff_len;
    buf->foffset = offset;
    buf->closed = 0;
    buf->alloc = alloc;
    atomic_init(&buf->refs, 1);          /* the owner's reference */
    atomic_init(&buf->borrow_count, 0);
    atomic_init(&buf->pending_free, 0);
    buf->guard_slot = mmap_guard_register(base, (size_t)map_len);
    if (buf->guard_slot < 0) {   /* no unguarded mapping (see above) */
        munmap(base, (size_t)map_len);
        hl_alloc_free(alloc, buf, sizeof(HlMappedBuffer));
        buf = NULL;
        if (err_msg) *err_msg = "too_many_mappings";
    }

audit:
    {
        ShJsonWriter w = hl_audit_begin("fs.mmap_window");
        sh_json_write_kv_string(&w, "path", path);
        sh_json_write_kv_int(&w, "offset", (int64_t)offset);
        sh_json_write_kv_int(&w, "size", buf ? (int64_t)buf->len : -1);
        hl_audit_end(&w);
    }
    return buf;
}

/* The last reference is gone: unmap and free. Runs exactly once, on whichever
 * thread dropped the last reference. */
static void mapped_buffer_destroy(HlMappedBuffer *buf)
{
    /* Unmap the PAGE-ALIGNED mapping (map_base/map_len), never the caller window
     * (addr/len) -- for a windowed buffer addr is offset into map_base. */
    if (!buf->closed && buf->map_base) {
        /* stderr, not the logger: cap_fs.o is linked without log.c in tests. */
        if (mmap_guard_unregister(buf->guard_slot))
            fputs("hull: [fs] a mapped file shrank while mapped; reads past its "
                  "new end returned zeros\n", stderr);
        munmap(buf->map_base, buf->map_len);
        buf->closed = 1;
    }
    hl_alloc_free(buf->alloc, buf, sizeof(HlMappedBuffer));
}

void hl_cap_fs_munmap(HlMappedBuffer *buf)
{
    if (!buf) return;
    /* Drop the owner's reference. While a zero-copy borrower (an image made by
     * image.from_buffer, a span of an in-flight compute.async) still points
     * into the mapping, the teardown waits for its release. The owning
     * userdata detaches (sets its pointer to NULL) regardless, so no new
     * borrows can start; it calls this once. */
    if (atomic_load(&buf->borrow_count) > 0)
        atomic_store(&buf->pending_free, 1);
    if (atomic_fetch_sub(&buf->refs, 1) == 1)
        mapped_buffer_destroy(buf);
}

void hl_cap_fs_mmap_borrow(HlMappedBuffer *buf)
{
    if (!buf) return;
    atomic_fetch_add(&buf->refs, 1);
    atomic_fetch_add(&buf->borrow_count, 1);
}

void hl_cap_fs_mmap_release(void *p)
{
    HlMappedBuffer *buf = (HlMappedBuffer *)p;
    if (!buf) return;
    atomic_fetch_sub(&buf->borrow_count, 1);
    if (atomic_fetch_sub(&buf->refs, 1) == 1)
        mapped_buffer_destroy(buf);
}
