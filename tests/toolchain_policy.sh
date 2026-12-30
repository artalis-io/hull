#!/bin/sh
# tests/toolchain_policy.sh - the cosmocc toolchain policy (mk/toolchain.mk).
#
#   sh tests/toolchain_policy.sh        (make check-toolchain-policy)
#
# Covers scripts/check_cosmocc_identity.sh against fake toolchain trees, the
# Makefile's refusal and HL_TOOLCHAIN_EXPERIMENT stamp, the release refusal
# (scripts/check_release_toolchain.sh) and the pin-drift check
# (scripts/check_toolchain_pins.sh). The positive Makefile case needs the real
# qualified cosmocc: it runs when `cosmocc` on PATH is that toolchain (the CI
# cosmo job) and is reported SKIP otherwise.
#
# SPDX-License-Identifier: AGPL-3.0-or-later

cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
pass=0 fail=0 skip=0
ok()   { pass=$((pass + 1)); echo "PASS $*"; }
bad()  { fail=$((fail + 1)); echo "FAIL $*"; }
skp()  { skip=$((skip + 1)); echo "SKIP $*"; }

T=$(mktemp -d "${TMPDIR:-/tmp}/hull-tcpol.XXXXXX") || exit 2
trap 'rm -rf "$T"' EXIT

if command -v sha256sum >/dev/null 2>&1; then
    sha() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi
mkv() { sed -n "s/^override  *$1 *:= *//p" mk/toolchain.mk; }

# fake_tree DIR GCC X86_CONTENT ARM_CONTENT: a driver that prints a version and
# a libcosmo.a pair with the given contents.
fake_tree() {
    mkdir -p "$1/bin" "$1/x86_64-linux-cosmo/lib" "$1/aarch64-linux-cosmo/lib"
    printf '#!/bin/sh\necho "cosmocc (GCC) %s"\n' "$2" > "$1/bin/cosmocc"
    cp "$1/bin/cosmocc" "$1/bin/x86_64-unknown-cosmo-cc"
    chmod +x "$1/bin/cosmocc" "$1/bin/x86_64-unknown-cosmo-cc"
    printf '%s' "$3" > "$1/x86_64-linux-cosmo/lib/libcosmo.a"
    printf '%s' "$4" > "$1/aarch64-linux-cosmo/lib/libcosmo.a"
}

ID=scripts/check_cosmocc_identity.sh
fake_tree "$T/good" 16.2.0 x86-good arm-good
fake_tree "$T/ref"  14.1.0 x86-ref  arm-ref
fake_tree "$T/new"  16.2.0 x86-next arm-next
GX=$(sha "$T/good/x86_64-linux-cosmo/lib/libcosmo.a")
GA=$(sha "$T/good/aarch64-linux-cosmo/lib/libcosmo.a")
RX=$(sha "$T/ref/x86_64-linux-cosmo/lib/libcosmo.a")
RA=$(sha "$T/ref/aarch64-linux-cosmo/lib/libcosmo.a")
id() { sh "$ID" "$1" 16.2.0 "$GX" "$GA" "$RX" "$RA" $2 | cut -d' ' -f1; }

# ── identity script ────────────────────────────────────────────────
[ "$(id "$T/good/bin/cosmocc")" = qualified ] && ok "identity: qualified tree" || bad "identity: qualified tree"
[ "$(id "$T/good/bin/x86_64-unknown-cosmo-cc")" = qualified ] && ok "identity: per-arch driver" || bad "identity: per-arch driver"
[ "$(id "$T/ref/bin/cosmocc")" = reference ] && ok "identity: reference tree" || bad "identity: reference tree"
[ "$(id "$T/new/bin/cosmocc")" = unqualified ] && ok "identity: same GCC, other libcosmo" || bad "identity: same GCC, other libcosmo"
fake_tree "$T/mixed" 15.0.0 x86-good arm-good
[ "$(id "$T/mixed/bin/cosmocc")" = unqualified ] && ok "identity: right libcosmo, wrong GCC" || bad "identity: right libcosmo, wrong GCC"
fake_tree "$T/half" 16.2.0 x86-good arm-next
[ "$(id "$T/half/bin/cosmocc")" = unqualified ] && ok "identity: one arch differs" || bad "identity: one arch differs"
mkdir -p "$T/link"; ln -s "$T/good/bin/cosmocc" "$T/link/cosmocc"
[ "$(id "$T/link/cosmocc")" = qualified ] && ok "identity: symlinked driver" || bad "identity: symlinked driver"
[ "$(PATH="$T/good/bin:$PATH" id "cosmocc -O2")" = qualified ] && ok "identity: PATH lookup with flags" || bad "identity: PATH lookup with flags"
[ "$(id "$T/nonexistent/cosmocc")" = unqualified ] && ok "identity: missing driver" || bad "identity: missing driver"
mkdir -p "$T/nolib/bin"; cp "$T/good/bin/cosmocc" "$T/nolib/bin/"
[ "$(id "$T/nolib/bin/cosmocc")" = unqualified ] && ok "identity: no libcosmo.a" || bad "identity: no libcosmo.a"
C="$T/cache/id"
[ "$(id "$T/new/bin/cosmocc" "$C")" = unqualified ] && [ -f "$C" ] && ok "identity: cache written" || bad "identity: cache written"
printf 'x86-good' > "$T/new/x86_64-linux-cosmo/lib/libcosmo.a"
printf 'arm-good' > "$T/new/aarch64-linux-cosmo/lib/libcosmo.a"
[ "$(id "$T/new/bin/cosmocc" "$C")" = qualified ] && ok "identity: cache invalidated by a changed archive" || bad "identity: cache invalidated by a changed archive"

# ── Makefile refusal and the experiment stamp ──────────────────────
# check-toolchain-stamp prints the stamp a configuration would write; it is a
# check-% goal, so the Makefile's parse-time purges leave the tree alone.
B="$T/build"; mkdir -p "$B"
mk() { make -s --no-print-directory "$@" check-toolchain-stamp 2>"$T/mk.err" >"$B/hull_toolchain_stamp.h"; }
fake_tree "$T/unq" 16.2.0 x86-unq arm-unq
if mk CC="$T/unq/bin/cosmocc"; then bad "make: unqualified cosmocc refused"
elif grep -q 'unqualified cosmocc' "$T/mk.err" && grep -q HL_TOOLCHAIN_EXPERIMENT "$T/mk.err"
then ok "make: unqualified cosmocc refused, naming the escape hatch"
else bad "make: refusal message"; cat "$T/mk.err"; fi
if mk CC="$T/ref/bin/cosmocc"; then bad "make: reference toolchain refused"
elif grep -q "historical differential-testing reference" "$T/mk.err"; then bad "make: fake ref tree is not the real 4.0.2"
else ok "make: a GCC-14 tree with other archives is refused"; fi
if mk CC="$T/unq/bin/cosmocc" HL_LIBCOSMO_SPOOF=1 HL_COSMOCC_LIBCOSMO_X86_64="$(sha "$T/unq/x86_64-linux-cosmo/lib/libcosmo.a")"; then
    bad "make: command line cannot redefine the qualified identity"
else ok "make: command line cannot redefine the qualified identity"; fi
if mk CC="$T/unq/bin/cosmocc" HL_TOOLCHAIN_EXPERIMENT="diff vs 5.1.0 #1375; \`touch $T/pwned\` 'q' \"d\""; then
    h="$B/hull_toolchain_stamp.h"
    if grep -q '#define HL_TOOLCHAIN_STATUS "unqualified"' "$h" &&
       grep -q 'HL-UNQUALIFIED-TOOLCHAIN' "$h" && grep -q 'experiment: diff vs 5.1.0 1375' "$h"
    then ok "make: experiment builds and is stamped"
    else bad "make: experiment stamp"; cat "$h"; fi
    grep -q 'UNQUALIFIED TOOLCHAIN' "$T/mk.err" && ok "make: experiment warns" || bad "make: experiment warns"
    [ ! -e "$T/pwned" ] && ok "make: experiment reason is not run" || bad "make: experiment reason ran"
    sed -n 's/^#define HL_TOOLCHAIN_ID "\(.*\)"$/\1/p' "$h" | grep -q '["\\`]' &&
        bad "make: stamp id holds a quote or backslash" || ok "make: stamp id is a plain C string"
else
    bad "make: experiment build"; cat "$T/mk.err"
fi
if mk CC=cc; then grep -q '"unchecked"' "$B/hull_toolchain_stamp.h" && ok "make: native build is unchecked" || bad "make: native stamp"
else bad "make: native build"; cat "$T/mk.err"; fi
if make -s -n CC="$T/unq/bin/cosmocc" clean >/dev/null 2>&1; then ok "make: clean skips the check"; else bad "make: clean skips the check"; fi

# Positive: the real qualified toolchain, when this host has it.
want_x86=$(mkv HL_COSMOCC_LIBCOSMO_X86_64) want_arm=$(mkv HL_COSMOCC_LIBCOSMO_AARCH64)
real=$(sh "$ID" cosmocc "$(mkv HL_COSMOCC_GCC_VERSION)" "$want_x86" "$want_arm" x x | cut -d' ' -f1)
if [ "$real" = qualified ]; then
        if mk CC=cosmocc && grep -q "#define HL_TOOLCHAIN_STATUS \"qualified\"" "$B/hull_toolchain_stamp.h" &&
       grep -q "#define HL_TOOLCHAIN_ID \"cosmocc $(mkv HL_COSMOCC_VERSION)\"" "$B/hull_toolchain_stamp.h"
    then ok "make: the qualified cosmocc builds, stamped qualified"
    else bad "make: the qualified cosmocc"; cat "$T/mk.err"; fi
else
    skp "make: qualified cosmocc not on PATH (cosmocc is: ${real:-absent})"
fi

# ── toolchain change purges the build ──────────────────────────────
# Objects of one toolchain must not be linked into a binary stamped with
# another's identity: switching the tree behind CC (PATH) rebuilds everything.
# Runs in its own BUILDDIR / KEEL_DIR, never the repository's.
fake_tree "$T/expA" 16.2.0 x86-expA arm-expA
fake_tree "$T/expB" 16.2.0 x86-expB arm-expB
PB="$T/pbuild" PK="$T/pkeel"
populate() {
    mkdir -p "$PB/.aarch64" "$PK/build/event_poll/.aarch64" "$PK/integrations/codec/miniz"
    : > "$PB/cap_x.o"; : > "$PB/.aarch64/cap_x.o"; : > "$PB/libhull_platform.a"
    : > "$PB/libhull_platform.x86_64-cosmo.a"; : > "$PB/hull"; : > "$PB/test_x"
    : > "$PK/build/event_poll/k.o"; : > "$PK/build/event_poll/.aarch64/k.o"; : > "$PK/libkeel.a"; : > "$PK/integrations/codec/miniz/m.o"
}
probe() {  # probe TREE [VAR=VALUE...]
    tree=$1; shift
    PATH="$T/$tree/bin:$PATH" make -s --no-print-directory CC=cosmocc BUILDDIR="$PB" KEEL_DIR="$PK" \
        HL_TOOLCHAIN_EXPERIMENT="policy test" "$@" toolchain-identity-probe >"$T/probe.out" 2>"$T/probe.err"
}
rm -rf "$PB" "$PK"; populate
if probe expA; then
    [ ! -e "$PB/cap_x.o" ] && [ ! -e "$PB/.aarch64/cap_x.o" ] && [ ! -e "$PB/hull" ] &&
    [ ! -e "$PK/build/event_poll/k.o" ] && [ -e "$PB/libhull_platform.x86_64-cosmo.a" ] &&
        ok "purge: no stamp, objects of unknown toolchain removed, archives kept" ||
        bad "purge: no stamp"
    grep -q '^cosmo unqualified' "$PB/.toolchain-identity" && ok "purge: stamp records the identity" ||
        { bad "purge: stamp records the identity"; cat "$T/probe.err"; }
else bad "purge: probe ran"; cat "$T/probe.err"; fi
populate
probe expA && [ -e "$PB/cap_x.o" ] && [ -e "$PK/build/event_poll/k.o" ] &&
    ok "purge: same toolchain keeps the build" || bad "purge: same toolchain keeps the build"
if probe expB; then
    [ ! -e "$PB/cap_x.o" ] && [ ! -e "$PB/.aarch64/cap_x.o" ] && [ ! -e "$PB/libhull_platform.a" ] &&
    [ ! -e "$PB/libhull_platform.x86_64-cosmo.a" ] && [ ! -e "$PB/hull" ] && [ ! -e "$PB/test_x" ] &&
    [ ! -e "$PK/build/event_poll/k.o" ] && [ ! -e "$PK/libkeel.a" ] &&
    [ ! -e "$PK/integrations/codec/miniz/m.o" ] &&
        ok "purge: another toolchain removes every object, archive and binary" ||
        bad "purge: another toolchain"
else bad "purge: probe ran (B)"; cat "$T/probe.err"; fi
populate
probe expA TRUST_PLATFORM_LIB=1 && [ -e "$PB/libhull_platform.a" ] && [ ! -e "$PB/cap_x.o" ] &&
    ok "purge: a trusted release archive is kept" || bad "purge: a trusted release archive is kept"
populate
probe expB HL_DRY_RUN=1 -n >/dev/null 2>&1; [ -e "$PB/cap_x.o" ] &&
    ok "purge: a dry run changes nothing" || bad "purge: a dry run changes nothing"

# ── release refusal ────────────────────────────────────────────────
R=scripts/check_release_toolchain.sh
printf 'abc\000HL-UNQUALIFIED-TOOLCHAIN reference\000' > "$T/stamped.a"
printf 'abc\000cosmocc 5.1.0\000' > "$T/clean.a"
env -u HL_TOOLCHAIN_EXPERIMENT sh "$R" "$T/clean.a" >/dev/null 2>&1 && ok "release: clean artifact accepted" || bad "release: clean artifact accepted"
env -u HL_TOOLCHAIN_EXPERIMENT sh "$R" "$T/clean.a" "$T/stamped.a" >/dev/null 2>&1 && bad "release: stamped artifact refused" || ok "release: stamped artifact refused"
HL_TOOLCHAIN_EXPERIMENT=x sh "$R" "$T/clean.a" >/dev/null 2>&1 && bad "release: experiment env refused" || ok "release: experiment env refused"
env -u HL_TOOLCHAIN_EXPERIMENT sh "$R" "$T/missing.a" >/dev/null 2>&1 && bad "release: missing artifact refused" || ok "release: missing artifact refused"

# ── pin drift ──────────────────────────────────────────────────────
P="$T/pins"; mkdir -p "$P/mk" "$P/scripts"
cp -R .github docs "$P/"; cp mk/toolchain.mk "$P/mk/"
HL_PINS_ROOT="$P" sh scripts/check_toolchain_pins.sh >/dev/null 2>&1 && ok "pins: tree agrees" || bad "pins: tree agrees"
cp -R .github "$P/gh.orig"
sed 's/COSMOCC_VERSION: [0-9.]*/COSMOCC_VERSION: 5.9.9/' "$P/gh.orig/workflows/windows-cosmocc.yml" > "$P/.github/workflows/windows-cosmocc.yml"
HL_PINS_ROOT="$P" sh scripts/check_toolchain_pins.sh >/dev/null 2>&1 && bad "pins: drifted workflow version" || ok "pins: drifted workflow version"
cp "$P/gh.orig/workflows/windows-cosmocc.yml" "$P/.github/workflows/"
sed 's/^ARG COSMOCC_SHA256=.*/ARG COSMOCC_SHA256=0000/' "$P/gh.orig/docker/Dockerfile.build" > "$P/.github/docker/Dockerfile.build"
HL_PINS_ROOT="$P" sh scripts/check_toolchain_pins.sh >/dev/null 2>&1 && bad "pins: drifted container digest" || ok "pins: drifted container digest"
cp "$P/gh.orig/docker/Dockerfile.build" "$P/.github/docker/"
printf 'curl -O https://cosmo.zip/pub/cosmocc/cosmocc-5.0.0.zip\n' > "$P/docs/new.md"
HL_PINS_ROOT="$P" sh scripts/check_toolchain_pins.sh >/dev/null 2>&1 && bad "pins: other zip in docs" || ok "pins: other zip in docs"

echo "toolchain policy: $pass passed, $fail failed, $skip skipped"
[ "$fail" = 0 ]
