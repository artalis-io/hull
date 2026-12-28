	.text
	.globl __get_tls_rcx
__get_tls_rcx:
	.byte 0x66,0xc3
# EXPECT: instruction retw
