#!/bin/sh
# Absolute, read-only fs grants (fs_policy.h HL_FS_ROOT_ABSOLUTE) under the
# kernel sandbox, both runtimes: a file under a granted directory and a
# granted file read, a sibling refused, the directory listed, a write into
# it refused; and the manifest refused when the grant is in fs.write.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -eu
HULL_BIN="${HULL_BIN:-build/hull}"
case "$HULL_BIN" in /*) ;; *) HULL_BIN="$(pwd)/$HULL_BIN" ;; esac
. "$(dirname "$0")/lib/hull_rc.sh"
hull_rc_init "$HULL_BIN"
work=$(mktemp -d); work=$(cd "$work" && pwd -P)
trap 'rm -rf "$work"' EXIT
out="$work/output"
fail() { echo "FAIL: $1"; cat "$out" 2>/dev/null || true; exit 1; }
line() { sed -n "s/^\(.*\[app\] \)\{0,1\}$1=\(.*\)$/\2/p" "$out" | head -1; }

ext="$work/ext"; mkdir -p "$ext/conf"
printf 'A' >"$ext/conf/a.json"; printf 'ONE' >"$ext/one.json"; printf 'SECRET' >"$ext/other.json"
n=0
for ext_name in lua js; do
    app="$work/app-$ext_name"; mkdir -p "$app"
    sed "s|@@DIR@@|$ext|g" "tests/fixtures/fs_absolute/app.$ext_name" >"$app/app.$ext_name"
    rc=$(cd "$app" && FS_ABS_DIR="$ext" hull_run "$out" "$HULL_BIN" "app.$ext_name")
    [ "$rc" = 0 ] || fail "$ext_name: exit $rc"
    [ "$(line conf)" = "A" ] || fail "$ext_name: a file under the granted directory (got '$(line conf)')"
    [ "$(line one)" = "ONE" ] || fail "$ext_name: the granted file (got '$(line one)')"
    case "$(line other)" in ERR*) ;; *) fail "$ext_name: a sibling no grant names was read: '$(line other)'" ;; esac
    [ "$(line list)" = 1 ] || fail "$ext_name: listing the granted directory (got '$(line list)')"
    case "$(line write)" in ERR*) ;; *) fail "$ext_name: a write into a read grant succeeded" ;; esac
    [ ! -e "$ext/conf/new.json" ] || fail "$ext_name: a file was written into the read grant"
    n=$((n + 1)); echo "PASS: $ext_name reads an absolute grant under the sandbox; a sibling and a write are refused"

    # In fs.write it is refused at load.
    sed -i.bak "s|write = { \"out/\" }|write = { \"$ext/conf/\" }|; s|write: \[\"out/\"\]|write: [\"$ext/conf/\"]|" "$app/app.$ext_name"
    rc=$(cd "$app" && FS_ABS_DIR="$ext" hull_run "$out" "$HULL_BIN" "app.$ext_name")
    [ "$rc" != 0 ] || fail "$ext_name: an absolute fs.write grant was accepted"
    grep -q 'absolute_write' "$out" || fail "$ext_name: no absolute_write refusal"
    n=$((n + 1)); echo "PASS: $ext_name an absolute fs.write grant fails the manifest"
done
echo "$n/4 absolute fs grant end-to-end tests passed"
