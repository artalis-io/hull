#!/bin/sh
# check_release_toolchain.sh - refuse an artifact built by an unqualified
# toolchain (mk/toolchain.mk policy). Run by .github/workflows/release.yml on
# every cosmo artifact before it is uploaded.
#
#   check_release_toolchain.sh FILE...
#
# Fails when HL_TOOLCHAIN_EXPERIMENT is set in the environment, or when any FILE
# carries the HL-UNQUALIFIED-TOOLCHAIN marker the Makefile writes into the
# toolchain stamp of an experiment build (cmd_version.o / cmd_doctor.o, and so
# every archive or binary that links them). A cosmo build without the marker
# passed the Makefile's identity check, which has no other outcome.
#
# SPDX-License-Identifier: AGPL-3.0-or-later

fail=0
if [ -n "${HL_TOOLCHAIN_EXPERIMENT:-}" ]; then
    echo "::error::HL_TOOLCHAIN_EXPERIMENT is set: a release is never built with an unqualified toolchain" >&2
    fail=1
fi
[ "$#" -gt 0 ] || { echo "usage: $0 FILE..." >&2; exit 2; }
for f in "$@"; do
    if [ ! -f "$f" ]; then
        echo "::error::$f: missing" >&2
        fail=1
    elif LC_ALL=C grep -a -q 'HL-UNQUALIFIED-TOOLCHAIN' "$f"; then
        echo "::error::$f was built with an UNQUALIFIED toolchain (HL_TOOLCHAIN_EXPERIMENT); it cannot be released" >&2
        fail=1
    else
        echo "ok: $f carries no unqualified-toolchain stamp"
    fi
done
exit "$fail"
