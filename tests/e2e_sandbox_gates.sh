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
# A probe missing from the build is a skip locally, a failure where the caller
# built with the hooks and says so (CI: HULL_REQUIRE_TEST_HOOKS=1). A test step
# that re-ran make without the hook flags relinked a hull without them, and
# the gates were skipped silently.
hook_missing() {
    if [ "${HULL_REQUIRE_TEST_HOOKS:-0}" = 1 ]; then fail "$1 (HULL_REQUIRE_TEST_HOOKS=1)"
    else skip "$1"; fi
}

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
        hook_missing "MDWE probe needs make HL_SANDBOX_TEST_HOOKS=1"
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

echo "=== Gate 3: Landlock scopes, across the sandbox boundary (HULL PATCH 0009) ==="
# An outside peer, started before the server so it is outside its domain:
# it listens on an abstract unix socket and is the signal probe's target.
# The app declares an outbound host so pledge grants `unix` (the connect then
# reaches the Landlock scope, not the seccomp filter).
cat > "$W/scope.lua" <<'L'
app.manifest({ modules = { "hull/http-server@1", "hull/http-client@1" },
               hosts = { "example.com" } })
app.get("/h", function(req, res) res:text("ok") end)
app.get("/has", function(req, res) res:text(tostring(hull._test_sandbox ~= nil)) end)
app.get("/conn", function(req, res) res:text(tostring(hull._test_sandbox("abstract_connect", PEER_NAME))) end)
app.get("/sig", function(req, res) res:text(tostring(hull._test_sandbox("signal", PEER_PID))) end)
L
PEER="$W/scope_peer"; PNAME="hull-gate-$$"
if ! cc -o "$PEER" "$SRCDIR/tests/scope_peer.c" 2>"$W/cc3.log"; then
    fail "scope_peer.c did not build: $(head -2 "$W/cc3.log")"
else
    "$PEER" "$PNAME" > "$W/peer.out" 2>&1 &
    PPID_=$!
    for _i in $(seq 1 20); do grep -q ready "$W/peer.out" && break; sleep 0.1; done
    sed -i "s/PEER_NAME/\"$PNAME\"/; s/PEER_PID/$PPID_/" "$W/scope.lua"
    sstart() {  # sstart PORT [flags...]
        _p="$1"; shift
        "$HULL" "$W/scope.lua" -p "$_p" -l debug "$@" > "$W/scope.$_p.log" 2>&1 &
        SPID=$!
        for _i in $(seq 1 40); do
            curl -s "http://127.0.0.1:$_p/h" >/dev/null 2>&1 && return 0
            sleep 0.25
        done
        return 1
    }
    P3=$((PORT + 10))
    if ! sstart "$P3"; then
        fail "scope server did not start: $(tail -3 "$W/scope.$P3.log")"; SPID=""
    elif [ "$(curl -s "http://127.0.0.1:$P3/has")" != true ]; then
        kill "$SPID" 2>/dev/null; SPID=""
        hook_missing "scope probes need make HL_SANDBOX_TEST_HOOKS=1"
    else
        ABI=$(sed -n 's/.*landlock: abi \([0-9]*\).*/\1/p' "$W/scope.$P3.log" | head -1)
        if [ -z "$ABI" ] || [ "$ABI" -lt 6 ]; then
            grep -q "scopes: none" "$W/scope.$P3.log" \
                && skip "Landlock ABI ${ABI:-?} (before 6): no scopes, reported scopes: none" \
                || fail "Landlock ABI ${ABI:-?}: scopes not reported as none"
            kill "$SPID" 2>/dev/null; SPID=""
        else
            grep -q "scopes: unix+signal" "$W/scope.$P3.log" \
                && pass "Landlock ABI $ABI: the applied line reports scopes: unix+signal" \
                || fail "Landlock ABI $ABI: applied line $(grep -o 'scopes: [a-z+]*' "$W/scope.$P3.log")"
            got=$(curl -s "http://127.0.0.1:$P3/conn")
            [ "$got" = 1 ] && pass "connect to an outside abstract unix socket is refused (EPERM, the scope)" \
                || fail "abstract connect from the sandboxed app returned $got (want 1, EPERM)"
            curl -s -m 5 "http://127.0.0.1:$P3/sig" > /dev/null 2>&1
            sleep 0.5
            if ! kill -0 "$SPID" 2>/dev/null && grep -q "pledge.* for kill" "$W/scope.$P3.log"; then
                pass "a signal to an outside process is refused by the kernel (seccomp ends the process, kill)"
            else
                fail "a signal to an outside process was not refused ($(tail -2 "$W/scope.$P3.log"))"
                kill "$SPID" 2>/dev/null
            fi
            SPID=""
            kill -0 "$PPID_" 2>/dev/null && pass "the outside peer was not signalled away" \
                || fail "the outside peer is gone"
            if sstart $((P3 + 1)) --no-sandbox; then
                c=$(curl -s "http://127.0.0.1:$((P3 + 1))/conn"); g=$(curl -s "http://127.0.0.1:$((P3 + 1))/sig")
                [ "$c" = 0 ] && [ "$g" = 0 ] && pass "control: without the sandbox the connect and the signal succeed" \
                    || fail "control: connect $c, signal $g (want 0, 0)"
                kill "$SPID" 2>/dev/null; SPID=""
            else
                fail "control server did not start"
            fi
        fi
    fi
    kill "$PPID_" 2>/dev/null
fi

echo ""
echo "e2e_sandbox_gates: $PASS passed, $FAIL failed, $SKIP skipped"
[ "$FAIL" = 0 ]
