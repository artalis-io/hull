	.text
	.globl __get_tls_rdx
__get_tls_rdx:
	pushfq
	movw %ax,%ss
	mov %eax,%fs
	popfq
	ret
# EXPECT: writing a segment register
