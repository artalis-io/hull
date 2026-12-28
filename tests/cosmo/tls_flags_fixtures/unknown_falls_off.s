# UNRECOGNISED: control runs past the function's last instruction.
	.text
	.globl __get_tls_r12
__get_tls_r12:
	mov %fs:0x30,%r12
	.globl after
after:
	ret
# EXPECT: falls off the end
