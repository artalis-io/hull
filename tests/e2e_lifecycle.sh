#!/bin/sh
# E2E: every request is reclaimed (both runtimes, any build).
#
# Each scenario runs several times, then the counts of live request objects
# (hull._testLifecycleStats, HULL_TEST_LIFECYCLE=1) must be back to what one
# request - the one asking - holds: lives, runs, continuations, hold ops,
# async contexts and header snapshots of finished requests are all freed,
# every life ended exactly once, and no entry found another request still
# active. A correct answer that leaks is a failure here.
#
# Usage: sh tests/e2e_lifecycle.sh        RT=lua|js to run one runtime
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="$SRCDIR/build/hull"
[ -x "$HULL" ] || { echo "e2e_lifecycle: build hull first"; exit 1; }
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
cat > "$W/app.js" <<'EOF'
import { app } from "hull:app";
import { db } from "hull:db";
app.manifest({ modules: ["hull/http-server@1", "hull/db@1"] });
const sl = (n) => hull.sleep(n);
// Runs until the instruction budget stops it: the same work on any machine
// (~0.5 s at the default budget on a fast x86), so the queue stays full
// well past the probe, which follows the fill by ~50 ms.
const slow = "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x<1000000000000) SELECT max(x) FROM c";
const mp = { multipart: { maxPartSize: 1 << 20 } };
app.get("/stats", (q, r) => r.json(hull._testLifecycleStats()));
app.get("/sync", (q, r) => r.text("ok"));
app.get("/async", async (q, r) => { await sl(5); r.text("ok"); });
app.get("/two", async (q, r) => { await Promise.all([sl(5), sl(15)]); r.text("ok"); });
app.get("/detached-end", async (q, r) => { const a = sl(5), b = sl(20); await a; await b; r.text("ok"); });
app.get("/throw", async (q, r) => { await sl(5); throw new Error("x"); });
app.get("/trip", async (q, r) => { await Promise.all([sl(30), (async () => { await sl(5); for (;;) {} })()]); });
app.get("/late", async (q, r) => { await sl(5); r.text("ok"); await sl(20); });
app.get("/undriven", async (q, r) => { const a = sl(5), b = sl(15); await a; r.text("ok"); await new Promise(() => {}); });
app.get("/fill", async (q, r) => { await Promise.all([db.default().async.query(slow).catch(() => {}), db.default().async.query(slow).catch(() => {})]); r.text("ok"); });
app.get("/busy", async (q, r) => { await sl(5); try { await db.default().async.query("SELECT 1"); r.text("ran"); } catch (e) { r.text(String(e.code)); } });
app.get("/hang", async (q, r) => { await Promise.all([sl(200), sl(300)]); r.text("never seen"); });
app.post("/mp", async (q, r) => { let n = 0; for await (const p of q.multipart()) for await (const c of p.chunks()) n += c.byteLength; r.text("n=" + n); }, mp);
app.post("/mp-left", async (q, r) => { const it = q.multipart()[Symbol.asyncIterator](); await it.next(); it.next().catch(() => {}); r.text("left"); }, mp);
EOF
cat > "$W/app.lua" <<'EOF'
local app = require("hull.app")
app.manifest({ modules = { "hull/http-server@1" } })
app.get("/stats", function(q, r) collectgarbage("collect"); collectgarbage("collect"); r:json(hull._test_lifecycle_stats()) end)
app.get("/sync", function(q, r) r:text("ok") end)
app.get("/async", function(q, r) hull.sleep(5); r:text("ok") end)
app.get("/throw", function(q, r) hull.sleep(5); error("x") end)
app.get("/trip", function(q, r) hull.sleep(5); while true do end end)
app.get("/hang", function(q, r) hull.sleep(300); r:text("never seen") end)
app.post("/mp", function(q, r) local n = 0; for p in q:multipart() do n = n + #(p:read() or "") end; r:text("n=" .. n) end, { multipart = { max_part_size = 1048576 } })
EOF
exec python3 - "$HULL" "$W" "${RT:-lua js}" <<'PY'
import json, os, socket, subprocess, sys, time
hull, w, rts = sys.argv[1], sys.argv[2], sys.argv[3].split()
ok = fail = 0
def check(name, cond, got):
    global ok, fail
    if cond: ok += 1; print("  PASS: " + name)
    else: fail += 1; print("  FAIL: %s - got: %s" % (name, got))
BODY = b'--b\r\nContent-Disposition: form-data; name="a"\r\n\r\nAAA\r\n--b\r\nContent-Disposition: form-data; name="c"\r\n\r\nCCC\r\n--b--\r\n'
for rt in rts:
    s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
    P = subprocess.Popen([hull, w + "/app." + rt, "-p", str(port), "-d", w + "/x-" + rt + ".db", "--workers", "1", "--queue-capacity", "1", "--max-run-ms", "1000"],
                         env=dict(os.environ, HULL_TEST_LIFECYCLE="1"), stdout=open(w + "/log-" + rt, "w"), stderr=subprocess.STDOUT)
    def req(method, path, body=b"", hang=False, partial=False):
        c = socket.create_connection(("127.0.0.1", port)); c.settimeout(8)
        h = b"%s %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n" % (method.encode(), path.encode())
        if body: h += b"Content-Type: multipart/form-data; boundary=b\r\nContent-Length: %d\r\n" % (len(body) + (500 if partial else 0))
        c.sendall(h + b"\r\n" + body)
        if hang: time.sleep(0.05); c.close(); return b""
        g = b""
        try:
            while True:
                x = c.recv(65536)
                if not x: break
                g += x
        except OSError: pass
        c.close(); return g
    try:
        for _ in range(100):
            try: socket.create_connection(("127.0.0.1", port)).close(); break
            except OSError: time.sleep(0.1)
        base = json.loads(req("GET", "/stats").split(b"\r\n\r\n", 1)[1])
        plan = [("GET", "/sync"), ("GET", "/async"), ("GET", "/throw"), ("GET", "/trip"), ("POST", "/mp", BODY)]
        if rt == "js": plan += [("GET", "/two"), ("GET", "/detached-end"), ("GET", "/late"), ("GET", "/undriven"), ("POST", "/mp-left", BODY[:60], False, True)]
        for _ in range(5):
            for p in plan: req(*p)
            req("GET", "/hang", hang=True)
        if rt == "js":
            f = socket.create_connection(("127.0.0.1", port)); f.sendall(b"GET /fill HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"); time.sleep(0.05)
            check("[js] a refused op is answered", req("GET", "/busy").endswith(b"busy"), "")
            f.settimeout(15); 
            try:
                while f.recv(9999): pass
            except OSError: pass
            f.close()
        time.sleep(1.5)                            # hang-ups and late ops settle
        st = json.loads(req("GET", "/stats").split(b"\r\n\r\n", 1)[1])
        k = (lambda a, b: a) if rt == "js" else (lambda a, b: b)
        lives, made, ended = st["lives"], st[k("livesMade", "lives_made")], st[k("livesEnded", "lives_ended")]
        check("[%s] only the asking request is alive" % rt, lives == 1, st)
        check("[%s] every other life ended exactly once" % rt, made - ended == 1, st)
        check("[%s] no entry found another request active" % rt, st[k("staleActive", "stale_active")] == base[k("staleActive", "stale_active")], st)
        check("[%s] async contexts reclaimed" % rt, st[k("asyncCtxs", "async_ctxs")] == 0, st)
        check("[%s] header snapshots of finished requests freed" % rt, st[k("resBases", "res_bases")] <= 1, st)
        if rt == "js":
            for f_ in ("runs", "jsConts", "mpConts", "holds", "mpReadBytes"):
                check("[js] %s reclaimed" % f_, st[f_] == 0, st)
        else:
            check("[lua] continuations reclaimed", st["lua_conts"] == 0, st)
        check("[%s] the server still serves" % rt, req("GET", "/sync").endswith(b"ok"), "")
    finally:
        P.terminate()
        try: P.wait(5)
        except subprocess.TimeoutExpired: P.kill(); P.wait(5); print("  (server did not stop on SIGTERM; killed)")
print("e2e_lifecycle: %d passed, %d failed" % (ok, fail))
sys.exit(1 if fail else 0)
PY
