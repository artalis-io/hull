/*
 * posture.c - the security posture record, its read-back from the kernel and
 * the loader, the receipt and the `hardened` admission (M3;
 * docs/design/security_receipt.md, include/hull/posture.h).
 *
 * Nothing here turns a protection on: it reports. The one decision it makes
 * is hl_posture_admit, a pure function of the table.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
/* dl_iterate_phdr / struct dl_phdr_info (glibc hides them under -std=c11). */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "hull/posture.h"
#include "hull/cap/crypto.h"

#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/resource.h>

#if defined(__linux__) && !defined(__COSMOPOLITAN__)
#define HL_POSTURE_LINUX 1
#include <dirent.h>
#include <elf.h>
#include <link.h>
#endif

#if defined(__APPLE__) && !defined(__COSMOPOLITAN__)
#define HL_POSTURE_MACOS 1
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#endif

#ifndef HL_VERSION
#define HL_VERSION "dev"
#endif

/* ── names, platform ──────────────────────────────────────────────── */

static const char *const NAMES[HL_PM_COUNT] = {
    [HL_PM_SANDBOX_KERNEL]         = "sandbox.kernel",
    [HL_PM_SANDBOX_NET]            = "sandbox.net",
    [HL_PM_SANDBOX_SCOPES]         = "sandbox.scopes",
    [HL_PM_SECCOMP]                = "seccomp",
    [HL_PM_NO_NEW_PRIVS]           = "no_new_privs",
    [HL_PM_DUMPABLE]               = "not_dumpable",
    [HL_PM_CORE_LIMIT]             = "core_limit_zero",
    [HL_PM_MDWE]                   = "mdwe",
    [HL_PM_POLICY_SEALED]          = "policy.sealed",
    [HL_PM_POLICY_MSEAL]           = "policy.mseal",
    [HL_PM_BIN_PIE]                = "binary.pie",
    [HL_PM_BIN_RELRO]              = "binary.relro",
    [HL_PM_BIN_BIND_NOW]           = "binary.bind_now",
    [HL_PM_BIN_NX_STACK]           = "binary.nx_stack",
    [HL_PM_BIN_CET]                = "binary.cet_marking",
    [HL_PM_BIN_BTI]                = "binary.bti_marking",
    [HL_PM_SHSTK_ACTIVE]           = "cet.shstk_active",
    [HL_PM_BTI_ACTIVE]             = "bti.active",
    [HL_PM_VENDOR_HARDENED]        = "vendor.hardened",
    [HL_PM_SIGNATURE]              = "signature",
    [HL_PM_MACOS_HARDENED_RUNTIME] = "macos.hardened_runtime",
};

const char *hl_posture_name(HlPostureId id)
{
    return (id >= 0 && id < HL_PM_COUNT) ? NAMES[id] : "?";
}

HlPosturePlatform hl_posture_platform(void)
{
#if defined(__COSMOPOLITAN__)
    return HL_PP_COSMO;
#elif defined(__linux__) && defined(__x86_64__)
    return HL_PP_LINUX_X86_64;
#elif defined(__linux__) && defined(__aarch64__)
    return HL_PP_LINUX_AARCH64;
#elif defined(__linux__)
    return HL_PP_LINUX_OTHER;
#elif defined(__APPLE__)
    return HL_PP_MACOS;
#else
    return HL_PP_OTHER;
#endif
}

const char *hl_posture_platform_name(HlPosturePlatform p)
{
    switch (p) {
    case HL_PP_LINUX_X86_64:  return "linux-x86_64";
    case HL_PP_LINUX_AARCH64: return "linux-aarch64";
    case HL_PP_LINUX_OTHER:   return "linux";
    case HL_PP_MACOS:         return "darwin";
    case HL_PP_COSMO:         return "cosmo";
    default:                  return "other";
    }
}

/* ── notes (process-wide, set by the runner as things happen) ─────── */

static int g_note_sealed;
static int g_note_signature;   /* 0, 1 = app layer only, 2 = app + platform */

void hl_posture_note_sealed(void)    { g_note_sealed = 1; }
void hl_posture_note_signature(int platform_verified)
{
    g_note_signature = platform_verified ? 2 : 1;
}

/* ── table ────────────────────────────────────────────────────────── */

static signed char tri(int v) { return v < 0 ? -1 : (v ? 1 : 0); }

void hl_posture_set(HlPosture *p, HlPostureId id, int compiled_in,
                    int supported, int activated, const char *detail)
{
    if (!p || id < 0 || id >= HL_PM_COUNT) return;
    p->m[id].compiled_in = tri(compiled_in);
    p->m[id].supported   = tri(supported);
    p->m[id].activated   = tri(activated);
    if (detail)
        snprintf(p->m[id].detail, sizeof p->m[id].detail, "%s", detail);
}

void hl_posture_init(HlPosture *p)
{
    memset(p, 0, sizeof *p);
    for (int i = 0; i < HL_PM_COUNT; i++) {
        p->m[i].compiled_in = -1;
        p->m[i].supported   = -1;
        p->m[i].activated   = -1;
    }
    p->platform  = hl_posture_platform();
    p->fd_status = -1;
    p->fd_smaps  = -1;
    for (int i = 0; i < (int)(sizeof p->fd_tasks / sizeof p->fd_tasks[0]); i++)
        p->fd_tasks[i] = -1;
}

/* ── profile ──────────────────────────────────────────────────────── */

int hl_posture_platform_eligible(HlPosturePlatform plat)
{
    return plat == HL_PP_LINUX_X86_64 || plat == HL_PP_LINUX_AARCH64 ||
           plat == HL_PP_LINUX_OTHER  || plat == HL_PP_MACOS;
}

int hl_posture_applies(HlPosturePlatform plat, HlPostureId id)
{
    int linux_ = plat == HL_PP_LINUX_X86_64 || plat == HL_PP_LINUX_AARCH64 ||
                 plat == HL_PP_LINUX_OTHER;
    switch (id) {
    case HL_PM_SANDBOX_KERNEL: case HL_PM_CORE_LIMIT: case HL_PM_POLICY_SEALED:
    case HL_PM_POLICY_MSEAL:   case HL_PM_BIN_PIE:    case HL_PM_VENDOR_HARDENED:
    case HL_PM_SIGNATURE:
        return 1;
    case HL_PM_MACOS_HARDENED_RUNTIME:
        return plat == HL_PP_MACOS;
    case HL_PM_BIN_CET: case HL_PM_SHSTK_ACTIVE:
        return plat == HL_PP_LINUX_X86_64;
    case HL_PM_BIN_BTI: case HL_PM_BTI_ACTIVE:
        return plat == HL_PP_LINUX_AARCH64;
    default:   /* Landlock, seccomp, prctl, ELF facts */
        return linux_;
    }
}

int hl_posture_required(HlSecurityProfile prof, HlPosturePlatform plat,
                        HlPostureId id)
{
    if (prof != HL_PROFILE_HARDENED || !hl_posture_platform_eligible(plat) ||
        !hl_posture_applies(plat, id))
        return 0;
    if (plat == HL_PP_MACOS) {
        switch (id) {
        case HL_PM_SANDBOX_KERNEL: case HL_PM_CORE_LIMIT:
        case HL_PM_POLICY_SEALED:  case HL_PM_BIN_PIE:
        case HL_PM_VENDOR_HARDENED: case HL_PM_SIGNATURE:
            return 1;
        default:
            return 0;
        }
    }
    /* Linux, version 1. */
    switch (id) {
    case HL_PM_SANDBOX_KERNEL: case HL_PM_SANDBOX_NET: case HL_PM_SANDBOX_SCOPES:
    case HL_PM_SECCOMP:        case HL_PM_NO_NEW_PRIVS:
    case HL_PM_DUMPABLE:       case HL_PM_CORE_LIMIT: case HL_PM_MDWE:
    case HL_PM_POLICY_SEALED:
    case HL_PM_BIN_PIE: case HL_PM_BIN_RELRO: case HL_PM_BIN_BIND_NOW:
    case HL_PM_BIN_NX_STACK:
    case HL_PM_VENDOR_HARDENED: case HL_PM_SIGNATURE:
        return 1;
    case HL_PM_BIN_CET:
        return plat == HL_PP_LINUX_X86_64;
    case HL_PM_BIN_BTI:
        return plat == HL_PP_LINUX_AARCH64;
    default:
        return 0;
    }
}

int hl_posture_admit(const HlPosture *p, HlSecurityProfile prof,
                     HlPostureId *missing, int max, int *nmissing)
{
    int n = 0;
    if (nmissing) *nmissing = 0;
    if (prof == HL_PROFILE_DEFAULT)
        return 1;
    if (!p || !hl_posture_platform_eligible(p->platform))
        return 0;
    for (int i = 0; i < HL_PM_COUNT; i++) {
        if (!hl_posture_required(prof, p->platform, (HlPostureId)i))
            continue;
        /* MDWE: required where the kernel has it. Only a kernel that said
         * so (EINVAL: before 6.3) is excused; unknown is not. */
        if (i == HL_PM_MDWE && p->m[i].supported == 0)
            continue;
        if (p->m[i].activated == 1)
            continue;
        if (missing && n < max)
            missing[n] = (HlPostureId)i;
        n++;
    }
    if (nmissing) *nmissing = n;
    return n == 0;
}

int hl_security_profile_parse(const char *s, HlSecurityProfile *out)
{
    if (!s) return -1;
    if (strcmp(s, "default") == 0)  { *out = HL_PROFILE_DEFAULT;  return 0; }
    if (strcmp(s, "hardened") == 0) { *out = HL_PROFILE_HARDENED; return 0; }
    return -1;
}

const char *hl_security_profile_name(HlSecurityProfile prof)
{
    return prof == HL_PROFILE_HARDENED ? "hardened" : "default";
}

int hl_security_profile_resolve(const char *flag, HlSecurityProfile *out)
{
    *out = HL_PROFILE_DEFAULT;
    const char *v = flag;
    const char *why = "--security-profile";
    if (!v) {
        v = getenv("HULL_SECURITY_PROFILE");
        why = "HULL_SECURITY_PROFILE";
        if (!v || !v[0])
            return 0;
    }
    if (hl_security_profile_parse(v, out) != 0) {
        log_error("[security] %s: unknown profile (expected default or "
                  "hardened)", why);
        return -1;
    }
    return 0;
}

int hl_security_profile_check(HlSecurityProfile prof, int no_sandbox,
                              int allow_degraded, int allow_core_dumps)
{
    if (prof != HL_PROFILE_HARDENED)
        return 0;
    if (!hl_posture_platform_eligible(hl_posture_platform())) {
        log_error("[security] hardened profile: %s builds are not eligible "
                  "(no thread-complete kernel sandbox) - refusing to start",
                  hl_posture_platform_name(hl_posture_platform()));
        return -1;
    }
    const char *bad = no_sandbox ? "--no-sandbox"
                    : allow_degraded ? "--allow-degraded-sandbox"
                    : allow_core_dumps ? "--allow-core-dumps" : NULL;
    if (bad) {
        log_error("[security] hardened profile contradicts %s", bad);
        return -1;
    }
    return 0;
}

int hl_posture_receipt_fd_parse(const char *s, int *out)
{
    char *end = NULL;
    errno = 0;
    long v = s ? strtol(s, &end, 10) : -1;
    if (!s || !*s || errno || !end || *end || v < 0 || v > 65535) {
        log_error("[security] --security-receipt-fd: not a descriptor number");
        return -1;
    }
    int fl = fcntl((int)v, F_GETFL);
    if (fl < 0 || (fl & O_ACCMODE) == O_RDONLY) {
        log_error("[security] --security-receipt-fd %ld: not open for writing", v);
        return -1;
    }
    *out = (int)v;
    return 0;
}

/* ── step 1: binary properties ────────────────────────────────────── */

#ifdef HL_POSTURE_LINUX

#ifndef PT_GNU_PROPERTY
#define PT_GNU_PROPERTY 0x6474e553
#endif
#ifndef NT_GNU_PROPERTY_TYPE_0
#define NT_GNU_PROPERTY_TYPE_0 5
#endif
#define HL_GNU_PROPERTY_AARCH64_FEATURE_1_AND 0xc0000000u
#define HL_GNU_PROPERTY_X86_FEATURE_1_AND     0xc0000002u
#define HL_FEATURE_X86_IBT     0x1u
#define HL_FEATURE_X86_SHSTK   0x2u
#define HL_FEATURE_AARCH64_BTI 0x1u
#define HL_FEATURE_AARCH64_PAC 0x2u

typedef struct {
    int      done;
    int      pie, relro, nx_stack, has_dynamic, bind_now, has_prop;
    uint32_t x86_and, arm_and;
    int      x86_seen, arm_seen;
} ElfFacts;

/* Walk one note area for NT_GNU_PROPERTY_TYPE_0 "GNU" notes. */
static void scan_notes(const unsigned char *a, size_t len, ElfFacts *f)
{
    size_t off = 0;
    while (off + 12 <= len) {
        uint32_t namesz, descsz, type;
        memcpy(&namesz, a + off, 4);
        memcpy(&descsz, a + off + 4, 4);
        memcpy(&type,   a + off + 8, 4);
        size_t name_off = off + 12;
        size_t desc_off = name_off + ((namesz + 3u) & ~3u);
        if (desc_off > len || descsz > len - desc_off) return;
        if (type == NT_GNU_PROPERTY_TYPE_0 && namesz == 4 &&
            memcmp(a + name_off, "GNU", 4) == 0) {
            f->has_prop = 1;
            size_t q = 0;
            /* Properties are 8-byte aligned in ELF64 (4 in ELF32). */
            size_t align = sizeof(void *);
            while (q + 8 <= descsz) {
                uint32_t pt, pdsz;
                memcpy(&pt,   a + desc_off + q, 4);
                memcpy(&pdsz, a + desc_off + q + 4, 4);
                if (pdsz > descsz - q - 8) break;
                if (pdsz >= 4) {
                    uint32_t bits;
                    memcpy(&bits, a + desc_off + q + 8, 4);
                    if (pt == HL_GNU_PROPERTY_X86_FEATURE_1_AND) {
                        f->x86_and = bits; f->x86_seen = 1;
                    } else if (pt == HL_GNU_PROPERTY_AARCH64_FEATURE_1_AND) {
                        f->arm_and = bits; f->arm_seen = 1;
                    }
                }
                q += 8 + ((pdsz + (align - 1)) & ~(align - 1));
            }
        }
        off = desc_off + ((descsz + 3u) & ~3u);
    }
}

static int elf_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    ElfFacts *f = data;
    if (f->done) return 1;
    f->done = 1;   /* the first object is the main program */
    /* A PIE is loaded at a non-zero bias (ET_DYN); ET_EXEC at 0. */
    f->pie = info->dlpi_addr != 0;
    const ElfW(Phdr) *note_pt = NULL, *prop_pt = NULL;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type == PT_GNU_RELRO) f->relro = 1;
        if (ph->p_type == PT_GNU_STACK) f->nx_stack = !(ph->p_flags & PF_X);
        if (ph->p_type == PT_GNU_PROPERTY) prop_pt = ph;
        if (ph->p_type == PT_NOTE && !note_pt) note_pt = ph;
        if (ph->p_type == PT_DYNAMIC) {
            f->has_dynamic = 1;
            const ElfW(Dyn) *d = (const ElfW(Dyn) *)(info->dlpi_addr + ph->p_vaddr);
            for (; d->d_tag != DT_NULL; d++) {
                if (d->d_tag == DT_BIND_NOW) f->bind_now = 1;
#ifdef DT_FLAGS
                if (d->d_tag == DT_FLAGS && (d->d_un.d_val & DF_BIND_NOW)) f->bind_now = 1;
#endif
#ifdef DT_FLAGS_1
                if (d->d_tag == DT_FLAGS_1 && (d->d_un.d_val & DF_1_NOW)) f->bind_now = 1;
#endif
            }
        }
    }
    if (prop_pt)
        scan_notes((const unsigned char *)(info->dlpi_addr + prop_pt->p_vaddr),
                   prop_pt->p_memsz, f);
    if (!f->has_prop) {
        for (int i = 0; i < info->dlpi_phnum; i++) {
            const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
            if (ph->p_type == PT_NOTE)
                scan_notes((const unsigned char *)(info->dlpi_addr + ph->p_vaddr),
                           ph->p_memsz, f);
        }
    }
    return 1;
}

static void binary_linux(HlPosture *p)
{
    ElfFacts f;
    memset(&f, 0, sizeof f);
    dl_iterate_phdr(elf_cb, &f);
    if (!f.done) return;
    hl_posture_set(p, HL_PM_BIN_PIE, f.pie, 1, f.pie, f.pie ? "load bias set" : "ET_EXEC");
    hl_posture_set(p, HL_PM_BIN_RELRO, f.relro, 1, f.relro, NULL);
    /* A binary with no dynamic section binds nothing lazily. */
    int now = f.has_dynamic ? f.bind_now : 1;
    hl_posture_set(p, HL_PM_BIN_BIND_NOW, now, 1, now,
                   f.has_dynamic ? NULL : "static");
    hl_posture_set(p, HL_PM_BIN_NX_STACK, f.nx_stack, 1, f.nx_stack, NULL);
    if (p->platform == HL_PP_LINUX_X86_64) {
        int ibt = f.x86_seen && (f.x86_and & HL_FEATURE_X86_IBT);
        int shs = f.x86_seen && (f.x86_and & HL_FEATURE_X86_SHSTK);
        char d[72];
        if (ibt && shs)
            snprintf(d, sizeof d, "ELF marked: gnu property ibt=1 shstk=1");
        else
            snprintf(d, sizeof d, "ELF not marked: gnu property ibt=%d shstk=%d",
                     ibt, shs);
        hl_posture_set(p, HL_PM_BIN_CET, ibt && shs, 1, ibt && shs, d);
        hl_posture_set(p, HL_PM_BIN_BTI, 0, 0, 0, "x86_64");
    } else if (p->platform == HL_PP_LINUX_AARCH64) {
        int bti = f.arm_seen && (f.arm_and & HL_FEATURE_AARCH64_BTI);
        int pac = f.arm_seen && (f.arm_and & HL_FEATURE_AARCH64_PAC);
        char d[72];
        if (bti)
            snprintf(d, sizeof d, "ELF marked: gnu property bti=1 pac=%d", pac);
        else
            snprintf(d, sizeof d, "ELF not marked: gnu property bti=0 pac=%d", pac);
        hl_posture_set(p, HL_PM_BIN_BTI, bti, 1, bti, d);
        hl_posture_set(p, HL_PM_BIN_CET, 0, 0, 0, "aarch64");
    }
}

#endif /* HL_POSTURE_LINUX */

#ifdef HL_POSTURE_MACOS
/* The Hardened Runtime is CS_RUNTIME (0x10000). CS_HARD (0x100, "don't load
 * invalid pages") is set by `codesign -o hard` alone, without the runtime:
 * measured, an ad-hoc `-o hard` signature reads CS_HARD=1 CS_RUNTIME=0, and
 * `-o runtime` sets both. */
#define HL_POSTURE_CS_OPS_STATUS 0
#define HL_POSTURE_CS_RUNTIME    0x00010000u
extern int csops(int pid, unsigned int ops, void *useraddr, size_t usersize);
#endif

int hl_posture_macos_hardened_runtime(void)
{
#ifdef HL_POSTURE_MACOS
    uint32_t cs = 0;
    if (csops(0, HL_POSTURE_CS_OPS_STATUS, &cs, sizeof cs) != 0)
        return -1;
    return (cs & HL_POSTURE_CS_RUNTIME) != 0;
#else
    return 0;
#endif
}

#ifdef HL_POSTURE_MACOS

static void binary_macos(HlPosture *p)
{
    const struct mach_header *h = _dyld_get_image_header(0);
    if (h) {
        int pie = (h->flags & MH_PIE) != 0;
        hl_posture_set(p, HL_PM_BIN_PIE, pie, 1, pie, "MH_PIE");
    }
    int hr = hl_posture_macos_hardened_runtime();
    if (hr >= 0)
        hl_posture_set(p, HL_PM_MACOS_HARDENED_RUNTIME, hr, 1, hr,
                       hr ? "CS_RUNTIME" : "not signed with the runtime option (M6)");
}
#endif

/* ── step 1 / step 2 ──────────────────────────────────────────────── */

static int hash_self(HlPosture *p)
{
    char path[4096];
#if defined(HL_POSTURE_LINUX)
    snprintf(path, sizeof path, "/proc/self/exe");
#elif defined(HL_POSTURE_MACOS)
    uint32_t sz = sizeof path;
    if (_NSGetExecutablePath(path, &sz) != 0) return -1;
#else
    return -1;
#endif
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    HlSha256Ctx ctx;
    hl_cap_crypto_sha256_init(&ctx);
    unsigned char *buf = malloc(65536);
    if (!buf) { close(fd); return -1; }
    int rc = 0;
    for (;;) {
        ssize_t n = read(fd, buf, 65536);
        if (n < 0) { if (errno == EINTR) continue; rc = -1; break; }
        if (n == 0) break;
        if (hl_cap_crypto_sha256_update(&ctx, buf, (size_t)n) != 0) { rc = -1; break; }
    }
    free(buf);
    close(fd);
    uint8_t out[32];
    if (rc != 0 || hl_cap_crypto_sha256_final(&ctx, out) != 0) return -1;
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        p->binary_sha256[2 * i]     = hx[out[i] >> 4];
        p->binary_sha256[2 * i + 1] = hx[out[i] & 15];
    }
    p->binary_sha256[64] = '\0';
    return 0;
}

void hl_posture_prepare(HlPosture *p, int in_process, int want_hash)
{
    p->in_process = in_process;
#ifdef HL_VENDOR_HARDENED
    hl_posture_set(p, HL_PM_VENDOR_HARDENED, 1, 1, 1, "build: VENDOR_HARDEN");
#else
    hl_posture_set(p, HL_PM_VENDOR_HARDENED, 0, 1, 0, "build: not hardened");
#endif
    hl_posture_set(p, HL_PM_POLICY_MSEAL, 0, -1, 0, "not implemented (M4)");
#ifdef HL_POSTURE_LINUX
    binary_linux(p);
#endif
#ifdef HL_POSTURE_MACOS
    binary_macos(p);
#endif
    if (want_hash && hash_self(p) != 0)
        log_warn("[security] could not hash the running executable");
    if (!in_process)
        return;

    struct rlimit rl;
    if (getrlimit(RLIMIT_CORE, &rl) == 0) {
        int zero = rl.rlim_cur == 0 && rl.rlim_max == 0;
        hl_posture_set(p, HL_PM_CORE_LIMIT, 1, 1, zero,
                       zero ? NULL : "core files allowed (--allow-core-dumps?)");
    }
#ifdef HL_POSTURE_LINUX
    /* No prctl here: phase 1's filter refuses the reads. Dumpable is read
     * back by hl_sandbox_no_core_dumps, MDWE by phase 2. */
    p->fd_status = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
    if (p->platform == HL_PP_LINUX_AARCH64)
        p->fd_smaps = open("/proc/self/smaps", O_RDONLY | O_CLOEXEC);
    DIR *dir = opendir("/proc/self/task");
    if (dir) {
        struct dirent *e;
        int cap = (int)(sizeof p->fd_tasks / sizeof p->fd_tasks[0]);
        while ((e = readdir(dir)) != NULL) {
            if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
            if (p->ntasks >= cap) { p->tasks_truncated = 1; break; }
            char path[sizeof "/proc/self/task//status" + sizeof e->d_name];
            snprintf(path, sizeof path, "/proc/self/task/%s/status", e->d_name);
            int fd = open(path, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) p->fd_tasks[p->ntasks++] = fd;
        }
        closedir(dir);
    }
#endif
}

void hl_posture_release(HlPosture *p)
{
    if (p->fd_status >= 0) { close(p->fd_status); p->fd_status = -1; }
    if (p->fd_smaps >= 0)  { close(p->fd_smaps);  p->fd_smaps = -1; }
    for (int i = 0; i < p->ntasks; i++)
        if (p->fd_tasks[i] >= 0) { close(p->fd_tasks[i]); p->fd_tasks[i] = -1; }
    p->ntasks = 0;
}

#ifdef HL_POSTURE_LINUX
/* pread the whole of a /proc file into @p buf (NUL-terminated). */
static ssize_t read_all(int fd, char *buf, size_t cap)
{
    size_t got = 0;
    while (got + 1 < cap) {
        ssize_t n = pread(fd, buf + got, cap - 1 - got, (off_t)got);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) break;
        got += (size_t)n;
    }
    buf[got] = '\0';
    return (ssize_t)got;
}

/* The value after "Key:" on its own line, or NULL. */
static const char *status_field(const char *s, const char *key)
{
    size_t kl = strlen(key);
    const char *line = s;
    while (line && *line) {
        if (strncmp(line, key, kl) == 0 && line[kl] == ':') {
            const char *v = line + kl + 1;
            while (*v == ' ' || *v == '\t') v++;
            return v;
        }
        line = strchr(line, '\n');
        if (line) line++;
    }
    return NULL;
}

static long status_long(const char *s, const char *key, long dflt)
{
    const char *v = status_field(s, key);
    if (!v) return dflt;
    char *end;
    long x = strtol(v, &end, 10);
    return end == v ? dflt : x;
}

/* 1 when the mapping holding @p addr carries VmFlags "bt". */
static int smaps_bti(int fd, uintptr_t addr)
{
    size_t cap = 1u << 20;
    char *buf = malloc(cap);
    if (!buf) return -1;
    ssize_t n = read_all(fd, buf, cap);
    int found = -1;
    if (n > 0) {
        int in = 0;
        for (char *line = buf; line && *line; ) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = '\0';
            unsigned long lo, hi;
            if (sscanf(line, "%lx-%lx ", &lo, &hi) == 2 && strchr(line, '-') &&
                line[0] != 'V') {
                in = addr >= lo && addr < hi;
            } else if (in && strncmp(line, "VmFlags:", 8) == 0) {
                found = strstr(line, " bt") != NULL;
                break;
            }
            line = nl ? nl + 1 : NULL;
        }
    }
    free(buf);
    return found;
}
#endif

void hl_posture_observe(HlPosture *p)
{
    if (p->in_process) {
        hl_posture_set(p, HL_PM_POLICY_SEALED, 1, 1, g_note_sealed,
                       g_note_sealed ? "manifest arena read-only" : "not sealed");
        hl_posture_set(p, HL_PM_SIGNATURE, 1, 1, g_note_signature == 2,
                       g_note_signature == 2 ? "app and platform verified"
                       : g_note_signature == 1
                           ? "app only (--no-verify-platform)"
                           : "not verified (--verify-sig)");
    }
#ifdef HL_POSTURE_LINUX
    char buf[8192];
    if (p->fd_status >= 0 && read_all(p->fd_status, buf, sizeof buf) > 0) {
        long nnp = status_long(buf, "NoNewPrivs", -1);
        if (nnp >= 0) hl_posture_set(p, HL_PM_NO_NEW_PRIVS, 1, 1, nnp == 1, NULL);
        long mode = status_long(buf, "Seccomp", -1);
        long nf   = status_long(buf, "Seccomp_filters", -1);
        /* The claim covers exactly the threads checked: every thread step 1
         * opened that is still alive, each read now. A thread that exited
         * since reads ESRCH / empty and runs nothing. The kernel's own count
         * (Threads:, read now) must equal the live checked ones: a thread
         * started after step 1 - between it and phase 2, or after - has no
         * status file here, so it would make the claim unverified rather
         * than silently left out. (Admission runs before the runner releases
         * the watchdog and the pool, so no legitimate thread starts in
         * between.) */
        long nthreads = status_long(buf, "Threads", -1);
        int checked = 0, all = mode == 2 && !p->tasks_truncated;
        char tb[8192];
        for (int i = 0; i < p->ntasks; i++) {
            if (read_all(p->fd_tasks[i], tb, sizeof tb) <= 0)
                continue;
            checked++;
            if (status_long(tb, "Seccomp", -1) != 2 ||
                (nf >= 0 && status_long(tb, "Seccomp_filters", -1) != nf))
                all = 0;
        }
        int unseen = nthreads < 0 || nthreads != checked;
        if (unseen) all = 0;
        if (mode >= 0) {
            char d[72];
            snprintf(d, sizeof d, "mode %ld, %ld filters, %d of %ld threads checked%s",
                     mode, nf, checked, nthreads,
                     p->tasks_truncated ? " (truncated)"
                     : unseen ? " (UNSEEN threads)" : "");
            hl_posture_set(p, HL_PM_SECCOMP, 1, 1, all, d);
        }
        const char *xf = status_field(buf, "x86_Thread_features");
        if (xf) {
            int on = 0;
            const char *eol = strchr(xf, '\n');
            size_t l = eol ? (size_t)(eol - xf) : strlen(xf);
            for (size_t i = 0; i + 5 <= l; i++)
                if (memcmp(xf + i, "shstk", 5) == 0) { on = 1; break; }
            hl_posture_set(p, HL_PM_SHSTK_ACTIVE,
                           p->m[HL_PM_BIN_CET].activated, 1, on,
                           on ? NULL : "libc did not enable it");
        } else if (p->platform == HL_PP_LINUX_X86_64) {
            hl_posture_set(p, HL_PM_SHSTK_ACTIVE, p->m[HL_PM_BIN_CET].activated,
                           0, 0, "kernel reports no x86 thread features");
        }
    }
    if (p->fd_smaps >= 0) {
        int bt = smaps_bti(p->fd_smaps, (uintptr_t)&hl_posture_observe);
        if (bt >= 0)
            hl_posture_set(p, HL_PM_BTI_ACTIVE, p->m[HL_PM_BIN_BTI].activated,
                           -1, bt, bt ? "text mapped PROT_BTI" : "no bt VmFlag");
    }
#endif
    hl_posture_release(p);
}

/* ── receipt, log ─────────────────────────────────────────────────── */

typedef struct { char *b; size_t cap, len; int over; } Out;

static void out_put(Out *o, const char *s, size_t n)
{
    if (o->over || o->len + n >= o->cap) { o->over = 1; return; }
    memcpy(o->b + o->len, s, n);
    o->len += n;
    o->b[o->len] = '\0';
}

static void out_s(Out *o, const char *s) { out_put(o, s, strlen(s)); }

static void out_json_str(Out *o, const char *s)
{
    out_s(o, "\"");
    for (const unsigned char *c = (const unsigned char *)s; *c; c++) {
        if (*c == '"' || *c == '\\') {
            char e[2] = { '\\', (char)*c };
            out_put(o, e, 2);
        } else if (*c < 0x20 || *c >= 0x7f) {
            char e[8];
            snprintf(e, sizeof e, "\\u%04x", *c);
            out_s(o, e);
        } else {
            out_put(o, (const char *)c, 1);
        }
    }
    out_s(o, "\"");
}

static const char *tri_json(signed char v)
{
    return v < 0 ? "null" : (v ? "true" : "false");
}

int hl_posture_json(const HlPosture *p, HlSecurityProfile prof,
                    char *buf, size_t cap)
{
    if (!buf || cap == 0) return -1;
    Out o = { buf, cap, 0, 0 };
    buf[0] = '\0';
    HlPostureId miss[HL_PM_COUNT];
    int nmiss = 0;
    /* meets_required reports `hardened` even under the default profile:
     * the consumer reads whether this process WOULD pass. */
    int meets = hl_posture_admit(p, HL_PROFILE_HARDENED, miss, HL_PM_COUNT, &nmiss);
    char tmp[64];

    out_s(&o, "{\"receipt\":");
    snprintf(tmp, sizeof tmp, "%d", HL_POSTURE_RECEIPT_VERSION);
    out_s(&o, tmp);
    out_s(&o, ",\"subject\":{\"hull\":");
    out_json_str(&o, HL_VERSION);
    out_s(&o, ",\"platform\":");
    out_json_str(&o, hl_posture_platform_name(p->platform));
    out_s(&o, ",\"in_process\":");
    out_s(&o, p->in_process ? "true" : "false");
    out_s(&o, ",\"binary_sha256\":");
    if (p->binary_sha256[0]) out_json_str(&o, p->binary_sha256);
    else out_s(&o, "null");
    out_s(&o, "},\"profile\":{\"name\":");
    out_json_str(&o, hl_security_profile_name(prof));
    out_s(&o, ",\"evaluated\":\"hardened\",\"version\":");
    snprintf(tmp, sizeof tmp, "%d", HL_PROFILE_HARDENED_VERSION);
    out_s(&o, tmp);
    out_s(&o, ",\"eligible\":");
    out_s(&o, hl_posture_platform_eligible(p->platform) ? "true" : "false");
    out_s(&o, ",\"meets_required\":");
    out_s(&o, meets ? "true" : "false");
    out_s(&o, ",\"missing\":[");
    for (int i = 0; i < nmiss && i < HL_PM_COUNT; i++) {
        if (i) out_s(&o, ",");
        out_json_str(&o, hl_posture_name(miss[i]));
    }
    out_s(&o, "]},\"mechanisms\":[");
    for (int i = 0; i < HL_PM_COUNT; i++) {
        const HlPostureMech *m = &p->m[i];
        if (i) out_s(&o, ",");
        out_s(&o, "{\"name\":");
        out_json_str(&o, NAMES[i]);
        out_s(&o, ",\"compiled_in\":");  out_s(&o, tri_json(m->compiled_in));
        out_s(&o, ",\"supported\":");    out_s(&o, tri_json(m->supported));
        out_s(&o, ",\"activated\":");    out_s(&o, tri_json(m->activated));
        out_s(&o, ",\"applies\":");
        out_s(&o, hl_posture_applies(p->platform, (HlPostureId)i) ? "true" : "false");
        out_s(&o, ",\"required\":");
        out_s(&o, hl_posture_required(HL_PROFILE_HARDENED, p->platform,
                                      (HlPostureId)i) ? "true" : "false");
        out_s(&o, ",\"detail\":");
        out_json_str(&o, m->detail);
        out_s(&o, "}");
    }
    out_s(&o, "]}");
    return o.over ? -1 : (int)o.len;
}

void hl_posture_log(const HlPosture *p, HlSecurityProfile prof)
{
    char on[512] = "", off[512] = "", unk[512] = "", miss_s[512] = "";
    Out a = { on, sizeof on, 0, 0 }, b = { off, sizeof off, 0, 0 },
        c = { unk, sizeof unk, 0, 0 }, d = { miss_s, sizeof miss_s, 0, 0 };
    for (int i = 0; i < HL_PM_COUNT; i++) {
        if (!hl_posture_applies(p->platform, (HlPostureId)i))
            continue;
        Out *t = p->m[i].activated == 1 ? &a : p->m[i].activated == 0 ? &b : &c;
        if (t->len) out_s(t, " ");
        out_s(t, NAMES[i]);
    }
    HlPostureId miss[HL_PM_COUNT];
    int nmiss = 0;
    int meets = hl_posture_admit(p, HL_PROFILE_HARDENED, miss, HL_PM_COUNT, &nmiss);
    for (int i = 0; i < nmiss && i < HL_PM_COUNT; i++) {
        if (d.len) out_s(&d, " ");
        out_s(&d, NAMES[miss[i]]);
    }
    const char *verdict = !hl_posture_platform_eligible(p->platform)
                              ? "not eligible on this platform"
                              : meets ? "met" : miss_s;
    log_info("[security] profile=%s; on: %s; off: %s; unknown: %s; "
             "hardened v%d: %s", hl_security_profile_name(prof),
             on[0] ? on : "-", off[0] ? off : "-", unk[0] ? unk : "-",
             HL_PROFILE_HARDENED_VERSION, verdict);
}

int hl_posture_write_fd(const HlPosture *p, HlSecurityProfile prof, int fd)
{
    char buf[8192];
    int n = hl_posture_json(p, prof, buf, sizeof buf - 1);
    if (n < 0) return -1;
    buf[n++] = '\n';
    size_t off = 0;
    while (off < (size_t)n) {
        ssize_t w = write(fd, buf + off, (size_t)n - off);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        off += (size_t)w;
    }
    return 0;
}

int hl_posture_admit_or_refuse(HlPosture *p, HlSecurityProfile prof,
                               int receipt_fd)
{
    hl_posture_observe(p);
    hl_posture_log(p, prof);
    if (receipt_fd >= 0 && hl_posture_write_fd(p, prof, receipt_fd) != 0) {
        log_error("[security] could not write the receipt to descriptor %d",
                  receipt_fd);
        return -1;
    }
    HlPostureId miss[HL_PM_COUNT];
    int nmiss = 0;
    if (hl_posture_admit(p, prof, miss, HL_PM_COUNT, &nmiss))
        return 0;
    if (!hl_posture_platform_eligible(p->platform)) {
        log_error("[security] hardened profile: %s builds are not eligible "
                  "- refusing to start", hl_posture_platform_name(p->platform));
        return -1;
    }
    for (int i = 0; i < nmiss && i < HL_PM_COUNT; i++)
        log_error("[security] hardened profile: %s not in effect (%s)",
                  NAMES[miss[i]], p->m[miss[i]].detail[0]
                                      ? p->m[miss[i]].detail : "not observed");
    log_error("[security] hardened profile v%d: %d required mechanism%s not "
              "in effect - refusing to start", HL_PROFILE_HARDENED_VERSION,
              nmiss, nmiss == 1 ? "" : "s");
    return -1;
}
