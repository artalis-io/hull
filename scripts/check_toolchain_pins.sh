#!/bin/sh
# check_toolchain_pins.sh - every copy of the cosmocc pin agrees with
# mk/toolchain.mk, the single source of truth.
#
# GitHub reads a workflow's `env:` before checkout and the build container's
# ARGs before the repo is in it, so those places repeat the version and the
# zip SHA-256. This check is what keeps them from drifting: it fails when any
# COSMOCC_VERSION / COSMOCC_SHA256 assignment in .github/ differs from the
# toolchain file, or when a cosmocc-<version>.zip URL in .github/ or docs/
# names another version. (Even a drifted download cannot build Hull: the
# Makefile's identity check refuses it. This keeps the failure early and named.)
#
# SPDX-License-Identifier: AGPL-3.0-or-later

cd "${HL_PINS_ROOT:-$(dirname "$0")/..}" || exit 2
ver=$(sed -n 's/^override  *HL_COSMOCC_VERSION *:= *//p' mk/toolchain.mk)
sha=$(sed -n 's/^override  *HL_COSMOCC_ZIP_SHA256 *:= *//p' mk/toolchain.mk)
[ -n "$ver" ] && [ -n "$sha" ] || { echo "mk/toolchain.mk: no HL_COSMOCC_VERSION / HL_COSMOCC_ZIP_SHA256" >&2; exit 2; }

fail=0
bad() { echo "toolchain pin drift: $*" >&2; fail=1; }

# KEY: value (workflow env) and ARG KEY=value (Dockerfile).
grep -rnE '(^|[[:space:]])(ARG[[:space:]]+)?COSMOCC_(VERSION|SHA256)[:=]' .github | \
while IFS= read -r line; do
    val=$(printf '%s\n' "$line" | sed -E 's/.*COSMOCC_(VERSION|SHA256)[:=][[:space:]]*//; s/[[:space:]"]*$//; s/^"//')
    case $line in
        *COSMOCC_VERSION*) want=$ver ;;
        *)                 want=$sha ;;
    esac
    case $val in
        *'$'*|*'{'*) ;;    # a reference to another variable, not a pin
        "$want") ;;
        *) echo "toolchain pin drift: $line (mk/toolchain.mk says $want)" >&2; echo x ;;
    esac
done | grep -q x && fail=1

# Literal versioned zip names. A historical record that names the version it
# measured is not a pin: list it here.
HISTORICAL='docs/cosmocc_windows_wedge_upstream_report.md'
for f in $(grep -rlE 'cosmocc-[0-9]+\.[0-9]+\.[0-9]+\.zip' .github docs 2>/dev/null); do
    case " $HISTORICAL " in *" $f "*) continue ;; esac
    for v in $(grep -oE 'cosmocc-[0-9]+\.[0-9]+\.[0-9]+\.zip' "$f" | sort -u); do
        [ "$v" = "cosmocc-$ver.zip" ] || bad "$f names $v (mk/toolchain.mk says $ver)"
    done
done

[ "$fail" = 0 ] && echo "toolchain pins: all copies match cosmocc $ver"
exit "$fail"
