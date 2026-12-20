/*
 * test_posture.c - the security posture (M3; include/hull/posture.h):
 * the pure admission of the `hardened` profile on synthetic tables, the
 * receipt's shape, profile parsing, and - on Linux - that what the posture
 * reads back is what the kernel enforces: seccomp counts only when EVERY
 * thread carries the filter.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "utest.h"
#include "hull/posture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__linux__) && !defined(__COSMOPOLITAN__)
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#endif

/* A table where every mechanism is in effect. */
static void all_on(HlPosture *p, HlPosturePlatform plat)
{
    hl_posture_init(p);
    p->platform = plat;
    for (int i = 0; i < HL_PM_COUNT; i++)
        hl_posture_set(p, (HlPostureId)i, 1, 1, 1, "x");
}

static int is_missing(const HlPostureId *m, int n, HlPostureId id)
{
    for (int i = 0; i < n; i++)
        if (m[i] == id) return 1;
    return 0;
}

UTEST(posture, default_profile_always_admits)
{
    HlPosture p;
    hl_posture_init(&p);   /* everything unknown */
    int n = -1;
    ASSERT_EQ(hl_posture_admit(&p, HL_PROFILE_DEFAULT, NULL, 0, &n), 1);
    ASSERT_EQ(n, 0);
}

UTEST(posture, hardened_admits_a_full_table)
{
    HlPosturePlatform plats[] = { HL_PP_LINUX_X86_64, HL_PP_LINUX_AARCH64,
                                  HL_PP_LINUX_OTHER, HL_PP_MACOS };
    for (size_t k = 0; k < sizeof plats / sizeof plats[0]; k++) {
        HlPosture p;
        all_on(&p, plats[k]);
        int n = -1;
        ASSERT_EQ(hl_posture_admit(&p, HL_PROFILE_HARDENED, NULL, 0, &n), 1);
        ASSERT_EQ(n, 0);
    }
}

UTEST(posture, hardened_refuses_each_required_mechanism)
{
    HlPosturePlatform plats[] = { HL_PP_LINUX_X86_64, HL_PP_LINUX_AARCH64,
                                  HL_PP_MACOS };
    for (size_t k = 0; k < sizeof plats / sizeof plats[0]; k++) {
        for (int i = 0; i < HL_PM_COUNT; i++) {
            HlPosture p;
            all_on(&p, plats[k]);
            /* off, and the kernel says it has it */
            hl_posture_set(&p, (HlPostureId)i, 1, 1, 0, "off");
            HlPostureId m[HL_PM_COUNT];
            int n = 0;
            int ok = hl_posture_admit(&p, HL_PROFILE_HARDENED, m, HL_PM_COUNT, &n);
            int req = hl_posture_required(HL_PROFILE_HARDENED, plats[k],
                                          (HlPostureId)i);
            ASSERT_EQ(ok, !req);
            ASSERT_EQ(n, req ? 1 : 0);
            if (req) ASSERT_EQ((int)m[0], i);
            /* unknown is refused like off: activation must be observed */
            hl_posture_set(&p, (HlPostureId)i, 1, 1, -1, "unknown");
            ASSERT_EQ(hl_posture_admit(&p, HL_PROFILE_HARDENED, NULL, 0, &n), !req);
        }
    }
}

UTEST(posture, hardened_v1_requirement_set)
{
    /* The set the design names for version 1 (docs/design/security_receipt.md).
     * A change here is a profile version bump. */
    ASSERT_EQ(HL_PROFILE_HARDENED_VERSION, 1);
    HlPostureId lx[] = { HL_PM_SANDBOX_KERNEL, HL_PM_SANDBOX_NET,
        HL_PM_SANDBOX_SCOPES, HL_PM_SECCOMP, HL_PM_NO_NEW_PRIVS, HL_PM_DUMPABLE,
        HL_PM_CORE_LIMIT, HL_PM_MDWE, HL_PM_POLICY_SEALED, HL_PM_BIN_PIE,
        HL_PM_BIN_RELRO, HL_PM_BIN_BIND_NOW, HL_PM_BIN_NX_STACK, HL_PM_BIN_CET,
        HL_PM_VENDOR_HARDENED, HL_PM_SIGNATURE };
    int want[HL_PM_COUNT] = { 0 };
    for (size_t i = 0; i < sizeof lx / sizeof lx[0]; i++) want[lx[i]] = 1;
    for (int i = 0; i < HL_PM_COUNT; i++)
        EXPECT_EQ(hl_posture_required(HL_PROFILE_HARDENED, HL_PP_LINUX_X86_64,
                                      (HlPostureId)i), want[i]);
    /* Not required in v1: mseal (M4), the Hardened Runtime (M6), the
     * shadow-stack / BTI activation (needs the libc). */
    ASSERT_EQ(hl_posture_required(HL_PROFILE_HARDENED, HL_PP_LINUX_X86_64, HL_PM_POLICY_MSEAL), 0);
    ASSERT_EQ(hl_posture_required(HL_PROFILE_HARDENED, HL_PP_LINUX_X86_64, HL_PM_SHSTK_ACTIVE), 0);
    ASSERT_EQ(hl_posture_required(HL_PROFILE_HARDENED, HL_PP_MACOS, HL_PM_MACOS_HARDENED_RUNTIME), 0);
    /* aarch64 swaps CET for BTI; seccomp is never asked of macOS. */
    ASSERT_EQ(hl_posture_required(HL_PROFILE_HARDENED, HL_PP_LINUX_AARCH64, HL_PM_BIN_BTI), 1);
    ASSERT_EQ(hl_posture_required(HL_PROFILE_HARDENED, HL_PP_LINUX_AARCH64, HL_PM_BIN_CET), 0);
    ASSERT_EQ(hl_posture_required(HL_PROFILE_HARDENED, HL_PP_MACOS, HL_PM_SECCOMP), 0);
}

UTEST(posture, required_implies_applies)
{
    for (int plat = 0; plat <= HL_PP_OTHER; plat++)
        for (int i = 0; i < HL_PM_COUNT; i++)
            if (hl_posture_required(HL_PROFILE_HARDENED, (HlPosturePlatform)plat,
                                    (HlPostureId)i))
                ASSERT_TRUE(hl_posture_applies((HlPosturePlatform)plat, (HlPostureId)i));
}

UTEST(posture, mdwe_excused_only_when_the_kernel_lacks_it)
{
    HlPosture p;
    all_on(&p, HL_PP_LINUX_X86_64);
    hl_posture_set(&p, HL_PM_MDWE, 1, 0, 0, "kernel < 6.3");
    int n = -1;
    ASSERT_EQ(hl_posture_admit(&p, HL_PROFILE_HARDENED, NULL, 0, &n), 1);
    /* unknown support is not an excuse */
    hl_posture_set(&p, HL_PM_MDWE, 1, -1, 0, "?");
    ASSERT_EQ(hl_posture_admit(&p, HL_PROFILE_HARDENED, NULL, 0, &n), 0);
    ASSERT_EQ(n, 1);
}

UTEST(posture, ineligible_platforms_never_admit_hardened)
{
    HlPosture p;
    all_on(&p, HL_PP_COSMO);
    int n = -1;
    ASSERT_EQ(hl_posture_admit(&p, HL_PROFILE_HARDENED, NULL, 0, &n), 0);
    ASSERT_EQ(n, 0);
    all_on(&p, HL_PP_OTHER);
    ASSERT_EQ(hl_posture_admit(&p, HL_PROFILE_HARDENED, NULL, 0, &n), 0);
    ASSERT_EQ(hl_posture_admit(&p, HL_PROFILE_DEFAULT, NULL, 0, &n), 1);
}

UTEST(posture, missing_list_is_bounded)
{
    HlPosture p;
    hl_posture_init(&p);
    p.platform = HL_PP_LINUX_X86_64;   /* everything unknown */
    HlPostureId m[2];
    int n = 0;
    ASSERT_EQ(hl_posture_admit(&p, HL_PROFILE_HARDENED, m, 2, &n), 0);
    ASSERT_GT(n, 2);   /* counted in full, written up to max */
    ASSERT_TRUE(is_missing(m, 2, HL_PM_SANDBOX_KERNEL));
}

UTEST(posture, profile_parse_and_env)
{
    HlSecurityProfile prof;
    ASSERT_EQ(hl_security_profile_parse("hardened", &prof), 0);
    ASSERT_EQ((int)prof, (int)HL_PROFILE_HARDENED);
    ASSERT_EQ(hl_security_profile_parse("default", &prof), 0);
    ASSERT_EQ(hl_security_profile_parse("Hardened", &prof), -1);
    ASSERT_EQ(hl_security_profile_parse("", &prof), -1);
    ASSERT_EQ(hl_security_profile_parse(NULL, &prof), -1);

    unsetenv("HULL_SECURITY_PROFILE");
    ASSERT_EQ(hl_security_profile_resolve(NULL, &prof), 0);
    ASSERT_EQ((int)prof, (int)HL_PROFILE_DEFAULT);
    setenv("HULL_SECURITY_PROFILE", "hardened", 1);
    ASSERT_EQ(hl_security_profile_resolve(NULL, &prof), 0);
    ASSERT_EQ((int)prof, (int)HL_PROFILE_HARDENED);
    /* the flag wins over the environment */
    ASSERT_EQ(hl_security_profile_resolve("default", &prof), 0);
    ASSERT_EQ((int)prof, (int)HL_PROFILE_DEFAULT);
    setenv("HULL_SECURITY_PROFILE", "strict", 1);
    ASSERT_EQ(hl_security_profile_resolve(NULL, &prof), -1);
    unsetenv("HULL_SECURITY_PROFILE");
}

UTEST(posture, profile_check_contradictions)
{
    ASSERT_EQ(hl_security_profile_check(HL_PROFILE_DEFAULT, 1, 1, 1), 0);
    if (!hl_posture_platform_eligible(hl_posture_platform())) {
        ASSERT_EQ(hl_security_profile_check(HL_PROFILE_HARDENED, 0, 0, 0), -1);
        return;
    }
    ASSERT_EQ(hl_security_profile_check(HL_PROFILE_HARDENED, 0, 0, 0), 0);
    ASSERT_EQ(hl_security_profile_check(HL_PROFILE_HARDENED, 1, 0, 0), -1);
    ASSERT_EQ(hl_security_profile_check(HL_PROFILE_HARDENED, 0, 1, 0), -1);
    ASSERT_EQ(hl_security_profile_check(HL_PROFILE_HARDENED, 0, 0, 1), -1);
}

UTEST(posture, receipt_fd_parse)
{
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    char buf[16];
    int out = -1;
    snprintf(buf, sizeof buf, "%d", fds[1]);
    ASSERT_EQ(hl_posture_receipt_fd_parse(buf, &out), 0);
    ASSERT_EQ(out, fds[1]);
    snprintf(buf, sizeof buf, "%d", fds[0]);   /* read end */
    ASSERT_EQ(hl_posture_receipt_fd_parse(buf, &out), -1);
    ASSERT_EQ(hl_posture_receipt_fd_parse("12x", &out), -1);
    ASSERT_EQ(hl_posture_receipt_fd_parse("-1", &out), -1);
    ASSERT_EQ(hl_posture_receipt_fd_parse("", &out), -1);
    ASSERT_EQ(hl_posture_receipt_fd_parse("999", &out), -1);   /* not open */
    close(fds[0]);
    close(fds[1]);
}

UTEST(posture, receipt_shape)
{
    HlPosture p;
    all_on(&p, HL_PP_LINUX_X86_64);
    hl_posture_set(&p, HL_PM_SIGNATURE, 1, 1, 0, "quote\" back\\ ctl\x01");
    char buf[8192];
    int n = hl_posture_json(&p, HL_PROFILE_DEFAULT, buf, sizeof buf);
    ASSERT_GT(n, 0);
    ASSERT_EQ((size_t)n, strlen(buf));
    ASSERT_EQ(buf[0], '{');
    ASSERT_EQ(buf[n - 1], '}');
    ASSERT_TRUE(strstr(buf, "\"receipt\":1") != NULL);
    ASSERT_TRUE(strstr(buf, "\"name\":\"default\"") != NULL);
    ASSERT_TRUE(strstr(buf, "\"meets_required\":false") != NULL);
    ASSERT_TRUE(strstr(buf, "\"missing\":[\"signature\"]") != NULL);
    ASSERT_TRUE(strstr(buf, "\"binary_sha256\":null") != NULL);
    /* detail escaped: quote, backslash, control */
    ASSERT_TRUE(strstr(buf, "quote\\\" back\\\\ ctl\\u0001") != NULL);
    /* every mechanism listed once */
    for (int i = 0; i < HL_PM_COUNT; i++) {
        char key[64];
        snprintf(key, sizeof key, "\"name\":\"%s\"", hl_posture_name((HlPostureId)i));
        const char *a = strstr(buf, key);
        ASSERT_TRUE(a != NULL);
        ASSERT_TRUE(strstr(a + 1, key) == NULL);
    }
    /* too small a buffer is an error, never a truncated document */
    ASSERT_EQ(hl_posture_json(&p, HL_PROFILE_DEFAULT, buf, 64), -1);
}

#if defined(__linux__) && !defined(__COSMOPOLITAN__)

static void *idle_thread(void *arg)
{
    int *stop = arg;
    while (!__atomic_load_n(stop, __ATOMIC_ACQUIRE))
        usleep(1000);
    return NULL;
}

/* In a child: start a second thread - before step 1 (it opens both threads'
 * status files) or, with @p late, after it, in the window before the sandbox -
 * install an allow-all seccomp filter with or without TSYNC, observe.
 * Exit 10 + activated. */
static int seccomp_child(int tsync, int late)
{
    int stop = 0;
    pthread_t t;
    if (!late && pthread_create(&t, NULL, idle_thread, &stop) != 0) return 1;
    HlPosture p;
    hl_posture_init(&p);
    hl_posture_prepare(&p, 1, 0);
    if (late && pthread_create(&t, NULL, idle_thread, &stop) != 0) return 1;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return 2;
    struct sock_filter f[] = { BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW) };
    struct sock_fprog prog = { 1, f };
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
                tsync ? SECCOMP_FILTER_FLAG_TSYNC : 0, &prog) != 0)
        return 3;
    hl_posture_observe(&p);
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    pthread_join(t, NULL);
    if (p.m[HL_PM_NO_NEW_PRIVS].activated != 1) return 4;
    /* The claim names the set it checked. */
    if (late && !strstr(p.m[HL_PM_SECCOMP].detail, "1 of 2 threads checked")) return 5;
    if (!late && !strstr(p.m[HL_PM_SECCOMP].detail, "2 of 2 threads checked")) return 6;
    return 10 + p.m[HL_PM_SECCOMP].activated;
}

static int run_child(int tsync, int late)
{
    pid_t pid = fork();
    if (pid == 0) _exit(seccomp_child(tsync, late));
    int st = 0;
    if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

UTEST(posture, seccomp_counts_only_when_every_thread_has_it)
{
    /* Without TSYNC the second thread has no filter: not activated. */
    ASSERT_EQ(run_child(0, 0), 10);
    /* With TSYNC both do. */
    ASSERT_EQ(run_child(1, 0), 11);
}

UTEST(posture, seccomp_unverified_when_a_thread_starts_after_step_1)
{
    /* A thread started between step 1 and the sandbox gets the TSYNC filter,
     * but step 1 never saw it: the claim must not cover a thread it did not
     * check, so it reads not activated ("1 of 2 threads checked"). */
    ASSERT_EQ(run_child(1, 1), 10);
}

UTEST(posture, binary_facts_of_the_test_binary)
{
    HlPosture p;
    hl_posture_init(&p);
    hl_posture_prepare(&p, 0, 1);
    hl_posture_observe(&p);
    /* Built with -fPIE + -pie and full RELRO on Linux (Makefile). */
    ASSERT_EQ(p.m[HL_PM_BIN_PIE].activated, 1);
    ASSERT_EQ(p.m[HL_PM_BIN_NX_STACK].activated, 1);
    ASSERT_EQ(strlen(p.binary_sha256), (size_t)64);
    /* not in_process: the process entries stay unknown */
    ASSERT_EQ(p.m[HL_PM_SECCOMP].activated, -1);
    ASSERT_EQ(p.fd_status, -1);
}

#endif

#if defined(__APPLE__) && !defined(__COSMOPOLITAN__)
#include <mach-o/dyld.h>
#include <sys/wait.h>

#if defined(__has_feature)
# if __has_feature(address_sanitizer)
#  define HL_TEST_POSTURE_ASAN 1
# endif
#endif
#if defined(__SANITIZE_ADDRESS__)
# define HL_TEST_POSTURE_ASAN 1
#endif

/* Run a copy of this test binary re-signed with `codesign -o <opt>` in its
 * print mode; return the predicate it printed, or -2. */
static int hr_under(const char *opt)
{
    char self[4096];
    uint32_t sz = sizeof self;
    if (_NSGetExecutablePath(self, &sz) != 0) return -2;
    char copy[] = "/tmp/hull_test_posture_hr_XXXXXX";
    int fd = mkstemp(copy);
    if (fd < 0) return -2;
    close(fd);
    unlink(copy);   /* cp onto mkstemp's 0600 file would keep it unexecutable */
    char cmd[8192];
#ifdef HL_TEST_POSTURE_ASAN
    /* A hardened ad hoc-signed executable cannot load Homebrew's ASan
     * dylib: dyld rejects the different signing team. Allow that dylib on
     * this temporary test copy while keeping CS_RUNTIME and the predicate
     * under test intact. The hard-only and plain negative controls use the
     * same entitlement and still must report false. No production binary or
     * trust store is changed. */
    char ent[] = "/tmp/hull_test_posture_ent_XXXXXX";
    int efd = mkstemp(ent);
    if (efd < 0) { unlink(copy); return -2; }
    static const char plist[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<plist version=\"1.0\"><dict>"
        "<key>com.apple.security.cs.disable-library-validation</key><true/>"
        "</dict></plist>";
    ssize_t wrote = write(efd, plist, sizeof plist - 1);
    close(efd);
    if (wrote != (ssize_t)(sizeof plist - 1)) {
        unlink(ent); unlink(copy); return -2;
    }
    snprintf(cmd, sizeof cmd,
             "cp '%s' '%s' && codesign -f -s - %s%s "
             "--entitlements '%s' '%s' >/dev/null 2>&1 && "
             "HL_POSTURE_PRINT_HR=1 '%s'", self, copy,
             opt[0] ? "-o " : "", opt, ent, copy, copy);
#else
    snprintf(cmd, sizeof cmd,
             "cp '%s' '%s' && codesign -f -s - %s%s '%s' >/dev/null 2>&1 && "
             "HL_POSTURE_PRINT_HR=1 '%s'", self, copy,
             opt[0] ? "-o " : "", opt, copy, copy);
#endif
    FILE *f = popen(cmd, "r");
    int v = -2;
    if (f) {
        if (fscanf(f, "hr=%d", &v) != 1) v = -2;
        pclose(f);
    }
    unlink(copy);
#ifdef HL_TEST_POSTURE_ASAN
    unlink(ent);
#endif
    return v;
}

UTEST(posture, macos_hardened_runtime_is_cs_runtime)
{
    /* -o runtime sets CS_RUNTIME (and CS_HARD); -o hard sets CS_HARD alone,
     * which the old check took for the Hardened Runtime. */
    ASSERT_EQ(hr_under("runtime"), 1);
    ASSERT_EQ(hr_under("hard"), 0);
    ASSERT_EQ(hr_under(""), 0);
}
#endif

/* Print mode for the macOS test above: a re-signed copy reports the
 * predicate for its own signature. */
#if defined(__APPLE__) && !defined(__COSMOPOLITAN__)
__attribute__((constructor)) static void hr_print_mode(void)
{
    if (getenv("HL_POSTURE_PRINT_HR")) {
        printf("hr=%d\n", hl_posture_macos_hardened_runtime());
        fflush(stdout);
        _exit(0);
    }
}
#endif

UTEST_MAIN();
