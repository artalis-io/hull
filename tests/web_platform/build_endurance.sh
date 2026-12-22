#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Run from the repository root with the composed CLI and an unused output path.
set -eu
out=${1:?supply an unused output path}
test ! -e "$out"
tmp=$(mktemp -d)
trap 'rm -f "$tmp/app.ts"; rmdir "$tmp"' EXIT
sed 's/"hull\/time@1"/"hull\/time@1","hull\/timers@1"/' examples/web_backend_ts/app.ts > "$tmp/app.ts"
cat tests/web_platform/endurance.ts >> "$tmp/app.ts"
HULL_TEST_LIFECYCLE=1 build/hull build --compiler=system --no-verify-platform -o "$out" "$tmp"
