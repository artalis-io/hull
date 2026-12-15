/*
 * sandbox_violation.c - Verify kernel sandbox enforcement
 *
 * Standalone test program that directly exercises OS-level sandbox
 * mechanisms to prove kernel-level enforcement works.
 * Each test runs in a forked child so sandbox state is isolated.
 *
 * Supports:
 *   OpenBSD      - native pledge/unveil (KILL mode)
 *   Cosmopolitan - pledge/unveil built into cosmo libc (KILL mode)
 *   Linux        - jart/pledge polyfill (RETURN_EPERM mode)
 *   macOS        - Seatbelt sandbox_init_with_parameters
 *
 * Compile (Linux):
 *   cc -std=c11 -O2 -o sandbox_test tests/sandbox_violation.c \
 *      build/pledge_*.o -lpthread
 *
 * Compile (Cosmopolitan):
 *   cosmocc -std=c11 -O2 -o sandbox_test tests/sandbox_violation.c
 *
 * Compile (macOS):
 *   cc -std=c11 -O2 -o sandbox_test tests/sandbox_violation.c
 *
 * Usage: ./sandbox_test
 *
 * Returns 0 if all tests pass, 1 if any fail.
 * Skips gracefully if kernel doesn't support the sandbox mechanism.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* On Linux glibc, `syscall(2)` is only declared by <unistd.h> when
 * _GNU_SOURCE (or _DEFAULT_SOURCE) is defined. Newer clang treats the
 * resulting implicit declaration as a hard error under
 * -Wimplicit-function-declaration, so we set it before any include.
 * No effect on macOS/BSD/Cosmo. */
#if defined(__linux__) && !defined(__COSMOPOLITAN__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

/* ── Platform detection ────────────────────────────────────────────── */

#if defined(__COSMOPOLITAN__)
#define SANDBOX_SUPPORTED 1
#define HAS_PLEDGE_MODE   0
#define HAS_SEATBELT      0
/* Cosmopolitan libc provides pledge() and unveil() natively. */
extern int pledge(const char *promises, const char *execpromises);
extern int unveil(const char *path, const char *permissions);

#elif defined(__OpenBSD__)
#define SANDBOX_SUPPORTED 1
#define HAS_PLEDGE_MODE   0
#define HAS_SEATBELT      0
/* OpenBSD: pledge/unveil are native system calls in <unistd.h>. */
#include <unistd.h>

#elif defined(__linux__)
#define SANDBOX_SUPPORTED 1
#define HAS_PLEDGE_MODE   1
#define HAS_SEATBELT      0

/* jart/pledge polyfill - linked from build/ objects */
extern int pledge(const char *promises, const char *execpromises);
extern int unveil(const char *path, const char *permissions);
extern int __pledge_mode;
/* vendor/pledge HULL PATCH 0006 (#1226) */
extern int hull_unveil_handle_net_bind;
extern int hull_unveil_net_bind_handled;
extern int hull_unveil_handle_net_connect;
extern int hull_unveil_net_connect_handled;

#define PLEDGE_PENALTY_RETURN_EPERM 0x0002
#define PLEDGE_STDERR_LOGGING       0x0010

#elif defined(__APPLE__)
#define SANDBOX_SUPPORTED 1
#define HAS_PLEDGE_MODE   0
#define HAS_SEATBELT      1

#include <stdint.h>
#include <stdlib.h> /* free (for sandbox error strings) */

extern int sandbox_init_with_parameters(const char *profile,
                                         uint64_t flags,
                                         const char **parameters,
                                         char **errorbuf);

#else
#define SANDBOX_SUPPORTED 0
#define HAS_PLEDGE_MODE   0
#define HAS_SEATBELT      0
#endif

/* ── Test implementation (Linux + Cosmopolitan) ───────────────────── */

#if SANDBOX_SUPPORTED

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__) && !defined(__COSMOPOLITAN__)
#include <sys/syscall.h>
#include <sys/prctl.h>
#endif

static int pass_count;
static int fail_count;

static void pass(const char *msg)
{
    printf("  PASS: %s\n", msg);
    pass_count++;
}

static void fail(const char *msg)
{
    printf("  FAIL: %s\n", msg);
    fail_count++;
}

/* ── Tests 1-3: pledge/unveil enforcement (Linux + Cosmopolitan) ─── */

#if !HAS_SEATBELT

/* ── Test 1: Landlock unveil enforcement ──────────────────────────── */

static int test_unveil_child(void)
{
    /*
     * Unveil only /tmp for reading, seal, then try to open
     * a file outside the allowed set.
     */
    if (unveil("/tmp", "r") != 0) {
        if (errno == ENOSYS) {
            /* Kernel too old for Landlock - not an error */
            _exit(77); /* special "skip" code */
        }
        fprintf(stderr, "unveil(\"/tmp\", \"r\") failed: %s\n",
                strerror(errno));
        _exit(2);
    }

    /* Seal - no more unveil calls */
    if (unveil(NULL, NULL) != 0) {
        fprintf(stderr, "unveil(NULL, NULL) failed: %s\n", strerror(errno));
        _exit(2);
    }

    /* Try to open /etc/hostname - should be blocked */
    int fd = open("/etc/hostname", O_RDONLY);
    if (fd >= 0) {
        close(fd);
        _exit(1); /* FAIL: access was NOT blocked */
    }

    if (errno == EACCES) {
        _exit(0); /* PASS: Landlock blocked access */
    }

    /* Some other error - might be ENOENT if file doesn't exist */
    fprintf(stderr, "open(\"/etc/hostname\"): %s (expected EACCES)\n",
            strerror(errno));
    _exit(2);
}

static void test_unveil(void)
{
    printf("\n=== Landlock unveil enforcement ===\n");

    pid_t pid = fork();
    if (pid < 0) {
        fail("fork failed");
        return;
    }

    if (pid == 0)
        test_unveil_child(); /* does not return */

    int status;
    waitpid(pid, &status, 0);

    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 0) {
            pass("unveil blocked access to /etc/hostname (EACCES)");
        } else if (code == 77) {
            pass("unveil SKIPPED - Landlock not supported by kernel");
        } else if (code == 1) {
            fail("unveil did NOT block access - Landlock not enforcing");
        } else {
            fail("unveil test exited with unexpected code");
        }
    } else if (WIFSIGNALED(status)) {
        char buf[128];
        snprintf(buf, sizeof(buf), "unveil test killed by signal %d",
                 WTERMSIG(status));
        fail(buf);
    }

    /* Verify allowed path still works */
    pid = fork();
    if (pid < 0) {
        fail("fork for allowed-path test failed");
        return;
    }

    if (pid == 0) {
        if (unveil("/tmp", "rwc") != 0) {
            if (errno == ENOSYS)
                _exit(77);
            _exit(2);
        }
        if (unveil(NULL, NULL) != 0)
            _exit(2);

        /* Create and read a file in /tmp (allowed) */
        const char *path = "/tmp/hull_sandbox_test_allowed.txt";
        int wfd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (wfd < 0)
            _exit(1);
        write(wfd, "test", 4);
        close(wfd);

        int rfd = open(path, O_RDONLY);
        if (rfd < 0)
            _exit(1);
        close(rfd);

        unlink(path);
        _exit(0);
    }

    waitpid(pid, &status, 0);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        pass("unveil allowed access to /tmp (permitted path)");
    } else if (WIFEXITED(status) && WEXITSTATUS(status) == 77) {
        pass("unveil allowed-path SKIPPED - Landlock not supported");
    } else {
        fail("unveil blocked access to /tmp (should be allowed)");
    }
}

/* ── Test 2: pledge (seccomp) enforcement ────────────────────────── */

static int test_pledge_child(void)
{
    /*
     * Pledge "stdio" only (very restrictive), then try to open
     * a file (requires "rpath" which we didn't pledge).
     *
     * Linux (polyfill): use RETURN_EPERM mode so the child isn't
     * killed - we can check errno instead.
     *
     * Cosmopolitan: uses KILL mode by default - parent detects
     * signal death as enforcement.
     */
#if HAS_PLEDGE_MODE
    __pledge_mode = PLEDGE_PENALTY_RETURN_EPERM | PLEDGE_STDERR_LOGGING;
#endif

    if (pledge("stdio", NULL) != 0) {
        if (errno == ENOSYS) {
            _exit(77); /* kernel doesn't support seccomp */
        }
        fprintf(stderr, "pledge(\"stdio\") failed: %s\n", strerror(errno));
        _exit(2);
    }

    /* Try to open a file - should fail (needs rpath) */
    int fd = open("/etc/hostname", O_RDONLY);
    if (fd >= 0) {
        close(fd);
        _exit(1); /* FAIL: pledge did not block */
    }

    if (errno == EPERM || errno == EACCES) {
        _exit(0); /* PASS: pledge blocked the syscall */
    }

    fprintf(stderr, "open() after pledge: errno=%d (%s), expected EPERM\n",
            errno, strerror(errno));
    _exit(2);
}

static void test_pledge(void)
{
    printf("\n=== pledge (seccomp) enforcement ===\n");

    pid_t pid = fork();
    if (pid < 0) {
        fail("fork failed");
        return;
    }

    if (pid == 0)
        test_pledge_child();

    int status;
    waitpid(pid, &status, 0);

    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 0) {
            pass("pledge blocked open() without rpath promise");
        } else if (code == 77) {
            pass("pledge SKIPPED - seccomp not supported");
        } else if (code == 1) {
            fail("pledge did NOT block open() - seccomp not enforcing");
        } else {
            fail("pledge test exited with unexpected code");
        }
    } else if (WIFSIGNALED(status)) {
        /* Process was killed - this happens with KILL mode (Cosmopolitan).
         * Treat signal death as a pass (pledge enforced). */
        int sig = WTERMSIG(status);
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "pledge killed child with signal %d (enforcement active)",
                 sig);
        pass(buf);
    }
}

/* ── Test 3: pledge allows declared operations ───────────────────── */

static int test_pledge_allowed_child(void)
{
#if HAS_PLEDGE_MODE
    __pledge_mode = PLEDGE_PENALTY_RETURN_EPERM | PLEDGE_STDERR_LOGGING;
#endif

    /* Pledge with rpath - reading should work */
    if (pledge("stdio rpath", NULL) != 0) {
        if (errno == ENOSYS)
            _exit(77);
        _exit(2);
    }

    int fd = open("/etc/hostname", O_RDONLY);
    if (fd >= 0) {
        close(fd);
        _exit(0); /* PASS: rpath allows reading */
    }

    /* ENOENT is fine - file might not exist */
    if (errno == ENOENT)
        _exit(0);

    fprintf(stderr, "open() with rpath: errno=%d (%s)\n",
            errno, strerror(errno));
    _exit(1);
}

static void test_pledge_allowed(void)
{
    printf("\n=== pledge allows declared operations ===\n");

    pid_t pid = fork();
    if (pid < 0) {
        fail("fork failed");
        return;
    }

    if (pid == 0)
        test_pledge_allowed_child();

    int status;
    waitpid(pid, &status, 0);

    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 0) {
            pass("pledge allowed open() with rpath promise");
        } else if (code == 77) {
            pass("pledge-allowed SKIPPED - seccomp not supported");
        } else {
            fail("pledge blocked open() despite rpath promise");
        }
    } else if (WIFSIGNALED(status)) {
        fail("pledge killed child despite rpath promise");
    }
}

/* ── sandbox_tty.termios2_allowed (native Linux) ────────────────────
 *
 * glibc 2.42 implements tcgetattr / tcsetattr with TCGETS2 / TCSETS2 /
 * TCSETSW2 / TCSETSF2 (struct termios2), not TCGETS / TCSETS*. The "tty"
 * promise allowed only the old numbers, so a dynamically linked Hull app on a
 * glibc 2.42 system was killed reading a secret (ctx.stdin.readSecret) or
 * starting a TUI. A pty slave opened before the pledge stands in for the
 * terminal. That TIOCSTI stays refused is sandbox_audit52 below.
 */
#if HAS_PLEDGE_MODE && defined(__linux__) && !defined(__COSMOPOLITAN__) && \
    (defined(__x86_64__) || defined(__aarch64__))
#include <sys/ioctl.h>
#define HL_TCGETS2  0x802C542AUL  /* _IOR('T', 0x2A, struct termios2) */
#define HL_TCSETS2  0x402C542BUL  /* _IOW('T', 0x2B, struct termios2) */
#define HL_TCSETSW2 0x402C542CUL
#define HL_TCSETSF2 0x402C542DUL

static int test_tty_termios2_child(void)
{
    __pledge_mode = PLEDGE_PENALTY_RETURN_EPERM | PLEDGE_STDERR_LOGGING;
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0 || grantpt(m) != 0 || unlockpt(m) != 0) _exit(77);
    const char *name = ptsname(m);
    int fd = name ? open(name, O_RDWR | O_NOCTTY) : -1;
    if (fd < 0) _exit(77);
    if (pledge("stdio tty", NULL) != 0) _exit(errno == ENOSYS ? 77 : 2);

    unsigned char t2[64];
    memset(t2, 0, sizeof t2);
    if (ioctl(fd, HL_TCGETS2, t2) != 0) { fprintf(stderr, "TCGETS2: %s\n", strerror(errno)); _exit(3); }
    if (ioctl(fd, HL_TCSETS2, t2) != 0) { fprintf(stderr, "TCSETS2: %s\n", strerror(errno)); _exit(4); }
    if (ioctl(fd, HL_TCSETSW2, t2) != 0) { fprintf(stderr, "TCSETSW2: %s\n", strerror(errno)); _exit(5); }
    if (ioctl(fd, HL_TCSETSF2, t2) != 0) { fprintf(stderr, "TCSETSF2: %s\n", strerror(errno)); _exit(6); }
    _exit(0);
}

static void test_tty_termios2(void)
{
    printf("\n=== tty promise allows the termios2 ioctls (glibc 2.42) ===\n");
    pid_t pid = fork();
    if (pid < 0) { fail("fork failed"); return; }
    if (pid == 0) test_tty_termios2_child();
    int status;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        pass("sandbox_tty.termios2_allowed");
    else if (WIFEXITED(status) && WEXITSTATUS(status) == 77)
        pass("sandbox_tty.termios2_allowed SKIPPED - no pty or seccomp");
    else {
        char buf[96];
        snprintf(buf, sizeof buf, "sandbox_tty.termios2_allowed (status %d)", status);
        fail(buf);
    }
}

/* ── sandbox_audit52.tiocsti_refused_by_filter (native Linux) ──────
 *
 * The "tty" promise must not allow TIOCSTI (input injection). The probe has
 * to reach the filter's verdict, not the kernel's: on a terminal that is not
 * the caller's controlling tty the kernel's own tiocsti() answers EPERM (or
 * EIO with dev.tty.legacy_tiocsti = 0) whatever seccomp does, so the earlier
 * check here (an O_NOCTTY slave) could not fail. Here the child
 * starts a session and makes the pty slave its controlling tty before the
 * pledge, so an unfiltered TIOCSTI succeeds (legacy_tiocsti = 1, or with
 * CAP_SYS_ADMIN) or fails EIO (legacy_tiocsti = 0) - never EPERM, which the
 * pre-pledge control asserts. After the pledge only the filter can answer
 * EPERM (PLEDGE_PENALTY_RETURN_EPERM).
 */
static int test_tiocsti_filter_child(void)
{
    __pledge_mode = PLEDGE_PENALTY_RETURN_EPERM | PLEDGE_STDERR_LOGGING;
    if (setsid() < 0) _exit(77);
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0 || grantpt(m) != 0 || unlockpt(m) != 0) _exit(77);
    const char *name = ptsname(m);
    int fd = name ? open(name, O_RDWR | O_NOCTTY) : -1;
    if (fd < 0) _exit(77);
    if (ioctl(fd, TIOCSCTTY, 0) != 0) _exit(77);
    char c = 'x';
    /* Control: the kernel alone never refuses its own session's tty EPERM. */
    if (ioctl(fd, TIOCSTI, &c) != 0 && errno == EPERM) _exit(8);
    if (pledge("stdio tty", NULL) != 0) _exit(errno == ENOSYS ? 77 : 2);
    if (ioctl(fd, TIOCSTI, &c) == 0) _exit(7);          /* filter let it through */
    if (errno != EPERM) _exit(9);                       /* kernel answered, not the filter */
    _exit(0);
}

static void test_tiocsti_filter(void)
{
    printf("\n=== tty promise refuses TIOCSTI (filter, controlling tty) ===\n");
    pid_t pid = fork();
    if (pid < 0) { fail("fork failed"); return; }
    if (pid == 0) test_tiocsti_filter_child();
    int status;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        pass("sandbox_audit52.tiocsti_refused_by_filter");
    else if (WIFEXITED(status) && WEXITSTATUS(status) == 77)
        pass("sandbox_audit52.tiocsti_refused_by_filter SKIPPED - no pty, session or seccomp");
    else {
        char buf[112];
        snprintf(buf, sizeof buf, "sandbox_audit52.tiocsti_refused_by_filter (status %d)", status);
        fail(buf);
    }
}
#define HL_HAVE_TTY_TERMIOS2_TEST 1
#endif

/* ── W^X tests (Linux + Cosmopolitan): no executable guest memory ──
 *
 * These tests prove that after pledge() with Hull's default phase-2
 * promise set ("stdio rpath wpath cpath flock"), the kernel refuses:
 *   - mmap with PROT_WRITE | PROT_EXEC simultaneously
 *   - mmap(PROT_WRITE) followed by mprotect adding PROT_EXEC
 *   - memfd_create (sealed memfd → mmap PROT_EXEC trick)
 *   - execve from the post-pledge child
 * AND that ordinary non-exec memory still works (negative control).
 *
 * Linux polyfill mode: RETURN_EPERM. Cosmopolitan: KILL_PROCESS - so
 * the test parent treats either non-zero exit or signal death as PASS.
 */

static int test_wx_mmap_wx_child(void)
{
#if HAS_PLEDGE_MODE
    __pledge_mode = PLEDGE_PENALTY_RETURN_EPERM | PLEDGE_STDERR_LOGGING;
#endif

    if (pledge("stdio rpath wpath cpath flock", NULL) != 0) {
        if (errno == ENOSYS) _exit(77);
        _exit(2);
    }

    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) {
        munmap(p, 4096);
        _exit(1); /* FAIL: PROT_W|PROT_X mmap succeeded */
    }
    _exit(0); /* PASS: kernel denied PROT_W|PROT_X */
}

static void test_wx_mmap_wx(void)
{
    printf("\n=== W^X: mmap(PROT_WRITE|PROT_EXEC) denied ===\n");
    pid_t pid = fork();
    if (pid < 0) { fail("fork failed"); return; }
    if (pid == 0) test_wx_mmap_wx_child();

    int status;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 0)
            pass("mmap(PROT_W|PROT_X) denied");
        else if (code == 77)
            pass("W^X mmap test SKIPPED - seccomp not supported");
        else if (code == 1)
            fail("mmap(PROT_W|PROT_X) succeeded - W^X NOT enforced");
        else
            fail("W^X mmap test exited with unexpected code");
    } else if (WIFSIGNALED(status)) {
        pass("W^X mmap test killed (KILL mode enforcement active)");
    }
}

static int test_wx_mprotect_child(void)
{
#if HAS_PLEDGE_MODE
    __pledge_mode = PLEDGE_PENALTY_RETURN_EPERM | PLEDGE_STDERR_LOGGING;
#endif

    if (pledge("stdio rpath wpath cpath flock", NULL) != 0) {
        if (errno == ENOSYS) _exit(77);
        _exit(2);
    }

    /* Allocate writable memory first (should succeed) */
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        /* RW mmap itself failed - environment problem, not a W^X test */
        _exit(2);
    }

    /* Now try to promote to executable - must fail */
    if (mprotect(p, 4096, PROT_READ | PROT_EXEC) == 0) {
        munmap(p, 4096);
        _exit(1); /* FAIL: W→X transition succeeded */
    }

    munmap(p, 4096);
    _exit(0); /* PASS: kernel denied W→X transition */
}

static void test_wx_mprotect(void)
{
    printf("\n=== W^X: mprotect adding PROT_EXEC denied ===\n");
    pid_t pid = fork();
    if (pid < 0) { fail("fork failed"); return; }
    if (pid == 0) test_wx_mprotect_child();

    int status;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 0)
            pass("mprotect → PROT_EXEC denied (no W→X transition)");
        else if (code == 77)
            pass("W^X mprotect test SKIPPED - seccomp not supported");
        else if (code == 1)
            fail("mprotect → PROT_EXEC succeeded - W^X NOT enforced");
        else
            fail("W^X mprotect test exited with unexpected code");
    } else if (WIFSIGNALED(status)) {
        pass("W^X mprotect test killed (KILL mode enforcement active)");
    }
}

#if defined(__linux__) && !defined(__COSMOPOLITAN__)
static int test_wx_memfd_child(void)
{
#if HAS_PLEDGE_MODE
    __pledge_mode = PLEDGE_PENALTY_RETURN_EPERM | PLEDGE_STDERR_LOGGING;
#endif

    if (pledge("stdio rpath wpath cpath flock", NULL) != 0) {
        if (errno == ENOSYS) _exit(77);
        _exit(2);
    }

    /* memfd_create is filtered to ENOSYS by the pledge polyfill prefix.
     * Direct syscall avoids glibc memfd_create wrapper missing on old libc.
     * On arches we don't know the syscall number for, SKIP - falling back
     * to syscall(0, ...) would dispatch to `read` on x86_64 (syscall #0)
     * and return 0 success, producing a spurious test failure. */
#ifndef __NR_memfd_create
# if defined(__x86_64__)
#  define __NR_memfd_create 319
# elif defined(__aarch64__)
#  define __NR_memfd_create 279
# else
    _exit(77); /* SKIP: unknown arch */
# endif
#endif
#ifdef __NR_memfd_create
    long r = syscall(__NR_memfd_create, "wxprobe", 0u);
    if (r >= 0) {
        close((int)r);
        _exit(1); /* FAIL: memfd_create succeeded */
    }
    _exit(0); /* PASS */
#endif
}

static void test_wx_memfd(void)
{
    printf("\n=== W^X: memfd_create denied ===\n");
    pid_t pid = fork();
    if (pid < 0) { fail("fork failed"); return; }
    if (pid == 0) test_wx_memfd_child();

    int status;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 0)
            pass("memfd_create denied (ENOSYS / EPERM)");
        else if (code == 77)
            pass("W^X memfd test SKIPPED - seccomp not supported");
        else if (code == 1)
            fail("memfd_create succeeded - bypass available");
        else
            fail("W^X memfd test exited with unexpected code");
    } else if (WIFSIGNALED(status)) {
        pass("W^X memfd test killed (KILL mode enforcement active)");
    }
}
#endif /* __linux__ && !__COSMOPOLITAN__ */

static int test_wx_execve_child(void)
{
#if HAS_PLEDGE_MODE
    __pledge_mode = PLEDGE_PENALTY_RETURN_EPERM | PLEDGE_STDERR_LOGGING;
#endif

    if (pledge("stdio rpath wpath cpath flock", NULL) != 0) {
        if (errno == ENOSYS) _exit(77);
        _exit(2);
    }

    char *argv[] = { (char *)"/bin/true", NULL };
    char *envp[] = { NULL };
    execve("/bin/true", argv, envp);
    /* If execve returns, it failed → that's the expected outcome */
    if (errno == EPERM || errno == EACCES || errno == ENOSYS)
        _exit(0);
    _exit(1);
}

static void test_wx_execve(void)
{
    printf("\n=== W^X: execve denied (no `exec` pledge) ===\n");
    pid_t pid = fork();
    if (pid < 0) { fail("fork failed"); return; }
    if (pid == 0) test_wx_execve_child();

    int status;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 0)
            pass("execve denied without `exec` promise");
        else if (code == 77)
            pass("W^X execve test SKIPPED - seccomp not supported");
        else
            fail("execve returned unexpected outcome");
    } else if (WIFSIGNALED(status)) {
        pass("W^X execve test killed (KILL mode enforcement active)");
    }
}

static int test_wx_anon_rw_child(void)
{
    /* Negative control: ordinary anonymous read/write mmap must STILL work
     * after pledge - proves the seccomp filter targets only PROT_EXEC, not
     * legitimate libc/runtime allocation patterns. */
#if HAS_PLEDGE_MODE
    __pledge_mode = PLEDGE_PENALTY_RETURN_EPERM | PLEDGE_STDERR_LOGGING;
#endif
    if (pledge("stdio rpath wpath cpath flock", NULL) != 0) {
        if (errno == ENOSYS) _exit(77);
        _exit(2);
    }
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) _exit(1);
    /* Touch it to prove it's usable */
    *(volatile unsigned char *)p = 0xAB;
    munmap(p, 4096);
    _exit(0);
}

static void test_wx_anon_rw(void)
{
    printf("\n=== W^X: ordinary anon r/w mmap still works ===\n");
    pid_t pid = fork();
    if (pid < 0) { fail("fork failed"); return; }
    if (pid == 0) test_wx_anon_rw_child();

    int status;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 0)
            pass("anon r/w mmap still works post-pledge (filter not over-broad)");
        else if (code == 77)
            pass("W^X anon-rw control SKIPPED - seccomp not supported");
        else
            fail("anon r/w mmap broke under pledge - over-broad filter");
    } else if (WIFSIGNALED(status)) {
        fail("anon r/w mmap killed - filter over-broad");
    }
}


#if HAS_PLEDGE_MODE
/* ── audit 42: threads that already exist are sandboxed too ─────────
 *
 * The kernel attaches a seccomp filter and a Landlock domain per thread.
 * Upstream jart/pledge installed both on the CALLING thread only, so a thread
 * started before pledge() / unveil(NULL, NULL) - Hull's worker pool, its run
 * watchdog, a GPU driver's or DuckDB's - kept full syscall and filesystem
 * reach. vendor/pledge patches 0003 (seccomp TSYNC) and 0004 (Landlock TSYNC,
 * else per-thread self-restriction) close that; these tests start the threads
 * FIRST, sandbox the main thread, then have the old threads try what the
 * sandbox forbids. Native Linux polyfill only: a cosmo APE's pledge lives in
 * Cosmopolitan's libc, which Hull does not patch. */

#include <pthread.h>
#include <signal.h>

extern int hull_unveil_unsynced_threads;
extern int hull_unveil_sync_mode;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             go;
    int             block_signals;   /* block every signal (sync can't reach) */
    int             open_errno;      /* 0 = open succeeded */
    int             ready;
} OldThread;

static void *old_thread_main(void *arg)
{
    OldThread *t = arg;
    if (t->block_signals) {
        sigset_t all;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, NULL);
    }
    pthread_mutex_lock(&t->mu);
    t->ready = 1;
    pthread_cond_broadcast(&t->cv);
    while (!t->go) pthread_cond_wait(&t->cv, &t->mu);
    pthread_mutex_unlock(&t->mu);
    int fd = open("/etc/hostname", O_RDONLY);
    if (fd >= 0) { close(fd); t->open_errno = 0; }
    else t->open_errno = errno ? errno : -1;
    return NULL;
}

static int old_thread_start(OldThread *t, pthread_t *th, int block)
{
    memset(t, 0, sizeof *t);
    pthread_mutex_init(&t->mu, NULL);
    pthread_cond_init(&t->cv, NULL);
    t->block_signals = block;
    if (pthread_create(th, NULL, old_thread_main, t) != 0) return -1;
    pthread_mutex_lock(&t->mu);
    while (!t->ready) pthread_cond_wait(&t->cv, &t->mu);
    pthread_mutex_unlock(&t->mu);
    return 0;
}

static void old_thread_go(OldThread *t, pthread_t th)
{
    pthread_mutex_lock(&t->mu);
    t->go = 1;
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->mu);
    pthread_join(th, NULL);
}

/* sandbox_audit42.preexisting_thread_seccomp: pledge("stdio") on the main
 * thread must also refuse open() on a thread started before it. */
static int test_thread_seccomp_child(void)
{
    if (access("/etc/hostname", R_OK) != 0) _exit(78);
    OldThread t; pthread_t th;
    if (old_thread_start(&t, &th, 0) != 0) _exit(2);
    __pledge_mode = PLEDGE_PENALTY_RETURN_EPERM | PLEDGE_STDERR_LOGGING;
    if (pledge("stdio", NULL) != 0) _exit(errno == ENOSYS ? 77 : 2);
    old_thread_go(&t, th);
    if (t.open_errno == 0) _exit(1);           /* FAIL: not filtered */
    _exit(t.open_errno == EPERM || t.open_errno == EACCES ? 0 : 3);
}

/* sandbox_audit42.preexisting_thread_landlock: unveil("/tmp") + seal must
 * also confine a thread started before it. A second thread blocks every
 * signal, so only Landlock TSYNC (ABI 8+) can reach it: with TSYNC it must be
 * confined, without it unveil must COUNT it (hull_unveil_unsynced_threads ==
 * 1), which Hull's sandbox turns into a refusal to start. */
static int test_thread_landlock_child(void)
{
    if (access("/etc/hostname", R_OK) != 0) _exit(78);
    OldThread a, b; pthread_t ta, tb;
    if (old_thread_start(&a, &ta, 0) != 0) _exit(2);
    if (old_thread_start(&b, &tb, 1) != 0) _exit(2);
    if (unveil("/tmp", "r") != 0) _exit(errno == ENOSYS ? 77 : 2);
    if (unveil(NULL, NULL) != 0) _exit(4);
    int mode = hull_unveil_sync_mode, unsynced = hull_unveil_unsynced_threads;
    old_thread_go(&a, ta);
    old_thread_go(&b, tb);
    printf("    (landlock sync mode %d, unsynced %d; old thread errno %d, "
           "signal-blocking thread errno %d)\n",
           mode, unsynced, a.open_errno, b.open_errno);
    fflush(stdout);
    if (a.open_errno != EACCES) _exit(1);      /* FAIL: old thread unconfined */
    if (mode == 1) _exit(b.open_errno == EACCES && unsynced == 0 ? 0 : 5);
    if (mode == 2) _exit(unsynced == 1 ? 0 : 6);
    _exit(7);                                   /* other threads but mode 0 */
}

static void run_thread_child(const char *name, int (*fn)(void))
{
    char buf[200];
    fflush(stdout);   /* else the child re-prints the parent's buffer */
    pid_t pid = fork();
    if (pid < 0) { fail("fork failed"); return; }
    if (pid == 0) fn();
    int status;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 0) snprintf(buf, sizeof buf, "%s", name);
        else if (code == 77) snprintf(buf, sizeof buf, "%s SKIPPED - kernel lacks it", name);
        else if (code == 78) snprintf(buf, sizeof buf, "%s SKIPPED - no /etc/hostname", name);
        else snprintf(buf, sizeof buf, "%s - exit %d", name, code);
        if (code == 0 || code == 77 || code == 78) pass(buf); else fail(buf);
    } else {
        snprintf(buf, sizeof buf, "%s - killed by signal %d", name,
                 WIFSIGNALED(status) ? WTERMSIG(status) : -1);
        fail(buf);
    }
}

/* ── audit 43: the per-thread sync fails closed ──────────────────────
 *
 * Patch 0004's signal path took ANY tgkill failure as "the thread has gone",
 * and returned its count when the 16-round loop hit its cap with threads
 * still appearing. Both meant a success with a thread left unrestricted.
 * Meaningful in the no-TSYNC build (tests/e2e_sandbox.sh compiles one); with
 * Landlock TSYNC (mode 1) the kernel reaches every thread and both pass. */

#include <sys/resource.h>

/* sandbox_audit43.sigpending_exhausted: with RLIMIT_SIGPENDING at 0 the sync
 * signal cannot be queued (tgkill fails EAGAIN, not ESRCH). The live thread
 * it missed must be counted, never reported as synced. */
static int test_sigpending_child(void)
{
    if (access("/etc/hostname", R_OK) != 0) _exit(78);
    OldThread a; pthread_t ta;
    if (old_thread_start(&a, &ta, 0) != 0) _exit(2);
    struct rlimit rl = { 0, 0 };
    if (setrlimit(RLIMIT_SIGPENDING, &rl) != 0) _exit(2);
    if (unveil("/tmp", "r") != 0) _exit(errno == ENOSYS ? 77 : 2);
    if (unveil(NULL, NULL) != 0) _exit(4);
    int mode = hull_unveil_sync_mode, unsynced = hull_unveil_unsynced_threads;
    old_thread_go(&a, ta);
    printf("    (sigpending 0: sync mode %d, unsynced %d; old thread errno %d)\n",
           mode, unsynced, a.open_errno);
    fflush(stdout);
    if (mode == 1) _exit(a.open_errno == EACCES && unsynced == 0 ? 0 : 5);
    if (mode == 2) {
        if (unsynced == 0 && a.open_errno != EACCES)
            _exit(1);              /* FAIL: unrestricted thread, "synced" */
        _exit(unsynced != 0 ? 0 : 6);
    }
    _exit(7);
}

#if defined(HULL_UNVEIL_TEST_NO_TSYNC) && HULL_UNVEIL_TEST_NO_TSYNC
/* The no-TSYNC test build's per-round hook (vendor/pledge unveil.c): each
 * round of the sync loop starts one more thread, alive through the round,
 * so every listing of /proc/self/task finds a thread it has not seen. */
extern void (*hull_unveil_test_round_hook)(void);

static void *round_child(void *arg)
{
    (void)arg;
    struct timespec ts = { 0, 300000000 };
    nanosleep(&ts, NULL);
    return NULL;
}

static void round_hook_spawn(void)
{
    pthread_attr_t at;
    pthread_t th;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    (void)pthread_create(&th, &at, round_child, NULL);
    pthread_attr_destroy(&at);
}
#define HAVE_ROUND_HOOK 1
#else
#define HAVE_ROUND_HOOK 0
#endif

/* sandbox_audit43.round_cap_fails: new threads appear in every round, so the
 * loop ends on its cap - which must be a failure (-1), not the count of the
 * threads it did reach. Only the no-TSYNC build can drive the signal path;
 * with TSYNC the kernel reaches every thread and there is no loop. */
static int test_round_cap_child(void)
{
    /* One thread that already exists, so the sync loop runs at all. */
    OldThread a; pthread_t ta;
    if (old_thread_start(&a, &ta, 0) != 0) _exit(2);
#if HAVE_ROUND_HOOK
    hull_unveil_test_round_hook = round_hook_spawn;
#endif
    if (unveil("/tmp", "r") != 0) _exit(errno == ENOSYS ? 77 : 2);
    int rc = unveil(NULL, NULL);
    old_thread_go(&a, ta);
    int mode = hull_unveil_sync_mode, unsynced = hull_unveil_unsynced_threads;
#if HAVE_ROUND_HOOK
    hull_unveil_test_round_hook = NULL;
#endif
    printf("    (a new thread every round: unveil rc %d, sync mode %d, "
           "unsynced %d)\n", rc, mode, unsynced);
    fflush(stdout);
    if (rc != 0) _exit(4);
    if (!HAVE_ROUND_HOOK) _exit(unsynced == 0 ? 0 : 5);   /* nothing to drive */
    if (mode == 2) _exit(unsynced == -1 ? 0 : 1);   /* FAIL: cap passed as done */
    _exit(7);
}

static void test_preexisting_threads(void)
{
    printf("\n=== audit 42: threads started before the sandbox ===\n");
    run_thread_child("sandbox_audit42.preexisting_thread_seccomp",
                     test_thread_seccomp_child);
    run_thread_child("sandbox_audit42.preexisting_thread_landlock",
                     test_thread_landlock_child);
    printf("\n=== audit 43: the per-thread sync fails closed ===\n");
    run_thread_child("sandbox_audit43.sigpending_exhausted",
                     test_sigpending_child);
    run_thread_child("sandbox_audit43.round_cap_fails",
                     test_round_cap_child);
}
#endif /* HAS_PLEDGE_MODE */

#endif /* !HAS_SEATBELT */

/* ── Test 4: Seatbelt deny-all enforcement (macOS only) ──────────── */

#if HAS_SEATBELT

static int test_seatbelt_deny_child(void)
{
    /* Apply a deny-all Seatbelt profile, then try to open a file */
    const char *profile =
        "(version 1)\n"
        "(deny default)\n"
        "(allow file-read* (subpath \"/System/Library\")"
        " (subpath \"/usr/lib\"))\n"
        "(allow file-map-executable (subpath \"/System/Library\")"
        " (subpath \"/usr/lib\"))\n"
        "(allow sysctl-read)\n";

    const char *params[] = { NULL };
    char *errorbuf = NULL;

    if (sandbox_init_with_parameters(profile, 0, params, &errorbuf) != 0) {
        fprintf(stderr, "sandbox_init failed: %s\n",
                errorbuf ? errorbuf : "unknown");
        if (errorbuf) free(errorbuf);
        _exit(2);
    }

    /* Try to open /etc/hosts - should be blocked */
    int fd = open("/etc/hosts", O_RDONLY);
    if (fd >= 0) {
        close(fd);
        _exit(1); /* FAIL: access was NOT blocked */
    }

    if (errno == EPERM || errno == EACCES) {
        _exit(0); /* PASS: Seatbelt blocked access */
    }

    fprintf(stderr, "open(\"/etc/hosts\"): %s (expected EPERM/EACCES)\n",
            strerror(errno));
    _exit(2);
}

static void test_seatbelt_deny(void)
{
    printf("\n=== Seatbelt deny-all enforcement ===\n");

    pid_t pid = fork();
    if (pid < 0) {
        fail("fork failed");
        return;
    }

    if (pid == 0)
        test_seatbelt_deny_child();

    int status;
    waitpid(pid, &status, 0);

    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 0) {
            pass("seatbelt blocked access to /etc/hosts");
        } else if (code == 1) {
            fail("seatbelt did NOT block access - not enforcing");
        } else {
            fail("seatbelt deny test exited with unexpected code");
        }
    } else if (WIFSIGNALED(status)) {
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "seatbelt deny test killed by signal %d", WTERMSIG(status));
        fail(buf);
    }
}

/* ── Test 5: Seatbelt allows permitted paths ─────────────────────── */

static int test_seatbelt_allow_child(void)
{
    /* Allow /tmp for reading + writing.
     * On macOS, /tmp → /private/tmp (symlink).  Seatbelt resolves
     * symlinks before matching, so we must use the real path. */
    char real_tmp[256];
    if (!realpath("/tmp", real_tmp)) {
        fprintf(stderr, "realpath(\"/tmp\") failed\n");
        _exit(2);
    }

    const char *profile =
        "(version 1)\n"
        "(deny default)\n"
        "(allow file-read* (subpath \"/System/Library\")"
        " (subpath \"/usr/lib\")"
        " (subpath (param \"ALLOWED\")))\n"
        "(allow file-write* (subpath (param \"ALLOWED\")))\n"
        "(allow file-map-executable (subpath \"/System/Library\")"
        " (subpath \"/usr/lib\"))\n"
        "(allow sysctl-read)\n";

    const char *params[] = { "ALLOWED", real_tmp, NULL };
    char *errorbuf = NULL;

    if (sandbox_init_with_parameters(profile, 0, params, &errorbuf) != 0) {
        fprintf(stderr, "sandbox_init failed: %s\n",
                errorbuf ? errorbuf : "unknown");
        if (errorbuf) free(errorbuf);
        _exit(2);
    }

    /* Create and read a file in /tmp (allowed).
     * Must use resolved path - Seatbelt resolves symlinks. */
    char test_path[512];
    snprintf(test_path, sizeof(test_path),
             "%s/hull_seatbelt_test.txt", real_tmp);
    const char *path = test_path;
    int wfd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (wfd < 0) {
        fprintf(stderr, "write open failed: %s\n", strerror(errno));
        _exit(1);
    }
    write(wfd, "test", 4);
    close(wfd);

    int rfd = open(path, O_RDONLY);
    if (rfd < 0) {
        fprintf(stderr, "read open failed: %s\n", strerror(errno));
        _exit(1);
    }
    close(rfd);

    unlink(path);
    _exit(0);
}

static void test_seatbelt_allow(void)
{
    printf("\n=== Seatbelt allows permitted paths ===\n");

    pid_t pid = fork();
    if (pid < 0) {
        fail("fork failed");
        return;
    }

    if (pid == 0)
        test_seatbelt_allow_child();

    int status;
    waitpid(pid, &status, 0);

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        pass("seatbelt allowed access to /tmp (permitted path)");
    } else {
        fail("seatbelt blocked access to /tmp (should be allowed)");
    }
}

#endif /* HAS_SEATBELT */

#if HAS_PLEDGE_MODE
/* ── HULL PATCH 0006 (#1226): no TCP bind after the seal ───────────── */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

static int bind_loopback_any(int fd)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return bind(fd, (struct sockaddr *)&a, sizeof a);
}

/* Exit: 0 second bind refused (EACCES) and the earlier listener accepts,
 * 1 second bind allowed (and the listener accepts), 77 Landlock below ABI 4,
 * >= 2 a setup failure. */
static int test_bind_child(int refuse)
{
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0 || bind_loopback_any(lfd) != 0 || listen(lfd, 4) != 0) _exit(2);
    struct sockaddr_in la;
    socklen_t ll = sizeof la;
    if (getsockname(lfd, (struct sockaddr *)&la, &ll) != 0) _exit(3);

    hull_unveil_handle_net_bind = refuse;
    if (unveil("/tmp", "r") != 0) _exit(errno == ENOSYS ? 77 : 4);
    if (unveil(NULL, NULL) != 0) _exit(5);
    if (refuse && !hull_unveil_net_bind_handled) _exit(77);

    int bfd = socket(AF_INET, SOCK_STREAM, 0);
    if (bfd < 0) _exit(6);
    int rc = bind_loopback_any(bfd);
    int bind_errno = errno;
    int cfd = socket(AF_INET, SOCK_STREAM, 0);
    if (cfd < 0 || connect(cfd, (struct sockaddr *)&la, ll) != 0) _exit(7);
    if (accept(lfd, NULL, NULL) < 0) _exit(8);
    if (rc == 0) _exit(1);
    _exit(bind_errno == EACCES ? 0 : 9);
}

static int run_bind_child(int refuse)
{
    pid_t pid = fork();
    if (pid == 0) test_bind_child(refuse);
    int st = 0;
    if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

static void test_bind_refused(void)
{
    printf("\n=== Landlock TCP bind refusal (HULL PATCH 0006) ===\n");
    int code = run_bind_child(1);
    if (code == 0)
        pass("a TCP bind after the seal is refused (EACCES); the earlier listener accepts");
    else if (code == 77)
        pass("bind refusal SKIPPED - Landlock below ABI 4");
    else if (code == 1)
        fail("a TCP bind after the seal was allowed");
    else {
        char buf[96];
        snprintf(buf, sizeof buf, "bind refusal child exited %d", code);
        fail(buf);
    }
    code = run_bind_child(0);
    if (code == 1 || code == 77)
        pass("without the flag a TCP bind is still allowed");
    else {
        char buf[96];
        snprintf(buf, sizeof buf, "bind control child exited %d", code);
        fail(buf);
    }
}

/* ── HULL PATCH 0007: no TCP connect, no delete outside "c" grants ──── */

#include <sys/stat.h>

/* Exit: 0 connect refused (EACCES) while the earlier connection still
 * works, 1 connect allowed, 77 Landlock below ABI 4, >= 2 setup failure. */
static int test_connect_child(int refuse)
{
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0 || bind_loopback_any(lfd) != 0 || listen(lfd, 4) != 0) _exit(2);
    struct sockaddr_in la;
    socklen_t ll = sizeof la;
    if (getsockname(lfd, (struct sockaddr *)&la, &ll) != 0) _exit(3);
    int early = socket(AF_INET, SOCK_STREAM, 0);
    if (early < 0 || connect(early, (struct sockaddr *)&la, ll) != 0) _exit(3);

    hull_unveil_handle_net_connect = refuse;
    if (unveil("/tmp", "r") != 0) _exit(errno == ENOSYS ? 77 : 4);
    if (unveil(NULL, NULL) != 0) _exit(5);
    if (refuse && !hull_unveil_net_connect_handled) _exit(77);

    if (accept(lfd, NULL, NULL) < 0) _exit(8);           /* inbound still works */
    if (write(early, "x", 1) != 1) _exit(8);             /* and the old socket */
    int cfd = socket(AF_INET, SOCK_STREAM, 0);
    if (cfd < 0) _exit(6);
    int rc = connect(cfd, (struct sockaddr *)&la, ll);
    int e = errno;
    if (rc == 0) _exit(1);
    _exit(e == EACCES ? 0 : 9);
}

static int run_child(int (*fn)(int), int arg)
{
    pid_t pid = fork();
    if (pid == 0) _exit(fn(arg));
    int st = 0;
    if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

static void test_connect_refused(void)
{
    printf("\n=== Landlock TCP connect refusal (HULL PATCH 0007) ===\n");
    int code = run_child(test_connect_child, 1);
    if (code == 0)
        pass("a TCP connect after the seal is refused (EACCES); accept and an earlier socket work");
    else if (code == 77)
        pass("connect refusal SKIPPED - Landlock below ABI 4");
    else if (code == 1)
        fail("a TCP connect after the seal was allowed");
    else {
        char buf[96];
        snprintf(buf, sizeof buf, "connect refusal child exited %d", code);
        fail(buf);
    }
    code = run_child(test_connect_child, 0);
    if (code == 1 || code == 77)
        pass("without the flag a TCP connect is still allowed");
    else {
        char buf[96];
        snprintf(buf, sizeof buf, "connect control child exited %d", code);
        fail(buf);
    }
}

/* Exit: 0 unlink and rmdir outside the grants refused and inside a "c"
 * grant allowed, 1 a delete outside was allowed, 2 a delete inside was
 * refused, >= 3 setup failure. */
static char rm_root[64];
static int test_remove_child(int unused)
{
    (void)unused;
    char out_f[128], out_d[128], in_dir[128], in_f[128], in_d[128];
    snprintf(out_f, sizeof out_f, "%s/outside.txt", rm_root);
    snprintf(out_d, sizeof out_d, "%s/outside_dir", rm_root);
    snprintf(in_dir, sizeof in_dir, "%s/granted", rm_root);
    snprintf(in_f, sizeof in_f, "%s/granted/inside.txt", rm_root);
    snprintf(in_d, sizeof in_d, "%s/granted/inside_dir", rm_root);
    if (unveil(in_dir, "rwc") != 0) _exit(errno == ENOSYS ? 77 : 4);
    if (unveil(NULL, NULL) != 0) _exit(5);
    int out_unlink = unlink(out_f), out_rmdir = rmdir(out_d);
    int in_unlink = unlink(in_f), in_rmdir = rmdir(in_d);
    if (out_unlink == 0 || out_rmdir == 0) _exit(1);
    if (in_unlink != 0 || in_rmdir != 0) _exit(2);
    _exit(0);
}

static void test_remove_confined(void)
{
    printf("\n=== Landlock delete confinement (HULL PATCH 0007) ===\n");
    snprintf(rm_root, sizeof rm_root, "/tmp/hull_rm_XXXXXX");
    if (!mkdtemp(rm_root)) { fail("mkdtemp"); return; }
    char p[160];
    snprintf(p, sizeof p, "%s/outside.txt", rm_root);   close(open(p, O_CREAT | O_WRONLY, 0600));
    snprintf(p, sizeof p, "%s/outside_dir", rm_root);   mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/granted", rm_root);       mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/granted/inside.txt", rm_root); close(open(p, O_CREAT | O_WRONLY, 0600));
    snprintf(p, sizeof p, "%s/granted/inside_dir", rm_root); mkdir(p, 0700);
    int code = run_child(test_remove_child, 0);
    if (code == 0)
        pass("unlink / rmdir outside the grants are refused; inside a \"c\" grant they work");
    else if (code == 77)
        pass("delete confinement SKIPPED - no Landlock");
    else if (code == 1)
        fail("a delete outside every grant was allowed");
    else if (code == 2)
        fail("a delete inside a \"c\" grant was refused");
    else {
        char buf[96];
        snprintf(buf, sizeof buf, "delete confinement child exited %d", code);
        fail(buf);
    }
    snprintf(p, sizeof p, "rm -rf %s", rm_root);
    if (system(p) != 0) { /* best effort */ }
}
#endif

/* ── Main ─────────────────────────────────────────────────────────── */

/* ── HULL PATCH 0008 / N3: memory-deny-write-execute ───────────────── */

#if HAS_PLEDGE_MODE

#ifndef PR_SET_MDWE
#define PR_SET_MDWE 65
#define PR_GET_MDWE 66
#endif
#ifndef PR_MDWE_REFUSE_EXEC_GAIN
#define PR_MDWE_REFUSE_EXEC_GAIN 1UL
#endif

/* Exit: 0 refused with EACCES (MDWE) / allowed (control), 1 the opposite,
 * 77 the kernel has no MDWE, >= 2 setup failure. pledge("stdio prot_exec")
 * lets mprotect add PROT_EXEC, so a refusal is MDWE's, not seccomp's; the
 * prctl itself runs under the filter (patch 0008 admits it). */
static int test_mdwe_child(int set)
{
    __pledge_mode = PLEDGE_PENALTY_RETURN_EPERM;
    if (pledge("stdio prot_exec", NULL) != 0) return errno == ENOSYS ? 77 : 2;
    if (set) {
        if (prctl(PR_SET_MDWE, PR_MDWE_REFUSE_EXEC_GAIN, 0L, 0L, 0L) != 0)
            return errno == EINVAL ? 77 : 3;
        if (prctl(PR_GET_MDWE, 0L, 0L, 0L, 0L) != (int)PR_MDWE_REFUSE_EXEC_GAIN)
            return 4;
    }
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return 5;
    ((volatile unsigned char *)p)[0] = 0xc3;
    int rc = mprotect(p, 4096, PROT_READ | PROT_EXEC);
    int e = errno;
    if (set) return rc != 0 && e == EACCES ? 0 : 1;
    return rc == 0 ? 0 : 1;
}

static void test_mdwe(void)
{
    printf("\n=== MDWE: no exec gain once set (HULL PATCH 0008) ===\n");
    int code = run_child(test_mdwe_child, 1);
    if (code == 0)
        pass("with MDWE set under the filter, mprotect(PROT_EXEC) of written memory is refused (EACCES)");
    else if (code == 77)
        pass("MDWE SKIPPED - kernel before 6.3");
    else if (code == 3)
        fail("prctl(PR_SET_MDWE) refused under the pledge filter (patch 0008 missing)");
    else {
        char buf[96];
        snprintf(buf, sizeof buf, "MDWE child exited %d", code);
        fail(buf);
    }
    code = run_child(test_mdwe_child, 0);
    if (code == 0 || code == 77)
        pass("without MDWE the same mprotect is allowed (the refusal above is MDWE's)");
    else {
        char buf[96];
        snprintf(buf, sizeof buf, "MDWE control child exited %d", code);
        fail(buf);
    }
}
#endif /* HAS_PLEDGE_MODE */

/* ── HULL PATCH 0009: Landlock scopes ─────────────────────────────── */

#if HAS_PLEDGE_MODE
#include <sys/un.h>
extern int hull_unveil_scope_abstract_unix;
extern int hull_unveil_scope_signal;
extern int hull_unveil_scope_abstract_unix_handled;
extern int hull_unveil_scope_signal_handled;

static int seal_with_scopes(int unix_scope, int signal_scope)
{
    hull_unveil_scope_abstract_unix = unix_scope;
    hull_unveil_scope_signal = signal_scope;
    if (unveil("/tmp", "r") != 0) return errno == ENOSYS ? 77 : 4;
    if (unveil(NULL, NULL) != 0) return 5;
    if ((unix_scope && !hull_unveil_scope_abstract_unix_handled) ||
        (signal_scope && !hull_unveil_scope_signal_handled))
        return 77;                       /* Landlock below ABI 6 */
    return 0;
}

/* Exit: 0 connect refused (scoped) / allowed (control), 1 the opposite,
 * 77 no scopes on this kernel, >= 2 setup failure. */
static int test_scope_unix_child(int scope)
{
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    int n = snprintf(a.sun_path + 1, sizeof a.sun_path - 1, "hull-scope-%d", (int)getpid());
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)n);
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&a, len) != 0 || listen(l, 2) != 0) return 2;
    int r = seal_with_scopes(scope, 0);
    if (r) return r;
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c < 0) return 3;
    int rc = connect(c, (struct sockaddr *)&a, len);
    int e = errno;
    if (scope) return rc != 0 && e == EPERM ? 0 : 1;
    return rc == 0 ? 0 : 1;
}

static int test_scope_signal_child(int scope)
{
    pid_t sleeper = fork();
    if (sleeper == 0) {
        /* Outlives a scoped child, which cannot kill it: hold no inherited
         * output (the test runner reads to EOF) and end on its own. */
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
        alarm(2);
        pause();
        _exit(0);
    }
    if (sleeper < 0) return 2;
    int r = seal_with_scopes(0, scope);
    if (r) { kill(sleeper, SIGKILL); return r; }
    int rc = kill(sleeper, SIGCONT);
    int e = errno;
    int self = raise(SIGCONT);           /* signalling itself stays allowed */
    if (scope) {
        /* the sealed child cannot kill the sleeper; the parent reaps it */
        return rc != 0 && e == EPERM && self == 0 ? 0 : 1;
    }
    kill(sleeper, SIGKILL);
    return rc == 0 && self == 0 ? 0 : 1;
}

/* A thread that existed when the domain applied: with TSYNC it shares the
 * domain; on the per-thread path (-DHULL_UNVEIL_TEST_NO_TSYNC=1) it
 * restricted itself. Either way, can the main thread still signal it?
 * Exit 0 delivered, 1 refused, 77 no scopes. */
static volatile sig_atomic_t g_scope_hit;
static void scope_hit(int s) { (void)s; g_scope_hit = 1; }
static void *scope_thread(void *arg) { (void)arg; for (;;) pause(); return NULL; }
static int test_scope_thread_child(int unused)
{
    (void)unused;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = scope_hit;
    sigaction(SIGUSR2, &sa, NULL);
    pthread_t t;
    if (pthread_create(&t, NULL, scope_thread, NULL) != 0) return 2;
    int r = seal_with_scopes(0, 1);
    if (r) return r;
    if (pthread_kill(t, SIGUSR2) != 0) return 1;
    for (int i = 0; i < 200 && !g_scope_hit; i++) usleep(5000);
    return g_scope_hit ? 0 : 1;
}

static void test_scopes(void)
{
    printf("\n=== Landlock scopes (HULL PATCH 0009) ===\n");
    struct { int (*fn)(int); int arg; int want; const char *what; } c[] = {
        { test_scope_unix_child, 1, 0, "connect to an abstract unix socket made outside the domain is refused" },
        { test_scope_unix_child, 0, 0, "control: without the scope the connect works" },
        { test_scope_signal_child, 1, 0, "a signal to a process outside the domain is refused; to itself allowed" },
        { test_scope_signal_child, 0, 0, "control: without the scope the signal is delivered" },
        { test_scope_thread_child, 0, 0, "a thread that existed at the seal can still be signalled" },
    };
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        int code = run_child(c[i].fn, c[i].arg);
        if (code == c[i].want) pass(c[i].what);
        else if (code == 77) pass("scopes SKIPPED - Landlock below ABI 6");
        else {
            char buf[160];
            snprintf(buf, sizeof buf, "%s: child exited %d", c[i].what, code);
            fail(buf);
        }
    }
}
#endif /* HAS_PLEDGE_MODE */

int main(void)
{
#if HAS_SEATBELT
    test_seatbelt_deny();
    test_seatbelt_allow();
#else
    test_unveil();
    test_pledge();
    test_pledge_allowed();
    test_wx_mmap_wx();
    test_wx_mprotect();
#if defined(__linux__) && !defined(__COSMOPOLITAN__)
    test_wx_memfd();
#endif
    test_wx_execve();
    test_wx_anon_rw();
#if HAS_PLEDGE_MODE
    test_preexisting_threads();
    test_bind_refused();
    test_connect_refused();
    test_remove_confined();
    test_mdwe();
    test_scopes();
#endif
#ifdef HL_HAVE_TTY_TERMIOS2_TEST
    test_tty_termios2();
    test_tiocsti_filter();
#endif
#endif

    int total = pass_count + fail_count;
    printf("\n%d/%d sandbox violation tests passed\n", pass_count, total);
    return fail_count > 0 ? 1 : 0;
}

#else /* not Linux or Cosmopolitan */

#include <stdio.h>

int main(void)
{
    printf("sandbox_violation: SKIPPED (requires OpenBSD, Linux, macOS, or Cosmopolitan)\n");
    return 0;
}

#endif /* SANDBOX_SUPPORTED */
