	.text
	.globl __get_tls_rdx
__get_tls_rdx:
	pushfq
	cmpxchgq %rdx, %rcx
	popfq
	ret
# A whole-mnemonic match: "cmp" once matched cmpxchg as a flag writer.
# EXPECT: instruction cmpxchg
