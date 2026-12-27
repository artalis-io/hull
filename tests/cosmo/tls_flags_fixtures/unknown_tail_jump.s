# UNRECOGNISED: a tail jump to code outside the helper (here unresolved).
	.text
	.globl __get_tls_rsi
__get_tls_rsi:
	jmp somewhere_else
	ret
# EXPECT: relocated jmp
