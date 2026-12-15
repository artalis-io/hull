/*
 * scope_peer - an outside peer for the Landlock-scope release gate
 * (tests/e2e_sandbox_gates.sh): listens on the abstract unix socket NAME,
 * accepting and closing connections, and is the target of a signal probe.
 * It ignores SIGCONT and runs until killed (or for 120 s at most).
 *
 *   scope_peer NAME
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc != 2 || strlen(argv[1]) == 0 || strlen(argv[1]) > 100) return 2;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    size_t n = strlen(argv[1]);
    memcpy(a.sun_path + 1, argv[1], n);
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&a,
                      (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n)) != 0
        || listen(l, 8) != 0) {
        perror("scope_peer");
        return 1;
    }
    signal(SIGCONT, SIG_IGN);
    alarm(120);
    puts("ready");
    fflush(stdout);
    for (;;) {
        int c = accept(l, NULL, NULL);
        if (c >= 0) close(c);
    }
}
