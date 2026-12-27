	.text
	.globl __get_tls_rax
__get_tls_rax:
	ret $8
# EXPECT: only a plain ret
