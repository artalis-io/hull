# PRESERVES: every path from the pushfq to a ret restores the flags first, and
# the flag-writing tests run inside the bracket (Hull's override has this shape).
	.text
	.globl __get_tls_rax
__get_tls_rax:
	pushfq
	testb $1,%al
	jne 1f
	test $0xc,%eax
	jne 2f
	popfq
	ret
1:	call 3f
	popfq
	ret
2:	popfq
	ret
3:	ret
