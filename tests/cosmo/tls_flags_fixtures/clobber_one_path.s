# CLOBBERS: one branch target leaves the bracket and then tests.
	.text
	.globl __get_tls_rdi
__get_tls_rdi:
	pushfq
	testb $1,%dil
	jne 1f
	popfq
	ret
1:	popfq
	test %edi,%edi
	ret
