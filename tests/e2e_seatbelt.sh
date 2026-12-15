#!/bin/sh
# Q1 (hardware security assessment): Hull's REAL Seatbelt profile, checked
# against a live hull with sandbox_check(), not a hand-written profile. Each
# probe asks whether the running process may do something, without doing it.
# A control run under --no-sandbox must report "allow" for the same probes,
# so a profile that silently stopped applying fails here. Every probed path
# EXISTS: sandbox_check answers "deny" for a path that does not, even where
# the process may create it (creation is checked by doing it, below).
set -u
SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="${HULL:-$SRCDIR/build/hull}"
PASS=0; FAIL=0
pass() { echo "  PASS: $1"; PASS=$((PASS + 1)); }
fail() { echo "  FAIL: $1"; FAIL=$((FAIL + 1)); }

if [ "$(uname -s)" != "Darwin" ]; then
    echo "e2e_seatbelt: macOS only (skipped)"; exit 0
fi
case "$("$HULL" version 2>/dev/null)" in *cosmo*)
    echo "e2e_seatbelt: a cosmo build gets no Seatbelt (skipped)"; exit 0 ;; esac

W=$(cd "$(mktemp -d)" && pwd -P)   # the real path: Seatbelt matches it
PIDS=""
cleanup() { for p in $PIDS; do kill "$p" 2>/dev/null; done; rm -rf "$W"; }
trap cleanup EXIT

PROBE="$W/seatbelt_probe"
cc -o "$PROBE" "$SRCDIR/tests/seatbelt_probe.c" || { echo "probe build failed"; exit 1; }

# App A: serves HTTP, reads data/, writes out/, declares no outbound host.
A="$W/a"; mkdir -p "$A/data" "$A/out" "$A/.hull"
echo hi > "$A/data/a.txt"; echo secret > "$A/.hull/x"; echo o > "$A/out/old.txt"
cat > "$A/app.lua" <<'L'
app.manifest({ modules = { "hull/http-server@1", "hull/fs@1" },
               fs = { read = { "data/" }, write = { "out/" } } })
local fs = require("hull.fs")
app.get("/h", function(req, res) res:text("ok") end)
app.get("/create", function(req, res) res:text(tostring(fs.write("out/made.txt", "x"))) end)
L
# App B: the same with an outbound host.
B="$W/b"; mkdir -p "$B"
cat > "$B/app.lua" <<'L'
app.manifest({ modules = { "hull/http-server@1", "hull/http-client@1" },
               hosts = { "example.com" } })
app.get("/h", function(req, res) res:text("ok") end)
L
OUTSIDE="$W/outside.txt"; echo x > "$OUTSIDE"
# An existing file of the user's own, outside the app (never written).
HOMEFILE=""
for f in "$HOME/.ssh/known_hosts" "$HOME/.ssh/config" "$HOME/.gitconfig" "$HOME/.zshrc" "$HOME/.profile"; do
    [ -f "$f" ] && { HOMEFILE="$f"; break; }
done

# Distinct ports: two servers on one port meant probing the wrong process.
BASE=$((20000 + $$ % 20000))
start() {   # start APP_DIR PORT [flags...] -> sets SPID
    _d="$1"; _p="$2"; shift 2
    "$HULL" "$_d/app.lua" -p "$_p" -l debug "$@" > "$_d.log" 2>&1 &
    SPID=$!; PIDS="$PIDS $SPID"
    for _i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
        # Probe only THIS process once it serves; the sandbox applies before
        # it does (a sandboxed one logs it; --no-sandbox logs no applied line).
        if curl -s "http://127.0.0.1:$_p/h" >/dev/null 2>&1 && kill -0 "$SPID" 2>/dev/null; then
            case " $* " in *" --no-sandbox "*) return 0 ;; esac
            grep -q '\[sandbox\] applied' "$_d.log" && return 0
        fi
        sleep 0.25
    done
    echo "server $_d did not start: $(tail -3 "$_d.log")"; return 1
}
expect() {  # expect allow|deny PID OP [PATH] -- description
    _want="$1"; _pid="$2"; _op="$3"; shift 3
    _path=""; if [ "$1" != "--" ]; then _path="$1"; shift; fi
    shift; _desc="$*"
    if [ -n "$_path" ]; then "$PROBE" "$_pid" "$_op" "$_path" >/dev/null; else "$PROBE" "$_pid" "$_op" >/dev/null; fi
    _rc=$?
    _got=error; [ $_rc = 0 ] && _got=allow; [ $_rc = 1 ] && _got=deny
    [ "$_got" = "$_want" ] && pass "$_desc ($_want)" || fail "$_desc: want $_want, got $_got"
}

echo "=== Seatbelt: a sandboxed server ==="
PA=$BASE
start "$A" "$PA" || exit 1
P=$SPID
expect allow $P file-read-data "$A/data/a.txt" -- "read a granted file"
expect allow $P file-read-data "$A/app.lua"    -- "read the app's own source"
expect allow $P file-write-data "$A/out/old.txt" -- "write under a write grant"
[ "$(curl -s "http://127.0.0.1:$PA/create")" = true ] && [ -f "$A/out/made.txt" ] \
    && pass "create a new file under a write grant (done by the app)" \
    || fail "create a new file under a write grant"
expect deny  $P file-write-data "$A/data/a.txt" -- "write under a read-only grant"
expect deny  $P file-read-data "$A/.hull/x"    -- "read the app's reserved .hull"
expect deny  $P file-write-data "$A/.hull/x"   -- "write the app's reserved .hull"
expect deny  $P file-read-data "$OUTSIDE"      -- "read a file outside the app"
if [ -n "$HOMEFILE" ]; then
    expect deny $P file-read-data "$HOMEFILE"  -- "read a file in the home directory"
    expect deny $P file-write-data "$HOMEFILE" -- "write a file in the home directory"
else
    echo "  SKIP: no existing file in the home directory to probe"
fi
expect deny  $P process-fork                  -- "fork"
expect deny  $P "process-exec*" "/bin/sh"      -- "exec /bin/sh"
expect deny  $P network-outbound              -- "outbound network with no host declared"
expect deny  $P network-bind                  -- "bind after startup (#1226)"

echo "=== Seatbelt: outbound declared ==="
PB=$((BASE + 1))
start "$B" "$PB" || exit 1
expect allow $SPID network-outbound -- "outbound network with a host declared"
expect deny  $SPID process-fork     -- "fork (outbound declared)"

echo "=== Control: --no-sandbox (the probes can say allow) ==="
PC=$((BASE + 2))
start "$A" "$PC" --no-sandbox || exit 1
expect allow $SPID file-read-data "$OUTSIDE"             -- "control: read outside the app"
expect allow $SPID process-fork                         -- "control: fork"
expect allow $SPID file-read-data "$A/.hull/x"          -- "control: read .hull"

echo ""
echo "e2e_seatbelt: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
