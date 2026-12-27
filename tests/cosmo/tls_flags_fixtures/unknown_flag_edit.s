# UNRECOGNISED: the saved flags are popped, edited and pushed back, so popf
# loads something else (the reviewer's shape; balanced depth is not enough).
	.text
	.globl __get_tls_rbp
__get_tls_rbp:
	pushfq
	popq %rbp
	andq $-2,%rbp
	pushq %rbp
	popfq
	ret
# EXPECT: pop at 1 inside a pushf bracket
