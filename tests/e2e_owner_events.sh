#!/bin/sh
# E2E: request outcomes at the edges of the ownership record (QuickJS, any
# build). Each case drives one path production code takes on its own:
#
#   late-read   a body read the run left parked is dropped when the request
#               is answered, even when the body ends in the same parse
#               (on_data, then on_complete): it never runs app code later.
#   frame-left  a handler that ends in its own dispatch frame with a body
#               read still parked (it throws, or answers) is answered, and
#               the read never runs app code after it (review R1).
#   unwaited    a handler waiting only on a promise Hull does not drive,
#               with a body read left that nothing reacts to, is answered as
#               it left its response at once - from its dispatch frame and
#               from a pump (review L1); an awaited read, and one with a
#               .then, still wait for the body (the latter then answered 500,
#               audit 20); one holding a transaction across the wait is
#               answered 500 from both (audits 32 / 33, review F1).
# Every read case sends its body only once the handler's read has parked
# (the handler counts it, the client polls /parked): no timing assumption.
#   f2-first    a run deferred to the op holding the connection trips twice
#               (instruction limit, then time limit): its first cause is its
#               outcome (500).
#   f2-hold     a run that hits its time limit in a detached resume, under
#               the hold, is answered 503.
#   teardown    SIGTERM with --drain-timeout 0 while a run waits under the
#               hold for a worker op: the server exits cleanly, and the
#               client gets nothing or one complete response. (Which one is
#               timing: on Linux the interrupted worker op usually resumes
#               while the loop still drains, and the release then answers 500
#               from the loop; elsewhere the loop has stopped first.)
#
# Every server here stops on SIGTERM and must reclaim everything: its
# "[hull:lifecycle] at exit" line (HULL_TEST_LIFECYCLE=1) reads all zero.
#
# Usage: sh tests/e2e_owner_events.sh
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="$SRCDIR/build/hull"
[ -x "$HULL" ] || { echo "e2e_owner_events: build hull first"; exit 1; }
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
cat > "$W/app.js" <<'EOF'
import { app } from "hull:app";
import { db } from "hull:db";
app.manifest({ modules: ["hull/http-server@1", "hull/db@1"] });
let parked = 0;   // reads parked so far: the client sends a body only after
app.get("/parked", (req, res) => res.text(String(parked)));
let late = 0;
app.post("/up", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    const p1 = it.next(); parked++;
    const first = await p1;
    it.next().finally(() => { late++; });
    res.text("first=" + (first.value && first.value.name));
}, { multipart: { maxPartSize: 1 << 20 } });
app.get("/late", (req, res) => res.text("late=" + late));
let frameLate = 0;
app.post("/frame-throw", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    it.next().then(() => { frameLate++; }, () => { frameLate++; }); parked++;
    throw new Error("bad input");
}, { multipart: { maxPartSize: 1 << 20 } });
app.post("/frame-answer", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    it.next().then(() => { frameLate++; }, () => { frameLate++; }); parked++;
    res.text("hi");
}, { multipart: { maxPartSize: 1 << 20 } });
app.get("/frame-late", (req, res) => res.text("frameLate=" + frameLate));
const mpo = { multipart: { maxPartSize: 1 << 20 } };
const never = () => new Promise(() => {});
app.post("/l1-dispatch", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    it.next(); parked++;                 // nothing reacts to this read
    res.text("ok");
    await never();
}, mpo);
app.post("/l1-pump", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    const p1 = it.next(); parked++;
    await p1;                            // the first part
    it.next(); parked++;                 // nothing reacts to this one
    res.text("ok");
    await never();
}, mpo);
// The same, holding a transaction across the wait: never answered as left
// (audits 32 / 33) - 500 from a pump as from the dispatch frame (review F1).
app.post("/l1-dispatch-txn", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    it.next(); parked++;
    res.text("ok");
    db.default().exec("BEGIN");
    await never();
}, mpo);
app.post("/l1-pump-txn", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    const p1 = it.next(); parked++;
    await p1;
    it.next(); parked++;
    res.text("ok");
    db.default().exec("BEGIN");
    await never();
}, mpo);
app.post("/l1-awaited", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    const p = it.next(); parked++;
    res.text("early");
    await p;                             // waited on: the body decides
    res.text("got");
}, mpo);
app.post("/l1-then", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    it.next().then(() => {}); parked++;  // a reaction: kept waiting
    res.text("ok");
    await never();
}, mpo);
app.get("/f2first", async (req, res) => {
    const holder = hull.sleep(300);
    const det = hull.sleep(10);
    det.then(() => { for (;;) {} });
    await holder;
    hull._testNativeSleep(500);
    res.text("never");
});
app.get("/f2hold", async (req, res) => {
    await Promise.all([hull.sleep(10), hull.sleep(50)]);
    hull._testNativeSleep(500);
    res.text("never");
});
const slow = "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x<30000000) SELECT max(x) FROM c";
app.get("/teardown", async (req, res) => {
    await Promise.all([hull.sleep(10), db.default().async.query(slow)]);
    res.text("answered");
});
EOF
exec python3 - "$HULL" "$W" <<'PY'
import os, socket, subprocess, sys, time
hull, w = sys.argv[1:3]
ok = fail = 0
def check(name, cond, got):
    global ok, fail
    if cond: ok += 1; print("  PASS: " + name)
    else: fail += 1; print("  FAIL: %s - got: %s" % (name, got))
def start(extra, tag):
    s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
    P = subprocess.Popen([hull, w + "/app.js", "-p", str(port), "-d", w + "/x-%s.db" % tag] + extra,
                         env=dict(os.environ, HULL_TEST_NATIVE_SLEEP="1", HULL_TEST_LIFECYCLE="1"),
                         stdout=open(w + "/log-" + tag, "w"), stderr=subprocess.STDOUT)
    for _ in range(100):
        try: socket.create_connection(("127.0.0.1", port)).close(); break
        except OSError: time.sleep(0.1)
    return P, port
import re
def stop(P, tag):
    P.terminate()
    try: rc = P.wait(10)
    except subprocess.TimeoutExpired: P.kill(); P.wait(5); rc = "killed"
    m = re.findall(r"\[hull:lifecycle\] at exit: (.*)", open(w + "/log-" + tag, errors="replace").read())
    counts = dict(kv.split("=") for kv in m[-1].split()) if m else None
    check("[%s] shutdown reclaimed every request object" % tag,
          counts is not None and all(v == "0" for v in counts.values()), m[-1] if m else "no exit line")
    return rc
def readall(c, t=8):
    c.settimeout(t); g = b""
    try:
        while True:
            x = c.recv(65536)
            if not x: break
            g += x
    except OSError as e: g += b" [" + type(e).__name__.encode() + b"]"
    return g
def parked_now(port):
    g = get(port, "/parked")
    try: return int(g.split(b"\r\n\r\n", 1)[1])
    except (IndexError, ValueError): return -1
def wait_parked(port, n, t=10):
    """Until the server has parked n reads in all (it counts them)."""
    end = time.monotonic() + t
    while time.monotonic() < end:
        if parked_now(port) >= n: return True
        time.sleep(0.01)
    return False
def get(port, path):
    c = socket.create_connection(("127.0.0.1", port))
    c.sendall(b"GET %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n" % path.encode()); g = readall(c); c.close(); return g

# late-read: the body (no closing boundary) arrives in one write after the
# handler parked; Keel runs on_data, then on_complete, in one parse.
P, port = start([], "a")
try:
    for i in range(3):
        part = b'--B\r\nContent-Disposition: form-data; name="a"\r\n\r\nxyz'
        n0 = parked_now(port)
        c = socket.create_connection(("127.0.0.1", port))
        c.sendall(b"POST /up HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Type: multipart/form-data; boundary=B\r\nContent-Length: %d\r\n\r\n" % len(part))
        check("late-read %d: the read parked before the body" % i, wait_parked(port, n0 + 1), parked_now(port))
        c.sendall(part)
        g = readall(c); c.close()
        check("late-read %d: answered from the first part" % i, g.startswith(b"HTTP/1.1 200") and g.endswith(b"first=a"), g[-60:])
    time.sleep(0.3)
    g = get(port, "/late")
    check("late-read: the left read never ran app code after the answer", g.endswith(b"late=0"), g[-30:])
    body = b'--B\r\nContent-Disposition: form-data; name="a"\r\n\r\nxyz\r\n--B--\r\n'
    for path, want_status, want_body in (("/frame-throw", b"HTTP/1.1 500", None), ("/frame-answer", b"HTTP/1.1 200", b"hi")):
        n0 = parked_now(port)
        c = socket.create_connection(("127.0.0.1", port))
        c.sendall(b"POST %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Type: multipart/form-data; boundary=B\r\nContent-Length: %d\r\n\r\n" % (path.encode(), len(body)))
        check("frame-left %s: the read parked before the body" % path, wait_parked(port, n0 + 1), parked_now(port))
        c.sendall(body)
        g = readall(c, 5); c.close()
        check("frame-left %s: answered" % path, g.startswith(want_status) and (want_body is None or g.endswith(want_body)), g[:60])
    time.sleep(0.3)
    g = get(port, "/frame-late")
    check("frame-left: the left reads never ran app code after the handler", g.endswith(b"frameLate=0"), g[-30:])

    # unwaited (L1). The body is held back: only an answer that does not
    # wait for it can arrive.
    part1 = b'--B\r\nContent-Disposition: form-data; name="a"\r\n\r\nxyz\r\n'
    full = part1 + b'--B\r\nContent-Disposition: form-data; name="b"\r\n\r\nqqq\r\n--B--\r\n'
    def post_head(path, n_body):
        c = socket.create_connection(("127.0.0.1", port))
        c.sendall(b"POST %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Type: multipart/form-data; boundary=B\r\nContent-Length: %d\r\n\r\n" % (path.encode(), n_body))
        return c
    def quiet(c, t):
        """Nothing arrives within t seconds."""
        c.settimeout(t)
        try: return c.recv(1) == b"" and False
        except socket.timeout: return True
        except OSError: return False
    n0 = parked_now(port)
    c = post_head("/l1-dispatch", len(full))
    check("unwaited dispatch: the read parked", wait_parked(port, n0 + 1), parked_now(port))
    g = readall(c, 3); c.close()
    check("unwaited dispatch: answered as left, without the body", g.startswith(b"HTTP/1.1 200") and g.endswith(b"ok"), g[:60])
    n0 = parked_now(port)
    c = post_head("/l1-pump", len(full))
    check("unwaited pump: the first read parked", wait_parked(port, n0 + 1), parked_now(port))
    c.sendall(part1)                       # the first part only; the rest is held
    check("unwaited pump: the second read parked", wait_parked(port, n0 + 2), parked_now(port))
    g = readall(c, 3); c.close()
    check("unwaited pump: answered as left, without the rest", g.startswith(b"HTTP/1.1 200") and g.endswith(b"ok"), g[:60])
    n0 = parked_now(port)
    c = post_head("/l1-dispatch-txn", len(full))
    check("unwaited dispatch, transaction held: the read parked", wait_parked(port, n0 + 1), parked_now(port))
    g = readall(c, 3); c.close()
    check("unwaited dispatch, transaction held: answered 500", g.startswith(b"HTTP/1.1 500"), g[:60])
    n0 = parked_now(port)
    c = post_head("/l1-pump-txn", len(full))
    check("unwaited pump, transaction held: the first read parked", wait_parked(port, n0 + 1), parked_now(port))
    c.sendall(part1)
    check("unwaited pump, transaction held: the second read parked", wait_parked(port, n0 + 2), parked_now(port))
    g = readall(c, 3); c.close()
    check("unwaited pump, transaction held: answered 500, not as left", g.startswith(b"HTTP/1.1 500"), g[:60])
    n0 = parked_now(port)
    c = post_head("/l1-awaited", len(full))
    check("awaited: the read parked", wait_parked(port, n0 + 1), parked_now(port))
    check("awaited: still waits for the body", quiet(c, 0.5), "")
    c.sendall(full)
    g = readall(c, 5); c.close()
    check("awaited: answered once the body came", g.startswith(b"HTTP/1.1 200") and g.endswith(b"got"), g[:60])
    n0 = parked_now(port)
    c = post_head("/l1-then", len(full))
    check("then: the read parked", wait_parked(port, n0 + 1), parked_now(port))
    check("then: still waits for the body", quiet(c, 0.5), "")
    c.sendall(full)
    g = readall(c, 5); c.close()
    check("then: answered 500 once the body came (audit 20)", g.startswith(b"HTTP/1.1 500"), g[:60])
finally:
    stop(P, "a")

# f2: limits per run.
P, port = start(["--max-instructions", "1000000", "--max-run-ms", "200"], "b")
try:
    g = get(port, "/f2first")
    check("f2-first: the first cause (instruction limit) is the outcome: 500", g.startswith(b"HTTP/1.1 500"), g[:40])
    g = get(port, "/f2hold")
    check("f2-hold: a time-limit trip under the hold is answered 503", g.startswith(b"HTTP/1.1 503"), g[:40])
finally:
    stop(P, "b")

# teardown under the hold.
P, port = start(["--drain-timeout", "0", "--workers", "1"], "c")
c = socket.create_connection(("127.0.0.1", port))
c.sendall(b"GET /teardown HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
time.sleep(0.5)
rc = stop(P, "c")
g = readall(c, 15); c.close()
check("teardown: the server exits cleanly", rc == 0, rc)
def complete_or_none(g):
    if g.endswith(b"]"): g = g[:g.rfind(b" [")]   # a read timeout / reset note
    if not g: return True
    if not g.startswith(b"HTTP/1.1 ") or b"\r\n\r\n" not in g: return False
    h, body = g.split(b"\r\n\r\n", 1)
    for line in h.split(b"\r\n")[1:]:
        k, _, v = line.partition(b":")
        if k.strip().lower() == b"content-length": return len(body) == int(v)
    return False
check("teardown: nothing, or one complete response", complete_or_none(g), g[:80])
print("e2e_owner_events: %d passed, %d failed" % (ok, fail))
sys.exit(1 if fail else 0)
PY
