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
#   split      a part read after awaiting an operation, the rest of the body
#              in the SAME socket read as the part before it (chunked): Lua
#              reads it; JS refuses with its documented error ("cannot wait
#              for more of the request body while an async operation ...") -
#              Keel 3.6.0 delivered those bytes while the request was
#              suspended (the GHSA-wxx5 behaviour), 3.6.2 holds them, so the
#              documented JS limitation now applies here too.
#   later      the rest of the body sent while the handler waits, then a
#              keep-alive follow-up request: both runtimes read the part and
#              serve the follow-up.
#   capwait    a body refused by a cap (over-size chunk) arriving while the
#              handler waits: the handler's own answer, after the wait.
#   swallowed  a multipart body refused by a cap, the handler catching the
#              error and building no answer: 200 with an empty body (Hull
#              answers from the body reader's callback, never from a resume
#              that awaits the refused body, so Keel's refusal-status
#              fallback is not on its path; unchanged from Keel 3.6.0).
#   thenread   a second part read after awaiting an operation, the whole body
#              sent in one read: still read (Hull's parser holds what the read
#              delivered).
#   halfclose  a request suspended on an operation whose client half-closes
#              (FIN) after the request: cancelled under Keel's default hang-up
#              policy (since Keel 3.5.0), nothing answered, and the server
#              goes on serving.
# Each runtime runs twice: on the event loop, and with --vm-thread
# (HULL_VM_THREAD=1); no log may say "failed to suspend" (a suspension Keel
# refused outside a driving frame). Run it with HULL= an ASan build for the
# sanitizer check to mean anything (make DEBUG=1 e2e-keel-362).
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
app.post("/split", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    await (await it.next()).value.read();
    await hull.sleep(300);
    let out;
    try { const n = await it.next(); out = n.done ? "done" : "read:" + (await n.value.read()).byteLength; }
    catch (e) { out = "err:" + String(e.message); }
    res.json({ out });
}, { multipart: { maxTotalSize: 512 } });
app.post("/capwait", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    await (await it.next()).value.read();
    await hull.sleep(600);
    let out = "none";
    try { const n = await it.next(); if (!n.done) await n.value.read(); out = "read"; } catch (e) { out = "err"; }
    res.status(422).json({ out });
}, { multipart: { maxTotalSize: 512 } });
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
app.post("/split", function(req, res)
    local nxt = req:multipart()
    nxt():read()
    hull.sleep(300)
    local ok, out = pcall(function() local p = nxt(); return p and ("read:" .. #p:read()) or "done" end)
    res:json({ out = ok and out or ("err:" .. tostring(out)) })
end, { multipart = { max_total_size = 512 } })
app.post("/capwait", function(req, res)
    local nxt = req:multipart()
    nxt():read()
    hull.sleep(600)
    local ok = pcall(function() local p = nxt(); if p then p:read() end end)
    res:status(422):json({ out = ok and "read" or "err" })
end, { multipart = { max_total_size = 512 } })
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
import itertools
for rt, vmt in itertools.product(("js", "lua"), ("", "1")):
    tag = rt + (" vm-thread" if vmt else "")
    env = dict(os.environ)
    if vmt: env["HULL_VM_THREAD"] = "1"
    else: env.pop("HULL_VM_THREAD", None)
    s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
    lg = open(f"{w}/log.{rt}{vmt}", "w")
    P = subprocess.Popen([hull, f"{w}/app.{rt}", "-p", str(port)], stdout=lg, stderr=subprocess.STDOUT, env=env)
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
    check(f"{tag}: suspended: answered 200 with what the handler read", (status(g), b'"a":"AAA"' in body(g).replace(b" ", b"")),
          ("HTTP/1.1 200 OK", True))
    check(f"{tag}: suspended: answered after the wait, not before", dt >= 0.15, True)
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
        check(f"{tag}: suspended ({kind}): answered 200 with what the handler read",
              (status(g), b'"a":"AAA"' in body(g).replace(b" ", b"")), ("HTTP/1.1 200 OK", True))
        check(f"{tag}: suspended ({kind}): answered after the wait (>= 0.35 s), not before",
              dt >= 0.35, True)
        if not (status(g) == "HTTP/1.1 200 OK" and dt >= 0.35):
            info(f"{tag}: suspended ({kind}): got", (round(dt, 3), g[:120]))
    # thenread: a second part read after awaiting an operation, the whole
    # body sent in one read - recorded (behaviour across Keel versions).
    c = socket.create_connection(("127.0.0.1", port))
    bodyb = B + R
    c.sendall(b"POST /thenread HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
              b"Content-Type: multipart/form-data; boundary=b\r\nContent-Length: %d\r\n\r\n" % len(bodyb) + bodyb)
    g = recv_all(c); c.close()
    check(f"{tag}: thenread: a part read after awaiting an operation (body in one read)",
          (status(g), body(g).replace(b" ", b"")), ("HTTP/1.1 200 OK", b'{"out":"read"}'))
    def ch(x): return b"%x\r\n" % len(x) + x + b"\r\n"
    MP = b"Content-Type: multipart/form-data; boundary=b\r\n"
    # split: the rest of the body in the same read as the part before it
    c = socket.create_connection(("127.0.0.1", port))
    c.sendall(b"POST /split HTTP/1.1\r\nHost: x\r\nConnection: close\r\n" + MP +
              b"Transfer-Encoding: chunked\r\n\r\n" + ch(B + R[:50]) + ch(R[50:]) + b"0\r\n\r\n")
    g = recv_all(c); c.close()
    if rt == "lua":
        check(f"{tag}: split: the part after the wait is read", body(g).replace(b" ", b""), b'{"out":"read:3"}')
    else:
        check(f"{tag}: split: the documented JS refusal", (status(g), b"cannot wait for more of the request body" in body(g)),
              ("HTTP/1.1 200 OK", True))
    # later: the rest sent while the handler waits, then a keep-alive follow-up
    c = socket.create_connection(("127.0.0.1", port)); c.settimeout(4)
    c.sendall(b"POST /split HTTP/1.1\r\nHost: x\r\n" + MP + b"Content-Length: %d\r\n\r\n" % (len(B) + len(R)) + B)
    time.sleep(0.15); c.sendall(R); time.sleep(0.6)
    try: c.sendall(b"GET /health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
    except OSError: pass
    g = recv_all(c); c.close()
    check(f"{tag}: later: the part is read and the follow-up served",
          (b'"out":"read:3"' in g.replace(b" ", b""), g.count(b"HTTP/1.1 200"), g.endswith(b"ok")), (True, 2, True))
    # capwait: an over-cap chunk arrives while the handler waits
    c = socket.create_connection(("127.0.0.1", port))
    t0 = time.time()                 # the handler's 600 ms wait starts after this; an early answer
                                     # (the refusal answered at once) comes ~0.1 s in
    c.sendall(b"POST /capwait HTTP/1.1\r\nHost: x\r\nConnection: close\r\n" + MP +
              b"Transfer-Encoding: chunked\r\n\r\n" +
              ch(B + b"--b\r\nContent-Disposition: form-data; name=\"c\"\r\n\r\n"))   # part a complete
    time.sleep(0.1)                  # the handler read part a and is waiting
    try: c.sendall(ch(b"x" * 2048) + b"0\r\n\r\n")
    except OSError: pass
    g = recv_all(c); dt = time.time() - t0; c.close()
    check(f"{tag}: capwait: the handler's own answer, after the wait",
          (status(g), body(g).replace(b" ", b""), dt >= 0.4), ("HTTP/1.1 422 Unprocessable Entity", b'{"out":"err"}', True))
    if dt < 0.4: info(f"{tag}: capwait: answered after", round(dt, 3))
    # swallowed: a refused body the handler leaves unanswered
    c = socket.create_connection(("127.0.0.1", port))
    big = b"--b\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n" + b"x" * 2048 + b"\r\n--b--\r\n"
    c.sendall(b"POST /swallowed HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
              b"Content-Type: multipart/form-data; boundary=b\r\nContent-Length: %d\r\n\r\n" % len(big) + big)
    g = recv_all(c); c.close()
    check(f"{tag}: swallowed: 200 with an empty body (unchanged since Keel 3.6.0)", (status(g), body(g)), ("HTTP/1.1 200 OK", b""))
    # halfclose: FIN while suspended
    c = socket.create_connection(("127.0.0.1", port))
    c.sendall(b"GET /wait HTTP/1.1\r\nHost: x\r\n\r\n")
    c.shutdown(socket.SHUT_WR)
    g = recv_all(c, timeout=4); c.close()
    check(f"{tag}: halfclose: cancelled, nothing answered", g, b"")
    h = socket.create_connection(("127.0.0.1", port))
    h.sendall(b"GET /health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
    check(f"{tag}: the server goes on serving", body(recv_all(h)), b"ok")
    h.close()
    P.terminate()
    try: P.wait(10)
    except Exception: P.kill(); P.wait()
    lg.close()
    log = open(f"{w}/log.{rt}{vmt}", errors="replace").read()
    check(f"{tag}: no suspension refused outside a driving frame", "failed to suspend" in log, False)
    check(f"{tag}: no crash, abort or sanitizer report", any(k in log for k in ("AddressSanitizer", "runtime error:", "Abort", "Segmentation", "double free")), False)
print(f"e2e_keel_362: {passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
PY
