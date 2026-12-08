#!/bin/sh
# E2E: Hull against the request-body and suspension behaviour Keel 3.6.2
# changed (GHSA-wxx5-3g6h-p5qm, GHSA-chc3-r55w-2cf5, GHSA-889h-m67c-78r5).
# Both runtimes.
#
#   suspended  a multipart handler resumed by a body read (inside Keel's
#              on_data) then awaits an operation - the request is suspended
#              from on_data - while the rest of the body arrives. The answer
#              the handler builds after the wait must be the one the client
#              gets (wxx5: the body callbacks used to reach the suspended
#              request, losing or advancing the answer).
#   swallowed  a multipart body refused by a cap, the handler catching the
#              error and building no answer: recorded (Hull answers from the
#              body reader's own callback, not from a resume that awaits the
#              refused body, so Keel's refusal-status fallback is not on its
#              path).
#   thenread   a second part read after awaiting an operation, the whole body
#              sent in one read: still read (Hull's parser holds what the read
#              delivered).
#   halfclose  a request suspended on an operation whose client half-closes
#              (FIN) after the request: cancelled under Keel's default hang-up
#              policy, nothing answered, and the server goes on serving.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="${HULL:-$SRCDIR/build/hull}"
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT INT TERM

cat > "$W/app.js" <<'EOF'
import { app } from "hull:app";
app.manifest({ modules: ["hull/http-server@1"] });
app.get("/health", (req, res) => res.text("ok"));
app.post("/suspended", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    const first = (await it.next()).value;      // resumed by a body read
    const a = await first.read();
    await hull.sleep(400);                      // suspended from that read's frame
    const u8 = new Uint8Array(a); let t = "";
    for (let i = 0; i < u8.length; i++) t += String.fromCharCode(u8[i]);
    res.json({ a: t });
}, { multipart: { maxPartSize: 1024 * 1024 } });
app.post("/thenread", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    await (await it.next()).value.read();
    await hull.sleep(200);
    let out = "read";
    try { const n = await it.next(); if (!n.done) await n.value.read(); } catch (e) { out = "refused:" + (e.code || e.name); }
    res.json({ out });
}, { multipart: { maxPartSize: 1024 * 1024 } });
app.post("/swallowed", async (req, res) => {
    try { for await (const p of req.multipart()) await p.read(); } catch (e) { /* no answer */ }
}, { multipart: { maxTotalSize: 512 } });
app.get("/wait", async (req, res) => {
    await hull.sleep(800);
    res.text("late");
});
EOF
cat > "$W/app.lua" <<'EOF'
app.manifest({ modules = { "hull/http-server@1" } })
app.get("/health", function(req, res) res:text("ok") end)
app.post("/suspended", function(req, res)
    local a
    for part in req:multipart() do a = part:read(); break end   -- resumed by a body read
    hull.sleep(400)                                              -- suspended from that read's frame
    res:json({ a = a })
end, { multipart = { max_part_size = 1024 * 1024 } })
app.post("/thenread", function(req, res)
    local nxt = req:multipart()
    local p1 = nxt(); p1:read()
    hull.sleep(200)
    local ok, err = pcall(function() local p2 = nxt(); if p2 then p2:read() end end)
    res:json({ out = ok and "read" or ("refused:" .. tostring(err):sub(1, 60)) })
end, { multipart = { max_part_size = 1024 * 1024 } })
app.post("/swallowed", function(req, res)
    pcall(function() for part in req:multipart() do part:read() end end)   -- no answer
end, { multipart = { max_total_size = 512 } })
app.get("/wait", function(req, res)
    hull.sleep(800)
    res:text("late")
end)
EOF

python3 - "$HULL" "$W" <<'PY'
import os, socket, subprocess, sys, time
hull, w = sys.argv[1:3]
passed = failed = 0
def check(name, got, want):
    global passed, failed
    if got == want: passed += 1; print("  PASS:", name)
    else: failed += 1; print("  FAIL:", name); print("    got ", got); print("    want", want)
def info(name, got): print("  INFO:", name, got)
def recv_all(c, timeout=6):
    c.settimeout(timeout); g = b""
    try:
        while True:
            x = c.recv(65536)
            if not x: break
            g += x
    except OSError: pass
    return g
def status(g): return g.split(b"\r\n", 1)[0].decode(errors="replace") if g else ""
def body(g): return g.split(b"\r\n\r\n", 1)[1] if b"\r\n\r\n" in g else b""
B = b"--b\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nAAA\r\n"
R = b"--b\r\nContent-Disposition: form-data; name=\"c\"\r\n\r\nCCC\r\n--b--\r\n"
for rt in ("js", "lua"):
    s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
    lg = open(f"{w}/log.{rt}", "w")
    P = subprocess.Popen([hull, f"{w}/app.{rt}", "-p", str(port)], stdout=lg, stderr=subprocess.STDOUT)
    t0 = time.time()
    while time.time() - t0 < 10:
        try: socket.create_connection(("127.0.0.1", port)).close(); break
        except OSError: time.sleep(0.05)
    # suspended: the first part, then the rest while the handler waits
    c = socket.create_connection(("127.0.0.1", port))
    c.sendall(b"POST /suspended HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
              b"Content-Type: multipart/form-data; boundary=b\r\nContent-Length: %d\r\n\r\n" % (len(B) + len(R)) + B)
    time.sleep(0.15)                 # the handler read part 1 and is waiting
    try: c.sendall(R)                # arrives while the request is suspended
    except OSError: pass
    t1 = time.time(); g = recv_all(c); dt = time.time() - t1; c.close()
    check(f"{rt}: suspended: answered 200 with what the handler read", (status(g), b'"a":"AAA"' in body(g).replace(b" ", b"")),
          ("HTTP/1.1 200 OK", True))
    check(f"{rt}: suspended: answered after the wait, not before", dt >= 0.15, True)
    # suspended, the whole body in one read (Content-Length, then chunked):
    # the handler is resumed, and suspends, part way through that read, so
    # the rest of the body (and its end) is in the same delivery (wxx5).
    for kind in ("onepiece", "chunked"):
        c = socket.create_connection(("127.0.0.1", port))
        bodyb = B + R
        if kind == "onepiece":
            head = (b"POST /suspended HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
                    b"Content-Type: multipart/form-data; boundary=b\r\nContent-Length: %d\r\n\r\n" % len(bodyb))
            c.sendall(head + bodyb)
        else:
            head = (b"POST /suspended HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
                    b"Content-Type: multipart/form-data; boundary=b\r\nTransfer-Encoding: chunked\r\n\r\n")
            c.sendall(head + b"%x\r\n" % len(bodyb) + bodyb + b"\r\n0\r\n\r\n")
        t1 = time.time(); g = recv_all(c); dt = time.time() - t1; c.close()
        check(f"{rt}: suspended ({kind}): answered 200 with what the handler read",
              (status(g), b'"a":"AAA"' in body(g).replace(b" ", b"")), ("HTTP/1.1 200 OK", True))
        check(f"{rt}: suspended ({kind}): answered after the wait (>= 0.35 s), not before",
              dt >= 0.35, True)
        if not (status(g) == "HTTP/1.1 200 OK" and dt >= 0.35):
            info(f"{rt}: suspended ({kind}): got", (round(dt, 3), g[:120]))
    # thenread: a second part read after awaiting an operation, the whole
    # body sent in one read - recorded (behaviour across Keel versions).
    c = socket.create_connection(("127.0.0.1", port))
    bodyb = B + R
    c.sendall(b"POST /thenread HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
              b"Content-Type: multipart/form-data; boundary=b\r\nContent-Length: %d\r\n\r\n" % len(bodyb) + bodyb)
    g = recv_all(c); c.close()
    check(f"{rt}: thenread: a part read after awaiting an operation (body in one read)",
          (status(g), body(g).replace(b" ", b"")), ("HTTP/1.1 200 OK", b'{"out":"read"}'))
    # swallowed: record what goes out
    c = socket.create_connection(("127.0.0.1", port))
    big = b"--b\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n" + b"x" * 2048 + b"\r\n--b--\r\n"
    c.sendall(b"POST /swallowed HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
              b"Content-Type: multipart/form-data; boundary=b\r\nContent-Length: %d\r\n\r\n" % len(big) + big)
    g = recv_all(c); c.close()
    info(f"{rt}: swallowed: status", status(g) or "(no answer)")
    # halfclose: FIN while suspended
    c = socket.create_connection(("127.0.0.1", port))
    c.sendall(b"GET /wait HTTP/1.1\r\nHost: x\r\n\r\n")
    c.shutdown(socket.SHUT_WR)
    g = recv_all(c, timeout=4); c.close()
    info(f"{rt}: halfclose: client got", status(g) or "(connection closed, no answer)")
    h = socket.create_connection(("127.0.0.1", port))
    h.sendall(b"GET /health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
    check(f"{rt}: the server goes on serving", body(recv_all(h)), b"ok")
    h.close()
    P.terminate()
    try: P.wait(10)
    except Exception: P.kill(); P.wait()
    lg.close()
    log = open(f"{w}/log.{rt}", errors="replace").read()
    check(f"{rt}: no crash, abort or sanitizer report", any(k in log for k in ("AddressSanitizer", "runtime error:", "Abort", "Segmentation", "double free")), False)
print(f"e2e_keel_362: {passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
PY
