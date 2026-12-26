# UNRECOGNISED: a store to an absolute address inside the bracket is a memory
# write the analyser does not follow.
	.text
	.globl __get_tls_rdi
__get_tls_rdi:
	pushfq
	movq %rdi,0x10
	popfq
	ret
# EXPECT: writing 0x10
