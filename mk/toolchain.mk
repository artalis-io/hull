# mk/toolchain.mk - the cosmocc toolchain policy, in one place.
#
# Policy (docs/cosmocc_toolchain_policy.md):
#   - cosmocc 5.1.0 is the release-qualified toolchain. A Hull build with any
#     other cosmocc stops at parse time (scripts/check_cosmocc_identity.sh).
#   - cosmocc 4.0.2 is a historical differential-testing reference only.
#   - Every other version, a later 5.x included, is unqualified until it has
#     been assessed and its identity is recorded here.
#   - An experiment with an unqualified toolchain is declared, never silent:
#     `make CC=cosmocc HL_TOOLCHAIN_EXPERIMENT="<reason>"` builds, warns, and
#     stamps the binary (`hull version`, `hull doctor` report UNQUALIFIED); the
#     release workflow refuses a stamped artifact.
#
# Identity is the toolchain's two libcosmo.a archives (one per arch), not the
# version string: 5.x releases can share a GCC version, and libcosmo.a is what
# carries the runtime fixes and regressions Hull qualifies against (the TLS
# helpers of jart/cosmopolitan#1558, the drive spelling of #1557). The driver's
# `--version` must also name the expected GCC, which catches a tree whose
# compiler and libraries come from different releases.
#
# The values are `override`: a make command line cannot redefine what is
# qualified (that is what HL_TOOLCHAIN_EXPERIMENT is for). Moving to a new
# cosmocc = qualify it, then change the block below. The CI
# workflows and the build container repeat the version + zip SHA-256 (GitHub
# needs them before checkout); scripts/check_toolchain_pins.sh fails CI when
# any copy differs from this file.

# The release-qualified toolchain.
override HL_COSMOCC_VERSION             := 5.1.0
override HL_COSMOCC_ZIP_SHA256          := 5b315854a1700760dbb9bd4b0278e924b55cbc368d233cce429c7e6d0ea2ca69
override HL_COSMOCC_GCC_VERSION         := 16.2.0
override HL_COSMOCC_LIBCOSMO_X86_64     := c6a5152d7c62342fdad28e96616719e699443e6422eff3550c250264da0698fd
override HL_COSMOCC_LIBCOSMO_AARCH64    := 880795a3816ac2588c12d699fad4dcd325b497d70964bf5f0335a1b7e8adfe43

# The historical differential-testing reference: recognised only to name it in
# the refusal. Building with it needs HL_TOOLCHAIN_EXPERIMENT like any other.
override HL_COSMOCC_REF_VERSION          := 4.0.2
override HL_COSMOCC_REF_LIBCOSMO_X86_64  := d24abcb2cbdf7aa9cdde0fb09a62964527370070c21d8741413bb7c530d31f31
override HL_COSMOCC_REF_LIBCOSMO_AARCH64 := 79dce1495557f27afc4053800f4ad11ef5445cd37a80c1e5417c2884b4040af4
