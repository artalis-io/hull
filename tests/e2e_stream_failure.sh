#!/bin/sh
# e2e_stream_failure.sh - D1a "Failures" with injected Keel failures: the
# ownership of a streamed response stays consistent when writing or
# publishing it fails. Needs a build with the test hook and the owner trace
# (make EXTRA_CFLAGS="-DHL_OWNER_STRICT -DHL_RES_STREAM_TEST_HOOKS"); else
# skips. Both runtimes.
#
#   head       the head fails after res.stream() armed the holder:
#              res.stream() is refused "closed", the holder is committed
#              (cut) and completed, res's other body calls refuse, no
#              response reaches the client as complete.
#   write      Keel answers a write ERROR synchronously: the write is
#              refused "closed" and the holder is committed at once, in
#              the call (rule 7), the stream cut.
#   (each handler then runs on for 1.5 s: the connection must end at the
#   failure, not at the run's end)
#   afterpark  a write parks, then Keel answers ERROR at the writable
#              edge: the commit happens in the write's wake, never at the
#              edge (rule 7); the write is refused "closed", the stream cut.
# Every case: the request's life ends released then freed, zero strict
# stops, no completion by deadline, lifecycle zero at exit, and the server
# goes on serving a fresh connection.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
HULL="${HULL:-build/hull}"
HULL=$(cd "$(dirname "$HULL")" && pwd)/$(basename "$HULL")
grep -aq HULL_OWNER_TRACE "$HULL" && grep -aq HULL_TEST_STREAM_FAIL "$HULL" || {
    echo "SKIP: needs make EXTRA_CFLAGS=\"-DHL_OWNER_STRICT -DHL_RES_STREAM_TEST_HOOKS\""; exit 0; }
W=$(mktemp -d)
trap 'rc=$?; if [ $rc -ne 0 ] || [ -n "${KEEP:-}" ]; then echo "kept $W (exit $rc)"; else rm -rf "$W"; fi' EXIT INT TERM

cat > "$W/app.js" <<'EOF'
import { app } from "hull:app";
import { log } from "hull:log";
app.manifest({ modules: ["hull/http-server@1", "hull/log@1"] });
app.get("/head", async (req, res) => {
    let code = "none", json = "allowed";
    try { res.stream(); } catch (e) { code = e.code; }
    try { res.json({ a: 1 }); } catch (e) { json = "refused"; }
    log.info("RESULT head code=" + code + " json=" + json);
    await hull.sleep(1500);   // the run goes on: the failure was committed already
});
app.get("/write", async (req, res) => {
    const s = res.stream(); let code = "none";
    try { await s.write("x"); } catch (e) { code = e.code; }
    log.info("RESULT write code=" + code);
    await hull.sleep(1500);
});
app.get("/afterpark", async (req, res) => {
    const s = res.stream(); let code = "none";
    try { await s.write("p".repeat(4 << 20)); } catch (e) { code = e.code; }
    log.info("RESULT afterpark code=" + code);
    await hull.sleep(1500);
});
app.get("/hold", (req, res) => {
    let msg = "none";
    try { res.stream({ headers: { "X-Stream-Hdr": "1" } }); } catch (e) { msg = e.message; }
    log.info("RESULT hold refused=" + (msg !== "none"));
    res.json({ fallback: true });   // a refused call changed nothing (D1a)
});
app.get("/ok", (req, res) => res.text("ok"));
EOF
cat > "$W/app.lua" <<'EOF'
local log = require("hull.log")
app.manifest({ modules = { "hull/http-server@1", "hull/log@1" } })
local function code_of(ok, err)
    if ok then return "none" end
    return tostring(err):match("%[hull:([%w_]+)%]") or tostring(err)
end
app.get("/head", function(req, res)
    local code = code_of(pcall(function() res:stream() end))
    local ok = pcall(function() res:json({ a = 1 }) end)
    log.info("RESULT head code=" .. code .. " json=" .. (ok and "allowed" or "refused"))
    hull.sleep(1500)
end)
app.get("/write", function(req, res)
    local s = res:stream()
    log.info("RESULT write code=" .. code_of(pcall(function() s:write("x") end)))
    hull.sleep(1500)
end)
app.get("/afterpark", function(req, res)
    local s = res:stream()
    log.info("RESULT afterpark code=" .. code_of(pcall(function() s:write(string.rep("p", 4 << 20)) end)))
    hull.sleep(1500)
end)
app.get("/hold", function(req, res)
    local ok = pcall(function() res:stream({ headers = { ["X-Stream-Hdr"] = "1" } }) end)
    log.info("RESULT hold refused=" .. tostring(not ok))
    res:json({ fallback = true })   -- a refused call changed nothing (D1a)
end)
app.get("/ok", function(req, res) res:text("ok") end)
EOF

python3 - "$HULL" "$W" <<'PY'
import os, socket, subprocess, sys, time
def wait_ready(P, logpath, port, timeout=10.0):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if P.poll() is not None:
            raise SystemExit("server exited (%s) before it was ready:\n%s" % (P.returncode, open(logpath, errors="replace").read()[-1500:]))
        try:
            if "listening on" in open(logpath, errors="replace").read():
                socket.create_connection(("127.0.0.1", port)).close()
                return
        except OSError:
            pass
        time.sleep(0.05)
    raise SystemExit("server not ready after %.0f s:\n%s" % (timeout, open(logpath, errors="replace").read()[-1500:]))
hull, w = sys.argv[1:3]
passed = failed = 0
def check(name, got, want):
    global passed, failed
    if got == want: passed += 1; print("  PASS:", name)
    else: failed += 1; print("  FAIL:", name); print("    got ", got); print("    want", want)
def own(lines):
    out, me = [], None
    for l in lines:
        if " " not in l: continue
        a, n = l.split(" ", 1)
        if n == "new" and me is None: me = a
        if a == me:
            out.append(n)
            if n == "freed": break
    return out
def get(port, path, slow=False):
    c = socket.create_connection(("127.0.0.1", port)); c.settimeout(6)
    t0 = time.time()
    c.sendall(f"GET {path} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n".encode())
    if slow:
        c.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096); time.sleep(0.5)
    g = b""
    try:
        while True:
            x = c.recv(65536)
            if not x: break
            g += x
    except OSError: pass
    c.close()
    get.eof_ms = int((time.time() - t0) * 1000)
    return g

for rt in ("js", "lua"):
    for mode, path, want in (("head", "/head", "RESULT head code=closed json=refused"),
                             ("write", "/write", "RESULT write code=closed"),
                             ("afterpark", "/afterpark", "RESULT afterpark code=closed")):
        tag = f"{rt}.{mode}"
        s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
        tr, st, lp = f"{w}/trace.{tag}", f"{w}/strict.{tag}", f"{w}/log.{tag}"
        lg = open(lp, "w")
        P = subprocess.Popen([hull, f"{w}/app.{rt}", "-p", str(port)], stdout=lg, stderr=subprocess.STDOUT,
                             env=dict(os.environ, HULL_OWNER_TRACE=tr, HULL_OWNER_STRICT_LOG=st,
                                      HULL_TEST_LIFECYCLE="1", HULL_TEST_STREAM_FAIL=mode))
        lg.flush()
        wait_ready(P, lp, port)
        g = get(port, path, slow=(mode == "afterpark"))
        eof_ms = get.eof_ms
        time.sleep(0.3)
        ok = get(port, "/ok")
        time.sleep(0.2)
        P.terminate()
        try: P.wait(15)
        except Exception: P.kill(); P.wait()
        lg.close()
        log = open(lp, errors="replace").read()
        res = [l.split("RESULT ", 1)[1].strip() for l in log.splitlines() if "RESULT " in l]
        seq = own(open(tr).read().splitlines()) if os.path.exists(tr) else []
        strict = open(st).read().strip() if os.path.exists(st) else ""
        lc = [l for l in log.splitlines() if "[hull:lifecycle]" in l]
        zero = bool(lc) and "lives=0 runs=0 js_conts=0 mp_conts=0 lua_conts=0 holds=0 async_ctxs=0 unended=0 streams=0" in lc[-1]
        print(f"  INFO: {tag}: client got {len(g)} bytes, head={g[:12]!r}, terminator={g.endswith(b'0' + bytes([13,10,13,10]))}; trace={seq}")
        check(f"{tag}: the call is refused closed", res, [want[len('RESULT '):]])
        check(f"{tag}: the client never sees a complete response", g.endswith(b"0\r\n\r\n"), False)
        check(f"{tag}: the holder was committed and completed (release, released, freed)",
              ("release" in seq, seq[-2:]), (True, ["released", "freed"]))
        check(f"{tag}: no strict stop, no deadline completion, lifecycle zero",
              (strict, log.count("by its deadline"), zero), ("", 0, True))
        check(f"{tag}: the server goes on serving", ok.endswith(b"ok"), True)
        # Committed at once (D1a Failures, rule 7): the connection ends while
        # the run still sleeps its 1.5 s, not when the run ends.
        if mode == "afterpark":
            # Megabytes may already sit in the kernel's send buffer (Linux autotunes it), so the
            # client's EOF can trail the failure by the time it takes to read them: the order is
            # read from the trace instead. The holder is released before the run's post-failure
            # sleep is noted (its second wait), not at the run's end.
            waits = [i for i, n in enumerate(seq) if n.startswith("wait")]
            rel = seq.index("release") if "release" in seq else len(seq)
            check(f"{tag}: the holder is released at the failure, before the run's sleep",
                  len(waits) >= 1 and rel < (waits[1] if len(waits) > 1 else len(seq)) and rel > waits[0], True)
        else:
            check(f"{tag}: the connection ends at the failure, not at the run's end ({eof_ms} ms from the request)",
                  eof_ms < 1000, True)
        check(f"{tag}: the failure itself committed the holder (commit, then release)",
              "commit" in seq and seq.index("commit") < seq.index("release") if "release" in seq else False, True)
# A refusal after every earlier check passed (the holder cannot be armed):
# the response is unchanged, so the app's fallback answer carries none of the
# refused stream's headers (D1a; review L2 of the Keel 4.0 rebase).
for rt in ("js", "lua"):
    tag = f"{rt}.hold"
    s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
    lp = f"{w}/log.{tag}"
    lg = open(lp, "w")
    P = subprocess.Popen([hull, f"{w}/app.{rt}", "-p", str(port)], stdout=lg, stderr=subprocess.STDOUT,
                         env=dict(os.environ, HULL_TEST_STREAM_FAIL="hold"))
    wait_ready(P, lp, port)
    g = get(port, "/hold")
    P.terminate()
    try: P.wait(15)
    except Exception: P.kill(); P.wait()
    lg.close()
    log = open(lp, errors="replace").read()
    res = [l.split("RESULT ", 1)[1].strip() for l in log.splitlines() if "RESULT " in l]
    head = g.split(b"\r\n\r\n", 1)[0].decode(errors="replace").lower()
    check(f"{tag}: the call is refused", res, ["hold refused=true"])
    check(f"{tag}: the fallback answer is the app's (200, JSON)",
          (head.split("\r\n", 1)[0], "content-type: application/json" in head), ("http/1.1 200 ok", True))
    check(f"{tag}: none of the refused stream's headers went out", "x-stream-hdr" in head, False)
print(f"e2e_stream_failure: {passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
PY
