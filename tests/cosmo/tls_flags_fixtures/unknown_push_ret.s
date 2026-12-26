# UNRECOGNISED: push + ret is an indirect jump to a pushed address (here a
# relocated lea of code elsewhere), so ret does not return to the caller.
	.text
	.globl __get_tls_rcx
__get_tls_rcx:
	lea clob_ext(%rip),%rax
	push %rax
	ret
# EXPECT: relocated lea
