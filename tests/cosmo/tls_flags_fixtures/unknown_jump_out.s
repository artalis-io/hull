# UNRECOGNISED: a jump to code outside the function.
	.text
	.globl elsewhere
elsewhere:
	ret
	.globl __get_tls_r11
__get_tls_r11:
	jmp elsewhere
# EXPECT: outside the function
