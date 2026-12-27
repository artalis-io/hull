#!/bin/sh
# check_tls_identity.sh - negative test of check_cosmo_tls_flags.sh's identity
# gate (`image IMAGE REFERENCE`).
#
# The gate must pass an image linking Hull's helpers unchanged and FAIL one
# whose helpers differ in any way, however objdump prints them. Each mutant
# below is cosmo_tls_flags.c changed one way and linked into the #1558 repro:
#   call+1   the slow-path call aimed one byte in (objdump names that
#            <__privileged_start+0x1>; an early gate dropped the offset and
#            passed it - found by independent review)
#   data     a rip-relative read of __tls_index turned into one of __hostos
#   extra    one more instruction on the fast path
#   nobracket every pushfq / popfq deleted, the REFERENCE built from the same
#            mutated file: identity holds, so only the bracket check refuses it
#            (found by independent review: identity alone passed it)
# Needs a cosmocc 5.x toolchain (x86_64-unknown-cosmo-cc, the cosmo binutils)
# on PATH. SPDX-License-Identifier: AGPL-3.0-or-later
set -eu
cd "$(dirname "$0")/../.."

CC=${CC:-x86_64-unknown-cosmo-cc}
GATE="sh ${TLS_GATE:-scripts/check_cosmo_tls_flags.sh} image"
SRC=src/hull/shared/cosmo_tls_flags.c
R=tests/cosmo/tls_flags_repro
FAILED=0
TMP=$(mktemp -d "${TMPDIR:-/tmp}/tlsid.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM

pass() { printf '  ok    %s\n' "$1"; }
bad()  { printf '  FAIL  %s\n' "$1"; FAILED=$((FAILED + 1)); }

command -v "$CC" >/dev/null 2>&1 || { echo "check_tls_identity: $CC not found" >&2; exit 2; }

"$CC" -O2 -DHL_COSMO_TLS_HELPERS -o "$TMP/ref.com" tests/cosmo/tls_flags_reference.c "$SRC"

build() { # NAME SOURCE
    "$CC" -O2 -DHL_COSMO_TLS_HELPERS -o "$TMP/$1.com" "$R/charge.c" "$R/main.c" "$2"
}

build same "$SRC"
if $GATE "$TMP/same.com.dbg" "$TMP/ref.com.dbg" >/dev/null 2>&1; then
    pass "Hull's helpers, unchanged: identical"
else
    bad "Hull's helpers, unchanged, were not judged identical"
fi

mutate() { # NAME SED-EXPR DESCRIPTION
    sed "$2" "$SRC" > "$TMP/$1.c"
    if cmp -s "$SRC" "$TMP/$1.c"; then bad "$3: the mutation did not apply ($SRC changed?)"; return; fi
    build "$1" "$TMP/$1.c"
    rc=0; $GATE "$TMP/$1.com.dbg" "$TMP/ref.com.dbg" >/dev/null 2>&1 || rc=$?
    if [ "$rc" -eq 1 ]; then pass "$3: refused"; else bad "$3: not refused (rc=$rc)"; fi
}

mutate call1 's/call hl_cosmo_get_tls_slow\\n"/call hl_cosmo_get_tls_slow+1\\n"/' "slow-path call aimed one byte in"
mutate data  's/2:\\tmov __tls_index(%rip)/2:\\tmov __hostos(%rip)/' "a data read of __tls_index made one of __hostos"
mutate extra 's/^    "__get_tls_\\\\r:\\n"$/    "__get_tls_\\\\r:\\n" "\\tnop\\n"/' "one extra instruction on the fast path"

# Both sides from the same mutated source: identity cannot see it.
sed -e '/^    "\\tpushfq\\n"$/d' -e '/^    "\\tpopfq\\n"$/d' -e 's/^    "5:\\tpopfq\\n"$/    "5:\\n"/' "$SRC" > "$TMP/nobracket.c"
if cmp -s "$SRC" "$TMP/nobracket.c" || grep -q 'pushfq\\n"\|popfq\\n"' "$TMP/nobracket.c" && ! grep -q 'hl_cosmo_get_tls_slow:' "$TMP/nobracket.c"; then
    bad "brackets deleted: the mutation did not apply"
else
    "$CC" -O2 -DHL_COSMO_TLS_HELPERS -o "$TMP/nbref.com" tests/cosmo/tls_flags_reference.c "$TMP/nobracket.c"
    build nobracket "$TMP/nobracket.c"
    rc=0; $GATE "$TMP/nobracket.com.dbg" "$TMP/nbref.com.dbg" >/dev/null 2>&1 || rc=$?
    if [ "$rc" -eq 1 ]; then pass "every pushfq / popfq deleted, reference from the same source: refused"
    else bad "every pushfq / popfq deleted, reference from the same source: not refused (rc=$rc)"; fi
fi

if [ "$FAILED" -eq 0 ]; then
    echo "check_tls_identity: OK (the identity gate passes Hull's helpers and refuses every mutant)"
    exit 0
fi
echo "check_tls_identity: $FAILED failure(s)" >&2
exit 1
