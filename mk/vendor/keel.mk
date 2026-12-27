# mk/vendor/keel.mk - Keel HTTP server library (git submodule) config.
# Extracted verbatim; the KEEL_EXTRA_* recipe forward-refs (HL_LTO/CFI) are
# deferred to recipe-run time. Included at the original position.

# ── Keel (external library) ─────────────────────────────────────────

# Keel is included as a git submodule in vendor/keel. Dropped from the
# link only when both HTTP halves are off - Keel ships the HTTP client
# (used by HL_ENABLE_HTTP_CLIENT=1) and the HTTP server (used by
# HL_ENABLE_HTTP_SERVER=1) together; the linker dead-strips the half
# that isn't referenced.
KEEL_DIR   ?= $(VENDDIR)/keel
KEEL_INC   := $(KEEL_DIR)/include
ifeq ($(HL_LINK_TLS),0)
KEEL_LIB   :=
else
KEEL_LIB   := $(KEEL_DIR)/libkeel.a
endif

# Keel's configured allocation alignment (keel/allocator.h, Keel's
# mk/alloc_alignment.mk). Keel fixes one KL_ALLOC_ALIGNMENT per library build
# and refuses to compile a TU against include/ alone: every Hull TU that
# includes a Keel header - linked or not (worker_db.c includes
# keel/thread_pool.h in a pure-compute build too) - needs the generated
# keel/alloc_config.h ahead of include/. `make -C keel alloc-alignment`
# evaluates the value for this compiler, writes that header and prints the
# value and its directory.
#
# Asked once per top-level make (~1 s) and exported, keyed by CC: a recursive
# make with the same compiler reuses it (no second query, no race on Keel's
# probe scratch file); one with another compiler (the cosmo per-arch builds)
# asks again. Only CC is passed: the value is the C library's allocation
# guarantee for the compiler's target (alignof(max_align_t)), which Hull's
# KEEL_EXTRA_CFLAGS (optimisation, LTO, CFI, hardening) do not change.
# A failed query sets no flags and stops nothing here (clean / fetch-* must
# work without a compiler): the first Keel-including compile then fails with
# Keel's own message. The archive rule checks libkeel.a was built with the
# same value, and Makefile purges every object when the value changes
# (HL_KEEL_ALLOC_STAMP).
#
# The inherited value is reused only while its generated header still
# exists: a `make clean` (Keel's clean removes build/alloc_config) between
# the parent's query and this make - `make coverage` runs $(MAKE) clean then
# $(MAKE) test, tests/e2e_build.sh runs make clean && make platform from
# `make e2e-build` - would otherwise leave every Keel-including compile
# pointing at a deleted directory. Asking again regenerates it.
#
# The query runs with MAKEFLAGS, GNUMAKEFLAGS and MFLAGS cleared. GNU make 4.4
# exports MAKEFLAGS to $(shell) commands, so the inner make inherited the
# outer one's mode: under `make -n` (and -t / -q) it printed its own echo
# commands instead of running them, the KL_ALLOC_ALIGNMENT= word never
# appeared, and every Keel-including compile lost its alignment flags. The
# outer command-line variables also reached it through MAKEFLAGS, which Keel's
# mk/alloc_alignment.mk refuses for its internal names. (GNU make 4.4 also
# exports command-line variables to $(shell) through the environment, which
# clearing MAKEFLAGS does not stop; KEEL_ALLOC_GEN_ROOT is passed on the
# query's own command line below, which overrides that.) MSYS2's make (4.4.1)
# hit it in the Windows source build's toolchain probe; GNU make 4.3 and
# Apple's 3.81 pass nothing to $(shell) and were not affected. Clearing them
# keeps the query what this comment promises: Keel's answer for CC alone.
#
# What the outer make was explicitly given still reaches the query: the
# compiler (CC, always passed) and Keel's two documented alignment knobs,
# KEEL_ALLOC_ALIGNMENT and KEEL_ALLOC_GUARANTEE, when they come from the
# command line or the environment. The archive sub-make below inherits them
# through MAKEFLAGS as every recipe does, so the query must see the same ones,
# or Hull's TUs and libkeel.a would be compiled with different alignments
# (`make KEEL_ALLOC_ALIGNMENT=4` gave Keel 4 and Hull 8 on every make before
# this). They are also part of the reuse key: a recursive make with other
# knobs asks again. KEEL_ALLOC_GEN_ROOT (where Keel writes the generated
# header; Keel takes it from the command line only, a relative path under
# build/) is forwarded from the command line only: passing an environment
# value on the query's command line would get past Keel's own refusal of it.
# Keel reports the directory relative to its root either way, so Hull's -I
# stays $(KEEL_DIR)/<that directory>.
HL_KEEL_ALLOC_KNOBS := $(foreach v,KEEL_ALLOC_ALIGNMENT KEEL_ALLOC_GUARANTEE,$(if $(filter command environment,$(firstword $(origin $(v)))),$(v)='$($(v))')) \
    $(if $(filter command,$(firstword $(origin KEEL_ALLOC_GEN_ROOT))),KEEL_ALLOC_GEN_ROOT='$(KEEL_ALLOC_GEN_ROOT)')
ifeq ($(HL_KEEL_ALLOC_FOR_CC)|$(if $(wildcard $(HL_KEEL_ALLOC_INCDIR)/keel/alloc_config.h),y),$(CC) $(HL_KEEL_ALLOC_KNOBS)|y)
# inherited from the parent make, same compiler and knobs, header still there
else
HL_KEEL_ALLOC_INFO := $(shell MAKEFLAGS= GNUMAKEFLAGS= MFLAGS= $(MAKE) -s --no-print-directory -C $(KEEL_DIR) alloc-alignment CC='$(CC)' $(HL_KEEL_ALLOC_KNOBS) 2>/dev/null)
HL_KEEL_ALLOC_VALUE := $(patsubst KL_ALLOC_ALIGNMENT=%,%,$(filter KL_ALLOC_ALIGNMENT=%,$(HL_KEEL_ALLOC_INFO)))
HL_KEEL_ALLOC_INCDIR := $(if $(HL_KEEL_ALLOC_VALUE),$(KEEL_DIR)/$(lastword $(HL_KEEL_ALLOC_INFO)))
# Asked of the filesystem, not $(wildcard): make caches directory listings,
# and the reuse test above may have listed this directory before the query
# made it.
ifneq ($(if $(HL_KEEL_ALLOC_INCDIR),$(shell test -f '$(HL_KEEL_ALLOC_INCDIR)/keel/alloc_config.h' && echo y)),)
HL_KEEL_ALLOC_FOR_CC := $(CC) $(HL_KEEL_ALLOC_KNOBS)
else
HL_KEEL_ALLOC_VALUE :=
HL_KEEL_ALLOC_INCDIR :=
$(warning Keel did not report KL_ALLOC_ALIGNMENT for CC='$(CC)'; Keel-including compiles will fail)
endif
export HL_KEEL_ALLOC_FOR_CC HL_KEEL_ALLOC_VALUE HL_KEEL_ALLOC_INCDIR
endif
HL_KEEL_ALLOC_CFLAGS := $(if $(HL_KEEL_ALLOC_VALUE),-I$(HL_KEEL_ALLOC_INCDIR) -DKL_ALLOC_ALIGNMENT=$(HL_KEEL_ALLOC_VALUE))

# Build Keel with mbedTLS backend
# Keel now detects the cosmo toolchain natively from CC and handles
# poll backend, .aarch64/ archive creation, etc.
MINIZ_DIR  := $(VENDDIR)/miniz

ifneq ($(KEEL_LIB),)
# NOTE: the per-request sealed-request snapshot (mprotect-RO, -DKEEL_SEAL_REQUEST)
# was a Keel v2.3.1-v2.7.1 feature that Keel REMOVED in v2.8.0; Keel 3.x reads
# KlHttpRequest fields directly (concrete struct) and no longer vendors
# sh_seal_arena. Hull therefore no longer passes KEEL_SEAL_REQUEST. See
# docs/security.md § 4e for the security-posture note and the possible
# Hull-side re-implementation (via hl_seal_arena) as a future follow-up.

# KEEL_OPT / KEEL_EXTRA_CFLAGS / KEEL_EXTRA_LDFLAGS are Keel's embedder hooks
# (keel >= 82affaa, artalis-io/keel#261). Before they existed Keel built at its
# own hardcoded -O2 and IGNORED the KEEL_EXTRA_* below entirely - those names
# were not referenced anywhere in Keel's tree - so Hull's optimization level,
# LTO and CFI flags all stopped at this line and never reached a single Keel
# TU, on any platform. See hull#461.
#
# KEEL_OPT is passed as $(HL_OPT) rather than Hull's EFFECTIVE level, which
# leaves DEBUG and TSAN behaving exactly as they do today: those modes pin
# their own -O in CFLAGS without touching HL_OPT, and Keel has never been
# built with Hull's sanitizer flags (deliberately - vendored TUs stay
# uninstrumented). What changes is only the case that was broken: a
# `make HL_OPT=-O0` now reaches Keel too.
# A DEBUG build builds Keel with KEEL_DEBUG: its execution-context checks
# (async.h "Three authorities") assert every kl_async_* caller, the
# --vm-thread hand-off included.
# cosmocc 5.0 renamed the per-architecture archivers (x86_64-unknown-cosmo-ar
# is now x86_64-linux-cosmo-ar, aarch64 likewise), and Keel's fat-cosmocc
# archive rule still names the old ones. Keel is vendored unchanged, so for a
# CC=cosmocc build its sub-make gets a PATH entry holding two forwarding
# wrappers under the old names. A single-arch cosmo build passes AR itself.
KEEL_COSMO_AR_SHIM := $(abspath $(BUILDDIR))/keel-cosmo-ar
ifneq ($(findstring cosmocc,$(notdir $(CC))),)
KEEL_PATH_PREFIX := PATH="$(KEEL_COSMO_AR_SHIM):$$PATH"
endif

$(KEEL_LIB): $(MBEDTLS_OBJS)
ifneq ($(KEEL_PATH_PREFIX),)
	@mkdir -p $(KEEL_COSMO_AR_SHIM) && for a in x86_64 aarch64; do \
	  printf '#!/bin/sh\nexec %s-linux-cosmo-ar "$$@"\n' "$$a" > $(KEEL_COSMO_AR_SHIM)/$$a-unknown-cosmo-ar && \
	  chmod 755 $(KEEL_COSMO_AR_SHIM)/$$a-unknown-cosmo-ar; done
endif
	$(KEEL_PATH_PREFIX) $(MAKE) -C $(KEEL_DIR) CC=$(CC) AR=$(AR) \
		KEEL_TLS=mbedtls MBEDTLS_DIR=$(abspath $(MBEDTLS_DIR)) MBEDTLS_CONFIG_FILE=hull_config.h \
		KEEL_COMPRESS=miniz MINIZ_DIR=$(CURDIR)/$(MINIZ_DIR) \
		KEEL_OPT="$(HL_OPT)" \
		KEEL_EXTRA_CFLAGS="$(if $(DEBUG),-DKEEL_DEBUG )$(HL_LTO_CFLAG) $(if $(HL_CFI_CFLAG),$(HL_CFI_CFLAG) $(HL_CFI_MODE) -fsplit-lto-unit) $(VENDOR_HARDEN)" \
		KEEL_EXTRA_LDFLAGS="$(HL_LTO_CFLAG) $(if $(HL_CFI_CFLAG),$(HL_CFI_CFLAG) -fsplit-lto-unit)"
	@grep -q -- '-DKL_ALLOC_ALIGNMENT=$(HL_KEEL_ALLOC_VALUE)$$' $(KEEL_DIR)/keel_alloc.mk || { \
	  echo "libkeel.a was built with another KL_ALLOC_ALIGNMENT than Hull compiles with ($(HL_KEEL_ALLOC_VALUE)): $$(cat $(KEEL_DIR)/keel_alloc.mk 2>/dev/null | tail -1)"; \
	  rm -f $@; exit 1; }
endif
