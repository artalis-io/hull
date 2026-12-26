	.text
	.globl __get_tls_rax
__get_tls_rax:
	pushfw
	pushfq
	xorl %eax,%eax
	popfw
	popfq
	ret
# EXPECT: 16/32-bit pushfw
