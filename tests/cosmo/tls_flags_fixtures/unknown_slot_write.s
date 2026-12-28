# UNRECOGNISED: a write through %rsp overwrites the saved flags.
	.text
	.globl __get_tls_r13
__get_tls_r13:
	pushfq
	movq $0,(%rsp)
	popfq
	ret
# EXPECT: writing (%rsp)
