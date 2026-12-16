#!/bin/sh
# Vendored-code hardening gate (H4, hardware security assessment).
#
# Also every GENERATED source under build/ (the stdlib / types / plugin /
# toolchain registries): those were compiled `$(HL_OPT) -w` too, and on
# aarch64 their missing BTI / PAC marking left hull unmarked (the linker ANDs
# the GNU property note over every object; x86 was saved only by Ubuntu
# gcc's -fcf-protection default). Found by the ARM64 qualification (Q8).
#
# Vendored C was compiled `$(HL_OPT) -w` only - no stack protector, no
# FORTIFY, none of the probed flags Hull's own code gets - although most of
# the binary's text (QuickJS, Lua, SQLite, mbedTLS, WAMR) is vendored. The
# Makefile now appends VENDOR_HARDEN to every vendored *_CFLAGS. A new
# vendored tree with its own flag variable would silently miss it, so this
# reads the ACTUAL compile lines (`make -n -B`, a dry run) and requires every
# compile of a file under vendor/ that Hull builds itself to carry the stack
# protector, and in a release build _FORTIFY_SOURCE=3 - Keel's vendored TUs
# (llhttp, its miniz) included: they get VENDOR_HARDEN through
# KEEL_EXTRA_CFLAGS, which Keel adds to its VENDOR_CFLAGS.
# Skipped under cosmo and HULL_DISABLE_HARDENING=1 (no hardening there).
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -eu
cd "$(dirname "$0")/.."
MAKE="${MAKE:-make}"

case "${CC:-cc}" in *cosmo*) echo "check-vendor-hardening: cosmo build (skipped)"; exit 0 ;; esac
[ -n "${HULL_DISABLE_HARDENING:-}" ] && { echo "check-vendor-hardening: hardening disabled (skipped)"; exit 0; }

# Recipes continued with a backslash print as several lines: join them first.
LINES=$("$MAKE" -n -B build/hull 2>/dev/null | sed -e ':a' -e '/\\$/N' -e 's/\\\n//' -e 'ta' \
        | grep -E '(^| )-c( |$)' \
        | grep -E ' (vendor/|build/)[^ ]*\.c( |$)' || true)
N=$(printf '%s\n' "$LINES" | grep -c . || true)
if [ "$N" -lt 20 ]; then
    echo "check-vendor-hardening: FAIL - only $N vendored compile lines found (the dry run changed shape?)"
    exit 1
fi
MISS_SSP=$(printf '%s\n' "$LINES" | grep -v -- '-fstack-protector-strong' || true)
MISS_FORT=""
case " ${DEBUG:-} " in "  ") MISS_FORT=$(printf '%s\n' "$LINES" | grep -v -- '-D_FORTIFY_SOURCE=3' || true) ;; esac
FAILED=0
if [ -n "$MISS_SSP" ]; then
    echo "  FAIL  vendored / generated compiles without -fstack-protector-strong:"
    printf '%s\n' "$MISS_SSP" | grep -oE '[^ ]*vendor/[^ ]*\.c|build/[^ ]*\.c' | sort -u | head -20 | sed 's/^/          /'
    FAILED=1
fi
if [ -n "$MISS_FORT" ]; then
    echo "  FAIL  vendored / generated compiles without -D_FORTIFY_SOURCE=3:"
    printf '%s\n' "$MISS_FORT" | grep -oE '[^ ]*vendor/[^ ]*\.c|build/[^ ]*\.c' | sort -u | head -20 | sed 's/^/          /'
    FAILED=1
fi
[ "$FAILED" = 0 ] && echo "check-vendor-hardening: OK ($N vendored and generated compile lines carry the stack protector and FORTIFY)"
exit "$FAILED"
