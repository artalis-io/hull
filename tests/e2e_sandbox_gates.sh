#!/bin/sh
# Release gates for the kernel sandbox (M1, hardware security assessment):
#   1. --require-kernel-sandbox refuses to start when the kernel sandbox cannot
#      be installed (a kernel without Landlock, simulated by tests/no_landlock.c);
#      without the flag the same host is refused unless --allow-degraded-sandbox.
#   2. MDWE is on in a running app after phase 2, and an attempt there to make
#      written memory executable is refused by the kernel (seccomp ends the
#      process; MDWE's own refusal is tests/sandbox_violation.c test_mdwe). A
#      --no-sandbox control shows the probe can succeed. Needs
#      `make HL_SANDBOX_TEST_HOOKS=1`; skipped otherwise.
# Linux only (native build). macOS: tests/e2e_seatbelt.sh.
set -u
SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="${HULL:-$SRCDIR/build/hull}"
PASS=0; FAIL=0; SKIP=0
pass() { echo "  PASS: $1"; PASS=$((PASS + 1)); }
fail() { echo "  FAIL: $1"; FAIL=$((FAIL + 1)); }
skip() { echo "  SKIP: $1"; SKIP=$((SKIP + 1)); }

if [ "$(uname -s)" != "Linux" ]; then
    echo "e2e_sandbox_gates: Linux only (skipped)"; exit 0
fi
case "$("$HULL" version 2>/dev/null)" in *cosmo*)
    echo "e2e_sandbox_gates: native Linux build only (skipped)"; exit 0 ;; esac

W=$(mktemp -d)
SPID=""
trap '[ -n "$SPID" ] && kill "$SPID" 2>/dev/null; rm -rf "$W"' EXIT

cat > "$W/main.lua" <<'L'
app.manifest({})
app.main(function() print("MAIN-RAN") return 7 end)
L

echo "=== Gate 1: no kernel sandbox can be installed (no Landlock) ==="
NL="$W/no_landlock"
if ! cc -o "$NL" "$SRCDIR/tests/no_landlock.c" 2>"$W/cc.log"; then
    fail "no_landlock.c did not build: $(head -2 "$W/cc.log")"
else
    "$NL" "$HULL" "$W/main.lua" --require-kernel-sandbox > "$W/g1a.log" 2>&1
    rc=$?
    if [ "$rc" != 0 ] && [ "$rc" != 7 ] && ! grep -q MAIN-RAN "$W/g1a.log" \
       && grep -q "Landlock filesystem confinement is unavailable" "$W/g1a.log"; then
        pass "--require-kernel-sandbox refuses to start without Landlock (main never ran)"
    else
        fail "--require-kernel-sandbox without Landlock: exit $rc ($(tail -2 "$W/g1a.log"))"
    fi
    "$NL" "$HULL" "$W/main.lua" > "$W/g1b.log" 2>&1
    rc=$?
    if [ "$rc" != 0 ] && [ "$rc" != 7 ] && ! grep -q MAIN-RAN "$W/g1b.log"; then
        pass "the default refuses to start without Landlock"
    else
        fail "default without Landlock: exit $rc ($(tail -2 "$W/g1b.log"))"
    fi
    "$NL" "$HULL" "$W/main.lua" --allow-degraded-sandbox > "$W/g1c.log" 2>&1
    rc=$?
    if [ "$rc" = 7 ] && grep -q DEGRADED "$W/g1c.log"; then
        pass "--allow-degraded-sandbox runs, reported DEGRADED"
    else
        fail "--allow-degraded-sandbox without Landlock: exit $rc ($(tail -2 "$W/g1c.log"))"
    fi
    "$NL" "$HULL" "$W/main.lua" --require-kernel-sandbox --allow-degraded-sandbox > "$W/g1d.log" 2>&1
    rc=$?
    if [ "$rc" != 0 ] && [ "$rc" != 7 ] && grep -q "contradicts --allow-degraded-sandbox" "$W/g1d.log"; then
        pass "--require-kernel-sandbox cannot be combined with --allow-degraded-sandbox"
    else
        fail "require + allow-degraded: exit $rc ($(tail -2 "$W/g1d.log"))"
    fi
fi

echo "=== Gate 2: MDWE after phase 2, in a running app ==="
cat > "$W/probe.lua" <<'L'
app.manifest({ modules = { "hull/http-server@1" } })
app.get("/h", function(req, res) res:text("ok") end)
app.get("/has", function(req, res) res:text(tostring(hull._test_sandbox ~= nil)) end)
app.get("/mdwe", function(req, res) res:text(tostring(hull._test_sandbox("mdwe"))) end)
app.get("/gain", function(req, res) res:text(tostring(hull._test_sandbox("exec_gain"))) end)
L
PORT=$((20000 + $$ % 20000))
start() {  # start PORT [flags...]
    _p="$1"; shift
    "$HULL" "$W/probe.lua" -p "$_p" -l debug "$@" > "$W/srv.$_p.log" 2>&1 &
    SPID=$!
    for _i in $(seq 1 40); do
        curl -s "http://127.0.0.1:$_p/h" >/dev/null 2>&1 && return 0
        sleep 0.25
    done
    return 1
}
start "$PORT" || { fail "probe server did not start: $(tail -3 "$W/srv.$PORT.log")"; SPID=""; }
if [ -n "$SPID" ]; then
    if [ "$(curl -s "http://127.0.0.1:$PORT/has")" != true ]; then
        kill "$SPID" 2>/dev/null; SPID=""
        skip "MDWE probe needs make HL_SANDBOX_TEST_HOOKS=1"
    else
        got=$(curl -s "http://127.0.0.1:$PORT/mdwe")
        KREL=$(uname -r | awk -F. '{ printf "%d", $1 * 100 + $2 }')
        if [ "$got" = 1 ]; then
            pass "PR_GET_MDWE is REFUSE_EXEC_GAIN in the running app"
        elif [ "$KREL" -lt 603 ]; then
            skip "kernel $(uname -r) predates MDWE (6.3)"
        else
            fail "PR_GET_MDWE in the running app: $got"
        fi
        grep -q "mdwe: on" "$W/srv.$PORT.log" && pass "the applied line reports mdwe: on" \
            || { [ "$KREL" -lt 603 ] || fail "the applied line does not report mdwe: on"; }
        curl -s -m 5 "http://127.0.0.1:$PORT/gain" > "$W/gain.out" 2>&1
        sleep 0.5
        if ! kill -0 "$SPID" 2>/dev/null; then
            wait "$SPID" 2>/dev/null; st=$?
            if [ "$st" -gt 128 ] && grep -q "pledge.* for mprotect" "$W/srv.$PORT.log"; then
                pass "an exec gain after phase 2 is refused by the kernel: the process ends (signal $((st - 128)), mprotect)"
            else
                fail "an exec gain: the process exited $st ($(tail -2 "$W/srv.$PORT.log"))"
            fi
        else
            fail "an exec gain after phase 2 was allowed: $(cat "$W/gain.out")"
            kill "$SPID" 2>/dev/null
        fi
        SPID=""
        start $((PORT + 1)) --no-sandbox || fail "control server did not start"
        got=$(curl -s "http://127.0.0.1:$((PORT + 1))/gain")
        [ "$got" = 0 ] && pass "control: without the sandbox the same exec gain succeeds" \
            || fail "control exec gain: $got"
        kill "$SPID" 2>/dev/null; SPID=""
    fi
fi

echo ""
echo "e2e_sandbox_gates: $PASS passed, $FAIL failed, $SKIP skipped"
[ "$FAIL" = 0 ]
