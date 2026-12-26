# UNRECOGNISED: overwriting the return address at (%rsp) redirects ret,
# with no pushf bracket open (no relocation involved: a register value).
	.text
	.globl __get_tls_rdx
__get_tls_rdx:
	mov %rdi,(%rsp)
	ret
# EXPECT: writing (%rsp)
