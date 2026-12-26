	.text
	.globl __get_tls_rcx
__get_tls_rcx:
	.byte 0x66
	jmp 1f
1:	ret
# EXPECT: instruction data16
