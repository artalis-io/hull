# UNRECOGNISED: an indirect jump goes where the analyser cannot follow.
	.text
	.globl __get_tls_r10
__get_tls_r10:
	pushfq
	popfq
	jmp *%r10
# EXPECT: indirect jmp
