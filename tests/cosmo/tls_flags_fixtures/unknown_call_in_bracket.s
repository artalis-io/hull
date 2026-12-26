# UNRECOGNISED: a call inside the bracket runs code that may move %rsp or the
# saved slot.
	.text
	.globl __get_tls_r14
__get_tls_r14:
	pushfq
	call 1f
	popfq
	ret
1:	addq $8,%rsp
	ret
# EXPECT: call at 1 inside a pushf bracket
