#!/bin/sh
# E2E test: `hull build --no-compiler` - the compiler-free build path.
#
# Emits app_registry.o directly (obj_emit), extracts the bundled app_main.o +
# app_feature_registry-<rt>.o, and links with no C compiler. Builds a real app
# both ways (default + --no-compiler), runs each, and asserts identical serving
# behavior (the emitted registry + relocations must resolve at runtime: the
# embedded migration applies and embedded routes serve). Also checks the
# --with scope guard. See docs/compiler_free_build.md.
#
# Usage: sh tests/e2e_compiler_free.sh   /   make e2e-compiler-free
# Requires: an EMBED_PLATFORM=1 hull, cc (linker), curl.
#
# SPDX-License-Identifier: AGPL-3.0-or-later

set -u

SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="$SRCDIR/build/hull"
PASS=0
FAIL=0
WORKDIR=""
SERVER_PID=""

cleanup() {
    if [ -n "$SERVER_PID" ]; then
        kill "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
        SERVER_PID=""
    fi
    [ -n "$WORKDIR" ] && [ -d "$WORKDIR" ] && rm -rf "$WORKDIR"
}
trap cleanup EXIT INT TERM

assert() {
    msg="$1"; shift
    if "$@"; then echo "  ok  $msg"; PASS=$((PASS + 1));
    else echo "  FAIL $msg"; FAIL=$((FAIL + 1)); fi
}

# See tests/e2e_linker.sh for the full account: captured output must be passed
# as an ARGUMENT, never interpolated into a nested `sh -c`. Hull's own hints
# contain backticks, and an inner shell executes them - on a Windows runner that
# turned fragments of hull's output into commands. The same five-instance
# pattern lived here.
out_has() { printf '%s' "$2" | grep -qi -- "$1"; }
nm_has()  { nm "$2" 2>/dev/null | grep -q -- "$1"; }
str_eq()  { [ -n "$1" ] && [ "$1" = "$2" ]; }
bin_has() { LC_ALL=C grep -aqF -- "$1" "$2"; }

# --no-compiler is native-only (cosmo is dual-arch, unsupported in v1).
#
# This matched `hull version` output against *cosmo*, which can NEVER match:
# version.c prints "hull <version>" and nothing else - no platform string. So
# the guard was dead from the day it was written, and on a Windows runner the
# suite ran anyway and failed every native-toolchain assertion. Same shape as
# the file(1) probe fixed in #510: a check asking a question its input cannot
# answer. hull_is_ape reads the binary's magic, which cannot be reformatted
# out from under it.
. "$(dirname "$0")/lib/hull_rc.sh"
if hull_is_ape "$HULL"; then
    echo "SKIP: --no-compiler unsupported on cosmo/APE (dual-arch)"
    exit 0
fi

WORKDIR="$(mktemp -d)"
APP="$WORKDIR/hello"
cp -R "$SRCDIR/examples/hello" "$APP"
rm -f "$APP"/data.db* 2>/dev/null || true

PORT=8793

# Probe: a --no-compiler build needs an embedded platform lib. If this hull
# wasn't built EMBED_PLATFORM=1, skip cleanly (CI builds embedded).
probe="$($HULL build "$APP" --no-compiler --no-verify-platform -o "$WORKDIR/probe" 2>&1 || true)"
case "$probe" in
    *"platform library not embedded"*|*"cannot find libhull_platform.a"*)
        echo "SKIP: hull not built with EMBED_PLATFORM=1 (no platform lib to compose)"
        exit 0 ;;
esac

serve_and_check() {
    bin="$1"; label="$2"
    # Run in a fresh cwd so the app's data.db is new and the embedded migration
    # actually applies (proving a migrations/ registry entry resolves).
    run="$WORKDIR/run_$label"; mkdir -p "$run"
    ( cd "$run" && exec "$bin" -p "$PORT" --hull-no-sandbox ) >"$WORKDIR/$label.log" 2>&1 &
    SERVER_PID=$!
    sleep 2
    code="$(curl -s -m 5 -o "$WORKDIR/$label.body" -w '%{http_code}' "http://127.0.0.1:$PORT/" 2>/dev/null || true)"
    kill "$SERVER_PID" 2>/dev/null || true
    wait "$SERVER_PID" 2>/dev/null || true
    SERVER_PID=""
    assert "$label: serves HTTP 200" [ "$code" = "200" ]
    assert "$label: body has the hello message" grep -q "Hello from Hull" "$WORKDIR/$label.body"
    assert "$label: embedded migration applied" grep -q "applied: 001_init.sql" "$WORKDIR/$label.log"
}

echo "== compiler-free build (Lua) =="
$HULL build "$APP" --no-compiler --no-verify-platform -o "$WORKDIR/hello_nc" >"$WORKDIR/build_nc.log" 2>&1
assert "build --no-compiler succeeds" [ -x "$WORKDIR/hello_nc" ]
assert "build log shows the emit step" grep -q "emitting app_registry.o" "$WORKDIR/build_nc.log"
assert "binary exports hl_app_entries" nm_has hl_app_entries "$WORKDIR/hello_nc"
serve_and_check "$WORKDIR/hello_nc" "nc_lua"

echo "== default (compiler) build, same app =="
$HULL build "$APP" --no-verify-platform -o "$WORKDIR/hello_cc" >"$WORKDIR/build_cc.log" 2>&1
assert "default build succeeds" [ -x "$WORKDIR/hello_cc" ]
serve_and_check "$WORKDIR/hello_cc" "cc_lua"

echo "== both paths produced equivalent responses =="
# The body carries a live timestamp, so compare the stable message field.
msg_nc="$(grep -o 'Hello from Hull[^"]*' "$WORKDIR/nc_lua.body" 2>/dev/null || true)"
msg_cc="$(grep -o 'Hello from Hull[^"]*' "$WORKDIR/cc_lua.body" 2>/dev/null || true)"
assert "no-compiler message == compiler message" str_eq "$msg_nc" "$msg_cc"

echo "== compiler-free build (JS) =="
$HULL build "$APP" --runtime js --no-compiler --no-verify-platform -o "$WORKDIR/hello_nc_js" >"$WORKDIR/build_nc_js.log" 2>&1
if [ -x "$WORKDIR/hello_nc_js" ]; then
    serve_and_check "$WORKDIR/hello_nc_js" "nc_js"
else
    echo "  (skip JS: entry not built)"
fi

echo "== default is now the emit path; --with auto-falls back to the compiler =="
# The emit path is the default (Phase 3): a plain build emits, and a --with
# feature transparently falls back to the C compiler (it needs a generated
# feature registry) rather than erroring.
out_default="$($HULL build "$APP" --no-verify-platform -o "$WORKDIR/def" 2>&1 || true)"
assert "default build uses the emit path" out_has 'emitting app_registry' "$out_default"
out_with="$($HULL build "$APP" --with=gpu --no-verify-platform -o "$WORKDIR/nope" 2>&1 || true)"
assert "--with falls back to the C compiler" out_has 'using the C compiler' "$out_with"
out_cc="$($HULL build "$APP" --compiler=system --no-verify-platform -o "$WORKDIR/ccbin" 2>&1 || true)"
assert "--compiler=system forces the compiler path" out_has 'compiling with' "$out_cc"

echo "== a large embedded file builds and serves on both paths =="
# The C-compiler path (a --with feature, cosmo, --compiler) built the
# registry's C source as Lua strings, ~24 bytes of the tool VM's 64 MB heap
# per embedded byte, so it failed with "not enough memory" past ~2 MiB of
# embedded files; the emit path returned the object as a second in-heap copy.
# Both now write in C. 5 MiB is past the old C-path ceiling. The empty file
# and the quote / question mark in a name exercise the C source's encoding:
# the name must reach the binary exactly (a bad escape fails the compile or
# changes the name). Static serving does not answer that name, so it is
# looked up in the binary itself.
sha() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum | cut -d' ' -f1
    else shasum -a 256 | cut -d' ' -f1; fi
}
BIG="$WORKDIR/big"
cp -R "$APP" "$BIG"
rm -f "$BIG"/data.db* 2>/dev/null || true
mkdir -p "$BIG/static"
head -c 5242880 /dev/urandom > "$BIG/static/big.bin"
: > "$BIG/static/empty.txt"
printf 'quoted' > "$BIG/static/q\"x?.txt"
want="$(sha < "$BIG/static/big.bin")"
for mode in emit cc; do
    flags="--no-compiler"
    [ "$mode" = cc ] && flags="--compiler=system"
    rm -f "$WORKDIR/big_$mode"
    $HULL build "$BIG" $flags --no-verify-platform -o "$WORKDIR/big_$mode" \
        >"$WORKDIR/build_big_$mode.log" 2>&1
    assert "$mode: build with a 5 MiB static file succeeds" [ -x "$WORKDIR/big_$mode" ]
    if ! [ -x "$WORKDIR/big_$mode" ]; then
        tail -5 "$WORKDIR/build_big_$mode.log"
        continue
    fi
    run="$WORKDIR/run_big_$mode"; mkdir -p "$run"
    ( cd "$run" && exec "$WORKDIR/big_$mode" -p "$PORT" --hull-no-sandbox ) \
        >"$WORKDIR/big_$mode.srv.log" 2>&1 &
    SERVER_PID=$!
    sleep 2
    got="$(curl -s -m 20 "http://127.0.0.1:$PORT/static/big.bin" | sha)"
    ecode="$(curl -s -m 5 -o "$WORKDIR/big_$mode.empty" -w '%{http_code}' \
        "http://127.0.0.1:$PORT/static/empty.txt" 2>/dev/null || true)"
    kill "$SERVER_PID" 2>/dev/null || true
    wait "$SERVER_PID" 2>/dev/null || true
    SERVER_PID=""
    assert "$mode: the 5 MiB file is served byte for byte" str_eq "$got" "$want"
    assert "$mode: the empty file is served (200)" [ "$ecode" = "200" ]
    assert "$mode: the empty file is served empty" [ ! -s "$WORKDIR/big_$mode.empty" ]
    assert "$mode: a name with a quote and a ? is embedded exactly" \
        bin_has 'static/q"x?.txt' "$WORKDIR/big_$mode"
done

echo ""
echo "compiler-free e2e: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
