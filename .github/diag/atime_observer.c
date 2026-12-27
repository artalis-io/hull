/* DIAGNOSTIC (#1375): one file access per process; the caller reads the
 * access time through Windows (GetLastAccessTime), never through stat(). */
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/time.h>
int main(int argc, char **argv)
{
    if (argc < 3) return 2;
    const char *m = argv[1], *p = argv[2];
    char c[8];
    int f;
    if (!strcmp(m, "mk")) {
        f = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0600);
        if (f < 0 || write(f, "hello", 5) != 5) return 1;
        close(f);
        struct timeval t[2] = {{time(0) - 172800, 0}, {time(0) - 172800, 0}};
        return utimes(p, t);
    }
    if (!strcmp(m, "stat")) { struct stat s; return stat(p, &s); }
    if (!strcmp(m, "fdread") || !strcmp(m, "blobflags")) {
        int fl = O_RDONLY;
        if (!strcmp(m, "blobflags")) fl |= O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
        f = open(p, fl);
        if (f < 0) return 1;
        if (!strcmp(m, "blobflags")) { struct stat s; fstat(f, &s); }
        ssize_t r = read(f, c, 5); (void)r;
        close(f);
        return 0;
    }
    if (!strcmp(m, "noatime")) {
        f = open(p, O_RDONLY | O_NOATIME);
        if (f < 0) { printf("errno=%d", errno); return 1; }
        ssize_t r = read(f, c, 5); (void)r;
        close(f);
        return 0;
    }
    return 2;
}
