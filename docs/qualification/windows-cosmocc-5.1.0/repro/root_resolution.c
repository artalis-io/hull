#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <unistd.h>
static void rp(const char *p){ char b[PATH_MAX]; printf("  realpath(%s)=%s\n", p, realpath(p,b)?b:"FAIL"); }
int main(void){ char c[PATH_MAX]; printf("  cwd=%s HOME=%s\n", getcwd(c,sizeof c)?c:"?", getenv("HOME")?getenv("HOME"):"(unset)");
 rp("/"); rp("/tmp"); rp("."); if(getenv("HOME")) rp(getenv("HOME")); rp("/C"); rp("/X"); return 0; }
