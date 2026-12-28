# UNRECOGNISED: an instruction the analyser does not classify (rdtsc writes no
# flags, but the analyser must not assume so for an unknown one).
	.text
	.globl __get_tls_r9
__get_tls_r9:
	pushfq
	popfq
	rdtsc
	ret
# EXPECT: instruction rdtsc
