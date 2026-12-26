#!/bin/sh
# Negative self-test for the Keel flag-propagation gate.
#
# A gate that cannot fail is worse than no gate: it reads as coverage while
# providing none. That is not hypothetical here - the defect this gate exists to
# catch WAS a silent one (flags passed, flags discarded, nothing failed), so the
# gate's own ability to bite has to be demonstrated rather than assumed.
#
# Probes A and B cover the two shapes the original defect had; C-G (below)
# cover the alignment query, a make that fails, each vendored group, and an
# explicitly selected alignment knob:
#
#   A  KEEL_OPT is not passed at all      -> the original hull#461 state, where
#                                            Keel always built at its own -O2.
#   B  the hook reaches CFLAGS but not     -> the ASYMMETRIC shape found in
#      VENDOR_CFLAGS                          review of keel#261, where core TUs
#                                            got the flag and vendored ones did
#                                            not. Under LTO that yields an
#                                            archive of mixed LTO/non-LTO
#                                            objects, which is quieter and worse
#                                            than losing the flag outright.
#
# Both probes mutate tracked files and are restored by the EXIT trap.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -eu
cd "$(dirname "$0")/.."

GATE="sh tests/check_keel_flag_propagation.sh"
# Probes C and D change the environment the gate sees, so start from none of
# the outer make's (the gate clears them too; this keeps the probes honest
# even if it ever stops).
unset MAKEFLAGS MFLAGS GNUMAKEFLAGS MAKELEVEL \
      HL_KEEL_ALLOC_FOR_CC HL_KEEL_ALLOC_VALUE HL_KEEL_ALLOC_INCDIR
HULL_MK="mk/vendor/keel.mk"
KEEL_MK="vendor/keel/Makefile"
FAILED=0

pass() { printf '  ok    %s\n' "$1"; }
bad()  { printf '  FAIL  %s\n' "$1"; FAILED=$((FAILED + 1)); }

cleanup() {
    git checkout -q -- "$HULL_MK" 2>/dev/null || true
    git -C vendor/keel checkout -q -- Makefile 2>/dev/null || true
}

# REFUSE TO RUN over uncommitted work. Both probes mutate TRACKED files and
# restore them with `git checkout --`, which discards whatever was there
# before - silently, and for one of them inside a submodule, where it is even
# easier to miss. The sibling self-tests plant a NEW file instead and so never
# had this exposure; these probes cannot, because what they must break is the
# content of existing files.
#
# So check first and bail out rather than eat someone's work in progress.
if ! git diff --quiet -- "$HULL_MK" 2>/dev/null; then
    echo "check-keel-flags selftest: $HULL_MK has uncommitted changes." >&2
    echo "  This test rewrites it and restores with 'git checkout --', which" >&2
    echo "  would discard them. Commit or stash first." >&2
    exit 2
fi
if ! git -C vendor/keel diff --quiet -- Makefile 2>/dev/null; then
    echo "check-keel-flags selftest: vendor/keel/Makefile has uncommitted changes." >&2
    echo "  This test rewrites it and restores with 'git checkout --', which" >&2
    echo "  would discard them. Commit or stash them in the submodule first." >&2
    exit 2
fi

# Trap installed only NOW. Set before the guards above, exiting on a dirty
# tree would still run cleanup() and discard exactly the work the guards
# exist to protect - the guard would report the problem and cause it anyway.
trap cleanup EXIT INT TERM

# 1. Baseline: the real tree must pass, or the probes below prove nothing.
#    Keep the output: probe B's applicability is read out of it below.
if base_out=$($GATE 2>&1); then
    pass "baseline: propagation is intact"
else
    bad "baseline: gate already failing on an unmodified tree"
    echo "check-keel-flags selftest: cannot proceed" >&2
    exit 1
fi

# 2. Probe A - stop passing KEEL_OPT, i.e. restore the original defect.
grep -v 'KEEL_OPT="$(HL_OPT)"' "$HULL_MK" > "$HULL_MK.probe" && mv "$HULL_MK.probe" "$HULL_MK"
out=$($GATE 2>&1) && rc=0 || rc=$?
if [ "$rc" -ne 0 ] && printf '%s' "$out" | grep -q 'HL_OPT=-O0'; then
    pass "probe A (KEEL_OPT unpassed) -> gate BITES"
else
    bad "probe A (KEEL_OPT unpassed) -> gate did NOT bite (rc=$rc)"
fi
cleanup

# 3. Probe B - the asymmetric shape: hook reaches CFLAGS, not VENDOR_CFLAGS.
#
#    Observable ONLY through the LTO configuration. Probe B removes the
#    KEEL_EXTRA_CFLAGS hook, while -O0/-O2 travel by KEEL_OPT instead - so
#    with no LTO flag in play the vendored half has nothing to lose and there
#    is no bite to demonstrate. The gate already decides that (it skips LTO
#    when the compiler cannot do it), so read its verdict rather than
#    re-probing here, which keeps the two from drifting apart.
if printf '%s' "$base_out" | grep -q 'skip  LTO'; then
    printf '  skip  probe B: gate skips LTO on this toolchain, so it cannot bite\n'
else
    sed 's/^override VENDOR_CFLAGS += \$(KEEL_EXTRA_CFLAGS)$/# probe B: hook removed from the vendored half/' \
        "$KEEL_MK" > "$KEEL_MK.probe" && mv "$KEEL_MK.probe" "$KEEL_MK"
    out=$($GATE 2>&1) && rc=0 || rc=$?
    if [ "$rc" -ne 0 ] && printf '%s' "$out" | grep -q 'vendor'; then
        pass "probe B (vendored half unhooked) -> gate BITES"
    else
        bad "probe B (vendored half unhooked) -> gate did NOT bite (rc=$rc)"
    fi
    cleanup
fi

# 4. Probe C - the GNU make 4.4 shape: Hull's parse-time alignment query runs
#    with the outer make's MAKEFLAGS again, so under `make -n` it is dry-run
#    and Hull's Keel-including TUs lose their alignment flags. The gate's
#    MAKEFLAGS=n leg reproduces it on any make version.
sed 's/\$(shell MAKEFLAGS= GNUMAKEFLAGS= MFLAGS= \$(MAKE) /$(shell $(MAKE) /' \
    "$HULL_MK" > "$HULL_MK.probe" && mv "$HULL_MK.probe" "$HULL_MK"
if git diff --quiet -- "$HULL_MK"; then
    bad "probe C: could not revert the MAKEFLAGS clearing (keel.mk changed?)"
else
    out=$($GATE 2>&1) && rc=0 || rc=$?
    if [ "$rc" -ne 0 ] && printf '%s' "$out" | grep -q 'alignment query failed' \
       && printf '%s' "$out" | grep -q 'serve_cli.o lacks'; then
        pass "probe C (alignment query inherits MAKEFLAGS) -> gate BITES"
    else
        bad "probe C (alignment query inherits MAKEFLAGS) -> gate did NOT bite (rc=$rc)"
    fi
fi
cleanup

# 5. Probe D - a configuration make cannot parse (the Windows probe's shape: a
#    CC that does not exist, which Keel refuses at parse time). The gate must
#    say make failed and show make's error, not "no compile lines".
out=$(KEEL_FLAGS_VARS="CC=/nonexistent/hull-selftest-cc" $GATE 2>&1) && rc=0 || rc=$?
if [ "$rc" -ne 0 ] && printf '%s' "$out" | grep -q 'make -n exited' \
   && ! printf '%s' "$out" | grep -q 'no compile lines'; then
    pass "probe D (make cannot parse the configuration) -> gate BITES with make's error"
else
    bad "probe D (make cannot parse the configuration) -> gate did NOT report it (rc=$rc)"
fi

# 6. Probe E - llhttp (Keel's VENDOR_CFLAGS half) built at another level than
#    HL_OPT, through Keel's KEEL_VENDOR_OPT knob: the vendored -O2 shape that
#    wedged Windows. The gate must name the vendor group.
sed 's/KEEL_OPT="\$(HL_OPT)" \\$/KEEL_OPT="$(HL_OPT)" KEEL_VENDOR_OPT=-O2 \\/' \
    "$HULL_MK" > "$HULL_MK.probe" && mv "$HULL_MK.probe" "$HULL_MK"
if git diff --quiet -- "$HULL_MK"; then
    bad "probe E: could not inject KEEL_VENDOR_OPT (keel.mk changed?)"
else
    out=$($GATE 2>&1) && rc=0 || rc=$?
    if [ "$rc" -ne 0 ] && printf '%s' "$out" | grep -q 'FAIL.*HL_OPT=-O0.*vendor only'; then
        pass "probe E (llhttp at -O2) -> gate BITES on the vendor group"
    else
        bad "probe E (llhttp at -O2) -> gate did NOT bite on vendor (rc=$rc)"
    fi
fi
cleanup

# 7. Probe F - Keel's TLS and codec adapters (integrations/, built by Keel's
#    generic %.o rule, apart from both the core and llhttp) lose the level
#    while core and llhttp keep it. Before 2026-12 the gate did not look at
#    this group at all.
printf '\nintegrations/%%.o: override KEEL_OPT = -O2\n' >> "$KEEL_MK"
out=$($GATE 2>&1) && rc=0 || rc=$?
if [ "$rc" -ne 0 ] && printf '%s' "$out" | grep -q 'FAIL.*HL_OPT=-O0.*integrations only' \
   && ! printf '%s' "$out" | grep -q 'FAIL.*HL_OPT=-O0.*: core only'; then
    pass "probe F (integrations at -O2) -> gate BITES on the integrations group alone"
else
    bad "probe F (integrations at -O2) -> gate did NOT isolate integrations (rc=$rc)"
fi
cleanup

# 8. Probe G - the explicitly selected alignment knob no longer reaches Hull's
#    parse-time query (only CC does). The archive sub-make still inherits it,
#    so Keel and Hull disagree; the KEEL_ALLOC_ALIGNMENT=4 case must say so.
#    Only on a make that does not export command-line variables to $(shell):
#    GNU make 4.4+ puts KEEL_ALLOC_ALIGNMENT=4 in the query's environment even
#    with MAKEFLAGS cleared (measured with 4.4.1; 4.3 does not), and Keel
#    accepts the knob from the environment, so there the mutation is harmless
#    and the forwarding is what keeps 4.3 and 3.81 right.
if printf '%s' "$base_out" | grep -q 'genuine 4.4+'; then
    printf '  skip  probe G: this make exports command-line variables to $(shell) itself, so the knob reaches the query without forwarding\n'
else
sed 's/ CC='"'"'\$(CC)'"'"' \$(HL_KEEL_ALLOC_KNOBS) 2>\/dev\/null)/ CC='"'"'$(CC)'"'"' 2>\/dev\/null)/' \
    "$HULL_MK" > "$HULL_MK.probe" && mv "$HULL_MK.probe" "$HULL_MK"
if git diff --quiet -- "$HULL_MK"; then
    bad "probe G: could not stop forwarding the knobs (keel.mk changed?)"
else
    out=$($GATE 2>&1) && rc=0 || rc=$?
    if [ "$rc" -ne 0 ] && printf '%s' "$out" | grep -q 'FAIL  KEEL_ALLOC_ALIGNMENT=4.*lacks'; then
        pass "probe G (explicit alignment knob dropped from the query) -> gate BITES"
    else
        bad "probe G (explicit alignment knob dropped from the query) -> gate did NOT bite (rc=$rc)"
    fi
fi
cleanup
fi

# 9. Restored: clean again, so the probes left nothing behind.
if $GATE >/dev/null 2>&1; then
    pass "probes reverted -> gate CLEAN again"
else
    bad "probes reverted -> gate still failing (tree left dirty?)"
fi

[ "$FAILED" -eq 0 ] && { echo "check-keel-flags selftest: all negative checks pass"; exit 0; }
echo "check-keel-flags selftest: $FAILED failure(s)" >&2
exit 1
