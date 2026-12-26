#!/bin/sh
# Keel flag-propagation gate.
#
# WHY THIS EXISTS. Hull passes KEEL_EXTRA_CFLAGS / KEEL_EXTRA_LDFLAGS to Keel's
# sub-make, and for a long time Keel referenced NEITHER name, so Hull's LTO and
# CFI flags reached no Keel TU on any platform. HL_OPT was worse: it was not
# passed at all, so Keel always built at its own hardcoded -O2 - which wedged
# the Windows source build, because cosmocc's gcc hangs on large TUs at -O2.
# See hull#461 and artalis-io/keel#261.
#
# None of that was visible: a flag that is passed and silently discarded looks
# exactly like a flag that works. Nothing failed, nothing warned. So the check
# has to assert on the ACTUAL compiler command lines Keel ends up running, not
# on the sub-make invocation Hull writes, and certainly not on the knob names.
#
# HOW. `make -n` through Hull's own recipe, then read Keel's inner compile
# lines. Dry run, no artifacts, ~seconds - cheap enough to sit in the lint job.
#
# Keel's TUs are identified by their -o target, relative to vendor/keel. Keel
# v3.0.0 moved objects under `build/<backend>/` so switching BACKEND= cannot mix
# incompatible objects into one archive: the core is `build/<backend>/src/*.o`,
# llhttp `build/<backend>/vendor/llhttp/*.o` (the pre-v3.0.0 `src/*.o` /
# `vendor/llhttp/*.o` shapes are still accepted so this gate keeps working
# across a bisect), and the TLS / codec adapters `integrations/<kind>/<name>/*.o`.
# Hull compiles everything FLAT to `build/*.o`, so the extra directory level is
# what tells the two apart - matching `build/` alone would sweep in every Hull
# TU and make the assertions meaningless. The three groups are checked
# separately and deliberately, because each reaches the compiler by its own
# route: the core by Keel's $(OBJDIR)/%.o rule and CFLAGS, llhttp by explicit
# rules and VENDOR_CFLAGS (KEEL_VENDOR_OPT, defaulting to KEEL_OPT), and the
# TLS / codec adapters by Keel's generic %.o rule (CFLAGS again; Keel's own
# comment calling the miniz adapter vendored is out of date - the miniz
# library itself is Hull's build/miniz.o). A hook that reached only one route
# would look fine on the others and still be broken. The integrations group
# was not checked before 2026-12.
#
# THE ALLOCATION ALIGNMENT. Keel fixes one KL_ALLOC_ALIGNMENT per build and
# Hull's own Keel-including TUs must be compiled with the same value
# (mk/vendor/keel.mk asks Keel for it at parse time). Every Keel core and integrations line
# and a Hull TU that includes Keel (serve_cli.o, built in every flavor) must
# carry the same -DKL_ALLOC_ALIGNMENT=<n>.
#
# GNU MAKE 4.4. Since 4.4 make exports MAKEFLAGS to $(shell) commands, so a
# parse-time sub-make inherits the outer make's -n / -t / -q and its
# command-line variables: Hull's alignment query was dry-run under `make -n`
# and every Keel-including TU lost its alignment flags (MSYS2's make 4.4.1, in
# the Windows source build). Exporting MAKEFLAGS=n reproduces that on any
# make, so every configuration runs twice: plainly and with MAKEFLAGS=n.
#
# A make that FAILS is reported with its own error, never as "no compile
# lines": the dry run's stderr was discarded and its status ignored, so a
# configuration Keel refused to parse looked like a propagation regression.
#
# KEEL_FLAGS_VARS (environment) is prepended to every configuration, for a
# caller that builds with a particular toolchain - the Windows source build
# runs this gate with `CC=cosmocc AR=...`, exactly what it then builds.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -eu
cd "$(dirname "$0")/.."

MAKE="${MAKE:-make}"
BASE_VARS="${KEEL_FLAGS_VARS:-}"
# Hermetic: run as `make check-keel-flags`, this script inherits the outer
# make's MAKEFLAGS and the alignment it exported for recursive makes
# (HL_KEEL_ALLOC_*, mk/vendor/keel.mk). With those set every dry run below
# reused the outer make's answer and never asked Keel, so the alignment query
# - the thing the MAKEFLAGS=n leg tests - did not run at all.
unset MAKEFLAGS MFLAGS GNUMAKEFLAGS MAKELEVEL \
      HL_KEEL_ALLOC_FOR_CC HL_KEEL_ALLOC_VALUE HL_KEEL_ALLOC_INCDIR
# Which make this is: a GNU make 4.4 or later exports MAKEFLAGS to $(shell)
# commands itself, so its plain legs are genuine 4.4 runs; any other make
# reaches that behaviour only through the MAKEFLAGS=n simulation. Recorded in
# the output so a qualification record can tell the two apart.
MAKE_VERSION_LINE=$($MAKE --version 2>/dev/null | head -1)
MAKE_KIND=plain
case $MAKE_VERSION_LINE in
    "GNU Make "*)
        v=${MAKE_VERSION_LINE#GNU Make }; maj=${v%%.*}; rest=${v#*.}; min=${rest%%[!0-9]*}
        if [ "${maj:-0}" -gt 4 ] 2>/dev/null || { [ "${maj:-0}" -eq 4 ] && [ "${min:-0}" -ge 4 ]; } 2>/dev/null; then
            MAKE_KIND="genuine 4.4+"
        else
            MAKE_KIND="GNU make $v (no \$(shell) export)"
        fi ;;
    *) MAKE_KIND="${MAKE_VERSION_LINE:-unknown make}" ;;
esac
FAILED=0
TMP=$(mktemp -d "${TMPDIR:-/tmp}/keelflags.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM

pass() { printf '  ok    %s\n' "$1"; }
bad()  { printf '  FAIL  %s\n' "$1"; FAILED=$((FAILED + 1)); }

if [ ! -f vendor/keel/Makefile ]; then
    echo "check-keel-flags: vendor/keel is not checked out (git submodule update --init)" >&2
    exit 2
fi

# The CC a configuration names (BASE_VARS may set it), for the LTO / CFI probes.
probe_cc=${CC:-cc}
for v in $BASE_VARS; do
    case $v in CC=*) probe_cc=${v#CC=} ;; esac
done

# Dry-run one configuration. $1 = make variables, $2 = "plain" or "4.4" (the
# MAKEFLAGS=n emulation). Leaves the compile lines in $TMP/lines and returns
# non-zero, after reporting make's own error, when make failed.
#
# -B (always-make) is load-bearing, not belt and braces. Without it the gate
# only works on a tree where vendor/keel/libkeel.a has never been built: the
# archive's only prerequisites are Hull's mbedTLS objects, so once it exists
# make answers "'vendor/keel/libkeel.a' is up to date", never enters the
# sub-make, and emits no compile lines at all.
dry_run() {
    vars=$1; mode=$2
    rc=0
    # shellcheck disable=SC2086
    if [ "$mode" = sim ]; then
        MAKEFLAGS=n $MAKE -Bn $BASE_VARS $vars vendor/keel/libkeel.a build/serve_cli.o \
            > "$TMP/out" 2> "$TMP/err" || rc=$?
    else
        $MAKE -Bn $BASE_VARS $vars vendor/keel/libkeel.a build/serve_cli.o \
            > "$TMP/out" 2> "$TMP/err" || rc=$?
    fi
    grep -- ' -c -o ' "$TMP/out" > "$TMP/lines" || true
    if [ "$rc" -ne 0 ]; then
        bad "$3: make -n exited $rc; its error:"
        sed 's/^/        /' "$TMP/err" | tail -6
        return 1
    fi
    if grep -q 'did not report KL_ALLOC_ALIGNMENT' "$TMP/err"; then
        bad "$3: Hull's parse-time alignment query failed:"
        grep 'KL_ALLOC_ALIGNMENT' "$TMP/err" | sed 's/^/        /' | head -2
    fi
    return 0
}

group_lines() {
    case $1 in
        core)         grep -E -- ' -c -o (build/[^/ ]+/)?src/' "$TMP/lines" ;;
        vendor)       grep -E -- ' -c -o (build/[^/ ]+/)?vendor/llhttp/' "$TMP/lines" ;;
        integrations) grep -E -- ' -c -o integrations/' "$TMP/lines" ;;
        hull)         grep -E -- ' -c -o build/serve_cli\.o' "$TMP/lines" ;;
    esac
}

# $1 label, $2 make vars, $3 pattern that must appear, $4 pattern that must NOT
# appear (empty to skip the negative assertion).
check_config() {
    label=$1; vars=$2; want=$3; unwanted=$4; want_align=${5:-}
    for mode in plain sim; do
        if [ "$mode" = sim ]; then lab="$label [MAKEFLAGS=n sim]"; else lab="$label [$MAKE_KIND]"; fi
        dry_run "$vars" "$mode" "$lab" || continue
        if [ ! -s "$TMP/lines" ]; then
            bad "$lab: no compile lines in the dry run (recipe changed?)"
            continue
        fi

        align=""
        for half in core vendor integrations; do
            lines=$(group_lines "$half" || true)
            if [ -z "$lines" ]; then
                bad "$lab: no Keel $half TUs in the dry run"
                continue
            fi
            # Every line in the group must carry the wanted flag: a partial
            # application is the failure mode this gate exists to catch.
            total=$(printf '%s\n' "$lines" | wc -l | tr -d ' ')
            hits=$(printf '%s\n' "$lines" | grep -c -- "$want" || true)
            if [ "$hits" = "$total" ]; then
                pass "$lab: $half ($total TUs) carry $want"
            else
                bad "$lab: $half only $hits/$total TUs carry $want"
                printf '        first offending line:\n        %s\n' \
                    "$(printf '%s\n' "$lines" | grep -v -- "$want" | head -1 | cut -c1-160)"
            fi
            if [ -n "$unwanted" ] && printf '%s\n' "$lines" | grep -q -- "$unwanted"; then
                bad "$lab: $half unexpectedly carries $unwanted"
            fi
            # One alignment, the same in every Keel group that compiles against
            # Keel's allocator. llhttp is third-party, includes no Keel header
            # and is compiled without it, by design.
            [ "$half" = vendor ] && continue
            vals=$(printf '%s\n' "$lines" | grep -oE -- '-DKL_ALLOC_ALIGNMENT=[0-9]+' | sort -u)
            n=$(printf '%s\n' "$lines" | grep -c -- '-DKL_ALLOC_ALIGNMENT=' || true)
            if [ "$n" != "$total" ] || [ "$(printf '%s\n' "$vals" | grep -c .)" != 1 ]; then
                bad "$lab: $half TUs do not all carry one -DKL_ALLOC_ALIGNMENT ($n/$total, values: $(echo $vals))"
            elif [ -z "$align" ]; then
                align=$vals
            elif [ "$align" != "$vals" ]; then
                bad "$lab: $half alignment $vals differs from $align"
            fi
        done

        # Hull's own Keel-including TU must be compiled with Keel's alignment.
        hull=$(group_lines hull || true)
        if [ -z "$hull" ]; then
            bad "$lab: no compile line for build/serve_cli.o"
        elif [ -n "$want_align" ] && [ "$align" != "-DKL_ALLOC_ALIGNMENT=$want_align" ]; then
            bad "$lab: Keel's TUs carry ${align:-no alignment}, not the explicitly selected KEEL_ALLOC_ALIGNMENT=$want_align"
        elif [ -n "$align" ] && printf '%s\n' "$hull" | grep -q -- "$align\( \|$\)"; then
            pass "$lab: Hull's Keel-including TUs carry $align${want_align:+ (explicitly selected)}"
        else
            bad "$lab: build/serve_cli.o lacks Keel's ${align:-alignment} (got: $(printf '%s\n' "$hull" | grep -oE -- '-DKL_ALLOC_ALIGNMENT=[0-9]+' || echo none))"
        fi
    done
}

echo "check-keel-flags: asserting Hull's flags reach Keel's compiler command lines${BASE_VARS:+ ($BASE_VARS)}"
echo "check-keel-flags: make is $MAKE_VERSION_LINE"
if [ "$MAKE_KIND" = "genuine 4.4+" ]; then
    echo "check-keel-flags: this make exports MAKEFLAGS to \$(shell) itself, so each [genuine 4.4+] leg is a real GNU make 4.4 run; the [MAKEFLAGS=n sim] legs repeat it by simulation"
else
    echo "check-keel-flags: this make does not export MAKEFLAGS to \$(shell); only the [MAKEFLAGS=n sim] legs exercise GNU make 4.4's behaviour, by simulation"
fi

# Every configuration states ALL THREE knobs explicitly, so the gate is
# hermetic. Left implicit, an inherited HL_ENABLE_LTO=1 (exported in a shell,
# or set by a wrapping build) silently turns the "default" case into an LTO
# build, and the gate then reports a failure that says nothing about
# propagation. A make command-line assignment beats the environment, which is
# what makes this airtight.

# 1. Default. Guards the other direction: this gate must not quietly turn every
#    build into something other than what it was.
check_config "default"          "HL_OPT=-O2 HL_ENABLE_LTO=0 HL_ENABLE_CFI=0" ' -O2 '  ' -flto'

# 2. The defect #461 is about. Before the fix this was -O2 in both halves.
check_config "HL_OPT=-O0"       "HL_OPT=-O0 HL_ENABLE_LTO=0 HL_ENABLE_CFI=0" ' -O0 '  ' -O2 '

# 3. LTO, only where the toolchain can actually do it - same reasoning as the
#    CFI case below. Hull's HL_LTO_CFLAG comes from a probe (-flto=thin, then
#    -flto) and stays EMPTY when the compiler can do neither, so on such a
#    toolchain there is no flag to propagate and asserting one tests the probe
#    rather than propagation. Mirror the probe, not the flag name.
# Does the configuration's compiler take FLAGS? Judged by the object it writes,
# as the Makefile's hl_cc_accepts does: cosmocc under MSYS2 exits 0 whatever
# happens and compiles nothing from stdin.
cc_accepts() {
    # A fresh directory per probe, so no earlier probe's object can count.
    d=$(mktemp -d "$TMP/cc.XXXXXX") || return 1
    ( cd "$d" && [ ! -e p.o ] && printf 'int main(void){return 0;}\n' > p.c && \
      # shellcheck disable=SC2086
      "$probe_cc" -Werror $1 -c -o p.o p.c >/dev/null 2>&1 && test -s p.o )
}

lto_probe=no
for lto_f in -flto=thin -flto; do
    if cc_accepts "$lto_f"; then
        lto_probe=yes
        break
    fi
done
if [ "$lto_probe" = yes ]; then
    check_config "HL_ENABLE_LTO=1"  "HL_OPT=-O2 HL_ENABLE_LTO=1 HL_ENABLE_CFI=0" ' -flto' ''
else
    printf '  skip  LTO: %s cannot do -flto (no flag to propagate)\n' "$probe_cc"
fi

# 4. Both together, since they travel by different mechanisms (KEEL_OPT vs
#    KEEL_EXTRA_CFLAGS) and could regress independently.
check_config "HL_OPT=-O0 + LTO" "HL_OPT=-O0 HL_ENABLE_LTO=1 HL_ENABLE_CFI=0" ' -O0 '  ''

# 4b. An explicitly selected alignment (Keel's KEEL_ALLOC_ALIGNMENT knob) must
#     reach Keel AND Hull's parse-time query: clearing the outer MAKEFLAGS for
#     the query must not drop what the operator chose. Before the knob was
#     forwarded, Keel got 4 and Hull 8 on every make. 4 is within every
#     allocator guarantee Keel knows (8 or more).
check_config "KEEL_ALLOC_ALIGNMENT=4" "HL_OPT=-O2 HL_ENABLE_LTO=0 HL_ENABLE_CFI=0 KEEL_ALLOC_ALIGNMENT=4" ' -O2 ' '' 4

# 5. CFI, only where the toolchain can actually do it. Hull's own probe refuses
#    -fsanitize=cfi-icall on anything but clang, and degrades to LTO-only with a
#    warning; asserting CFI flags on gcc would test the probe, not propagation.
cfi_probe=$(cc_accepts "-flto -fsanitize=cfi-icall" && echo yes || echo no)
if [ "$cfi_probe" = yes ]; then
    check_config "HL_ENABLE_CFI=1" "HL_OPT=-O2 HL_ENABLE_CFI=1" ' -fsanitize=cfi-icall' ''
    check_config "HL_ENABLE_CFI=1" "HL_OPT=-O2 HL_ENABLE_CFI=1" ' -fsplit-lto-unit' ''
else
    printf '  skip  CFI: %s cannot do -fsanitize=cfi-icall (Linux clang only)\n' "$probe_cc"
fi

if [ "$FAILED" -eq 0 ]; then
    echo "check-keel-flags: OK (Hull's flags and Keel's alignment reach every Keel TU group and Hull's Keel-including TUs)"
    exit 0
fi
echo "check-keel-flags: $FAILED failure(s)" >&2
exit 1
