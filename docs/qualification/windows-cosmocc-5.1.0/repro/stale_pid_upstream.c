// cosmocc -o stale_pid.com stale_pid.c
//   stale_pid.com child <file>   write getpid() and the Win32 process id to <file>, then sleep
//   stale_pid.com check <pid>    print kill(pid, 0) and whether the
//                                 C:\ProgramData\cosmo\sig\...\<pid>.pid file exists
#define _COSMO_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libc/nt/process.h>  // GetCurrentProcessId
int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "child")) {
    FILE *f = fopen(argv[2], "w");
    fprintf(f, "%d %u\n", getpid(), GetCurrentProcessId());
    fclose(f);
    sleep(600);
    return 0;
  }
  if (argc == 3 && !strcmp(argv[1], "check")) {
    int pid = atoi(argv[2]);
    char p[128];
    snprintf(p, sizeof p, "/C/ProgramData/cosmo/sig/%d/%d.pid",
             (pid & 0x000ff800) >> 11, pid);
    errno = 0;
    int rc = kill(pid, 0);
    printf("kill(%d, 0) = %d errno=%d; %s %s\n", pid, rc, rc ? errno : 0, p,
           access(p, F_OK) == 0 ? "exists" : "absent");
    return 0;
  }
  return 2;
}
