# CLOBBERS: a call outside the bracket may write the flags.
	.text
	.globl __get_tls_rbx
__get_tls_rbx:
	call 1f
	ret
1:	ret
