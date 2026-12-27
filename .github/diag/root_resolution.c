/* DIAGNOSTIC (#1375): how this process resolves the root, its cwd and its home. */
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <unistd.h>
static void rp(const char *t, const char *p)
{
    char b[PATH_MAX];
    printf("  %-10s %-36s -> %s\n", t, p ? p : "(null)", p && realpath(p, b) ? b : "FAIL");
}
int main(void)
{
    char c[PATH_MAX];
    printf("root_resolution: cwd=%s\n", getcwd(c, sizeof c) ? c : "FAIL");
    rp("root", "/"); rp("root-dot", "/."); rp("cwd", "."); rp("tmp", "/tmp");
    rp("C", "/C"); rp("D", "/D"); rp("c", "/c"); rp("d", "/d");
    rp("HOME", getenv("HOME")); rp("USERPROF", getenv("USERPROFILE"));
    rp("TMP", getenv("TMP")); rp("TEMP", getenv("TEMP"));
    return 0;
}
