#!/bin/sh
# e2e_build_flavor.sh - `hull build --flavor` (pure-compute as a PRESET).
#
# (docs/keel_feature.md): `pure-compute` is no longer a pre-built
# platform lib -- it is a build.lua PRESET on the DEFAULT composable base, which
# drops HTTP/TLS/Keel and composes each back per app. So the flavor is a
# validation contract (reject any HTTP/TLS app) and the size payoff comes from
# the composable base itself. This proves:
#   1. unknown flavor is rejected with the valid list
#   2. an HTTP app is rejected at BUILD time under --flavor=pure-compute
#      (resolver validates against the flavor's cleared caps)
#   3. a valid pure-compute app builds, runs, and returns app.main's exit code
#   4. --flavor=auto infers pure-compute for an app.main app
#   5. on a Keel+TLS-less base (the composable release base), a compute app
#      links ZERO Keel + ZERO mbedTLS -- the real payoff.
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
HULL="$ROOT/build/hull"

# Both hull and the apps it produces are APEs. On Windows an APE reports its
# exit status shifted and a POSIX shell reads 0 for every outcome
# (jart/cosmopolitan#1521), so "unknown flavor should error" could not tell a
# rejection from an acceptance, and "app should exit 7" could not see the 7.
. "$(dirname "$0")/lib/hull_rc.sh"
. "$(dirname "$0")/lib/hull_nm.sh"
hull_rc_init "$HULL"
HULL_RC_TMP="${TMPDIR:-/tmp}/hull_flavor_rc.$$"

[ -x "$HULL" ] || { echo "SKIP: $HULL not built"; exit 0; }
# This suite is cosmo-EXEMPT: a fat APE keeps every composable subsystem
# in-base, so there is no flavor axis here to test. The skip existed already -
# it just never fired, because it matched file(1) output for *cosmo*|*APE* and
# file(1) on Windows calls an APE a "DOS/MBR boot sector". So the suite ran, on
# a hull that cannot link the app it then tries to execute, and reported
# "pure-compute app should exit 7, got 127" - 127 being hull_rc finding no
# binary to run, because the build above it had failed unnoticed.
#
# #501 fixed the identical probe in the five feature-* suites; this one was
# missed. hull_is_ape is that fix factored out.
if hull_is_ape "$HULL"; then
    echo "SKIP: cosmo keeps everything in-base (fat APE)"; exit 0
fi

WORK=$(mktemp -d)
# ONE trap: a second `trap ... EXIT` REPLACES this one rather than adding to it,
# so the two written separately meant $HULL_RC_TMP was never cleaned up.
trap 'rm -rf "$WORK"; rm -f "$HULL_RC_TMP"' EXIT
fail() { echo "FAIL: $1"; exit 1; }
pass() { echo "  ok: $1"; }

# ── 1. unknown flavor ──────────────────────────────────────────────────
mkdir -p "$WORK/pc"
printf 'app.manifest({ modules = {} })\napp.main(function() return 7 end)\n' > "$WORK/pc/app.lua"
if [ "$(hull_run "$HULL_RC_TMP" "$HULL" build --no-verify-platform --flavor=bogus "$WORK/pc" -o "$WORK/pc/x")" = 0 ]; then
    fail "unknown flavor should error"
fi
out=$(cat "$HULL_RC_TMP")
echo "$out" | grep -q "unknown build flavor 'bogus'" || fail "unknown-flavor message missing: $out"
echo "$out" | grep -q "pure-compute" || fail "unknown-flavor should list valid flavors"
pass "unknown flavor rejected with valid list"

# ── 2. forbidden module rejected at build time (validation preset) ─────
mkdir -p "$WORK/srv"
printf 'app.manifest({ modules = { "hull/http-server@1" } })\napp.get("/", function(req, res) res:text("hi") end)\n' > "$WORK/srv/app.lua"
if [ "$(hull_run "$HULL_RC_TMP" "$HULL" build --no-verify-platform --flavor=pure-compute "$WORK/srv" -o "$WORK/srv/x")" = 0 ]; then
    fail "pure-compute build of an http-server app should be rejected"
fi
out=$(cat "$HULL_RC_TMP")
echo "$out" | grep -q "HL_ENABLE_HTTP_SERVER" || fail "expected HTTP_SERVER rejection: $out"
pass "forbidden module (hull/http-server) rejected at build time"

# ── 3. pure-compute app builds + runs on the default base ──────────────
if ! out=$("$HULL" build --no-verify-platform --flavor=pure-compute "$WORK/pc" -o "$WORK/pc/app" 2>&1); then
    fail "pure-compute x runtime should build: $out"
fi
rc=$(hull_rc "$WORK/pc/app")
[ "$rc" = 7 ] || fail "pure-compute app should exit 7, got $rc"
pass "pure-compute (preset) builds on the default base + runs (exit 7)"

# ── 3a. the same in JS: the JS runtime's base objects link without the web
# bindings. hl_js_entry_park (runtime/js/async.c) calls into the web layer's
# multipart reader (hl_js_drop_unwaited_read); a compute app composes no web
# bindings, so only the base's weak default (http_weakstub.c) can satisfy it.
# Missing it, every JS compute app failed to link (combined-candidate
# qualification, the HL_ENABLE_HTTP=0 leg).
mkdir -p "$WORK/pcjs"
printf 'import { app } from "hull:app";\napp.manifest({ modules: [] });\napp.main(() => 7);\n' > "$WORK/pcjs/app.js"
if ! out=$("$HULL" build --no-verify-platform --flavor=pure-compute "$WORK/pcjs" -o "$WORK/pcjs/app" 2>&1); then
    fail "pure-compute JS app should build (web-binding references need the base's weak defaults): $out"
fi
rc=$(hull_rc "$WORK/pcjs/app")
[ "$rc" = 7 ] || fail "pure-compute JS app should exit 7, got $rc"
pass "pure-compute JS app links without the web bindings + runs (exit 7)"

# ── 3b. a built CLI binary's bare arguments are the app's ──────────────
# A built binary takes no entry argument, so `./app alpha -x` hands the app
# ["alpha", "-x"]. Both entry points: the Keel-free runner (serve_cli.c, a
# compute app) and the server one (serve.c, an http-server app with app.main).
# Each used to take "alpha" as an entry path and fail with "app context init
# failed".
ARGS_MAIN='app.main(function(ctx) if ctx.args[1] == "alpha" and ctx.args[2] == "-x" and #ctx.args == 2 then return 0 end return 3 end)'
mkdir -p "$WORK/args_cli" "$WORK/args_srv"
printf 'app.manifest({ modules = {} })\n%s\n' "$ARGS_MAIN" > "$WORK/args_cli/app.lua"
printf 'app.manifest({ modules = { "hull/http-server@1" } })\n%s\n' "$ARGS_MAIN" > "$WORK/args_srv/app.lua"
for d in args_cli args_srv; do
    out=$("$HULL" build --no-verify-platform "$WORK/$d" -o "$WORK/$d/app" 2>&1) \
        || fail "$d should build: $out"
    rc=$(hull_rc "$WORK/$d/app" alpha -x)
    [ "$rc" = 0 ] || fail "$d: './app alpha -x' should give the app [alpha, -x] (exit 0), got $rc"
done
pass "a built binary passes bare arguments to app.main (both entry points)"

# An option Hull does not take starts the app's arguments too: a built CLI
# tool must be able to have a --help of its own - and --verbose / --json,
# which only hull's command dispatcher reads. The app answers 5, not 0: Hull's
# own usage also exits 0, so 0 could not tell the two apart. Both entry points:
# the Keel-free runner (serve_cli.c) and the server one (serve.c).
HELP_MAIN='app.main(function(ctx) if (ctx.args[1] == "--help" or ctx.args[1] == "--verbose") and ctx.args[2] == "x" and #ctx.args == 2 then return 5 end return 3 end)'
mkdir -p "$WORK/help_cli" "$WORK/help_srv"
printf 'app.manifest({ modules = {} })\n%s\n' "$HELP_MAIN" > "$WORK/help_cli/app.lua"
printf 'app.manifest({ modules = { "hull/http-server@1" } })\n%s\n' "$HELP_MAIN" > "$WORK/help_srv/app.lua"
for d in help_cli help_srv; do
    out=$("$HULL" build --no-verify-platform "$WORK/$d" -o "$WORK/$d/app" 2>&1) \
        || fail "$d should build: $out"
    for flag in --help --verbose; do
        rc=$(hull_rc "$WORK/$d/app" "$flag" x)
        [ "$rc" = 5 ] || fail "$d: './app $flag x' should give the app [$flag, x] (exit 5), got $rc"
    done
done
pass "a built binary passes --help / --verbose to app.main (both entry points)"

# A built binary runs the migrations it was built with, and no others. With
# none embedded it used to fall back to <cwd>/migrations, so whatever SQL had
# been put beside the binary ran at start - past --verify-sig, on the app's
# connection. The planted migration must not run (the app exits 9 if it did).
mkdir -p "$WORK/mig_app"
printf 'app.manifest({ modules = { "hull/db@1" } })\nlocal db = require("hull.db").default()\napp.main(function() local n = db.query("SELECT count(*) AS n FROM sqlite_master WHERE name = ?", { "planted" })[1].n return n == 0 and 0 or 9 end)\n' \
    > "$WORK/mig_app/app.lua"
out=$("$HULL" build --no-verify-platform "$WORK/mig_app" -o "$WORK/mig_app/app" 2>&1) \
    || fail "mig_app should build: $out"
mkdir -p "$WORK/mig_app/migrations"
echo "CREATE TABLE planted (x INTEGER);" > "$WORK/mig_app/migrations/001_plant.sql"
rc=$(cd "$WORK/mig_app" && hull_rc ./app --hull-d plant.db)
[ "$rc" = 0 ] || fail "a built binary ran a migration from its working directory (exit $rc)"
pass "a built binary runs no migration it was not built with"

# A top-level require of a module the manifest does not declare is refused by
# the Keel-free runner too. It resolves modules through the app context, which
# never checked what the top level had loaded before the set was wired, so a
# built app.main app could use any module it did not declare. Refused at build
# or at start; the body must not run (it would exit 9).
mkdir -p "$WORK/undecl_cli"
printf 'local c = require("hull.crypto")\napp.manifest({ modules = {} })\napp.main(function() return 9 end)\n' \
    > "$WORK/undecl_cli/app.lua"
if "$HULL" build --no-verify-platform "$WORK/undecl_cli" -o "$WORK/undecl_cli/app" >/dev/null 2>&1; then
    rc=$(hull_rc "$WORK/undecl_cli/app")
    [ "$rc" != 9 ] && [ "$rc" != 0 ] \
        || fail "an undeclared top-level require should stop a built app.main app, got exit $rc"
fi
pass "a built app.main app cannot use a module it did not declare"

# ── 4. --flavor=auto infers pure-compute for an app.main app ───────────
out=$("$HULL" build --no-verify-platform --flavor=auto "$WORK/pc" -o "$WORK/pc/auto" 2>&1) \
    || fail "auto build failed: $out"
echo "$out" | grep -q "auto selected 'pure-compute'" \
    || fail "auto should select pure-compute for an app.main app: $out"
rc=$(hull_rc "$WORK/pc/auto")
[ "$rc" = 7 ] || fail "auto-selected pure-compute app should exit 7, got $rc"
pass "--flavor=auto -> pure-compute selection builds + runs"

# ── 5. THE PAYOFF: a compute app on a Keel+TLS-less base links zero Keel/mbedTLS ─
# pure-compute's size win now comes from the composable base, not a flavor lib.
# Build a Keel-less + TLS-less base (the release's SLIM base minus SQLite) and a
# compute app on it (a non-embedded hull falls back to build/libhull_platform.a);
# assert the drop. The base sub-build fingerprint-purges build/hull + the feature
# archives, so stash + restore them. nm required.
command -v nm >/dev/null 2>&1 || { echo "PASS: e2e_build_flavor (nm absent; skipped drop check)"; exit 0; }
S=$(mktemp -d)
cp "$HULL" "$S/hull"; cp "$ROOT"/build/libhull_feature-*.a "$S/" 2>/dev/null || true
restore() { cp "$S/hull" "$ROOT/build/hull" 2>/dev/null || true
            cp "$S"/libhull_feature-*.a "$ROOT/build/" 2>/dev/null || true; rm -rf "$S"; }
make -C "$ROOT" platform HL_KEEL_FEATURE=1 HL_TLS_FEATURE=1 >/dev/null 2>&1 \
    || { restore; echo "SKIP: could not build the Keel+TLS-less base (no system cc?)"; exit 0; }
restore
out=$("$HULL" build --no-verify-platform --flavor=pure-compute "$WORK/pc" -o "$WORK/pc/slim" 2>&1) \
    || { echo "$out"; fail "pure-compute app on the Keel+TLS-less base should build"; }
# The two absence checks below are only meaningful if nm READ this binary.
hull_nm_readable "$WORK/pc/slim" || true
k=$(nm "$WORK/pc/slim" 2>/dev/null | grep -cE ' [Tt] _?kl_' || true)
m=$(nm "$WORK/pc/slim" 2>/dev/null | grep -cE ' [Tt] _?mbedtls_ssl_handshake' || true)
[ "$k" = 0 ] || fail "compute app on the Keel-less base should carry no Keel (got $k)"
[ "$m" = 0 ] || fail "compute app on the TLS-less base should carry no mbedTLS (got $m)"
rc=$(hull_rc "$WORK/pc/slim")
[ "$rc" = 7 ] || fail "the Keel/TLS-less pure-compute app should still exit 7, got $rc"
# Leave build/ as a full base again for any following target. This flag flip back to
# the default config makes the sentinel purge build/hull; `make platform` alone rebuilds
# only the platform LIB, not the binary, leaving following targets (e2e-ca-bundle,
# e2e-project-discovery, ...) to relink a stale/incomplete build/hull from the mutable
# tree. Build the DEFAULT target so build/hull is fully rebuilt + correct.
make -C "$ROOT" >/dev/null 2>&1 || true
pass "compute app on a Keel+TLS-less base drops Keel + mbedTLS entirely (0/0) + runs"

echo "PASS: e2e_build_flavor"
