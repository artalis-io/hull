# UNRECOGNISED: a jump to code outside the function. The target is a
# file-local label in the same section, so every assembler resolves it
# without a relocation (a global one gets one under clang's assembler, and
# the verdict would be "relocated jmp" instead).
	.text
.Lelsewhere:
	ret
	.globl __get_tls_r11
__get_tls_r11:
	jmp .Lelsewhere
# EXPECT: outside the function
