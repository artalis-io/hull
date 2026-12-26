# UNRECOGNISED: a push outside any bracket moves the stack a ret reads.
	.text
	.globl __get_tls_rbx
__get_tls_rbx:
	push %rbx
	pop %rbx
	ret
# EXPECT: push at 0 (moves the stack ret reads)
