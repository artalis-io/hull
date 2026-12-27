# PRESERVES: every path from the pushfq to a ret restores the flags first, and
# the flag-writing tests run inside the bracket (the shape of Hull's fast path).
	.text
	.globl __get_tls_rax
__get_tls_rax:
	pushfq
	testb $1,%al
	jne 1f
	test $0xc,%eax
	jne 2f
	mov %fs:0x30,%rax
	popfq
	ret
1:	cmp $0,%eax
	popfq
	ret
2:	popfq
	ret
