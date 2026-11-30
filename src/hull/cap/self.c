/*
 * cap/self.c - the process's own ids and the running executable's SHA-256.
 * See include/hull/cap/self.h.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "hull/cap/self.h"
#include "hull/cap/crypto.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__COSMOPOLITAN__)
# include <cosmo.h>   /* GetProgramExecutableName */
#elif defined(__APPLE__)
# include <limits.h>
# include <mach-o/dyld.h>
#endif

#ifndef HL_VERSION
#define HL_VERSION "dev"
#endif

int hl_cap_self_ids(HlSelfIds *out)
{
    if (!out) return -1;
    out->uid  = (uint32_t)getuid();
    out->euid = (uint32_t)geteuid();
    out->gid  = (uint32_t)getgid();
    out->egid = (uint32_t)getegid();
    out->ngroups = 0;
    gid_t g[HL_SELF_MAX_GROUPS];
    int n = getgroups(HL_SELF_MAX_GROUPS, g);
    if (n < 0) {
        /* EINVAL: more groups than we hold. Anything else (a host with no
         * groups at all, such as Windows under cosmo) reads as none. */
        if (errno == EINVAL) return -1;
        n = 0;
    }
    for (int i = 0; i < n; i++) out->groups[i] = (uint32_t)g[i];
    out->ngroups = (uint32_t)n;
    return 0;
}

const char *hl_cap_self_version(void) { return HL_VERSION; }

/* ── The running executable ──────────────────────────────────────── */

static pthread_mutex_t g_self_mu = PTHREAD_MUTEX_INITIALIZER;
static int      g_self_fd = -1;
static uint64_t g_self_size;
static int      g_self_done;     /* digest cached in g_self_hex */
static char     g_self_hex[65];

/* A descriptor on a regular file, or -1. O_NONBLOCK: a FIFO named as the
 * executable must not hold the open. */
static int open_regular(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int open_self(void)
{
#if defined(__COSMOPOLITAN__)
    /* An APE knows its own path on every host (no /proc on most of them). */
    const char *p = GetProgramExecutableName();
    return (p && *p) ? open_regular(p) : -1;
#elif defined(__linux__)
    /* The link itself, not its target: opening /proc/self/exe reaches the
     * running inode even after the installed file was replaced. */
    return open_regular("/proc/self/exe");
#elif defined(__APPLE__)
    char buf[4096];
    uint32_t sz = (uint32_t)sizeof(buf);
    if (_NSGetExecutablePath(buf, &sz) != 0) return -1;
    char *real = realpath(buf, NULL);
    int fd = open_regular(real ? real : buf);
    free(real);
    return fd;
#else
    return -1;
#endif
}

/* Hold @p fd (taking ownership) - the caller holds g_self_mu. */
static int hold_locked(int fd)
{
    struct stat st;
    if (fd < 0) return -1;
    if (fstat(fd, &st) != 0) { close(fd); return -1; }
    g_self_fd = fd;
    g_self_size = (uint64_t)st.st_size;
    return 0;
}

int hl_cap_self_binary_open(void)
{
    pthread_mutex_lock(&g_self_mu);
    int rc = 0;
    if (g_self_fd < 0 && !g_self_done)
        rc = hold_locked(open_self());
    pthread_mutex_unlock(&g_self_mu);
    return rc;
}

uint64_t hl_cap_self_binary_pending_bytes(void)
{
    pthread_mutex_lock(&g_self_mu);
    uint64_t n = (!g_self_done && g_self_fd >= 0) ? g_self_size : 0;
    pthread_mutex_unlock(&g_self_mu);
    return n;
}

int hl_cap_self_binary_sha256(char out[65])
{
    if (!out) return -1;
    pthread_mutex_lock(&g_self_mu);
    if (!g_self_done && g_self_fd >= 0) {
        HlSha256Ctx ctx;
        hl_cap_crypto_sha256_init(&ctx);
        static unsigned char buf[65536];   /* under g_self_mu */
        off_t off = 0;
        int err = 0;
        for (;;) {
            ssize_t n = pread(g_self_fd, buf, sizeof(buf), off);
            if (n < 0) {
                if (errno == EINTR) continue;
                err = 1;
                break;
            }
            if (n == 0) break;
            if (hl_cap_crypto_sha256_update(&ctx, buf, (size_t)n) != 0) { err = 1; break; }
            off += n;
        }
        uint8_t d[32];
        if (!err && hl_cap_crypto_sha256_final(&ctx, d) == 0) {
            static const char hx[] = "0123456789abcdef";
            for (int i = 0; i < 32; i++) {
                g_self_hex[2 * i]     = hx[d[i] >> 4];
                g_self_hex[2 * i + 1] = hx[d[i] & 15];
            }
            g_self_hex[64] = '\0';
            g_self_done = 1;
        }
        /* One attempt: a read that failed would fail again on the same
         * descriptor, and a held descriptor serves nothing else. */
        close(g_self_fd);
        g_self_fd = -1;
    }
    int rc = g_self_done ? 0 : -1;
    if (rc == 0) memcpy(out, g_self_hex, 65);
    pthread_mutex_unlock(&g_self_mu);
    return rc;
}

void hl_cap_self_binary_reset_for_test(void)
{
    pthread_mutex_lock(&g_self_mu);
    if (g_self_fd >= 0) close(g_self_fd);
    g_self_fd = -1;
    g_self_done = 0;
    g_self_size = 0;
    pthread_mutex_unlock(&g_self_mu);
}

int hl_cap_self_binary_open_path_for_test(const char *path)
{
    pthread_mutex_lock(&g_self_mu);
    if (g_self_fd >= 0) close(g_self_fd);
    g_self_fd = -1;
    g_self_done = 0;
    int rc = path ? hold_locked(open_regular(path)) : -1;
    pthread_mutex_unlock(&g_self_mu);
    return rc;
}
