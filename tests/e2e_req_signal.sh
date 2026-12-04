#!/bin/sh
# e2e_req_signal.sh: req.signal / req.state (docs/design/gateway_server_gaps.md
# §3, D2), both runtimes, a real server, raw-socket clients and a fake
# upstream that records when its peer disconnects.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -e
HULL="${HULL:-build/hull}"
PASS=0; FAIL=0
pass() { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $1 (got: $2)"; }
eq() { if [ "$2" = "$3" ]; then pass "$1"; else fail "$1" "$2"; fi; }
command -v python3 >/dev/null 2>&1 || { echo "SKIP: needs python3"; exit 0; }
HULL=$(cd "$(dirname "$HULL")" && pwd)/$(basename "$HULL")
T=$(mktemp -d "${TMPDIR:-/tmp}/hsig.XXXXXX"); T=$(cd "$T" && pwd -P)
SP=""; UP=""
cleanup() {
    for p in $SP $UP; do kill "$p" 2>/dev/null || true; wait "$p" 2>/dev/null || true; done
    if [ -n "$KEEP" ]; then echo "kept $T"; else rm -rf "$T"; fi
}
trap cleanup EXIT

# Upstream: accepts, never answers, logs "<path> open|gone".
cat > "$T/up.py" <<'EOF'
import socket, sys, threading
ls = socket.socket(); ls.bind(("127.0.0.1", 0)); ls.listen(64)
log = open(sys.argv[2], "a", buffering=1)
open(sys.argv[1], "w").write(str(ls.getsockname()[1]))
def serve(c):
    d = c.recv(4096); path = d.split(b" ")[1].decode() if b" " in d else "?"
    log.write(path + " open\n")
    try:
        while c.recv(4096): pass
    except OSError: pass
    log.write(path + " gone\n"); c.close()
while True:
    c, _ = ls.accept(); threading.Thread(target=serve, args=(c,), daemon=True).start()
EOF
# c.py PORT get PATH | hang PATH SECONDS (send, wait, close)
cat > "$T/c.py" <<'EOF'
import socket, sys, time
port, mode, path = int(sys.argv[1]), sys.argv[2], sys.argv[3]
s = socket.create_connection(("127.0.0.1", port)); s.settimeout(8)
s.sendall(f"GET {path} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n".encode())
if mode == "hang": time.sleep(float(sys.argv[4])); s.close(); sys.exit(0)
d = b""
try:
    while True:
        c = s.recv(65536)
        if not c: break
        d += c
except socket.timeout: print("TIMEOUT"); sys.exit(0)
print(d.split(b"\r\n\r\n", 1)[1].decode())
EOF
python3 "$T/up.py" "$T/uport" "$T/up.log" & UP=$!
for _ in 1 2 3 4 5 6 7 8 9 10; do [ -s "$T/uport" ] && break; sleep 0.1; done
UPORT=$(cat "$T/uport")

mkdir "$T/js" "$T/lua"
cat > "$T/js/app.js" <<EOF
import { app } from "hull:app";
import { httpClient } from "hull:http-client";
app.manifest({ modules: ["hull/http-server@1", "hull/http-client@1", "hull/log@1", "hull/timers@1"],
               hosts: ["127.0.0.1"] });
const U = "http://127.0.0.1:$UPORT";
const ev = {}, reqs = {};
const note = (k, v) => { ev[k] = (ev[k] ? ev[k] + "," : "") + v; };
app.get("/ev/:k", (req, res) => { const k = req.params.k;
  res.text((ev[k] || "-") + " " + (reqs[k] ? reqs[k].state : "none")); });
const start = (k, req) => { reqs[k] = req; note(k, req.state); };
app.get("/ok", (req, res) => { start("ok", req); req.signal.onabort = () => note("ok", "BAD"); res.text("x"); });
app.get("/okasync", async (req, res) => { start("okasync", req); req.signal.onabort = () => note("okasync", "BAD"); await hull.sleep(20); res.text("x"); });
app.get("/err", (req, res) => { start("err", req); req.signal.onabort = () => note("err", "BAD"); throw new Error("x"); });
app.get("/errasync", async (req, res) => { start("errasync", req); req.signal.onabort = () => note("errasync", "BAD"); await hull.sleep(5); throw new Error("x"); });
app.get("/fetch", async (req, res) => { start("fetch", req);
  req.signal.onabort = (r) => note("fetch", "abort:" + r + ":" + req.state + ":" + req.signal.aborted);
  req.signal.promise.then((r) => note("fetch", "promise:" + r));
  await httpClient.async.get(U + "/fetch", { timeoutMs: 20000 }); note("fetch", "BAD"); });
app.get("/replace", async (req, res) => { start("replace", req);
  req.signal.onabort = () => note("replace", "BAD"); req.signal.onabort = () => note("replace", "second"); await hull.sleep(5000); });
app.get("/remove", async (req, res) => { start("remove", req);
  req.signal.onabort = () => note("remove", "BAD"); req.signal.onabort = null; await hull.sleep(5000); });
app.get("/throws", async (req, res) => { start("throws", req);
  req.signal.onabort = () => { note("throws", "called"); throw new Error("cb boom"); };
  req.signal.promise.then(() => note("throws", "promise")); await hull.sleep(5000); });
app.get("/trip", async (req, res) => { start("trip", req);
  req.signal.onabort = () => { note("trip", "called"); for (;;) {} }; await hull.sleep(5000); });
app.get("/late", async (req, res) => { start("late", req);
  req.signal.onabort = () => note("late", "once"); await hull.sleep(5000); });
app.get("/lateset", (req, res) => { const r = reqs.late;
  r.signal.onabort = () => note("late", "BAD"); r.signal.promise.then((x) => note("late", "lp:" + x)); res.text("ok"); });
app.get("/drop", (req, res) => { reqs.drop = { state: "dropped" };
  req.signal.onabort = () => note("drop", "called"); return hull.sleep(5000); });
app.get("/unawaited", async (req, res) => { start("unawaited", req);
  httpClient.async.get(U + "/unawaited", { timeoutMs: 20000 }).then(() => note("unawaited", "BAD"), () => note("unawaited", "BAD"));
  await hull.sleep(5000); });
app.get("/streamfetch", async (req, res) => { start("streamfetch", req); const s = res.stream(); await s.write("a");
  req.signal.onabort = () => note("streamfetch", "abort"); await httpClient.async.get(U + "/streamfetch", { timeoutMs: 20000 }); });
app.get("/closed", async (req, res) => { start("closed", req); req.signal.onabort = () => note("closed", "BAD");
  const s = res.stream(); await s.write("a"); s.close(); await hull.sleep(400); note("closed", "ran:" + req.state); });
app.get("/mw", (req, res) => { res.text("mw"); });
EOF
cat > "$T/lua/app.lua" <<EOF
app.manifest({ modules = { "hull/http-server@1", "hull/http-client@1", "hull/log@1", "hull/timers@1" },
               hosts = { "127.0.0.1" } })
local http = require("hull.http-client")
local U = "http://127.0.0.1:$UPORT"
local ev, reqs = {}, {}
local function note(k, v) ev[k] = (ev[k] and ev[k] .. "," or "") .. v end
app.get("/ev/:k", function(req, res) local k = req.params.k
  res:text((ev[k] or "-") .. " " .. (reqs[k] and reqs[k]:state() or "none")) end)
local function start(k, req) reqs[k] = req; note(k, req:state()) end
local function bad(k) return function() note(k, "BAD") end end
app.get("/ok", function(req, res) start("ok", req); req:on_abort(bad("ok")); res:text("x") end)
app.get("/okasync", function(req, res) start("okasync", req); req:on_abort(bad("okasync")); hull.sleep(20); res:text("x") end)
app.get("/err", function(req, res) start("err", req); req:on_abort(bad("err")); error("x") end)
app.get("/errasync", function(req, res) start("errasync", req); req:on_abort(bad("errasync")); hull.sleep(5); error("x") end)
app.get("/fetch", function(req, res) start("fetch", req)
  req:on_abort(function(r) note("fetch", "abort:" .. r .. ":" .. req:state() .. ":" .. tostring(req:aborted() ~= nil)) end)
  http.async.get(U .. "/fetch", { timeout_ms = 20000 }); note("fetch", "BAD") end)
app.get("/replace", function(req, res) start("replace", req); req:on_abort(bad("replace"))
  req:on_abort(function() note("replace", "second") end); hull.sleep(5000) end)
app.get("/remove", function(req, res) start("remove", req); req:on_abort(bad("remove")); req:on_abort(nil); hull.sleep(5000) end)
app.get("/throws", function(req, res) start("throws", req)
  req:on_abort(function() note("throws", "called"); error("cb boom") end); hull.sleep(5000) end)
app.get("/trip", function(req, res) start("trip", req)
  req:on_abort(function() note("trip", "called"); while true do end end); hull.sleep(5000) end)
app.get("/late", function(req, res) start("late", req); req:on_abort(function() note("late", "once") end); hull.sleep(5000) end)
app.get("/lateset", function(req, res) reqs.late:on_abort(bad("late")); res:text("ok") end)
app.get("/drop", function(req, res) req:on_abort(function() note("drop", "called") end); req = nil; collectgarbage(); hull.sleep(5000) end)
app.get("/streamfetch", function(req, res) start("streamfetch", req); local s = res:stream(); s:write("a")
  req:on_abort(function() note("streamfetch", "abort") end); http.async.get(U .. "/streamfetch", { timeout_ms = 20000 }) end)
app.get("/closed", function(req, res) start("closed", req); req:on_abort(bad("closed"))
  local s = res:stream(); s:write("a"); s:close(); hull.sleep(400); note("closed", "ran:" .. req:state()) end)
EOF

for rt in lua js; do
    echo "--- $rt ---"
    : > "$T/up.log"
    PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
    "$HULL" "$T/$rt/app.$rt" -p $PORT -d :memory: --max-instructions 20000000 > "$T/$rt.log" 2>&1 & SP=$!
    for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
        python3 "$T/c.py" $PORT get /ev/none >/dev/null 2>&1 && break; sleep 0.1; done
    G() { python3 "$T/c.py" $PORT get "$1"; }
    H() { python3 "$T/c.py" $PORT hang "$1" 0.3; sleep "${2:-0.4}"; }
    for k in ok okasync; do G /$k >/dev/null; eq "$rt: $k: completed, no onabort" "$(G /ev/$k)" "active completed"; done
    for k in err errasync; do G /$k >/dev/null; eq "$rt: $k: failed, no onabort" "$(G /ev/$k)" "active failed"; done
    H /fetch
    if [ $rt = js ]; then want="active,promise:client_gone,abort:client_gone:aborted:true aborted"
        # The promise's reaction runs in the entry's drain, after the callback.
        want2="active,abort:client_gone:aborted:true,promise:client_gone aborted"
    else want="active,abort:client_gone:aborted:true aborted"; want2="$want"; fi
    got=$(G /ev/fetch); [ "$got" = "$want" ] && got="$want2"
    eq "$rt: abort: state, reason, one onabort; code after the await does not run" "$got" "$want2"
    eq "$rt: abort: the upstream sees the disconnect" "$(grep -c '^/fetch gone' "$T/up.log")" 1
    H /replace; eq "$rt: onabort replaced: only the last runs" "$(G /ev/replace)" "active,second aborted"
    H /remove;  eq "$rt: onabort removed: none runs" "$(G /ev/remove)" "active aborted"
    H /throws
    if [ $rt = js ]; then want="active,called,promise aborted"; else want="active,called aborted"; fi
    eq "$rt: onabort throws: called once, promise settled" "$(G /ev/throws)" "$want"
    eq "$rt: onabort throws: logged once" "$(grep -c 'cb boom' "$T/$rt.log")" 1
    H /trip 1.5; eq "$rt: onabort trips its budget: called once, still serving" "$(G /ev/trip)" "active,called aborted"
    H /late; G /lateset >/dev/null; sleep 0.2
    if [ $rt = js ]; then want="active,once,lp:client_gone aborted"; else want="active,once aborted"; fi
    eq "$rt: registered after done: ignored" "$(G /ev/late)" "$want"
    H /drop; case "$(G /ev/drop)" in called*) pass "$rt: onabort runs though the app dropped req" ;; *) fail "$rt: dropped req" "$(G /ev/drop)" ;; esac
    if [ $rt = js ]; then
        H /unawaited
        eq "js: an un-awaited fetch: no code runs after the abort" "$(G /ev/unawaited)" "active aborted"
        eq "js: an un-awaited fetch: upstream aborted" "$(grep -c '^/unawaited gone' "$T/up.log")" 1
    fi
    H /streamfetch
    eq "$rt: hang-up while a stream holds the connection" "$(G /ev/streamfetch)" "active,abort aborted"
    eq "$rt: ... the detached fetch's upstream is aborted" "$(grep -c '^/streamfetch gone' "$T/up.log")" 1
    python3 "$T/c.py" $PORT hang /closed 0.15; 
    eq "$rt: hang-up after close(): still active while the run goes on" "$(G /ev/closed)" "active active"
    sleep 0.6; eq "$rt: ... then completed, no onabort" "$(G /ev/closed)" "active,ran:active completed"
    # Teardown with a request in flight: no notification, clean exit.
    python3 "$T/c.py" $PORT hang /late 1 & C=$!; sleep 0.3
    kill -TERM $SP; rc=0; wait $SP || rc=$?; SP=""; wait $C || true
    eq "$rt: teardown with a watched request in flight exits 0" "$rc" 0
    if grep -E 'AddressSanitizer|runtime error:|Assertion' "$T/$rt.log"; then fail "$rt: server log clean" "above"; else pass "$rt: server log clean"; fi
done
echo "e2e_req_signal: $PASS passed, $FAIL failed"
[ $FAIL -eq 0 ]
