# CLOBBERS: libcosmo 5.1.0's shape - a test outside any pushf bracket.
	.text
	.globl __get_tls_rcx
__get_tls_rcx:
	testb $1,%cl
	jne 1f
	mov %fs:0x30,%rcx
	ret
1:	mov %gs:0x30,%rcx
	ret
