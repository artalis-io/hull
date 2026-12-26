	.text
	.globl __get_tls_rax
__get_tls_rax:
	pushfq
	leaq 8(%rsp), %rax
	xaddq %rsp, %rax
	popfq
	ret
# EXPECT: instruction xadd
