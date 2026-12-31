/*
 * cosmocc_identity.h - which cosmocc does `hull build` link an app with?
 *
 * Hull's own runtime is qualified with ONE cosmocc (mk/toolchain.mk,
 * docs/cosmocc_toolchain_policy.md): a Hull build with any other stops in the
 * Makefile. `hull build` of a cosmo APP links that qualified runtime (the
 * embedded platform archives) with whatever cosmocc the user has. That is the
 * APP's toolchain, a separate question: an unqualified one is reported with a
 * warning and the build goes on. It never refuses.
 *
 * Identity is the same as the Makefile's (scripts/check_cosmocc_identity.sh):
 * the tree's two libcosmo.a archives, plus the GCC version the driver reports.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_COSMOCC_IDENTITY_H
#define HL_COSMOCC_IDENTITY_H

#include <stddef.h>

typedef enum {
    HL_COSMOCC_QUALIFIED   = 0,  /* the release-qualified toolchain */
    HL_COSMOCC_REFERENCE   = 1,  /* the historical reference (4.0.2): not qualified */
    HL_COSMOCC_UNQUALIFIED = 2   /* anything else, or a tree that cannot be identified */
} HlCosmoccStatus;

/* The identities a verdict is made against (lowercase hex SHA-256). */
typedef struct {
    const char *version;      /* the qualified version, for messages ("5.1.0") */
    const char *gcc_version;  /* what the qualified driver's --version names */
    const char *x86_64;       /* libcosmo.a, x86_64-linux-cosmo */
    const char *aarch64;      /* libcosmo.a, aarch64-linux-cosmo */
    const char *ref_version;  /* the reference toolchain, for messages ("4.0.2") */
    const char *ref_x86_64;
    const char *ref_aarch64;
} HlCosmoccPolicy;

/* The policy this hull was built with (from mk/toolchain.mk). */
const HlCosmoccPolicy *hl_cosmocc_policy(void);

/*
 * Identify the cosmocc tree `driver` belongs to: a bare name resolved through
 * PATH (hl_driver_resolve_name) or a path, followed through symbolic links to
 * <root>/bin/<driver>; <root>/{x86_64,aarch64}-linux-cosmo/lib/libcosmo.a are
 * hashed by streaming. `version_text` is the driver's `--version` output; NULL
 * runs the driver to get it. Writes a one-line description of what was found
 * to `detail` (the tree root, the GCC version, short archive hashes) and
 * returns the status. Anything that cannot be read is HL_COSMOCC_UNQUALIFIED
 * (fail closed: the caller warns).
 *
 * `may_read`, when given, is asked before each archive is opened (the tool
 * VM's sandbox allowlist); a refusal is HL_COSMOCC_UNQUALIFIED too.
 */
typedef int (*HlCosmoccMayRead)(const char *path, void *ud);
HlCosmoccStatus hl_cosmocc_identify(const char *driver, const HlCosmoccPolicy *pol,
                                    const char *version_text,
                                    HlCosmoccMayRead may_read, void *may_read_ud,
                                    char *detail, size_t detail_size);

#endif /* HL_COSMOCC_IDENTITY_H */
