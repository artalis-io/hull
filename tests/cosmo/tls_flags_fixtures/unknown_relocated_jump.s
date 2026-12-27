# UNRECOGNISED: in an object file a jump to an undefined symbol disassembles as
# a jump to the next instruction; its relocation shows the real target.
	.text
	.globl __get_tls_r15
__get_tls_r15:
	pushfq
	cmpb $0,__tls_foreign(%rip)
	popfq
	jne slowpath_ext
	mov %fs:0x30,%r15
	ret
# EXPECT: relocated jne
