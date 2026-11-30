/**
 * @file cap/self.h
 * @brief The running process's own identity: its user / group ids and, in a
 *        built binary, the SHA-256 of the executable file it runs from.
 *
 * Read-only, app-facing through the `app` intrinsic (`app.process()`,
 * `app.binary()`). Nothing here grants authority: the ids are the
 * process's own and the binary hash is of a file the process already runs.
 *
 * @par Binary hash (`hl_cap_self_binary_*`)
 * A runner opens the executable ONCE, before the phase-1 sandbox
 * (@ref hl_cap_self_binary_open; one `open(2)`, no read), and only for a
 * built binary (its app VFS embedded). The file is hashed lazily, the first
 * time an app asks, by streaming the already-open descriptor with `pread`:
 * reading an open descriptor needs no grant under seccomp / Landlock /
 * Seatbelt, so the sandbox never has to name the executable, and an app
 * that never asks pays one `open`. The descriptor names the INODE the
 * process started from: on Linux `/proc/self/exe` itself (still the running
 * file after a `rename(2)` replaced the installed one), elsewhere the path
 * the OS reports, opened at startup. The digest is cached and the
 * descriptor closed after the first hash.
 *
 * This is NOT `package.sig`'s `binary_hash`: that one is a build-time
 * record (`hull build --sign` hashes the linked output and writes the digest
 * into `package.sig`, a separate file); this is a run-time measurement of
 * the file the process runs. They agree only while the deployed file is the
 * one that was built (no strip, re-sign or patch), and nothing here reads
 * `package.sig`. Comparable with `sha256sum` of the installed file.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_CAP_SELF_H
#define HL_CAP_SELF_H

#include <stddef.h>
#include <stdint.h>

/** Most supplementary groups @ref hl_cap_self_ids reports (a list longer
 *  than this fails the call). */
#define HL_SELF_MAX_GROUPS 1024

/** @brief The process's ids, as getuid / geteuid / getgid / getegid /
 *  getgroups report them (numeric; no name lookup). */
typedef struct HlSelfIds {
    uint32_t uid, euid, gid, egid;
    uint32_t ngroups;
    uint32_t groups[HL_SELF_MAX_GROUPS];
} HlSelfIds;

/** @brief Fill @p out. 0, or -1 when getgroups fails (or the list is longer
 *  than #HL_SELF_MAX_GROUPS). */
int hl_cap_self_ids(HlSelfIds *out);

/**
 * @brief Open the running executable for a later hash. Call once, before
 *        the phase-1 sandbox, from a runner whose app VFS is embedded.
 *        Idempotent. 0 when a descriptor is held, -1 when the executable
 *        could not be found or opened (the hash then reads as absent).
 */
int hl_cap_self_binary_open(void);

/** @brief Bytes the next @ref hl_cap_self_binary_sha256 will read (the
 *  file's size) - 0 when the digest is cached or there is no descriptor.
 *  For the bindings' charge before the work. */
uint64_t hl_cap_self_binary_pending_bytes(void);

/**
 * @brief The executable's SHA-256 as 64 lowercase hex characters + NUL.
 *        Hashes on the first call (streaming the descriptor), cached after.
 *        Thread-safe. 0, or -1 when there is no descriptor (an app run
 *        from source, or the open failed) or the read failed.
 */
int hl_cap_self_binary_sha256(char out[65]);

/** @brief The Hull version this binary was built from (HL_VERSION). */
const char *hl_cap_self_version(void);

/** @brief Test only: drop the cached digest and descriptor. */
void hl_cap_self_binary_reset_for_test(void);
/** @brief Test only: hold @p path as the "executable" (opened now). */
int hl_cap_self_binary_open_path_for_test(const char *path);

#endif /* HL_CAP_SELF_H */
