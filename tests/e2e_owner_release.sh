#!/bin/sh
# E2E: the owner record in a release build - every request is answered when a
# piece of its bookkeeping matters to production (no strict checks here).
#
#   undo     an op that took the connection fails to start (the pool is
#            full); the handler catches the refusal and answers from a
#            resumed frame. The failed op must give the connection back.
#            A wait after it must still hold the request.
#   undriven a run whose ops are done but which waits on a promise Hull does
#            not drive is ended and answered, not left waiting.
#
# Usage: sh tests/e2e_owner_release.sh
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="$SRCDIR/build/hull"
[ -x "$HULL" ] || { echo "e2e_owner_release: build hull first"; exit 1; }
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
cat > "$W/app.js" <<'EOF'
import { app } from "hull:app";
import { db } from "hull:db";
app.manifest({ modules: ["hull/http-server@1", "hull/db@1"] });
// Runs until the instruction budget stops it: the same work on any machine
// (~0.5 s at the default budget on a fast x86), so the queue stays full
// well past the probe, which follows the fill by ~50 ms.
const slow = "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x<1000000000000) SELECT max(x) FROM c";
app.get("/ping", (req, res) => res.text("pong"));
// Fills the one worker and the one queue slot.
app.get("/fill", async (req, res) => {
    await Promise.all([db.default().async.query(slow).catch(() => {}), db.default().async.query(slow).catch(() => {})]);
    res.text("filled");
});
app.get("/undo", async (req, res) => {
    await hull.sleep(50);
    try { await db.default().async.query("SELECT 1"); res.text("ran"); }
    catch (e) { res.text("refused:" + e.code); }
});
app.get("/undo-wait", async (req, res) => {
    await hull.sleep(50);
    let code = "ran";
    try { await db.default().async.query("SELECT 1"); } catch (e) { code = e.code; }
    await hull.sleep(30);            // a wait after the refusal still holds the request
    res.text("after:" + code);
});
app.get("/undriven", async (req, res) => {
    const a = hull.sleep(20), b = hull.sleep(60);
    await a;
    res.text("partial");
    await new Promise(() => {});
});
EOF
exec python3 - "$HULL" "$W" <<'PY'
import os, socket, subprocess, sys, time
hull, w = sys.argv[1:3]
s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
P = subprocess.Popen([hull, w + "/app.js", "-p", str(port), "-d", w + "/x.db", "--workers", "1", "--queue-capacity", "1"],
                     stdout=open(w + "/log", "w"), stderr=subprocess.STDOUT)
ok = fail = 0
def check(name, cond, got):
    global ok, fail
    if cond: ok += 1; print("  PASS: " + name)
    else: fail += 1; print("  FAIL: %s - got: %s" % (name, got))
def send(path):
    c = socket.create_connection(("127.0.0.1", port)); c.settimeout(6)
    c.sendall(b"GET %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n" % path.encode()); return c
def read(c):
    g = b""
    try:
        while True:
            x = c.recv(9999)
            if not x: break
            g += x
    except OSError as e: g += b" [" + type(e).__name__.encode() + b"]"
    return g
try:
    for _ in range(100):
        try: socket.create_connection(("127.0.0.1", port)).close(); break
        except OSError: time.sleep(0.1)
    f = send("/fill"); time.sleep(0.05)         # the worker and the queue slot are taken
    g = read(send("/undo"))
    check("undo: a refused op gives the connection back, the request is answered", g.startswith(b"HTTP/1.1 200") and b"refused:busy" in g, g[:80])
    read(f)
    f = send("/fill"); time.sleep(0.05)
    g = read(send("/undo-wait"))
    check("undo: a wait after a refused op still holds the request", g.startswith(b"HTTP/1.1 200") and g.endswith(b"after:busy"), g[-60:])
    read(f)
    g = read(send("/undriven"))
    check("undriven: a run waiting on nothing Hull drives is answered", g.startswith(b"HTTP/1.1"), g[:80])
    check("the server still serves", read(send("/ping")).endswith(b"pong"), "")
finally:
    P.terminate()
    try: P.wait(5)
    except subprocess.TimeoutExpired: P.kill(); P.wait(5); print("  (server did not stop on SIGTERM; killed)")
print("e2e_owner_release: %d passed, %d failed" % (ok, fail))
sys.exit(1 if fail else 0)
PY
