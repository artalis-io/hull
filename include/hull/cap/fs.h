/**
 * @file cap/fs.h
 * @brief Filesystem capability with path validation.
 *
 * All filesystem access from Lua/JS runtimes goes through these
 * functions. Layers of defense:
 *   1. The fs.* operations resolve through `fs_resolve` under the compiled
 *      manifest policy (#HlFsConfig): the allowlist and the walk that keeps
 *      a path inside its grant.
 *   2. @ref hl_cap_fs_validate - a one-shot traversal / symlink check for
 *      the callers that open by absolute path (blob.init, db.open); it
 *      applies no allowlist.
 *   3. Kernel sandbox `unveil` (Linux/Cosmo) or Seatbelt profile (macOS),
 *      applied separately by `sandbox.c`.
 *
 * App code never sees raw paths - only `fs.read("data/log.txt")` etc.,
 * which are validated against the manifest's declared `fs.read` /
 * `fs.write` patterns.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_CAP_FS_H
#define HL_CAP_FS_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>            /* mode_t */
#include "hull/cap/fs_policy.h"   /* HlFsPolicy - path-authorization policy */

/* Forward declaration */
typedef struct HlAllocator HlAllocator;

/**
 * @brief Filesystem-capability configuration.
 *
 * Hull-allocated; the caller owns the lifetime. `base_dir` is the
 * app's working directory. All paths are validated to resolve to a
 * descendant of `base_dir`.
 *
 * `policy` is the compiled path-authorization policy (sec. 6):
 * read/mmap select from its READ set, write from its WRITE set, and the op opens
 * the residual under the selected entry's held anchor fd. When `policy` is NULL
 * the fs capability is DENIED (fail closed) - the config is only wired when the
 * app declares fs.read/fs.write grants, so a no-grant app never reaches here.
 */
typedef struct HlFsConfig {
    const char        *base_dir;   /**< Absolute path of the app's root directory. */
    size_t             base_len;   /**< `strlen(base_dir)` cached for hot-path prefix checks. */
    const HlFsPolicy  *policy;     /**< Compiled read/write authorization policy (may be NULL). */
    /** The app's per-user STATE directory (shared/state_dir.h), the second
     *  root a "@state/..." path is under, or NULL when none is declared. The
     *  policy's state entries anchor there; this copy serves the consumers
     *  that build an absolute path (blob roots). */
    const char        *state_dir;
    size_t             state_len;
} HlFsConfig;

/**
 * @brief Validate a relative path against the manifest + traversal rules.
 *
 * Rejection rules (in order):
 *   - Absolute paths (starts with `/` or `\`).
 *   - Empty path.
 *   - Any `..` component (path-traversal).
 *   - Embedded NUL.
 *   - `realpath()` result that escapes `cfg->base_dir` (symlink-escape).
 *
 * @param cfg      Filesystem capability config. Must not be NULL.
 * @param path     Relative path to validate.
 * @param err_msg  Out-parameter: receives a static string explaining the
 *                 rejection reason. May be NULL if caller doesn't care.
 *
 * @return `0` if the path is acceptable, `-1` if rejected.
 *
 * @note Every mutating function (`_read` / `_write` / `_delete` / `_mmap`)
 *       calls this first. Direct callers from C should too.
 */
/**
 * @brief Which root an app path is under, and the path below it.
 *
 * A path whose first component is exactly "@state" is under the app's
 * per-user state directory (shared/state_dir.h); every other path is under
 * the app directory. *root / *root_len name the directory, *rest the path
 * below it with the "@state" component and its separators dropped ("" for
 * the state root itself). -1 with *err "no_state_dir" when the path names
 * the state root and the config has none. The ONE place the prefix is
 * stripped for a consumer that builds an absolute path (hl_cap_fs_validate,
 * blob roots, db.open); the policy selectors strip it themselves.
 */
int hl_cap_fs_root_for(const HlFsConfig *cfg, const char *path,
                       const char **root, size_t *root_len,
                       const char **rest, const char **err);

/* Containment check of an app-relative path against its root (the app or
 * state directory): refuses an empty or absolute path, a `..` component, a
 * first component `.hull`, the Windows forms hl_host_path_unsafe_on_windows
 * names, and (walking each existing component with lstat) a symbolic link
 * that is dangling, resolves outside the root or cannot be resolved, or a
 * component whose lstat fails. A component that does not exist yet, or sits
 * under a non-directory, ends the walk, accepted. A check at one moment: the
 * caller opens later. Used by blob.init and db.open, not by the fs.* calls
 * (those resolve through fs_resolve). Returns 0 when admitted, -1 with
 * *err_msg set otherwise. docs/api/c.md lists the codes. */
int hl_cap_fs_validate(const HlFsConfig *cfg, const char *path,
                       const char **err_msg);

/*
 * Open @p path for another capability exactly as fs.read / fs.write open it:
 * authorized by the manifest's fs.read (resp. fs.write) grants, resolved
 * descriptor-relative under the app root (no path race between the check and
 * the open), a regular-file leaf only. The write open creates missing parent
 * directories within the grant and truncates the leaf. Returns an fd the
 * caller closes, or -1 with *err_msg set ("permission", "not_found", ...).
 */
int hl_cap_fs_open_read_fd(const HlFsConfig *cfg, const char *path,
                           const char **err_msg);
int hl_cap_fs_open_write_fd(const HlFsConfig *cfg, const char *path,
                            const char **err_msg);

/* Clear setuid / setgid on @p fd if set (the write open does this itself, so
 * a root writer cannot leave them on new content). 0 = clear, -1 = they are
 * set and could not be cleared. */
int hl_fs_strip_setid(int fd);

/* Whether a failed fchmod in hl_fs_strip_setid still lets the write go on:
 * only EPERM for a non-root writer (it does not own the file; the kernel
 * clears the bits on its write). Root always fails closed (audit 26). */
int hl_fs_setid_fchmod_failure_ok(int err, int euid_is_root);

/**
 * @brief Read a file's full contents into a caller-supplied buffer.
 *
 * @param cfg       Filesystem config.
 * @param path      Relative path; validated.
 * @param buf       Output buffer.
 * @param buf_size  Capacity of @p buf in bytes.
 * @param err_msg   Out-parameter for error description; may be NULL.
 *
 * @return Number of bytes read on success (≥ 0), or `-1` on failure.
 *         Reads larger than `buf_size` are rejected (caller's buffer
 *         is left untouched). NUL-terminator NOT written - caller
 *         knows the byte count from the return value.
 */
int64_t hl_cap_fs_read(const HlFsConfig *cfg, const char *path,
                         char *buf, size_t buf_size,
                         const char **err_msg);

/**
 * @brief Write bytes to a file. Creates parent directories if absent.
 *
 * @param cfg      Filesystem config.
 * @param path     Relative path; validated. Parent dirs created with `mkdir -p`.
 * @param data     Bytes to write (may contain NULs).
 * @param len      Byte count.
 * @param err_msg  Out-parameter for error description; may be NULL.
 *
 * @return `0` on success, `-1` on failure.
 *
 * @note Atomic: the bytes go to a temp file in the target's directory, which
 *       is flushed (fsync) and then renamed over the target, and the rename
 *       is flushed too. A concurrent reader, or the file after a crash or a
 *       power cut, sees the old contents or the new, never a truncated or
 *       partial mix. A replaced file keeps its permission bits; its inode
 *       changes, so a hard link to it keeps the old contents. The one
 *       exception is a target that is an in-root symlink under a SUBTREE
 *       grant: that write goes through the link to its target, in place, as
 *       it always has (a rename would replace the link itself).
 */
int hl_cap_fs_write(const HlFsConfig *cfg, const char *path,
                      const char *data, size_t len,
                      const char **err_msg);

/** Skip the fsyncs: still atomic against a crash of the process, but not
 *  durable across a power cut. For bulk writers (archive extraction), where a
 *  flush per file would dominate. */
#define HL_FS_WRITE_NO_SYNC 0x1u

/**
 * @brief hl_cap_fs_write with flags (HL_FS_WRITE_NO_SYNC).
 */
int hl_cap_fs_write_ex(const HlFsConfig *cfg, const char *path,
                       const char *data, size_t len, unsigned flags,
                       const char **err_msg);

/** The permission bits an app may give a written file: read / write for
 *  owner, group and other. No execute, setuid, setgid or sticky bit. */
#define HL_FS_WRITE_MODE_MASK 0666u

/**
 * @brief hl_cap_fs_write_ex with the file's permission bits.
 *
 * @param mode  0 = as hl_cap_fs_write_ex: a new file is created 0644 under
 *              the process umask, a replaced file keeps its bits. Otherwise
 *              the bits the file ends up with, exactly (the umask does not
 *              apply, and a replaced file's bits are replaced, not merged);
 *              a bit outside HL_FS_WRITE_MODE_MASK fails "invalid_mode".
 *              With no group or other bit the parent directories this write
 *              creates are made 0700 instead of 0755 (existing directories
 *              are left as they are).
 *
 * @note Whatever the mode, the temp file of the atomic write is created 0600
 *       and set to its final bits only after the data is written and
 *       flushed, right before the rename - the bytes are never readable by
 *       anyone but the owner while the write is in progress.
 */
int hl_cap_fs_write_mode(const HlFsConfig *cfg, const char *path,
                         const char *data, size_t len, unsigned flags,
                         mode_t mode, const char **err_msg);

/* The bindings' opts.mode: an octal STRING of 3 or 4 digits ("600", "0640"),
 * every bit within HL_FS_WRITE_MODE_MASK and not all zero. 1 and *out set
 * when it parses; 0 with *err a static message (what was wrong) otherwise.
 * Shared by the Lua and JS fs.write so the two refuse the same spellings. */
int hl_fs_parse_mode_string(const char *s, size_t n, mode_t *out,
                            const char **err);

/* Test seam: @p fn is called with the atomic write's temp fd once the data
 * is written and before the temp gets its final bits, so a test can observe
 * the mid-write permissions. NULL (the default) observes nothing. */
void hl_cap_fs_write_observe_for_test(void (*fn)(int fd, void *ud), void *ud);

/* Test seam: the next fchmod a write makes to give the file its mode fails
 * with errno @p err (EPERM: a file the process can write but does not own).
 * 0 (the default) turns it off. */
void hl_cap_fs_fail_mode_fchmod_for_test(int err);

/**
 * @brief Test whether a file exists at @p path.
 *
 * @param cfg      Filesystem config.
 * @param path     Relative path; validated.
 * @param err_msg  Out-parameter for error description; may be NULL.
 *
 * @return `1` if the file exists, `0` if it does not, `-1` if the path
 *         failed validation.
 */
int hl_cap_fs_exists(const HlFsConfig *cfg, const char *path,
                     const char **err_msg);

/**
 * @brief Delete a file.
 *
 * @param cfg      Filesystem config.
 * @param path     Relative path; validated.
 * @param err_msg  Out-parameter for error description; may be NULL.
 *
 * @return `0` on success or already-absent, `-1` on validation failure
 *         or other I/O error.
 */
int hl_cap_fs_delete(const HlFsConfig *cfg, const char *path,
                     const char **err_msg);

/* ── Metadata (stat) + enumeration (list) ─────── */

/**
 * @brief Node type in a stat / list result.
 *
 * Reported via `fstatat(..., AT_SYMLINK_NOFOLLOW)` - lstat semantics. A symlink is
 * #HL_FS_NODE_SYMLINK (its OWN type, NEVER followed), so a metadata op cannot alias
 * a symlink target. Ratified metadata contract for terminal symlinks: an EXACT
 * grant CANNOT name an existing symlink (the policy
 * refuses it at compile), so a reported #HL_FS_NODE_SYMLINK is only ever reached
 * through a SUBTREE/PATTERN grant, or when an authorized regular/absent target was
 * REPLACED by a symlink after compile (TOCTOU) - and even then stat/list only
 * REPORT the link while read/mmap still refuse it (`symlink_denied`).
 */
typedef enum {
    HL_FS_NODE_FILE = 0,
    HL_FS_NODE_DIR,
    HL_FS_NODE_SYMLINK,
    HL_FS_NODE_OTHER,     /**< FIFO, socket, device, ... - reported, never opened. */
} HlFsNodeType;

/**
 * @brief Portable numeric ceiling for a metadata size (2^53 - 1).
 *
 * A file whose `st_size` exceeds this makes stat / list FAIL with
 * `"size_unrepresentable"` rather than return a rounded value, so Lua and JS agree
 * EXACTLY (Lua could hold int64, but is capped identically for parity). 2^53 - 1 is
 * JavaScript's exact-integer limit; no real file approaches 8 PiB, so this is a
 * fail-closed portability guard, never a practical limit.
 */
#define HL_FS_SIZE_MAX ((uint64_t)((1ULL << 53) - 1))

/**
 * @name fs.list resource bounds
 * Exceeding ANY bound FAILS the whole op (freeing everything, no partial result) -
 * a listing is never silently truncated, and a malformed / over-long entry is never
 * silently skipped.
 * @{
 */
#define HL_FS_LIST_MAX_ENTRIES     65536u                /**< over -> "too_many_entries" */
#define HL_FS_LIST_MAX_NAME_BYTES  255u                  /**< NAME_MAX; over -> "name_too_long" */
#define HL_FS_LIST_MAX_TOTAL_BYTES (4u * 1024u * 1024u)  /**< sum of names; over -> "listing_too_large" */
/** @} */

/** @brief Stable metadata schema returned by @ref hl_cap_fs_stat. */
typedef struct HlFsStatInfo {
    HlFsNodeType type;
    uint64_t     size;    /**< bytes (<= #HL_FS_SIZE_MAX, else the op fails). */
    uint32_t     mode;    /**< permission bits (`st_mode & 0777`). */
    int64_t      mtime;   /**< modification time, epoch seconds. */
    uint32_t     uid;     /**< numeric owner (`st_uid`); no name lookup. */
    uint32_t     gid;     /**< numeric group (`st_gid`); no name lookup. */
} HlFsStatInfo;

/** @brief One entry in a @ref hl_cap_fs_list result. */
typedef struct HlFsDirEntry {
    char        *name;    /**< NUL-terminated, allocated by the list allocator. */
    HlFsNodeType type;
    uint64_t     size;    /**< bytes (<= #HL_FS_SIZE_MAX). */
} HlFsDirEntry;

/**
 * @brief Stat a path's metadata (lstat semantics). Requires `fs.read` authority.
 *
 * Selects from the policy READ set, resolves the leaf's PARENT under the selected
 * anchor with the per-kind symlink rule (SUBTREE follows contained; EXACT / CREATE
 * / PATTERN refuse intermediate symlinks), then `fstatat(parent, leaf,
 * AT_SYMLINK_NOFOLLOW)` - the leaf is NEVER opened or followed.
 *
 * @param cfg      Filesystem config. NULL policy (no grants) -> `-1` "permission".
 * @param path     Relative path; selected + resolved through the policy.
 * @param out      Non-NULL; populated only on return 0.
 * @param err_msg  Out-parameter for a stable error token; may be NULL.
 *
 * @return Three-valued:
 *   - `0`  present: `*out` fully populated.
 *   - `1`  ABSENT: the authorized path does not exist. `*out` untouched, `*err_msg`
 *          NULL. (Bindings map this to `nil` / `null`; `stat(p) ~= nil` thus
 *          subsumes a separate `exists` probe.)
 *   - `-1` ERROR: `*err_msg` set (`"permission"`, `"invalid_path"`,
 *          `"symlink_denied"`, `"size_unrepresentable"`, `"io_error"`); `*out`
 *          untouched.
 */
int hl_cap_fs_stat(const HlFsConfig *cfg, const char *path,
                   HlFsStatInfo *out, const char **err_msg);

/**
 * @brief List a directory's immediate entries (non-recursive), deterministic order.
 *        Requires `fs.read` authority.
 *
 * Selects from the policy READ set: a SUBTREE grant lists any descendant directory
 * (all children); a single-terminal PATTERN grant lists its literal-prefix directory
 * exposing ONLY names matching the pattern; an EXACT / CREATE grant is not a listable
 * directory (denied). `.` and `..` are omitted. Each entry's type/size come from
 * `fstatat(dirfd, name, AT_SYMLINK_NOFOLLOW)` - a symlink child is reported as such,
 * never followed. One held directory fd is used throughout (O(1) open fds).
 *
 * ORDERING (documented, cross-platform stable): entries are sorted by `name` in
 * UNSIGNED-BYTE lexicographic order, shorter-prefix-first (`memcmp` over the shared
 * length; on a tie the shorter name precedes) - independent of locale and of the
 * platform `readdir()` order, so Linux / macOS / cosmo return byte-identical lists.
 *
 * OWNERSHIP + RETURN CONTRACT:
 *   - On success returns `0`, sets `*out_entries` (an array the CALLER owns, freed
 *     with @ref hl_cap_fs_list_free) and `*out_count`. An empty directory yields
 *     count 0 with `*out_entries == NULL`. Names + array are allocated via `alloc`
 *     (the tracked allocator; NULL = raw malloc), so the free accounts exactly.
 *   - On ANY failure returns `-1` with `*err_msg` set, `*out_entries == NULL`,
 *     `*out_count == 0`. NO PARTIAL RESULT IS EVER OBSERVABLE: a failure midway
 *     (a bound, a malformed / over-long entry, an allocation failure) frees every
 *     name and the array before returning.
 *   - Bounds each FAIL (never truncate): #HL_FS_LIST_MAX_ENTRIES
 *     (`"too_many_entries"`), #HL_FS_LIST_MAX_TOTAL_BYTES (`"listing_too_large"`),
 *     #HL_FS_LIST_MAX_NAME_BYTES (`"name_too_long"`), any `st_size` > #HL_FS_SIZE_MAX
 *     (`"size_unrepresentable"`).
 *
 * @return `0` on success, `-1` on failure. Stable tokens: `"permission"`,
 *         `"invalid_path"`, `"not_found"`, `"not_a_directory"`, `"symlink_denied"`,
 *         `"too_many_entries"`, `"listing_too_large"`, `"name_too_long"`,
 *         `"size_unrepresentable"`, `"io_error"`.
 */
int hl_cap_fs_list(const HlFsConfig *cfg, const char *path,
                   HlFsDirEntry **out_entries, size_t *out_count,
                   HlAllocator *alloc, const char **err_msg);

/* HlFsChargeFn (charge work to the calling run) is in cap/fs_resolve.h. */

/**
 * @brief @ref hl_cap_fs_list, with every directory entry it reads charged to
 *        @p charge as it reads it (audit 37).
 *
 * One call reads the whole directory - every entry, matching the grant's
 * pattern or not - and fstatat()s each one it keeps, inside one binding call
 * no instruction hook sees. Each entry read is charged
 * hl_work_dirent_units(name length) and each one kept
 * #HL_WORK_FS_LIST_STAT_UNITS more (hull/shared/work_charge.h). When
 * @p charge returns non-zero the listing stops, rolled back like any other
 * failure, with `"budget_exhausted"`; the caller raises the run's trip.
 * @p charge is also installed as the resolver's charge scope for the call
 * (hl_fs_charge_begin), so the directory's path resolution is charged too
 * (audit 38). @p charge NULL charges nothing (hl_cap_fs_list).
 */
int hl_cap_fs_list_ex(const HlFsConfig *cfg, const char *path,
                      HlFsDirEntry **out_entries, size_t *out_count,
                      HlAllocator *alloc, HlFsChargeFn charge, void *charge_ud,
                      const char **err_msg);

/**
 * @brief Free a list returned by @ref hl_cap_fs_list.
 *
 * Frees each entry's `name` then the array, via the SAME `alloc` passed to
 * @ref hl_cap_fs_list (NULL = raw malloc/free). NULL-safe; a count of 0 / NULL
 * array is a no-op. Discard the pointer after return.
 */
void hl_cap_fs_list_free(HlFsDirEntry *entries, size_t count, HlAllocator *alloc);

/* ── Memory-mapped file buffer ─────────────────────────────────────── */

/**
 * @brief Read-only memory-mapped file region.
 *
 * Returned by @ref hl_cap_fs_mmap. The mapping is `PROT_READ |
 * MAP_PRIVATE`. Reachable from Lua/JS as a `MappedBuffer` userdata, and
 * can be passed directly to `compute.call` / `gpu.buffer` / `gpu.dispatch`
 * for zero-copy disk-to-WASM/GPU paths (see @ref buffer.h
 * "HlBufferView").
 */
typedef struct HlMappedBuffer {
    void         *addr;   /**< Start of the caller-visible window. For a whole-file
                               mmap this equals @ref map_base; for a windowed mmap
                               it is @ref map_base plus the intra-page slop. */
    size_t        len;    /**< Caller-visible window length in bytes. */
    int           closed; /**< `1` iff already munmap'd; further `_munmap` is a no-op. */
    HlAllocator  *alloc;  /**< Tracked allocator (NULL = raw malloc). */
    /* Lifetime. A borrow is taken and released on the event loop (an image,
     * a compute.call span) AND on a worker thread (a compute.async span set),
     * so this is one atomic reference count: the open buffer's own reference
     * plus one per borrower. close() drops the owner's, once; whoever drops
     * the last frees. Two plain counters, a borrower count tested by close()
     * and a pending flag tested by the release, raced across threads into a
     * free while still borrowed, or two frees. */
    _Atomic int   refs;          /**< Owner (until close) + live borrowers. */
    _Atomic int   borrow_count;  /**< Live zero-copy borrowers (e.g. images). */
    _Atomic int   pending_free;  /**< close()/gc was deferred while borrowed. */
    /* Windowing (mapped-spans cut 1). For a whole-file mmap, @ref map_base ==
     * @ref addr, @ref map_len == @ref len, and @ref foffset == 0. For a windowed
     * mmap the mmap is page-aligned: @ref map_base / @ref map_len are the actual
     * `mmap`/`munmap` region (page-aligned base + page-rounded length), while
     * @ref addr / @ref len are the caller's requested sub-window inside it.
     * @ref munmap MUST use @ref map_base / @ref map_len, never @ref addr / @ref len. */
    void         *map_base;  /**< Page-aligned mmap base (the `munmap` address). */
    size_t        map_len;   /**< Page-rounded mmap length (the `munmap` length). */
    uint64_t      foffset;   /**< 64-bit logical file offset of the window's first byte. */
    int           guard_slot; /**< SIGBUS-guard registration (fs.c), or -1. */
} HlMappedBuffer;

/**
 * @brief Upper bound on a single windowed mapping's LOGICAL length, in bytes
 *        (1 GiB).
 *
 * `hl_cap_fs_mmap_window` rejects a requested `length` above this. The cap is on
 * the caller's LOGICAL window length (the `length` argument), NOT on the
 * page-aligned mapped size: the actual `mmap` region (`map_len`) may exceed this
 * by up to the intra-page slop plus one page of rounding (`< 2 * page_size`).
 * Per the mapped-spans design (docs/wasm_mapped_spans_design.md §3.6) the SAME
 * conservative cap applies on wasm32 and Memory64; the per-invocation TOTAL
 * across multiple spans is a separate (not-yet-implemented) accounting layer.
 */
#define HL_FS_MMAP_MAX_WINDOW_BYTES ((uint64_t)1 << 30)

/* The alignment a windowed mmap offset must satisfy on this host.
 *
 * NOT always the page size. Windows maps views at multiples of the
 * ALLOCATION GRANULARITY (64 KiB); an offset that is merely page-aligned
 * is rejected with EINVAL even though sysconf(_SC_PAGESIZE) reports 4096.
 * Exposed so callers and tests derive the same value instead of each
 * assuming the page size. */
uint64_t hl_cap_fs_mmap_granularity(void);

/**
 * @brief Pure, filesystem-free geometry for a page-aligned windowed mmap.
 *
 * Computes, with fully overflow-safe arithmetic, the `mmap` parameters for a
 * caller window `[offset, offset+length)` over a file of `file_size` bytes with
 * the given `page_size` (a power of two). The window is clamped to end-of-file
 * (a short final window is normal when scanning a large file in fixed windows).
 * No filesystem access, so overflow / boundary cases near `UINT64_MAX` are
 * directly unit-testable.
 *
 * @param offset        Caller's logical file offset of the window's first byte.
 * @param length        Caller's requested window length (bytes). Must be > 0.
 * @param file_size     Total file size in bytes.
 * @param page_size     System page size (power of two, > 0).
 * @param out_map_off   Out: page-aligned file offset to pass to `mmap`.
 * @param out_map_len   Out: page-rounded length to pass to `mmap` / `munmap`.
 * @param out_slop      Out: `offset - *out_map_off` (0 <= slop < page_size);
 *                      the caller window begins this many bytes into the mmap.
 * @param out_eff_len   Out: effective (EOF-clamped) caller window length.
 * @param err           Out: static reason string on failure; may be NULL.
 *
 * @return 0 on success; -1 on any out-of-range / overflow (with `*err` set):
 *         "bad_page_size", "empty_window", "window_too_large",
 *         "offset_past_eof", or "align_overflow".
 */
int hl_cap_fs_mmap_window_geometry(uint64_t offset, uint64_t length,
                                   uint64_t file_size, uint64_t page_size,
                                   uint64_t *out_map_off, uint64_t *out_map_len,
                                   uint64_t *out_slop, uint64_t *out_eff_len,
                                   const char **err);

/**
 * @brief Memory-map a fixed, page-aligned WINDOW of a file for read-only access.
 *
 * Like @ref hl_cap_fs_mmap but maps only `[offset, offset+length)` (clamped to
 * end-of-file). The alignment/overflow math is @ref hl_cap_fs_mmap_window_geometry;
 * the returned buffer's `addr`/`len` are the caller's window while `map_base`/
 * `map_len` hold the page-aligned mapping that teardown unmaps. `foffset` carries
 * the 64-bit logical position so a windowing caller knows where the window sits.
 *
 * @param cfg      Filesystem config.
 * @param path     Relative path; validated.
 * @param offset   Logical file offset of the window's first byte.
 * @param length   Requested window length in bytes (> 0, <= @ref
 *                 HL_FS_MMAP_MAX_WINDOW_BYTES); the effective length is clamped
 *                 to end-of-file.
 * @param alloc    Allocator for the wrapper struct. NULL = raw malloc.
 * @param err_msg  Out-parameter for error description; may be NULL.
 *
 * @return Heap-allocated @ref HlMappedBuffer (free via @ref hl_cap_fs_munmap),
 *         or NULL on failure.
 *
 * @note Truncation-after-map is the standard `mmap` limitation, NOT made safe
 *       here: if the underlying file is truncated (or otherwise shrunk) AFTER the
 *       window is mapped, touching a mapped page that is now wholly beyond the
 *       new end-of-file raises `SIGBUS` on access. This is identical to
 *       @ref hl_cap_fs_mmap and to POSIX `mmap` in general; the EOF clamp only
 *       bounds the window at map time, it cannot track later size changes.
 */
HlMappedBuffer *hl_cap_fs_mmap_window(const HlFsConfig *cfg, const char *path,
                                      uint64_t offset, uint64_t length,
                                      HlAllocator *alloc, const char **err_msg);

/**
 * @brief Memory-map a file for read-only access.
 *
 * @param cfg      Filesystem config.
 * @param path     Relative path; validated.
 * @param alloc    Allocator for the heap-allocated wrapper struct. NULL = raw malloc.
 * @param err_msg  Out-parameter for error description; may be NULL.
 *
 * @return Heap-allocated @ref HlMappedBuffer on success (caller must
 *         eventually free via @ref hl_cap_fs_munmap), or NULL on failure.
 *
 * @par Example:
 * @code
 * HlMappedBuffer *m = hl_cap_fs_mmap(&cfg, "embeddings.bin", alloc, NULL);
 * // ... use m->addr, m->len ...
 * hl_cap_fs_munmap(m);
 * @endcode
 */
HlMappedBuffer *hl_cap_fs_mmap(const HlFsConfig *cfg, const char *path,
                                HlAllocator *alloc, const char **err_msg);

/**
 * @brief Unmap and free a mapped buffer. Idempotent.
 *
 * Calls `munmap(addr, len)` then frees the wrapper struct. Safe to call
 * twice - sets `closed = 1` after the first call and the second is a
 * no-op.
 *
 * @param buf  Buffer to unmap. May be NULL (no-op).
 *
 * If the buffer still has live borrowers (`borrow_count > 0`), the actual
 * `munmap` + struct free is deferred: the call records `pending_free` and
 * returns, keeping the mapping valid for the borrowers. The last
 * @ref hl_cap_fs_mmap_release then completes the teardown.
 */
void hl_cap_fs_munmap(HlMappedBuffer *buf);

/**
 * @brief Register a zero-copy borrower of a mapped buffer.
 *
 * Increments `borrow_count` so a subsequent @ref hl_cap_fs_munmap (explicit
 * close or GC) defers the real unmap until the borrower releases. Event-loop
 * thread only; not atomic. @param buf May be NULL (no-op).
 */
void hl_cap_fs_mmap_borrow(HlMappedBuffer *buf);

/**
 * @brief Release a borrow taken with @ref hl_cap_fs_mmap_borrow.
 *
 * Decrements `borrow_count`; if it reaches 0 and a close was deferred
 * (`pending_free`), completes the `munmap` + struct free now. `void *` typed
 * so it can be used directly as an `HlImage::on_free` hook. NULL-safe.
 */
void hl_cap_fs_mmap_release(void *buf);

#endif /* HL_CAP_FS_H */
