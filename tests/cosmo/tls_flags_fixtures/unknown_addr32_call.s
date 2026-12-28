	.text
	.globl __get_tls_rax
__get_tls_rax:
	pushfq
	.byte 0x67
	call 1f
	popfq
	ret
1:	movq $0, 8(%rsp)
	ret
# EXPECT: instruction addr32
