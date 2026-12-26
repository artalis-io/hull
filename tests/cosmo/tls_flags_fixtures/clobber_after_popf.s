# CLOBBERS: the bracket closes before the flag write.
	.text
	.globl __get_tls_rsi
__get_tls_rsi:
	pushfq
	popfq
	cmp $0,%esi
	ret
