# Hull - Makefile
#
# Builds Hull with QuickJS and Lua 5.4 runtimes.
# Vendors: QuickJS, Lua, Keel (linked as library).
#
# Usage:
#   make              # build hull binary (both runtimes)
#   make RUNTIME=js   # build with QuickJS runtime only
#   make RUNTIME=lua  # build with Lua runtime only
#   make test         # build and run tests
#   make debug        # debug build with ASan + UBSan
#   make msan         # MSan + UBSan (requires clang, Linux only)
#   make e2e          # end-to-end tests (JS + Lua runtimes)
#   make CC=cosmocc   # build with Cosmopolitan C (APE)
#   make clean        # remove build artifacts
#
# SPDX-License-Identifier: AGPL-3.0-or-later

CC      ?= cc
AR      ?= ar

# Runtime selection: "all" (default), "js", or "lua"
RUNTIME ?= all

# Detect Cosmopolitan toolchain (cosmocc, x86_64-unknown-cosmo-cc, etc.)
ifneq ($(findstring cosmo,$(CC)),)
  COSMO := 1
endif

# ── cosmocc toolchain policy (mk/toolchain.mk) ──────────────────────
#
# A cosmo build uses the release-qualified cosmocc, or says loudly that it
# does not: the driver's tree is identified (scripts/check_cosmocc_identity.sh:
# its libcosmo.a pair + GCC version) before anything compiles. Anything else
# stops here unless HL_TOOLCHAIN_EXPERIMENT="<reason>" declares an experiment,
# which builds, warns, and stamps cmd_version.o / cmd_doctor.o (through
# build/hull_toolchain_stamp.h: cosmocc refuses a -D with spaces) so `hull
# version` and `hull doctor` report the toolchain UNQUALIFIED. Goals that build
# nothing skip the check.
include mk/toolchain.mk
# The goals that build nothing: the same set the parse-time purges treat as
# inert (lint, help, every check-% gate but check-hardening, which builds), plus
# clean and the fetchers. check-toolchain-stamp is the exception: it prints the
# stamp, so it is what the policy test drives.
HL_TOOLCHAIN_NOBUILD_GOALS := $(filter-out check-hardening check-toolchain-stamp,\
    $(filter clean distclean fetch-% lint lint-lua lint-js help check-%,$(MAKECMDGOALS)))
HL_TOOLCHAIN_STATUS_VAL := unchecked
HL_TOOLCHAIN_ID_VAL := system compiler (no toolchain policy)
ifdef COSMO
ifneq ($(filter-out $(HL_TOOLCHAIN_NOBUILD_GOALS),$(or $(MAKECMDGOALS),all)),)
HL_COSMOCC_ID := $(shell sh scripts/check_cosmocc_identity.sh '$(CC)' \
    $(HL_COSMOCC_GCC_VERSION) $(HL_COSMOCC_LIBCOSMO_X86_64) $(HL_COSMOCC_LIBCOSMO_AARCH64) \
    $(HL_COSMOCC_REF_LIBCOSMO_X86_64) $(HL_COSMOCC_REF_LIBCOSMO_AARCH64) $(or $(BUILDDIR),build)/.cosmocc-identity)
HL_COSMOCC_STATUS := $(firstword $(HL_COSMOCC_ID))
HL_COSMOCC_WHERE := $(subst \,/,$(subst ",,$(subst ',,$(wordlist 2,999,$(HL_COSMOCC_ID)))))
ifeq ($(HL_COSMOCC_STATUS),qualified)
HL_TOOLCHAIN_STATUS_VAL := qualified
HL_TOOLCHAIN_ID_VAL := cosmocc $(HL_COSMOCC_VERSION)
else
ifeq ($(HL_COSMOCC_STATUS),reference)
HL_COSMOCC_WHAT := cosmocc $(HL_COSMOCC_REF_VERSION), the historical differential-testing reference
else
HL_COSMOCC_WHAT := an unqualified cosmocc
endif
ifeq ($(strip $(HL_TOOLCHAIN_EXPERIMENT)),)
$(error CC=$(CC) is $(HL_COSMOCC_WHAT): $(HL_COSMOCC_WHERE). \
Hull builds only with the release-qualified cosmocc $(HL_COSMOCC_VERSION) \
(make fetch-cosmocc; mk/toolchain.mk). For a deliberate qualification \
experiment set HL_TOOLCHAIN_EXPERIMENT="<reason>": the build is then stamped \
UNQUALIFIED and the release workflow refuses it)
endif
HL_TOOLCHAIN_REASON := $(shell printf '%s' '$(subst ',,$(HL_TOOLCHAIN_EXPERIMENT))' | \
    tr -cd 'A-Za-z0-9 ._:/+=@,-' | cut -c1-120)
$(warning ************************************************************)
$(warning UNQUALIFIED TOOLCHAIN: $(HL_COSMOCC_WHAT))
$(warning   $(HL_COSMOCC_WHERE))
$(warning   experiment: $(HL_TOOLCHAIN_REASON))
$(warning   This build is stamped UNQUALIFIED and is not a release artifact.)
$(warning ************************************************************)
HL_TOOLCHAIN_STATUS_VAL := unqualified
HL_TOOLCHAIN_ID_VAL := HL-UNQUALIFIED-TOOLCHAIN $(HL_COSMOCC_STATUS) $(HL_COSMOCC_WHERE); experiment: $(HL_TOOLCHAIN_REASON)
endif
endif
endif
# Platform detection
UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)

# Platform axis: darwin | linux | cosmo (native Windows is future; Windows runs
# via the cosmo APE today). Selects mk/platform/<PLATFORM>.mk, which holds the
# OS-global build policy (currently just the sandbox backend: the pledge polyfill
# is Linux-only). A vendor's or feature's per-OS wiring stays inline with its
# vendor/feature fragment; only OS-GLOBAL policy lives in mk/platform/. See
# docs/build_modularization.md ("Platform axis"). COSMO is checked first because
# a cosmo build reports UNAME_S=Linux but must not pull the Linux pledge polyfill.
ifdef COSMO
PLATFORM := cosmo
else ifeq ($(UNAME_S),Darwin)
PLATFORM := darwin
else ifeq ($(UNAME_S),Linux)
PLATFORM := linux
else
PLATFORM := unknown
endif

# Retry knob for network fetches (toolchains + vendored assets). --retry-all-errors
# also retries partial transfers (curl exit 18), the observed CI download flake.
CURL_RETRY := --retry 3 --retry-all-errors --retry-delay 2
# For LARGE binary downloads (DuckDB ~127 MB, wgpu, cosmocc): --retry alone does
# not catch a *stalled* transfer (slow-but-not-erroring), which is the recurring
# CI flake. Add a connect timeout + stall detection (--speed-limit/--speed-time:
# abort, then retry, if throughput drops below 4 KB/s for 30s) and more attempts.
CURL_RETRY_LARGE := --retry 5 --retry-all-errors --retry-delay 3 \
                    --connect-timeout 30 --speed-limit 4096 --speed-time 30

# ── Version string ────────────────────────────────────────────────────
#
# Precedence (highest to lowest):
#   1. VERSION file in repo root (written by release workflow before build)
#   2. git describe --tags --always --dirty
#   3. Fallback literal "dev"
_VERSION_FILE := $(shell cat VERSION 2>/dev/null)
ifneq ($(_VERSION_FILE),)
  HL_VERSION := $(_VERSION_FILE)
else
  HL_VERSION := $(shell git describe --tags --always --dirty 2>/dev/null)
  ifeq ($(HL_VERSION),)
    HL_VERSION := dev
  endif
endif

CFLAGS  := -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2
# -Wall/-Wextra already enable these implicitly. Promoting unused
# functions and variables to errors is the actual policy: dead code in
# Hull source must be deleted, not left to accrue. -Wunused-parameter
# stays a warning (not an error) because vendored static-inline headers
# (notably QuickJS) leak unused-parameter diagnostics into every Hull
# TU that includes them, and we can't edit the vendor source. Unused
# parameters in Hull code itself should be silenced with `(void)x;`.
CFLAGS  += -Werror=unused-function -Werror=unused-variable
# Casts that drop `const` (or `volatile`) are a hard error in Hull code:
# they're the primitive that would launder a sealed / .rodata table back
# into something writable. Legitimate const-drops (freeing owned-but-
# const-typed memory, POSIX execvp's argv, in-place scratch) go through
# hl_free_const / hl_alloc_free_const or a documented `(T)(uintptr_t)x`.
# Vendored TUs compile with their own relaxed *_CFLAGS, so this is
# Hull-source-only.
CFLAGS  += -Werror=cast-qual
# cosmocc 5.x answers getcwd() / realpath() on Windows in a drive-less
# spelling (/msys64/x) the environment and the rest of Hull do not use
# (/C/msys64/x), and realpath() refuses a C:/ path: this header gives every
# Hull TU one drive-qualified spelling (no-op off Windows). See the header.
ifdef COSMO
CFLAGS  += -include include/hull/shared/cosmo_path.h
endif
# cosmocc 5.x rewrites x86_64 TLS loads into calls to libcosmo helpers that
# clobber EFLAGS, so a branch GCC scheduled across one goes the wrong way
# (jart/cosmopolitan#1558). src/hull/shared/cosmo_tls_flags.c defines
# flag-preserving replacements; it is live only when the toolchain has tlscc
# (5.x), and a 4.0.2 build compiles it empty. scripts/check_cosmo_tls_flags.sh
# checks the linked binary.
ifdef COSMO
COSMO_TLSCC := $(wildcard $(dir $(shell command -v $(CC) 2>/dev/null))tlscc)
ifneq ($(COSMO_TLSCC),)
CFLAGS  += -DHL_COSMO_TLS_HELPERS
endif
endif
LDFLAGS :=

# Header-dependency tracking. -MMD writes a sibling .d file listing every
# user header the .c included; -MP emits a phony rule for each header so
# deleting or renaming one doesn't break the build. The -include block at
# the bottom of this file ("Header-dependency replay") re-loads those .d
# files on subsequent builds so a header change invalidates exactly the
# right .o files. Applied to every CFLAGS variant via follow-up += blocks
# so the policy is uniform across Hull and vendor sources.
DEPFLAGS := -MMD -MP
CFLAGS   += $(DEPFLAGS)

# Compiler/linker hardening probe layer lives in mk/hardening.mk, included here
# at the original position (CFLAGS/LDFLAGS accumulation order is load-bearing).
include mk/hardening.mk

# Reproducibility: deterministic ar archives. Without this, ar embeds
# the mtime + uid + gid of each member, so `libhull_platform.a` and
# `libkeel.a` differ between builds and the final link inherits the
# delta. GNU ar accepts the `D` flag for this; BSD ar (macOS) respects
# the `ZERO_AR_DATE=1` env var. Exporting it covers both via the
# shared toolchain envelope; harmless when the tool already defaults
# to deterministic (modern binutils does, with
# --enable-deterministic-archives configured at distro level).
export ZERO_AR_DATE := 1

# ── Sanitizer-mode inheritance ──────────────────────────────────────
# `make debug` / `make tsan` compile the objects under a sanitizer (each gets
# an instrumentation module-ctor + calls to __asan_* / __tsan_*), then a
# FOLLOW-UP `make test` in a SEPARATE invocation would relink them without the
# matching runtime: undefined __asan_init / __asan_memcpy from sh_seal_arena.o
# et al. Record the active sanitizer in a stamp so a later bare `make test`
# inherits it and links the runtime, making the documented `make debug &&
# make test` work. `make clean` drops the stamp (it lives under build/); with
# the stamp absent a bare build is a normal release build. Auto-inherited ONLY
# when no mode is given on the command line. An explicit `make DEBUG=1 test`
# (what CI runs) is self-consistent and never consults the stamp.
SANITIZER_STAMP := build/.sanitizer.mk
ifeq ($(origin DEBUG),undefined)
ifeq ($(origin TSAN),undefined)
ifeq ($(origin MSAN),undefined)
-include $(SANITIZER_STAMP)
ifdef DEBUG
$(info [make] inheriting DEBUG (ASan+UBSan) from a prior `make debug`; `make clean` for a release build)
endif
endif
endif
endif

# Optimization level for the RELEASE build (DEBUG/TSAN/COVERAGE pin their own).
#
# A knob rather than a literal because some toolchains cannot compile Hull's
# largest translation units at -O2. Notably cosmocc's GCC HANGS (not ICEs -
# ~0 CPU, indefinitely) on vendor/quickjs/quickjs.c and src/hull/serve.c when
# run ON WINDOWS; at -O0 the same files compile in seconds. That makes
# `make HL_OPT=-O0` the difference between "Hull can be built from source on
# Windows" and "cannot". Releases are unaffected: every shipped cosmo artifact
# is built on Linux at the -O2 default (see .github/workflows/release.yml).
#
# Applies to Hull's own TUs AND the vendored ones (which set their own CFLAGS
# and would otherwise keep a hardcoded -O2, defeating the override).
HL_OPT ?= -O2

# Build mode
ifdef DEBUG
CFLAGS += -g -O0 -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS += -fsanitize=address,undefined
# Event-loop thread-affinity tripwires (no-op in release). See
# include/hull/shared/thread_affinity.h.
CFLAGS += -DHL_THREAD_AFFINITY_CHECKS
else ifdef TSAN
# ThreadSanitizer build. Appends to the normal CFLAGS (Hull's own TUs get
# instrumented; vendor TUs stay uninstrumented, which TSan tolerates - it
# just won't flag races inside vendored code). Used to validate the
# worker-pool / shared-state paths (cap/wasm.c segments, worker_*.c).
CFLAGS += -g -O1 -fsanitize=thread -fno-omit-frame-pointer
LDFLAGS += -fsanitize=thread
CFLAGS += -DHL_THREAD_AFFINITY_CHECKS
else
CFLAGS += $(HL_OPT)
endif

ifdef COVERAGE
# -fprofile-update=atomic prevents racy negative counts in multithreaded
# tests (cap/wasm.c, worker_db.c, etc.) which otherwise make geninfo
# fail with "Unexpected negative count" in the CI coverage job.
CFLAGS  += -g -O0 --coverage -fprofile-update=atomic
# Instrumented: the binding dispatcher's measured time is divided by 8
# (include/hull/shared/dispatch_meter.h) so ordinary work fits the budget.
CFLAGS  += -DHL_METER_SLOWDOWN=8u
LDFLAGS += --coverage
endif

CFLAGS += -DHL_VERSION=\"$(HL_VERSION)\"

# SBOM: bake submodule commits AND describe-tags in at compile time.
# `git rev-parse` + `git describe` are called per-build; the result is
# embedded in the binary so `hull sbom` self-describes the actual
# vendored contents without needing the source tree at runtime. Falls
# back to "unknown" if git is unavailable. `describe --tags --always`
# gives a clean tag ("v2.0.0") when one exists, else "<tag>-N-g<sha>".
HULL_VENDOR_KEEL_COMMIT  := $(shell git -C vendor/keel rev-parse --short=12 HEAD 2>/dev/null || echo unknown)
HULL_VENDOR_WAMR_COMMIT  := $(shell git -C vendor/wamr rev-parse --short=12 HEAD 2>/dev/null || echo unknown)
HULL_VENDOR_KEEL_VERSION := $(shell git -C vendor/keel describe --tags --always 2>/dev/null || echo unknown)
HULL_VENDOR_WAMR_VERSION := $(shell git -C vendor/wamr describe --tags --always 2>/dev/null || echo unknown)
CFLAGS += -DHULL_VENDOR_KEEL_COMMIT=\"$(HULL_VENDOR_KEEL_COMMIT)\"
CFLAGS += -DHULL_VENDOR_WAMR_COMMIT=\"$(HULL_VENDOR_WAMR_COMMIT)\"
CFLAGS += -DHULL_VENDOR_KEEL_VERSION=\"$(HULL_VENDOR_KEEL_VERSION)\"
CFLAGS += -DHULL_VENDOR_WAMR_VERSION=\"$(HULL_VENDOR_WAMR_VERSION)\"

# Escape hatch to append flags from the command line, e.g.
#   make EXTRA_CFLAGS='-DHL_PLATFORM_PUBKEY_HEX="<hex>"'
# Both pubkey macros are #ifndef-guarded (release.h / signature.h), so this is
# how the composed-signature test harness pins a TEST platform key without
# editing a committed header. Empty by default; no effect on a normal build.
CFLAGS += $(EXTRA_CFLAGS)

.DEFAULT_GOAL := all

# ── Directories ──────────────────────────────────────────────────────

SRCDIR   := src
INCDIR   := include
TESTDIR  := tests
BUILDDIR := build
VENDDIR  := vendor

# ── xxd const-qualification helpers ──────────────────────────────────
#
# `xxd -i` emits `unsigned char NAME[]` and `unsigned int NAME_len`
# - both writable. Without `const` they land in `.data`; with it they
# land in `.rodata`, which the OS protects as read-only at the page
# level. Defense-in-depth against heap memory-write bugs that would
# otherwise be able to rewrite embedded modules, the CA bundle, the
# cosmo platform archives, etc., post-boot. See
# docs/security.md §4b "Sealed runtime tables".
#
# Two forms, used by ~20 xxd invocations across the Makefile:
#
#   XXD_CONST_SEAL - in-place sed for `xxd ... > FILE` rules.
#     Usage: `xxd -i $< > $@ && $(XXD_CONST_SEAL) $@ && rm -f $@.bak`
#     The .bak dance is portable across BSD + GNU sed.
#
#   XXD_CONST_PIPE - stdin-to-stdout sed for `xxd ... | ... > FILE`
#     pipelines (cosmo platform embedding, template embedding).
#     Usage: `xxd -i FILE | sed 's/.../.../g' | $(XXD_CONST_PIPE) > $@`
#
# Defined unconditionally near the top so every rule sees them
# regardless of HL_EMBED_CA_BUNDLE / HL_ENABLE_LUA / etc. (A build
# variant that omitted these once silently lost the const-
# qualification on the cacert + stdlib + cosmo-platform rules and
# the redirect failed with "permission denied" because the missing
# variable left a bare filename being execve'd.)
XXD_CONST_SEAL := sed -i.bak \
	-e 's/^unsigned char /const unsigned char /' \
	-e 's/^unsigned int /const unsigned int /'
XXD_CONST_PIPE := sed \
	-e 's/^unsigned char /const unsigned char /' \
	-e 's/^unsigned int /const unsigned int /'

# QuickJS vendored config -> mk/vendor/quickjs.mk
include mk/vendor/quickjs.mk

# Lua 5.4 vendored config -> mk/vendor/lua.mk
include mk/vendor/lua.mk

# HTTP / DB / composable-feature config flags live in mk/flags.mk, included
# here at the original position (CFLAGS += order is load-bearing).
include mk/flags.mk

# define-feature-archive macro (mk/feature.mk). Only defines a macro (no side
# effects), so it is safe to include early; the per-feature fragments below use
# it. AR_FEATURE_LIB / BUILDDIR are resolved at rule time, not here.
include mk/feature.mk

# Keel submodule config -> mk/vendor/keel.mk
include mk/vendor/keel.mk

# mbedTLS vendored config -> mk/vendor/mbedtls.mk
include mk/vendor/mbedtls.mk

# ── Database backends (SQLite embedded / PostgreSQL wire): config ──
# Two independent backends behind the HlDbBackend vtable, each with its
# own flag, so a build can enable SQLite only (default), PostgreSQL only,
# both, or neither:
#   HL_ENABLE_SQLITE   (default 1): vendored SQLite amalgamation.
#   HL_ENABLE_POSTGRES (default 0): pure-C PostgreSQL v3 wire client
#                                   (roadmap §1; docs/postgres_backend_design.md).
# HL_ENABLE_DB is the DERIVED umbrella ("any DB backend at all"),
# -D-defined iff either granular flag is on. Every `#if defined(HL_ENABLE_DB)`
# guard keeps meaning "a backend is present". Mirrors the HL_ENABLE_HTTP
# server/client split above. When the umbrella is off, cap/db*.c,
# worker_db*, migrate*, mod_db.c, agent/db.c, and SQLite itself are
# excluded (pure-compute); apps must avoid db.*, migrate.*, and any stdlib
# module that needs a DB (session, ratelimit, idempotency, outbox, inbox,
# rbac, search).
#
# Back-compat: HL_ENABLE_DB=0 still works; it pins both granular flags off.
# HL_ENABLE_SQLITE / HL_ENABLE_POSTGRES are resolved earlier (near the
# HL_LINK_TLS gate); here we just emit the -D macros and derive the umbrella.

ifeq ($(HL_ENABLE_SQLITE),1)
CFLAGS += -DHL_ENABLE_SQLITE
endif
ifeq ($(HL_ENABLE_POSTGRES),1)
CFLAGS += -DHL_ENABLE_POSTGRES
endif
ifeq ($(HL_ENABLE_MYSQL),1)
CFLAGS += -DHL_ENABLE_MYSQL
endif
ifeq ($(HL_ENABLE_DUCKDB),1)
CFLAGS += -DHL_ENABLE_DUCKDB -I$(VENDDIR)/duckdb
endif
# HL_ENABLE_VALKEY=1 compiles the Valkey/Redis KV backend (cap/respwire.c +
# cap/valkey_conn.c + cap/valkey.c) INTO the base and self-registers it via the
# strong hl_kv_feature_backends hook. Production composition is --with=valkey
# this flag is the compiled-in dev/test path. rediss:// TLS needs the
# shared TLS client (HL_LINK_TLS), pulled below.
ifeq ($(HL_ENABLE_VALKEY),1)
CFLAGS += -DHL_ENABLE_VALKEY
endif
# HL_LINK_TLS (mk/flags.mk): Keel + mbedTLS are linked - an HTTP half or a
# network DB / KV backend is on. HL_ENABLE_HTTP is off on a postgres-only
# build, so code that asks "is the TLS stack here" (the SBOM, the tests of the
# mbedTLS-backed crypto) tests this, not HTTP.
ifeq ($(HL_LINK_TLS),1)
CFLAGS += -DHL_LINK_TLS
endif

# Derived umbrella. `override` forces the derived value even if a
# contradictory HL_ENABLE_DB=1 was passed with all backends off (resolves
# to a coherent "no backend" rather than a broken half-build). The
# back-compat check above already read the caller's HL_ENABLE_DB=0 intent.
#
# Exception: HL_SQLITE_FEATURE=1 is exactly the "DB core, backend composed" case
# (docs/sqlite_feature.md). No backend is compiled into the base, but
# the umbrella stays ON so the vtable + selector + generic db.* caps + the weak
# hl_db_feature_backends hook remain; the backend arrives from the composed
# libhull_feature-sqlite.a. This is NOT the broken half-build the override guards
# against -- it is the composable base.
ifeq ($(HL_ENABLE_SQLITE)$(HL_ENABLE_POSTGRES)$(HL_ENABLE_MYSQL)$(HL_ENABLE_DUCKDB),0000)
ifeq ($(HL_SQLITE_FEATURE),1)
override HL_ENABLE_DB := 1
CFLAGS += -DHL_ENABLE_DB
else
override HL_ENABLE_DB := 0
endif
else
override HL_ENABLE_DB := 1
CFLAGS += -DHL_ENABLE_DB
endif

# HL_ENABLE_POSTGRES=1 links the pure-C wire client (cap/pgwire.c +
# cap/pg_conn.c + cap/db_postgres.c). Plaintext (trust /
# cleartext auth); TLS + SCRAM additionally require mbedTLS,
# which is only linked today when an HTTP half is on. See
# docs/postgres_backend_design.md.

# ── HTTP server / client - config flag reference ────────────────────
#
# Flag values are computed up top (above the Keel / mbedTLS sections
# which gate on them); this block documents them.
#
#   HL_ENABLE_HTTP_SERVER (default 1)
#     The inbound HTTP stack: serve.c (KlServer setup), routing, body
#     reader, WebSocket server (cap/ws), middleware, SSE, the in-process
#     test harness (cap/test, test_runner), and `hull dev/test/agent/mcp`
#     commands. Drops mod_{server,ws,sse,test} + routes/dispatch/timers/
#     bindings glue in both runtimes. Apps with HL_ENABLE_HTTP_SERVER=0
#     must use `app.main(fn)` and may not declare hull/http-server,
#     hull/web/ws-server, hull/web/ws-client, hull/web/sse, or any
#     hull/web/middleware/*.
#
#   HL_ENABLE_HTTP_CLIENT (default 1)
#     The outbound network stack: `http.fetch` (cap/http + cap/http_async),
#     SMTP send (cap/smtp), and the `hull update` command (which uses
#     Keel's HTTPS client). Drops mod_http + mod_smtp from both runtimes.
#     Apps with HL_ENABLE_HTTP_CLIENT=0 may not declare hull/http,
#     hull/smtp, or hull/email.
#
# Combined effects (binary sizes are arm64 Darwin, default build):
#
#   server  client  result                                   binary
#   1       1       Full HTTP - default Hull build.          ~5.0 MB
#   0       1       CLI + outbound HTTPS. No server stack;   ~4.9 MB
#                   http.fetch works, can hit https://*.
#                   Keel + mbedTLS still linked.
#   1       0       Inbound server, no outbound HTTP. Niche  ~5.0 MB
#                   - server-only apps that may not make
#                   outgoing HTTP calls.
#   0       0       Pure compute / CLI. No Keel, no mbedTLS. ~4.4 MB
#
# HL_ENABLE_HTTP back-compat:
#   Setting HL_ENABLE_HTTP=0 still works - it pins both
#   HL_ENABLE_HTTP_{SERVER,CLIENT} to 0. Setting HL_ENABLE_HTTP=1
#   (the default) leaves the granular flags at their own defaults
#   (both 1), so existing `make` invocations don't change behavior.
#
# Linker dependencies:
#   mbedTLS and libkeel.a are linked when EITHER server or client
#   is on (Keel ships both halves; the linker dead-strips the unused
#   side). The compile-time -DHL_ENABLE_HTTP macro stays defined in
#   that same case, so existing source guards continue to mean "any
#   HTTP at all" - granular guards (HL_ENABLE_HTTP_{SERVER,CLIENT})
#   are only used where the distinction matters.

# SQLite vendored config -> mk/vendor/sqlite.mk
include mk/vendor/sqlite.mk

# log.c vendored config -> mk/vendor/log.mk
include mk/vendor/log.mk

# sh_arena vendored config -> mk/vendor/sh_arena.mk
include mk/vendor/sh_arena.mk

# sh_json vendored config -> mk/vendor/sh_json.mk
include mk/vendor/sh_json.mk

# tweetnacl vendored config -> mk/vendor/tweetnacl.mk
include mk/vendor/tweetnacl.mk
# bcrypt_pbkdf + Blowfish (OpenSSH key passphrases) -> mk/vendor/bcrypt.mk
include mk/vendor/bcrypt.mk

# ── HL_ENABLE_IMAGE (image codecs, on by default) ─────────────────────
# The image decode/encode subsystem: cap/image.c + cap/image_stb.c + the
# per-runtime mod_image bindings + vendored stb_image. On by default (web apps
# want avatars / thumbnails), so slimming it out is SUBTRACTIVE -- a flavor knob
# like HL_ENABLE_DB, not a `--with=` feature. `make HL_ENABLE_IMAGE=0` drops the
# codec subsystem and stb entirely for a compute / CLI / signing binary that
# never touches images; `hull/image` then needs an optional `"hull/image@1?"`
# declaration to resolve on such a build (a non-optional decl is a hard error,
# the HL_ENABLE_DB/GPU pattern). stb_image is image's ONLY consumer, so it goes
# too. See CLAUDE.md "Image-less builds".
HL_ENABLE_IMAGE ?= 1
ifeq ($(HL_ENABLE_IMAGE),1)
CFLAGS += -DHL_ENABLE_IMAGE
endif

# stb vendored config -> mk/vendor/stb.mk
include mk/vendor/stb.mk

# unicode tables vendored config -> mk/vendor/unicode.mk
include mk/vendor/unicode.mk

# ── Apply DEPFLAGS to every vendor CFLAGS variant ────────────────────
# Bundled here (rather than inline in each := definition) so the policy
# is visible in one place and so we don't fight backslash-continuation
# parsing in multi-line vendor flag definitions.
QJS_CFLAGS       += $(DEPFLAGS)
LUA_CFLAGS       += $(DEPFLAGS)
MBEDTLS_CFLAGS   += $(DEPFLAGS)
SQLITE_CFLAGS    += $(DEPFLAGS)
LOG_CFLAGS       += $(DEPFLAGS)
SH_ARENA_CFLAGS  += $(DEPFLAGS)
SH_JSON_CFLAGS   += $(DEPFLAGS)
TWEETNACL_CFLAGS += $(DEPFLAGS)
STB_CFLAGS       += $(DEPFLAGS)

# ── ASAN_VENDOR=1 (with DEBUG=1): AddressSanitizer in vendored code (Q5) ──
# DEBUG instruments Hull's own TUs only, so a memory error inside QuickJS, Lua,
# SQLite, mbedTLS or WAMR went unseen. ASan only - not UBSan, whose checks the
# engines' deliberate patterns (signed wrap, unaligned loads) would trip.
# Run nightly (.github/workflows/nightly.yml, asan-vendor), not per push.
ifdef DEBUG
ifeq ($(ASAN_VENDOR),1)
  VENDOR_ASAN := -fsanitize=address -fno-omit-frame-pointer -g
  QJS_CFLAGS       += $(VENDOR_ASAN)
  LUA_CFLAGS       += $(VENDOR_ASAN)
  MBEDTLS_CFLAGS   += $(VENDOR_ASAN)
  SQLITE_CFLAGS    += $(VENDOR_ASAN)
  LOG_CFLAGS       += $(VENDOR_ASAN)
  SH_ARENA_CFLAGS  += $(VENDOR_ASAN)
  SH_JSON_CFLAGS   += $(VENDOR_ASAN)
  TWEETNACL_CFLAGS += $(VENDOR_ASAN)
  STB_CFLAGS       += $(VENDOR_ASAN)
  BCRYPT_CFLAGS    += $(VENDOR_ASAN)
endif
endif

# ── Harden every vendored translation unit (H4) ──────────────────────
# Vendored code was built `$(HL_OPT) -w` only: no stack protector, no
# FORTIFY, none of the probed flags Hull's own code gets - and most of the
# binary's text (QuickJS, Lua, SQLite, mbedTLS, WAMR) is vendored. The same
# policy as Hull's: baseline stack protector + PIE, FORTIFY in release builds
# only (DEBUG's sanitizers intercept the same calls), and the probed
# HARDEN_CFLAGS (mk/hardening.mk); none of it under cosmo or
# HULL_DISABLE_HARDENING=1. MSan reassigns the vendored flags (mk/tests.mk).
VENDOR_HARDEN := $(if $(or $(HULL_DISABLE_HARDENING),$(COSMO)),,-fstack-protector-strong -fPIE) \
                 $(if $(or $(HULL_DISABLE_HARDENING),$(COSMO),$(DEBUG)),,-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3) \
                 $(HARDEN_CFLAGS)
QJS_CFLAGS       += $(VENDOR_HARDEN)
LUA_CFLAGS       += $(VENDOR_HARDEN)
MBEDTLS_CFLAGS   += $(VENDOR_HARDEN)
SQLITE_CFLAGS    += $(VENDOR_HARDEN)
LOG_CFLAGS       += $(VENDOR_HARDEN)
SH_ARENA_CFLAGS  += $(VENDOR_HARDEN)
SH_JSON_CFLAGS   += $(VENDOR_HARDEN)
TWEETNACL_CFLAGS += $(VENDOR_HARDEN)
STB_CFLAGS       += $(VENDOR_HARDEN)
BCRYPT_CFLAGS    += $(VENDOR_HARDEN)

# WASM/WAMR vendored runtime -> mk/vendor/wamr.mk
include mk/vendor/wamr.mk
ifdef DEBUG
ifeq ($(ASAN_VENDOR),1)
  WAMR_CFLAGS      += $(VENDOR_ASAN)
endif
endif
WAMR_CFLAGS      += $(VENDOR_HARDEN)

# ── Link-Time Optimisation (LTO) ─────────────────────────────────────
#
# Opt-in cross-TU optimisation.  Disabled by default because:
#   - Clean build time roughly doubles (~54s vs ~27s on Apple M).
#   - Binary size grows ~3.5% (LLVM ThinLTO metadata).
#   - Cosmocc doesn't accept -flto (probe fails silently → no-op).
#
# Enable with: make HL_ENABLE_LTO=1
#
# What it does: every TU (Hull + every vendor: mbedtls, sqlite, lua,
# qjs, miniz, tweetnacl, wamr, log.c, sh_arena, sh_json, plus Keel's
# own + its vendored llhttp) gets -flto=thin; the final link gets the
# same.  Lets the linker inline + dead-strip across TU boundaries and
# is the prerequisite for meaningful clang -fsanitize=cfi-icall in a
# future patch (per-call-site indirect-call type checks).
#
# Phase 1 audit (2026-06-19, Apple clang 17 arm64) confirmed clean
# across all vendor TUs including byte-reproducible builds.  See
# docs/security.md § 4c for the threat-model framing.

# $(call hl_cc_accepts,FLAGS): FLAGS if $(CC) compiles a trivial TU with them,
# else empty. The verdict is the OBJECT, not only the exit status: cosmocc's
# fat driver under MSYS2 on Windows exits 0 whatever happens, and it compiles
# nothing from stdin at all (it exited 0 for `-x c -` with any flag, an unknown
# one included). The old stdin probes therefore found -flto=thin "supported"
# by cosmocc on Windows only, Keel's allocator classification then failed on
# the -flto it was handed, and HL_ENABLE_LTO=1 / HL_ENABLE_CFI=1 stopped the
# build at parse time where every other host degrades with a warning. The TU
# is a file compiled by relative name from its own temp directory (cosmocc 5.x
# reads an absolute /tmp as C:\tmp on Windows), outside the source tree, so
# `make -n` still changes nothing.
#
# Fresh output only: each probe gets its own new mktemp -d directory, the
# object must not exist before the compile runs, and a probe that cannot get
# such a directory accepts nothing (no fixed fallback path another run, or
# another user, could have left an object in).
#
# The compile runs inside that directory, so a CC given by relative path
# (CC=toolchain/bin/clang, CC=./cc-wrapper) is made absolute against the
# source directory first; a bare name is still found on PATH, and CC's other
# words (CC="ccache cc", CC="clang --target=...") are passed as they are. Only
# the FIRST word is resolved: a relative path in a later word
# (CC="ccache bin/clang") is not found from the temp directory, so the flag
# reads as unsupported - give the wrapped compiler an absolute path.
hl_cc_accepts = $(shell d="$$(mktemp -d 2>/dev/null)"; [ -n "$$d" ] && [ -d "$$d" ] || exit 0; \
    c='$(firstword $(CC))'; case "$$c" in (/*) ;; (*/*) c="$$PWD/$$c" ;; esac; \
    ( cd "$$d" && [ ! -e p.o ] && printf 'int main(void){return 0;}\n' > p.c && \
      "$$c" $(wordlist 2,999,$(CC)) -Werror $(1) -c -o p.o p.c >/dev/null 2>&1 && test -s p.o ) && echo "$(1)"; \
    rm -rf "$$d")

# HL_ENABLE_CFI implies HL_ENABLE_LTO (CFI needs LTO bitcode).
ifeq ($(HL_ENABLE_CFI),1)
  HL_ENABLE_LTO := 1
endif

ifeq ($(HL_ENABLE_LTO),1)
  # Self-contained probe (doesn't depend on the hardening block's
  # hl_have_cflag, which is gated on HULL_DISABLE_HARDENING).
  HL_LTO_CFLAG := $(call hl_cc_accepts,-flto=thin)
  ifeq ($(HL_LTO_CFLAG),)
    HL_LTO_CFLAG := $(call hl_cc_accepts,-flto)
  endif
  ifneq ($(HL_LTO_CFLAG),)
    # LTO bitcode archives need a bitcode-aware ar (default GNU ar only
    # indexes ELF symbols, so bitcode objects look unreachable to the linker).
    #
    # It has to match the COMPILER, not merely be "bitcode-aware": the two
    # formats are NOT interchangeable. llvm-ar cannot index GCC's LTO objects
    # and gcc-ar cannot index LLVM's. This probe used to look only for
    # llvm-ar - it assumed LTO implies clang - and so silently mismatched
    # every gcc LTO build.
    #
    # That stayed invisible while the only archived objects were Hull's own
    # plus a plain-ELF libkeel.a: llvm-ar indexes ELF perfectly well, so a gcc
    # LTO build linked fine. Once Keel began receiving Hull's -flto too
    # (hull#461) its objects became gcc bitcode, llvm-ar produced an archive
    # with no usable index, and the link failed with 491 undefined kl_*
    # symbols. The archiver was wrong all along; Keel's bitcode is just what
    # made it matter.
    #
    # Apple's ar is bitcode-aware via libtool, so darwin needs neither probe;
    # an empty result leaves AR alone, which is the correct fallback there.
    HL_CC_IS_CLANG := $(shell $(CC) --version 2>/dev/null | head -1 | grep -qi clang && echo 1)
    ifeq ($(HL_CC_IS_CLANG),1)
      HL_LTO_AR := $(or \
          $(shell command -v llvm-ar 2>/dev/null),\
          $(shell command -v llvm-ar-21 2>/dev/null),\
          $(shell command -v llvm-ar-20 2>/dev/null),\
          $(shell command -v llvm-ar-19 2>/dev/null),\
          $(shell command -v llvm-ar-18 2>/dev/null),\
          $(shell command -v llvm-ar-17 2>/dev/null),\
          $(shell command -v llvm-ar-16 2>/dev/null))
    else
      HL_LTO_AR := $(or \
          $(shell command -v gcc-ar 2>/dev/null),\
          $(shell command -v gcc-ar-15 2>/dev/null),\
          $(shell command -v gcc-ar-14 2>/dev/null),\
          $(shell command -v gcc-ar-13 2>/dev/null),\
          $(shell command -v gcc-ar-12 2>/dev/null),\
          $(shell command -v gcc-ar-11 2>/dev/null))
    endif
    ifneq ($(HL_LTO_AR),)
      AR := $(HL_LTO_AR)
    endif
    CFLAGS           += $(HL_LTO_CFLAG)
    LDFLAGS          += $(HL_LTO_CFLAG)
    QJS_CFLAGS       += $(HL_LTO_CFLAG)
    LUA_CFLAGS       += $(HL_LTO_CFLAG)
    MBEDTLS_CFLAGS   += $(HL_LTO_CFLAG)
    SQLITE_CFLAGS    += $(HL_LTO_CFLAG)
    LOG_CFLAGS       += $(HL_LTO_CFLAG)
    SH_ARENA_CFLAGS  += $(HL_LTO_CFLAG)
    SH_JSON_CFLAGS   += $(HL_LTO_CFLAG)
    TWEETNACL_CFLAGS += $(HL_LTO_CFLAG)
    STB_CFLAGS       += $(HL_LTO_CFLAG)
    ifeq ($(HL_ENABLE_WASM),1)
      WAMR_CFLAGS    += $(HL_LTO_CFLAG)
    endif
    # Keel passthrough is wired at the Keel sub-make invocation
    # (KEEL_EXTRA_CFLAGS / KEEL_EXTRA_LDFLAGS).
  else
    $(warning HL_ENABLE_LTO=1 but $(CC) accepts neither -flto=thin nor -flto; building without LTO)
  endif
endif

# ── Control-Flow Integrity (CFI) ─────────────────────────────────────
#
# Opt-in clang `-fsanitize=cfi-icall`.  At every indirect call site,
# verifies the loaded function pointer's runtime type matches the call
# site's expected signature.  If a heap-write lands a fake function
# pointer inside an unsealed per-request struct, CFI catches the type
# mismatch and traps.
#
# Together with the sealed-arena work (router vtable, KlAllocator,
# KlConfig callbacks, mbedTLS deep allocations): the seal defends the
# static dispatch tables; CFI defends dynamic per-request callback
# slots.  Same ROP/JOP escalation chain, two stages.
#
# Enable with: make HL_ENABLE_CFI=1
# (Auto-enables HL_ENABLE_LTO=1; CFI needs LTO for cross-TU coverage.)
#
# Platform support:
#   - Linux clang ≥ 7.0     ✓ (the intended target)
#   - Linux gcc             ✗ (gcc has no -fsanitize=cfi)
#   - macOS Apple clang     ✗ (LLVM CFI runtime not on Darwin)
#   - Cosmopolitan          ✗ (no -fsanitize=cfi support)
#
# On unsupported toolchains the probe rejects the flag → no-op.
#
# Vendor TU exclusions (Phase 3, 2026-06-20):
#
# 1. QuickJS (QJS_CFLAGS): QJS registers C callbacks via
#    JS_NewCFunctionMagic((JSCFunctionMagic *)f) where the underlying
#    function may be 0/1/2-arg, magic, or magic+ctor - disparate
#    signatures cast through a generic prototype.  Vendor-internal
#    pattern Hull doesn't control without patching qjs.
#
# 2. WAMR (WAMR_CFLAGS): WAMR registers host imports as NativeSymbol
#    entries with a generic typed-erased dispatcher; concrete handler
#    signatures vary per import.  Vendor-internal pattern.
#
# Both vendors still get -flto=thin and -fsplit-lto-unit so they
# co-link cleanly with the CFI-on TUs (clang refuses mixed LTO links
# otherwise).
#
# Hull-side coverage: cap/* (including the post-2026-06-21 typed-
# handle HlGpuBackend) + commands/* + Hull's own runtime/* +
# worker_* + sh_* + lua + mbedtls + sqlite + tweetnacl + miniz +
# log.c + Keel (via KEEL_EXTRA_* passthrough).  ~85% of indirect
# call sites in the final binary.  All six Hull polymorphic vtables
# (HlDbBackend, HlGpuBackend, HlAsyncBackend, HlNetBackend,
# HlCompilerVtable, HlRuntimeVtable) use typed-handle method
# signatures so CFI sees a matching type-id at every dispatch site.
#
# What this defends: a heap-write that lands a fake fn ptr in any
# CFI-covered TU's vtable / callback slot faults at the indirect
# call site instead of pivoting control flow.
#
# What it doesn't defend: QJS / WAMR vendor-internal call paths
# (see vendor exclusions above), and user-supplied callback
# contexts where the user owns the type (HlRowCallback,
# HlAsyncTimerFn, HlAsyncWorkFn etc. - intentional `void *cb_ctx`).
#
# See docs/security.md § 4c "Relationship to §4b" and
# docs/roadmap_next.md § 9 for the full design + spike history.
ifeq ($(HL_ENABLE_CFI),1)
  # Probe -fsanitize=cfi-icall.  Requires LTO bitcode at compile
  # time, so probe with -flto=thin too - a compiler that accepts
  # cfi-icall but rejects LTO is no use here.
  HL_CFI_CFLAG := $(if $(call hl_cc_accepts,-flto=thin -fsanitize=cfi-icall),-fsanitize=cfi-icall)
  ifneq ($(HL_CFI_CFLAG),)
    # Trap-on-violation in release; recover-with-diagnostic in debug.
    # Release behaviour defends; debug behaviour lets developers see
    # which call site CFI flagged.
    ifdef DEBUG
      HL_CFI_MODE := -fno-sanitize-trap=cfi -fsanitize-recover=cfi
    else
      HL_CFI_MODE := -fsanitize-trap=cfi
    endif
    # -fsplit-lto-unit is required across ALL LTO TUs whenever CFI
    # is on for any subset (mixed CFI / non-CFI LTO links otherwise
    # fail with "inconsistent LTO Unit splitting").  Vendor TUs that
    # opt out of CFI itself still need this flag.
    # -DHL_CFI_BUILD=1 is the compile-time signal the CFI death test
    # checks (clang's __has_feature(cfi_icall) is unreliable here).
    # CFI needs lld. clang emits __typeid__* symbols for the icall checks and
    # GNU ld cannot relocate them in a PIE, failing the whole link with
    #   relocation R_X86_64_8 against hidden symbol `__typeid__...' can not be
    #   used when making a PIE object
    # That is a hard error at the very last step of the build, not a
    # degradation, so probe for lld up front and refuse CFI without it rather
    # than compiling everything only to fail at the link. Pre-existing: this
    # reproduces on an unmodified tree (see hull#464), and went unnoticed
    # because no workflow ever built with HL_ENABLE_CFI=1.
    HL_CFI_LD := $(or \
        $(shell command -v ld.lld 2>/dev/null),\
        $(shell command -v ld.lld-21 2>/dev/null),\
        $(shell command -v ld.lld-20 2>/dev/null),\
        $(shell command -v ld.lld-19 2>/dev/null),\
        $(shell command -v ld.lld-18 2>/dev/null),\
        $(shell command -v ld.lld-17 2>/dev/null),\
        $(shell command -v ld.lld-16 2>/dev/null))
    # -fuse-ld=lld names the UNVERSIONED driver only: clang rejects
    #   -fuse-ld=lld-18   error: invalid linker name
    # and Ubuntu commonly ships ONLY the versioned ld.lld-N, which is exactly
    # why the probe lists them. So emit --ld-path=<resolved path> whenever the
    # match is not the plain name; that form takes an absolute path and works
    # for both. Without this the gate would pass on a versioned-only host and
    # the link would still fail - the very thing it exists to prevent.
    ifeq ($(notdir $(HL_CFI_LD)),ld.lld)
      HL_CFI_LDFLAG := -fuse-ld=lld
    else
      HL_CFI_LDFLAG := --ld-path=$(HL_CFI_LD)
    endif
    ifeq ($(HL_CFI_LD),)
      $(warning HL_ENABLE_CFI=1 but ld.lld was not found; clang CFI cannot link with GNU ld, building without CFI)
      HL_CFI_CFLAG :=
      HL_CFI_MODE :=
    endif
  endif
  ifneq ($(HL_CFI_CFLAG),)
    LDFLAGS          += $(HL_CFI_LDFLAG)
    CFLAGS           += $(HL_CFI_CFLAG) $(HL_CFI_MODE) -fsplit-lto-unit -DHL_CFI_BUILD=1
    LDFLAGS          += $(HL_CFI_CFLAG) -fsplit-lto-unit
    LUA_CFLAGS       += $(HL_CFI_CFLAG) $(HL_CFI_MODE) -fsplit-lto-unit
    MBEDTLS_CFLAGS   += $(HL_CFI_CFLAG) $(HL_CFI_MODE) -fsplit-lto-unit
    SQLITE_CFLAGS    += $(HL_CFI_CFLAG) $(HL_CFI_MODE) -fsplit-lto-unit
    LOG_CFLAGS       += $(HL_CFI_CFLAG) $(HL_CFI_MODE) -fsplit-lto-unit
    SH_ARENA_CFLAGS  += $(HL_CFI_CFLAG) $(HL_CFI_MODE) -fsplit-lto-unit
    SH_JSON_CFLAGS   += $(HL_CFI_CFLAG) $(HL_CFI_MODE) -fsplit-lto-unit
    TWEETNACL_CFLAGS += $(HL_CFI_CFLAG) $(HL_CFI_MODE) -fsplit-lto-unit
    STB_CFLAGS       += $(HL_CFI_CFLAG) $(HL_CFI_MODE) -fsplit-lto-unit
    # QJS / WAMR: -fsplit-lto-unit only, no -fsanitize=cfi-icall
    # (see "Vendor TU exclusions" in the block comment above).
    QJS_CFLAGS       += -fsplit-lto-unit
    ifeq ($(HL_ENABLE_WASM),1)
      WAMR_CFLAGS    += -fsplit-lto-unit
    endif
    # Keel passthrough carries CFI flags via the sub-make rule
    # (KEEL_EXTRA_CFLAGS / KEEL_EXTRA_LDFLAGS).
  else
    $(warning HL_ENABLE_CFI=1 but $(CC) does not support -fsanitize=cfi-icall on this target; building without CFI (Linux clang ≥ 7.0 only))
  endif
endif

# ── HL_ENABLE_TUI - terminal UI capability (composable feature) ────
#
# TUI is a composable feature (like gpu / duckdb): the base is built
# TUI-FREE so apps that never touch the terminal link a leaner platform
# lib (cap/tui.c + tui_input.c + tui_width.c + the runtime bindings + the
# stdlib `hull/tui` module all drop out). An app that declares `hull/tui`
# composes it back in via `hull build --with=tui` (auto-inferred by
# `--flavor=auto`), whole-archive-linking libhull_feature-tui.a.
#
# The hull TOOLCHAIN binary still needs TUI for its own `--tui` dogfood
# commands (`hull doctor --tui`, `hull dev --tui`, ...). It gets them by
# force-loading the same feature archive at link time (HL_TUI_TOOLCHAIN,
# below) even though the base is TUI-free -- the exact mechanism an app
# compose uses, applied to hull itself.
#
# Native default: off (lean apps; toolchain force-loads the archive).
# Cosmo: on. A fat APE can't force-load a native feature archive, so TUI
# is compiled in; cosmo apps link the full platform lib regardless.
ifeq ($(COSMO),1)
HL_ENABLE_TUI ?= 1
else
HL_ENABLE_TUI ?= 0
endif

ifeq ($(HL_ENABLE_TUI),1)
CFLAGS += -DHL_ENABLE_TUI
endif

# HL_TUI_TOOLCHAIN - force-load libhull_feature-tui.a into the hull binary
# so its --tui commands work on a TUI-free base. Only meaningful when the
# base is TUI-free: a TUI-compiled base already carries the strong feature
# hooks, and force-loading the archive too would double-define them. So it
# defaults on only for a native TUI-off build, and is pinned off otherwise
# (cosmo, or an explicit HL_ENABLE_TUI=1 native build).
ifeq ($(HL_ENABLE_TUI),1)
HL_TUI_TOOLCHAIN := 0
else ifeq ($(COSMO),1)
HL_TUI_TOOLCHAIN := 0
else
HL_TUI_TOOLCHAIN ?= 1
endif

# HL_TUI_LINKED - code-presence gate for the toolchain-only `--tui` command
# handling (doctor/dev/agent/modules/migrate dispatchers + the tool.dev_*
# bindings). Defined iff the hull binary will carry TUI symbols: either a
# TUI-compiled base, or a TUI-free base that force-loads the feature archive.
# Equivalent to hl_tui_feature_present() for the hull binary, but usable as a
# compile-time gate (the runtime hook can't gate whether a function is emitted,
# and an always-off branch trips unused-function -Werror / cppcheck). Only the
# command TUs (toolchain-only, never in an app binary) read it, so applying it
# globally is harmless.
ifeq ($(HL_ENABLE_TUI),1)
CFLAGS += -DHL_TUI_LINKED
HULL_HAS_TUI := 1
else ifeq ($(HL_TUI_TOOLCHAIN),1)
CFLAGS += -DHL_TUI_LINKED
HULL_HAS_TUI := 1
else
HULL_HAS_TUI := 0
endif

ifeq ($(HL_TUI_TOOLCHAIN),1)
# The cap core lives in libhull_feature-tui.a; the per-runtime bridges are separate
# archives (issue #114). Force-load the cap core + ONLY the per-runtime
# bridge(s) whose VM this build actually links (the js bridge references QuickJS, so
# a lua-only hull that omits QuickJS must NOT force-load it -- it would not link).
# Mirrors the runtime VM selection (RUNTIME=all links both; lua/js link one).
TUI_TOOLCHAIN_RT_LIBS :=
ifneq ($(RUNTIME),js)
TUI_TOOLCHAIN_RT_LIBS += $(BUILDDIR)/libhull_feature-tui-lua.a
endif
ifneq ($(RUNTIME),lua)
TUI_TOOLCHAIN_RT_LIBS += $(BUILDDIR)/libhull_feature-tui-js.a
endif
TUI_TOOLCHAIN_ARCHIVE := $(BUILDDIR)/libhull_feature-tui.a $(TUI_TOOLCHAIN_RT_LIBS)
ifeq ($(UNAME_S),Darwin)
TUI_TOOLCHAIN_LDFLAGS := -Wl,-force_load,$(BUILDDIR)/libhull_feature-tui.a \
                         $(foreach lib,$(TUI_TOOLCHAIN_RT_LIBS),-Wl,-force_load,$(lib))
else
TUI_TOOLCHAIN_LDFLAGS := -Wl,--whole-archive $(BUILDDIR)/libhull_feature-tui.a \
                         $(TUI_TOOLCHAIN_RT_LIBS) -Wl,--no-whole-archive
endif
else
TUI_TOOLCHAIN_ARCHIVE :=
TUI_TOOLCHAIN_LDFLAGS :=
endif

# compiler.c - always compiled (system backend + selection)
COMPILER_OBJ := $(BUILDDIR)/compiler.o
$(COMPILER_OBJ): $(SRCDIR)/hull/compiler.c $(INCDIR)/hull/compiler.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# cosmocc_identity.c - which cosmocc `hull build` links an app with (a warning
# when it is not the qualified one; include/hull/cosmocc_identity.h). Its
# identities come from mk/toolchain.mk through a generated header, rewritten
# only when its content changes. Rides with compiler.o everywhere.
COSMOCC_ID_OBJ := $(BUILDDIR)/cosmocc_identity.o
HL_COSMOCC_POLICY_H := $(BUILDDIR)/hull_cosmocc_policy.h
$(COSMOCC_ID_OBJ): $(SRCDIR)/hull/cosmocc_identity.c $(INCDIR)/hull/cosmocc_identity.h $(HL_COSMOCC_POLICY_H) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<
$(HL_COSMOCC_POLICY_H): mk/toolchain.mk | $(BUILDDIR)
	@printf '%s\n' '/* generated by the Makefile from mk/toolchain.mk */' \
	    '#define HL_POLICY_COSMOCC_VERSION "$(HL_COSMOCC_VERSION)"' \
	    '#define HL_POLICY_COSMOCC_GCC_VERSION "$(HL_COSMOCC_GCC_VERSION)"' \
	    '#define HL_POLICY_COSMOCC_LIBCOSMO_X86_64 "$(HL_COSMOCC_LIBCOSMO_X86_64)"' \
	    '#define HL_POLICY_COSMOCC_LIBCOSMO_AARCH64 "$(HL_COSMOCC_LIBCOSMO_AARCH64)"' \
	    '#define HL_POLICY_COSMOCC_REF_VERSION "$(HL_COSMOCC_REF_VERSION)"' \
	    '#define HL_POLICY_COSMOCC_REF_LIBCOSMO_X86_64 "$(HL_COSMOCC_REF_LIBCOSMO_X86_64)"' \
	    '#define HL_POLICY_COSMOCC_REF_LIBCOSMO_AARCH64 "$(HL_COSMOCC_REF_LIBCOSMO_AARCH64)"' \
	    > $@.tmp; if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv -f $@.tmp $@; fi

# obj_emit.c - compiler-free app_registry object emitter (ELF/Mach-O/COFF).
# linker_system.c - the link-only vtable (cc/ld driver). Both feed the
# compiler-free `hull build` path (docs/compiler_free_build.md).
OBJ_EMIT_OBJ      := $(BUILDDIR)/obj_emit.o
LINKER_SYSTEM_OBJ := $(BUILDDIR)/linker_system.o
LINKER_LLD_OBJ    := $(BUILDDIR)/linker_lld.o
LINKER_ZIG_OBJ    := $(BUILDDIR)/linker_zig.o
$(OBJ_EMIT_OBJ): $(SRCDIR)/hull/obj_emit.c $(INCDIR)/hull/obj_emit.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<
$(LINKER_SYSTEM_OBJ): $(SRCDIR)/hull/linker_system.c $(INCDIR)/hull/linker.h $(INCDIR)/hull/obj_emit.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<
# lld linker backend (Tier A) for the toolchain-free axis (docs/toolchain_free_build.md).
$(LINKER_LLD_OBJ): $(SRCDIR)/hull/linker_lld.c $(INCDIR)/hull/linker.h $(INCDIR)/hull/obj_emit.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<
# zig linker backend (zig cc: toolchain-free + cross-compile).
$(LINKER_ZIG_OBJ): $(SRCDIR)/hull/linker_zig.c $(INCDIR)/hull/linker.h $(INCDIR)/hull/obj_emit.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# ── Embedded CA bundle (Mozilla, via curl.se) ──────────────────────
#
# Embeds vendor/cacert/cacert.pem into the binary so HTTPS works in
# environments without a system CA store (Cosmo on Windows, FROM scratch
# containers, alpine, air-gapped). Default: on. Disable with HL_EMBED_CA_BUNDLE=0.
#
# To refresh the bundle: `make fetch-ca-bundle`

HL_EMBED_CA_BUNDLE ?= 1

CACERT_DIR        := vendor/cacert
CACERT_PEM        := $(CACERT_DIR)/cacert.pem
CACERT_SHA256     := $(CACERT_DIR)/cacert.pem.sha256
EMBEDDED_CACERT_H := $(BUILDDIR)/embedded_cacert.h

ifeq ($(HL_EMBED_CA_BUNDLE),1)
CFLAGS += -DHL_EMBED_CA_BUNDLE

# xxd the bundle into a NUL-terminated C array (mbedTLS PEM parser requires NUL).
# Pre-pend a temp file with the source bundle + a trailing NUL so the embedded
# array is itself NUL-terminated when mbedtls_x509_crt_parse reads it.
#
# XXD_CONST_SEAL post-processes to `const`-qualify the generated
# symbols so the bundle lands in `.rodata` (see definition above).
# Also extract the "last updated" line from the PEM header and emit it as
# HL_CA_BUNDLE_DATE so `hull doctor` can display it.
$(EMBEDDED_CACERT_H): $(CACERT_PEM) | $(BUILDDIR)
	cp $(CACERT_PEM) $(BUILDDIR)/cacert.pem.tmp
	printf '\0' >> $(BUILDDIR)/cacert.pem.tmp
	xxd -i -n embedded_cacert $(BUILDDIR)/cacert.pem.tmp > $@
	@$(XXD_CONST_SEAL) $@ && rm -f $@.bak
	@date=$$(grep 'last updated on:' $(CACERT_PEM) | head -1 | sed 's/.*last updated on: *//;s/ *$$//'); \
		printf '#define HL_CA_BUNDLE_DATE "%s"\n' "$$date" >> $@
	rm -f $(BUILDDIR)/cacert.pem.tmp
endif

# ── Bundled objects for the compiler-free `hull build --no-compiler` ──
#
# app_main.o + app_feature_registry-{lua,js}.o are invariant per runtime, so
# they are compiled once here (this build's NATIVE format + arch) and
# xxd-embedded; `hull build --no-compiler` extracts the matching blob and
# links it against an emitted app_registry.o with no C compiler.
# docs/compiler_free_build.md. Disabled on cosmo: --no-compiler is dual-arch
# and unsupported there, and a fat APE .o doesn't xxd cleanly.
HL_BUNDLE_OBJS ?= 1
ifneq ($(findstring cosmo,$(CC)),)
HL_BUNDLE_OBJS := 0
endif
BUNDLED_OBJS_OBJ := $(BUILDDIR)/bundled_objs.o
ifeq ($(HL_BUNDLE_OBJS),1)
CFLAGS += -DHL_BUNDLE_OBJS
EMBEDDED_BUNDLED_H := $(BUILDDIR)/embedded_bundled_objs.h

$(BUILDDIR)/bundled_app_main.o: templates/app_main.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<
$(BUILDDIR)/bundled_afr_lua.o: templates/app_feature_registry_lua.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<
$(BUILDDIR)/bundled_afr_js.o: templates/app_feature_registry_js.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# xxd each bundled object into one const-sealed header (three byte arrays).
$(EMBEDDED_BUNDLED_H): $(BUILDDIR)/bundled_app_main.o $(BUILDDIR)/bundled_afr_lua.o $(BUILDDIR)/bundled_afr_js.o | $(BUILDDIR)
	xxd -i -n bundled_app_main $(BUILDDIR)/bundled_app_main.o > $@
	xxd -i -n bundled_afr_lua $(BUILDDIR)/bundled_afr_lua.o >> $@
	xxd -i -n bundled_afr_js $(BUILDDIR)/bundled_afr_js.o >> $@
	@$(XXD_CONST_SEAL) $@ && rm -f $@.bak

$(BUNDLED_OBJS_OBJ): $(SRCDIR)/hull/bundled_objs.c $(INCDIR)/hull/bundled_objs.h $(EMBEDDED_BUNDLED_H) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<
else
$(BUNDLED_OBJS_OBJ): $(SRCDIR)/hull/bundled_objs.c $(INCDIR)/hull/bundled_objs.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<
endif

# vendored/embedded asset refresh targets (maintenance) -> mk/fetch.mk
include mk/fetch.mk

# wgpu-native config -> mk/vendor/wgpu.mk
include mk/vendor/wgpu.mk
# DuckDB static-libs config -> mk/vendor/duckdb.mk
include mk/vendor/duckdb.mk
# ── Platform-specific policy (the sandbox backend) ─────────────────
#
# PLATFORM is computed near the top. mk/platform/linux.mk defines the
# PLEDGE_* vars + compile rule (the Linux pledge/unveil polyfill);
# darwin/cosmo are thin seams (their OS specifics live with their
# vendor/feature). PLEDGE_OBJS defaults empty on non-Linux so the hull
# link references it unconditionally.
include mk/platform/$(PLATFORM).mk
PLEDGE_OBJS ?=

# ── Hull source files ───────────────────────────────────────────────

# Capability sources. The convention: `cap/*.c` is glob-included by DEFAULT and
# reducible subsystems are SUBTRACTED below (the ifeq/ifneq `filter-out` blocks).
# So a "base cap module" - a small always-in-base C capability with no HL_ENABLE_*
# gate and no --with archive (mime, blob, tar; see CLAUDE.md "Extension taxonomy")
# - needs NO Makefile edit: dropping cap/<name>.c into the glob rides CAP_OBJS
# automatically. Only tool.c / test.c (they need runtime/linker visibility from
# the runtime bindings) and the OPTIONAL subsystems (image, the DB backends, GPU,
# HTTP halves) are filtered out. Runtime-layer test bindings live in
# runtime/{lua,js}/mod_test.c (picked up via the JS_RT_SRCS / LUA_RT_SRCS globs).
CAP_SRCS := $(filter-out $(SRCDIR)/hull/cap/tool.c $(SRCDIR)/hull/cap/test.c,$(wildcard $(SRCDIR)/hull/cap/*.c))
ifeq ($(HL_ENABLE_IMAGE),0)
  # Image codecs off: drop the codec vtable + stb backend (stb obj already
  # emptied above). The per-runtime mod_image bindings are dropped from the
  # runtime sources below.
  CAP_SRCS := $(filter-out \
      $(SRCDIR)/hull/cap/image.c \
      $(SRCDIR)/hull/cap/image_stb.c, \
      $(CAP_SRCS))
endif
ifeq ($(HL_ENABLE_DB),0)
  # Umbrella off (no backend): drop the shared query surface + selector +
  # the connection registry too.
  CAP_SRCS := $(filter-out \
      $(SRCDIR)/hull/cap/db.c \
      $(SRCDIR)/hull/cap/db_select.c \
      $(SRCDIR)/hull/cap/db_registry.c, \
      $(CAP_SRCS))
endif
ifneq ($(HL_ENABLE_SQLITE),1)
  # SQLite backend, its UDF bridge, and the SQLite stmt-cache / query engine
  # (cap/db.c) are SQLite-only. The backend-agnostic bits (DSN selection in
  # db_select.c, the _hull_* guard in db_common.c) stay compiled for a
  # Postgres-only build.
  CAP_SRCS := $(filter-out \
      $(SRCDIR)/hull/cap/db.c \
      $(SRCDIR)/hull/cap/db_sqlite.c \
      $(SRCDIR)/hull/cap/db_udf.c, \
      $(CAP_SRCS))
endif
ifneq ($(HL_ENABLE_POSTGRES),1)
  # PostgreSQL wire backend: codec + connection + the vtable (the byte transport
  # is the shared cap/db_transport.c, gated separately below).
  CAP_SRCS := $(filter-out \
      $(SRCDIR)/hull/cap/db_postgres.c \
      $(SRCDIR)/hull/cap/pg_conn.c \
      $(SRCDIR)/hull/cap/pgwire.c, \
      $(CAP_SRCS))
endif
ifneq ($(HL_ENABLE_MYSQL),1)
  # MySQL / MariaDB wire backend: codec + connection + vtable. Off by default.
  CAP_SRCS := $(filter-out \
      $(SRCDIR)/hull/cap/db_mysql.c \
      $(SRCDIR)/hull/cap/mysql_conn.c \
      $(SRCDIR)/hull/cap/mysqlwire.c, \
      $(CAP_SRCS))
endif
# The one getaddrinfo loop (cap/net_resolve.c) the KlConnectOp transports share -
# net_stream, SMTP and db_transport. It builds Keel KlSockAddrs, so it goes when
# Keel is not linked (no HTTP half and no network DB/KV backend), as they do.
ifeq ($(HL_LINK_TLS),0)
  CAP_SRCS := $(filter-out $(SRCDIR)/hull/cap/net_resolve.c,$(CAP_SRCS))
endif
# Shared SQL-wire byte transport (cap/db_transport.c) over Keel v3 - backs BOTH
# the Postgres, MySQL, and Valkey wire clients (extracted from the byte-identical
# pg_transport.c / mysql_transport.c; docs/db_transport_extraction.md, and Valkey
# routed onto it in docs/valkey_keel_transport_slice5.md). Keep it iff any of those
# wire backends is enabled; drop it when none, so a base / sqlite-only build carries
# zero hl_db_transport_* symbols and no new Keel references.
ifeq ($(filter 1,$(HL_ENABLE_POSTGRES) $(HL_ENABLE_MYSQL) $(HL_ENABLE_VALKEY)),)
  CAP_SRCS := $(filter-out $(SRCDIR)/hull/cap/db_transport.c,$(CAP_SRCS))
endif
ifneq ($(HL_ENABLE_VALKEY),1)
  # Valkey/Redis KV backend (the first NON-SQL connection feature): RESP codec +
  # connection + the HlKvBackend vtable. Off by default; lives only in the
  # composed --with=valkey feature archive. The base-resident weak hook
  # (cap/kv_feature.c) and generic KV cap stay in CAP_SRCS.
  CAP_SRCS := $(filter-out \
      $(SRCDIR)/hull/cap/respwire.c \
      $(SRCDIR)/hull/cap/valkey_conn.c \
      $(SRCDIR)/hull/cap/valkey.c \
      $(SRCDIR)/hull/cap/valkey_register.c, \
      $(CAP_SRCS))
endif
ifneq ($(HL_ENABLE_DUCKDB),1)
  # DuckDB backend vtable (statically-linked libduckdb). Off by default.
  CAP_SRCS := $(filter-out \
      $(SRCDIR)/hull/cap/db_duckdb.c, \
      $(CAP_SRCS))
endif
ifneq ($(HL_ENABLE_GPU),1)
  # wgpu-native backend vtable (defines hl_gpu_backend_wgpu). Off by default.
  # Filtered out of the base entirely -- like db_duckdb.c -- NOT stub-compiled,
  # so the composable gpu feature (make feature-gpu) can supply the real
  # cap_gpu_wgpu.o without a base stub shadowing it at the compose link. The
  # generic gpu dispatch layer (cap/gpu.c) stays base-resident; only this
  # concrete backend is feature-gated.
  CAP_SRCS := $(filter-out \
      $(SRCDIR)/hull/cap/gpu_wgpu.c, \
      $(CAP_SRCS))
endif
ifeq ($(HL_ENABLE_HTTP_CLIENT),0)
  # CLIENT-only capability sources - http.fetch sync + async + SMTP send.
  CAP_SRCS := $(filter-out \
      $(SRCDIR)/hull/cap/http.c \
      $(SRCDIR)/hull/cap/http_async.c \
      $(SRCDIR)/hull/cap/http_stream.c \
      $(SRCDIR)/hull/cap/smtp.c \
      $(SRCDIR)/hull/cap/smtp_op.c \
      $(SRCDIR)/hull/cap/smtp_worker.c \
      $(SRCDIR)/hull/cap/smtp_tls.c \
      $(SRCDIR)/hull/cap/smtp_admit.c \
      $(SRCDIR)/hull/cap/smtp_submit.c \
      $(SRCDIR)/hull/cap/smtp_inflight.c \
      $(SRCDIR)/hull/cap/smtp_async.c \
      $(SRCDIR)/hull/cap/smtp_transport.c, \
      $(CAP_SRCS))
endif
# hull/net's transport composes Keel (KlConnectOp + the event loop). Keel is
# linked only when at least one HTTP half is on, so with BOTH off the stream
# cap goes too, and cap/ssh.c (which dials through it) with it.
# cap/net_policy.c and cap/ssh_policy.c deliberately stay: they are pure
# manifest policy with no Keel dependency, so the capability still refuses
# correctly in a build that cannot dial at all.
ifeq ($(HL_ENABLE_HTTP_CLIENT)$(HL_ENABLE_HTTP_SERVER),00)
  CAP_SRCS := $(filter-out $(SRCDIR)/hull/cap/net_stream.c $(SRCDIR)/hull/cap/ssh.c,$(CAP_SRCS))
endif
ifeq ($(HL_ENABLE_HTTP_SERVER),0)
  # SERVER-only capability sources - body reader (request bodies) +
  # WebSocket server. cap/test.c (in-process HTTP harness) is handled
  # separately below.
  CAP_SRCS := $(filter-out \
      $(SRCDIR)/hull/cap/ws.c \
      $(SRCDIR)/hull/cap/body.c \
      $(SRCDIR)/hull/cap/res_stream.c \
      $(SRCDIR)/hull/cap/sse_format.c, \
      $(CAP_SRCS))
endif
ifeq ($(HL_ENABLE_TUI),0)
  # Drop the TUI capability when disabled. cap/tui_width.c is dropped too: its
  # symbols (hl_tui_cp_width / hl_tui_utf8_decode) are used ONLY by cap/tui.c +
  # cap/tui_input.c, so it's dead weight in a TUI-free base and, crucially, must
  # travel WITH the tui feature archive so a whole-archive compose resolves those
  # references internally (GNU ld can't satisfy a force-loaded archive's refs from
  # an already-processed base lib). It's bundled into libhull_feature-tui.a below.
  # cap/tui_feature.c (the weak base hooks) is NOT dropped -- it stays
  # base-resident so hl_tui_feature_present always resolves.
  CAP_SRCS := $(filter-out \
      $(SRCDIR)/hull/cap/tui.c \
      $(SRCDIR)/hull/cap/tui_input.c \
      $(SRCDIR)/hull/cap/tui_width.c, \
      $(CAP_SRCS))
endif
CAP_OBJS := $(patsubst $(SRCDIR)/hull/cap/%.c,$(BUILDDIR)/cap_%.o,$(CAP_SRCS))
# The GPU compile helper's test hooks (HULL_TEST_GPU_HELPER, cap/gpu_helper.c;
# one of them makes the worker vouch for any source) are compiled in only
# with -DHL_GPU_HELPER_TEST_HOOKS: always in the unit tests' own copy of
# cap/gpu_helper.c (mk/tests.mk), and in the whole build with
# `make HL_GPU_HELPER_TEST_HOOKS=1` (tests/e2e_feature_gpu.sh). The same flag
# compiles cap/gpu_setup.c's HULL_TEST_GPU_NO_DEVICE hook (act as a host with
# no device; tests/e2e_gpu_hull_test.sh). A release build never has them
# (audit convergence §7.3).
HL_GPU_HELPER_TEST_HOOKS ?= 0
ifeq ($(HL_GPU_HELPER_TEST_HOOKS),1)
  CFLAGS += -DHL_GPU_HELPER_TEST_HOOKS
endif
# The command broker's test hooks (cap/exec_broker.c): a binary owned by
# this user passes the root-ownership check (no sudo in a test run), the
# broker's pid and a probe's readiness are logged. Only with
# `make HL_EXEC_TEST_HOOKS=1` (tests/e2e_exec_broker.sh); never in a release.
HL_EXEC_TEST_HOOKS ?= 0
ifeq ($(HL_EXEC_TEST_HOOKS),1)
  CFLAGS += -DHL_EXEC_TEST_HOOKS
endif
# The Keel refusal hook (include/hull/keel_calls.h): HULL_TEST_KEEL_REFUSE
# makes every kl_http_request_await_body / send_response refuse, so Hull's
# handling of a refusal is exercised end to end. Only with
# `make HL_KEEL_REFUSE_TEST_HOOKS=1` (tests/e2e_keel_refusals.sh); never in a
# release.
HL_KEEL_REFUSE_TEST_HOOKS ?= 0
ifeq ($(HL_KEEL_REFUSE_TEST_HOOKS),1)
  CFLAGS += -DHL_KEEL_REFUSE_TEST_HOOKS
endif
# The sandbox release gates' probe (hull._test_sandbox, runtime/lua/async.c):
# from inside a running app, reads PR_GET_MDWE and attempts an exec gain.
# Only with `make HL_SANDBOX_TEST_HOOKS=1` (tests/e2e_sandbox_gates.sh);
# never in a release.
HL_SANDBOX_TEST_HOOKS ?= 0
ifeq ($(HL_SANDBOX_TEST_HOOKS),1)
  CFLAGS += -DHL_SANDBOX_TEST_HOOKS
endif
# host_match is a domain-free leaf util (src/hull/utils/host_match.c) shared by
# the db / http / smtp host allowlists. Its link footprint is coextensive with
# the cap layer that calls it, so it rides in CAP_OBJS (which also feeds
# TEST_CAP_OBJS + every link list) rather than needing a per-list edit. Harmless
# where unreferenced (flavors with no db and no http).
HOST_MATCH_OBJ := $(BUILDDIR)/host_match.o
CAP_OBJS += $(HOST_MATCH_OBJ)
# hex is a domain-free leaf util (src/hull/utils/hex.c): the single home for the
# byte->hex-buffer transform (H1 / S2b, docs/h1_s2b_hex_ownership.md). Like
# host_match it rides CAP_OBJS, so it reaches the platform lib (base + cosmo),
# the hull binary, libhull, and every TEST_CAP_OBJS suite with one edit. Harmless
# where unreferenced. Consumers (signature/release/sbom/blob_store/db_postgres/
# verify_self/mod_tool) include it by relative path; it is not public API.
HEX_OBJ := $(BUILDDIR)/hex.o
CAP_OBJS += $(HEX_OBJ)
# base64 is the same kind of leaf (src/hull/utils/base64.c): the single home for
# base64 in C, used by SMTP AUTH PLAIN, PostgreSQL SCRAM and the terminal's
# OSC 52 clipboard write. Zero undefined symbols, so it widens no consumer's
# link closure; rides CAP_OBJS for the same reach as hex.
BASE64_OBJ := $(BUILDDIR)/base64.o
CAP_OBJS += $(BASE64_OBJ)
# host is the domain-free leaf util (src/hull/shared/host.c) owning every
# per-host fact a user-facing string depends on: the PATH list separator, the
# executable suffix a produced artifact needs (".com" for an APE on Windows),
# and how to spell "run this" in the host's shell. Like host_match/hex it rides
# CAP_OBJS, so it reaches the platform lib (base + cosmo), the hull binary,
# libhull, and every TEST_CAP_OBJS suite with one edit. libc-only.
HOST_OBJ := $(BUILDDIR)/host.o
CAP_OBJS += $(HOST_OBJ)
# cli_log owns the LOGGING POLICY for `hull <subcommand>` (serve.c owns the
# server's). Without it rxi/log.c's zero-initialized default applies and CLI
# output carries internal `src/hull/x.c:NNN:` coordinates. Rides CAP_OBJS too;
# every list carrying CAP_OBJS also carries LOG_OBJ (see TEST_COMMON_LIBS), so
# the log.c dependency always resolves.
CLI_LOG_OBJ := $(BUILDDIR)/cli_log.o
CAP_OBJS += $(CLI_LOG_OBJ)
# errno_name is the libc-only table behind `err.errno` on an SSH connect
# failure ("EHOSTUNREACH", ...): a value an app compares, where strerror is
# prose. Rides CAP_OBJS like host, so it reaches every list with one edit.
ERRNO_NAME_OBJ := $(BUILDDIR)/errno_name.o
CAP_OBJS += $(ERRNO_NAME_OBJ)
# main_signal lets app.main observe SIGINT / SIGTERM (shared/main_signal.h,
# platform gap 7): both runners install it around the main window. libc +
# the async backend vtable only; rides CAP_OBJS like host.
MAIN_SIGNAL_OBJ := $(BUILDDIR)/main_signal.o
CAP_OBJS += $(MAIN_SIGNAL_OBJ)
# state_dir resolves the per-user state directory an app.main tool declares
# (shared/state_dir.h, platform gap 3). libc + cache_dir's trust rule; rides
# CAP_OBJS like host.
STATE_DIR_OBJ := $(BUILDDIR)/state_dir.o
CAP_OBJS += $(STATE_DIR_OBJ)
# secret_env holds the manifest's declared secrets out of the environment
# (shared/secret_env.h, H9); rides CAP_OBJS like state_dir.
SECRET_ENV_OBJ := $(BUILDDIR)/secret_env.o
CAP_OBJS += $(SECRET_ENV_OBJ)
# http_unix checks and resolves manifest http.unix_sockets, the AF_UNIX
# sockets an http+unix:// URL may dial (shared/http_unix.h, #1228): the
# manifest's load check and the HTTP feature's dial paths. libc-only; rides
# CAP_OBJS like host.
HTTP_UNIX_OBJ := $(BUILDDIR)/http_unix.o
CAP_OBJS += $(HTTP_UNIX_OBJ)
# unix_path holds the entry rules, resolution and on-disk check every
# manifest-declared AF_UNIX socket shares (shared/unix_path.h): http_unix and
# the net.unix_socket.paths of cap/unix_sock.c. libc-only; rides CAP_OBJS like host.
UNIX_PATH_OBJ := $(BUILDDIR)/unix_path.o
CAP_OBJS += $(UNIX_PATH_OBJ)
# child_channel is a helper process on one inherited socket: spawn with fd 3,
# length-framed messages under deadlines, reap / kill (shared/child_channel.h).
# Used by the GPU compile helper and the build plugin runner. libc-only; rides
# CAP_OBJS like host.
CHILD_CHANNEL_OBJ := $(BUILDDIR)/child_channel.o
CAP_OBJS += $(CHILD_CHANNEL_OBJ)
# plain_value is the build plugin channel's value encoding (nil / bool / int64 /
# text / bytes / array / map, canonical; shared/plain_value.h), driven by the
# Lua and QuickJS walkers. libc-only; rides CAP_OBJS like host.
PLAIN_VALUE_OBJ := $(BUILDDIR)/plain_value.o
CAP_OBJS += $(PLAIN_VALUE_OBJ)
# build_plugin is the plugin side of a build plugin's channel: the inherited
# fd, the frames, the manifest preset (shared/build_plugin.h). Over
# child_channel; rides CAP_OBJS like host.
BUILD_PLUGIN_OBJ := $(BUILDDIR)/build_plugin.o
CAP_OBJS += $(BUILD_PLUGIN_OBJ)
# generation takes the pipeline generation a parent hands an app run from
# source, checks its payload hashes and installs the loaders' overlay
# (shared/generation.h). sh_json + the cap SHA-256; rides CAP_OBJS like host.
GENERATION_OBJ := $(BUILDDIR)/generation.o
CAP_OBJS += $(GENERATION_OBJ)
# dev_last_error writes the `hull dev --agent` load-failure sidecar, MAC'd
# under the session key (shared/dev_session.h): the served child and the
# supervisor. sh_json + the cap HMAC; rides CAP_OBJS like host.
DEV_LAST_ERROR_OBJ := $(BUILDDIR)/dev_last_error.o
CAP_OBJS += $(DEV_LAST_ERROR_OBJ)
# app_entry finds a TypeScript app entry (app.ts / app.mts) and refuses one
# beside another entry, for every place that looks for an app's entry
# (shared/app_entry.h). libc-only; rides CAP_OBJS like host.
APP_ENTRY_OBJ := $(BUILDDIR)/app_entry.o
CAP_OBJS += $(APP_ENTRY_OBJ)
# posture records the process's security posture, read back from the
# kernel, writes the receipt and admits the `hardened` profile (M3;
# shared/posture.h, docs/design/security_receipt.md). libc + the cap
# SHA-256; rides CAP_OBJS like app_entry. HL_VENDOR_HARDENED is the build
# fact the receipt reports: the vendored TUs got VENDOR_HARDEN's baseline.
POSTURE_OBJ := $(BUILDDIR)/posture.o
CAP_OBJS += $(POSTURE_OBJ)
POSTURE_DEFS := $(if $(or $(HULL_DISABLE_HARDENING),$(COSMO)),,-DHL_VENDOR_HARDENED=1)
# type_check finds the TypeScript compiler the app or the user installed and
# reads its diagnostic line (`hull check --types`, `hull dev`;
# shared/type_check.h). libc + host; rides CAP_OBJS like app_entry.
TYPE_CHECK_OBJ := $(BUILDDIR)/type_check.o
CAP_OBJS += $(TYPE_CHECK_OBJ)
# stdin_secret reads one line from stdin with echo off on a terminal
# (app.main's ctx.stdin read_secret / readSecret; shared/stdin_secret.h,
# platform gap 4). libc + termios; rides CAP_OBJS like host.
STDIN_SECRET_OBJ := $(BUILDDIR)/stdin_secret.o
CAP_OBJS += $(STDIN_SECRET_OBJ)
# cosmo_tls_flags: the flag-preserving cosmocc 5.x TLS helpers (see the
# HL_COSMO_TLS_HELPERS probe above). Cosmo only; rides CAP_OBJS so the platform
# lib carries it and every app link resolves the helpers to it, never to
# libcosmo's tlsasm.o.
ifdef COSMO
COSMO_TLS_FLAGS_OBJ := $(BUILDDIR)/cosmo_tls_flags.o
CAP_OBJS += $(COSMO_TLS_FLAGS_OBJ)
endif
CAP_TOOL_OBJ := $(BUILDDIR)/cap_tool.o
# cap/test.c is the in-process HTTP test harness - depends on KlRouter
# and the rest of Keel's request/response machinery. Server-only.
ifeq ($(HL_ENABLE_HTTP_SERVER),0)
CAP_TEST_OBJ :=
else
CAP_TEST_OBJ := $(BUILDDIR)/cap_test.o
endif

# Standalone Event, EventTarget, DOMException and experimental AbortSignal.
HL_ENABLE_TEXT_ENCODER ?= 0
TEXT_ENCODER_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_TEXT_ENCODER)))
ifeq ($(TEXT_ENCODER_ENABLED),1)
  CFLAGS += -DHL_ENABLE_TEXT_ENCODER
endif
HL_ENABLE_TEXT_DECODER ?= 0
TEXT_DECODER_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_TEXT_DECODER)))
ifeq ($(HL_ENABLE_TEXT_DECODER),1)
  CFLAGS += -DHL_ENABLE_TEXT_DECODER
endif
HL_ENABLE_HEADERS ?= 0
HEADERS_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_HEADERS)))
ifeq ($(HL_ENABLE_HEADERS),1)
  CFLAGS += -DHL_ENABLE_HEADERS
endif
HL_ENABLE_URL ?= 0
HL_ENABLE_URL_SEARCH_PARAMS ?= $(HL_ENABLE_URL)
URL_SEARCH_PARAMS_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_URL_SEARCH_PARAMS)))
ifeq ($(HL_ENABLE_URL_SEARCH_PARAMS),1)
  CFLAGS += -DHL_ENABLE_URL_SEARCH_PARAMS
endif
URL_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_URL)))
ifeq ($(URL_ENABLED),1)
  ifneq ($(HL_ENABLE_URL_SEARCH_PARAMS),1)
    $(error URL requires URL_SEARCH_PARAMS)
  endif
  CFLAGS += -DHL_ENABLE_URL
endif
HL_ENABLE_FORM_DATA ?= 0
FORM_DATA_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_FORM_DATA)))
ifeq ($(HL_ENABLE_FORM_DATA),1)
  ifneq ($(HL_ENABLE_FILE),1)
    $(error FORM_DATA requires FILE)
  endif
  CFLAGS += -DHL_ENABLE_FORM_DATA
endif
HL_ENABLE_EVENT_TARGET ?= 0
EVENT_TARGET_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_EVENT_TARGET)))
ifeq ($(HL_ENABLE_EVENT_TARGET),1)
  CFLAGS += -DHL_ENABLE_EVENT_TARGET
endif
HL_ENABLE_DOM_EXCEPTION ?= 0
DOM_EXCEPTION_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_DOM_EXCEPTION)))
ifeq ($(HL_ENABLE_DOM_EXCEPTION),1)
  CFLAGS += -DHL_ENABLE_DOM_EXCEPTION
endif
HL_ENABLE_STRUCTURED_CLONE ?= 0
STRUCTURED_CLONE_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_STRUCTURED_CLONE)))
ifeq ($(HL_ENABLE_STRUCTURED_CLONE),1)
  ifneq ($(HL_ENABLE_DOM_EXCEPTION),1)
    $(error structuredClone requires DOMException)
  endif
  CFLAGS += -DHL_ENABLE_STRUCTURED_CLONE
endif
HL_ENABLE_WEB_PERFORMANCE ?= 0
WEB_PERFORMANCE_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_WEB_PERFORMANCE)))
ifeq ($(WEB_PERFORMANCE_ENABLED),1)
  CFLAGS += -DHL_ENABLE_WEB_PERFORMANCE
endif
HL_ENABLE_WEB_BASE64 ?= 0
WEB_BASE64_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_WEB_BASE64)))
ifeq ($(WEB_BASE64_ENABLED),1)
  ifneq ($(DOM_EXCEPTION_ENABLED),1)
    $(error web_base64 requires DOMException)
  endif
  CFLAGS += -DHL_ENABLE_WEB_BASE64
endif
HL_ENABLE_WEB_CRYPTO ?= 0
WEB_CRYPTO_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_WEB_CRYPTO)))
HL_ENABLE_WEB_RANDOM_UUID ?= 0
ifeq ($(HL_ENABLE_WEB_RANDOM_UUID),1)
  ifneq ($(WEB_CRYPTO_ENABLED),1)
    $(error crypto.randomUUID requires Web Crypto)
  endif
  CFLAGS += -DHL_ENABLE_WEB_RANDOM_UUID
endif
HL_ENABLE_WEB_SUBTLE_CRYPTO ?= 0
ifeq ($(HL_ENABLE_WEB_SUBTLE_CRYPTO),1)
  ifneq ($(WEB_CRYPTO_ENABLED),1)
    $(error SubtleCrypto requires Web Crypto)
  endif
  CFLAGS += -DHL_ENABLE_WEB_SUBTLE_CRYPTO
endif
ifeq ($(WEB_CRYPTO_ENABLED),1)
  ifneq ($(DOM_EXCEPTION_ENABLED),1)
    $(error web_crypto requires DOMException)
  endif
  CFLAGS += -DHL_ENABLE_WEB_CRYPTO
endif
HL_ENABLE_WEB_TIMERS ?= 0
WEB_TIMERS_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_WEB_TIMERS)))
ifeq ($(WEB_TIMERS_ENABLED),1)
  CFLAGS += -DHL_ENABLE_WEB_TIMERS
endif
HL_ENABLE_ABORT_SIGNAL ?= 0
ABORT_SIGNAL_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_ABORT_SIGNAL)))
ifeq ($(HL_ENABLE_ABORT_SIGNAL),1)
  ifneq ($(HL_ENABLE_EVENT_TARGET),1)
    $(error AbortSignal requires EventTarget)
  endif
  ifneq ($(HL_ENABLE_DOM_EXCEPTION),1)
    $(error AbortSignal requires DOMException)
  endif
  CFLAGS += -DHL_ENABLE_ABORT_SIGNAL
endif
HL_ENABLE_READABLE_STREAM ?= 0
READABLE_STREAM_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_READABLE_STREAM)))
ifeq ($(HL_ENABLE_READABLE_STREAM),1)
  CFLAGS += -DHL_ENABLE_READABLE_STREAM
endif
HL_ENABLE_READABLE_BYTE_STREAM ?= 0
READABLE_BYTE_STREAM_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_READABLE_BYTE_STREAM)))
ifeq ($(HL_ENABLE_READABLE_BYTE_STREAM),1)
  ifneq ($(HL_ENABLE_READABLE_STREAM),1)
    $(error Readable byte streams require ReadableStream)
  endif
  CFLAGS += -DHL_ENABLE_READABLE_BYTE_STREAM
endif
HL_ENABLE_READABLE_TEE ?= 0
READABLE_TEE_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_READABLE_TEE)))
ifeq ($(HL_ENABLE_READABLE_TEE),1)
  ifneq ($(HL_ENABLE_READABLE_STREAM),1)
    $(error ReadableStream.tee requires ReadableStream)
  endif
  CFLAGS += -DHL_ENABLE_READABLE_TEE
endif
HL_ENABLE_READABLE_ASYNC_ITERATION ?= 0
READABLE_ASYNC_ITERATION_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_READABLE_ASYNC_ITERATION)))
ifeq ($(HL_ENABLE_READABLE_ASYNC_ITERATION),1)
  ifneq ($(HL_ENABLE_READABLE_STREAM),1)
    $(error ReadableStream async iteration requires ReadableStream)
  endif
  CFLAGS += -DHL_ENABLE_READABLE_ASYNC_ITERATION
endif
HL_ENABLE_WRITABLE_STREAM ?= 0
WRITABLE_STREAM_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_WRITABLE_STREAM)))
ifeq ($(HL_ENABLE_WRITABLE_STREAM),1)
  ifneq ($(HL_ENABLE_ABORT_SIGNAL),1)
    $(error WritableStream requires AbortSignal for controller.signal)
  endif
  CFLAGS += -DHL_ENABLE_WRITABLE_STREAM
endif
HL_ENABLE_QUEUING_STRATEGIES ?= 0
QUEUING_STRATEGIES_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_QUEUING_STRATEGIES)))
ifeq ($(HL_ENABLE_QUEUING_STRATEGIES),1)
  CFLAGS += -DHL_ENABLE_QUEUING_STRATEGIES
endif
HL_ENABLE_STREAM_PIPE_TO ?= 0
STREAM_PIPE_TO_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_STREAM_PIPE_TO)))
ifeq ($(HL_ENABLE_STREAM_PIPE_TO),1)
  ifneq ($(HL_ENABLE_READABLE_STREAM),1)
    $(error ReadableStream.pipeTo requires ReadableStream)
  endif
  ifneq ($(HL_ENABLE_WRITABLE_STREAM),1)
    $(error ReadableStream.pipeTo requires WritableStream)
  endif
  ifneq ($(HL_ENABLE_ABORT_SIGNAL),1)
    $(error ReadableStream.pipeTo requires AbortSignal)
  endif
  CFLAGS += -DHL_ENABLE_STREAM_PIPE_TO
endif
HL_ENABLE_TRANSFORM_STREAM ?= 0
TRANSFORM_STREAM_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_TRANSFORM_STREAM)))
ifeq ($(HL_ENABLE_TRANSFORM_STREAM),1)
  ifneq ($(HL_ENABLE_READABLE_STREAM),1)
    $(error TransformStream requires ReadableStream)
  endif
  ifneq ($(HL_ENABLE_WRITABLE_STREAM),1)
    $(error TransformStream requires WritableStream)
  endif
  CFLAGS += -DHL_ENABLE_TRANSFORM_STREAM
endif
HL_ENABLE_STREAM_PIPE_THROUGH ?= 0
STREAM_PIPE_THROUGH_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_STREAM_PIPE_THROUGH)))
ifeq ($(HL_ENABLE_STREAM_PIPE_THROUGH),1)
  ifneq ($(HL_ENABLE_STREAM_PIPE_TO),1)
    $(error ReadableStream.pipeThrough requires pipeTo)
  endif
  CFLAGS += -DHL_ENABLE_STREAM_PIPE_THROUGH
endif
# Synchronous File API foundation, default off and independently composable.
HL_ENABLE_BLOB ?= 0
BLOB_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_BLOB)))
ifeq ($(HL_ENABLE_BLOB),1)
  CFLAGS += -DHL_ENABLE_BLOB
endif
HL_ENABLE_FILE ?= 0
FILE_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_FILE)))
ifeq ($(HL_ENABLE_FILE),1)
  ifneq ($(HL_ENABLE_BLOB),1)
    $(error HL_ENABLE_FILE=1 requires HL_ENABLE_BLOB=1)
  endif
  CFLAGS += -DHL_ENABLE_FILE
endif

# JS runtime sources
HL_ENABLE_FETCH ?= 0
FETCH_ENABLED := $(if $(filter lua,$(RUNTIME)),0,$(if $(filter 0,$(HL_ENABLE_JS)),0,$(HL_ENABLE_FETCH)))
ifeq ($(FETCH_ENABLED),1)
  ifneq ($(HEADERS_ENABLED)$(URL_ENABLED)$(ABORT_SIGNAL_ENABLED)$(BLOB_ENABLED)$(TEXT_ENCODER_ENABLED)$(TEXT_DECODER_ENABLED)$(READABLE_BYTE_STREAM_ENABLED)$(READABLE_TEE_ENABLED),11111111)
    $(error Fetch requires Headers, URL, AbortSignal, Blob, TextEncoder, TextDecoder, byte streams and tee)
  endif
  ifeq ($(HL_ENABLE_HTTP_CLIENT),0)
    $(error Fetch requires the HTTP client)
  endif
  CFLAGS += -DHL_ENABLE_FETCH
endif
HL_ENABLE_FETCH_FORM_DATA ?= 0
HL_ENABLE_RESPONSE_REDIRECT ?= 0
ifeq ($(HL_ENABLE_RESPONSE_REDIRECT),1)
  ifneq ($(FETCH_ENABLED),1)
    $(error Response.redirect requires Fetch)
  endif
  CFLAGS += -DHL_ENABLE_RESPONSE_REDIRECT
endif
ifeq ($(HL_ENABLE_FETCH_FORM_DATA),1)
  ifneq ($(FETCH_ENABLED)$(FORM_DATA_ENABLED),11)
    $(error Fetch formData requires Fetch and FormData)
  endif
  CFLAGS += -DHL_ENABLE_FETCH_FORM_DATA
endif
HL_ENABLE_WEB_HANDLER ?= 0
ifeq ($(HL_ENABLE_WEB_HANDLER),1)
  ifneq ($(FETCH_ENABLED)$(HL_ENABLE_HTTP_SERVER),11)
    $(error Web handlers require Fetch and the native server)
  endif
  CFLAGS += -DHL_ENABLE_WEB_HANDLER
endif
HL_ENABLE_WEB_REQUEST_STREAM ?= 0
ifeq ($(HL_ENABLE_WEB_REQUEST_STREAM),1)
  ifneq ($(HL_ENABLE_WEB_HANDLER),1)
    $(error Incoming Web request streams require Web handlers)
  endif
  CFLAGS += -DHL_ENABLE_WEB_REQUEST_STREAM
endif
JS_RT_SRCS := $(wildcard $(SRCDIR)/hull/runtime/js/*.c)
ifeq ($(HL_ENABLE_IMAGE),0)
  JS_RT_SRCS := $(filter-out $(SRCDIR)/hull/runtime/js/mod_image.c,$(JS_RT_SRCS))
endif
ifeq ($(HL_ENABLE_DB),0)
  JS_RT_SRCS := $(filter-out \
      $(SRCDIR)/hull/runtime/js/mod_db.c \
      $(SRCDIR)/hull/runtime/js/mod_db_udf.c \
      $(SRCDIR)/hull/runtime/js/worker_db.c, \
      $(JS_RT_SRCS))
endif
ifeq ($(HL_ENABLE_HTTP_CLIENT),0)
  # CLIENT-only JS bindings: http.fetch + SMTP send.
  JS_RT_SRCS := $(filter-out \
      $(SRCDIR)/hull/runtime/js/mod_http_client.c \
      $(SRCDIR)/hull/runtime/js/mod_smtp.c, \
      $(JS_RT_SRCS))
endif
ifeq ($(HL_ENABLE_HTTP_SERVER),0)
  # SERVER-only JS bindings: app.ws/app.sse/app.get/etc + their backends.
  # mod_test depends on hl_cap_test_dispatch which is in cap/test.c -
  # both drop together (cap/test is filtered above).
  JS_RT_SRCS := $(filter-out \
      $(SRCDIR)/hull/runtime/js/mod_ws_server.c \
      $(SRCDIR)/hull/runtime/js/mod_ws_client.c \
      $(SRCDIR)/hull/runtime/js/mod_http_server.c \
      $(SRCDIR)/hull/runtime/js/mod_sse.c \
      $(SRCDIR)/hull/runtime/js/req_signal.c \
      $(SRCDIR)/hull/runtime/js/res_stream.c \
      $(SRCDIR)/hull/runtime/js/mod_test.c \
      $(SRCDIR)/hull/runtime/js/routes.c \
      $(SRCDIR)/hull/runtime/js/dispatch.c \
      $(SRCDIR)/hull/runtime/js/sse.c \
      $(SRCDIR)/hull/runtime/js/ws.c \
      $(SRCDIR)/hull/runtime/js/timers.c \
      $(SRCDIR)/hull/runtime/js/mod_request.c \
      $(SRCDIR)/hull/runtime/js/bindings.c \
      $(SRCDIR)/hull/runtime/js/bindings_response.c, \
      $(JS_RT_SRCS))
endif
ifeq ($(HL_ENABLE_TUI),0)
  # The tui native bridge moves to libhull_feature-tui.a (composed feature) -
  # drop it from the base (which keeps only the weak feature hooks in
  # cap/tui_feature.c). Pairs with the cap/tui.c + tui_input.c filter above.
  JS_RT_SRCS := $(filter-out \
      $(SRCDIR)/hull/runtime/js/mod_tui.c, \
      $(JS_RT_SRCS))
endif
ifneq ($(TEXT_ENCODER_ENABLED),1)
  JS_RT_SRCS := $(filter-out $(SRCDIR)/hull/runtime/js/text_encoder.c,$(JS_RT_SRCS))
endif
ifneq ($(TEXT_DECODER_ENABLED),1)
  JS_RT_SRCS := $(filter-out $(SRCDIR)/hull/runtime/js/text_decoder.c,$(JS_RT_SRCS))
endif
JS_RT_OBJS := $(patsubst $(SRCDIR)/hull/runtime/js/%.c,$(BUILDDIR)/js_%.o,$(JS_RT_SRCS))

# Lua runtime sources
LUA_RT_SRCS := $(wildcard $(SRCDIR)/hull/runtime/lua/*.c)
ifeq ($(HL_ENABLE_IMAGE),0)
  LUA_RT_SRCS := $(filter-out $(SRCDIR)/hull/runtime/lua/mod_image.c,$(LUA_RT_SRCS))
endif
ifeq ($(HL_ENABLE_DB),0)
  LUA_RT_SRCS := $(filter-out \
      $(SRCDIR)/hull/runtime/lua/mod_db.c \
      $(SRCDIR)/hull/runtime/lua/mod_db_udf.c \
      $(SRCDIR)/hull/runtime/lua/worker_db.c, \
      $(LUA_RT_SRCS))
endif
ifeq ($(HL_ENABLE_HTTP_CLIENT),0)
  LUA_RT_SRCS := $(filter-out \
      $(SRCDIR)/hull/runtime/lua/mod_http_client.c \
      $(SRCDIR)/hull/runtime/lua/mod_smtp.c, \
      $(LUA_RT_SRCS))
endif
ifeq ($(HL_ENABLE_HTTP_SERVER),0)
  LUA_RT_SRCS := $(filter-out \
      $(SRCDIR)/hull/runtime/lua/mod_ws_server.c \
      $(SRCDIR)/hull/runtime/lua/mod_ws_client.c \
      $(SRCDIR)/hull/runtime/lua/mod_http_server.c \
      $(SRCDIR)/hull/runtime/lua/mod_sse.c \
      $(SRCDIR)/hull/runtime/lua/req_signal.c \
      $(SRCDIR)/hull/runtime/lua/res_stream.c \
      $(SRCDIR)/hull/runtime/lua/mod_test.c \
      $(SRCDIR)/hull/runtime/lua/routes.c \
      $(SRCDIR)/hull/runtime/lua/dispatch.c \
      $(SRCDIR)/hull/runtime/lua/sse.c \
      $(SRCDIR)/hull/runtime/lua/ws.c \
      $(SRCDIR)/hull/runtime/lua/timers.c \
      $(SRCDIR)/hull/runtime/lua/mod_request.c \
      $(SRCDIR)/hull/runtime/lua/bindings.c \
      $(SRCDIR)/hull/runtime/lua/bindings_response.c, \
      $(LUA_RT_SRCS))
endif
ifeq ($(HL_ENABLE_TUI),0)
  # The tui native bridge moves to libhull_feature-tui.a (composed feature) -
  # drop it from the base, which carries only the weak feature hooks
  # (cap/tui_feature.c). Pairs with the cap/tui.c + tui_input.c filter above.
  LUA_RT_SRCS := $(filter-out \
      $(SRCDIR)/hull/runtime/lua/mod_tui.c, \
      $(LUA_RT_SRCS))
endif
LUA_RT_OBJS := $(patsubst $(SRCDIR)/hull/runtime/lua/%.c,$(BUILDDIR)/lua_rt_%.o,$(LUA_RT_SRCS))

# Command module sources
CMD_SRCS := $(wildcard $(SRCDIR)/hull/commands/*.c)
ifeq ($(HL_ENABLE_DB),0)
  CMD_SRCS := $(filter-out $(SRCDIR)/hull/commands/migrate.c,$(CMD_SRCS))
endif
ifeq ($(HL_ENABLE_HTTP_CLIENT),0)
  # `hull update` and `hull tools install` use Keel's HTTPS client to
  # fetch releases / tool binaries.
  CMD_SRCS := $(filter-out \
      $(SRCDIR)/hull/commands/update.c \
      $(SRCDIR)/hull/commands/tools.c, \
      $(CMD_SRCS))
endif
ifeq ($(HL_ENABLE_HTTP_SERVER),0)
  # SERVER-side commands:
  #   - `hull dev` forks a serve subprocess (no server = no point).
  #   - `hull test` exercises the in-process HTTP harness (cap/test.c +
  #     test_runner.c, both KlRouter-bound).
  #   - `hull agent` / `hull mcp` are introspection tools targeting a
  #     running HTTP server (most subcommands call hl_agent_endpoint /
  #     hl_agent_request / hl_agent_test which need a live harness).
  # A future `cmd_agent_cli.c` could expose just the DB / schema / routes
  # subcommands that don't need a running server.
  CMD_SRCS := $(filter-out \
      $(SRCDIR)/hull/commands/dev.c \
      $(SRCDIR)/hull/commands/test.c \
      $(SRCDIR)/hull/commands/agent.c \
      $(SRCDIR)/hull/commands/mcp.c, \
      $(CMD_SRCS))
endif
# `hull __extract-manifest-js` is the isolated child that reads a .js app's
# manifest (#427). Without a JS runtime there is nothing for it to run.
#
# Two ways to have no JS, and they are NOT the same variable: HL_ENABLE_JS=0
# drops it wholesale, while RUNTIME=lua leaves HL_ENABLE_JS at its default 1
# and merely omits -DHL_ENABLE_JS from CFLAGS (see the runtime selection
# above). Keying on HL_ENABLE_JS alone missed the RUNTIME=lua build.
ifeq ($(HL_ENABLE_JS),0)
  CMD_SRCS := $(filter-out $(SRCDIR)/hull/commands/extract_manifest_js.c,$(CMD_SRCS))
endif
ifeq ($(RUNTIME),lua)
  CMD_SRCS := $(filter-out $(SRCDIR)/hull/commands/extract_manifest_js.c,$(CMD_SRCS))
endif
CMD_OBJS := $(patsubst $(SRCDIR)/hull/commands/%.c,$(BUILDDIR)/cmd_%.o,$(CMD_SRCS))

# Helpers shared by every runtime cache module (arch/endian tag,
# hex encoder, lazy blob_store singleton). Built once, linked into
# every cache. Defined here (above the runtime selection) so the
# `:=` assignments below see it.
RUNTIME_CACHE_COMMON_OBJ := $(BUILDDIR)/runtime_cache_common.o

# Select which runtimes to build. `RUNTIME_CACHE_COMMON_OBJ` is added
# unconditionally - every runtime cache (Lua + JS, bytecode + template)
# links against the same shared helpers, so any build that compiles
# any runtime needs it.
ifeq ($(RUNTIME),js)
  RT_OBJS   := $(JS_RT_OBJS) $(RUNTIME_CACHE_COMMON_OBJ)
  VEND_OBJS := $(QJS_OBJS)
  CFLAGS    += -DHL_ENABLE_JS
else ifeq ($(RUNTIME),lua)
  RT_OBJS   := $(LUA_RT_OBJS) $(RUNTIME_CACHE_COMMON_OBJ)
  VEND_OBJS := $(LUA_OBJS)
  CFLAGS    += -DHL_ENABLE_LUA
else
  # default: both runtimes
  RT_OBJS   := $(JS_RT_OBJS) $(LUA_RT_OBJS) $(RUNTIME_CACHE_COMMON_OBJ)
  VEND_OBJS := $(QJS_OBJS) $(LUA_OBJS)
  CFLAGS    += -DHL_ENABLE_JS -DHL_ENABLE_LUA
endif

ALLOC_OBJ      := $(BUILDDIR)/hull_alloc.o
ASYNC_OBJ      := $(BUILDDIR)/hull_async.o
# hull_compress.c wraps kl_response_body_compress for HTTP response
# bodies (server-side). Drop when the server is off.
ifeq ($(HL_ENABLE_HTTP_SERVER),0)
COMPRESS_OBJ   :=
else
COMPRESS_OBJ   := $(BUILDDIR)/hull_compress.o
endif
MINIZ_OBJ      := $(BUILDDIR)/miniz.o
ifeq ($(HL_ENABLE_DB),0)
WORKER_DB_OBJ  :=
else
WORKER_DB_OBJ  := $(BUILDDIR)/worker_db.o
endif
WORKER_WASM_OBJ := $(BUILDDIR)/worker_wasm.o
MANIFEST_OBJ     := $(BUILDDIR)/manifest.o $(BUILDDIR)/manifest_lua.o $(BUILDDIR)/manifest_js.o $(BUILDDIR)/manifest_extract_file.o
MODULE_REGISTRY_OBJ := $(BUILDDIR)/module_registry.o
MODULE_RESOLVER_OBJ := $(BUILDDIR)/module_resolver.o
MODULE_OBJ       := $(MODULE_REGISTRY_OBJ) $(MODULE_RESOLVER_OBJ)
SANDBOX_OBJ      := $(BUILDDIR)/sandbox.o
SANDBOX_TOOL_OBJ := $(BUILDDIR)/sandbox_tool.o
EMBED_OBJ        := $(BUILDDIR)/embed.o

# Async backend implementations
#   async/keel.c - wraps Keel's KlEventCtx + KlThreadPool. Compiled
#                  whenever Keel is linked (either HTTP half on).
#   async/poll.c - freestanding poll(2) + pthread impl. Always built;
#                  selected by hl_async_backend() when neither HTTP
#                  half is compiled in.
ASYNC_BACKEND_SRCS := $(wildcard $(SRCDIR)/hull/async/*.c)
# Drop the Keel event-loop backend (async/keel.c) from the base when HTTP is off
# OR when building the Keel-less app-build base (HL_KEEL_FEATURE=1):
# the base keeps only the weak poll backend, and async/keel.c (the strong
# hl_async_backend override) composes back in the whole-archived http feature.
ifneq ($(filter 1,$(if $(filter 0,$(HL_ENABLE_HTTP_ANY)),1,) $(HL_KEEL_FEATURE)),)
  ASYNC_BACKEND_SRCS := $(filter-out $(SRCDIR)/hull/async/keel.c,$(ASYNC_BACKEND_SRCS))
endif
ASYNC_BACKEND_OBJS := $(patsubst $(SRCDIR)/hull/async/%.c,$(BUILDDIR)/async_%.o,$(ASYNC_BACKEND_SRCS))

# Net backend implementations
#   net/keel.c - Keel-backed HlNetBackend (op_suspend / op_complete
#                pair). Server-only: the only callers are server-side
#                connection-bound request suspension. CLIENT-only or
#                pure-compute builds use the no-op stubs in async/poll.c.
NET_BACKEND_SRCS := $(wildcard $(SRCDIR)/hull/net/*.c)
# Drop the Keel net backend (net/keel.c) from the base when the server is off OR
# when building the Keel-less app-build base (HL_KEEL_FEATURE=1): net/keel.c
# references kl_async_* and would re-pull Keel via shared/async.o. The weak no-op
# stubs in async/poll.c stand in the base; net/keel.c composes back (strong) in
# the whole-archived http feature on needs_http.
ifneq ($(filter 1,$(if $(filter 0,$(HL_ENABLE_HTTP_SERVER)),1,) $(HL_KEEL_FEATURE)),)
  NET_BACKEND_SRCS :=
endif
NET_BACKEND_OBJS := $(patsubst $(SRCDIR)/hull/net/%.c,$(BUILDDIR)/net_%.o,$(NET_BACKEND_SRCS))

# Test-specific objects (single runtime - avoids pulling Lua into JS tests
# and vice versa). After roadmap item G the per-runtime extractors live in
# their own .c files that auto-#ifdef-out, so single-runtime tests just
# pull manifest.o (shared helpers) + the relevant extractor.
MANIFEST_JS_OBJ  := $(BUILDDIR)/manifest.o $(BUILDDIR)/manifest_js.o
MANIFEST_LUA_OBJ := $(BUILDDIR)/manifest.o $(BUILDDIR)/manifest_lua.o
# The test runtimes' mod_test.c (its only caller) is dropped without the HTTP
# server, as cap_test.o is, so the dispatch helper goes with it.
ifeq ($(HL_ENABLE_HTTP_SERVER),0)
CAP_TEST_JS_OBJ  :=
CAP_TEST_LUA_OBJ :=
else
CAP_TEST_JS_OBJ  := $(BUILDDIR)/cap_test_dispatch.o
CAP_TEST_LUA_OBJ := $(BUILDDIR)/cap_test_dispatch.o
endif
# Note: the JS/Lua test bindings now live in {JS,LUA}_RT_OBJS
# (runtime/{lua,js}/mod_test.c); only the pure-C dispatch helper needs
# to be linked separately. (Item E: cap layer is now runtime-free.)
TOOL_OBJ       := $(BUILDDIR)/tool.o $(BUILDDIR)/tool_orchestration.o
SIG_OBJ        := $(BUILDDIR)/signature.o
RELEASE_OBJ    := $(BUILDDIR)/release.o
# release_io.o holds the HTTPS fetch path (hull update / tools install) AND
# the offline release helpers (platform, self_path, json_str, sha256_hex,
# find_checksum, atomic_write). The HTTPS half is #ifdef HL_ENABLE_HTTP_CLIENT
# inside the TU; the offline half is always needed (verify-self + the
# platform-signature verifier), so the object is always built and linked.
RELEASE_IO_OBJ := $(BUILDDIR)/release_io.o
# tools_install.o is always linked - `hl_tools_lookup_path` is used by
# cap/wasm.c for wamrc resolution even on HL_ENABLE_HTTP_CLIENT=0 builds.
TOOLS_INSTALL_OBJ := $(BUILDDIR)/tools_install.o
# Platform manifest builder + signer + verifier + per-arch extractor.
# Pure functions; reuses release.c (sign/verify) + release_io.c
# (find_checksum). Always built - verify path uses it on every signed
# app, regardless of HL_ENABLE_HTTP_CLIENT.
PLATFORM_SIG_OBJ := $(BUILDDIR)/platform_sig.o
# Accessor for the embedded signed platform-sig blob. CI's
# sign-platform-manifest job emits the header it includes; local
# builds get a placeholder that signals "no embedded blob" via the
# accessor's -1 return. NOT in PLATFORM_OBJS - apps don't need the
# embedded blob (they carry their own copy in package.sig.platform);
# only the hull binary itself reads it.
EMBEDDED_PLATFORM_SIG_OBJ := $(BUILDDIR)/embedded_platform_sig.o
EMBEDDED_PLATFORM_SIG_H   := $(BUILDDIR)/embedded_platform_sig.h
# Auto-detect whether the real (CI-signed) header is present. If the
# file exists AND is non-trivial (>1 KB, since real signed blob runs
# ~hundreds of bytes per arch + sig), enable HL_EMBED_PLATFORM_SIG.
# Otherwise the placeholder accessor short-circuits.
ifneq ($(wildcard $(EMBEDDED_PLATFORM_SIG_H)),)
HL_EMBED_PLATFORM_SIG := $(shell test $$(wc -c < $(EMBEDDED_PLATFORM_SIG_H) 2>/dev/null || echo 0) -gt 1024 && echo 1 || echo 0)
else
HL_EMBED_PLATFORM_SIG := 0
endif
ifeq ($(HL_EMBED_PLATFORM_SIG),1)
CFLAGS += -DHL_EMBED_PLATFORM_SIG
endif
# test_runner.c uses KlRouter to dispatch in-process test requests -
# server-only.
ifeq ($(HL_ENABLE_HTTP_SERVER),0)
TEST_RUNNER_OBJ :=
else
TEST_RUNNER_OBJ := $(BUILDDIR)/test_runner.o
endif
RUNTIME_FACTORY_OBJ := $(BUILDDIR)/runtime_factory.o
# Explicit empty default for the composable runtime-factory seam. The base ships
# NO weak default for hl_runtime_feature_factories() (see runtime/factory.c), so
# a forgotten override is a link-time error, not a silent empty-runtime boot.
# Non-app link targets that compose no runtime (the unit-test binaries, which
# init runtimes directly) link this explicit empty. (The sibling stdlib seam
# hl_stdlib_feature_entries() has no such stub: every consumer today links a real
# registry - the toolchain one or a produced app's emitted one.)
RUNTIME_FACTORY_NONE_OBJ := $(BUILDDIR)/runtime_factory_none.o
# (RUNTIME_CACHE_COMMON_OBJ is defined earlier - see the runtime
# selection block - because RT_OBJS references it.)
# static.c serves embedded static files via Keel response writers -
# server-only.
ifeq ($(HL_ENABLE_HTTP_SERVER),0)
STATIC_OBJ     :=
else
STATIC_OBJ     := $(BUILDDIR)/hull_static.o
endif
BUILD_ASSET_OBJ      := $(BUILDDIR)/build_assets.o
BUILD_ASSET_STUB_OBJ := $(BUILDDIR)/build_assets_stub.o
ifeq ($(HL_ENABLE_DB),0)
MIGRATE_OBJ    :=
else
MIGRATE_OBJ    := $(BUILDDIR)/migrate.o
endif
VFS_OBJ        := $(BUILDDIR)/vfs.o
STDLIB_FEATURE_OBJ := $(BUILDDIR)/stdlib_feature.o
PATH_NORM_OBJ  := $(BUILDDIR)/path_normalize.o
THREAD_AFFINITY_OBJ := $(BUILDDIR)/thread_affinity.o
LOG_LOCK_OBJ   := $(BUILDDIR)/log_lock.o
# Low-level content-addressed blob store. Shared between cap/blob.c
# (manifest-gated app capability) and runtime infrastructure (Lua
# bytecode cache, compute AOT cache, future template cache). Apps
# never see this layer directly - they go through hl_cap_blob_*.
BLOB_STORE_OBJ := $(BUILDDIR)/blob_store.o
# Compile-time registry of every cache kind hull manages (lua-bytecode,
# compute-aot, templates, tools). Single source of truth for
# `hull cache list|prune|clear`, doctor cache reporting, and inspect
# cache disclosure.
CACHE_REGISTRY_OBJ := $(BUILDDIR)/cache_registry.o
# Resolves $HOME/.hull/cache/<kind>/ for runtime-infrastructure caches
# (Lua bytecode, compute AOT, template AST). System-wide pool shared
# across apps. Sandbox auto-allows the cache root; see docs/blob.md
# §"Runtime-infrastructure caches and the manifest line".
CACHE_DIR_OBJ  := $(BUILDDIR)/cache_dir.o
# Shared directory-creation helpers (hl_ensure_dir / hl_mkdir_p). Zero-dependency
# (pure libc); the single home for what used to be three duplicate mkdir_p copies
# in blob_store.c, cache_dir.c, and tools_install.c. Also used by cap/tar.c.
FS_UTIL_OBJ    := $(BUILDDIR)/fs_util.o
CACERT_OBJ     := $(BUILDDIR)/cacert.o
# The outbound trust-anchor ladder serve.c and serve_cli.c share (ca_trust.h).
# Linked wherever a serve entry point is; Keel-free, it reaches TLS through the
# hl_tls_* seam (tls_transport_stub.o).
CA_TRUST_OBJ   := $(BUILDDIR)/ca_trust.o
# Blocking TLS client helper over Keel's KlTls (handshake + read/write),
# shared by protocols that upgrade a plaintext socket on demand (today:
# PostgreSQL SSLRequest; a retrofitted SMTP STARTTLS later). Only built
# when TLS is linked at all (an HTTP half or PostgreSQL enabled).
ifeq ($(HL_LINK_TLS),1)
ifeq ($(HL_TLS_FEATURE),1)
TLS_CLIENT_OBJ :=   # -> libhull_feature-tls.a
else
TLS_CLIENT_OBJ := $(BUILDDIR)/tls_client.o
endif
else
TLS_CLIENT_OBJ :=
endif

# TLS transport seam (docs/tls_feature.md, a1). serve.c / serve_cli.c set up
# Keel's server + client TLS contexts through the weak hl_tls_* accessors instead
# of calling kl_tls_mbedtls_* directly. The STRONG override (tls_transport.o) is
# the sole in-Hull consumer of Keel's tls_mbedtls.o for ctx setup; built only when
# TLS is linked, and a later phase moves it into libhull_feature-tls.a so a
# TLS-less base drops it. The weak stub (tls_transport_stub.o) is always in the
# base so serve.c links when the override is absent (serves plaintext HTTP).
ifeq ($(HL_LINK_TLS),1)
ifeq ($(HL_TLS_FEATURE),1)
TLS_TRANSPORT_OBJ :=   # -> libhull_feature-tls.a (the strong override)
else
TLS_TRANSPORT_OBJ := $(BUILDDIR)/tls_transport.o
endif
else
TLS_TRANSPORT_OBJ :=
endif
TLS_TRANSPORT_STUB_OBJ := $(BUILDDIR)/tls_transport_stub.o

# Content-Security-Policy preset registry. Tiny (~70 LOC, no deps
# beyond <string.h>) so the test surface stays cheap. Resolves
# `app.manifest({csp = "<name>"})` to a concrete header value at
# startup; unknown names pass through as literal CSP strings.
CSP_OBJ        := $(BUILDDIR)/csp.o
# Page-backed bump arena with one-way mprotect-to-RO seal. For
# manifest-derived security policy that's boot-built then read-only
# at runtime - the dispatch / vtable / registry tables are already
# `static const`, so this targets the OTHER category.
#
# Source lives in Hull's own vendored copy at vendor/sh_seal_arena/
# (extracted from Keel v2.7.1; Keel v3 no longer ships it). We compile
# it with Hull's CFLAGS (including sanitizers under DEBUG/MSAN). Keel v3
# provides no sh_seal_arena_* symbols, so this object is the ONLY
# definition -- it is linked into the hull binary, the platform archive
# (so composed `hull build` apps resolve it), and test binaries.
# Required for MSan: without an instrumented sh_seal_arena.o, MSan
# can't see init writing to ShSealArena fields and flags every
# post-init read as use-of-uninitialized-value.
SH_SEAL_ARENA_OBJ := $(BUILDDIR)/sh_seal_arena.o
SBOM_OBJ       := $(BUILDDIR)/sbom.o
APP_CONTEXT_OBJ := $(BUILDDIR)/app_context.o
APP_CONTEXT_RT_OBJ := $(BUILDDIR)/app_context_runtime.o
AGENT_LIB_SRCS := $(wildcard $(SRCDIR)/hull/agent/*.c)
ifeq ($(HL_ENABLE_DB),0)
  AGENT_LIB_SRCS := $(filter-out $(SRCDIR)/hull/agent/db.c,$(AGENT_LIB_SRCS))
endif
ifneq ($(HL_ENABLE_SQLITE),1)
  # SQLite-only agent introspection (raw sqlite3 API): drop from the base and
  # ship in libhull_feature-sqlite.a (docs/sqlite_feature.md). The base
  # keeps agent/db_stub.c's weak entry points (A.2). Covers the postgres/mysql
  # base builds too, where these compiled to empty TUs before.
  AGENT_LIB_SRCS := $(filter-out \
      $(SRCDIR)/hull/agent/db.c \
      $(SRCDIR)/hull/agent/sql.c \
      $(SRCDIR)/hull/agent/schema_diff.c \
      $(SRCDIR)/hull/agent/db_open.c, \
      $(AGENT_LIB_SRCS))
endif
ifeq ($(HL_ENABLE_HTTP_SERVER),0)
  # agent/test.c calls hl_test_runner_run + the in-process HTTP harness;
  # agent/request.c, agent/eval.c, agent/perf.c, agent/endpoint.c also
  # exercise HTTP routes. All server-only - the `hull agent` subcommands
  # that depend on a running server (test/request/eval/perf/endpoint)
  # lose their backends. agent/probe.c is request.c's TCP-liveness helper
  # (its sole consumer is hl_agent_status), so it drops with request.c.
  AGENT_LIB_SRCS := $(filter-out \
      $(SRCDIR)/hull/agent/test.c \
      $(SRCDIR)/hull/agent/request.c \
      $(SRCDIR)/hull/agent/probe.c \
      $(SRCDIR)/hull/agent/eval.c \
      $(SRCDIR)/hull/agent/perf.c \
      $(SRCDIR)/hull/agent/endpoint.c, \
      $(AGENT_LIB_SRCS))
endif
AGENT_LIB_OBJ  := $(patsubst $(SRCDIR)/hull/agent/%.c,$(BUILDDIR)/agent_%.o,$(AGENT_LIB_SRCS))
# HL_ENABLE_HTTP_SERVER=0: replace serve.c (KlServer setup + routing +
# middleware + wire_routes + the full request/response lifecycle) with
# serve_cli.c (load + app.main + exit). agent_api (in-process HTTP
# introspection) drops out too - it speaks HTTP to a running server.
ifeq ($(HL_ENABLE_HTTP_SERVER),0)
AGENT_API_OBJ  :=
SERVE_OBJ      := $(BUILDDIR)/serve_cli.o
else
AGENT_API_OBJ  := $(BUILDDIR)/agent_api.o
SERVE_OBJ      := $(BUILDDIR)/serve.o
endif
# HL_KEEL_FEATURE=1 (docs/keel_feature.md): the Keel-less app-build
# base. Even at HTTP_SERVER=1 it uses the Keel-free serve_cli.o app-entry (weak
# hull_serve; compiles clean under HTTP_SERVER=1 via the a1/4.1/4.2a seams)
# instead of serve.o (the KlServer loop, strong hull_serve), which composes back
# in the whole-archived http feature on needs_http. agent_api (in-process HTTP
# introspection) drops out with the server.
ifeq ($(HL_KEEL_FEATURE),1)
AGENT_API_OBJ  :=
SERVE_OBJ      := $(BUILDDIR)/serve_cli.o
endif
MAIN_OBJ       := $(BUILDDIR)/main.o
APP_RUNNER_OBJ := $(BUILDDIR)/app_runner.o
ENTRY_OBJ      := $(BUILDDIR)/entry.o
# Weak no-op defaults for the per-runtime web bindings (issue #114).
# The web bindings live in libhull_feature-http-<rt>.a; the runtime-less base
# carries these weak stubs so an HTTP-free composed app links (the strong defs
# override when the web archive is whole-archived). Compiles to an empty TU when
# HTTP_SERVER is off (the whole body is guarded).
HTTP_WEAKSTUB_OBJ := $(BUILDDIR)/http_weakstub.o

# WASM-as-a-feature seam (docs/wasm_feature.md). Weak, fail-closed
# defaults for the eleven runtime-agnostic wasm cap symbols base objects
# (db_udf / mod_buffer / mod_image / mod_gpu / app_context / serve) reference, so
# a future compute-less base still links. Additive + dormant today: the strong
# cap_wasm* defs win while WAMR is still compiled in.
WASM_WEAKSTUB_OBJ := $(BUILDDIR)/wasm_weakstub.o

# IMAGE-as-a-feature seam (docs/image_feature.md). Weak, fail-closed defaults for
# the two runtime-agnostic image cap symbols base objects reference (mod_gpu:
# gpu.texture_read builds an HlImage, the paired free), so an image-less base
# links. The strong cap_image defs win when the image feature is composed (or on
# a cosmo full base). Mirrors WASM_WEAKSTUB_OBJ.
IMAGE_WEAKSTUB_OBJ := $(BUILDDIR)/image_weakstub.o

# ── Stdlib embedding (xxd) ──────────────────────────────────────────
#
# Two Lua source trees feed the embedded stdlib registry:
#
#   stdlib/lua/hull/*.lua       - user-facing modules apps may
#                                 require("hull.foo"): template, jwt,
#                                 cookie, csrf, csv, email, form, i18n,
#                                 json, search, validate, plus
#                                 middleware/*.
#
#   stdlib/cli/lua/hull/*.lua   - CLI plugins invoked only by the C
#                                 dispatcher (`hull build`, `hull deploy`,
#                                 etc.) via hull_tool(); never imported
#                                 by app code. Split out per audit A-2
#                                 so stdlib/lua/hull/ honestly reflects
#                                 the user-facing surface.
#
# Both trees go through the same xxd pipeline and end up in
# hl_stdlib_lua_entries[]. A CLI plugin's entry is named "cli/<module>"
# (stdlib/cli/lua/hull/build.lua -> "cli/hull.build"): only the tool VM
# loads those, under the name without the prefix, so `require("hull.build")`
# works in tool mode and an app can not load a CLI plugin at all (one
# that ran with the stdlib's identity would lend it to app input).

STDLIB_LUA_USER_FILES := $(shell find stdlib/lua -name '*.lua' -not -path '*/tests/*' 2>/dev/null)
ifneq ($(HL_ENABLE_EVENT_TARGET),1)
  STDLIB_LUA_USER_FILES := $(filter-out stdlib/lua/hull/event.lua,$(STDLIB_LUA_USER_FILES))
endif
ifneq ($(HL_ENABLE_DOM_EXCEPTION),1)
  STDLIB_LUA_USER_FILES := $(filter-out stdlib/lua/hull/dom_exception.lua,$(STDLIB_LUA_USER_FILES))
endif
ifneq ($(HL_ENABLE_ABORT_SIGNAL),1)
  STDLIB_LUA_USER_FILES := $(filter-out stdlib/lua/hull/abort.lua,$(STDLIB_LUA_USER_FILES))
endif
ifneq ($(HL_ENABLE_HEADERS),1)
  STDLIB_LUA_USER_FILES := $(filter-out stdlib/lua/hull/encoding/headers.lua,$(STDLIB_LUA_USER_FILES))
endif
ifneq ($(HL_ENABLE_URL_SEARCH_PARAMS),1)
  STDLIB_LUA_USER_FILES := $(filter-out stdlib/lua/hull/encoding/url_search_params.lua,$(STDLIB_LUA_USER_FILES))
endif
ifneq ($(HL_ENABLE_BLOB),1)
  STDLIB_LUA_USER_FILES := $(filter-out stdlib/lua/hull/encoding/blob.lua,$(STDLIB_LUA_USER_FILES))
endif
ifneq ($(HL_ENABLE_FILE),1)
  STDLIB_LUA_USER_FILES := $(filter-out stdlib/lua/hull/encoding/file.lua,$(STDLIB_LUA_USER_FILES))
endif
ifneq ($(HL_ENABLE_FORM_DATA),1)
  STDLIB_LUA_USER_FILES := $(filter-out stdlib/lua/hull/encoding/form_data.lua,$(STDLIB_LUA_USER_FILES))
endif
STDLIB_LUA_CLI_FILES  := $(shell find stdlib/cli/lua -name '*.lua' -not -path '*/tests/*' 2>/dev/null)
STDLIB_LUA_FILES      := $(STDLIB_LUA_USER_FILES) $(STDLIB_LUA_CLI_FILES)

# User-facing: stdlib/lua/hull/foo.lua → build/stdlib_lua_hull_foo.h
stdlib_hdr     = $(BUILDDIR)/$(subst /,_,$(patsubst stdlib/%.lua,stdlib_%.h,$(1)))
# CLI plugins:  stdlib/cli/lua/hull/build.lua → build/stdlib_cli_lua_hull_build.h
stdlib_cli_hdr = $(BUILDDIR)/$(subst /,_,$(patsubst stdlib/%.lua,stdlib_%.h,$(1)))

STDLIB_LUA_HDRS  := $(foreach f,$(STDLIB_LUA_USER_FILES),$(call stdlib_hdr,$(f)))
STDLIB_LUA_HDRS  += $(foreach f,$(STDLIB_LUA_CLI_FILES),$(call stdlib_cli_hdr,$(f)))

# Generate per-file xxd rules (avoids % matching directory separators)
define STDLIB_LUA_RULE
$(call stdlib_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(STDLIB_LUA_FILES),$(eval $(call STDLIB_LUA_RULE,$(f))))

STDLIB_LUA_XXD_HDRS := $(STDLIB_LUA_HDRS)

# ── JS stdlib embedding (xxd) ────────────────────────────────────────
#
# Mirror of the Lua pipeline for stdlib/js/**/*.js files.
# Module names use colon separator: stdlib/js/hull/verify.js → hull:verify

STDLIB_JS_FILES := $(shell find stdlib/js -name '*.js' -not -path '*/tests/*' 2>/dev/null)

# Flatten path: stdlib/js/hull/verify.js → build/stdlib_js_hull_verify.h
stdlib_js_hdr = $(BUILDDIR)/$(subst /,_,$(patsubst stdlib/%.js,stdlib_%.h,$(1)))
STDLIB_JS_HDRS := $(foreach f,$(STDLIB_JS_FILES),$(call stdlib_js_hdr,$(f)))

define STDLIB_JS_RULE
$(call stdlib_js_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(STDLIB_JS_FILES),$(eval $(call STDLIB_JS_RULE,$(f))))

STDLIB_JS_XXD_HDRS := $(STDLIB_JS_HDRS)

# ── cli-js tooling embedding (the restricted-QuickJS JS source frontend) ──────
# stdlib/cli/js/** are TRUSTED, tooling-only JS modules loaded ONLY into the restricted
# QuickJS tooling runtime (src/hull/frontend/js_session.c) -- never the application JS
# runtime. Names strip stdlib/cli/js/: stdlib/cli/js/hull/probe.js -> hull:probe.
STDLIB_JS_CLI_FILES := $(shell find stdlib/cli/js -name '*.js' -not -path '*/tests/*' 2>/dev/null)
stdlib_js_cli_hdr = $(BUILDDIR)/$(subst /,_,$(patsubst stdlib/%.js,stdlib_%.h,$(1)))
STDLIB_JS_CLI_HDRS := $(foreach f,$(STDLIB_JS_CLI_FILES),$(call stdlib_js_cli_hdr,$(f)))
define STDLIB_JS_CLI_RULE
$(call stdlib_js_cli_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(STDLIB_JS_CLI_FILES),$(eval $(call STDLIB_JS_CLI_RULE,$(f))))

STDLIB_JS_CLI_REGISTRY_C := $(BUILDDIR)/stdlib_js_cli_registry.c
STDLIB_JS_CLI_REGISTRY_O := $(BUILDDIR)/stdlib_js_cli_registry.o
$(STDLIB_JS_CLI_REGISTRY_C): $(STDLIB_JS_CLI_HDRS) | $(BUILDDIR)
	@echo "/* Auto-generated cli-js tooling registry - do not edit */" > $@
	@( for hdr in $(STDLIB_JS_CLI_HDRS); do echo "#include \"$$(basename $$hdr)\""; done ) | LC_ALL=C sort >> $@
	@echo "" >> $@
	@echo "#include \"hull/entry.h\"" >> $@
	@echo "const HlEntry hl_stdlib_js_cli_entries[] = {" >> $@
	@( for f in $(STDLIB_JS_CLI_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.\-]/_/g'); \
		modname=$$(echo "$$f" | sed 's|^stdlib/cli/js/||; s|\.js$$||; s|/|:|g'); \
		echo "$$modname	    { \"$$modname\", $${varname}, sizeof($${varname}) },"; \
	done ) | LC_ALL=C sort | cut -f2- >> $@
	@echo "    { 0, 0, 0 }" >> $@
	@echo "};" >> $@
$(STDLIB_JS_CLI_REGISTRY_O): $(STDLIB_JS_CLI_REGISTRY_C) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# TEST-ONLY cli-js registry: the production files PLUS the */tests/* tooling modules (the
# authority probe). Same array symbol as the production registry, so a test that links THIS
# object -- NEVER both -- sees the extra module while the shipped registry stays free of it.
# Only test_js_generation links it (see mk/tests.mk). This is what keeps hull:source:tests:*
# absent from every shipped binary while remaining reachable to the manager authority test.
STDLIB_JS_CLI_TEST_ONLY_FILES := $(shell find stdlib/cli/js -name '*.js' -path '*/tests/*' 2>/dev/null)
STDLIB_JS_CLI_TEST_ONLY_HDRS := $(foreach f,$(STDLIB_JS_CLI_TEST_ONLY_FILES),$(call stdlib_js_cli_hdr,$(f)))
$(foreach f,$(STDLIB_JS_CLI_TEST_ONLY_FILES),$(eval $(call STDLIB_JS_CLI_RULE,$(f))))
STDLIB_JS_CLI_TEST_FILES := $(STDLIB_JS_CLI_FILES) $(STDLIB_JS_CLI_TEST_ONLY_FILES)

STDLIB_JS_CLI_TEST_REGISTRY_C := $(BUILDDIR)/stdlib_js_cli_test_registry.c
STDLIB_JS_CLI_TEST_REGISTRY_O := $(BUILDDIR)/stdlib_js_cli_test_registry.o
$(STDLIB_JS_CLI_TEST_REGISTRY_C): $(STDLIB_JS_CLI_HDRS) $(STDLIB_JS_CLI_TEST_ONLY_HDRS) | $(BUILDDIR)
	@echo "/* Auto-generated TEST cli-js tooling registry - do not edit */" > $@
	@( for hdr in $(STDLIB_JS_CLI_HDRS) $(STDLIB_JS_CLI_TEST_ONLY_HDRS); do echo "#include \"$$(basename $$hdr)\""; done ) | LC_ALL=C sort >> $@
	@echo "" >> $@
	@echo "#include \"hull/entry.h\"" >> $@
	@echo "const HlEntry hl_stdlib_js_cli_entries[] = {" >> $@
	@( for f in $(STDLIB_JS_CLI_TEST_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.\-]/_/g'); \
		modname=$$(echo "$$f" | sed 's|^stdlib/cli/js/||; s|\.js$$||; s|/|:|g'); \
		echo "$$modname	    { \"$$modname\", $${varname}, sizeof($${varname}) },"; \
	done ) | LC_ALL=C sort | cut -f2- >> $@
	@echo "    { 0, 0, 0 }" >> $@
	@echo "};" >> $@
$(STDLIB_JS_CLI_TEST_REGISTRY_O): $(STDLIB_JS_CLI_TEST_REGISTRY_C) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# ── TypeScript declarations embedding (xxd) ──────────────────────────
# types/**/*.d.ts (types/hull, types/hull-test) become hl_types_entries[],
# named by their path under types/ ("hull/modules/db.d.ts"). Tooling-only:
# linked into the hull binary alone (HULL_LINK_OBJS), never a platform or
# feature archive, so a built app carries none of it. `hull types` reads it
# through tool.types_files() (tool_orchestration.c, weak empty default).
TYPES_FILES := $(shell find types -name '*.d.ts' 2>/dev/null | LC_ALL=C sort)
ifneq ($(WEB_PERFORMANCE_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/web-performance.d.ts,$(TYPES_FILES))
endif
ifneq ($(WEB_BASE64_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/web-base64.d.ts,$(TYPES_FILES))
endif
ifneq ($(WEB_CRYPTO_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/web-crypto.d.ts,$(TYPES_FILES))
endif
ifneq ($(HL_ENABLE_WEB_RANDOM_UUID),1)
  TYPES_FILES := $(filter-out types/hwpp/web-random-uuid.d.ts,$(TYPES_FILES))
endif
ifneq ($(HL_ENABLE_WEB_SUBTLE_CRYPTO),1)
  TYPES_FILES := $(filter-out types/hwpp/web-subtle-crypto.d.ts,$(TYPES_FILES))
endif
ifneq ($(WEB_TIMERS_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/web-timers.d.ts,$(TYPES_FILES))
endif
ifneq ($(TEXT_ENCODER_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/text-encoder.d.ts,$(TYPES_FILES))
endif
ifneq ($(TEXT_DECODER_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/text-decoder.d.ts,$(TYPES_FILES))
endif
ifneq ($(HL_ENABLE_WEB_HANDLER),1)
  TYPES_FILES := $(filter-out types/hwpp/web-handler.d.ts,$(TYPES_FILES))
endif
ifneq ($(FETCH_ENABLED)$(FORM_DATA_ENABLED),11)
  TYPES_FILES := $(filter-out types/hwpp/fetch-form-data.d.ts,$(TYPES_FILES))
endif
ifneq ($(HL_ENABLE_FETCH_FORM_DATA),1)
  TYPES_FILES := $(filter-out types/hwpp/fetch-form-data-reader.d.ts,$(TYPES_FILES))
endif
ifneq ($(HL_ENABLE_RESPONSE_REDIRECT),1)
  TYPES_FILES := $(filter-out types/hwpp/fetch-redirect.d.ts,$(TYPES_FILES))
endif
ifneq ($(FETCH_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/fetch.d.ts,$(TYPES_FILES))
endif
ifneq ($(HEADERS_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/headers.d.ts,$(TYPES_FILES))
endif
ifneq ($(URL_SEARCH_PARAMS_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/url-search-params.d.ts,$(TYPES_FILES))
endif
ifneq ($(URL_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/url.d.ts,$(TYPES_FILES))
endif
ifneq ($(BLOB_ENABLED)$(READABLE_STREAM_ENABLED)$(TEXT_DECODER_ENABLED),111)
  TYPES_FILES := $(filter-out types/hwpp/blob-text-stream.d.ts,$(TYPES_FILES))
endif
ifneq ($(BLOB_ENABLED)$(READABLE_BYTE_STREAM_ENABLED),11)
  TYPES_FILES := $(filter-out types/hwpp/blob-stream.d.ts,$(TYPES_FILES))
endif
ifneq ($(BLOB_ENABLED)$(TEXT_DECODER_ENABLED),11)
  TYPES_FILES := $(filter-out types/hwpp/blob-text.d.ts,$(TYPES_FILES))
endif
ifneq ($(FORM_DATA_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/form-data.d.ts,$(TYPES_FILES))
endif
ifneq ($(EVENT_TARGET_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/event-target.d.ts,$(TYPES_FILES))
endif
ifneq ($(DOM_EXCEPTION_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/dom-exception.d.ts,$(TYPES_FILES))
endif
ifneq ($(STRUCTURED_CLONE_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/structured-clone.d.ts,$(TYPES_FILES))
endif
ifneq ($(ABORT_SIGNAL_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/abort-signal.d.ts,$(TYPES_FILES))
endif
ifneq ($(READABLE_STREAM_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/readable-stream.d.ts,$(TYPES_FILES))
endif
ifneq ($(READABLE_BYTE_STREAM_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/readable-byte-stream.d.ts,$(TYPES_FILES))
endif
ifneq ($(READABLE_TEE_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/readable-tee.d.ts,$(TYPES_FILES))
endif
ifneq ($(READABLE_ASYNC_ITERATION_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/readable-async-iteration.d.ts,$(TYPES_FILES))
endif
ifneq ($(WRITABLE_STREAM_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/writable-stream.d.ts,$(TYPES_FILES))
endif
ifneq ($(QUEUING_STRATEGIES_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/queuing-strategies.d.ts,$(TYPES_FILES))
endif
ifneq ($(STREAM_PIPE_TO_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/stream-pipe-to.d.ts,$(TYPES_FILES))
endif
ifneq ($(TRANSFORM_STREAM_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/transform-stream.d.ts,$(TYPES_FILES))
endif
ifneq ($(STREAM_PIPE_THROUGH_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/stream-pipe-through.d.ts,$(TYPES_FILES))
endif
ifneq ($(BLOB_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/blob.d.ts,$(TYPES_FILES))
endif
ifneq ($(FILE_ENABLED),1)
  TYPES_FILES := $(filter-out types/hwpp/file.d.ts,$(TYPES_FILES))
endif
types_hdr = $(BUILDDIR)/$(subst /,_,$(subst -,_,$(patsubst types/%.d.ts,types_%_d_ts.h,$(1))))
TYPES_HDRS := $(foreach f,$(TYPES_FILES),$(call types_hdr,$(f)))
define TYPES_RULE
$(call types_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(TYPES_FILES),$(eval $(call TYPES_RULE,$(f))))

TYPES_REGISTRY_C := $(BUILDDIR)/types_registry.c
TYPES_REGISTRY_O := $(BUILDDIR)/types_registry.o
$(TYPES_REGISTRY_C): $(TYPES_HDRS) Makefile | $(BUILDDIR)
	@echo "/* Auto-generated TypeScript declarations registry - do not edit */" > $@
	@( for hdr in $(TYPES_HDRS); do echo "#include \"$$(basename $$hdr)\""; done ) | LC_ALL=C sort >> $@
	@echo "" >> $@
	@echo "#include \"hull/entry.h\"" >> $@
	@echo "static const HlEntry TYPES[] = {" >> $@
	@( for f in $(TYPES_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.\-]/_/g'); \
		name=$$(echo "$$f" | sed 's|^types/||'); \
		echo "$$name	    { \"$$name\", $${varname}, sizeof($${varname}) },"; \
	done ) | LC_ALL=C sort | cut -f2- >> $@
	@echo "    { 0, 0, 0 }" >> $@
	@echo "};" >> $@
	@echo "const HlEntry *hl_types_entries(void) { return TYPES; }" >> $@
$(TYPES_REGISTRY_O): $(TYPES_REGISTRY_C) | $(BUILDDIR)
	$(CC) -std=c11 $(HL_OPT) $(VENDOR_HARDEN) -w -I$(INCDIR) -I$(BUILDDIR) -c -o $@ $<

# ── Bundled build plugins embedding (xxd) ────────────────────────────
# stdlib/plugins/<name>/** (tests left out) become hl_plugin_entries[], named by
# their path under stdlib/plugins/ ("ts_erase/app.js"). Tooling-only, like the
# declarations above: the pipeline writes a bundled plugin into a private
# directory and runs it there (hull.buildctx.registry, docs/buildcontext_design.md
# §13.7), through tool.bundled_plugin_files() (tool_orchestration.c, weak empty
# default).
PLUGIN_FILES := $(shell find stdlib/plugins -type f -not -path '*/tests/*' 2>/dev/null | LC_ALL=C sort)
plugin_hdr = $(BUILDDIR)/plugin_$(subst /,_,$(subst -,_,$(subst .,_,$(patsubst stdlib/plugins/%,%,$(1))))).h
PLUGIN_HDRS := $(foreach f,$(PLUGIN_FILES),$(call plugin_hdr,$(f)))
define PLUGIN_RULE
$(call plugin_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(PLUGIN_FILES),$(eval $(call PLUGIN_RULE,$(f))))

PLUGIN_REGISTRY_C := $(BUILDDIR)/plugin_registry.c
PLUGIN_REGISTRY_O := $(BUILDDIR)/plugin_registry.o
$(PLUGIN_REGISTRY_C): $(PLUGIN_HDRS) Makefile | $(BUILDDIR)
	@echo "/* Auto-generated bundled build plugins registry - do not edit */" > $@
	@( for hdr in $(PLUGIN_HDRS); do echo "#include \"$$(basename $$hdr)\""; done ) | LC_ALL=C sort >> $@
	@echo "" >> $@
	@echo "#include \"hull/entry.h\"" >> $@
	@echo "static const HlEntry PLUGINS[] = {" >> $@
	@( for f in $(PLUGIN_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.\-]/_/g'); \
		name=$$(echo "$$f" | sed 's|^stdlib/plugins/||'); \
		echo "$$name	    { \"$$name\", $${varname}, sizeof($${varname}) },"; \
	done ) | LC_ALL=C sort | cut -f2- >> $@
	@echo "    { 0, 0, 0 }" >> $@
	@echo "};" >> $@
	@echo "const HlEntry *hl_plugin_entries(void) { return PLUGINS; }" >> $@
$(PLUGIN_REGISTRY_O): $(PLUGIN_REGISTRY_C) | $(BUILDDIR)
	$(CC) -std=c11 $(HL_OPT) $(VENDOR_HARDEN) -w -I$(INCDIR) -I$(BUILDDIR) -c -o $@ $<

# The restricted QuickJS tooling runtime (needs QuickJS; lives in the hull binary only).
FRONTEND_JS_SESSION_OBJ := $(BUILDDIR)/frontend_js_session.o
$(FRONTEND_JS_SESSION_OBJ): $(SRCDIR)/hull/frontend/js_session.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -Ivendor/quickjs -c -o $@ $<

# The JS source-frontend generation/session manager (wraps js_session; C-owned lifetime +
# monotonic tokens). Linked into hull only when QuickJS is linked (NOT a lua-only build).
FRONTEND_JS_GEN_OBJ := $(BUILDDIR)/frontend_js_generation.o
$(FRONTEND_JS_GEN_OBJ): $(SRCDIR)/hull/frontend/js_generation.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -Ivendor/quickjs -c -o $@ $<

# ── Context doc embedding (xxd) ───────────────────────────────────────
#
# Markdown docs in stdlib/context/*.md are embedded for hull agent context.
# Names use context: prefix: stdlib/context/auth.md → context:auth

CONTEXT_FILES := $(wildcard stdlib/context/*.md)

context_hdr = $(BUILDDIR)/$(subst /,_,$(patsubst stdlib/context/%.md,context_%.h,$(1)))
CONTEXT_HDRS := $(foreach f,$(CONTEXT_FILES),$(call context_hdr,$(f)))

define CONTEXT_RULE
$(call context_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(CONTEXT_FILES),$(eval $(call CONTEXT_RULE,$(f))))

CONTEXT_XXD_HDRS := $(CONTEXT_HDRS)

# ── Stdlib-shipped static assets (xxd) ────────────────────────────────
#
# Files under stdlib/static/hull/<module>/* become embedded entries
# named `static/hull/<module>/<file>`. The static middleware (src/hull/
# static.c) falls back to the platform VFS after an app-VFS miss, so
# `/static/hull/<module>/<file>` requests resolve here automatically.
# Convention: stdlib widgets ship assets under their own subdirectory;
# apps may override by writing the same path under their own static/.
# Ships no widget assets - discovery is wired and tested but
# returns 0 entries until §1.5.g-1 lands.

STDLIB_STATIC_FILES := $(shell find stdlib/static -type f \
    -not -name '.gitkeep' 2>/dev/null)

# Path flatten: stdlib/static/hull/htmx/toast/toast.css ->
#               build/stdlib_static_hull_htmx_toast_toast.css.h
stdlib_static_hdr = $(BUILDDIR)/stdlib_static_$(subst /,_,$(patsubst stdlib/static/%,%.h,$(1)))
STDLIB_STATIC_HDRS := $(foreach f,$(STDLIB_STATIC_FILES),$(call stdlib_static_hdr,$(f)))

define STDLIB_STATIC_RULE
$(call stdlib_static_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(STDLIB_STATIC_FILES),$(eval $(call STDLIB_STATIC_RULE,$(f))))

STDLIB_STATIC_XXD_HDRS := $(STDLIB_STATIC_HDRS)

# ── Stdlib-shipped template partials (xxd) ────────────────────────────
#
# Files under stdlib/templates/hull/<module>/*.html become embedded
# entries named `templates/hull/<module>/<file>`. The template engine
# (stdlib/lua/hull/template.lua + JS sibling) falls back to the
# platform VFS after an app-VFS miss; app-side templates at the same
# path win. Ships no widget templates.

STDLIB_TPL_FILES := $(shell find stdlib/templates -name '*.html' \
    -not -name '.gitkeep' 2>/dev/null)

# Path flatten: stdlib/templates/hull/htmx/toast/toast.html ->
#               build/stdlib_tpl_hull_htmx_toast_toast.h
stdlib_tpl_hdr = $(BUILDDIR)/stdlib_tpl_$(subst /,_,$(patsubst stdlib/templates/%.html,%.h,$(1)))
STDLIB_TPL_HDRS := $(foreach f,$(STDLIB_TPL_FILES),$(call stdlib_tpl_hdr,$(f)))

define STDLIB_TPL_RULE
$(call stdlib_tpl_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(STDLIB_TPL_FILES),$(eval $(call STDLIB_TPL_RULE,$(f))))

STDLIB_TPL_XXD_HDRS := $(STDLIB_TPL_HDRS)

# ── Stdlib registries: base (runtime-agnostic) + per-runtime halves ──
#
# The base registry (hl_stdlib_entries[]) holds only runtime-agnostic entries:
# context docs, static assets, templates. Each runtime's stdlib modules live in
# their own array (hl_stdlib_lua_entries[] / _js_entries[]) so they can travel
# into that runtime's feature archive. A generated toolchain registry fills the
# weak hl_stdlib_feature_entries() hook with whichever runtime arrays are
# compiled in; the platform VFS unions the base with them at init
# (hl_vfs_init_composed). Runtimes still filter a merged name at load time:
# strchr(name, ':') -> JS, else Lua.

STDLIB_REGISTRY_C := $(BUILDDIR)/stdlib_registry.c
STDLIB_REGISTRY_O := $(BUILDDIR)/stdlib_registry.o
STDLIB_LUA_REGISTRY_C := $(BUILDDIR)/stdlib_lua_registry.c
STDLIB_LUA_REGISTRY_O := $(BUILDDIR)/stdlib_lua_registry.o
STDLIB_JS_REGISTRY_C := $(BUILDDIR)/stdlib_js_registry.c
STDLIB_JS_REGISTRY_O := $(BUILDDIR)/stdlib_js_registry.o
STDLIB_TOOLCHAIN_REGISTRY_C := $(BUILDDIR)/stdlib_toolchain_registry.c
STDLIB_TOOLCHAIN_REGISTRY_O := $(BUILDDIR)/stdlib_toolchain_registry.o
RUNTIME_TOOLCHAIN_REGISTRY_C := $(BUILDDIR)/runtime_toolchain_registry.c
RUNTIME_TOOLCHAIN_REGISTRY_O := $(BUILDDIR)/runtime_toolchain_registry.o

# Which per-runtime stdlib arrays this base compiles in, and the symbols the
# toolchain registry exposes through the two feature hooks (default = both):
# STDLIB_FEATURE_SYMS -> hl_stdlib_feature_entries (the runtime's stdlib VFS
# array), RUNTIME_FACTORY_SYMS -> hl_runtime_feature_factories (its factory
# descriptor). The base g_factories is empty, so the toolchain registry is what
# makes `hull` resolve both runtimes; a produced app gets the same two hooks
# (for its one runtime) from build.lua's generated registry instead.
ifeq ($(RUNTIME),js)
  STDLIB_RT_REGISTRY_OBJS := $(STDLIB_JS_REGISTRY_O)
  STDLIB_FEATURE_SYMS     := hl_stdlib_js_entries
  RUNTIME_FACTORY_SYMS    := hl_js_factory
else ifeq ($(RUNTIME),lua)
  STDLIB_RT_REGISTRY_OBJS := $(STDLIB_LUA_REGISTRY_O)
  STDLIB_FEATURE_SYMS     := hl_stdlib_lua_entries
  RUNTIME_FACTORY_SYMS    := hl_lua_factory
else
  STDLIB_RT_REGISTRY_OBJS := $(STDLIB_LUA_REGISTRY_O) $(STDLIB_JS_REGISTRY_O)
  STDLIB_FEATURE_SYMS     := hl_stdlib_lua_entries hl_stdlib_js_entries
  RUNTIME_FACTORY_SYMS    := hl_lua_factory hl_js_factory
endif

$(STDLIB_REGISTRY_C): $(CONTEXT_XXD_HDRS) $(STDLIB_STATIC_XXD_HDRS) $(STDLIB_TPL_XXD_HDRS) | $(BUILDDIR)
	@echo "/* Auto-generated stdlib registry - do not edit */" > $@
	@( for hdr in $(CONTEXT_XXD_HDRS) $(STDLIB_STATIC_XXD_HDRS) $(STDLIB_TPL_XXD_HDRS); do \
		echo "#include \"$$(basename $$hdr)\""; \
	done ) | LC_ALL=C sort >> $@
	@echo "" >> $@
	@echo "#include \"hull/entry.h\"" >> $@
	@echo "const HlEntry hl_stdlib_entries[] = {" >> $@
	@( for f in $(CONTEXT_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.\-]/_/g'); \
		modname=$$(echo "$$f" | sed 's|^stdlib/context/||; s|\.md$$||'); \
		echo "context:$$modname	    { \"context:$$modname\", $${varname}, sizeof($${varname}) },"; \
	done; \
	for f in $(STDLIB_STATIC_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.\-]/_/g'); \
		modname=$$(echo "$$f" | sed 's|^stdlib/||'); \
		echo "$$modname	    { \"$$modname\", $${varname}, sizeof($${varname}) },"; \
	done; \
	for f in $(STDLIB_TPL_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.\-]/_/g'); \
		modname=$$(echo "$$f" | sed 's|^stdlib/||'); \
		echo "$$modname	    { \"$$modname\", $${varname}, sizeof($${varname}) },"; \
	done ) | LC_ALL=C sort | cut -f2- >> $@
	@echo "    { 0, 0, 0 }" >> $@
	@echo "};" >> $@

$(STDLIB_LUA_REGISTRY_C): $(STDLIB_LUA_XXD_HDRS) $(BUILDDIR)/.build-config | $(BUILDDIR)
	@echo "/* Auto-generated stdlib registry - do not edit */" > $@
	@( for hdr in $(STDLIB_LUA_XXD_HDRS); do \
		echo "#include \"$$(basename $$hdr)\""; \
	done ) | LC_ALL=C sort >> $@
	@echo "" >> $@
	@echo "#include \"hull/entry.h\"" >> $@
	@echo "const HlEntry hl_stdlib_lua_entries[] = {" >> $@
	@( for f in $(STDLIB_LUA_USER_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.\-]/_/g'); \
		modname=$$(echo "$$f" | sed 's|^stdlib/lua/||; s|\.lua$$||; s|/|.|g'); \
		echo "$$modname	    { \"$$modname\", $${varname}, sizeof($${varname}) },"; \
	done; \
	for f in $(STDLIB_LUA_CLI_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.\-]/_/g'); \
		modname=cli/$$(echo "$$f" | sed 's|^stdlib/cli/lua/||; s|\.lua$$||; s|/|.|g'); \
		echo "$$modname	    { \"$$modname\", $${varname}, sizeof($${varname}) },"; \
	done ) | LC_ALL=C sort | cut -f2- >> $@
	@echo "    { 0, 0, 0 }" >> $@
	@echo "};" >> $@

$(STDLIB_JS_REGISTRY_C): $(STDLIB_JS_XXD_HDRS) | $(BUILDDIR)
	@echo "/* Auto-generated stdlib registry - do not edit */" > $@
	@( for hdr in $(STDLIB_JS_XXD_HDRS); do \
		echo "#include \"$$(basename $$hdr)\""; \
	done ) | LC_ALL=C sort >> $@
	@echo "" >> $@
	@echo "#include \"hull/entry.h\"" >> $@
	@echo "const HlEntry hl_stdlib_js_entries[] = {" >> $@
	@( for f in $(STDLIB_JS_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.\-]/_/g'); \
		modname=$$(echo "$$f" | sed 's|^stdlib/js/||; s|\.js$$||; s|/|:|g'); \
		echo "$$modname	    { \"$$modname\", $${varname}, sizeof($${varname}) },"; \
	done ) | LC_ALL=C sort | cut -f2- >> $@
	@echo "    { 0, 0, 0 }" >> $@
	@echo "};" >> $@

# Toolchain STDLIB registry: STRONG hl_stdlib_feature_entries() over the runtime
# stdlib arrays compiled into this base. Linked into hull AND the test binaries
# (which build a platform VFS but init runtimes directly). Both stdlib arrays
# are always present where this links, so it references only HlEntry symbols.
# Depends on Makefile: emitted from $(STDLIB_FEATURE_SYMS) (and the recipe),
# which live here, not in a tracked source file - else the .c never regenerates.
$(STDLIB_TOOLCHAIN_REGISTRY_C): Makefile | $(BUILDDIR)
	@echo "/* Auto-generated toolchain stdlib registry - do not edit */" > $@
	@echo "#include <stddef.h>" >> $@
	@echo "#include \"hull/entry.h\"" >> $@
	@for s in $(STDLIB_FEATURE_SYMS); do echo "extern const HlEntry $$s[];" >> $@; done
	@echo "static const HlEntry *const HL_STDLIB_FEATS[] = {" >> $@
	@for s in $(STDLIB_FEATURE_SYMS); do echo "    $$s," >> $@; done
	@echo "};" >> $@
	@echo "const HlEntry *const *hl_stdlib_feature_entries(size_t *count) {" >> $@
	@echo "    if (count) *count = sizeof(HL_STDLIB_FEATS)/sizeof(HL_STDLIB_FEATS[0]);" >> $@
	@echo "    return HL_STDLIB_FEATS;" >> $@
	@echo "}" >> $@

# Toolchain RUNTIME-FACTORY registry: STRONG hl_runtime_feature_factories() over
# the factory descriptors. This references hl_<rt>_factory, so it links ONLY into
# `hull` (which has every runtime). A JS-only test binary must NOT link it (it
# has no hl_lua_factory) - and doesn't need it, since tests init runtimes
# directly. A produced app gets its own one-runtime version from build.lua.
$(RUNTIME_TOOLCHAIN_REGISTRY_C): Makefile | $(BUILDDIR)
	@echo "/* Auto-generated toolchain runtime-factory registry - do not edit */" > $@
	@echo "#include <stddef.h>" >> $@
	@echo "typedef struct HlRuntimeFactory HlRuntimeFactory;" >> $@
	@for s in $(RUNTIME_FACTORY_SYMS); do echo "extern const HlRuntimeFactory $$s;" >> $@; done
	@echo "static const HlRuntimeFactory *const HL_RT_FEATS[] = {" >> $@
	@for s in $(RUNTIME_FACTORY_SYMS); do echo "    &$$s," >> $@; done
	@echo "};" >> $@
	@echo "const HlRuntimeFactory *const *hl_runtime_feature_factories(size_t *count) {" >> $@
	@echo "    if (count) *count = sizeof(HL_RT_FEATS)/sizeof(HL_RT_FEATS[0]);" >> $@
	@echo "    return HL_RT_FEATS;" >> $@
	@echo "}" >> $@

$(STDLIB_REGISTRY_O): $(STDLIB_REGISTRY_C) | $(BUILDDIR)
	$(CC) -std=c11 $(HL_OPT) $(VENDOR_HARDEN) -w -I$(INCDIR) -I$(BUILDDIR) -c -o $@ $<
$(STDLIB_LUA_REGISTRY_O): $(STDLIB_LUA_REGISTRY_C) | $(BUILDDIR)
	$(CC) -std=c11 $(HL_OPT) $(VENDOR_HARDEN) -w -I$(INCDIR) -I$(BUILDDIR) -c -o $@ $<
$(STDLIB_JS_REGISTRY_O): $(STDLIB_JS_REGISTRY_C) | $(BUILDDIR)
	$(CC) -std=c11 $(HL_OPT) $(VENDOR_HARDEN) -w -I$(INCDIR) -I$(BUILDDIR) -c -o $@ $<
$(STDLIB_TOOLCHAIN_REGISTRY_O): $(STDLIB_TOOLCHAIN_REGISTRY_C) | $(BUILDDIR)
	$(CC) -std=c11 $(HL_OPT) $(VENDOR_HARDEN) -w -I$(INCDIR) -I$(BUILDDIR) -c -o $@ $<
$(RUNTIME_TOOLCHAIN_REGISTRY_O): $(RUNTIME_TOOLCHAIN_REGISTRY_C) | $(BUILDDIR)
	$(CC) -std=c11 $(HL_OPT) $(VENDOR_HARDEN) -w -I$(INCDIR) -I$(BUILDDIR) -c -o $@ $<

# ── App code embedding (xxd) ─────────────────────────────────────────
#
# When APP_DIR is set (e.g. make APP_DIR=myapp), all app files are
# embedded into a single hl_app_entries[] array using xxd.
# Naming conventions:
#   .lua modules:    "./path" (no ext)       e.g. "./routes/users"
#   .js modules:     "./path.js"             e.g. "./app.js"
#   .json data:      "./path.json"           e.g. "./locales/en.json"
#   templates:       "templates/path"        e.g. "templates/base.html"
#   static files:    "static/path"           e.g. "static/style.css"
#   migrations:      "migrations/path"       e.g. "migrations/001_init.sql"

APP_ENTRIES_DEFAULT_OBJ := $(BUILDDIR)/app_entries_default.o
APP_DIR ?=
APP_EXTRA_OBJS := $(APP_ENTRIES_DEFAULT_OBJ)
ifneq ($(APP_DIR),)
APP_LUA_FILES := $(shell find $(APP_DIR) -name '*.lua' -not -path '*/tests/*' 2>/dev/null)
APP_JS_FILES := $(shell find $(APP_DIR) -name '*.js' -not -path '*/tests/*' -not -path '*/static/*' -not -path '*/node_modules/*' 2>/dev/null)
APP_JSON_FILES := $(shell find $(APP_DIR) -name '*.json' -not -path '*/tests/*' -not -path '*/static/*' -not -path '*/templates/*' 2>/dev/null)
APP_TPL_FILES := $(shell find $(APP_DIR)/templates -name '*.html' 2>/dev/null)
APP_STATIC_FILES := $(shell find $(APP_DIR)/static -type f 2>/dev/null)
APP_MIGRATION_FILES := $(shell find $(APP_DIR)/migrations -name '*.sql' 2>/dev/null | sort)
APP_COMPUTE_FILES := $(shell find $(APP_DIR)/compute \( -name '*.wasm' -o -name '*.aot.*' \) 2>/dev/null)
APP_SHADER_FILES := $(shell find $(APP_DIR)/shaders -name '*.wgsl' 2>/dev/null)

# xxd header paths per file type
app_lua_hdr = $(BUILDDIR)/app_lua_$(subst /,_,$(patsubst $(APP_DIR)/%.lua,%.h,$(1)))
app_js_hdr = $(BUILDDIR)/app_js_$(subst /,_,$(patsubst $(APP_DIR)/%.js,%.h,$(1)))
app_json_hdr = $(BUILDDIR)/app_json_$(subst /,_,$(patsubst $(APP_DIR)/%.json,%.h,$(1)))
app_tpl_hdr = $(BUILDDIR)/app_tpl_$(subst /,_,$(patsubst $(APP_DIR)/templates/%.html,%.h,$(1)))
app_static_hdr = $(BUILDDIR)/app_static_$(subst /,_,$(patsubst $(APP_DIR)/static/%,%.h,$(1)))
app_migration_hdr = $(BUILDDIR)/app_mig_$(subst /,_,$(patsubst $(APP_DIR)/migrations/%,%.h,$(1)))
app_compute_hdr = $(BUILDDIR)/app_compute_$(subst /,_,$(patsubst $(APP_DIR)/compute/%,%.h,$(1)))
app_shader_hdr = $(BUILDDIR)/app_shader_$(subst /,_,$(patsubst $(APP_DIR)/shaders/%,%.h,$(1)))

APP_LUA_HDRS := $(foreach f,$(APP_LUA_FILES),$(call app_lua_hdr,$(f)))
APP_JS_HDRS := $(foreach f,$(APP_JS_FILES),$(call app_js_hdr,$(f)))
APP_JSON_HDRS := $(foreach f,$(APP_JSON_FILES),$(call app_json_hdr,$(f)))
APP_TPL_HDRS := $(foreach f,$(APP_TPL_FILES),$(call app_tpl_hdr,$(f)))
APP_STATIC_HDRS := $(foreach f,$(APP_STATIC_FILES),$(call app_static_hdr,$(f)))
APP_MIGRATION_HDRS := $(foreach f,$(APP_MIGRATION_FILES),$(call app_migration_hdr,$(f)))
APP_COMPUTE_HDRS := $(foreach f,$(APP_COMPUTE_FILES),$(call app_compute_hdr,$(f)))
APP_SHADER_HDRS := $(foreach f,$(APP_SHADER_FILES),$(call app_shader_hdr,$(f)))

# xxd rules for each file type
define APP_LUA_RULE
$(call app_lua_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(APP_LUA_FILES),$(eval $(call APP_LUA_RULE,$(f))))

define APP_JS_RULE
$(call app_js_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(APP_JS_FILES),$(eval $(call APP_JS_RULE,$(f))))

define APP_JSON_RULE
$(call app_json_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(APP_JSON_FILES),$(eval $(call APP_JSON_RULE,$(f))))

define APP_TPL_RULE
$(call app_tpl_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(APP_TPL_FILES),$(eval $(call APP_TPL_RULE,$(f))))

define APP_STATIC_RULE
$(call app_static_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(APP_STATIC_FILES),$(eval $(call APP_STATIC_RULE,$(f))))

define APP_MIGRATION_RULE
$(call app_migration_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(APP_MIGRATION_FILES),$(eval $(call APP_MIGRATION_RULE,$(f))))

define APP_COMPUTE_RULE
$(call app_compute_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(APP_COMPUTE_FILES),$(eval $(call APP_COMPUTE_RULE,$(f))))

define APP_SHADER_RULE
$(call app_shader_hdr,$(1)): $(1) | $(BUILDDIR)
	xxd -i $$< > $$@ && $(XXD_CONST_SEAL) $$@ && rm -f $$@.bak
endef
$(foreach f,$(APP_SHADER_FILES),$(eval $(call APP_SHADER_RULE,$(f))))

APP_ALL_XXD_HDRS := $(APP_LUA_HDRS) $(APP_JS_HDRS) $(APP_JSON_HDRS) $(APP_TPL_HDRS) $(APP_STATIC_HDRS) $(APP_MIGRATION_HDRS) $(APP_COMPUTE_HDRS) $(APP_SHADER_HDRS)

APP_REGISTRY_C := $(BUILDDIR)/app_registry.c
APP_REGISTRY_O := $(BUILDDIR)/app_registry.o

$(APP_REGISTRY_C): $(APP_ALL_XXD_HDRS) | $(BUILDDIR)
	@echo "/* Auto-generated unified app registry - do not edit */" > $@
	@# Sort the #include emission so embedded app-file data lands in .rodata in a
	@# deterministic order (same reproducibility rationale as stdlib_registry.c).
	@( for hdr in $(APP_ALL_XXD_HDRS); do \
		echo "#include \"$$(basename $$hdr)\""; \
	done ) | LC_ALL=C sort >> $@
	@echo "" >> $@
	@echo "#include \"hull/entry.h\"" >> $@
	@echo "const HlEntry hl_app_entries[] = {" >> $@
	@( for f in $(APP_LUA_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.]/_/g'); \
		modname=$$(echo "$$f" | sed 's|^$(APP_DIR)/||; s|\.lua$$||'); \
		echo "./$$modname	    { \"./$$modname\", $${varname}, sizeof($${varname}) },"; \
	done; \
	for f in $(APP_JS_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.]/_/g'); \
		modname=$$(echo "$$f" | sed 's|^$(APP_DIR)/||'); \
		echo "./$$modname	    { \"./$$modname\", $${varname}, sizeof($${varname}) },"; \
	done; \
	for f in $(APP_JSON_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.]/_/g'); \
		modname=$$(echo "$$f" | sed 's|^$(APP_DIR)/||'); \
		echo "./$$modname	    { \"./$$modname\", $${varname}, sizeof($${varname}) },"; \
	done; \
	for f in $(APP_TPL_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.]/_/g'); \
		tplname=$$(echo "$$f" | sed 's|^$(APP_DIR)/||'); \
		echo "$$tplname	    { \"$$tplname\", $${varname}, sizeof($${varname}) },"; \
	done; \
	for f in $(APP_STATIC_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.]/_/g'); \
		staticname=$$(echo "$$f" | sed 's|^$(APP_DIR)/||'); \
		echo "$$staticname	    { \"$$staticname\", $${varname}, sizeof($${varname}) },"; \
	done; \
	for f in $(APP_MIGRATION_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.]/_/g'); \
		migname=$$(echo "$$f" | sed 's|^$(APP_DIR)/||'); \
		echo "$$migname	    { \"$$migname\", $${varname}, sizeof($${varname}) },"; \
	done; \
	for f in $(APP_COMPUTE_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.]/_/g'); \
		computename=$$(echo "$$f" | sed 's|^$(APP_DIR)/||'); \
		echo "$$computename	    { \"$$computename\", $${varname}, sizeof($${varname}) },"; \
	done; \
	for f in $(APP_SHADER_FILES); do \
		varname=$$(echo "$$f" | sed 's/[\/.]/_/g'); \
		shadername=$$(echo "$$f" | sed 's|^$(APP_DIR)/||'); \
		echo "$$shadername	    { \"$$shadername\", $${varname}, sizeof($${varname}) },"; \
	done ) | LC_ALL=C sort | cut -f2- >> $@
	@echo "    { 0, 0, 0 }" >> $@
	@echo "};" >> $@

$(APP_REGISTRY_O): $(APP_REGISTRY_C) | $(BUILDDIR)
	$(CC) -std=c11 $(HL_OPT) $(VENDOR_HARDEN) -w -I$(INCDIR) -I$(BUILDDIR) -c -o $@ $<

APP_EXTRA_OBJS := $(APP_REGISTRY_O)
endif

# App entries default (empty array - used when no APP_DIR)
$(APP_ENTRIES_DEFAULT_OBJ): $(SRCDIR)/hull/app_entries_default.c $(INCDIR)/hull/entry.h | $(BUILDDIR)
	$(CC) -std=c11 $(HL_OPT) $(VENDOR_HARDEN) -w -I$(INCDIR) -c -o $@ $<

# ── Include paths ───────────────────────────────────────────────────

INCLUDES := -I$(INCDIR) -I$(QJS_DIR) -I$(LUA_DIR) $(HL_KEEL_ALLOC_CFLAGS) -I$(KEEL_INC) -I$(KEEL_DIR)/integrations/tls/mbedtls -I$(KEEL_DIR)/integrations/codec/miniz -I$(KEEL_DIR)/vendor/llhttp -I$(VENDDIR)/sh_seal_arena -I$(MBEDTLS_DIR)/include -I$(MBEDTLS_DIR) -DMBEDTLS_CONFIG_FILE='"hull_config.h"' -I$(SQLITE_DIR) -I$(LOG_DIR) -I$(SH_ARENA_DIR) -I$(SH_JSON_DIR) -I$(TWEETNACL_DIR) -I$(STB_DIR) -I$(VENDDIR) -I$(BUILDDIR) $(WAMR_INC)

# ── Build-flag fingerprint (force-rebuild on flag change) ───────────
#
# Make tracks file mtimes; it doesn't notice when `-D` defines
# change between invocations. Without this, switching between e.g.
# `make` and `make HL_ENABLE_HTTP=0` reuses .o files compiled with
# the wrong defines - manifests as duplicate-symbol link errors
# (poll.c's stubs collide with net/keel.c's real impls), wrong
# code paths active, or stale conditional logic.
#
# Mechanism: at parse time, compute a fingerprint string of every
# flag that flows into CFLAGS. If it differs from the previous run,
# delete every Hull-owned .o (and the binaries that link them) so
# make naturally rebuilds them from source with the new flags.
# Vendor .o files (mbedTLS, WAMR, QuickJS, Lua, SQLite) are kept -
# they don't see Hull's flags, so reusing them saves real wall time.
#
# We considered the obvious "pattern-rule prereq" approach
# (`$(BUILDDIR)/cap_%.o: $(BUILD_CONFIG_FILE)`), but pattern rules
# without a recipe *cancel* the matching pattern rule (GNU Make
# manual, "Canceling Rules"). Removing stale objects is simpler and
# doesn't require touching every recipe.
BUILD_FINGERPRINT := \
  TEXT_ENCODER=$(HL_ENABLE_TEXT_ENCODER)|\
  TEXT_DECODER=$(HL_ENABLE_TEXT_DECODER)|\
  FETCH=$(HL_ENABLE_FETCH)|FETCH_FORM_DATA=$(HL_ENABLE_FETCH_FORM_DATA)|RESPONSE_REDIRECT=$(HL_ENABLE_RESPONSE_REDIRECT)|WEB_HANDLER=$(HL_ENABLE_WEB_HANDLER)|WEB_REQUEST_STREAM=$(HL_ENABLE_WEB_REQUEST_STREAM)|\
  HEADERS=$(HL_ENABLE_HEADERS)|\
  URL_SEARCH_PARAMS=$(HL_ENABLE_URL_SEARCH_PARAMS)|\
  URL=$(HL_ENABLE_URL)|\
  FORM_DATA=$(HL_ENABLE_FORM_DATA)|\
  EVENT_TARGET=$(HL_ENABLE_EVENT_TARGET)|\
  STRUCTURED_CLONE=$(HL_ENABLE_STRUCTURED_CLONE)|\
  DOM_EXCEPTION=$(HL_ENABLE_DOM_EXCEPTION)|\
  WEB_PERFORMANCE=$(HL_ENABLE_WEB_PERFORMANCE)|WEB_BASE64=$(HL_ENABLE_WEB_BASE64)|WEB_CRYPTO=$(HL_ENABLE_WEB_CRYPTO)|WEB_RANDOM_UUID=$(HL_ENABLE_WEB_RANDOM_UUID)|WEB_SUBTLE_CRYPTO=$(HL_ENABLE_WEB_SUBTLE_CRYPTO)|WEB_TIMERS=$(HL_ENABLE_WEB_TIMERS)|ABORT_SIGNAL=$(HL_ENABLE_ABORT_SIGNAL)|\
  READABLE_STREAM=$(HL_ENABLE_READABLE_STREAM)|\
  READABLE_BYTE_STREAM=$(HL_ENABLE_READABLE_BYTE_STREAM)|\
  READABLE_TEE=$(HL_ENABLE_READABLE_TEE)|\
  READABLE_ASYNC_ITERATION=$(HL_ENABLE_READABLE_ASYNC_ITERATION)|\
  WRITABLE_STREAM=$(HL_ENABLE_WRITABLE_STREAM)|\
  QUEUING_STRATEGIES=$(HL_ENABLE_QUEUING_STRATEGIES)|\
  STREAM_PIPE_TO=$(HL_ENABLE_STREAM_PIPE_TO)|\
  TRANSFORM_STREAM=$(HL_ENABLE_TRANSFORM_STREAM)|\
  STREAM_PIPE_THROUGH=$(HL_ENABLE_STREAM_PIPE_THROUGH)|\
  BLOB=$(HL_ENABLE_BLOB)|\
  FILE=$(HL_ENABLE_FILE)|\
  HTTP_SERVER=$(HL_ENABLE_HTTP_SERVER)|\
  HTTP_CLIENT=$(HL_ENABLE_HTTP_CLIENT)|\
  DB=$(HL_ENABLE_DB)|\
  SQLITE=$(HL_ENABLE_SQLITE)|\
  POSTGRES=$(HL_ENABLE_POSTGRES)|\
  MYSQL=$(HL_ENABLE_MYSQL)|\
  VALKEY=$(HL_ENABLE_VALKEY)|\
  WASM=$(HL_ENABLE_WASM)|\
  GPU=$(HL_ENABLE_GPU)|\
  GPU_HELPER_HOOKS=$(HL_GPU_HELPER_TEST_HOOKS)|\
  EXEC_HOOKS=$(HL_EXEC_TEST_HOOKS)|\
  KEEL_REFUSE_HOOKS=$(HL_KEEL_REFUSE_TEST_HOOKS)|\
  ASAN_VENDOR=$(ASAN_VENDOR)|\
  SANDBOX_HOOKS=$(HL_SANDBOX_TEST_HOOKS)|\
  TUI=$(HL_ENABLE_TUI)|\
  TUI_TC=$(HL_TUI_TOOLCHAIN)|\
  IMAGE=$(HL_ENABLE_IMAGE)|\
  TLS_FEATURE=$(HL_TLS_FEATURE)|\
  KEEL_FEATURE=$(HL_KEEL_FEATURE)|\
  KEEL_ALLOC=$(HL_KEEL_ALLOC_VALUE)|\
  CA=$(HL_EMBED_CA_BUNDLE)|\
  JS=$(HL_ENABLE_JS)|\
  LUA=$(HL_ENABLE_LUA)|\
  RUNTIME=$(RUNTIME)|\
  EMBED_PLATFORM=$(EMBED_PLATFORM)|\
  APP_BASE_SQLITELESS=$(HL_APP_BASE_SQLITELESS)|\
  APP_BASE_TLSLESS=$(HL_APP_BASE_TLSLESS)|\
  CC=$(CC)

# ── Dry-run detection ───────────────────────────────────────────────
#
# `make -n` must DESCRIBE the build, never perform part of it. Two parse-time
# $(shell ...) hooks below delete build artifacts (the fingerprint purge and
# the fat-cosmo pair repair), and $(shell) runs during PARSING - which -n does
# not suppress. So a dry run mutated the tree.
#
# That is not theoretical. tests/check_keel_flag_propagation.sh advertises
# itself as "dry run, no artifacts" and shells `make -n <vars> libkeel.a` with
# variables that differ from whatever the developer last built with. The
# fingerprint mismatch fired the purge: running the LINT gate deleted 273
# objects and build/hull out of a working tree.
#
# GNU make collects single-letter options into the FIRST word of MAKEFLAGS,
# WITHOUT a leading dash (`-Bn` arrives as `Bn`); long options arrive as
# separate dash-prefixed words. So a first word that carries no dash is the
# short-option set, and an `n` in it means -n. No other make short option
# contains an `n`, and checking for the dash keeps `--no-print-directory` -
# which does contain one - from reading as a dry run. -q (question: runs no
# recipe) and -t (touch: marks targets up to date without building them) are
# the same kind of run: a purge there deletes objects a -q answer is about, or
# that -t then marks current, empty. check-cc-probe's inner make ran with -q
# and wiped a developer's build this way. `q` and `t` are, like `n`, no other
# short option's letter.
HL_MAKE_SHORT_OPTS := $(firstword $(MAKEFLAGS))
ifeq ($(findstring -,$(HL_MAKE_SHORT_OPTS)),)
HL_DRY_RUN := $(findstring n,$(HL_MAKE_SHORT_OPTS))$(findstring q,$(HL_MAKE_SHORT_OPTS))$(findstring t,$(HL_MAKE_SHORT_OPTS))
endif

# Goals that BUILD NOTHING must not fire it either. The purge exists to stop a
# stale object from another configuration reaching a binary; a lint gate
# produces no binary, so there is nothing to protect - and firing it there is
# actively destructive, because a gate is normally run WITHOUT the flags the
# tree was built with. `make lint` after `make CC=cosmocc HL_OPT=-O0
# HL_ENABLE_WASM=0 ...` differs in every fingerprint field, so it deleted that
# entire build: 429 objects and build/hull, measured, from running a gate.
#
# `check-%` covers every gate by construction, so a new one needs no edit here.
# check-hardening is the single exception: it depends on $(BUILDDIR)/hull and
# therefore really does build, and skipping the purge for it could let it
# inspect a binary carrying stale objects.
HL_INERT_GOALS := $(filter-out check-hardening,\
                    $(filter lint lint-lua lint-js help check-%,$(MAKECMDGOALS)))
ifneq ($(MAKECMDGOALS),)
ifeq ($(filter-out $(HL_INERT_GOALS),$(MAKECMDGOALS)),)
HL_NO_BUILD := 1
endif
endif

# Either reason is enough: this is what the parse-time hooks below are guarded
# on. Non-empty = leave the tree exactly as found.
HL_TREE_MUST_NOT_CHANGE := $(HL_DRY_RUN)$(HL_NO_BUILD)

# Keel's allocation alignment (mk/vendor/keel.mk) is compiled into every
# Keel-including object, Hull's and Keel's, and into libkeel.a, and the Keel
# commit decides what libkeel.a holds. The stamp records both. When either
# changes (another compiler or target, a submodule update), delete every
# object under $(BUILDDIR) and the archive: the fingerprint purge below
# covers a hand-kept list of Hull objects and no vendor ones, and the
# $(KEEL_LIB) rule depends on no Keel source, so a stale libkeel.a would be
# linked as it is. With no stamp yet (a fresh tree, or one built before the
# stamp existed) only an existing libkeel.a goes: its commit is unknown.
HL_KEEL_ALLOC_STAMP := $(BUILDDIR)/.keel-alloc-alignment
ifeq ($(HL_TREE_MUST_NOT_CHANGE),)
ifneq ($(HL_KEEL_ALLOC_VALUE),)
ifneq ($(strip $(BUILDDIR)),)
HL_KEEL_STAMP_VALUE := $(HL_KEEL_ALLOC_VALUE) $(shell git -C '$(KEEL_DIR)' rev-parse HEAD 2>/dev/null)
$(shell mkdir -p '$(BUILDDIR)'; old=$$(cat '$(HL_KEEL_ALLOC_STAMP)' 2>/dev/null); \
    if [ "$$old" != '$(HL_KEEL_STAMP_VALUE)' ]; then \
      if [ -n "$$old" ]; then find '$(BUILDDIR)' -name '*.o' -type f -delete 2>/dev/null; fi; \
      rm -f '$(KEEL_DIR)/libkeel.a'; \
      printf '%s\n' '$(HL_KEEL_STAMP_VALUE)' > '$(HL_KEEL_ALLOC_STAMP)'; fi)
endif
endif
endif

# The cosmocc toolchain (mk/toolchain.mk) is compiled into every object, Hull's
# and every vendor's, but the fingerprint purge below keys on the CC string and
# a hand-kept list of Hull objects: `CC=cosmocc` names whichever tree PATH
# finds, so moving from an HL_TOOLCHAIN_EXPERIMENT build to the qualified
# cosmocc (or back) rebuilt only the two stamped commands, and a binary made of
# the old toolchain's objects was stamped "qualified". This stamp records the
# toolchain's identity (the identity script's line: status, tree, GCC, and the
# libcosmo.a hashes when unqualified; "native" for a system compiler).
#   - It changed: every object and archive under $(BUILDDIR), the binaries and
#     Keel's build outputs are deleted, so all of it is rebuilt by the toolchain
#     the stamp names. Pre-downloaded release archives (TRUST_PLATFORM_LIB /
#     TRUST_FEATURE_LIBS) are kept: they are verified, not built here.
#   - There is none and a cosmo build finds objects (a tree built before the
#     stamp existed): their toolchain is unknown, so the objects, binaries and
#     Keel's outputs go. Archives stay: a fresh tree holding only archives is
#     one a release job downloaded or platform-cosmo assembled (which writes
#     its inner builds' stamp, below).
HL_TOOLCHAIN_BUILD_STAMP := $(BUILDDIR)/.toolchain-identity
HL_TOOLCHAIN_BUILD_VALUE := $(if $(COSMO),$(if $(HL_COSMOCC_ID),cosmo $(subst ',,$(HL_COSMOCC_ID))),native)
HL_TOOLCHAIN_KEEP := $(if $(filter 1,$(TRUST_PLATFORM_LIB)),! -name 'libhull_platform*.a') \
    $(if $(filter 1,$(TRUST_FEATURE_LIBS)),! -name 'libhull_feature-*.a')
ifeq ($(HL_TREE_MUST_NOT_CHANGE),)
ifneq ($(HL_TOOLCHAIN_BUILD_VALUE),)
ifneq ($(strip $(BUILDDIR)),)
ifneq ($(strip $(KEEL_DIR)),)
$(shell mkdir -p '$(BUILDDIR)'; old=$$(cat '$(HL_TOOLCHAIN_BUILD_STAMP)' 2>/dev/null); \
    new='$(HL_TOOLCHAIN_BUILD_VALUE)'; purge=; \
    if [ -n "$$old" ] && [ "$$old" != "$$new" ]; then purge=all; \
    elif [ -z "$$old" ] && [ "$${new%% *}" = cosmo ] && \
         [ -n "$$(find '$(BUILDDIR)' -type f -name '*.o' 2>/dev/null | head -n 1)" ]; then purge=objects; fi; \
    if [ -n "$$purge" ]; then \
      if [ "$$purge" = all ]; then \
        find '$(BUILDDIR)' -type f \( -name '*.o' -o -name '*.a' \) $(HL_TOOLCHAIN_KEEP) -delete 2>/dev/null; \
      else find '$(BUILDDIR)' -type f -name '*.o' -delete 2>/dev/null; fi; \
      rm -f '$(BUILDDIR)/hull' '$(BUILDDIR)/hull.com.dbg' '$(BUILDDIR)/hull.aarch64.elf' $(BUILDDIR)/test_*; \
      rm -rf '$(KEEL_DIR)/build' '$(KEEL_DIR)/.aarch64'; rm -f '$(KEEL_DIR)/libkeel.a'; \
      find '$(KEEL_DIR)/integrations' -type f \( -name '*.o' -o -name '*.a' \) -delete 2>/dev/null; \
    fi; \
    [ "$$old" = "$$new" ] || printf '%s\n' "$$new" > '$(HL_TOOLCHAIN_BUILD_STAMP)')
endif
endif
endif
endif

BUILD_CONFIG_FILE := $(BUILDDIR)/.build-config

# Parse-time: ensure builddir exists, then compare fingerprint. On
# mismatch, drop every Hull .o (cap_*, cmd_*, js_*, lua_rt_*,
# agent_*, async_*, net_*, plus the small set of unprefixed Hull
# objects under build/) and the binaries that link them. Vendor
# objects, WAMR, mbedTLS, QuickJS, Lua, SQLite stay put.
#
# libhull_platform.a is conditionally included: when
# TRUST_PLATFORM_LIB=1, the .a is a pre-downloaded artifact (CI
# release build) that we MUST NOT delete - there's no rule to
# rebuild it, deletion makes the build fail with "TRUST_PLATFORM_LIB=1
# but .a is missing." The fingerprint check still runs and clears
# Hull .o files; .a is just excluded from that purge.
ifeq ($(TRUST_PLATFORM_LIB),1)
PLATFORM_LIB_PURGE :=
else
PLATFORM_LIB_PURGE := $(BUILDDIR)/libhull_platform.a
endif

# Guarded: a dry run or a build-nothing goal leaves the tree alone (above).
ifeq ($(HL_TREE_MUST_NOT_CHANGE),)
$(shell mkdir -p $(BUILDDIR))
$(shell test "$$(cat $(BUILD_CONFIG_FILE) 2>/dev/null)" = "$(BUILD_FINGERPRINT)" || { \
    rm -f $(BUILDDIR)/cap_*.o $(BUILDDIR)/cmd_*.o $(BUILDDIR)/js_*.o $(BUILDDIR)/lua_rt_*.o \
          $(BUILDDIR)/agent_*.o $(BUILDDIR)/async_*.o $(BUILDDIR)/net_*.o \
          $(BUILDDIR)/main.o $(BUILDDIR)/serve.o $(BUILDDIR)/serve_cli.o $(BUILDDIR)/entry.o \
          $(BUILDDIR)/manifest.o $(BUILDDIR)/manifest_lua.o $(BUILDDIR)/manifest_js.o \
          $(BUILDDIR)/module_registry.o $(BUILDDIR)/module_resolver.o \
          $(BUILDDIR)/sandbox.o $(BUILDDIR)/sandbox_tool.o $(BUILDDIR)/signature.o $(BUILDDIR)/release.o $(BUILDDIR)/release_io.o $(BUILDDIR)/tools_install.o $(BUILDDIR)/platform_sig.o \
          $(BUILDDIR)/test_runner.o $(BUILDDIR)/runtime_factory.o $(BUILDDIR)/hull_static.o \
          $(BUILDDIR)/migrate.o $(BUILDDIR)/vfs.o $(BUILDDIR)/cacert.o $(BUILDDIR)/ca_trust.o \
          $(BUILDDIR)/app_context.o $(BUILDDIR)/tool.o $(BUILDDIR)/tool_orchestration.o $(BUILDDIR)/build_assets.o \
          $(BUILDDIR)/compiler.o $(BUILDDIR)/cosmocc_identity.o $(BUILDDIR)/obj_emit.o $(BUILDDIR)/linker_system.o $(BUILDDIR)/linker_lld.o $(BUILDDIR)/linker_zig.o $(BUILDDIR)/bundled_objs.o \
          $(BUILDDIR)/hull_alloc.o $(BUILDDIR)/hull_async.o $(BUILDDIR)/hull_compress.o \
          $(BUILDDIR)/worker_db.o $(BUILDDIR)/worker_wasm.o $(BUILDDIR)/worker_gpu.o \
          $(TYPES_REGISTRY_C) $(TYPES_REGISTRY_O) \
          $(BUILDDIR)/stdlib_registry.o $(BUILDDIR)/app_entries_default.o \
          $(BUILDDIR)/stdlib_lua_registry.o $(BUILDDIR)/stdlib_js_registry.o \
          $(BUILDDIR)/stdlib_toolchain_registry.o $(BUILDDIR)/runtime_toolchain_registry.o \
          $(BUILDDIR)/stdlib_feature.o $(BUILDDIR)/runtime_cache_common.o \
          $(BUILDDIR)/app_context_runtime.o $(BUILDDIR)/embedded_platform_sig.o \
          $(BUILDDIR)/fs_util.o $(BUILDDIR)/blob_store.o $(BUILDDIR)/cache_dir.o \
          $(BUILDDIR)/cache_registry.o $(BUILDDIR)/host_match.o $(BUILDDIR)/path_normalize.o \
          $(BUILDDIR)/thread_affinity.o $(BUILDDIR)/tls_client.o $(BUILDDIR)/tls_transport.o \
          $(BUILDDIR)/tls_transport_stub.o $(BUILDDIR)/csp.o $(BUILDDIR)/sbom.o \
          $(BUILDDIR)/sh_seal_arena.o \
          $(BUILDDIR)/http_weakstub.o $(BUILDDIR)/wasm_weakstub.o $(BUILDDIR)/image_weakstub.o \
          $(BUILDDIR)/app_runner.o $(BUILDDIR)/build_assets_stub.o \
          $(BUILDDIR)/hull $(PLATFORM_LIB_PURGE) \
          $(BUILDDIR)/test_* 2>/dev/null; \
    printf '%s\n' '$(BUILD_FINGERPRINT)' > $(BUILD_CONFIG_FILE); \
})
endif

# ── Fat-cosmo object-pair repair ────────────────────────────────────
#
# cosmocc writes every object TWICE - `foo.o` and `.aarch64/foo.o` - but only
# the first is a make target, so an interrupted build leaves a half-written
# pair that make skips as up to date and the fat link then dies on, naming the
# archive rather than the cause. It stays dead until `make clean`. That is the
# exact state the Windows source build inherits whenever its watchdog kills a
# wedged cc1, which is what stops its retry-after-stall mitigation from
# working there (.github/workflows/windows-source-build.yml, HANG). The
# failing messages and the full rationale are in the script.
#
# Parse-time on purpose, like the fingerprint purge above: the damage has to be
# undone before make decides anything is up to date, and it decides that as it
# walks. Skipped under `-n` for the same reason the purge is: a dry run
# describes a build, it does not perform part of one. Nothing is built under
# -n, so not repairing there costs nothing.
#
# Two trees, because a fat build writes objects into exactly two: $(BUILDDIR)
# (Hull's own objects plus every vendored one - mbedTLS, QuickJS, Lua, SQLite,
# WAMR all land there) and Keel's, the one sub-make with its own object
# directory. Pruning objects alone is not enough: make re-enters Keel's
# sub-make only when libkeel.a is out of date, so a surviving half-paired
# archive means the pruned objects are never rebuilt. The two paired ARCHIVES
# are therefore named explicitly rather than swept - build/libhull_platform.a
# is deliberately single-arch even under cosmocc, so a blanket `*.a` sweep
# would delete it on every invocation and never converge.
#
# Gated on $(CC) being exactly `cosmocc`, the same test Keel uses to set
# COSMO_FAT, so a single-arch cosmo build (x86_64-unknown-cosmo-cc) - where no
# counterpart is ever expected and every object would look like an orphan - is
# never touched. In steady state this is a no-op: a build that ran to
# completion leaves no orphan.
ifeq ($(CC),cosmocc)
ifeq ($(HL_TREE_MUST_NOT_CHANGE),)
$(shell sh scripts/cosmo_fat_repair.sh $(BUILDDIR) $(KEEL_DIR) $(KEEL_LIB) $(BUILDDIR)/libhull.a >/dev/null)
endif
endif

# ── Targets ─────────────────────────────────────────────────────────

.PHONY: all clean test debug msan tsan tsan-shared-heap fuzz fuzz-run e2e e2e-build e2e-postgres e2e-mysql e2e-valkey e2e-feature-valkey e2e-http e2e-sandbox e2e-examples e2e-cli e2e-migrate e2e-templates e2e-agent e2e-context e2e-mcp e2e-agent-api e2e-compute e2e-stream-meta e2e-compute-async-trap e2e-sync-spans e2e-compute-aot-shared-heap e2e-compute-memory64 e2e-compute-headers e2e-spans-example e2e-spans-multi e2e-spans-hugefile e2e-compute-dev e2e-aot-cache e2e-cache e2e-cache-concurrent e2e-cache-cosmo e2e-named-connections e2e-dynamic-connections e2e-db-internal e2e-internal-db e2e-http-redirect e2e-http-timeout e2e-http-stream e2e-refusal-codes e2e-timers e2e-js-runs e2e-manifest-isolation e2e-compiler-free e2e-linker e2e-linker-zig e2e-cross-build e2e-musl e2e-musl-cross floor-musl e2e-build-flavor e2e-install e2e-ca-bundle e2e-update e2e-tools e2e-multipart e2e-ssh-tunnel e2e-ssh-parity e2e-ssh-key-passphrase e2e-attachment e2e-text-storage e2e-blob e2e-test-harness e2e-test-cli e2e-jobs e2e-hypermedia-photos-upload e2e-jwt-asym e2e-path-parity hull-test-examples self-build check analyze cppcheck bench bench-template bench-wasm bench-wasm-aot bench-mapped-span bench-gpu bench-bytecode-cache wamrc wamrc-configure coverage lint-lua lint-js lint check-sdk-headers check-sdk-headers-selftest check-wamr-msan-annotation check-docs-integrity check-docs-integrity-selftest check-no-emdash check-no-emdash-selftest check-no-milestone-narration check-no-milestone-narration-selftest check-module-deps check-module-deps-selftest check-keel-flags check-keel-flags-selftest check-cc-probe check-vendor-hardening check-site-consistency check-site-consistency-selftest check-cosmo-fat-repair check-dry-run-inert platform platform-cosmo hardening check-hardening

all: $(BUILDDIR)/hull

# Hardening summary. Prints which compiler/linker hardening flags the
# Makefile detected as supported by this toolchain. Use `make hardening`
# to see what your build is actually getting.
hardening:
	@echo "Hull hardening summary ($(CC) on $(UNAME_S)/$(UNAME_M)):"
ifdef COSMO
	@echo "  toolchain:        cosmocc (APE) - most ELF hardening flags inapplicable"
	@echo "  stack canary:     skipped (cosmocc default)"
	@echo "  PIE / ASLR:       skipped (APE is its own format)"
	@echo "  RELRO+BIND_NOW:   skipped (no GNU dynamic linker)"
	@echo "  noexecstack:      skipped (APE bootloader handles)"
	@echo "  fortify:          skipped"
	@echo "  CET / BTI:        skipped"
else ifdef HULL_DISABLE_HARDENING
	@echo "  *** HARDENING DISABLED via HULL_DISABLE_HARDENING=1 ***"
	@echo "  Release binaries MUST NOT ship with this flag set."
else
	@echo "  stack canary:     -fstack-protector-strong"
	@echo "  PIE:              -fPIE $(if $(filter -pie,$(LDFLAGS)),(linked with -pie),)"
ifndef DEBUG
	@echo "  fortify:          -D_FORTIFY_SOURCE=3"
else
	@echo "  fortify:          (disabled in DEBUG)"
endif
	@echo "  probed CFLAGS:    $(HARDEN_CFLAGS)"
ifeq ($(UNAME_S),Linux)
	@echo "  Linux LDFLAGS:    -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack $(HARDEN_LDFLAGS)"
endif
	@echo "  link-time:        $(call hl_have_ldflag,-Wl$(comma)--as-needed)"
ifeq ($(HL_ENABLE_LTO),1)
ifneq ($(HL_LTO_CFLAG),)
	@echo "  LTO:              $(HL_LTO_CFLAG) (HL_ENABLE_LTO=1)"
else
	@echo "  LTO:              probe failed (HL_ENABLE_LTO=1 requested but $(CC) rejected -flto*)"
endif
else
	@echo "  LTO:              disabled (set HL_ENABLE_LTO=1 to enable)"
endif
ifeq ($(HL_ENABLE_CFI),1)
ifneq ($(HL_CFI_CFLAG),)
	@echo "  CFI:              $(HL_CFI_CFLAG) $(HL_CFI_MODE) -fsplit-lto-unit (HL_ENABLE_CFI=1)"
else
	@echo "  CFI:              probe failed (HL_ENABLE_CFI=1 requested but $(CC) does not support -fsanitize=cfi-icall on this target - Linux clang ≥ 7.0 only)"
endif
else
	@echo "  CFI:              disabled (set HL_ENABLE_CFI=1 to enable; Linux clang only)"
endif
endif

# Post-build hardening verifier. Runs scripts/check_hardening.sh
# against build/hull. Exits non-zero in release/Linux builds if
# required protections are missing; prints "skipped" for properties
# this platform can't enforce.
check-hardening: $(BUILDDIR)/hull
	@scripts/check_hardening.sh $(BUILDDIR)/hull

# Platform static library - everything except entry.o and build_assets.o
# Used by `hull build` to produce standalone app binaries.
# Exports hull_main() (subcommand dispatch + server logic).
# EMBEDDED_PLATFORM_SIG_OBJ is included in PLATFORM_OBJS because
# mod_tool.c (in $(RT_OBJS)) references the hl_embedded_platform_sig
# accessor. Apps linking libhull_platform.a need the symbol resolved
# at link time even though tool.platform_sig_get is only ever called
# in tool mode (hull build, hull verify), never from app runtime.
# Cost: ~hundreds of bytes per app (the embedded manifest+sig, dead
# weight at app runtime). Trade we accept for a clean symbol graph.
# The NATIVE base platform lib is RUNTIME-LESS: no interpreter, no
# per-runtime stdlib/manifest. A produced app composes exactly one runtime
# archive (libhull_feature-<rt>.a). COSMO stays DUAL: features are
# native-only static archives, so a fat-APE app cannot compose one - the
# cosmo base embeds both runtimes (full, no slim). The hull toolchain link
# (below) stays dual on every target.
# HTTP feature (core caps + web bindings + embed) moved to mk/features/http.mk
include mk/features/http.mk

# WASM feature (archive + compute bridges + embed) moved to mk/features/wasm.mk
include mk/features/wasm.mk
# Image feature (FEATURE_IMAGE_OBJS + core/bridge archives + IMG_FEATURE_* +
# embedded_image.h). Included here, before PLATFORM_CAP_OBJS / RUNTIME_FEATURE_
# LIBS / BUILD_ASSET_OBJ below reference its vars; the fragment self-gates on
# HL_ENABLE_IMAGE.
include mk/features/image.mk
# TLS as a composable feature (docs/tls_feature.md, a2). The mbedTLS crypto
# backends (strong overrides of the weak hl_crypto_*_active_backend hooks) leave
# the base under HL_TLS_FEATURE=1, composed back from libhull_feature-tls.a; the
# base keeps crypto.o's portable/stub weak defaults. Empty on a normal build so
# the base stays TLS-full. (tls_client.o / tls_transport.o are dropped via their
# own OBJ vars above; mbedTLS via MBEDTLS_OBJS.)
ifeq ($(HL_TLS_FEATURE),1)
FEATURE_TLS_CAP_OBJS := $(BUILDDIR)/cap_crypto_hmac_mbedtls.o $(BUILDDIR)/cap_crypto_asym_mbedtls.o \
                        $(BUILDDIR)/cap_crypto_aead_mbedtls.o
else
FEATURE_TLS_CAP_OBJS :=
endif
ifdef COSMO
  PLATFORM_RT_OBJS       := $(RT_OBJS)
  PLATFORM_MANIFEST_OBJ  := $(MANIFEST_OBJ)
  PLATFORM_RUNTIME_EXTRA := $(STDLIB_RT_REGISTRY_OBJS) $(STDLIB_TOOLCHAIN_REGISTRY_O) $(RUNTIME_TOOLCHAIN_REGISTRY_O) $(VEND_OBJS)
  PLATFORM_CAP_OBJS      := $(CAP_OBJS)                 # cosmo stays full (features native-only)
  PLATFORM_STB_OBJ       := $(STB_OBJ)                  # cosmo base bundles stb (cap_image stays in-base)
else
  PLATFORM_RT_OBJS       := $(RUNTIME_CACHE_COMMON_OBJ)  # runtime-agnostic; VMs dropped
  PLATFORM_MANIFEST_OBJ  := $(BUILDDIR)/manifest.o       # runtime-agnostic
  PLATFORM_RUNTIME_EXTRA :=
  # HTTP core caps move to libhull_feature-http.a; the wasm caps move to
  # libhull_feature-wasm.a (docs/wasm_feature.md); the image codec caps
  # move to libhull_feature-image.a (docs/image_feature.md). All compose back at
  # `hull build`; the base keeps the weak stubs (http/wasm/image_weakstub).
  PLATFORM_CAP_OBJS      := $(filter-out $(FEATURE_HTTP_OBJS) $(FEATURE_WASM_OBJS) $(FEATURE_IMAGE_OBJS) $(FEATURE_TLS_CAP_OBJS),$(CAP_OBJS))
  PLATFORM_STB_OBJ       :=                              # stb moves into libhull_feature-image.a
endif
PLATFORM_OBJS := $(PLATFORM_CAP_OBJS) $(CAP_TOOL_OBJ) $(CAP_TEST_OBJ) $(CMD_OBJS) $(PLATFORM_RT_OBJS) $(ALLOC_OBJ) $(ASYNC_OBJ) $(COMPRESS_OBJ) $(MINIZ_OBJ) $(WORKER_DB_OBJ) $(WORKER_GPU_OBJ) $(PLATFORM_MANIFEST_OBJ) $(MODULE_OBJ) $(ASYNC_BACKEND_OBJS) $(NET_BACKEND_OBJS) $(SANDBOX_OBJ) $(SANDBOX_TOOL_OBJ) $(SIG_OBJ) $(RELEASE_OBJ) $(RELEASE_IO_OBJ) $(TOOLS_INSTALL_OBJ) $(PLATFORM_SIG_OBJ) $(EMBEDDED_PLATFORM_SIG_OBJ) $(TEST_RUNNER_OBJ) $(RUNTIME_FACTORY_OBJ) $(STATIC_OBJ) $(MIGRATE_OBJ) $(VFS_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) $(CACHE_DIR_OBJ) $(FS_UTIL_OBJ) $(BLOB_STORE_OBJ) $(CACHE_REGISTRY_OBJ) $(CACERT_OBJ) $(CA_TRUST_OBJ) $(TLS_CLIENT_OBJ) $(TLS_TRANSPORT_OBJ) $(TLS_TRANSPORT_STUB_OBJ) $(CSP_OBJ) $(SBOM_OBJ) $(STDLIB_FEATURE_OBJ) $(APP_CONTEXT_OBJ) $(APP_CONTEXT_RT_OBJ) $(AGENT_LIB_OBJ) $(AGENT_API_OBJ) $(MAIN_OBJ) $(SERVE_OBJ) $(APP_RUNNER_OBJ) $(HTTP_WEAKSTUB_OBJ) $(WASM_WEAKSTUB_OBJ) $(IMAGE_WEAKSTUB_OBJ) $(TOOL_OBJ) $(BUILD_ASSET_STUB_OBJ) $(STDLIB_REGISTRY_O) $(PLATFORM_RUNTIME_EXTRA) $(MBEDTLS_OBJS) \
	$(SQLITE_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(SH_ARENA_OBJ) $(SH_JSON_OBJ) $(TWEETNACL_OBJ) $(BCRYPT_OBJS) $(PLATFORM_STB_OBJ) $(PLEDGE_OBJS) \
	$(COMPILER_OBJ) $(COSMOCC_ID_OBJ) $(OBJ_EMIT_OBJ) $(LINKER_SYSTEM_OBJ) $(LINKER_LLD_OBJ) $(LINKER_ZIG_OBJ) $(BUNDLED_OBJS_OBJ)

PLATFORM_LIB := $(BUILDDIR)/libhull_platform.a

# Platform canary - embeds an integrity hash so the browser verifier can
# detect whether the Hull platform is actually present in the binary.
CANARY_C    := $(BUILDDIR)/platform_canary.c
CANARY_OBJ  := $(BUILDDIR)/platform_canary.o
CANARY_HASH := $(BUILDDIR)/platform_canary_hash

$(CANARY_C): $(PLATFORM_OBJS) | $(BUILDDIR)
	@hash=$$(cat $(sort $(PLATFORM_OBJS)) | $(SHA256CMD) | cut -d' ' -f1) && \
	echo "$$hash" > $(CANARY_HASH) && \
	bytes=$$(echo "$$hash" | fold -w2 | awk '{printf "%s0x%s",(NR>1?",":""),$$0}') && \
	printf '/* Auto-generated platform canary - do not edit */\n#include <stdint.h>\nconst struct { char magic[24]; uint8_t integrity[32]; } hl_platform_canary = {\n    "HULL_PLATFORM_CANARY",\n    {%s}\n};\n' "$$bytes" > $@

$(CANARY_OBJ): $(CANARY_C) | $(BUILDDIR)
	$(CC) -std=c11 $(HL_OPT) $(VENDOR_HARDEN) -w -c -o $@ $<

# When TRUST_PLATFORM_LIB=1, treat $(PLATFORM_LIB) as a pre-built
# leaf - make doesn't re-link it from source prereqs. This is the
# release-time path: CI downloads the .a artifact that
# sign-platform-manifest hashed and we MUST embed those exact bytes
# (touch+mtime tricks aren't reliable enough - they didn't survive
# downstream make logic across multiple attempts). TRUST_PLATFORM_LIB
# bypasses the rebuild rule entirely; the .a must already exist on
# disk or the build fails with a clear error.
#
# Local devs and CI's normal `make` invocations leave it unset and
# get the usual rebuild-from-source behavior.
ifeq ($(TRUST_PLATFORM_LIB),1)
$(PLATFORM_LIB): | $(BUILDDIR)
	@test -f $@ || (echo "ERROR: TRUST_PLATFORM_LIB=1 but $@ is missing"; exit 1)
	@echo "$@: trusting pre-built artifact (TRUST_PLATFORM_LIB=1)"
else
# The platform objects reference sh_seal_arena (Hull's manifest seal / sealed
# runtime tables; vfs.o -- which IS in this archive -- calls it). Pre-Keel-v3,
# that symbol arrived bundled inside the merged keel archive, so it only needed
# adding here in the no-keel (pure-compute) case. Keel v3 no longer ships
# sh_seal_arena (Hull vendors its own under vendor/sh_seal_arena/), so add
# Hull's own instrumented sh_seal_arena.o UNCONDITIONALLY -- a composed app
# (hull build) links only this archive and must resolve the symbol from it.
PLATFORM_SEAL_ARENA_OBJ := $(SH_SEAL_ARENA_OBJ)
$(PLATFORM_LIB): $(PLATFORM_OBJS) $(CANARY_OBJ) $(PLATFORM_SEAL_ARENA_OBJ) $(KEEL_LIB) | $(BUILDDIR)
	@rm -f $@
	$(AR) rcs $@ $(PLATFORM_OBJS) $(CANARY_OBJ) $(PLATFORM_SEAL_ARENA_OBJ)
	@# Merge keel objects into the platform archive. KEEL_LIB is empty when
	@# both HTTP halves are off (pure-compute flavor), in which case there is
	@# nothing to merge -- skip rather than `ar x` the empty path (a dir).
	@# Members are named by basename and `ar r` REPLACES a member of the same
	@# name, so a Keel object named like one of Hull's would silently drop
	@# Hull's from the archive (Keel's url.o once replaced Hull's url.o, and
	@# every composed app failed to link hl_url_decode). Refuse instead.
	@if [ -n "$(KEEL_LIB)" ]; then \
		tmpdir=$$(mktemp -d) && \
		cd $$tmpdir && \
		$(AR) x $(CURDIR)/$(KEEL_LIB) && \
		$(if $(filter 1,$(HL_TLS_FEATURE)),rm -f tls_mbedtls.o &&,) \
		$(AR) t $(CURDIR)/$@ | tr -d '\r' | LC_ALL=C sort > .hull_members && \
		ls *.o | LC_ALL=C sort > .keel_members && \
		dups=$$(LC_ALL=C comm -12 .hull_members .keel_members) && \
		if [ -n "$$dups" ]; then \
			echo "ERROR: $@: Keel object(s) share a name with Hull's and would replace them:" $$dups >&2; \
			echo "  rename the Hull source (objects are archived by basename)" >&2; \
			rm -rf $$tmpdir; exit 1; \
		fi && \
		$(AR) rcs $(CURDIR)/$@ *.o && \
		rm -rf $$tmpdir ; \
	fi
	@# Record the CC used so hull build can auto-detect
	@echo "$(CC)" > $(BUILDDIR)/platform_cc
endif

platform: $(PLATFORM_LIB)

# ── Build flavors are now build.lua PRESETS, not pre-built platform libs ──
# `pure-compute` (the only non-full flavor) is a preset
# (docs/keel_feature.md): it builds on the DEFAULT composable base -- which drops
# HTTP/TLS/Keel and composes each back per app -- and only validates that the app
# declares no HTTP/TLS. A compute app on that base already links zero
# HTTP/Keel/mbedTLS, so the old pre-built `platform-pure-compute` archive +
# `hull flavor install pure-compute` are gone. The KEELLESS/TLSLESS/SLIM
# app-build bases below are the composable-base sub-builds, not user-facing
# flavors.

# ── SQLite-less app-build base (HL_APP_BASE_SQLITELESS=1) ──────
# The platform lib the distributed hull embeds as the DEFAULT app-build base.
# Built in a dedicated object dir at HL_SQLITE_FEATURE=1 (SQLite dropped, DB core
# intact) so it never clobbers the main sqlite-full build or build/hull. The
# EMBED_PLATFORM path xxd's this instead of the sqlite-full libhull_platform.a
# when HL_APP_BASE_SQLITELESS=1. See docs/sqlite_feature.md.
SQLITELESS_PLATFORM_LIB := $(BUILDDIR)/libhull_platform-sqliteless.a
ifeq ($(TRUST_PLATFORM_LIB),1)
# Release stage 3: the SQLite-less base was downloaded from build-platform-native
# (the exact bytes sign-platform-manifest hashed). Trust it as-is, like
# $(PLATFORM_LIB) above; never sub-build over the signed artifact.
$(SQLITELESS_PLATFORM_LIB): | $(BUILDDIR)
	@test -f $@ || (echo "ERROR: TRUST_PLATFORM_LIB=1 but $@ is missing"; exit 1)
	@echo "$@: trusting pre-built artifact (TRUST_PLATFORM_LIB=1)"
else
$(SQLITELESS_PLATFORM_LIB):
	$(MAKE) platform BUILDDIR=$(BUILDDIR)/sqliteless HL_SQLITE_FEATURE=1
	cp $(BUILDDIR)/sqliteless/libhull_platform.a $@
	@echo "built $@ (SQLite-less app-build base)"
endif
.PHONY: platform-sqliteless
platform-sqliteless: $(SQLITELESS_PLATFORM_LIB)

# ── TLS-less app-build base (a2, HL_APP_BASE_TLSLESS=1) ─────────────────
# The platform lib the distributed hull will embed as the app-build base once
# the compose is wired (docs/tls_feature.md, a2-main part 2). Built in a
# dedicated object dir at HL_TLS_FEATURE=1 (mbedTLS + the mbedTLS-consuming TUs
# dropped, Keel + HTTP core intact) so it never clobbers the main TLS-full build
# or build/hull. `make platform-tlsless` builds + verifies it is mbedTLS-free.
TLSLESS_PLATFORM_LIB := $(BUILDDIR)/libhull_platform-tlsless.a
ifeq ($(TRUST_PLATFORM_LIB),1)
$(TLSLESS_PLATFORM_LIB): | $(BUILDDIR)
	@test -f $@ || (echo "ERROR: TRUST_PLATFORM_LIB=1 but $@ is missing"; exit 1)
	@echo "$@: trusting pre-built artifact (TRUST_PLATFORM_LIB=1)"
else
$(TLSLESS_PLATFORM_LIB):
	$(MAKE) platform BUILDDIR=$(BUILDDIR)/tlsless HL_TLS_FEATURE=1
	cp $(BUILDDIR)/tlsless/libhull_platform.a $@
	@echo "built $@ (TLS-less app-build base)"
endif
.PHONY: platform-tlsless
platform-tlsless: $(TLSLESS_PLATFORM_LIB)
	@echo "verifying $(TLSLESS_PLATFORM_LIB) is mbedTLS-free..."
	@if [ "$$(ar t $(TLSLESS_PLATFORM_LIB) | grep -cE '^mbed_')" != "0" ]; then \
		echo "FAIL: TLS-less base still bundles mbedTLS objects"; exit 1; fi
	@if nm $(TLSLESS_PLATFORM_LIB) 2>/dev/null | grep -qE ' [TtWw] _?mbedtls_ssl_handshake'; then \
		echo "FAIL: TLS-less base defines mbedtls_ssl_handshake"; exit 1; fi
	@echo "ok  TLS-less base carries no mbedTLS (a2 base-drop verified)"

# ── Keel-less app-build base (HL_KEEL_FEATURE=1) ────────────
# The event-loop half of the composable base: serve.o (KlServer loop) +
# async/keel.c (Keel event loop) + net/keel.c (Keel net backend) leave the base
# object set, replaced by the Keel-free serve_cli.o entry + the weak poll backend
# + weak net stubs. serve.o/keel.c/net_keel.o compose back (strong overrides) in
# the whole-archived http feature on needs_http; libkeel stays merged in the base
# .a (pulled on-demand by a composed serve.o). A compute app references no kl_*
# and links Keel-free. Combined with HL_TLS_FEATURE it is a genuinely
# Keel-and-mbedTLS-free base. `make platform-keelless` builds + verifies the
# event-loop objects are gone. Compose wiring (http feature + app-base) is the
# next step; the hull binary + plain `make` are unaffected. See docs/keel_feature.md.
KEELLESS_PLATFORM_LIB := $(BUILDDIR)/libhull_platform-keelless.a
ifeq ($(TRUST_PLATFORM_LIB),1)
$(KEELLESS_PLATFORM_LIB): | $(BUILDDIR)
	@test -f $@ || (echo "ERROR: TRUST_PLATFORM_LIB=1 but $@ is missing"; exit 1)
	@echo "$@: trusting pre-built artifact (TRUST_PLATFORM_LIB=1)"
else
$(KEELLESS_PLATFORM_LIB):
	$(MAKE) platform BUILDDIR=$(BUILDDIR)/keelless HL_KEEL_FEATURE=1
	cp $(BUILDDIR)/keelless/libhull_platform.a $@
	@echo "built $@ (Keel-less app-build base)"
endif
.PHONY: platform-keelless
platform-keelless: $(KEELLESS_PLATFORM_LIB)
	@echo "verifying $(KEELLESS_PLATFORM_LIB) drops the Keel event loop..."
	@for o in serve.o async_keel.o net_keel.o; do \
		if [ "$$(ar t $(KEELLESS_PLATFORM_LIB) | grep -cE "^$$o\$$")" != "0" ]; then \
			echo "FAIL: Keel-less base still bundles $$o"; exit 1; fi; done
	@if [ "$$(ar t $(KEELLESS_PLATFORM_LIB) | grep -cE '^serve_cli\.o$$')" != "1" ]; then \
		echo "FAIL: Keel-less base is missing the serve_cli.o entry"; exit 1; fi
	@echo "ok  Keel-less base drops serve.o + async_keel.o + net_keel.o (4.2b base-drop verified)"

# ── Combined SLIM app-build base: SQLite-less + TLS-less + Keel-less ────
# The release's minimal app-build base: every composable subsystem dropped, each
# composed back per app. One shared sub-build (the embedded base is a single
# platform lib): HL_SQLITE_FEATURE=1 + HL_TLS_FEATURE=1 + HL_KEEL_FEATURE=1. Used
# when HL_APP_BASE_SQLITELESS=1 AND HL_APP_BASE_TLSLESS=1 (the release sets both).
SLIM_PLATFORM_LIB := $(BUILDDIR)/libhull_platform-slim.a
ifeq ($(TRUST_PLATFORM_LIB),1)
$(SLIM_PLATFORM_LIB): | $(BUILDDIR)
	@test -f $@ || (echo "ERROR: TRUST_PLATFORM_LIB=1 but $@ is missing"; exit 1)
	@echo "$@: trusting pre-built artifact (TRUST_PLATFORM_LIB=1)"
else
$(SLIM_PLATFORM_LIB):
	$(MAKE) platform BUILDDIR=$(BUILDDIR)/slim HL_SQLITE_FEATURE=1 HL_TLS_FEATURE=1 HL_KEEL_FEATURE=1
	cp $(BUILDDIR)/slim/libhull_platform.a $@
	@echo "built $@ (SQLite-less + TLS-less + Keel-less app-build base)"
endif
.PHONY: platform-slim
platform-slim: $(SLIM_PLATFORM_LIB)

# DuckDB --with feature moved to mk/features/duckdb.mk
include mk/features/duckdb.mk

# PostgreSQL --with feature moved to mk/features/postgres.mk
include mk/features/postgres.mk

# MySQL --with feature moved to mk/features/mysql.mk
include mk/features/mysql.mk

# Valkey/Redis KV --with feature (the first non-SQL connection feature)
include mk/features/valkey.mk

# SQLite feature (archive + udf bridges + both embeds) moved to mk/features/sqlite.mk
include mk/features/sqlite.mk

# GPU --with feature moved to mk/features/gpu.mk
include mk/features/gpu.mk


# TRUST_FEATURE_LIBS=1 (release stage 3, issue #114): the embedded runtime /
# HTTP-core / web-bindings / tui-bridge feature archives were downloaded from
# build-platform-native - the EXACT bytes sign-platform-manifest hashed into the
# signed platform manifest. Embed them as-is so the runtime composed-feature
# check (signature.c §5c) matches the embedded manifest. AR_FEATURE_LIB's trust
# branch only asserts presence; it never re-archives, so the signed bytes survive
# into hull even if source objects recompile (harmless - they're never used).
# Local devs / normal `make` leave it unset and build the archives from source.
# NOTE: applies ONLY to the seven archives EMBEDDED in a native hull. The tui CORE
# (libhull_feature-tui.a) and the --with backend features are release-domain
# (hull.sha256), not covered here.
ifeq ($(TRUST_FEATURE_LIBS),1)
define AR_FEATURE_LIB
	@test -f $@ || (echo "ERROR: TRUST_FEATURE_LIBS=1 but $@ is missing"; exit 1)
	@echo "$@: trusting pre-built artifact (TRUST_FEATURE_LIBS=1)"
endef
else
define AR_FEATURE_LIB
	@rm -f $@
	$(AR) rcs $@ $(1)
	@echo "built $@ ($$(du -h $@ | cut -f1))"
endef
endif

# TUI feature (cap core + runtime bridges + embed) moved to mk/features/tui.mk
include mk/features/tui.mk



# Keel event-loop feature (archive + SLIM-base embed) moved to mk/features/keel.mk
include mk/features/keel.mk


# Per-runtime SQLite UDF bridges (mod_db_udf). Tiny (one object each); the sole
# per-runtime sqlite3_* consumer, split out of mod_db so the runtime archive is
# SQLite-free (docs/sqlite_feature.md). Embedded in hull + composed
# for the app's runtime whenever the app uses a udf-capable DB. Force
# -DHL_ENABLE_SQLITE so the bridge carries the bindings even on a SQLite-less
# feature base (HL_SQLITE_FEATURE=1), resolving sqlite3_* from the composed
# engine -- but ONLY when SQLite is reachable. A genuine no-SQLite build
# (postgres/mysql-only: HL_ENABLE_SQLITE=0 and no feature) compiles the bridge
# EMPTY (guarded out), so it carries no unresolvable sqlite3_* refs into the hull
# binary (mod_db_udf.o is in RT_OBJS) or the archive.
ifneq ($(filter 1,$(HL_ENABLE_SQLITE) $(HL_SQLITE_FEATURE)),)
$(BUILDDIR)/lua_rt_mod_db_udf.o $(BUILDDIR)/js_mod_db_udf.o: CFLAGS += -DHL_ENABLE_SQLITE
endif


# (Image feature moved to mk/features/image.mk - included above near the
# FEATURE_*_OBJS cluster, before the PLATFORM_CAP_OBJS aggregate references it.)

# TLS feature (archive + embed) moved to mk/features/tls.mk
include mk/features/tls.mk

# (IMG_FEATURE_* registration vars moved to mk/features/image.mk.)

# Lua + JS runtime features (both archives + shared embed) moved to mk/features/runtime.mk
include mk/features/runtime.mk


# Rebuild every feature archive when the Makefile changes. The archives are
# `ar rcs` over an object LIST (FEATURE_*_OBJS / the tui trio), and those lists
# live here in the Makefile. `ar rcs` (with the recipe's `rm`) refreshes an
# archive only when the recipe RUNS, which make triggers only when a member .o
# is newer than the archive - NOT when the list itself changes (a member moved
# between archives, or a source added to a filter, without touching any .o). A
# stale member would then linger and surface as a `duplicate symbol` at compose.
# The lists change only via a Makefile edit, so depending on the Makefile forces
# the (cheap) rebuild exactly then. CI clean-builds are unaffected.
# Derived from the registry (mk/feature.mk FEATURE_EMBEDDED_STEMS) rather than
# hand-listed: the hand-list had drifted and OMITTED the tls, keel, and sqlite
# (core) embedded archives, so those three missed this rebuild guard (the exact
# stale-`ar` duplicate-symbol hazard the comment above warns about). Plus the
# tui CORE archive (installable, but built here from an object list in this
# Makefile, so it needs the guard too). FEATURE_EMBEDDED_LIBS already covers
# lua/js/http(+rt)/wasm(+rt)/sqlite(+rt)/image(+rt)/tls/keel + the tui rt bridges.
FEATURE_ARCHIVES := $(FEATURE_EMBEDDED_LIBS) $(BUILDDIR)/libhull_feature-tui.a
$(FEATURE_ARCHIVES): Makefile
# The base platform lib is built from an object LIST (PLATFORM_OBJS); a Phase-1
# change to that list (wasm caps + WAMR removed) must retrigger the ar, which an
# mtime check alone misses (docs/wasm_feature.md). Same guard as the features.
$(PLATFORM_LIB): Makefile

# Runtime feature archives a native `hull build` needs to compose a runnable
# app. The native base is runtime-less, so `hull build` resolves the runtime
# from build/libhull_feature-<rt>.a (or an embedded copy, or ~/.hull/feature).
# Building them alongside hull makes `make && hull build` work with no extra
# step (and gives every e2e that shells out to `hull build` its runtime). Cosmo
# has a dual base and needs none; a single-runtime build gets only its half.
#
# The native base is also HTTP-core-less (issue #114), so `hull build` composes
# libhull_feature-http.a for every full-flavor app; build it here too so a plain
# `make && hull build` resolves it from build/ with no extra step. Cosmo keeps
# HTTP in the base and composes no http feature.
ifndef COSMO
ifeq ($(RUNTIME),js)
  RUNTIME_FEATURE_LIBS := $(BUILDDIR)/libhull_feature-js.a $(BUILDDIR)/libhull_feature-http-js.a \
                          $(BUILDDIR)/libhull_feature-wasm-js.a $(BUILDDIR)/libhull_feature-sqlite-js.a \
                          $(IMG_FEATURE_JS)
else ifeq ($(RUNTIME),lua)
  RUNTIME_FEATURE_LIBS := $(BUILDDIR)/libhull_feature-lua.a $(BUILDDIR)/libhull_feature-http-lua.a \
                          $(BUILDDIR)/libhull_feature-wasm-lua.a $(BUILDDIR)/libhull_feature-sqlite-lua.a \
                          $(IMG_FEATURE_LUA)
else
  RUNTIME_FEATURE_LIBS := $(BUILDDIR)/libhull_feature-lua.a $(BUILDDIR)/libhull_feature-http-lua.a \
                          $(BUILDDIR)/libhull_feature-wasm-lua.a $(BUILDDIR)/libhull_feature-sqlite-lua.a \
                          $(IMG_FEATURE_LUA) \
                          $(BUILDDIR)/libhull_feature-js.a $(BUILDDIR)/libhull_feature-http-js.a \
                          $(BUILDDIR)/libhull_feature-wasm-js.a $(BUILDDIR)/libhull_feature-sqlite-js.a \
                          $(IMG_FEATURE_JS)
endif
  # HTTP + WASM + IMAGE core feature archives (runtime-agnostic), composed for
  # every full-flavor app (docs/wasm_feature.md; wasm always composes).
  # IMG_FEATURE_CORE is empty on an image-less base (HL_ENABLE_IMAGE=0).
  RUNTIME_FEATURE_LIBS += $(BUILDDIR)/libhull_feature-http.a $(BUILDDIR)/libhull_feature-wasm.a \
                          $(IMG_FEATURE_CORE)
else
  RUNTIME_FEATURE_LIBS :=
endif

# Multi-arch cosmo platform: build x86_64 and aarch64 archives
COSMO_STAGE := .cosmo_staging

# Keel's object SET is configuration-dependent, so its `clean` must be given the
# same CC as the build whose objects it is removing. Keel picks per-platform TUs
# (socket_posix.c vs socket_winsock.c, platform_posix.c vs platform_win.c, and
# four more), and `clean` deletes $(CORE_OBJ) - the set for the configuration it
# was PARSED with, not the set on disk.
#
# Unconfigured, that silently cleans the wrong half on Windows. Measured under
# MSYS2, where Keel sets WINDOWS := 1 from uname:
#
#   make -n clean                          -> names 17 win objects, 0 posix
#   make -n clean CC=x86_64-unknown-cosmo-cc -> names the 6 posix objects
#
# A cosmo build produces the POSIX set, so an unconfigured clean between the two
# arch passes below removed nothing it had made. The aarch64 pass then found
# platform_posix.o, socket_posix.o, udp_cmsg.o and three siblings already
# present and up to date, archived those x86_64 objects into the aarch64 lib,
# and every `hull build` against it died in the app link with
#
#   ld.bfd: i386:x86-64 architecture of input file
#           `.aarch64/libhull_platform.a(udp_cmsg.o)' is incompatible with
#           aarch64 output
#
# naming binutils rather than the stale object. On Linux both configurations
# select the same POSIX set, so this worked there by coincidence; passing CC
# makes it correct by construction on every host.
#
# The assertion after each clean is the cheap invariant that would have caught
# it: a clean that leaves a .o behind has cleaned the wrong set.
define keel-clean
	$(MAKE) -C $(KEEL_DIR) clean CC=$(1) AR=$(2)
	@# Keel's clean sweeps .aarch64/ under src/, src/protocols/*/ and
	@# vendor/llhttp/ but not under integrations/, so a previous FAT build
	@# leaves integrations/*/*/.aarch64/*.o behind. Those are inert for the
	@# single-arch passes here, but they are still residue from another
	@# configuration and the assertion below is not worth weakening to
	@# tolerate them. Sweep every .aarch64 dir rather than naming Keel's
	@# layout, so this keeps working if Keel grows another one.
	@find $(KEEL_DIR) -type d -name .aarch64 -exec rm -rf {} + 2>/dev/null || true
	@leftover=$$(find $(KEEL_DIR) -name '*.o' 2>/dev/null | head -5); \
	if [ -n "$$leftover" ]; then \
	    echo "ERROR: keel objects survived a clean configured for CC=$(1):"; \
	    echo "$$leftover" | sed 's/^/  /'; \
	    echo "  A later arch pass would archive these as if they were its own."; \
	    exit 1; \
	fi
endef

platform-cosmo:
	@rm -rf $(COSMO_STAGE) && mkdir -p $(COSMO_STAGE)
	@echo "=== Building x86_64-cosmo platform ==="
	$(MAKE) clean
	$(call keel-clean,x86_64-unknown-cosmo-cc,x86_64-linux-cosmo-ar)
	$(MAKE) platform CC=x86_64-unknown-cosmo-cc AR=x86_64-linux-cosmo-ar
	cp $(BUILDDIR)/libhull_platform.a $(COSMO_STAGE)/libhull_platform.x86_64-cosmo.a
	cp $(BUILDDIR)/platform_canary_hash $(COSMO_STAGE)/platform_canary_hash.x86_64-cosmo
	cp $(BUILDDIR)/.toolchain-identity $(COSMO_STAGE)/toolchain-identity.x86_64
	@echo "=== Building aarch64-cosmo platform ==="
	$(MAKE) clean
	@# x86_64 on purpose, not a copy-paste slip: what is on disk here is what
	@# the pass above built, and a clean must match the objects it removes.
	$(call keel-clean,x86_64-unknown-cosmo-cc,x86_64-linux-cosmo-ar)
	$(MAKE) platform CC=aarch64-unknown-cosmo-cc AR=aarch64-linux-cosmo-ar
	cp $(BUILDDIR)/libhull_platform.a $(COSMO_STAGE)/libhull_platform.aarch64-cosmo.a
	cp $(BUILDDIR)/platform_canary_hash $(COSMO_STAGE)/platform_canary_hash.aarch64-cosmo
	cp $(BUILDDIR)/.toolchain-identity $(COSMO_STAGE)/toolchain-identity.aarch64
	@# Both halves must come from one toolchain (mk/toolchain.mk policy).
	@cmp -s $(COSMO_STAGE)/toolchain-identity.x86_64 $(COSMO_STAGE)/toolchain-identity.aarch64 || { \
	  echo "ERROR: platform-cosmo: the x86_64 and aarch64 archives were built by different toolchains"; \
	  cat $(COSMO_STAGE)/toolchain-identity.x86_64 $(COSMO_STAGE)/toolchain-identity.aarch64; exit 1; }
	$(MAKE) clean
	$(call keel-clean,aarch64-unknown-cosmo-cc,aarch64-linux-cosmo-ar)
	mkdir -p $(BUILDDIR)
	mv $(COSMO_STAGE)/toolchain-identity.x86_64 $(BUILDDIR)/.toolchain-identity
	rm -f $(COSMO_STAGE)/toolchain-identity.aarch64
	cp $(COSMO_STAGE)/* $(BUILDDIR)/
	echo "cosmocc" > $(BUILDDIR)/platform_cc
	rm -rf $(COSMO_STAGE)

# (Per-flavor cosmo platform libs removed: pure-compute is a
# build.lua preset on the default composable base, not a pre-built flavor lib.)

# ── wamrc AOT compiler ──────────────────────────────────────────────
#
# Build the WAMR AOT compiler from vendor/wamr/wamr-compiler.
# Requires: cmake, LLVM (brew install llvm on macOS, apt install llvm on Linux).
# Output: build/wamrc
# Override LLVM path: make wamrc WAMRC_CMAKE_FLAGS="-DLLVM_DIR=/path/to/llvm/cmake"

WAMRC_BUILD_DIR := $(BUILDDIR)/wamrc-build

# Configure-only: generate the CMake build tree (incl. CMakeCache.txt, which
# records the resolved C/C++ compiler paths + LLVM) WITHOUT compiling wamrc. The
# Slice-5A artifact CONSUMER runs this to reproduce the producer's toolchain
# identity for cold artifact verification - i.e. verifying BEFORE (and without)
# building wamrc from source (docs/ci_architecture_design.md D.1.3).
wamrc-configure: $(WAMR_PATCH_PREREQ) | $(BUILDDIR)
	@echo "=== Configuring wamrc build tree (no compile) ==="
	@mkdir -p $(WAMRC_BUILD_DIR)
	@cd $(WAMRC_BUILD_DIR) && cmake $(CURDIR)/$(WAMR_DIR)/wamr-compiler \
		-DCMAKE_BUILD_TYPE=Release \
		-DWAMR_BUILD_WITH_CUSTOM_LLVM=1 \
		-DWASM_ENABLE_INSTRUCTION_METERING=1 \
		$(WAMRC_CMAKE_FLAGS) 2>&1 | tail -5

wamrc: wamrc-configure | $(BUILDDIR)
	@echo "=== Building wamrc AOT compiler ==="
	@$(MAKE) -C $(WAMRC_BUILD_DIR) -j$$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4) 2>&1 | tail -3
	@cp $(WAMRC_BUILD_DIR)/wamrc $(BUILDDIR)/wamrc
	@echo "=== wamrc built: $(BUILDDIR)/wamrc ==="

# ── Embedded build assets (distribution builds only) ────────────────
# Build with: make EMBED_PLATFORM=1      (single-arch)
#             make EMBED_PLATFORM=cosmo  (multi-arch cosmo)
# This xxd's the platform .a + templates into build_assets.c
EMBED_PLATFORM ?=
EMBEDDED_TEMPLATES_H := $(BUILDDIR)/embedded_templates.h
EMBEDDED_PLATFORM_H := $(BUILDDIR)/embedded_platform.h

ifeq ($(EMBED_PLATFORM),cosmo)
# Multi-arch cosmo embedding - xxd both archives + metadata table
$(EMBEDDED_PLATFORM_H): $(BUILDDIR)/libhull_platform.x86_64-cosmo.a \
                         $(BUILDDIR)/libhull_platform.aarch64-cosmo.a | $(BUILDDIR)
	@echo "/* Auto-generated multi-arch - do not edit */" > $@
	xxd -i $(BUILDDIR)/libhull_platform.x86_64-cosmo.a | \
		sed 's/build_libhull_platform_x86_64_cosmo_a/hl_platform_x86_64_cosmo/g' | \
		$(XXD_CONST_PIPE) >> $@
	xxd -i $(BUILDDIR)/libhull_platform.aarch64-cosmo.a | \
		sed 's/build_libhull_platform_aarch64_cosmo_a/hl_platform_aarch64_cosmo/g' | \
		$(XXD_CONST_PIPE) >> $@
	@echo "" >> $@
	@echo "static const HlEmbeddedPlatform hl_embedded_platforms[] = {" >> $@
	@echo '    { "x86_64-cosmo", hl_platform_x86_64_cosmo, sizeof(hl_platform_x86_64_cosmo) },' >> $@
	@echo '    { "aarch64-cosmo", hl_platform_aarch64_cosmo, sizeof(hl_platform_aarch64_cosmo) },' >> $@
	@echo "    { NULL, NULL, 0 }" >> $@
	@echo "};" >> $@

$(EMBEDDED_TEMPLATES_H): templates/app_main.c templates/entry.h | $(BUILDDIR)
	@echo "/* Auto-generated - do not edit */" > $@
	@xxd -i templates/app_main.c | sed 's/templates_app_main_c/hl_embedded_app_main_c/g' | $(XXD_CONST_PIPE) >> $@
	@xxd -i templates/entry.h | sed 's/templates_entry_h/hl_embedded_entry_h/g' | $(XXD_CONST_PIPE) >> $@

CFLAGS += -DHL_BUILD_EMBEDDED -DHL_BUILD_EMBEDDED_MULTIARCH
$(BUILD_ASSET_OBJ): $(EMBEDDED_PLATFORM_H) $(EMBEDDED_TEMPLATES_H)

else ifneq ($(EMBED_PLATFORM),)
# Single-arch embedding (existing behavior). The app-build base is the
# sqlite-full platform lib by default; HL_APP_BASE_SQLITELESS=1 swaps
# in the SQLite-less sub-build so produced apps drop SQLite. Either way the hull
# binary itself stays sqlite-full (it links its own objects, not this archive).
# The embedded app-build base: full, or a sub-build with composable subsystems
# dropped per HL_APP_BASE_{SQLITELESS,TLSLESS} (each composed back at hull build).
# The four combinations map to four sub-build libs so a release can drop both.
ifeq ($(HL_APP_BASE_SQLITELESS)$(HL_APP_BASE_TLSLESS),00)
APP_BASE_LIB := $(PLATFORM_LIB)                # full
else ifeq ($(HL_APP_BASE_SQLITELESS)$(HL_APP_BASE_TLSLESS),10)
APP_BASE_LIB := $(SQLITELESS_PLATFORM_LIB)     # SQLite dropped
else ifeq ($(HL_APP_BASE_SQLITELESS)$(HL_APP_BASE_TLSLESS),01)
APP_BASE_LIB := $(TLSLESS_PLATFORM_LIB)        # TLS dropped
else
APP_BASE_LIB := $(SLIM_PLATFORM_LIB)           # both dropped (combined sub-build)
endif
# The xxd symbol carries the archive's basename suffix (_sqliteless/_tlsless/_slim/
# none); rename any of them to the canonical hl_embedded_platform_a.
$(EMBEDDED_PLATFORM_H): $(APP_BASE_LIB) | $(BUILDDIR)
	xxd -i $< | sed 's/build_libhull_platform[a-z_]*_a/hl_embedded_platform_a/g' | $(XXD_CONST_PIPE) > $@

$(EMBEDDED_TEMPLATES_H): templates/app_main.c templates/entry.h | $(BUILDDIR)
	@echo "/* Auto-generated - do not edit */" > $@
	@xxd -i templates/app_main.c | sed 's/templates_app_main_c/hl_embedded_app_main_c/g' | $(XXD_CONST_PIPE) >> $@
	@xxd -i templates/entry.h | sed 's/templates_entry_h/hl_embedded_entry_h/g' | $(XXD_CONST_PIPE) >> $@



# Embed the per-runtime tui bridges too (issue #114). The tui cap core
# stays the single installable feature asset; a full-flavor `--with=tui` app
# composes the cap core (installed/local) + its runtime's bridge (embedded here),
# so `hull feature install tui` still fetches one archive.




CFLAGS += -DHL_BUILD_EMBEDDED -DHL_BUILD_EMBEDDED_RUNTIME -DHL_BUILD_EMBEDDED_HTTP -DHL_BUILD_EMBEDDED_TUI -DHL_BUILD_EMBEDDED_WASM -DHL_BUILD_EMBEDDED_SQLITE_RT -DHL_BUILD_EMBEDDED_IMAGE
$(BUILD_ASSET_OBJ): $(EMBEDDED_PLATFORM_H) $(EMBEDDED_TEMPLATES_H) $(EMBEDDED_RUNTIME_H) $(EMBEDDED_HTTP_H) $(EMBEDDED_TUI_H) $(EMBEDDED_WASM_H) $(EMBEDDED_SQLITE_RT_H) $(EMBEDDED_IMAGE_H)



endif

# Hull binary
#
# The object list is defined once as HULL_LINK_OBJS and referenced by BOTH the
# prerequisite line and the link recipe (it was previously written out verbatim
# in both - the same ~70-token list twice for one target, an easy drift point).
# Order is preserved exactly, so the produced binary is byte-identical. The
# prereq / recipe TAILS legitimately differ (order-only feature-lib prereqs vs
# the -l link flags), so they stay inline. (The larger cross-target sharing with
# PLATFORM_OBJS is deliberately NOT collapsed: the shared vars are interleaved
# with each list's distinct ones, so a shared-core extraction would REORDER the
# link line and risk weak/strong seam resolution - see docs/build_arc_audit.md.)
HULL_LINK_OBJS := $(CAP_OBJS) $(CAP_TOOL_OBJ) $(CAP_TEST_OBJ) $(CMD_OBJS) $(RT_OBJS) $(ALLOC_OBJ) $(ASYNC_OBJ) $(COMPRESS_OBJ) $(MINIZ_OBJ) $(WORKER_DB_OBJ) $(WORKER_WASM_OBJ) $(WORKER_GPU_OBJ) $(MANIFEST_OBJ) $(MODULE_OBJ) $(ASYNC_BACKEND_OBJS) $(NET_BACKEND_OBJS) $(SANDBOX_OBJ) $(SANDBOX_TOOL_OBJ) $(SIG_OBJ) $(RELEASE_OBJ) $(RELEASE_IO_OBJ) $(TOOLS_INSTALL_OBJ) $(PLATFORM_SIG_OBJ) $(EMBEDDED_PLATFORM_SIG_OBJ) $(TEST_RUNNER_OBJ) $(RUNTIME_FACTORY_OBJ) $(STATIC_OBJ) $(MIGRATE_OBJ) $(VFS_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) $(CACHE_DIR_OBJ) $(FS_UTIL_OBJ) $(BLOB_STORE_OBJ) $(CACHE_REGISTRY_OBJ) $(CACERT_OBJ) $(CA_TRUST_OBJ) $(TLS_CLIENT_OBJ) $(TLS_TRANSPORT_OBJ) $(TLS_TRANSPORT_STUB_OBJ) $(CSP_OBJ) $(SH_SEAL_ARENA_OBJ) $(SBOM_OBJ) $(STDLIB_FEATURE_OBJ) $(APP_CONTEXT_OBJ) $(APP_CONTEXT_RT_OBJ) $(AGENT_LIB_OBJ) $(AGENT_API_OBJ) $(TOOL_OBJ) $(BUILD_ASSET_OBJ) $(COMPILER_OBJ) $(COSMOCC_ID_OBJ) $(OBJ_EMIT_OBJ) $(LINKER_SYSTEM_OBJ) $(LINKER_LLD_OBJ) $(LINKER_ZIG_OBJ) $(BUNDLED_OBJS_OBJ) $(MAIN_OBJ) $(SERVE_OBJ) $(ENTRY_OBJ) $(APP_EXTRA_OBJS) $(STDLIB_REGISTRY_O) $(STDLIB_RT_REGISTRY_OBJS) $(STDLIB_TOOLCHAIN_REGISTRY_O) $(RUNTIME_TOOLCHAIN_REGISTRY_O) $(WAMR_OBJS) $(VEND_OBJS) $(MBEDTLS_OBJS) $(SQLITE_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(SH_ARENA_OBJ) $(SH_JSON_OBJ) $(TWEETNACL_OBJ) $(BCRYPT_OBJS) $(STB_OBJ) $(PLEDGE_OBJS)

# The JS source-frontend tooling runtime needs QuickJS -> linked into the hull binary only
# when this build links QuickJS (RUNTIME=js or the default both; NOT a lua-only hull). The
# generation manager rides with it, and HL_FRONTEND_JS enables the tool-VM bridge bindings
# (mod_tool.c stays compilable in a lua-only build; the bindings then report unavailable).
ifneq ($(RUNTIME),lua)
  HULL_LINK_OBJS += $(FRONTEND_JS_SESSION_OBJ) $(FRONTEND_JS_GEN_OBJ) $(STDLIB_JS_CLI_REGISTRY_O)
  CFLAGS += -DHL_FRONTEND_JS
  # Same objects a test binary needs when it links the tool bindings (lua_rt_mod_tool.o's
  # frontend bridge) or the tool-VM teardown (tool.o's hl_js_gen_shutdown). Empty on a
  # lua-only build, where those references are #ifdef'd out. Consumed by mk/tests.mk.
  FRONTEND_JS_LINK_OBJS := $(FRONTEND_JS_SESSION_OBJ) $(FRONTEND_JS_GEN_OBJ) $(STDLIB_JS_CLI_REGISTRY_O)
endif

# The embedded TypeScript declarations (hull types) ride in the hull binary only.
HULL_LINK_OBJS += $(TYPES_REGISTRY_O)
HULL_LINK_OBJS += $(PLUGIN_REGISTRY_O)

$(BUILDDIR)/hull: $(HULL_LINK_OBJS) $(KEEL_LIB) $(TUI_TOOLCHAIN_ARCHIVE) | $(RUNTIME_FEATURE_LIBS)
	$(CC) $(LDFLAGS) -o $@ $(HULL_LINK_OBJS) $(KEEL_LIB) $(TUI_TOOLCHAIN_LDFLAGS) $(WGPU_LIB) $(WGPU_FRAMEWORKS) $(DUCKDB_LIBS) -lm -lpthread

# libhull no-runtime embedding library lives in mk/libhull.mk.
include mk/libhull.mk

# Capability sources
$(BUILDDIR)/cap_%.o: $(SRCDIR)/hull/cap/%.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Command module sources
$(BUILDDIR)/cmd_%.o: $(SRCDIR)/hull/commands/%.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# The toolchain stamp (see "cosmocc toolchain policy" at the top): only the two
# commands that report it include the generated header, and they rebuild when
# it changes. The header is rewritten only when its content differs, so a
# steady build rebuilds nothing.
HL_TOOLCHAIN_STAMP := $(BUILDDIR)/hull_toolchain_stamp.h
HL_TOOLCHAIN_STAMP_LINES := '/* generated by the Makefile (mk/toolchain.mk policy) */' \
    '\#define HL_TOOLCHAIN_STATUS "$(HL_TOOLCHAIN_STATUS_VAL)"' \
    '\#define HL_TOOLCHAIN_ID "$(HL_TOOLCHAIN_ID_VAL)"'
$(BUILDDIR)/cmd_version.o $(BUILDDIR)/cmd_doctor.o: CFLAGS += -DHL_TOOLCHAIN_STAMPED
$(BUILDDIR)/cmd_version.o $(BUILDDIR)/cmd_doctor.o: $(HL_TOOLCHAIN_STAMP)
.PHONY: hl-toolchain-stamp-force check-toolchain-stamp
$(HL_TOOLCHAIN_STAMP): hl-toolchain-stamp-force | $(BUILDDIR)
	@printf '%s\n' $(HL_TOOLCHAIN_STAMP_LINES) > $@.tmp; \
	 if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv -f $@.tmp $@; fi
# Print the stamp this configuration would write, touching nothing (a check-%
# goal is inert for the parse-time purges). tests/toolchain_policy.sh drives it.
check-toolchain-stamp:
	@printf '%s\n' $(HL_TOOLCHAIN_STAMP_LINES)
# A goal that builds nothing but is not inert, so the parse-time toolchain
# identity purge runs: tests/toolchain_policy.sh drives it with its own
# BUILDDIR and KEEL_DIR.
.PHONY: toolchain-identity-probe
toolchain-identity-probe:
	@cat '$(HL_TOOLCHAIN_BUILD_STAMP)'

# Async backend implementations. Future net/ + http_client/
# subdirs will get their own pattern rules alongside this one.
$(BUILDDIR)/async_%.o: $(SRCDIR)/hull/async/%.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Net backend implementations
$(BUILDDIR)/net_%.o: $(SRCDIR)/hull/net/%.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

ifeq ($(HL_ENABLE_WEB_HANDLER),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/web_handler_boot.h
$(BUILDDIR)/web_handler_boot.h: $(SRCDIR)/hull/runtime/js/web_handler.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char web_handler_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(WEB_PERFORMANCE_ENABLED),1)
$(BUILDDIR)/js_mod_time.o: $(BUILDDIR)/web_performance_boot.h
$(BUILDDIR)/web_performance_boot.h: $(SRCDIR)/hull/runtime/js/web_performance.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char web_performance_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(WEB_BASE64_ENABLED),1)
$(BUILDDIR)/js_mod_encoding.o: $(BUILDDIR)/web_base64_boot.h
$(BUILDDIR)/web_base64_boot.h: $(SRCDIR)/hull/runtime/js/web_base64.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char web_base64_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(WEB_CRYPTO_ENABLED),1)
$(BUILDDIR)/js_mod_crypto.o: $(BUILDDIR)/web_crypto_boot.h
$(BUILDDIR)/web_crypto_boot.h: $(SRCDIR)/hull/runtime/js/web_crypto.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char web_crypto_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(WEB_TIMERS_ENABLED),1)
$(BUILDDIR)/js_async.o: $(BUILDDIR)/web_timers_boot.h
$(BUILDDIR)/web_timers_boot.h: $(SRCDIR)/hull/runtime/js/web_timers.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char web_timers_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(FETCH_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/fetch_boot.h
$(BUILDDIR)/fetch_boot.h: $(SRCDIR)/hull/runtime/js/fetch.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char fetch_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
ifeq ($(HL_ENABLE_FETCH_FORM_DATA),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/fetch_form_data_boot.h
$(BUILDDIR)/fetch_form_data_boot.h: $(SRCDIR)/hull/runtime/js/fetch_form_data.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char fetch_form_data_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
endif
ifeq ($(HEADERS_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/headers_boot.h
$(BUILDDIR)/headers_boot.h: $(SRCDIR)/hull/runtime/js/headers.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char headers_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
WEB_BOOT := $(SRCDIR)/hull/runtime/js/web
WEB_PARTS := $(WEB_BOOT)/start.js $(WEB_BOOT)/url_search_params.js $(if $(filter 1,$(URL_ENABLED)),$(WEB_BOOT)/url.js) $(WEB_BOOT)/end.js
ifeq ($(URL_SEARCH_PARAMS_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/web_boot.h
$(BUILDDIR)/web_boot.h: $(WEB_PARTS) $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char web_boot[] = {'; cat $(WEB_PARTS) | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(FORM_DATA_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/form_data_boot.h
$(BUILDDIR)/form_data_boot.h: $(SRCDIR)/hull/runtime/js/form_data.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char form_data_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(EVENT_TARGET_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/event_target_boot.h
$(BUILDDIR)/event_target_boot.h: $(SRCDIR)/hull/runtime/js/event_target.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char event_target_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(STRUCTURED_CLONE_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/structured_clone_boot.h
$(BUILDDIR)/structured_clone_boot.h: $(SRCDIR)/hull/runtime/js/structured_clone.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char structured_clone_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(DOM_EXCEPTION_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/dom_exception_boot.h
$(BUILDDIR)/dom_exception_boot.h: $(SRCDIR)/hull/runtime/js/web/start.js $(SRCDIR)/hull/runtime/js/web/dom_exception.js $(SRCDIR)/hull/runtime/js/web/end.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char dom_exception_boot[] = {'; cat $(SRCDIR)/hull/runtime/js/web/start.js $(SRCDIR)/hull/runtime/js/web/dom_exception.js $(SRCDIR)/hull/runtime/js/web/end.js | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(ABORT_SIGNAL_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/abort_signal_boot.h
$(BUILDDIR)/abort_signal_boot.h: $(SRCDIR)/hull/runtime/js/abort_signal.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char abort_signal_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(READABLE_STREAM_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/readable_stream_boot.h
$(BUILDDIR)/readable_stream_boot.h: $(SRCDIR)/hull/runtime/js/readable_stream.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char readable_stream_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(WRITABLE_STREAM_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/writable_stream_boot.h
$(BUILDDIR)/writable_stream_boot.h: $(SRCDIR)/hull/runtime/js/writable_stream.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char writable_stream_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(QUEUING_STRATEGIES_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/queuing_strategies_boot.h
$(BUILDDIR)/queuing_strategies_boot.h: $(SRCDIR)/hull/runtime/js/queuing_strategies.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char queuing_strategies_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(STREAM_PIPE_TO_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/stream_pipe_to_boot.h
$(BUILDDIR)/stream_pipe_to_boot.h: $(SRCDIR)/hull/runtime/js/stream_pipe_to.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char stream_pipe_to_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(TRANSFORM_STREAM_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/transform_stream_boot.h
$(BUILDDIR)/transform_stream_boot.h: $(SRCDIR)/hull/runtime/js/transform_stream.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char transform_stream_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(BLOB_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/blob_boot.h
$(BUILDDIR)/blob_boot.h: $(SRCDIR)/hull/runtime/js/blob.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char blob_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif
ifeq ($(FILE_ENABLED),1)
$(BUILDDIR)/js_runtime.o: $(BUILDDIR)/file_boot.h
$(BUILDDIR)/file_boot.h: $(SRCDIR)/hull/runtime/js/file.js $(BUILD_CONFIG_FILE) | $(BUILDDIR)
	@{ echo 'static const unsigned char file_boot[] = {'; cat $< | xxd -i; echo ', 0 };'; } > $@
endif

# JS runtime sources
$(BUILDDIR)/js_%.o: $(SRCDIR)/hull/runtime/js/%.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Lua runtime sources
$(BUILDDIR)/lua_rt_%.o: $(SRCDIR)/hull/runtime/lua/%.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Hull allocator
$(ALLOC_OBJ): $(SRCDIR)/hull/utils/alloc.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Hull async glue (runtime-agnostic HlAsyncCtx + callbacks)
$(ASYNC_OBJ): $(SRCDIR)/hull/shared/async.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Hull compression helper
$(COMPRESS_OBJ): $(SRCDIR)/hull/utils/compress.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# miniz (vendored compression library: relaxed warnings via -w, but
# the full probe-based hardening set (stack-protector, FORTIFY,
# fno-plt, trivial-auto-var-init, zero-call-used-regs, BTI/CET) still
# applies so ROP gadgets in miniz's text segment are protected the
# same way first-party Hull TUs are.  Without this, a heap-write
# primitive that lands in miniz's decompression state inherits a
# wide gadget surface.  Baseline (stack-protector + PIE) is gated
# the same way as the main hardening block: skipped under cosmo
# and HULL_DISABLE_HARDENING=1.  FORTIFY adds an extra release-only
# gate so DEBUG builds (ASan/MSan) don't fight with FORTIFY's
# string/mem intercepts.
$(MINIZ_OBJ): $(MINIZ_DIR)/miniz.c | $(BUILDDIR)
	$(CC) -std=c11 $(HL_OPT) -I$(MINIZ_DIR) -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_STDIO \
	    $(VENDOR_HARDEN) \
	    -w $(DEPFLAGS) -c -o $@ $<

# Worker DB (runtime-agnostic per-worker SQLite connections)
$(WORKER_DB_OBJ): $(SRCDIR)/hull/worker_db.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Worker WASM (runtime-agnostic WASM thread pool dispatch)
$(WORKER_WASM_OBJ): $(SRCDIR)/hull/worker_wasm.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) $(WAMR_CFLAGS) -c -o $@ $<

# Worker GPU (runtime-agnostic GPU thread pool dispatch - base-resident,
# like worker_db/worker_wasm; the wgpu backend itself stays feature/HL_ENABLE_GPU).
$(WORKER_GPU_OBJ): $(SRCDIR)/hull/worker_gpu.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Manifest - split into shared helpers + per-runtime extractors (item G).
# Each per-runtime .c compiles to an empty TU when its runtime is disabled,
# so no special -D filtering is needed for the test-binary single-runtime
# variants - those just pull in the relevant {manifest_lua.o, manifest_js.o}
# alongside manifest.o.
$(BUILDDIR)/manifest.o: $(SRCDIR)/hull/manifest.c $(SRCDIR)/hull/manifest_internal.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(BUILDDIR)/manifest_lua.o: $(SRCDIR)/hull/manifest_lua.c $(SRCDIR)/hull/manifest_internal.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(BUILDDIR)/manifest_js.o: $(SRCDIR)/hull/manifest_js.c $(SRCDIR)/hull/manifest_internal.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# manifest_extract_file.o - runtime-neutral helper that spins up a
# transient HlJS to read app.manifest({...}) from a .js entry point.
# Lives outside the manifest_lua/manifest_js split because it ties the
# JS extractor to a file-on-disk + transient-runtime workflow, not the
# pre-existing "runtime is already running" extractor flow. Since #427 it
# also owns the PARENT side of the isolated-child extraction, so it pulls in
# cap/tool.h (spawn) and release_io.h (self-path).
$(BUILDDIR)/manifest_extract_file.o: $(SRCDIR)/hull/manifest_extract_file.c $(INCDIR)/hull/manifest_extract_file.h $(INCDIR)/hull/cap/tool.h $(INCDIR)/hull/release_io.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Module registry - canonical sorted table of first-party modules
$(MODULE_REGISTRY_OBJ): $(SRCDIR)/hull/module_registry.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Module resolver - validates manifest.modules into a frozen set
$(MODULE_RESOLVER_OBJ): $(SRCDIR)/hull/module_resolver.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# cap/test.c (shared dispatch - no runtime deps, used by both runtimes)
$(BUILDDIR)/cap_test_dispatch.o: $(SRCDIR)/hull/cap/test.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Sandbox (pledge/unveil enforcement)
$(SANDBOX_OBJ): $(SRCDIR)/hull/sandbox.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(SANDBOX_TOOL_OBJ): $(SRCDIR)/hull/sandbox_tool.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(EMBED_OBJ): $(SRCDIR)/hull/embed.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Signature verification
$(SIG_OBJ): $(SRCDIR)/hull/signature.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Release artifact signing / verification
$(RELEASE_OBJ): $(SRCDIR)/hull/release.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Shared HTTPS/manifest/atomic-install helpers (hull update + hull tools
# install) plus the always-needed offline release helpers (verify-self +
# platform-sig verifier). The HTTPS half is #ifdef'd inside the TU; the
# object is always built.
$(BUILDDIR)/release_io.o: $(SRCDIR)/hull/release_io.c $(INCDIR)/hull/release_io.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Tool registry + on-disk install / lookup helpers
# (TOOLS_INSTALL_OBJ var defined earlier so PLATFORM_OBJS sees it.)
$(TOOLS_INSTALL_OBJ): $(SRCDIR)/hull/tools_install.c $(INCDIR)/hull/tools_install.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Platform manifest builder + signer + verifier + per-arch extractor.
# Var defined earlier (near TOOLS_INSTALL_OBJ) so PLATFORM_OBJS sees it.
$(PLATFORM_SIG_OBJ): $(SRCDIR)/hull/platform_sig.c $(INCDIR)/hull/platform_sig.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Embedded platform-sig accessor. CI's sign-platform-manifest job
# generates the real header before this rule runs; locally we generate
# a placeholder so the build doesn't fail. The placeholder defines
# zero-length arrays + matching length vars; the accessor's
# `len == 0` check (via the absent HL_EMBED_PLATFORM_SIG macro) is
# what actually short-circuits - the symbols just have to compile.
#
# Note the lack of a SOURCE prereq - make never RErefreshes the
# placeholder. Once generated, the file stays. CI overwrites it
# wholesale BEFORE invoking make, so the placeholder is bypassed
# in release builds.
$(EMBEDDED_PLATFORM_SIG_H): | $(BUILDDIR)
	@if [ -f $@ ]; then \
	    echo "embedded_platform_sig: keeping existing $@ ($$(wc -c < $@) bytes)"; \
	else \
	    echo "embedded_platform_sig: generating placeholder $@"; \
	    printf '%s\n' \
	        '/* Auto-generated placeholder. CI overwrites this with the' \
	        ' * signed manifest+sig from sign-platform-manifest. The' \
	        ' * symbols exist so embedded_platform_sig.c compiles; the' \
	        ' * absent HL_EMBED_PLATFORM_SIG macro makes the accessor' \
	        ' * return -1 (no embedded blob present). */' \
	        'unsigned char hl_embedded_platform_sig_manifest[1] = { 0 };' \
	        'unsigned int  hl_embedded_platform_sig_manifest_len = 0;' \
	        'unsigned char hl_embedded_platform_sig_signature[1] = { 0 };' \
	        'unsigned int  hl_embedded_platform_sig_signature_len = 0;' \
	        > $@; \
	fi

$(EMBEDDED_PLATFORM_SIG_OBJ): $(SRCDIR)/hull/embedded_platform_sig.c $(INCDIR)/hull/embedded_platform_sig.h $(EMBEDDED_PLATFORM_SIG_H) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Shared test runner (commands/test.c + agent_lib::test)
$(TEST_RUNNER_OBJ): $(SRCDIR)/hull/test_runner.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Runtime factory registry (table-driven runtime selection - item K)
$(RUNTIME_FACTORY_OBJ): $(SRCDIR)/hull/runtime/factory.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Explicit empty default for the runtime-factory seam (see the var block above).
$(RUNTIME_FACTORY_NONE_OBJ): $(SRCDIR)/hull/runtime/factory_none.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Shared helpers for every runtime cache (Lua + JS, bytecode + template)
$(RUNTIME_CACHE_COMMON_OBJ): $(SRCDIR)/hull/runtime/cache_common.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Static file serving middleware
$(STATIC_OBJ): $(SRCDIR)/hull/static.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Migration runner
$(MIGRATE_OBJ): $(SRCDIR)/hull/migrate.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Virtual filesystem (sorted entry lookup)
$(VFS_OBJ): $(SRCDIR)/hull/vfs.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Composable seam for runtime-owned stdlib VFS entries (weak hook + the
# base-union-features platform-VFS init). Runtime-agnostic; base-resident.
$(STDLIB_FEATURE_OBJ): $(SRCDIR)/hull/stdlib_feature.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Shared path-normalize helper (used by both runtimes' module loaders)
$(PATH_NORM_OBJ): $(SRCDIR)/hull/utils/path_normalize.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(THREAD_AFFINITY_OBJ): $(SRCDIR)/hull/shared/thread_affinity.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(LOG_LOCK_OBJ): $(SRCDIR)/hull/shared/log_lock.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# $HOME/.hull/cache/ resolver shared by every runtime cache consumer.
$(CACHE_DIR_OBJ): $(SRCDIR)/hull/shared/cache_dir.c $(INCDIR)/hull/shared/cache_dir.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Shared directory-creation helpers (hl_ensure_dir / hl_mkdir_p).
$(FS_UTIL_OBJ): $(SRCDIR)/hull/shared/fs_util.c $(INCDIR)/hull/shared/fs_util.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Low-level CAS shared by cap/blob.c and the runtime caches.
$(BLOB_STORE_OBJ): $(SRCDIR)/hull/shared/blob_store.c $(INCDIR)/hull/shared/blob_store.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Cache kind registry - used by `hull cache list|prune|clear`.
$(CACHE_REGISTRY_OBJ): $(SRCDIR)/hull/shared/cache_registry.c $(INCDIR)/hull/shared/cache_registry.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Blocking TLS client helper (needs Keel headers; only built when HL_LINK_TLS).
$(BUILDDIR)/tls_client.o: $(SRCDIR)/hull/shared/tls_client.c $(INCDIR)/hull/shared/tls_client.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(BUILDDIR)/tls_transport.o: $(SRCDIR)/hull/shared/tls_transport.c $(INCDIR)/hull/tls_transport.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(BUILDDIR)/tls_transport_stub.o: $(SRCDIR)/hull/tls_transport_stub.c $(INCDIR)/hull/tls_transport.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# App context (shared init for agent, test, MCP)
$(APP_CONTEXT_OBJ): $(SRCDIR)/hull/app_context.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<
# Toolchain-only runtime-typed accessors (hl_app_context_lua/js/is_lua);
# force-loaded into hull, kept out of the produced-app runtime path.
$(APP_CONTEXT_RT_OBJ): $(SRCDIR)/hull/app_context_runtime.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Agent library (shared by CLI, MCP, HTTP endpoints) - one .o per
# operation, plus agent_helpers.o for write_error/open_app_db.
# Source files live under src/hull/agent/ since roadmap item I step 3.
$(BUILDDIR)/agent_%.o: $(SRCDIR)/hull/agent/%.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Agent API (diagnostic HTTP endpoints)
$(AGENT_API_OBJ): $(SRCDIR)/hull/agent_api.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Tool mode (keygen, build, verify, etc.)
$(BUILDDIR)/tool.o: $(SRCDIR)/hull/tool.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Tool orchestration - cross-layer bindings spliced onto the `tool`
# global after the runtime/lua thin-binding layer installs the base
# table. Lives at src/hull/ (not runtime/lua/) so commands/, dev_state,
# agent_lib, migrate, and module_* aren't pulled into runtime/ headers.
$(BUILDDIR)/tool_orchestration.o: $(SRCDIR)/hull/tool_orchestration.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Build assets (embedded platform lib - stub unless HL_BUILD_EMBEDDED=1).
$(BUILD_ASSET_OBJ): $(SRCDIR)/hull/build_assets.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Build assets stub (no-op stubs for platform archive - satisfies cap_tool.o refs)
$(BUILD_ASSET_STUB_OBJ): $(SRCDIR)/hull/build_assets_stub.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# SBOM (Software Bill of Materials - self-describing vendored-deps table).
# Read-only data exporter. Orthogonal to the rest of the runtime:
# depends only on cacert.h (for embedded-blob SHA-256) and mbedTLS.
$(BUILDDIR)/sbom.o: $(SRCDIR)/hull/sbom.c $(INCDIR)/hull/sbom.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Main (hull_main dispatcher - small; no Keel dependency)
$(BUILDDIR)/main.o: $(SRCDIR)/hull/main.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(CA_TRUST_OBJ): $(SRCDIR)/hull/ca_trust.c $(INCDIR)/hull/ca_trust.h $(INCDIR)/hull/cacert.h $(INCDIR)/hull/tls_transport.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Serve (full app lifecycle - orchestrates Keel server + runtime)
$(BUILDDIR)/serve.o: $(SRCDIR)/hull/serve.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<
# Slim produced-app entry (hl_app_run -> hull_serve); no hull CLI dispatch.
$(APP_RUNNER_OBJ): $(SRCDIR)/hull/app_runner.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Weak no-op defaults for the per-runtime web bindings (issue #114).
$(HTTP_WEAKSTUB_OBJ): $(SRCDIR)/hull/http_weakstub.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(WASM_WEAKSTUB_OBJ): $(SRCDIR)/hull/wasm_weakstub.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(IMAGE_WEAKSTUB_OBJ): $(SRCDIR)/hull/image_weakstub.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Serve-cli (CLI counterpart, used when HL_ENABLE_HTTP_SERVER=0)
$(BUILDDIR)/serve_cli.o: $(SRCDIR)/hull/serve_cli.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Entry (thin main → hull_main trampoline - NOT in platform .a)
$(ENTRY_OBJ): $(SRCDIR)/hull/entry.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# CA bundle accessor (always compiled - empty when HL_EMBED_CA_BUNDLE=0)
ifeq ($(HL_EMBED_CA_BUNDLE),1)
$(CACERT_OBJ): $(SRCDIR)/hull/cacert.c $(INCDIR)/hull/cacert.h $(EMBEDDED_CACERT_H) | $(BUILDDIR)
else
$(CACERT_OBJ): $(SRCDIR)/hull/cacert.c $(INCDIR)/hull/cacert.h | $(BUILDDIR)
endif
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Sealed-arena vendored utility - Hull-local compile so sanitizer
# builds get an instrumented copy.  Source at vendor/sh_seal_arena/
# (Hull's own copy, extracted from Keel v2.7.1; Keel v3 dropped it).
$(SH_SEAL_ARENA_OBJ): $(VENDDIR)/sh_seal_arena/sh_seal_arena.c $(VENDDIR)/sh_seal_arena/sh_seal_arena.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Content-Security-Policy preset registry.
$(CSP_OBJ): $(SRCDIR)/hull/utils/csp.c $(INCDIR)/hull/utils/csp.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# Host allowlist matcher (glob + CIDR), shared by db / http / smtp.
$(HOST_MATCH_OBJ): $(SRCDIR)/hull/utils/host_match.c $(INCDIR)/hull/host_match.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(HEX_OBJ): $(SRCDIR)/hull/utils/hex.c $(SRCDIR)/hull/utils/hex.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(BASE64_OBJ): $(SRCDIR)/hull/utils/base64.c $(SRCDIR)/hull/utils/base64.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(HOST_OBJ): $(SRCDIR)/hull/shared/host.c $(INCDIR)/hull/shared/host.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(CLI_LOG_OBJ): $(SRCDIR)/hull/shared/cli_log.c $(INCDIR)/hull/shared/cli_log.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(ERRNO_NAME_OBJ): $(SRCDIR)/hull/shared/errno_name.c $(INCDIR)/hull/shared/errno_name.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(MAIN_SIGNAL_OBJ): $(SRCDIR)/hull/shared/main_signal.c $(INCDIR)/hull/shared/main_signal.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(STATE_DIR_OBJ): $(SRCDIR)/hull/shared/state_dir.c $(INCDIR)/hull/shared/state_dir.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<
$(SECRET_ENV_OBJ): $(SRCDIR)/hull/shared/secret_env.c $(INCDIR)/hull/shared/secret_env.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(HTTP_UNIX_OBJ): $(SRCDIR)/hull/shared/http_unix.c $(INCDIR)/hull/shared/http_unix.h $(INCDIR)/hull/shared/unix_path.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(UNIX_PATH_OBJ): $(SRCDIR)/hull/shared/unix_path.c $(INCDIR)/hull/shared/unix_path.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(CHILD_CHANNEL_OBJ): $(SRCDIR)/hull/shared/child_channel.c $(INCDIR)/hull/shared/child_channel.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(PLAIN_VALUE_OBJ): $(SRCDIR)/hull/shared/plain_value.c $(INCDIR)/hull/shared/plain_value.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(BUILD_PLUGIN_OBJ): $(SRCDIR)/hull/shared/build_plugin.c $(INCDIR)/hull/shared/build_plugin.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(DEV_LAST_ERROR_OBJ): $(SRCDIR)/hull/shared/dev_last_error.c $(INCDIR)/hull/shared/dev_session.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(APP_ENTRY_OBJ): $(SRCDIR)/hull/shared/app_entry.c $(INCDIR)/hull/shared/app_entry.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(POSTURE_OBJ): $(SRCDIR)/hull/shared/posture.c $(INCDIR)/hull/posture.h $(INCDIR)/hull/cap/crypto.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(POSTURE_DEFS) $(INCLUDES) -c -o $@ $<

$(TYPE_CHECK_OBJ): $(SRCDIR)/hull/shared/type_check.c $(INCDIR)/hull/shared/type_check.h $(INCDIR)/hull/shared/host.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(STDIN_SECRET_OBJ): $(SRCDIR)/hull/shared/stdin_secret.c $(INCDIR)/hull/shared/stdin_secret.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(BUILDDIR)/cosmo_tls_flags.o: $(SRCDIR)/hull/shared/cosmo_tls_flags.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(GENERATION_OBJ): $(SRCDIR)/hull/shared/generation.c $(INCDIR)/hull/shared/generation.h $(INCDIR)/hull/vfs.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

# QuickJS sources (relaxed warnings)
$(BUILDDIR)/qjs_%.o: $(QJS_DIR)/%.c | $(BUILDDIR)
	$(CC) $(QJS_CFLAGS) -I$(QJS_DIR) -c -o $@ $<

# Lua sources (relaxed warnings)
$(BUILDDIR)/lua_%.o: $(LUA_DIR)/%.c | $(BUILDDIR)
	$(CC) $(LUA_CFLAGS) -I$(LUA_DIR) -c -o $@ $<

# SQLite amalgamation (vendored, relaxed warnings)
$(SQLITE_OBJ): $(SQLITE_DIR)/sqlite3.c | $(BUILDDIR)
	$(CC) $(SQLITE_CFLAGS) -I$(SQLITE_DIR) -c -o $@ $<

# rxi/log.c (vendored, relaxed warnings)
$(LOG_OBJ): $(LOG_DIR)/log.c | $(BUILDDIR)
	$(CC) $(LOG_CFLAGS) -I$(LOG_DIR) -c -o $@ $<

# sh_arena (vendored, relaxed warnings)
$(SH_ARENA_OBJ): $(SH_ARENA_DIR)/sh_arena.c | $(BUILDDIR)
	$(CC) $(SH_ARENA_CFLAGS) -I$(SH_ARENA_DIR) -c -o $@ $<

# sh_json (vendored, relaxed warnings)
$(SH_JSON_OBJ): $(SH_JSON_DIR)/sh_json.c | $(BUILDDIR)
	$(CC) $(SH_JSON_CFLAGS) -I$(SH_JSON_DIR) -I$(SH_ARENA_DIR) -c -o $@ $<

# TweetNaCl (vendored, relaxed warnings)
$(TWEETNACL_OBJ): $(TWEETNACL_DIR)/tweetnacl.c | $(BUILDDIR)
	$(CC) $(TWEETNACL_CFLAGS) -I$(TWEETNACL_DIR) -c -o $@ $<

$(BUILDDIR)/bcrypt_pbkdf.o: $(BCRYPT_DIR)/bcrypt_pbkdf.c | $(BUILDDIR)
	$(CC) $(BCRYPT_CFLAGS) $(DEPFLAGS) -c -o $@ $<

$(BUILDDIR)/blowfish.o: $(BCRYPT_DIR)/blowfish.c | $(BUILDDIR)
	$(CC) $(BCRYPT_CFLAGS) $(DEPFLAGS) -c -o $@ $<

# jart/pledge polyfill (vendored, Linux only, relaxed warnings)

# WAMR (vendored, relaxed warnings)
# Flatten vendor/wamr/core/iwasm/... → build/wamr_core_iwasm_...
ifeq ($(HL_ENABLE_WASM),1)
$(BUILDDIR)/wamr_%.o: $(WAMR_DIR)/%.c | $(BUILDDIR)
	@mkdir -p $(dir $@)
	$(CC) $(WAMR_CFLAGS) -c -o $@ $<
# On cosmo, the invoker is preprocessed by the driver (-E) and assembled by
# calling <arch>-linux-cosmo-as directly. Upstream: jart/cosmopolitan#1560. With
# cosmocc 5.0.0 and 5.1.0 on Windows, an x86_64 assembly file compiled through
# the driver goes through tlscc and writes no valid object, exiting with an
# arbitrary nonzero status and no message (0/10 under MSYS2; from PowerShell
# tlscc wrote the object but returned a nonsense status). gcc without tlscc, -E,
# and `as` run directly work. The flags are what the drivers pass. The stubs read
# no TLS through %fs / %gs, so skipping tlscc loses no rewrite.
# Scope: every cosmo build (both arches; aarch64 is not affected, and the direct
# route is the same work). Remove when a cosmocc release (as the Makefile pins
# it) passes #1560's repro on Windows - valid objects and exit 0 for
# `x86_64-unknown-cosmo-cc -c t.s` and `-c t.S`, under MSYS2 and PowerShell -
# and the Windows source build passes compiling this stub through the driver.
COSMO_AS_FLAGS_x86_64  := --64
COSMO_AS_FLAGS_aarch64 := -EL -mabi=lp64
# cosmo_invoke ARCH SRC OBJ
define cosmo_invoke
	$(1)-unknown-cosmo-cc $(WAMR_CFLAGS) $(WAMR_INVOKE_FLAGS) -MT $(3) -E -o $(basename $(3)).i $(2)
	$(1)-linux-cosmo-as $(COSMO_AS_FLAGS_$(1)) -o $(3) $(basename $(3)).i
endef
WAMR_COSMO_ARCH := $(patsubst %-unknown-cosmo-cc,%,$(filter %-unknown-cosmo-cc,$(notdir $(CC))))
$(WAMR_INVOKE_OBJ): $(WAMR_INVOKE_SRC) | $(BUILDDIR)
ifeq ($(notdir $(CC)),cosmocc)
	$(call cosmo_invoke,x86_64,$<,$@)
	@mkdir -p $(BUILDDIR)/.aarch64
	$(call cosmo_invoke,aarch64,$(WAMR_INVOKE_SRC_ARM64),$(WAMR_INVOKE_OBJ_ARM64))
else ifneq ($(WAMR_COSMO_ARCH),)
	$(call cosmo_invoke,$(WAMR_COSMO_ARCH),$<,$@)
else
	$(CC) $(WAMR_CFLAGS) $(WAMR_INVOKE_FLAGS) -c -o $@ $<
endif
endif

$(BUILDDIR):
	mkdir -p $(BUILDDIR)

# ── Debug build ─────────────────────────────────────────────────────

# On macOS, first prove CC's ASan runtime can start a process: Apple clang 17
# on macOS 26 deadlocks in ASan's own init, so every test binary would hang
# before main (scripts/check_asan_runtime.sh names the fix).
debug:
ifeq ($(UNAME_S),Darwin)
	@sh scripts/check_asan_runtime.sh "$(CC)"
endif
	$(MAKE) clean
	$(MAKE) DEBUG=1 all
	@echo 'DEBUG := 1' > $(SANITIZER_STAMP)
	@echo "note: objects are ASan-instrumented; a bare 'make test' now inherits DEBUG."

# Unit tests / MSan / fuzzing / e2e live in mk/tests.mk.
include mk/tests.mk
# The JS-mode frontend snapshot tools (the TypeScript work's JS non-regression gate).
include mk/js_frontend_dump.mk
# ── Self-build (hull builds a runnable app binary) ──────────────────
#
# A produced binary is a slim app-runner (hl_app_run -> hull_serve), NOT the
# hull CLI: it runs its own embedded app and has no subcommand dispatcher. So
# the old "hull2 keygen / hull2 builds hull3" chain no longer applies (hull2 is
# just the built app). This target instead proves the build pipeline end to
# end: `hull build` an app.main fixture, then RUN it and require exit 0 - i.e.
# the composed single-runtime binary actually boots (this is what catches an
# "app context init failed" at runtime). Byte-level determinism is covered by
# the separate reproducibility target below.

self-build: $(BUILDDIR)/hull platform $(RUNTIME_FEATURE_LIBS)
	@echo "=== Self-build: hull builds a runnable app binary ==="
	@# --no-verify-platform: this hull is built without EMBED_PLATFORM=1
	@# (the dev/CI default) so it has no embedded signed manifest and
	@# can't satisfy the v0.1.3 platform-sig cross-check. Self-build is
	@# verifying the build pipeline itself, not the trust chain.
	@TMPDIR=$$(mktemp -d) && \
	$(BUILDDIR)/hull build --no-verify-platform -o "$$TMPDIR/app" tests/fixtures/selfbuild_app && \
	"$$TMPDIR/app" && \
	echo "PASS: hull build produced a runnable app-runner (exit 0)" && \
	rm -rf "$$TMPDIR" || \
	(echo "FAIL: self-build" && rm -rf "$$TMPDIR" && exit 1)

# ── Reproducibility check (byte-identical builds) ───────────────────
# Tests the MANIFESTO claim "same source + same hull version = same binary"
# by having hull build the same fixture twice and verifying the outputs
# are byte-identical. This is a stronger property than self-build:
# self-build proves hull can bootstrap, this proves `hull build` is
# deterministic for any given input.
#
# Methodology note: both builds use the SAME output path. macOS ld64
# hashes the output path into LC_UUID; building to different paths
# yields different UUIDs even with identical content. Building to the
# same path, then copying aside, isolates the question we actually care
# about: "is the link output deterministic for fixed inputs?" Same trick
# works on Linux (it's a no-op there since GNU ld doesn't path-hash).
#
# Forces `--compiler=system` so the test exercises the gcc/clang
# backend's `sys_compile`, which passes `-ffile-prefix-map=<srcdir>=.`
# to strip the per-build random tempdir from the .o file's embedded
# source-name.
reproducible-check: $(BUILDDIR)/hull platform
	@echo '=== Reproducibility: byte-identical hull build outputs ==='
	@TMPDIR=$$(mktemp -d) && \
	OUT="$$TMPDIR/app" && \
	$(BUILDDIR)/hull build --compiler=system --no-verify-platform -o "$$OUT" tests/fixtures/null_app && \
	cp "$$OUT" "$$TMPDIR/snap1" && \
	$(BUILDDIR)/hull build --compiler=system --no-verify-platform -o "$$OUT" tests/fixtures/null_app && \
	cp "$$OUT" "$$TMPDIR/snap2" && \
	if cmp -s "$$TMPDIR/snap1" "$$TMPDIR/snap2"; then \
		echo "PASS: builds are byte-identical ($$(wc -c < "$$TMPDIR/snap1") bytes)"; \
		rm -rf "$$TMPDIR"; \
	else \
		echo "FAIL: builds differ"; \
		ls -l "$$TMPDIR/snap1" "$$TMPDIR/snap2"; \
		shasum -a 256 "$$TMPDIR/snap1" "$$TMPDIR/snap2" 2>/dev/null || true; \
		rm -rf "$$TMPDIR"; \
		exit 1; \
	fi

# ── Full check (sanitized build + test + e2e) ───────────────────────

check:
	$(MAKE) clean
	$(MAKE) DEBUG=1 all test e2e

# ── Static analysis ─────────────────────────────────────────────────

analyze:
	$(MAKE) clean
	$(MAKE) $(VEND_OBJS) $(MBEDTLS_OBJS) $(MINIZ_OBJ) $(SQLITE_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(SH_ARENA_OBJ) $(SH_JSON_OBJ) $(TWEETNACL_OBJ) $(BCRYPT_OBJS) $(STB_OBJ) $(PLEDGE_OBJS) $(WAMR_OBJS) $(KEEL_LIB)
	scan-build --status-bugs -disable-checker alpha.unix.Stream $(MAKE) $(CAP_OBJS) $(CAP_TEST_OBJ) $(CMD_OBJS) $(RT_OBJS) $(MAIN_OBJ) $(BUILDDIR)/hull

cppcheck:
	cppcheck --enable=all --inline-suppr \
		--suppress=missingIncludeSystem \
		--suppress=missingInclude \
		--suppress=unusedFunction \
		--suppress=checkersReport \
		--suppress=toomanyconfigs \
		--suppress=normalCheckLevelMaxBranches \
		--suppress=checkLevelNormal \
		--suppress=constParameterCallback \
		--suppress=constParameterPointer \
		--suppress=constVariablePointer \
		--suppress=staticFunction \
		--suppress=uninitvar:$(SRCDIR)/hull/runtime/lua/bindings.c \
		--suppress=unusedLabelConfiguration:$(SRCDIR)/hull/main.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/agent/*.c \
		--suppress=knownArgument:$(SRCDIR)/hull/agent/overview.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/commands/tools.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/commands/doctor.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/cap/valkey.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/cap/wasm.c \
		--suppress=unusedStructMember:$(SRCDIR)/hull/agent/*.c \
		--suppress=unusedVariable:$(SRCDIR)/hull/agent/*.c \
		--suppress=unusedStructMember:$(SRCDIR)/hull/app_context.c \
		--suppress=unusedVariable:$(SRCDIR)/hull/app_context.c \
		--suppress=variableScope:$(SRCDIR)/hull/cap/wasm.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/runtime/js/mod_http_client.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/runtime/js/mod_compute.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/runtime/js/mod_gpu.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/runtime/js/async.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/runtime/js/runtime.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/runtime/lua/runtime.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/runtime/lua/mod_http_client.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/runtime/lua/mod_gpu.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/runtime/js/mod_app.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/runtime/lua/mod_app.c \
		--suppress=knownConditionTrueFalse:$(SRCDIR)/hull/cap/crypto.c \
		--suppress=variableScope:$(SRCDIR)/hull/cap/test.c \
		--suppress=variableScope:$(SRCDIR)/hull/runtime/js/mod_app.c \
		--suppress=variableScope:$(SRCDIR)/hull/runtime/js/mod_test.c \
		--suppress=unmatchedSuppression \
		--suppress='*:$(QJS_DIR)/*' \
		--suppress='*:$(LUA_DIR)/*' \
		--suppress='*:$(SQLITE_DIR)/*' \
		--suppress='*:$(LOG_DIR)/*' \
		--error-exitcode=1 \
		-DHL_QJS_VERSION=\"$(QJS_VERSION)\" \
		-I$(INCDIR) -I$(QJS_DIR) -I$(LUA_DIR) -I$(SQLITE_DIR) $(HL_KEEL_ALLOC_CFLAGS) -I$(KEEL_INC) \
		$(SRCDIR)/hull/main.c $(SRCDIR)/hull/utils/alloc.c $(SRCDIR)/hull/static.c $(SRCDIR)/hull/app_context.c $(SRCDIR)/hull/agent/*.c $(SRCDIR)/hull/agent_api.c $(SRCDIR)/hull/cap/*.c \
		$(SRCDIR)/hull/commands/*.c \
		$(SRCDIR)/hull/runtime/js/*.c $(SRCDIR)/hull/runtime/lua/*.c 2>&1

# ── Benchmark ──────────────────────────────────────────────────────

bench: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh bench/bench.sh

bench-template: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh bench/bench_template.sh

BENCH_WASM_SRCS := bench/wasm/bench_wasm.c \
	bench/wasm/workloads/compute_hash_native.c \
	bench/wasm/workloads/mem_histogram_native.c \
	bench/wasm/workloads/simd_dot_product_native.c \
	bench/wasm/workloads/simd_matmul_native.c

$(BUILDDIR)/bench_wasm: $(BENCH_WASM_SRCS) $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ibench/wasm/workloads -o $@ \
		$(BENCH_WASM_SRCS) $(TEST_COMMON_LIBS)

# AOT for the bench, compiled the way `hull build` compiles compute modules
# (stdlib/cli/lua/hull/build.lua AOT_WAMRC_FLAGS: shared heap, software bounds
# and stack-bounds checks) with Hull's patched wamrc - the runtime refuses any
# other AOT, so anything else would never be measured. wamrc: the build tree's,
# else `hull tools install wamrc`'s, else PATH. No wamrc: no AOT, the bench runs
# interpreter-only and says so (BENCH_REQUIRE_AOT=1 makes that a failure). An
# output is written under a temporary name and renamed only once wamrc succeeds.
BENCH_AOT_DIR      := $(BUILDDIR)/bench_aot
BENCH_AOT_ARCH     := $(if $(filter x86_64 amd64,$(shell uname -m 2>/dev/null)),x86_64,aarch64)
# x86-64: wamrc's SIMD check fails without an explicit CPU, as for the test
# suite's AOT fixtures (WAMRC_TEST_CPU); the SIMD workloads need it.
BENCH_AOT_TARGET   := $(if $(filter x86_64,$(BENCH_AOT_ARCH)),--target=x86_64 --cpu=x86-64-v2,--target=$(BENCH_AOT_ARCH))
BENCH_AOT_MODULES  := compute_hash mem_histogram simd_dot_product simd_dot_product_simd \
                      simd_matmul simd_matmul_simd
bench-wasm-aot:
	@mkdir -p $(BENCH_AOT_DIR)
	@w=""; for c in $(BUILDDIR)/wamrc $(BUILDDIR)/wamrc-build/wamrc "$$HOME/.hull/tools/wamrc" "$$(command -v wamrc 2>/dev/null)"; do \
	    if [ -n "$$c" ] && [ -x "$$c" ]; then w="$$c"; break; fi; done; \
	if [ -z "$$w" ]; then echo "bench-wasm: no wamrc (make wamrc, or hull tools install wamrc): interpreter only"; exit 0; fi; \
	echo "bench-wasm: AOT with $$w"; \
	for m in $(BENCH_AOT_MODULES); do \
	    src=bench/wasm/workloads/$$m.wasm; out=$(BENCH_AOT_DIR)/$$m.aot.$(BENCH_AOT_ARCH); \
	    [ -f "$$src" ] || continue; \
	    [ "$$out" -nt "$$src" ] && [ "$$out" -nt "$$w" ] && continue; \
	    "$$w" $(BENCH_AOT_TARGET) --enable-shared-heap --bounds-checks=1 --stack-bounds-checks=1 \
	        -o "$$out.part" "$$src" >/dev/null || { echo "bench-wasm: wamrc failed on $$m"; exit 1; }; \
	    mv "$$out.part" "$$out"; \
	done

bench-wasm: $(BUILDDIR)/bench_wasm bench-wasm-aot
	BENCH_AOT_DIR=$(BENCH_AOT_DIR) $(BUILDDIR)/bench_wasm

# Mapped-span performance benchmark (#337 follow-up): host-mmap'd file window read
# by a wasm32 guest via a HullSpan, vs native mmap + copy-once + chunked-copy.
# Two embedded guests: the committed .wasm (interpreter fallback -- lets the wasm
# impls + the correctness gate run WITHOUT wamrc, e.g. locally) and the wamrc-built
# .aot (preferred at runtime; the perf comparand). The AOT is emitted WITH
# --enable-shared-heap (a mapped span IS a shared heap and IS attached for the
# call) via the generic wamrc-AOT-to-header emitter GEN_MEM64_AOT (the guest is
# wasm32, not Memory64, but the emitter only runs wamrc + xxd). Empty AOT fixture
# when wamrc is absent => the bench runs under the interpreter and reports
# engine=interp; the CI job builds wamrc and asserts engine=aot (must-not-skip).
$(BUILDDIR)/gen_bench_span_aot.h: bench/wasm/bench_span_guest.wasm | $(BUILDDIR)
	$(call GEN_MEM64_AOT,$@,bench_span_aot,--enable-shared-heap)

# Committed guest .wasm embedded as a C array (interpreter fallback, always present).
$(BUILDDIR)/gen_bench_span_wasm.h: bench/wasm/bench_span_guest.wasm | $(BUILDDIR)
	@(cd $(dir $<) && xxd -i $(notdir $<)) \
	  | sed -E 's/unsigned char.*\[\]/static const unsigned char bench_span_wasm[]/; s/unsigned int.*_len/static const unsigned int bench_span_wasm_len/' > $@
	@echo "  [bench-span] embedded interpreter-fallback guest .wasm"

# Bench-private cap_wasm object: the ONLY object compiled with the host-call
# counter (production's shared build/cap_wasm.o stays counter-free -- zero cost).
$(BUILDDIR)/bench_cap_wasm.o: $(SRCDIR)/hull/cap/wasm.c | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_WASM_HOST_CALL_COUNTER $(INCLUDES) -c -o $@ $<

# Link the bench against the counter-instrumented cap_wasm, not the shared one.
BENCH_SPAN_LIBS := $(filter-out $(BUILDDIR)/cap_wasm.o,$(TEST_COMMON_LIBS)) $(BUILDDIR)/bench_cap_wasm.o
BENCH_SPAN_DEPS := $(filter-out $(BUILDDIR)/cap_wasm.o,$(TEST_COMMON_DEPS)) $(BUILDDIR)/bench_cap_wasm.o

$(BUILDDIR)/bench_mapped_span: bench/wasm/bench_mapped_span.c $(BENCH_SPAN_DEPS) $(BUILDDIR)/gen_bench_span_aot.h $(BUILDDIR)/gen_bench_span_wasm.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_WASM_HOST_CALL_COUNTER $(INCLUDES) -I$(VENDDIR) -Ibench/wasm -Itemplates -I$(BUILDDIR) -o $@ \
		bench/wasm/bench_mapped_span.c $(BENCH_SPAN_LIBS)

bench-mapped-span: $(BUILDDIR)/bench_mapped_span
	$(BUILDDIR)/bench_mapped_span

# Blob storage R/W throughput benchmark (cap-layer; bypasses bindings)
$(BUILDDIR)/bench_blob: bench/blob/bench_blob.c $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ \
		bench/blob/bench_blob.c $(TEST_COMMON_LIBS)

bench-blob: $(BUILDDIR)/bench_blob
	$(BUILDDIR)/bench_blob

# Lua bytecode cache cold/warm microbench
$(BUILDDIR)/bench_bytecode_cache: bench/bytecode_cache/bench_bytecode_cache.c $(BUILDDIR)/lua_rt_bytecode_cache.o $(TEST_COMMON_DEPS) $(LUA_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ \
		bench/bytecode_cache/bench_bytecode_cache.c \
		$(BUILDDIR)/lua_rt_bytecode_cache.o \
		$(TEST_COMMON_LIBS) $(LUA_OBJS)

bench-bytecode-cache: $(BUILDDIR)/bench_bytecode_cache
	$(BUILDDIR)/bench_bytecode_cache

# QuickJS bytecode cache cold/warm microbench (JS-side parity).
$(BUILDDIR)/bench_js_bytecode_cache: bench/bytecode_cache/bench_js_bytecode_cache.c $(BUILDDIR)/js_bytecode_cache.o $(TEST_COMMON_DEPS) $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ \
		bench/bytecode_cache/bench_js_bytecode_cache.c \
		$(BUILDDIR)/js_bytecode_cache.o \
		$(TEST_COMMON_LIBS) $(QJS_OBJS)

bench-js-bytecode-cache: $(BUILDDIR)/bench_js_bytecode_cache
	$(BUILDDIR)/bench_js_bytecode_cache

# GPU vs WASM vs native benchmark (requires HL_ENABLE_GPU=1)
BENCH_GPU_ARCH := $(shell uname -m | sed 's/arm64/aarch64/')
BENCH_GPU_AOT  := bench/gpu/cosine.aot.$(BENCH_GPU_ARCH)

$(BENCH_GPU_AOT): bench/gpu/cosine.wasm $(BUILDDIR)/wamrc
	$(BUILDDIR)/wamrc -o $@ $<

$(BUILDDIR)/bench_gpu: bench/gpu/bench_gpu.c $(TEST_COMMON_DEPS) $(BENCH_GPU_AOT) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ibench/gpu -o $@ \
		bench/gpu/bench_gpu.c $(TEST_COMMON_LIBS)

bench-gpu: $(BUILDDIR)/bench_gpu
	$(BUILDDIR)/bench_gpu

# ── Code coverage ────────────────────────────────────────────────────

coverage:
	$(MAKE) clean
	$(MAKE) COVERAGE=1 test
	mkdir -p $(BUILDDIR)/coverage
	lcov --capture --directory $(BUILDDIR) \
		--include '$(CURDIR)/src/*' \
		--output-file $(BUILDDIR)/coverage/coverage.info \
		--ignore-errors mismatch
	genhtml $(BUILDDIR)/coverage/coverage.info \
		--output-directory $(BUILDDIR)/coverage/html
	@echo "Coverage report: $(BUILDDIR)/coverage/html/index.html"

# ── Linting ──────────────────────────────────────────────────────────

lint-lua:
	luacheck stdlib/lua/hull/ examples/ --config .luacheckrc

lint-js:
	biome check examples/ --config-path biome.json

# Enforce that every maintained compute-SDK header copy (hull_compute.h /
# hull_span.h under examples/ + tests/fixtures/, plus templates/hull_span.h) is
# byte-identical to the canonical embedded source in compute.lua. Reports the
# exact drifting path and fails deterministically. (#331)
check-sdk-headers:
	sh tests/check_sdk_headers.sh

# Deterministic negative test: prove check-sdk-headers fails on injected drift.
check-sdk-headers-selftest:
	sh tests/check_sdk_headers_selftest.sh

# Permanent fixture for WAMR patch 0006's MSan shadow-gap annotation: asserts the
# instrumentation policy the annotation depends on (WAMR uninstrumented under MSan,
# -DHL_MSAN passed, normal builds carry neither HL_MSAN nor __msan_unpoison,
# annotation placement/scope, docs framing) against the ACTUAL compile commands.
check-wamr-msan-annotation:
	sh tests/check_wamr_msan_annotation.sh

# Documentation-integrity gate: catalogued docs, resolving Markdown links,
# inventoried archive, resolving first-party docs/ refs, no resurrected historical
# paths. See tests/check_docs_integrity.sh.
check-docs-integrity:
	sh tests/check_docs_integrity.sh

# Deterministic negative test: prove the docs gate bites on each violation class.
check-docs-integrity-selftest:
	sh tests/check_docs_integrity_selftest.sh

# No-em-dash gate: no U+2014 in living first-party prose (H1/S5). Scope + the
# vendor/archive/fixture/LICENSE exclusions are documented in the script.
check-no-emdash:
	sh tests/check_no_emdash.sh

check-no-emdash-selftest:
	sh tests/check_no_emdash_selftest.sh

# No-new-milestone-narration gate: no development-milestone narration shapes in
# the S4-reviewed code + build surface, with the inventory's exact survivors
# allowlisted (H1/S5). See tests/check_no_milestone_narration.sh.
check-no-milestone-narration:
	sh tests/check_no_milestone_narration.sh

check-no-milestone-narration-selftest:
	sh tests/check_no_milestone_narration_selftest.sh

# Keel flag-propagation gate: Hull's HL_OPT / LTO / CFI flags must actually
# reach Keel's compiler command lines, in BOTH halves of Keel's flag split
# (CFLAGS for its own TUs, VENDOR_CFLAGS for llhttp + the miniz adapter).
# Passing a flag and having it applied are different things - Keel referenced
# neither KEEL_EXTRA_CFLAGS nor KEEL_EXTRA_LDFLAGS for a long time, so those
# flags reached nothing and nothing failed. Dry-run only; seconds, no artifacts.
# See tests/check_keel_flag_propagation.sh, hull#461, artalis-io/keel#261.
check-keel-flags:
	sh tests/check_keel_flag_propagation.sh

# H4: every vendored compile line carries the stack protector and FORTIFY.
check-vendor-hardening:
	sh tests/check_vendor_hardening.sh

check-keel-flags-selftest:
	sh tests/check_keel_flag_propagation_selftest.sh

# Compiler-flag probes (hl_cc_accepts: LTO, CFI) judge the object the compiler
# writes, not its exit status: cosmocc under MSYS2 exits 0 for anything. Fake
# compilers, no toolchain needed. See the script header.
check-cc-probe:
	sh tests/check_cc_probe.sh

# Site-consistency gate: the marketing site (site/index.html) advertises the
# current CHANGELOG version (JSON-LD + data-hull-version markers) and keeps its
# Linux/macOS/Windows install tabs + the Windows installer. See the script.
check-site-consistency:
	sh tests/check_site_consistency.sh

check-site-consistency-selftest:
	sh tests/check_site_consistency_selftest.sh

# Fat-cosmo pair-repair gate: scripts/cosmo_fat_repair.sh runs from a
# parse-time $(shell) and DELETES build artifacts, so its blast radius has to
# be pinned down. Over-reach means an artifact that legitimately has no aarch64
# counterpart is deleted and rebuilt on every invocation and the build never
# converges; a stray line on stdout is a syntax error in the middle of the
# makefile. Synthetic trees, no compiler, under a second. See the script header.
check-cosmo-fat-repair:
	sh tests/check_cosmo_fat_repair.sh

# Dry-run inertness gate: `make -n` must DESCRIBE a build, never perform part
# of one. Three parse-time $(shell) hooks delete build artifacts, and parsing
# is not suppressed by -n - which is how the keel-flags gate, advertising
# itself as a dry run, came to delete 273 objects and build/hull out of a
# working tree. Exercises the MAKEFLAGS detection in a temp dir where nothing
# can be lost. See the script header.
check-dry-run-inert:
	sh tests/check_dry_run_is_inert.sh

# Gate: every stdlib module declares the first-party modules it requires.
# hull/ssh reached for hull.crypto and declared nothing, which no unit suite
# could see - each one injects `opts.crypto` and so never takes the require
# path. This compares the sources against the registry's .deps rows.
.PHONY: check-module-deps check-module-deps-selftest
check-module-deps:                          ## gate: stdlib .deps match what modules require
	@sh tests/check_module_deps.sh
check-module-deps-selftest:                 ## prove the dep gate bites, then goes green
	@sh tests/check_module_deps_selftest.sh

# Gate: the invariant lint (docs/design/audit_convergence.md section 5.2,
# docs/invariants/README.md). Turns CLAUDE.md's "a new X must Y" rules into
# checks over the C sources; justified exceptions live in
# scripts/invariants_allowlist.txt, and a stale entry fails too. INV-10 also
# checks the vendored-engine diff against INVARIANTS_BASE (default: the
# merge-base with origin/main, skipped when that ref is absent).
.PHONY: check-invariants check-invariants-selftest
check-invariants:                           ## gate: INV-1..INV-17 invariant lint
	@python3 scripts/check_invariants.py $(if $(INVARIANTS_BASE),--base $(INVARIANTS_BASE))
check-invariants-selftest:                  ## prove each invariant rule bites on its fixtures
	@sh tests/check_invariants_selftest.sh

# The cosmocc toolchain policy (mk/toolchain.mk): every copy of the pin agrees
# with the toolchain file, and the identity check / experiment stamp / release
# refusal behave (tests/toolchain_policy.sh; its qualified-toolchain case runs
# only where cosmocc on PATH is the qualified one).
.PHONY: check-toolchain-pins check-toolchain-policy
check-toolchain-pins:                       ## gate: cosmocc pins match mk/toolchain.mk
	@sh scripts/check_toolchain_pins.sh
check-toolchain-policy:                     ## gate: cosmocc identity check, experiment stamp, release refusal
	@sh tests/toolchain_policy.sh

# TLA+ models of docs/design/tla (TLC pinned in the script; needs Java 11+):
# every model clean, every fault variant under mutants/ caught.
.PHONY: check-tla
check-tla:                                  ## model-check docs/design/tla (models clean, mutants caught)
	@sh scripts/check_tla.sh

lint: lint-lua lint-js check-sdk-headers check-docs-integrity check-no-emdash check-no-milestone-narration check-site-consistency check-keel-flags check-cc-probe check-vendor-hardening check-cosmo-fat-repair check-dry-run-inert check-module-deps check-invariants check-toolchain-pins

# ── API documentation (two-tier: source comments + generated HTML) ──
#
# Ground truth: Doxygen/JSDoc/LDoc comments in the source. Generated
# browseable HTML lives under build/api/ (gitignored). Curated narrative
# docs live at docs/api/{c,lua,js}.md (hand-edited; kept in sync).
#
# Requirements:
#   - doxygen (brew install doxygen / apt install doxygen)
#   - ldoc    (luarocks install ldoc)
#   - jsdoc   (npm install -g jsdoc)
#
# Targets:
#   docs-api          - build all three
#   docs-api-c        - Doxygen → build/api/c/
#   docs-api-lua      - LDoc    → build/api/lua/
#   docs-api-js       - JSDoc   → build/api/js/
#   docs-api-check    - fail if any required tool is missing

DOXYGEN ?= doxygen
LDOC    ?= ldoc
JSDOC   ?= jsdoc

.PHONY: docs-api docs-api-c docs-api-lua docs-api-js docs-api-check

docs-api: docs-api-c docs-api-lua docs-api-js
	@echo ""
	@echo "=== Hull API docs built ==="
	@echo "  C   → build/api/c/index.html"
	@echo "  Lua → build/api/lua/index.html"
	@echo "  JS  → build/api/js/index.html"
	@echo ""
	@echo "Curated markdown reference: docs/api/{c,lua,js}.md"

docs-api-c:
	@if ! command -v $(DOXYGEN) >/dev/null 2>&1; then \
		echo "ERROR: doxygen not found. Install with: brew install doxygen / apt install doxygen"; \
		exit 1; \
	fi
	@mkdir -p build/api/c
	@$(DOXYGEN) config/Doxyfile

docs-api-lua:
	@if ! command -v $(LDOC) >/dev/null 2>&1; then \
		echo "ERROR: ldoc not found. Install with: luarocks install ldoc"; \
		exit 1; \
	fi
	@mkdir -p build/api/lua
	@$(LDOC) -c config/ldoc.cfg .

docs-api-js:
	@if ! command -v $(JSDOC) >/dev/null 2>&1; then \
		echo "ERROR: jsdoc not found. Install with: npm install -g jsdoc"; \
		exit 1; \
	fi
	@mkdir -p build/api/js
	@$(JSDOC) -c config/jsdoc.conf.json

docs-api-check:
	@missing=0; \
	for tool in $(DOXYGEN) $(LDOC) $(JSDOC); do \
		if ! command -v $$tool >/dev/null 2>&1; then \
			echo "missing: $$tool"; missing=1; \
		else \
			echo "found:   $$tool ($$($$tool --version 2>/dev/null | head -1))"; \
		fi; \
	done; \
	exit $$missing

# ── Clean ───────────────────────────────────────────────────────────

clean:
	rm -rf $(BUILDDIR)
	rm -f fuzz/fuzz_exec_policy fuzz/fuzz_exec_slot fuzz/fuzz_exec_frames fuzz/fuzz_sh_json fuzz/fuzz_path_normalize fuzz/fuzz_mime_sniff fuzz/fuzz_host_match fuzz/fuzz_unix_match fuzz/fuzz_encoding fuzz/fuzz_ssh fuzz/fuzz_pgwire fuzz/fuzz_pg_dsn fuzz/fuzz_pg_rewrite fuzz/fuzz_mysqlwire fuzz/fuzz_mysql_dsn fuzz/fuzz_pg_msg fuzz/fuzz_mysql_rows
	@# Hand Keel the SAME CC this clean was invoked with. Keel selects
	@# per-platform TUs (socket_posix.c vs socket_winsock.c, and five more) and
	@# its clean removes the set for the configuration it was PARSED with - so
	@# unconfigured on Windows it deletes the win objects and leaves every posix
	@# object a cosmo build made. See the keel-clean note in platform-cosmo.
	@$(MAKE) -s -C $(KEEL_DIR) clean CC=$(CC) AR=$(AR) 2>/dev/null || true

# ── Header-dependency replay ────────────────────────────────────────
#
# Re-include the .d files emitted by -MMD/-MP (see DEPFLAGS above and
# the comment near the top CFLAGS definition). Each .d file is a make
# fragment listing the user headers a .c included; replaying them turns
# a header touch into the correct narrow set of .o rebuilds.
#
# `-include` (with the dash) silently ignores missing .d files on the
# first build - they appear after the first compile pass.
#
# Uses `find` rather than `wildcard` because WAMR objects live in
# nested directories under $(BUILDDIR)/wamr_core/... and shell globbing
# is the simplest portable way to gather all of them.
DEPS_ALL := $(shell find $(BUILDDIR) -name '*.d' 2>/dev/null)
-include $(DEPS_ALL)



# ── TypeScript declarations (types/hull) ────────────────────────────
# Verifies types/hull with the pinned TypeScript (tests/types/package-lock.json):
# the declarations compile under strict, match the running hull's exports
# (drift check), fixtures type-check, every example app type-checks as JS, and
# every `hull new --runtime ts` scaffold type-checks.
# Needs node / npm. See types/hull/README.md.
TYPES_TSC := tests/types/node_modules/.bin/tsc

$(TYPES_TSC): tests/types/package.json tests/types/package-lock.json
	cd tests/types && npm ci --no-audit --no-fund
	@touch $@

check-types: $(TYPES_TSC) $(BUILDDIR)/hull
	@mkdir -p $(BUILDDIR)/types
	sh tests/types/inventory.sh $(BUILDDIR)/hull > $(BUILDDIR)/types/inventory.jsonl
	node tests/types/drift.mjs $(BUILDDIR)/types/inventory.jsonl $(BUILDDIR)/types/drift.ts
	$(TYPES_TSC) -p tests/types/tsconfig.json
	$(TYPES_TSC) -p tests/types/tsconfig.examples.json
	$(TYPES_TSC) -p tests/types/tsconfig.web-server.json
	sh tests/types/scaffolds.sh $(BUILDDIR)/hull $(TYPES_TSC) $(BUILDDIR)/types/scaffolds
	@echo "check-types: OK"

.PHONY: check-types

# M5 of the TypeScript frontend (docs/typescript_design.md section 5): Node's
# module.stripTypeScriptTypes() must agree with the corpus in tests/fixtures/ts_frontend
# (expected .js byte for byte, bar two documented differences; refusals). Needs Node 22.13+;
# skipped on an older node unless HULL_REQUIRE_NODE_STRIP=1 (CI job `types` sets it).
check-ts-node:
	node --no-warnings scripts/ts_node_crosscheck.mjs tests/fixtures/ts_frontend

.PHONY: check-ts-node
