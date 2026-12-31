/*
 * cosmocc_identity.c - identify the cosmocc an app build links with
 *
 * See include/hull/cosmocc_identity.h. The C twin of
 * scripts/check_cosmocc_identity.sh (the Makefile's check), for `hull build`,
 * which cannot run a shell script.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/cosmocc_identity.h"
#include "hull/compiler.h"      /* hl_driver_resolve_name */
#include "hull/cap/crypto.h"
#include "hull/cap/tool.h"      /* hl_tool_spawn_read */

/* Generated from mk/toolchain.mk (build/hull_cosmocc_policy.h, -Ibuild). */
#include "hull_cosmocc_policy.h"

#include <sys/types.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

static const HlCosmoccPolicy g_policy = {
    HL_POLICY_COSMOCC_VERSION,
    HL_POLICY_COSMOCC_GCC_VERSION,
    HL_POLICY_COSMOCC_LIBCOSMO_X86_64,
    HL_POLICY_COSMOCC_LIBCOSMO_AARCH64,
    HL_POLICY_COSMOCC_REF_VERSION,
    HL_POLICY_COSMOCC_REF_LIBCOSMO_X86_64,
    HL_POLICY_COSMOCC_REF_LIBCOSMO_AARCH64,
};

const HlCosmoccPolicy *hl_cosmocc_policy(void) { return &g_policy; }

/* SHA-256 of a regular file, streamed, as 64 lowercase hex digits. */
static int sha256_file_hex(const char *path, char hex[65])
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { close(fd); return -1; }
    HlSha256Ctx ctx;
    hl_cap_crypto_sha256_init(&ctx);
    unsigned char buf[16384];
    int err = 0;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n == 0) break;
        if (n < 0 || hl_cap_crypto_sha256_update(&ctx, buf, (size_t)n) != 0) {
            err = 1;
            break;
        }
    }
    close(fd);
    uint8_t d[32];
    if (err || hl_cap_crypto_sha256_final(&ctx, d) != 0) return -1;
    static const char xd[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        hex[2 * i] = xd[d[i] >> 4];
        hex[2 * i + 1] = xd[d[i] & 15];
    }
    hex[64] = '\0';
    return 0;
}

/* The version after "(GCC) " on the first line of `--version` output, as the
 * script reads it: digits and dots. Empty when there is none. */
static void gcc_version_of(const char *text, char *out, size_t outsz)
{
    out[0] = '\0';
    if (!text || outsz == 0) return;
    const char *eol = strchr(text, '\n');
    size_t line_len = eol ? (size_t)(eol - text) : strlen(text);
    static const char tag[] = "(GCC) ";
    const char *hit = NULL;
    for (size_t i = 0; i + sizeof tag - 1 <= line_len; i++)
        if (memcmp(text + i, tag, sizeof tag - 1) == 0) hit = text + i;  /* last, as sed's greedy .* */
    if (!hit) return;
    const char *p = hit + sizeof tag - 1;
    if (*p < '0' || *p > '9') return;
    size_t n = 0;
    while (p + n < text + line_len &&
           ((p[n] >= '0' && p[n] <= '9') || p[n] == '.') && n + 1 < outsz)
        n++;
    memcpy(out, p, n);
    out[n] = '\0';
}

HlCosmoccStatus hl_cosmocc_identify(const char *driver, const HlCosmoccPolicy *pol,
                                    const char *version_text,
                                    HlCosmoccMayRead may_read, void *may_read_ud,
                                    char *detail, size_t detail_size)
{
    char scratch[8];
    if (!detail || detail_size == 0) { detail = scratch; detail_size = sizeof scratch; }
    detail[0] = '\0';
    if (!pol) pol = &g_policy;

    char path[PATH_MAX];
    if (!driver || !*driver || hl_driver_resolve_name(driver, path, sizeof path) != 0) {
        snprintf(detail, detail_size, "driver '%s' not found", driver ? driver : "");
        return HL_COSMOCC_UNQUALIFIED;
    }
    char real[PATH_MAX];
    if (!realpath(path, real)) {
        snprintf(detail, detail_size, "cannot resolve '%s'", path);
        return HL_COSMOCC_UNQUALIFIED;
    }
    /* <root>/bin/<driver> -> <root> */
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s", real);
    for (int up = 0; up < 2; up++) {
        char *slash = strrchr(root, '/');
        if (!slash || slash == root) {
            snprintf(detail, detail_size, "cannot find the tree of '%s'", real);
            return HL_COSMOCC_UNQUALIFIED;
        }
        *slash = '\0';
    }
    char lx[PATH_MAX], la[PATH_MAX];
    int nx = snprintf(lx, sizeof lx, "%s/x86_64-linux-cosmo/lib/libcosmo.a", root);
    int na = snprintf(la, sizeof la, "%s/aarch64-linux-cosmo/lib/libcosmo.a", root);
    char hx[65], ha[65];
    if (nx > 0 && (size_t)nx < sizeof lx && na > 0 && (size_t)na < sizeof la && may_read &&
        (may_read(lx, may_read_ud) != 0 || may_read(la, may_read_ud) != 0)) {
        snprintf(detail, detail_size, "%s is outside the tool sandbox", root);
        return HL_COSMOCC_UNQUALIFIED;
    }
    if (nx <= 0 || (size_t)nx >= sizeof lx || na <= 0 || (size_t)na >= sizeof la ||
        sha256_file_hex(lx, hx) != 0 || sha256_file_hex(la, ha) != 0) {
        snprintf(detail, detail_size, "no readable libcosmo.a pair under %s", root);
        return HL_COSMOCC_UNQUALIFIED;
    }

    char *spawned = NULL;
    if (!version_text) {
        const char *argv[] = { path, "--version", NULL };
        spawned = hl_tool_spawn_read(argv, NULL);
        version_text = spawned;
    }
    char gcc[32];
    gcc_version_of(version_text, gcc, sizeof gcc);
    free(spawned);

    if (pol->x86_64 && pol->aarch64 && pol->gcc_version &&
        strcmp(hx, pol->x86_64) == 0 && strcmp(ha, pol->aarch64) == 0 &&
        strcmp(gcc, pol->gcc_version) == 0) {
        snprintf(detail, detail_size, "%s (GCC %s)", root, gcc);
        return HL_COSMOCC_QUALIFIED;
    }
    if (pol->ref_x86_64 && pol->ref_aarch64 &&
        strcmp(hx, pol->ref_x86_64) == 0 && strcmp(ha, pol->ref_aarch64) == 0) {
        snprintf(detail, detail_size, "%s (GCC %s)", root, gcc[0] ? gcc : "unknown");
        return HL_COSMOCC_REFERENCE;
    }
    snprintf(detail, detail_size, "%s (GCC %s, libcosmo.a x86_64 %.12s aarch64 %.12s)",
             root, gcc[0] ? gcc : "unknown", hx, ha);
    return HL_COSMOCC_UNQUALIFIED;
}
