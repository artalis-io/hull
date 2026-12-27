/*
 * Reference image for scripts/check_cosmo_tls_flags.sh `image`: links Hull's
 * flag-preserving TLS helpers (src/hull/shared/cosmo_tls_flags.c, built with
 * -DHL_COSMO_TLS_HELPERS) and keeps every one of them, so the gate can check a
 * linked hull's helpers are exactly these, instruction for instruction.
 *
 *   x86_64-unknown-cosmo-cc -O2 -DHL_COSMO_TLS_HELPERS -o ref.com \
 *       tests/cosmo/tls_flags_reference.c src/hull/shared/cosmo_tls_flags.c
 */
#include <stdio.h>

#define HL_TLS_REGS(X) X(rax) X(rbx) X(rcx) X(rdx) X(rdi) X(rsi) X(rbp) \
    X(r8) X(r9) X(r10) X(r11) X(r12) X(r13) X(r14) X(r15)
#define HL_DECL(r) extern void __get_tls_##r(void); extern void __add_tls_##r(void);
HL_TLS_REGS(HL_DECL)
/* The slow path calls this weak libcosmo function; a hull that links it
 * resolves the call to it, so the reference must as well. */
extern void __tls_foreign_slow(void);
#define HL_KEEP(r) (void (*)(void))__get_tls_##r, (void (*)(void))__add_tls_##r,
static void (*volatile const keep[])(void) = { HL_TLS_REGS(HL_KEEP) __tls_foreign_slow };

int main(void)
{
    printf("%u TLS helpers kept\n", (unsigned)(sizeof keep / sizeof keep[0]));
    return 0;
}
