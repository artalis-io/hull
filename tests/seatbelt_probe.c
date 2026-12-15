/*
 * seatbelt_probe - ask macOS whether a running process's Seatbelt profile
 * allows an operation, without the process doing it (Q1 of the hardware
 * security assessment; tests/e2e_seatbelt.sh).
 *
 *   seatbelt_probe PID OPERATION [PATH]
 *
 * Exit 0 allow, 1 deny, 2 error. Uses sandbox_check(), a private
 * libsystem_sandbox entry point Apple's own tools use; SANDBOX_CHECK_NO_REPORT
 * keeps a deny out of the system log.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
/* Private libsystem_sandbox API (used by Apple's own tools). */
extern int sandbox_check(pid_t pid, const char *operation, int type, ...);
extern const int SANDBOX_CHECK_NO_REPORT;
enum { SB_FILTER_NONE = 0, SB_FILTER_PATH = 1 };
int main(int argc, char **argv) {
    if (argc < 3) return 2;
    pid_t pid = (pid_t)atoi(argv[1]);
    int r = argc > 3 ? sandbox_check(pid, argv[2], SB_FILTER_PATH | SANDBOX_CHECK_NO_REPORT, argv[3])
                     : sandbox_check(pid, argv[2], SB_FILTER_NONE | SANDBOX_CHECK_NO_REPORT);
    printf("%s %s%s%s -> %s\n", argv[1], argv[2], argc > 3 ? " " : "", argc > 3 ? argv[3] : "",
           r == 0 ? "allow" : r == 1 ? "deny" : "error");
    return r == 0 ? 0 : r == 1 ? 1 : 2;
}
