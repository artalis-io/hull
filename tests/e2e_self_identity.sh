#!/bin/sh
# The process's own identity (cap/self.h): app.binary().sha256 of a BUILT
# binary equals the SHA-256 of its file, in both runners (serve_cli.c for an
# app.main-only app, serve.c for one with a route) and both runtimes, with the
# sandbox on; it is nil / null for an app run from source. app.process() and
# fs.stat's uid / gid agree with id(1). Needs the platform library (hull
# build); skipped on a cosmo APE and without one, like e2e_state_dir_built.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -eu
HULL_BIN="${HULL_BIN:-build/hull}"
case "$HULL_BIN" in /*) ;; *) HULL_BIN="$(pwd)/$HULL_BIN" ;; esac
. "$(dirname "$0")/lib/hull_rc.sh"
hull_rc_init "$HULL_BIN"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
out="$work/output"
fail() { echo "FAIL: $1"; cat "$out" 2>/dev/null || true; exit 1; }
line() { sed -n "s/^\(.*\[app\] \)\{0,1\}$1=\(.*\)$/\2/p" "$out" | head -1; }
sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1
    else shasum -a 256 "$1" | cut -d' ' -f1; fi
}
passed=0
port=$((20000 + $$ % 20000))
pass() { echo "PASS: $1"; passed=$((passed + 1)); }

# From source: no binary of the app's own, so no hash (never hull's).
for ext in lua js; do
    src="$work/src-$ext"; mkdir -p "$src"
    cp "tests/fixtures/self_identity/app.$ext" "$src/"
    echo probe > "$src/probe.txt"
    rc=$(cd "$src" && hull_run "$out" "$HULL_BIN" "app.$ext")
    [ "$rc" = 0 ] || fail "$ext from source: exit $rc"
    case "$(line sha256)" in nil|null) ;; *) fail "$ext from source: sha256 is $(line sha256)" ;; esac
    [ "$(line uid)" = "$(id -ru)" ] || fail "$ext from source: uid $(line uid) != $(id -ru)"
    [ "$(line euid)" = "$(id -u)" ] || fail "$ext from source: euid"
    [ "$(line gid)" = "$(id -rg)" ] || fail "$ext from source: gid"
    [ "$(line egid)" = "$(id -g)" ] || fail "$ext from source: egid"
    [ "$(line stat_uid)" = "$(id -u)" ] || fail "$ext from source: fs.stat uid $(line stat_uid)"
    [ -n "$(line stat_gid)" ] || fail "$ext from source: no fs.stat gid"
    [ -n "$(line version)" ] || fail "$ext from source: no version"
    pass "$ext app run from source: no binary hash; process ids and fs.stat owner match id(1)"
done

if hull_is_ape "$HULL_BIN"; then
    echo "SKIP: hull build of a native tool is not available on a cosmo/APE hull"
    echo "$passed self-identity end-to-end tests passed"
    exit 0
fi

# One probe build: without a platform library there is nothing more to test.
mkdir -p "$work/probe-src"; cp tests/fixtures/self_identity/app.lua "$work/probe-src/"
probe_rc=0
probe=$("$HULL_BIN" build --no-verify-platform -o "$work/probe" "$work/probe-src" 2>&1) || probe_rc=$?
if [ "$probe_rc" != 0 ]; then
    case "$probe" in
        *"platform library not embedded"*|*"cannot find libhull_platform.a"*)
            echo "SKIP: no platform library to compose (make platform, or an EMBED_PLATFORM=1 hull)"
            echo "$passed self-identity end-to-end tests passed"
            exit 0 ;;
    esac
    fail "probe build: $probe"
fi

for ext in lua js; do
    # serve_cli.c: app.main only.
    src="$work/cli-$ext"; mkdir -p "$src"
    cp "tests/fixtures/self_identity/app.$ext" "$src/"
    tool="$work/tool-$ext"
    "$HULL_BIN" build --no-verify-platform -o "$tool" "$src" > "$out" 2>&1 || fail "$ext: hull build"
    run="$work/run-$ext"; mkdir -p "$run"; echo probe > "$run/probe.txt"
    rc=$(cd "$run" && hull_run "$out" "$tool" --hull-no-verify-platform)
    [ "$rc" = 0 ] || fail "$ext built (app.main): exit $rc"
    want=$(sha256_of "$tool")
    [ "$(line sha256)" = "$want" ] || fail "$ext built (app.main): sha256 $(line sha256) != $want"
    [ "$(line again)" = true ] || fail "$ext built (app.main): a second call differs"
    [ "$(line uid)" = "$(id -ru)" ] || fail "$ext built: uid"
    [ "$(line stat_uid)" = "$(id -u)" ] || fail "$ext built: fs.stat uid"
    pass "$ext built app.main binary: app.binary().sha256 is the file's SHA-256 (sandbox on)"

    # serve.c: a route is registered; main returns 3 before serving.
    src="$work/srv-$ext"; mkdir -p "$src"
    cp "tests/fixtures/self_identity_serve/app.$ext" "$src/"
    tool="$work/srvtool-$ext"
    "$HULL_BIN" build --no-verify-platform -o "$tool" "$src" > "$out" 2>&1 || fail "$ext: hull build (serve)"
    rc=$(cd "$run" && hull_run "$out" "$tool" --hull-no-verify-platform --hull-p "$port")
    [ "$rc" = 3 ] || fail "$ext built (serve): exit $rc"
    want=$(sha256_of "$tool")
    [ "$(line sha256)" = "$want" ] || fail "$ext built (serve): sha256 $(line sha256) != $want"
    pass "$ext built server binary: app.binary().sha256 is the file's SHA-256 (sandbox on)"
done
echo "$passed self-identity end-to-end tests passed"
