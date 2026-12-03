#!/bin/sh
# e2e_owner_trace.sh: the exact owner transitions of each scenario (shared/
# req_owner.h, docs/design/gateway_server_gaps.md D1a), from the trace a
# strict build writes (make EXTRA_CFLAGS=-DHL_OWNER_STRICT). HTTP answers
# alone do not show who had the connection.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -e
HULL="${HULL:-build/hull}"; RT="${RT:-lua js}"
command -v python3 >/dev/null 2>&1 || { echo "SKIP: needs python3"; exit 0; }
grep -aq HULL_OWNER_TRACE "$HULL" || { echo "SKIP: needs make EXTRA_CFLAGS=-DHL_OWNER_STRICT"; exit 0; }
HULL=$(cd "$(dirname "$HULL")" && pwd)/$(basename "$HULL")
T=$(mktemp -d "${TMPDIR:-/tmp}/hot.XXXXXX"); T=$(cd "$T" && pwd -P); trap 'rm -rf "$T"' EXIT
cat > "$T/app.lua" <<'EOF'
app.manifest({ modules = { "hull/http-server@1", "hull/timers@1", "hull/db@1" } })
app.get("/ping", function(q, r) r:text("pong") end)
app.get("/sync", function(q, r) r:text("ok") end)
app.get("/syncerr", function(q, r) error("x") end)
app.get("/wait", function(q, r) hull.sleep(10); r:text("ok") end)
app.get("/wait2", function(q, r) hull.sleep(10); hull.sleep(10); r:text("ok") end)
app.get("/waiterr", function(q, r) hull.sleep(10); error("x") end)
app.get("/long", function(q, r) hull.sleep(3000); r:text("ok") end)
local db = require("hull.db")
-- A wait refused after it was made (the worker queue is full): undone.
local function fill() local c = db.default(); for i = 1, 8 do hull.async(function() pcall(c.async.query, "SELECT 1") end) end return c end
-- 409: the queue was not full (the precondition, not the outcome); the harness fills again.
app.get("/undo", function(q, r) local c = fill(); local ok, e = pcall(c.async.query, "SELECT 1"); if ok then r:status(409):text("not-full") return end r:text("ok") end)
app.get("/undowait", function(q, r) local c = fill(); local ok = pcall(c.async.query, "SELECT 1"); if ok then r:status(409):text("not-full") return end hull.sleep(20); r:text("ok") end)
app.get("/task", function(q, r) local t = hull.async(function() hull.sleep(10) end); t:wait(); r:text("ok") end)
app.get("/fire", function(q, r) hull.async(function() hull.sleep(150); hull.sleep(10) end); r:text("ok") end)
local n, again = 0, false
app.every(300, function() n = n + 1; if n == 1 or again then again = false; hull.sleep(5); hull.sleep(5) end end)
app.get("/waitthentimer", function(q, r) hull.sleep(10); again = true; r:text("ok") end)
app.use("GET", "/mw/*", function(q, r) return 0 end)
app.get("/mw/x", function(q, r) hull.sleep(5); r:text("ok") end)
app.post("/mp", function(req, res) local n = 0; for p in req:multipart() do n = n + #(p:read() or "") end res:text("mp=" .. n) end, { multipart = { max_part_size = 1 << 20 } })
EOF
cat > "$T/app.js" <<'EOF'
import { app } from "hull:app";
import { db } from "hull:db";
app.manifest({ modules: ["hull/http-server@1", "hull/timers@1", "hull/db@1"] });
const sl = (n) => hull.sleep(n);
app.get("/ping", (q, r) => r.text("pong"));
app.get("/sync", (q, r) => r.text("ok"));
app.get("/syncerr", () => { throw new Error("x"); });
app.get("/wait", async (q, r) => { await sl(10); r.text("ok"); });
app.get("/wait2", async (q, r) => { await sl(10); await sl(10); r.text("ok"); });
app.get("/waiterr", async () => { await sl(10); throw new Error("x"); });
app.get("/long", async (q, r) => { await sl(3000); r.text("ok"); });
app.get("/all", async (q, r) => { await Promise.all([sl(10), sl(40), sl(70)]); r.text("ok"); });
app.get("/allerr", async () => { await Promise.all([sl(10), sl(40)]); throw new Error("x"); });
app.get("/allwait", async (q, r) => { await Promise.all([sl(10), sl(40)]); await sl(10); r.text("ok"); });
app.get("/race", async (q, r) => { await Promise.race([sl(10), sl(60)]); r.text("ok"); });
app.get("/race2", async (q, r) => { await Promise.race([sl(60), sl(10)]); r.text("ok"); });
app.get("/unawaited", (q, r) => { sl(40); r.text("ok"); });
app.get("/unawaited2", async (q, r) => { await sl(10); sl(40); r.text("ok"); });
app.get("/undriven", async (q, r) => { await new Promise(() => {}); });
app.get("/waitundriven", async (q, r) => { await sl(10); await new Promise(() => {}); });
app.get("/allundriven", async (q, r) => { await Promise.all([sl(10), sl(40)]); await new Promise(() => {}); });
app.get("/longall", async (q, r) => { await Promise.all([sl(20), sl(3000)]); r.text("ok"); });
// Runs until the instruction budget stops it: the same work on any machine
// (about 150 ms on a fast x86), which keeps the queue full far longer than
// the harness's 20 ms between sending /fillq and probing. (/fillq itself is
// answered only once its queries end - the hold - so it is not awaited.)
const SLOW = "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x<1000000000000) SELECT count(*) FROM c";
app.get("/fillq", (q, r) => { const c = db.default(); for (let i = 0; i < 4; i++) { try { c.async.query(SLOW).catch(() => {}); } catch (e) {} } r.text("ok"); });
// A wait refused after it was made (the worker queue is full): undone.
// false: the queue was not full - the precondition, not the outcome. Such a
// request answers 409 and the harness fills the queue again.
const refused = () => { try { db.default().async.query("SELECT 1").catch(() => {}); } catch (e) { return true; } return false; };
app.get("/undo", (q, r) => { if (!refused()) return r.status(409).text("not-full"); r.text("ok"); });
app.get("/undowait", async (q, r) => { if (!refused()) return r.status(409).text("not-full"); await sl(20); r.text("ok"); });
let g = null;
app.get("/foreign1", async () => { await new Promise((res) => { g = res; }); await sl(10); });
app.get("/foreign2", async (q, r) => { g(); await null; await null; await null; r.text("ok"); });
const mp = { multipart: { maxPartSize: 1 << 20 } };
app.post("/early", async (q, r) => { for await (const p of q.multipart()) { p.read(); r.status(400).text("no"); return; } }, mp);
app.post("/earlythrow", async (q, r) => { for await (const p of q.multipart()) { p.read(); throw new Error("x"); } }, mp);
app.post("/earlytrip", async (q, r) => { for await (const p of q.multipart()) { p.read(); for (;;) {} } }, mp);
let n = 0, again = false;
app.every(300, async () => { n++; if (n === 1 || again) { again = false; await sl(5); await sl(5); } });
app.get("/waitthentimer", async (q, r) => { await sl(10); again = true; r.text("ok"); });
app.use("GET", "/mw/*", () => 0);
app.get("/mw/x", async (q, r) => { await sl(5); r.text("ok"); });
app.post("/mp", async (req, res) => { let n = 0; for await (const p of req.multipart()) for await (const c of p.chunks()) n += c.byteLength; res.text("mp=" + n); }, { multipart: { maxPartSize: 1 << 20 } });
EOF
cat > "$T/t.py" <<'EOF'
import os, re, signal, socket, subprocess, sys, threading, time
hull, d, rt = sys.argv[1:4]; tr = d + "/trace"; ab = d + "/aborts"; np = nf = 0
s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
lg = open(d + "/log", "w")
P = subprocess.Popen([hull, d + "/app." + rt, "-p", str(port), "-d", ":memory:", "--drain-timeout", "100", "--workers", "1", "--queue-capacity", "1", "--max-instructions", "30000000"] + (["--vm-thread"] if os.environ.get("HULL_VM_THREAD") else []), stdout=lg, stderr=lg,
                     env=dict(os.environ, HULL_OWNER_TRACE=tr, HULL_OWNER_STRICT_LOG=ab))
def eq(n, got, want):
    global np, nf
    if got == want: np += 1; print("  PASS: %s: %s" % (rt, n))
    else: nf += 1; print("  FAIL: %s: %s\n    got  %s\n    want %s" % (rt, n, got, want))
def conn():
    c = socket.create_connection(("127.0.0.1", port)); c.settimeout(5); return c
def req(p, hang=None, post=None):
    c = conn()
    if post is None: c.sendall(b"GET %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n" % p.encode())
    else:
        h = b"POST %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Type: multipart/form-data; boundary=b\r\nContent-Length: %d\r\n\r\n" % (p.encode(), len(post))
        c.sendall(h + post[:100]); time.sleep(.15)
        if hang is None: c.sendall(post[100:])
    if hang is not None: time.sleep(hang); c.close(); return "hung"
    b = b""
    try:
        while True:
            x = c.recv(9999)
            if not x: break
            b += x
    except OSError: pass
    return b.split(b" ")[1].decode() if b" " in b else "NONE"
for _ in range(80):
    try: req("/ping"); break
    except OSError: time.sleep(.1)
time.sleep(1.2)   # past the timer's first run
def lines(): return open(tr).read().split("\n")[:-1]
first = lines()
def owners(ls):
    out = {}; order = []
    live = {}
    for l in ls:
        o, w = l.split(" ", 1)
        if o != "0" and w != "new" and o not in live and w != "freed": out.setdefault("none", []).append("older request: " + w); continue
        if o == "0": out.setdefault("none", []).append(w); continue
        if w == "new": live[o] = len(order); order.append([])
        if o in live and w != "freed": order[live[o]].append(w)
    return order, out.get("none", [])
def scen(p, hang=None, post=None, settle=.15):
    a = len(lines()); r = req(p, hang, post); time.sleep(settle); o, none = owners(lines()[a:]); return r, o, none
W = ["wait conn=1"]
PRE = ["new"]
def seq(*x): return PRE + list(x)   # "freed" is the collector's: checked at the end
try:
    o, none = owners(first)
    eq("a timer's waits belong to no request", none, ["wait conn=0", "wait conn=0"])
    eq("/ping sent by its own frame", [x for x in o if x == seq("send")] != [] and all(x == seq("send") for x in o), True)
    for p, st, want in [("/sync", "200", seq("send")), ("/syncerr", "500", seq("send")),
        ("/wait", "200", seq("take_op", "wait conn=1", "op_resumed", "send")),
        ("/wait2", "200", seq("take_op", "wait conn=1", "op_resumed", "take_op", "wait conn=1", "op_resumed", "send")),
        ("/waiterr", "500", seq("take_op", "wait conn=1", "op_resumed", "send")),
        ("/undo", "200", seq("take_op", "wait conn=1", "undo_op", "send")),
        ("/undowait", "200", seq("take_op", "wait conn=1", "undo_op", "take_op", "wait conn=1", "op_resumed", "send"))]:
        if p.startswith("/undo"):
            # The queue must be full when the op is made. A 409 says it was
            # not (the precondition): fill again, a bounded number of times.
            for attempt in range(6):
                if rt == "js":
                    # Fill, then probe 20 ms later (not awaited: /fillq is held
                    # until its queries end, and they keep the queue full ~150 ms+).
                    time.sleep(1.5); threading.Thread(target=req, args=("/fillq",)).start(); time.sleep(.02)
                r, o, none = scen(p)
                if r != "409": break
                print("    (%s: queue not full on attempt %d; filling again)" % (p, attempt + 1)); time.sleep(1.5)
            eq(p, (r, [x for x in o if "undo_op" in x] if rt == "js" else o), (st, [want]))
            if rt == "js": time.sleep(1.5)
            continue
        eq(p, scen(p)[:2], (st, [want]))
    if rt == "js":
        T1 = ("take_op", "wait conn=1"); D1 = ("wait conn=0",)
        for p, st, want, settle in [
            ("/all", "200", seq(*T1, *D1, *D1, "op_resumed", "hold", "release", "due", "released"), .2),
            ("/allerr", "500", seq(*T1, *D1, "op_resumed", "hold", "release", "due", "released"), .2),
            ("/allwait", "200", seq(*T1, *D1, "op_resumed", "hold", *D1, "release", "due", "released"), .2),
            ("/race", "200", seq(*T1, *D1, "op_resumed", "send"), .3),
            ("/race2", "200", seq(*T1, *D1, "op_resumed", "send"), .3),
            ("/unawaited", "200", seq(*T1, "op_resumed", "send"), .3),
            ("/unawaited2", "200", seq(*T1, "op_resumed", *T1, "op_resumed", "send"), .3),
            ("/undriven", "200", seq("send"), .15),
            ("/waitundriven", "200", seq(*T1, "op_resumed", "send"), .15),
            ("/allundriven", "200", seq(*T1, *D1, "op_resumed", "hold", "release", "due", "released"), .2)]:
            r, o, none = scen(p, settle=settle); eq(p, (r, o), (st, [want]))
        eq("hang-up while the holder has it: gone", scen("/longall", hang=.3, settle=.5)[:2], ("hung", [seq(*T1, *D1, "op_resumed", "hold", "gone")]))
        for p, st in (("/early", "400"), ("/earlythrow", "500"), ("/earlytrip", "500")):
            a = len(lines()); c = conn(); c.settimeout(4)
            c.sendall(b"POST %s HTTP/1.1\r\nHost: x\r\nContent-Type: multipart/form-data; boundary=b\r\nContent-Length: 5000\r\n\r\n" % p.encode()); time.sleep(.1)
            c.sendall(b"--b\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nxxxx")
            try: b = c.recv(999)
            except OSError: b = b"HTTP/1.1 TIMEOUT"
            time.sleep(.1); o, none = owners(lines()[a:])
            eq("%s: a run that ends does not wait for a body nobody reads" % p, (b.split(b" ")[1].decode() if b else "CLOSED", [k[-2:] for k in o]), (st, [["read_left", "send"]]))
            c.close(); time.sleep(.2); o, none = owners(lines()[a:]); eq("%s: ... and the read does nothing to the owner later" % p, [k[-1:] for k in o], [["send"]])
        c = conn(); a = len(lines()); r = []
        for p in (b"/all", b"/wait", b"/all", b"/sync"):
            c.sendall(b"GET %s HTTP/1.1\r\nHost: x\r\n\r\n" % p); r.append(c.recv(9999).split(b" ")[1].decode())
        time.sleep(.2); o, none = owners(lines()[a:]); eq("keep-alive after a release: each request its own, once", (r, [k[-1] for k in o], none), (["200"] * 4, ["released", "send", "released", "send"], []))
        c.close(); req("/foreign1"); r, o, none = scen("/foreign2", settle=.3)
        eq("another run's wait belongs to no request and takes nothing", (r, o, none), ("200", [seq("send")], ["wait conn=0"]))
    eq("hang-up during a wait: gone, never answered", scen("/long", hang=.25, settle=.5)[:2], ("hung", [seq("take_op", "wait conn=1", "gone")]))
    if rt == "lua":
        r, o, none = scen("/task"); eq("a task's wait belongs to no request; its waiter's does", (r, o, none), ("200", [seq("take_op", "wait conn=1", "op_resumed", "send")], ["wait conn=0"]))
        r, o, none = scen("/fire", settle=.5); eq("a task that outlives its request never has it", (r, o, none), ("200", [seq("send")], ["wait conn=0", "wait conn=0"]))
    r, o, none = scen("/waitthentimer", settle=.6); eq("a timer after a resumed request belongs to no request", (r, o, none), ("200", [seq("take_op", "wait conn=1", "op_resumed", "send")], ["wait conn=0", "wait conn=0"]))
    r, o, none = scen("/mw/x"); eq("middleware's request is its own; the handler's waits", (r, sorted(o)), ("200", sorted([seq(), seq("take_op", "wait conn=1", "op_resumed", "send")])))
    B = b"--b\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n" + b"x" * 3000 + b"\r\n--b--\r\n"
    r, o, none = scen("/mp", post=B); k = o[0] if o else []
    eq("a parked body read takes and gives back the connection", (r, len(o), re.sub(r"^(take_op,wait conn=1,op_resumed,)+send$", "ok", ",".join(k[1:]))), ("200", 1, "ok"))
    r, o, none = scen("/mp", hang=.2, post=B, settle=.5); k = o[0] if o else []
    eq("hang-up during a parked body read: the parser's error resumes it, its own frame answers", (k[:4], k[-1:]), (seq("take_op", "wait conn=1", "op_resumed"), ["send"]))
    a = len(lines()); c2 = conn(); c2.sendall(b"POST /mp HTTP/1.1\r\nHost: x\r\nContent-Type: multipart/form-data; boundary=b\r\nContent-Length: %d\r\n\r\n" % len(B) + B[:100]); time.sleep(.2)
    c = conn(); c.sendall(b"GET /long HTTP/1.1\r\nHost: x\r\n\r\n"); time.sleep(.3); P.send_signal(signal.SIGTERM)
    try: rc = P.wait(15)
    except subprocess.TimeoutExpired: rc = "HUNG"
    o, none = owners(lines()[a:]); eq("teardown during a wait and a parked body read: both gone, exit 0", (rc, sorted(k[-1:] for k in o), o[-1:]), (0, [["gone"], ["gone"]], [seq("take_op", "wait conn=1", "gone")]))
    eq("no request leaked its life", sum(1 for l in lines() if l.endswith(" new")), sum(1 for l in lines() if l.endswith(" freed")))
finally:
    if P.poll() is None: P.kill(); P.wait()
    eq("no strict abort", open(ab).read() if os.path.exists(ab) else "", "")
    print("RESULT %d %d" % (np, nf))
EOF
p=0; f=0
for rt in $RT; do python3 "$T/t.py" "$HULL" "$T" "$rt" > "$T/out" 2>&1 || true; grep -v ^RESULT "$T/out"; r=$(grep ^RESULT "$T/out" || echo "RESULT 0 1"); p=$((p + $(echo "$r" | cut -d' ' -f2))); f=$((f + $(echo "$r" | cut -d' ' -f3))); ! grep -q Traceback "$T/out" || f=$((f + 1)); rm -f "$T/trace" "$T/aborts"; done
echo "e2e_owner_trace: $p passed, $f failed"
[ "$f" -eq 0 ]
