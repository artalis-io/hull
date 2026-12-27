# UNRECOGNISED: a call outside the bracket is not followed. What it does to
# EFLAGS is not in this function, so it is neither a clobber nor a preserve:
# a fixed helper calling a flag-preserving local routine must not read as
# #1558 still open.
	.text
	.globl __get_tls_rbx
__get_tls_rbx:
	call 1f
	ret
1:	ret
# EXPECT: (not followed)
