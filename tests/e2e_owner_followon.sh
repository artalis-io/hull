#!/bin/sh
# E2E: what follows each ownership event (both builds; QuickJS).
#
# A stale ownership record is rarely read when it goes stale; the next
# decision of the same request or connection reads it. So each scenario is
# followed by more work: another wait in the same handler, or a second
# request on the same keep-alive connection, or - after a hang-up - the
# lifecycle check (hull._testLifecycleStats). And the release guards must
# never have fired: their error lines (GUARDS below) mean the record
# disagreed with Keel or the run.
#
# Usage: sh tests/e2e_owner_followon.sh
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="$SRCDIR/build/hull"
[ -x "$HULL" ] || { echo "e2e_owner_followon: build hull first"; exit 1; }
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
cat > "$W/app.js" <<'EOF'
import { app } from "hull:app";
app.manifest({ modules: ["hull/http-server@1"] });
const sl = (n) => hull.sleep(n);
const mp = { multipart: { maxPartSize: 1 << 20 } };
app.get("/stats", (q, r) => r.json(hull._testLifecycleStats()));
app.get("/ping", (q, r) => r.text("pong"));
// The run ends waiting only on a detached op: the hold, then the release.
app.get("/hold", async (q, r) => { const a = sl(5), b = sl(40); await a; await b; r.text("held"); });
app.get("/hold-twice", async (q, r) => { const a = sl(5), b = sl(30), c = sl(60); await a; await b; await sl(10); await c; r.text("held2"); });
app.get("/hold-err", async (q, r) => { const a = sl(5), b = sl(30); await a; await b; throw new Error("boom"); });
app.get("/late", async (q, r) => { await sl(5); r.text("late"); await sl(30); });
app.get("/two-held", async (q, r) => { await sl(5); await Promise.all([sl(10), sl(20)]); await sl(5); r.text("two"); });
app.post("/mp", async (q, r) => { let n = 0; for await (const p of q.multipart()) for await (const c of p.chunks()) n += c.byteLength; r.text("n=" + n); }, mp);
app.post("/mp-wait", async (q, r) => { let n = 0; for await (const p of q.multipart()) { for await (const c of p.chunks()) n += c.byteLength; await sl(10); } await sl(10); r.text("w=" + n); }, mp);
app.post("/mp-left", async (q, r) => { const it = q.multipart()[Symbol.asyncIterator](); await it.next(); r.text("left"); }, mp);
app.post("/mp-left-wait", async (q, r) => { const it = q.multipart()[Symbol.asyncIterator](); await it.next(); await sl(10); r.text("leftw"); }, mp);
// Hang-ups land on each of these.
app.get("/h-held", async (q, r) => { await Promise.all([sl(300), sl(400)]); r.text("x"); });
app.get("/h-hold", async (q, r) => { const a = sl(5), b = sl(400); await a; await b; r.text("x"); });
app.get("/h-release", async (q, r) => { const a = sl(5), b = sl(300); await a; await b; r.text("x"); });
app.post("/h-mp", async (q, r) => { for await (const p of q.multipart()) for await (const c of p.chunks()) {} r.text("x"); }, mp);
EOF
exec python3 - "$HULL" "$W" <<'PY'
import json, os, socket, subprocess, sys, time
hull, w = sys.argv[1:3]
s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
P = subprocess.Popen([hull, w + "/app.js", "-p", str(port)], env=dict(os.environ, HULL_TEST_LIFECYCLE="1"),
                     stdout=open(w + "/log", "w"), stderr=subprocess.STDOUT)
ok = fail = 0
def check(name, cond, got):
    global ok, fail
    if cond: ok += 1; print("  PASS: " + name)
    else: fail += 1; print("  FAIL: %s - got: %s" % (name, got))
BODY = b'--b\r\nContent-Disposition: form-data; name="a"\r\n\r\nAAAA\r\n--b\r\nContent-Disposition: form-data; name="c"\r\n\r\nCCCCCC\r\n--b--\r\n'
def head(method, path, body=b"", close=False):
    h = b"%s %s HTTP/1.1\r\nHost: x\r\n" % (method.encode(), path.encode())
    if close: h += b"Connection: close\r\n"
    if body: h += b"Content-Type: multipart/form-data; boundary=b\r\nContent-Length: %d\r\n" % len(body)
    return h + b"\r\n" + body
def responses(c, n, timeout=6):
    """Read n HTTP/1.1 responses (Content-Length framed) from c."""
    c.settimeout(timeout); buf = b""; out = []
    try:
        while len(out) < n:
            while b"\r\n\r\n" not in buf:
                x = c.recv(65536)
                if not x: return out, buf
                buf += x
            h, rest = buf.split(b"\r\n\r\n", 1)
            cl = 0
            for line in h.split(b"\r\n")[1:]:
                k, _, v = line.partition(b":")
                if k.strip().lower() == b"content-length": cl = int(v)
            while len(rest) < cl:
                x = c.recv(65536)
                if not x: break
                rest += x
            out.append((h.split(b"\r\n")[0], rest[:cl])); buf = rest[cl:]
    except OSError as e:
        out.append((b"[" + type(e).__name__.encode() + b"]", b""))
    return out, buf
def pair(method, path, expect_status, expect_body, body=b""):
    """The scenario, then GET /ping on the same connection."""
    c = socket.create_connection(("127.0.0.1", port))
    c.sendall(head(method, path, body))
    r1, _ = responses(c, 1)
    c.sendall(head("GET", "/ping"))
    r2, _ = responses(c, 1)
    c.close()
    a = r1[0] if r1 else (b"[none]", b"")
    b = r2[0] if r2 else (b"[none]", b"")
    check("%s %s answered %s" % (method, path, expect_status), a[0].startswith(b"HTTP/1.1 " + expect_status.encode()) and (expect_body is None or a[1] == expect_body), a)
    check("%s %s: the next request on its connection is answered" % (method, path), b == (b"HTTP/1.1 200 OK", b"pong"), b)
def hangup(method, path, after, body=b"", extra=0):
    c = socket.create_connection(("127.0.0.1", port))
    h = head(method, path, body)
    if extra: h = h.replace(b"Content-Length: %d" % len(body), b"Content-Length: %d" % (len(body) + extra))
    c.sendall(h); time.sleep(after); c.close()
def stats():
    c = socket.create_connection(("127.0.0.1", port)); c.sendall(head("GET", "/stats", close=True))
    r, _ = responses(c, 1); c.close(); return json.loads(r[0][1])
try:
    for _ in range(100):
        try: socket.create_connection(("127.0.0.1", port)).close(); break
        except OSError: time.sleep(0.1)
    for _ in range(2):
        pair("GET", "/hold", "200", b"held")
        pair("GET", "/hold-twice", "200", b"held2")
        pair("GET", "/hold-err", "500", None)
        pair("GET", "/late", "200", b"late")
        pair("GET", "/two-held", "200", b"two")
        pair("POST", "/mp", "200", b"n=10", BODY)
        pair("POST", "/mp-wait", "200", b"w=10", BODY)
        pair("POST", "/mp-left", "200", b"left", BODY)
        pair("POST", "/mp-left-wait", "200", b"leftw", BODY)
    hangup("GET", "/h-held", 0.1)
    hangup("GET", "/h-hold", 0.1)
    hangup("GET", "/h-release", 0.32)
    hangup("POST", "/h-mp", 0.1, BODY[:50], extra=500)
    time.sleep(0.8)
    st = stats()
    check("after the hang-ups: only the asking request is alive", st["lives"] == 1 and st["livesMade"] - st["livesEnded"] == 1, st)
    check("after the hang-ups: runs, continuations, holds, contexts reclaimed",
          all(st[k] == 0 for k in ("runs", "jsConts", "mpConts", "holds", "asyncCtxs", "mpReadBytes")), st)
    check("no entry found another request active", st["staleActive"] == 0, st)
    check("header snapshots of finished requests freed", st["resBases"] <= 1, st)
    pair("GET", "/ping", "200", b"pong")
finally:
    P.terminate()
    try: P.wait(5)
    except subprocess.TimeoutExpired: P.kill(); P.wait(5); print("  (server did not stop on SIGTERM; killed)")
log = open(w + "/log", errors="replace").read()
GUARDS = ("connection is not its run's to", "connection is suspended by an", "a wait was refused: the request's connection")
bad = [l for l in log.splitlines() if any(g in l for g in GUARDS)]
check("no release guard fired (no [hull:c] error lines)", not bad, bad[:3])
print("e2e_owner_followon: %d passed, %d failed" % (ok, fail))
sys.exit(1 if fail else 0)
PY
