#!/bin/sh
# check_cosmo_tls_flags.sh - fail when a cosmo x86_64 image links TLS helpers
# that clobber EFLAGS (jart/cosmopolitan#1558).
#
# cosmocc 5.x rewrites `mov %fs:0, %reg` into `call __get_tls_<reg>`. GCC may
# keep a comparison's flags live across that load, so the helper must leave
# EFLAGS as it found them. libcosmo's helpers (5.1.0) do not, and Hull
# replaces them with src/hull/shared/cosmo_tls_flags.c. This script checks
# the LINKED image: every __get_tls_<reg> it defines must begin with pushfq.
# An image with no such helpers (cosmocc 4.0.2) passes.
#
# Usage: scripts/check_cosmo_tls_flags.sh IMAGE [TOOLCHAIN_LIBCOSMO_A]
#   IMAGE  the x86_64 ELF cosmocc leaves beside an APE (<out>.com.dbg), or an
#          x86_64-unknown-cosmo-cc output.
#   TOOLCHAIN_LIBCOSMO_A  optional: also report whether the toolchain's own
#          helpers preserve EFLAGS (then the Hull override can be removed).
# OBJDUMP overrides the disassembler (default: x86_64-linux-cosmo-objdump).
set -eu

img=${1:?usage: check_cosmo_tls_flags.sh IMAGE [LIBCOSMO_A]}
lib=${2:-}
od=${OBJDUMP:-x86_64-linux-cosmo-objdump}
command -v "$od" >/dev/null 2>&1 || { echo "check_cosmo_tls_flags: $od not found (set OBJDUMP)" >&2; exit 2; }
[ -f "$img" ] || { echo "check_cosmo_tls_flags: $img: no such file" >&2; exit 2; }

# First instruction mnemonic of every __get_tls_* function in a disassembly.
first_insns() {
    awk '
        /^[0-9a-f]+ <__get_tls_(r[a-z0-9]+)>:$/ { f = $2; want = 1; next }
        want && /^ *[0-9a-f]+:\t/ {
            n = split($0, p, "\t"); ins = p[n]; sub(/ .*/, "", ins)
            gsub(/[<>:]/, "", f); print f, ins; want = 0
        }'
}

out=$("$od" -d --no-show-raw-insn "$img" | first_insns)
if [ -z "$out" ]; then
    echo "check_cosmo_tls_flags: $img defines no __get_tls_* helpers (pre-5.x toolchain): ok"
    exit 0
fi

bad=$(printf '%s\n' "$out" | awk '$2 !~ /^pushf/ { print $1 }')
count=$(printf '%s\n' "$out" | wc -l | tr -d ' ')
if [ -n "$bad" ]; then
    echo "check_cosmo_tls_flags: FAIL: $img links TLS helpers that do not preserve EFLAGS:" >&2
    printf '  %s\n' $bad >&2
    echo "  (jart/cosmopolitan#1558; Hull's override is src/hull/shared/cosmo_tls_flags.c -" >&2
    echo "   was it compiled with HL_COSMO_TLS_HELPERS and linked ahead of libcosmo?)" >&2
    exit 1
fi
echo "check_cosmo_tls_flags: $img: all $count __get_tls_* helpers preserve EFLAGS: ok"

if [ -n "$lib" ]; then
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    if (cd "$tmp" && "${AR:-x86_64-linux-cosmo-ar}" x "$lib" tlsasm.o 2>/dev/null) && [ -f "$tmp/tlsasm.o" ]; then
        if "$od" -d --no-show-raw-insn "$tmp/tlsasm.o" | first_insns | awk '$2 !~ /^pushf/ { b = 1 } END { exit !b }'; then
            echo "check_cosmo_tls_flags: toolchain helpers still clobber EFLAGS: keep the override"
        else
            echo "check_cosmo_tls_flags: NOTE: the toolchain's own helpers now preserve EFLAGS;" \
                 "src/hull/shared/cosmo_tls_flags.c can be removed"
        fi
    fi
fi
