/* cosmo_path.h - one spelling for Windows paths under cosmocc 5.x.
 *
 * Force-included into every C file a cosmocc build compiles (Makefile,
 * `-include`), BEFORE the file's own first line: it therefore includes no
 * header (child_channel.c defines _COSMO_SOURCE before its first include, and
 * a libc header pulled in here would fix the feature-test macros first) and
 * reaches libc only through __asm__ labels. Everything is static inline, so
 * nothing needs linking: a test binary, a fuzzer and the platform archive
 * each carry the copy they use.
 *
 * Why. cosmocc 5.0 reworked the Windows path model: `/` is the system drive's
 * root ($COSMOSDRIVE, else $SYSTEMDRIVE, else C:), and getcwd() and realpath()
 * of a relative path answer drive-less (`/msys64/tmp`), while the environment
 * (HOME, TEMP, PATH) and every path under 4.0.2 are drive-qualified
 * (`/C/msys64/tmp`). open() / stat() take both, so nothing fails until two
 * spellings of one directory are compared - and Hull compares canonical paths
 * everywhere (the tool and fs grants, "is this $HOME or above", the app
 * directory). realpath() also refuses a DOS path (`C:/x`, EOPNOTSUPP) and
 * reads `C:\x` as a relative name, though open() takes both. Measured on
 * Windows 11 with cosmocc 5.1.0: `hull build` found no source in a directory
 * holding app.lua, and tool.tmpdir() could not make its directory.
 *
 * What. On a Windows host only (the real host, never the test hook):
 *  - realpath() takes `X:/...`, `X:\...` and `//?/X:/...` as `/X/...`, a
 *    backslash as a separator (as open() does), and resolves a relative path
 *    against the drive-qualified working directory;
 *  - realpath() and getcwd() answer drive-qualified: `/C/msys64/tmp`, the
 *    system drive's root as `/C`. That is the 4.0.2 spelling, and it is
 *    unambiguous in the 5.x model (cosmo keeps `/C/x/...` qualified itself
 *    when the first component is one letter, so a drive-less answer never
 *    starts with one).
 * An answer that would not fit is a failure (ENAMETOOLONG / ERANGE), never
 * the other spelling. Elsewhere both are the libc functions unchanged.
 *
 * Upstream: jart/cosmopolitan#1557 (realpath() refuses C:/ paths and answers
 * drive-less, unlike open() and 4.0.2).
 * Scope: cosmo builds only (the Makefile force-includes this header under
 * COSMO), and only on a Windows host at run time; on every other host, and in
 * every native build, the libc pair is used unchanged.
 * Remove when: a cosmocc release (as the Makefile pins it) in which, on
 * Windows, realpath() and getcwd() of a relative path answer the
 * drive-qualified /C/... spelling and realpath() accepts C:/x and C:\x - the
 * issue's repro passes, built with -DHL_COSMO_PATH_NO_WRAP. Then drop this
 * header and its `-include` from the Makefile, and check that the cosmocc
 * Windows E2E (blob.init, `hull build`, the TypeScript pipeline) still passes
 * without it.
 *
 * Define HL_COSMO_PATH_NO_WRAP to compile a file against the raw libc pair. */
#ifndef HULL_SHARED_COSMO_PATH_H
#define HULL_SHARED_COSMO_PATH_H

#if defined(__COSMOPOLITAN__) && !defined(__ASSEMBLER__) && \
    !defined(HL_COSMO_PATH_NO_WRAP)

extern char *hl_cosmo__realpath(const char *, char *) __asm__("realpath");
extern char *hl_cosmo__getcwd(char *, __SIZE_TYPE__) __asm__("getcwd");
extern char *hl_cosmo__getenv(const char *) __asm__("getenv");
extern void *hl_cosmo__malloc(__SIZE_TYPE__) __asm__("malloc");
extern int *hl_cosmo__errno_location(void) __asm__("__errno_location");
extern const int __hostos;

#define HL_COSMO_PATH_MAX 1024   /* cosmo's PATH_MAX, on every host */
#define HL_COSMO_ERANGE 34
#define HL_COSMO_ENAMETOOLONG 36

static inline int hl_cosmo__alpha(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static inline int hl_cosmo__on_windows(void) { return (__hostos & 4) != 0; }

/* The drive `/` names, as cosmo's __getcosmosdrive() picks it. */
static inline char hl_cosmo__drive(void)
{
    static const char *const vars[] = { "COSMOSDRIVE", "SYSTEMDRIVE" };
    for (unsigned i = 0; i < 2; i++) {
        const char *v = hl_cosmo__getenv(vars[i]);
        if (v && hl_cosmo__alpha(v[0]) && v[1] == ':' && !v[2])
            return (v[0] >= 'a') ? (char)(v[0] - 'a' + 'A') : v[0];
    }
    return 'C';
}

/* Is `p` (absolute) already drive-qualified - `/X`, `/X/...` - or a
 * device / pipe path (`/?/...`, `//...`) that has no drive to add? */
static inline int hl_cosmo__qualified(const char *p)
{
    if (p[1] == '?' || p[1] == '/') return 1;
    return hl_cosmo__alpha(p[1]) && (p[2] == '/' || p[2] == '\0');
}

/* Qualify the absolute path in buf (capacity cap) in place: 0, or -1 when it
 * does not fit. A relative or already-qualified path is left as it is. */
static inline int hl_cosmo__qualify(char *buf, __SIZE_TYPE__ cap)
{
    if (buf[0] != '/' || hl_cosmo__qualified(buf)) return 0;
    __SIZE_TYPE__ n = __builtin_strlen(buf);
    int root = (n == 1);                      /* "/" -> "/C", not "/C/" */
    __SIZE_TYPE__ want = root ? 3 : n + 3;
    if (want > cap) return -1;
    if (!root) __builtin_memmove(buf + 2, buf, n + 1);
    buf[0] = '/';
    buf[1] = hl_cosmo__drive();
    if (root) buf[2] = '\0';
    return 0;
}

static inline char *hl_cosmo_getcwd(char *buf, __SIZE_TYPE__ size)
{
    if (!hl_cosmo__on_windows()) return hl_cosmo__getcwd(buf, size);
    char tmp[HL_COSMO_PATH_MAX + 2];
    if (!hl_cosmo__getcwd(tmp, HL_COSMO_PATH_MAX)) {
        /* The real error (ERANGE for a tiny buffer, ENOENT...). */
        return hl_cosmo__getcwd(buf, size);
    }
    if (hl_cosmo__qualify(tmp, sizeof tmp) != 0) {
        *hl_cosmo__errno_location() = HL_COSMO_ENAMETOOLONG;
        return 0;
    }
    __SIZE_TYPE__ n = __builtin_strlen(tmp) + 1;
    if (!buf) {
        /* glibc / cosmo extension: allocate (at least `size` bytes). */
        __SIZE_TYPE__ cap = size > n ? size : n;
        buf = (char *)hl_cosmo__malloc(cap);
        if (!buf) return 0;                  /* malloc set ENOMEM */
    } else if (n > size) {
        *hl_cosmo__errno_location() = HL_COSMO_ERANGE;
        return 0;
    }
    __builtin_memcpy(buf, tmp, n);
    return buf;
}

static inline char *hl_cosmo_realpath(const char *path, char *resolved)
{
    if (!hl_cosmo__on_windows() || !path || !path[0])
        return hl_cosmo__realpath(path, resolved);

    /* 1. One spelling for the input: "//?/X:/" and "X:" + separator as
     *    "/X/", backslashes as '/', a relative path under the qualified
     *    working directory. */
    char in[HL_COSMO_PATH_MAX + 8];
    __SIZE_TYPE__ n = 0;
    const char *p = path;
    if ((p[0] == '/' || p[0] == '\\') && (p[1] == '/' || p[1] == '\\') &&
        (p[2] == '?' || p[2] == '.') && (p[3] == '/' || p[3] == '\\') &&
        hl_cosmo__alpha(p[4]) && p[5] == ':' && (p[6] == '/' || p[6] == '\\'))
        p += 4;
    if (hl_cosmo__alpha(p[0]) && p[1] == ':' && (p[2] == '/' || p[2] == '\\')) {
        in[n++] = '/';
        in[n++] = p[0];
        p += 2;                               /* keep the separator */
    } else if (p[0] != '/' && p[0] != '\\') {
        if (!hl_cosmo_getcwd(in, sizeof in - 1)) return 0;
        n = __builtin_strlen(in);
        if (n > 0 && in[n - 1] != '/') in[n++] = '/';
    }
    for (; *p; p++) {
        if (n >= HL_COSMO_PATH_MAX) {
            *hl_cosmo__errno_location() = HL_COSMO_ENAMETOOLONG;
            return 0;
        }
        in[n++] = (*p == '\\') ? '/' : *p;
    }
    in[n] = '\0';

    /* 2. Resolve, then qualify the answer. */
    char out[HL_COSMO_PATH_MAX + 2];
    if (!hl_cosmo__realpath(in, out)) return 0;
    if (hl_cosmo__qualify(out, HL_COSMO_PATH_MAX) != 0) {
        *hl_cosmo__errno_location() = HL_COSMO_ENAMETOOLONG;
        return 0;
    }
    __SIZE_TYPE__ len = __builtin_strlen(out) + 1;
    if (!resolved) {
        resolved = (char *)hl_cosmo__malloc(len);
        if (!resolved) return 0;
    }
    /* A caller's buffer is PATH_MAX bytes (POSIX), and len <= PATH_MAX. */
    __builtin_memcpy(resolved, out, len);
    return resolved;
}

#define realpath hl_cosmo_realpath
#define getcwd hl_cosmo_getcwd

#endif /* __COSMOPOLITAN__ && !HL_COSMO_PATH_NO_WRAP */
#endif /* HULL_SHARED_COSMO_PATH_H */
