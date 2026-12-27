/*
 * cosmo_tls_flags.c - flag-preserving thread-local-storage helpers for
 * cosmocc 5.x x86_64 builds (jart/cosmopolitan#1558).
 *
 * cosmocc 5.x compiles x86_64 code with -mno-tls-direct-seg-refs and runs
 * its tlscc pass over the compiler's assembly, which rewrites every
 * `mov %fs:0, %reg` into `call __get_tls_<reg>` (and `add %fs:0, %reg`
 * into `call __add_tls_<reg>`). GCC emitted those instructions believing
 * the TLS load leaves EFLAGS alone - `mov` does - so it may schedule a
 * `test` before the load and the `jcc` after it. libcosmo's helpers
 * (tlsasm.o) clobber EFLAGS with their own `test`s, so such a branch goes
 * the wrong way: on Windows the helper returns ZF=0 and the branch is
 * always taken. Hull hit it in hl_fs_charge, js_call_enter and
 * js_worker_call_enter (every fs / blob call refused as over budget on
 * Windows).
 *
 * This file defines every symbol tlsasm.o exports, with the same code,
 * except that each __get_tls_<reg> saves and restores EFLAGS around its
 * body. With all of them defined here the linker never pulls tlsasm.o
 * (a single archive member), so there is exactly one definition. The
 * __add_tls_<reg> helpers are unchanged: they replace an `add`, which
 * GCC already treats as clobbering EFLAGS; they are here only because
 * they share tlsasm.o.
 *
 * The bodies mirror cosmocc 5.1.0's tlsasm.o instruction for instruction
 * (pushfq / popfq added). They are written so tlscc's textual match
 * ("%fs:0, %<reg>") never sees them.
 *
 * Upstream: jart/cosmopolitan#1558 (tlscc's __get_tls_<reg> clobbers EFLAGS).
 * Scope: the x86_64 half of a cosmo build whose toolchain has tlscc (5.x).
 * Only a cosmocc 5.x x86_64 compile defines HL_COSMO_TLS_HELPERS (the Makefile
 * probes the toolchain for tlscc); 4.0.2 has no such helpers and this file
 * compiles empty, as it does for aarch64. Measured 2026-12-26 with the repro
 * in tests/cosmo/tls_flags_repro: miscompiled on Windows 11, correct on Linux
 * x86-64 (there the helper's flags do not reach the branch); macOS x86-64 not
 * measured. The override is linked on every host: it only adds the save and
 * restore.
 * Remove when BOTH of these give positive evidence that the toolchain is
 * fixed, for the cosmocc the Makefile pins (both run in CI on every cosmocc pin
 * bump):
 *  - `scripts/check_cosmo_tls_flags.sh upstream <toolchain>/libcosmo.a`
 *    shows that every one of the toolchain's own helpers preserves EFLAGS
 *    (the cosmo CI job's "Upstream TLS helpers" step; it analyses upstream's
 *    archive members as shipped and never reads this file) - or reports
 *    CHANGED (no helper shown to clobber; a fix shaped like this file's, with
 *    a register-saving slow path, lands there) and a review by hand shows
 *    each unrecognised helper preserving it. The analysis fails closed: an
 *    unreviewed "unrecognised" is not a fix. And
 *  - the toolchain-only build of tests/cosmo/tls_flags_repro prints "ok" on
 *    Windows (cosmocc-windows-e2e.yml, "TLS helpers on Windows"). On its own
 *    this is only a failure no longer showing - the compiler may simply have
 *    scheduled the code differently - so it never suffices alone.
 * Then delete this file, its Makefile lines (HL_COSMO_TLS_HELPERS and
 * COSMO_TLS_FLAGS_OBJ) and the image gate, keeping the upstream report.
 */
#if defined(__COSMOPOLITAN__) && defined(__x86_64__) && defined(HL_COSMO_TLS_HELPERS)

__asm__(
    "\t.macro hl_get_tls r, d\n"
    "\t.section .privileged.__get_tls_\\r,\"ax\",@progbits\n"
    "\t.globl __get_tls_\\r\n"
    "\t.type __get_tls_\\r,@function\n"
    "\t.p2align 4\n"
    "__get_tls_\\r:\n"
    "\tpushfq\n"
    "\ttestb $1,__tls_foreign(%rip)\n"
    "\tjne 4f\n"
    "\tmov __hostos(%rip),%\\d\n"
    "\ttest $0xc,%\\d\n"
    "\tjne 1f\n"
    "\tmov %fs:0x30,%\\r\n"
    "\tpopfq\n"
    "\tret\n"
    "1:\ttest $4,%\\d\n"
    "\tjne 2f\n"
    "\tmov %gs:0x30,%\\r\n"
    "\tpopfq\n"
    "\tret\n"
    "2:\tmov __tls_index(%rip),%\\d\n"
    "\tmov %gs:0x1480(,%\\r,8),%\\r\n"
    "\tpopfq\n"
    "\tret\n"
    "4:\tmov %fs:0x30,%\\r\n"
    "\tcmp %fs:0x0,%\\r\n"
    "\tje 5f\n"
    "\tmovslq __tls_index(%rip),%\\r\n"
    "\tmov %fs:(%\\r),%\\r\n"
    "\ttest %\\r,%\\r\n"
    "\tje 6f\n"
    "5:\tpopfq\n"
    "\tret\n"
    "6:\tsub $8,%rsp\n"
    "\tcall hl_cosmo_get_tls_slow\n"
    "\tpop %\\r\n"
    "\tpopfq\n"
    "\tret\n"
    "\t.size __get_tls_\\r,.-__get_tls_\\r\n"
    "\t.endm\n"

    "\t.macro hl_add_tls r, s, sd\n"
    "\t.section .privileged.__add_tls_\\r,\"ax\",@progbits\n"
    "\t.globl __add_tls_\\r\n"
    "\t.type __add_tls_\\r,@function\n"
    "\t.p2align 4\n"
    "__add_tls_\\r:\n"
    "\ttestb $1,__tls_foreign(%rip)\n"
    "\tjne 3f\n"
    "\ttestb $0xc,__hostos(%rip)\n"
    "\tjne 1f\n"
    "\tadd %fs:0x30,%\\r\n"
    "\tret\n"
    "1:\ttestb $4,__hostos(%rip)\n"
    "\tjne 2f\n"
    "\tadd %gs:0x30,%\\r\n"
    "\tret\n"
    "2:\tpush %\\s\n"
    "\tmov __tls_index(%rip),%\\sd\n"
    "\tadd %gs:0x1480(,%\\s,8),%\\r\n"
    "\tpop %\\s\n"
    "\tret\n"
    "3:\tpush %\\s\n"
    "\tcall __get_tls_\\s\n"
    "\tadd %\\s,%\\r\n"
    "\tpop %\\s\n"
    "\tret\n"
    "\t.size __add_tls_\\r,.-__add_tls_\\r\n"
    "\t.endm\n"

    /* The slow path: every register the caller may hold live is saved
       (flags included), __tls_foreign_slow computes the pointer, and it
       is handed back through the slot the caller reserved (sub $8). */
    "\t.section .privileged,\"ax\",@progbits\n"
    "\t.p2align 4\n"
    "hl_cosmo_get_tls_slow:\n"
    "\tpush %rbp\n"
    "\tmov %rsp,%rbp\n"
    "\tpush %rax\n\tpush %rcx\n\tpush %rdx\n\tpush %rsi\n\tpush %rdi\n"
    "\tpush %r8\n\tpush %r9\n\tpush %r10\n\tpush %r11\n"
    "\tpushfq\n"
    "\tsub $0x100,%rsp\n"
    "\tand $-16,%rsp\n"
    "\t.irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n"
    "\tmovdqu %xmm\\n,\\n*16(%rsp)\n"
    "\t.endr\n"
    "\tcall __tls_foreign_slow\n"
    "\tmov %rax,0x10(%rbp)\n"
    "\t.irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n"
    "\tmovdqu \\n*16(%rsp),%xmm\\n\n"
    "\t.endr\n"
    "\tlea -0x50(%rbp),%rsp\n"
    "\tpopfq\n"
    "\tpop %r11\n\tpop %r10\n\tpop %r9\n\tpop %r8\n"
    "\tpop %rdi\n\tpop %rsi\n\tpop %rdx\n\tpop %rcx\n\tpop %rax\n"
    "\tpop %rbp\n"
    "\tret\n"
    "\t.size hl_cosmo_get_tls_slow,.-hl_cosmo_get_tls_slow\n"

    "\thl_get_tls rax, eax\n\thl_get_tls rbx, ebx\n\thl_get_tls rcx, ecx\n"
    "\thl_get_tls rdx, edx\n\thl_get_tls rdi, edi\n\thl_get_tls rsi, esi\n"
    "\thl_get_tls rbp, ebp\n\thl_get_tls r8, r8d\n\thl_get_tls r9, r9d\n"
    "\thl_get_tls r10, r10d\n\thl_get_tls r11, r11d\n\thl_get_tls r12, r12d\n"
    "\thl_get_tls r13, r13d\n\thl_get_tls r14, r14d\n\thl_get_tls r15, r15d\n"

    /* Scratch register as in tlsasm.o: rcx for rax, rax for the rest. */
    "\thl_add_tls rax, rcx, ecx\n\thl_add_tls rbx, rax, eax\n"
    "\thl_add_tls rcx, rax, eax\n\thl_add_tls rdx, rax, eax\n"
    "\thl_add_tls rdi, rax, eax\n\thl_add_tls rsi, rax, eax\n"
    "\thl_add_tls rbp, rax, eax\n\thl_add_tls r8, rax, eax\n"
    "\thl_add_tls r9, rax, eax\n\thl_add_tls r10, rax, eax\n"
    "\thl_add_tls r11, rax, eax\n\thl_add_tls r12, rax, eax\n"
    "\thl_add_tls r13, rax, eax\n\thl_add_tls r14, rax, eax\n"
    "\thl_add_tls r15, rax, eax\n"

    "\t.weak __tls_foreign_slow\n"
    "\t.purgem hl_get_tls\n"
    "\t.purgem hl_add_tls\n"
    "\t.text\n");

#else
/* ISO C forbids an empty translation unit. */
typedef int hl_cosmo_tls_flags_unused;
#endif
