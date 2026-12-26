# CLOBBERS (invalid): returns with the pushed flags still on the stack.
	.text
	.globl __get_tls_r8
__get_tls_r8:
	pushfq
	ret
