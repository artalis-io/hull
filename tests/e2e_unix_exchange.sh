#!/bin/sh
# e2e_unix_exchange.sh: hull/net/unix-socket - one request / response exchange over a
# Unix-domain socket the manifest's net.unix_socket.paths declares. An app.main app,
# sandboxed, against a small python3 server:
#   - a wildcard entry (".../w/*/whole.sock") answers JSON and closes: the
#     bytes come back and parse;
#   - an app-relative entry echoes the request it read to EOF;
#   - an "@state/" entry answers;
#   - a path no entry admits is refused, coded denied;
#   - a wildcard match through a symbolic link is refused, coded denied;
#   - a wildcard component starting with '.' is refused, coded denied;
#   - an answer longer than max_bytes fails coded too_large;
#   - a server that never answers fails coded timeout;
#   - a server that answers but never closes fails coded timeout;
#   - a declared socket nothing listens on fails coded connect_failed;
#   - an entry with a partial "*" refuses the app at load;
#   - an app without net.unix_socket.paths cannot import hull/net/unix-socket.
# Both runtimes.
#
# SPDX-License-Identifier: AGPL-3.0-or-later

set -e

HULL="${HULL:-build/hull}"
PASS=0
FAIL=0
pass() { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $1 (got: $2)"; }

if ! command -v python3 >/dev/null 2>&1; then
    echo "SKIP: e2e_unix_exchange needs python3 for the socket server"
    exit 0
fi

HULL=$(cd "$(dirname "$HULL")" && pwd)/$(basename "$HULL")
# Short: a socket path is at most 103 bytes (macOS).
T=$(mktemp -d /tmp/hux.XXXXXX)
T=$(cd "$T" && pwd -P)
SERVER_PID=""
cleanup() {
    if [ -n "$SERVER_PID" ]; then
        kill "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
    [ -n "$KEEP" ] && echo "kept $T" || rm -rf "$T"
}
trap cleanup EXIT

# One listener thread per "path=mode", one thread per connection:
#   json  answer a JSON document and close
#   echo  read to EOF, answer "got:<what was read>" and close
#   big   answer 200000 bytes and close
#   mute  read nothing, answer nothing, hold the connection
#   drip  answer a few bytes, then hold the connection open
cat > "$T/uds.py" <<'EOF2'
import os, socket, sys, threading, time
def serve(c, mode):
    try:
        if mode == "json":
            c.sendall(b'{"pair":"tp0","healthy":true,"n":42}')
        elif mode == "echo":
            data = b""
            while True:
                b = c.recv(4096)
                if not b:
                    break
                data += b
            c.sendall(b"got:" + data)
        elif mode == "big":
            c.sendall(b"x" * 200000)
        elif mode == "mute":
            time.sleep(30)
        elif mode == "drip":
            c.sendall(b'{"partial":')
            time.sleep(30)
    except OSError:
        pass
    finally:
        c.close()
def listen(path, mode):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.bind(path)
    s.listen(16)
    while True:
        c, _ = s.accept()
        threading.Thread(target=serve, args=(c, mode), daemon=True).start()
for spec in sys.argv[2:]:
    p, m = spec.split("=")
    try:
        os.unlink(p)
    except FileNotFoundError:
        pass
    threading.Thread(target=listen, args=(p, m), daemon=True).start()
time.sleep(0.3)
open(sys.argv[1], "w").close()
threading.Event().wait()
EOF2

W="$T/w"
STATE="$T/state"
mkdir -m 700 "$STATE"
mkdir -p "$W/a" "$W/big" "$W/mute" "$W/drip" "$W/none" "$W/.hid"
for rt in lua js; do mkdir -p "$T/$rt/run"; done

python3 "$T/uds.py" "$T/up" "$W/a/whole.sock=json" "$W/big/whole.sock=big" \
    "$W/mute/whole.sock=mute" "$W/drip/whole.sock=drip" "$W/.hid/whole.sock=json" \
    "$T/lua/run/echo.sock=echo" "$T/js/run/echo.sock=echo" "$STATE/st.sock=json" &
SERVER_PID=$!
i=0
while [ ! -e "$T/up" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
# A link the wildcard would match: $W/lnk -> $W/a
ln -s a "$W/lnk"

cat > "$T/lua/app.lua" <<EOF2
local app = require("hull.app")
app.manifest({
    modules = { "hull/net/unix-socket@1", "hull/json@1", "hull/log@1" },
    state = { name = "hux" },
    net = { unix_socket = { paths = { "$W/*/whole.sock", "run/echo.sock", "@state/st.sock" } } },
})
local unix = require("hull.net.unix-socket")
local json = require("hull.json")
local log = require("hull.log")
local function show(tag, ok, body, err, code)
    if not ok then
        local m = tostring(body)
        log.info("R " .. tag .. " raise " .. (m:match("^%[hull:([%w_]+)%] ") or ("none " .. m)))
    elseif body == nil then
        log.info("R " .. tag .. " fail " .. tostring(code))
    else
        log.info("R " .. tag .. " ok " .. body)
    end
end
app.main(function(ctx)
    local ok, body = pcall(unix.exchange, "$W/a/whole.sock")
    if ok and body then
        local d = json.decode(body)
        log.info("R json ok " .. tostring(d.pair) .. " " .. tostring(d.healthy) .. " " .. tostring(d.n))
    else
        show("json", ok, body)
    end
    show("echo", pcall(unix.exchange, "run/echo.sock", { request = "ping-lua" }))
    show("state", pcall(unix.exchange, "@state/st.sock"))
    show("undeclared", pcall(unix.exchange, "$T/other.sock"))
    show("link", pcall(unix.exchange, "$W/lnk/whole.sock"))
    show("hidden", pcall(unix.exchange, "$W/.hid/whole.sock"))
    show("big", pcall(unix.exchange, "$W/big/whole.sock", { max_bytes = 65536 }))
    show("mute", pcall(unix.exchange, "$W/mute/whole.sock", { timeout_ms = 400 }))
    show("drip", pcall(unix.exchange, "$W/drip/whole.sock", { timeout_ms = 400 }))
    show("none", pcall(unix.exchange, "$W/none/whole.sock"))
    return 0
end)
EOF2

cat > "$T/js/app.js" <<EOF2
import { app } from "hull:app";
import { unixSocket as unix } from "hull:net:unix-socket";
import { log } from "hull:log";
app.manifest({
    modules: ["hull/net/unix-socket@1", "hull/log@1"],
    state: { name: "hux" },
    net: { unixSocket: { paths: ["$W/*/whole.sock", "run/echo.sock", "@state/st.sock"] } },
});
const show = async (tag, path, opts) => {
    try {
        const r = await unix.exchange(path, opts);
        log.info(\`R \${tag} ok \${r.text}\`);
    } catch (e) {
        log.info(\`R \${tag} \${e.code === "denied" ? "raise" : "fail"} \${(e && e.code) || ("none " + e)}\`);
    }
};
app.main(async () => {
    try {
        const r = await unix.exchange("$W/a/whole.sock");
        const d = JSON.parse(r.text);
        log.info(\`R json ok \${d.pair} \${d.healthy} \${d.n} \${r.bytes.byteLength}\`);
    } catch (e) {
        log.info(\`R json fail \${e.code} \${e}\`);
    }
    await show("echo", "run/echo.sock", { request: "ping-js" });
    await show("state", "@state/st.sock");
    await show("undeclared", "$T/other.sock");
    await show("link", "$W/lnk/whole.sock");
    await show("hidden", "$W/.hid/whole.sock");
    await show("big", "$W/big/whole.sock", { maxBytes: 65536 });
    await show("mute", "$W/mute/whole.sock", { timeoutMs: 400 });
    await show("drip", "$W/drip/whole.sock", { timeoutMs: 400 });
    await show("none", "$W/none/whole.sock");
    return 0;
});
EOF2

line() { grep "R $2 " "$1" | head -1 | sed 's/.*R [a-z]* //'; }

for rt in lua js; do
    echo "-- $rt --"
    log="$T/$rt.log"
    ( cd "$T/$rt" && HULL_STATE_DIR="$STATE" "$HULL" "app.$rt" > "$log" 2>&1 ) || true
    got=$(line "$log" json)
    case "$got" in
        "ok tp0 true 42"*) pass "$rt: a wildcard entry's socket answers JSON" ;;
        *) fail "$rt: a wildcard entry's socket answers JSON" "$got $(tail -3 "$log" | tr '\n' ' ')" ;;
    esac
    got=$(line "$log" echo)
    [ "$got" = "ok got:ping-$rt" ] && pass "$rt: the request is written and read to EOF" \
        || fail "$rt: the request is written and read to EOF" "$got"
    got=$(line "$log" state)
    case "$got" in "ok {\"pair\""*) pass "$rt: an @state/ socket answers" ;;
        *) fail "$rt: an @state/ socket answers" "$got" ;; esac
    got=$(line "$log" undeclared)
    [ "$got" = "raise denied" ] && pass "$rt: an undeclared socket is refused, coded denied" \
        || fail "$rt: an undeclared socket is refused, coded denied" "$got"
    got=$(line "$log" link)
    [ "$got" = "raise denied" ] && pass "$rt: a wildcard match through a symlink is refused, coded denied" \
        || fail "$rt: a wildcard match through a symlink is refused, coded denied" "$got"
    got=$(line "$log" hidden)
    [ "$got" = "raise denied" ] && pass "$rt: a dot component does not match '*', coded denied" \
        || fail "$rt: a dot component does not match '*', coded denied" "$got"
    got=$(line "$log" big)
    [ "$got" = "fail too_large" ] && pass "$rt: an oversize answer fails coded too_large" \
        || fail "$rt: an oversize answer fails coded too_large" "$got"
    got=$(line "$log" mute)
    [ "$got" = "fail timeout" ] && pass "$rt: a server that never answers times out" \
        || fail "$rt: a server that never answers times out" "$got"
    got=$(line "$log" drip)
    [ "$got" = "fail timeout" ] && pass "$rt: a server that never closes times out" \
        || fail "$rt: a server that never closes times out" "$got"
    got=$(line "$log" none)
    [ "$got" = "fail connect_failed" ] && pass "$rt: an unreachable socket fails coded connect_failed" \
        || fail "$rt: an unreachable socket fails coded connect_failed" "$got"
done

echo "-- load-time refusals --"
mkdir -p "$T/bad" "$T/nodecl"
cat > "$T/bad/app.lua" <<'EOF2'
local app = require("hull.app")
app.manifest({ modules = { "hull/net/unix-socket@1" },
               net = { unix_socket = { paths = { "/run/svc-*/whole.sock" } } } })
app.main(function() return 0 end)
EOF2
rc=0
( cd "$T/bad" && "$HULL" app.lua > "$T/bad.log" 2>&1 ) || rc=$?
if [ "$rc" -ne 0 ] && grep -q 'in net.unix_socket.paths is not a socket path' "$T/bad.log"; then
    pass "a partial '*' refuses the app at load"
else
    fail "a partial '*' refuses the app at load" "rc=$rc $(tail -2 "$T/bad.log" | tr '\n' ' ')"
fi
cat > "$T/nodecl/app.js" <<'EOF2'
import { app } from "hull:app";
import { unixSocket } from "hull:net:unix-socket";
app.manifest({ modules: ["hull/net/unix-socket@1"] });
app.main(() => 0);
EOF2
rc=0
( cd "$T/nodecl" && "$HULL" app.js > "$T/nodecl.log" 2>&1 ) || rc=$?
if [ "$rc" -ne 0 ] && grep -q 'requires net.unix_socket.paths' "$T/nodecl.log"; then
    pass "hull/net/unix-socket without net.unix_socket.paths refuses the app"
else
    fail "hull/net/unix-socket without net.unix_socket.paths refuses the app" "rc=$rc $(tail -2 "$T/nodecl.log" | tr '\n' ' ')"
fi

echo "-- the JS manifest takes both spellings, never both at once --"
mkdir -p "$T/jsnake" "$T/jboth"
cat > "$T/jsnake/app.js" <<EOF2
import { app } from "hull:app";
import { unixSocket } from "hull:net:unix-socket";
app.manifest({ modules: ["hull/net/unix-socket@1"],
               net: { unix_socket: { paths: ["$W/*/whole.sock"] } } });
app.main(async () => {
    const r = await unixSocket.exchange("$W/a/whole.sock");
    return JSON.parse(r.text).n === 42 ? 0 : 3;
});
EOF2
rc=0
( cd "$T/jsnake" && "$HULL" app.js > "$T/jsnake.log" 2>&1 ) || rc=$?
[ "$rc" -eq 0 ] && pass "js: net.unix_socket (the Lua spelling) is taken" \
    || fail "js: net.unix_socket (the Lua spelling) is taken" "rc=$rc $(tail -2 "$T/jsnake.log" | tr '\n' ' ')"
cat > "$T/jboth/app.js" <<'EOF2'
import { app } from "hull:app";
app.manifest({ modules: ["hull/net/unix-socket@1"],
               net: { unixSocket: { paths: ["a.sock"] }, unix_socket: { paths: ["a.sock"] } } });
app.main(() => 0);
EOF2
rc=0
( cd "$T/jboth" && "$HULL" app.js > "$T/jboth.log" 2>&1 ) || rc=$?
if [ "$rc" -ne 0 ] && grep -q 'net.unix_socket.paths (JS net.unixSocket.paths) must be' "$T/jboth.log"; then
    pass "js: both spellings refuse the app"
else
    fail "js: both spellings refuse the app" "rc=$rc $(tail -2 "$T/jboth.log" | tr '\n' ' ')"
fi

echo "-- hull inspect --"
# Outbound authority: hull inspect lists the sockets, an absolute one marked.
mkdir -p "$T/insp"
printf '{"manifest":{"modules":["hull/net/unix-socket@1"],"net":{"unix_socket":{"paths":["run/w.sock","/run/hs-tp-watch/*/whole.sock"]}}}}\n' \
    > "$T/insp/package.sig"
out=$("$HULL" inspect "$T/insp" 2>&1) || true
if printf '%s\n' "$out" | grep -qF "net.unix_socket: run/w.sock" &&
   printf '%s\n' "$out" | grep -qF "[!] net.unix_socket: /run/hs-tp-watch/*/whole.sock"; then
    pass "hull inspect lists net.unix_socket.paths and marks an absolute socket"
else
    fail "hull inspect lists net.unix_socket.paths and marks an absolute socket" "$out"
fi

echo ""
echo "e2e_unix_exchange: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
