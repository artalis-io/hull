#!/bin/sh
# E2E: a run is answered with its own outcome (review F2).
#
# A run that ends on detached ops is finished by whichever continuation
# resumes last, under a fresh budget. The 503 a time limit earns (500
# otherwise) must come from the run's own record, not from the flags of the
# run that happens to finish it, or of a run armed while it waited.
#
# Usage: sh tests/e2e_hold_outcome.sh       (needs HULL_TEST_NATIVE_SLEEP)
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="$SRCDIR/build/hull"
[ -x "$HULL" ] || { echo "e2e_hold_outcome: build hull first"; exit 1; }
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
cat > "$W/app.js" <<'EOF'
import { app } from "hull:app";
import { db } from "hull:db";
app.manifest({ modules: ["hull/http-server@1", "hull/db@1"] });
app.get("/ping", (req, res) => res.text("pong"));
// Two ops: the second runs detached and overruns its time limit in a native
// call (time, no instructions); the run is finished by the first op's resume.
app.get("/limit", async (req, res) => {
    await Promise.all([hull.sleep(400), (async () => { await hull.sleep(20); hull._testNativeSleep(500); })()]);
    res.text("never");
});
// A transaction held across a wait fails the run with a 500 (as on a
// synchronous entry), even when the run also overruns its time limit after.
app.get("/txn", async (req, res) => {
    const p = hull.sleep(10);
    db.default().exec("BEGIN");
    await null;
    hull._testNativeSleep(500);
    await p;
    res.text("never");
});
// The plain case, finished by the run that tripped (the control).
app.get("/plain", async (req, res) => { await hull.sleep(20); hull._testNativeSleep(500); res.text("never"); });
EOF
exec python3 - "$HULL" "$W" <<'PY'
import os, socket, subprocess, sys, time
hull, w = sys.argv[1:3]
s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
P = subprocess.Popen([hull, w + "/app.js", "-p", str(port), "-d", w + "/x.db", "--max-run-ms", "300"],
                     env=dict(os.environ, HULL_TEST_NATIVE_SLEEP="1"), stdout=open(w + "/log", "w"), stderr=subprocess.STDOUT)
ok = fail = 0
def get(path, queue_ping=False):
    a = socket.create_connection(("127.0.0.1", port)); a.settimeout(8)
    a.sendall(b"GET %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n" % path.encode())
    b = None
    if queue_ping:
        time.sleep(0.15)
        b = socket.create_connection(("127.0.0.1", port)); b.settimeout(8)
        b.sendall(b"GET /ping HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
    g = b""
    while True:
        x = a.recv(9999)
        if not x: break
        g += x
    pong = None
    if b:
        pong = b""
        while True:
            x = b.recv(9999)
            if not x: break
            pong += x
    return g.split(b"\r\n")[0].decode(), pong
def check(name, cond, got):
    global ok, fail
    if cond: ok += 1; print("  PASS: " + name)
    else: fail += 1; print("  FAIL: %s - got: %s" % (name, got))
try:
    for _ in range(100):
        try: socket.create_connection(("127.0.0.1", port)).close(); break
        except OSError: time.sleep(0.1)
    st, _ = get("/plain")
    check("control: a run stopped by its time limit is answered 503", " 503 " in st, st)
    st, _ = get("/limit")
    check("the same, finished by another continuation of the run", " 503 " in st, st)
    st, _ = get("/txn")
    check("a transaction held across a wait is a 500, not the time limit", " 500 " in st, st)
    st, pong = get("/limit", queue_ping=True)
    check("the same, with another request served meanwhile", " 503 " in st, st)
    check("the request served meanwhile is answered", pong.endswith(b"pong"), pong[:40])
finally:
    P.terminate(); P.wait(5)
print("e2e_hold_outcome: %d passed, %d failed" % (ok, fail))
sys.exit(1 if fail else 0)
PY
