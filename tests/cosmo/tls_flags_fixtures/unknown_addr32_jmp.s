	.text
	.globl __get_tls_rcx
__get_tls_rcx:
	pushfq
	.byte 0x67
	jmp 2f
	popfq
	ret
2:	xorl %ecx,%ecx
	popfq
	popfq
	ret
# EXPECT: instruction addr32
