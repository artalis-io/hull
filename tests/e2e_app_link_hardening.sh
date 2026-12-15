#!/bin/sh
# H5 (hardware security assessment): a `hull build` app is PIE with full
# RELRO (BIND_NOW) and a non-executable stack because Hull ASKS for them, not
# because the distribution's cc happens to default to them.
#
# The link runs with a `cc` first on PATH that defaults the other way
# (-no-pie, -z norelro, -z lazy, -z execstack, -fno-PIE). Without the explicit
# flags the app came out non-PIE, partial RELRO, with an executable stack - and
# aborted at start, the sandbox refusing the stack's PROT_EXEC. With them it is
# hardened and runs. Linux (ELF) only; skipped elsewhere and on a cosmo hull.
set -u
SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="${HULL:-$SRCDIR/build/hull}"
PASS=0; FAIL=0
pass() { echo "  PASS: $1"; PASS=$((PASS + 1)); }
fail() { echo "  FAIL: $1"; FAIL=$((FAIL + 1)); }

if [ "$(uname -s)" != "Linux" ]; then
    echo "e2e_app_link_hardening: Linux only (skipped)"; exit 0
fi
case "$("$HULL" version 2>/dev/null)" in *cosmo*)
    echo "e2e_app_link_hardening: native build only (skipped)"; exit 0 ;; esac
REAL_CC=$(command -v cc || command -v gcc || command -v clang || true)
if [ -z "$REAL_CC" ]; then
    echo "e2e_app_link_hardening: no system cc (skipped)"; exit 0
fi

W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
mkdir -p "$W/app" "$W/bin"
cat > "$W/app/app.lua" <<'L'
app.manifest({})
app.main(function() return 0 end)
L
# A cc whose defaults are the weak ones; Hull's explicit flags come later on
# the command line and must win. That includes no CET / BTI marking (Ubuntu's
# gcc marks by default, most toolchains do not).
case "$(uname -m)" in
    x86_64)        NOMARK="-fcf-protection=none" ;;
    aarch64|arm64) NOMARK="-mbranch-protection=none" ;;
    *)             NOMARK="" ;;
esac
cat > "$W/bin/cc" <<C
#!/bin/sh
exec "$REAL_CC" -no-pie -fno-PIE -Wl,-z,norelro -Wl,-z,lazy -Wl,-z,execstack $NOMARK "\$@"
C
chmod +x "$W/bin/cc"

echo "=== a hull build app on a cc that defaults to no hardening ==="
if ! PATH="$W/bin:$PATH" "$HULL" build "$W/app" -o "$W/app/out" --no-verify-platform \
        > "$W/build.log" 2>&1; then
    fail "hull build failed: $(tail -3 "$W/build.log")"
else
    pass "hull build linked through the weak cc"
    ( cd "$W/app" && ./out ) > "$W/run.log" 2>&1
    rc=$?
    [ "$rc" = 0 ] && pass "the app runs (exit 0) under the sandbox" \
        || fail "the app exited $rc: $(tail -2 "$W/run.log")"
    sh "$SRCDIR/scripts/check_hardening.sh" "$W/app/out" > "$W/check.log" 2>&1
    for p in "PIE / ASLR" "RELRO " "BIND_NOW" "NX stack"; do
        if grep -F "[PASS] $p" "$W/check.log" >/dev/null; then
            pass "$p"
        else
            fail "$p: $(grep -F "$p" "$W/check.log" | head -1)"
        fi
    done
fi

# H1: the app's own object (compiled by the system cc here) carries the CET /
# BTI marking, so an app whose platform archive is marked keeps the note. Only
# meaningful where hull itself has it (a toolchain and a tree that mark).
note() { readelf -n "$1" 2>/dev/null | grep -E 'x86 feature:|AArch64 feature:' | head -1; }
HULL_NOTE=$(note "$HULL")
if command -v readelf >/dev/null 2>&1 && [ -n "$HULL_NOTE" ]; then
    echo ""
    echo "=== CET / BTI marking through --compiler=system ==="
    if ! PATH="$W/bin:$PATH" "$HULL" build "$W/app" -o "$W/app/out2" --compiler=system --no-verify-platform \
            > "$W/build2.log" 2>&1; then
        fail "hull build --compiler=system failed: $(tail -3 "$W/build2.log")"
    else
        APP_NOTE=$(note "$W/app/out2")
        if [ "$APP_NOTE" = "$HULL_NOTE" ]; then
            pass "the app carries hull's marking ($APP_NOTE)"
        else
            fail "the app's marking '$APP_NOTE' differs from hull's '$HULL_NOTE'"
        fi
    fi
fi

echo ""
echo "e2e_app_link_hardening: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
