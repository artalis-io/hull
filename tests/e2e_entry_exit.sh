#!/bin/sh
# E2E: a finished response is completed at the exit of its entry, not left
# to its deadline (docs/design/gateway_server_gaps.md D1a "Release"; F1).
#
# The choreography (QuickJS): request A ends its run under the hold (its
# holder op finished, a detached op ends the run 40 ms in); request B does
# the same 45 ms after it arrived (20 ms after A), then blocks in native
# code; request C blocks the loop for 200 ms at once, so A's and B's timers
# expire during it and fire in one timer pass, A's first. A is therefore
# finished right before an entry that blocks.
#
# Completion is not delivery (shared/due.h): A's response must be COMPLETED
# before B runs - the life ended and Keel handed the response - and Keel's
# one immediate write sends what the transport takes at once. So:
#   plaintext, small      A arrives whole before B ends
#   TLS                   A's first bytes arrive before B ends, all of it later
#   plaintext, 8 MB       A's first bytes before B ends, all of it later
#   --vm-thread ceiling   B is abandoned and the process exits 75: A (small,
#                         plaintext) arrived whole first
#   SIGTERM, drain 0      sent while B blocks: A (small, plaintext) arrived
#                         whole; the server exits 0 and reclaims everything
#   db.async-ended run    a run whose last op is a db.async query (no
#                         hull.sleep timer, whose path exits a second time)
#                         is completed at the detached resume's own exit
# In every leg no response was left to its deadline (no fallback WARN).
#
# Usage: sh tests/e2e_entry_exit.sh
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="$SRCDIR/build/hull"
[ -x "$HULL" ] || { echo "e2e_entry_exit: build hull first"; exit 1; }
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
HAVE_TLS=0
if command -v openssl >/dev/null 2>&1; then
    if MSYS_NO_PATHCONV=1 openssl req -x509 -newkey rsa:2048 -nodes \
         -keyout "$W/key.pem" -out "$W/cert.pem" -days 1 \
         -subj "/CN=localhost" </dev/null >/dev/null 2>&1 \
       && [ -s "$W/cert.pem" ] && [ -s "$W/key.pem" ]; then
        HAVE_TLS=1
    fi
fi
cat > "$W/app.js" <<'EOF'
import { app } from "hull:app";
import { db } from "hull:db";
app.manifest({ modules: ["hull/http-server@1", "hull/db@1"] });
const sl = (n) => hull.sleep(n);
app.get("/hold", async (q, r) => {
    const n = Number(q.query.n || 2);
    const a = sl(5), b = sl(40);
    await a; await b;
    r.text("A".repeat(n));
});
// B blocks in a detached resume too (a loop timer, as A's run ends in), so
// the two fire in one timer pass in deadline order, A's first. (A sleep that
// holds the connection is a Keel op deadline, swept in another phase.)
// A run ending in a db.async resume under the hold (not hull.sleep, whose
// timer path has a second, loop-side exit): completed at the exit of the
// detached resume itself, never by the deadline.
const SLOW = "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x<2000000) SELECT max(x) FROM c";
app.get("/holddb", async (q, r) => {
    const a = sl(5), b = db.default().async.query(SLOW);
    await a; await b;
    r.text("D");
});
app.get("/blockafter", async (q, r) => {
    const x = sl(5), y = sl(45);
    await x; await y;
    hull._testNativeSleep(Number(q.query.ms));
    r.text("B");
});
app.get("/block", (q, r) => { hull._testNativeSleep(Number(q.query.ms)); r.text("C"); });
EOF
exec python3 - "$HULL" "$W" "$HAVE_TLS" <<'PY'
import os, re, socket, ssl, subprocess, sys, threading, time
hull, w, have_tls = sys.argv[1], sys.argv[2], sys.argv[3] == "1"
ok = fail = 0
def check(name, cond, got):
    global ok, fail
    if cond: ok += 1; print("  PASS: " + name)
    else: fail += 1; print("  FAIL: %s - got: %s" % (name, got))
def skip(name): print("  SKIP: " + name)

def start(tag, extra, tls=False):
    s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
    args = [hull, w + "/app.js", "-p", str(port), "-d", w + "/x-" + tag + ".db"] + extra
    if tls: args += ["--tls-cert", w + "/cert.pem", "--tls-key", w + "/key.pem"]
    P = subprocess.Popen(args, env=dict(os.environ, HULL_TEST_NATIVE_SLEEP="1", HULL_TEST_LIFECYCLE="1"),
                         stdout=open(w + "/log-" + tag, "w"), stderr=subprocess.STDOUT)
    for _ in range(100):
        try: socket.create_connection(("127.0.0.1", port)).close(); break
        except OSError: time.sleep(0.1)
    return P, port

def connect(port, tls):
    c = socket.create_connection(("127.0.0.1", port))
    if tls:
        cx = ssl.create_default_context(); cx.check_hostname = False; cx.verify_mode = ssl.CERT_NONE
        c = cx.wrap_socket(c, server_hostname="localhost")
    return c

class Reader(threading.Thread):
    """Sends one request, records when its first byte and its whole
    response (Content-Length framed) arrived, relative to t0."""
    def __init__(self, port, tls, path, t0):
        super().__init__(daemon=True); self.port, self.tls, self.path, self.t0 = port, tls, path, t0
        self.first = None; self.done = None; self.data = b""
        self.c = connect(port, tls)
        self.c.sendall(b"GET %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n" % path.encode())
    def run(self):
        self.c.settimeout(15)
        try:
            while True:
                x = self.c.recv(1 << 20)
                if not x: break
                if self.first is None: self.first = time.monotonic() - self.t0
                self.data += x
                if self.complete(): self.done = time.monotonic() - self.t0; break
        except OSError: pass
        try: self.c.close()
        except OSError: pass
    def complete(self):
        if b"\r\n\r\n" not in self.data: return False
        h, b = self.data.split(b"\r\n\r\n", 1)
        m = re.search(rb"(?i)content-length:\s*(\d+)", h)
        return bool(m) and len(b) >= int(m.group(1))
    def body(self): return self.data.split(b"\r\n\r\n", 1)[1] if b"\r\n\r\n" in self.data else b""

def choreography(port, tls, n, block_ms, c_ms=200):
    t0 = time.monotonic()
    A = Reader(port, tls, "/hold?n=%d" % n, t0); A.start(); time.sleep(0.02)
    B = Reader(port, tls, "/blockafter?ms=%d" % block_ms, t0); B.start(); time.sleep(0.005)
    C = Reader(port, tls, "/block?ms=%d" % c_ms, t0); C.start()
    return t0, A, B, C

def stop(P, tag, expect_rc=0, reclaim=True, signal_it=True):
    if signal_it and P.poll() is None:
        P.terminate()
    try: rc = P.wait(15)
    except subprocess.TimeoutExpired: P.kill(); P.wait(5); rc = "killed"
    log = open(w + "/log-" + tag, errors="replace").read()
    check("[%s] no response was left to its deadline" % tag, "by its deadline" not in log, [l for l in log.splitlines() if "deadline" in l][:2])
    if reclaim:
        m = re.findall(r"\[hull:lifecycle\] at exit: (.*)", log)
        counts = dict(kv.split("=") for kv in m[-1].split()) if m else None
        check("[%s] shutdown reclaimed every request object" % tag,
              counts is not None and all(v == "0" for v in counts.values()), m[-1] if m else "no exit line")
    check("[%s] exit status %s" % (tag, expect_rc), rc == expect_rc, rc)
    return log

# 1. plaintext, small: whole before B ends.
P, port = start("plain", [])
try:
    for i in range(3):
        t0, A, B, C = choreography(port, False, 2, 1500)
        A.join(10); B.join(10); C.join(10)
        check("plain %d: A arrived whole before B ended" % i,
              A.done is not None and B.done is not None and A.done < B.done - 1.0 and A.body() == b"AA",
              (A.done, B.done, A.body()[:10]))
    # Runs ending in a db.async resume: answered; stop() below fails the leg
    # if any was completed by its deadline instead of at the exit.
    for i in range(3):
        D = Reader(port, False, "/holddb", time.monotonic()); D.run()
        check("holddb %d: a run ended by a db.async resume is answered" % i, D.done is not None and D.body() == b"D", D.data[:60])
finally:
    stop(P, "plain")

# 2. plaintext, 8 MB: started before B ends, whole later.
P, port = start("big", [])
try:
    N = 8 << 20
    t0, A, B, C = choreography(port, False, N, 1500)
    A.join(15); B.join(10); C.join(10)
    check("big: A's first bytes arrived before B ended", A.first is not None and B.done is not None and A.first < B.done - 1.0, (A.first, B.done))
    check("big: A arrived whole and intact", A.done is not None and A.body() == b"A" * N, (A.done, len(A.body())))
finally:
    stop(P, "big")

# 3. TLS: started before B ends, whole later.
if have_tls:
    P, port = start("tls", [], tls=True)
    try:
        t0, A, B, C = choreography(port, True, 2, 1500)
        A.join(15); B.join(10); C.join(10)
        check("tls: A's first bytes arrived before B ended", A.first is not None and B.done is not None and A.first < B.done - 1.0, (A.first, B.done))
        check("tls: A arrived whole", A.done is not None and A.body() == b"AA", (A.done, A.body()[:10]))
    finally:
        stop(P, "tls")
else:
    skip("tls: openssl could not mint a certificate")

# 4. --vm-thread ceiling: B is abandoned and the process exits 75.
P, port = start("ceiling", ["--vm-thread", "--max-run-ms", "300", "--vm-thread-grace-ms", "100", "--vm-thread-ceiling-ms", "300"])
t0, A, B, C = choreography(port, False, 2, 5000, c_ms=150)
A.join(10)
check("ceiling: A arrived whole before the ceiling exit", A.done is not None and A.body() == b"AA", (A.done, A.data[:40]))
try: rc = P.wait(15)
except subprocess.TimeoutExpired: P.kill(); P.wait(5); rc = "killed"
log = open(w + "/log-ceiling", errors="replace").read()
check("ceiling: the process exited 75 (the hard ceiling)", rc == 75, rc)
check("[ceiling] no response was left to its deadline", "by its deadline" not in log, "")

# 5. SIGTERM, drain 0, while B blocks.
P, port = start("sigterm", ["--drain-timeout", "0"])
t0, A, B, C = choreography(port, False, 2, 1500)
time.sleep(0.45)                       # A finished, B is blocking
P.terminate()
A.join(10)
check("sigterm: A arrived whole", A.done is not None and A.body() == b"AA", (A.done, A.data[:40]))
stop(P, "sigterm", signal_it=False)   # one SIGTERM only: the server exits once B returns
print("e2e_entry_exit: %d passed, %d failed" % (ok, fail))
sys.exit(1 if fail else 0)
PY
