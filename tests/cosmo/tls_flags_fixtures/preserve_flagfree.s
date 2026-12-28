# PRESERVES: no instruction writes the flags at all (a possible upstream fix).
	.text
	.globl __get_tls_rdx
__get_tls_rdx:
	mov %fs:0x30,%rdx
	ret
