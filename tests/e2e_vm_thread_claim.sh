#!/bin/sh
# e2e_vm_thread_claim.sh - --vm-thread: the entry's one atomic claim
# (docs/design/gateway_server_gaps.md D1b.2 rule 1; A9). A native call that
# ignores the stop flag (the HULL_TEST_NATIVE_SLEEP hook) makes standby
# abandon the entry; the claim decides who ends it. Owner-trace oracle: needs
# a strict build (make EXTRA_CFLAGS=-DHL_OWNER_STRICT), else it skips.
#
#   released  close() commits the stream's holder in the dispatch frame, then
#             the run is abandoned: standby took the claim, so the frame-end
#             completion completes nothing (frame_complete_refused) and the
#             loop-side branch cancels the holder (RELEASING: GONE). Both runtimes.
#   op        (JS) an op left un-awaited holds the connection (OP) when the
#             run is abandoned: the branch leaves it to the op, whose resume
#             ends the request (no cancel).
#   resumerel the same in an attached op's resume (a Keel frame of the
#             connection, handed to the VM thread with its own claim).
#   control   the same close() with no abandonment: completed in its frame.
#   op/tls    (JS) the op case over TLS, where standby sends no raw 503: the
#             branch still leaves the OP owner to its op, and the op's
#             resume - not the abandonment - answers the request.
#   opsync    (JS, TLS) a synchronous handler that leaves an op holding the
#             connection and FAILS (its time limit): the op's resume answers
#             the run's own outcome, 503 - not res as the handler left it.
# The FREE leg (finished through Keel's end-keep-alive call) and the HOLDER
# leg are not here: the first needs the Keel change; the second is not
# reachable by a run (an abandoned run is tripped, so it is over by its
# frame's end, RELEASING), and its branch is covered natively.
# Each server: zero strict stops, lifecycle counters zero at exit.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
HULL="${HULL:-build/hull}"
HULL=$(cd "$(dirname "$HULL")" && pwd)/$(basename "$HULL")
grep -aq HULL_OWNER_TRACE "$HULL" || { echo "SKIP: needs make EXTRA_CFLAGS=-DHL_OWNER_STRICT"; exit 0; }
W=$(mktemp -d)
trap 'rc=$?; if [ $rc -ne 0 ] || [ -n "${KEEP:-}" ]; then echo "kept $W (exit $rc)"; else rm -rf "$W"; fi' EXIT INT TERM
TLS=0
if command -v openssl >/dev/null 2>&1; then
    openssl req -x509 -newkey rsa:2048 -nodes -keyout "$W/k.pem" -out "$W/c.pem" \
        -days 1 -subj "/CN=localhost" </dev/null >/dev/null 2>&1 && TLS=1
fi

cat > "$W/app.js" <<'EOF'
import { app } from "hull:app";
app.manifest({ modules: ["hull/http-server@1"] });
app.get("/released", (req, res) => {
    const s = res.stream(); s.write("a"); s.close();
    hull._testNativeSleep(1200);
});
app.get("/op", async (req, res) => {
    const p = hull.sleep(100);        // takes the connection (OP)
    hull._testNativeSleep(1200);
    await p;
    res.text("late");
});
app.get("/control", (req, res) => { const s = res.stream(); s.write("a"); s.close(); });
app.get("/opsync", (req, res) => {
    hull.sleep(100).then(() => res.text("late"));   // un-awaited: it takes the connection (OP)
    hull._testNativeSleep(1200);                     // the run fails: its time limit
});
app.get("/resumerel", async (req, res) => {
    await hull.sleep(5);              // its resume is a Keel frame (attached)
    const s = res.stream(); s.write("a"); s.close();
    hull._testNativeSleep(1200);
});
EOF
cat > "$W/app.lua" <<'EOF'
app.manifest({ modules = { "hull/http-server@1" } })
app.get("/released", function(req, res)
    local s = res:stream(); s:write("a"); s:close()
    hull._test_native_sleep(1200)
end)
app.get("/control", function(req, res) local s = res:stream(); s:write("a"); s:close() end)
app.get("/resumerel", function(req, res)
    hull.sleep(5)                     -- its resume is a Keel frame (attached)
    local s = res:stream(); s:write("a"); s:close()
    hull._test_native_sleep(1200)
end)
EOF

python3 - "$HULL" "$W" "${RT:-js lua}" "$TLS" <<'PY'
import os, socket, ssl, subprocess, sys, time
def stall_stacks(pid, out):
    """A server that is not ready in time: its threads' stacks, for the kept
    log directory (macOS sample, else gdb). Best effort."""
    import shutil
    try:
        if shutil.which("sample"):
            subprocess.run(["sample", str(pid), "2", "-file", out], capture_output=True, timeout=30)
        elif shutil.which("gdb"):
            with open(out, "w") as f:
                subprocess.run(["gdb", "-p", str(pid), "-batch", "-ex", "thread apply all bt"],
                               stdout=f, stderr=subprocess.STDOUT, timeout=60)
    except Exception as e:
        open(out, "a").write("stack capture failed: %r\n" % (e,))
def wait_ready(P, logpath, port, timeout=10.0):
    """Ready when the server logged that it listens on the port and accepts
    a connection; a server that exits, or never gets there, is a failure
    reported with its log - never a silent carry-on."""
    t0 = time.time()
    while time.time() - t0 < timeout:
        if P.poll() is not None:
            raise SystemExit("server exited (%s) before it was ready:\n%s" % (P.returncode, open(logpath, errors="replace").read()[-1500:]))
        try:
            if ("listening on" in open(logpath, errors="replace").read()):
                socket.create_connection(("127.0.0.1", port)).close()
                return
        except OSError:
            pass
        time.sleep(0.05)
    stall_stacks(P.pid, logpath + ".stall-stacks")
    raise SystemExit("server not ready after %.0f s (stacks: %s.stall-stacks):\n%s" % (timeout, logpath, open(logpath, errors="replace").read()[-1500:]))
hull, w, rts, tls_ok = sys.argv[1], sys.argv[2], sys.argv[3].split(), sys.argv[4] == "1"
passed = failed = 0
def check(name, got, want):
    global passed, failed
    if got == want: passed += 1; print("  PASS:", name)
    else: failed += 1; print("  FAIL:", name); print("    got ", got); print("    want", want)

def req(port, path, tls=False):
    c = socket.create_connection(("127.0.0.1", port)); c.settimeout(6)
    if tls:
        cx = ssl.create_default_context(); cx.check_hostname = False; cx.verify_mode = ssl.CERT_NONE
        c = cx.wrap_socket(c, server_hostname="localhost")
    c.sendall(f"GET {path} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n".encode())
    g = b""
    try:
        while True:
            x = c.recv(65536)
            if not x: break
            g += x
    except OSError: pass
    c.close()
    return g

def own(lines):
    out, me = [], None
    for l in lines:
        if " " not in l: continue
        a, n = l.split(" ", 1)
        if n == "new" and me is None: me = a
        if a == me: out.append(n)
    return out

for rt, tls in [(r, False) for r in rts] + ([("js", True)] if "js" in rts and tls_ok else []):
    s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
    sfx = rt + (".tls" if tls else "")
    tr, st = f"{w}/trace.{sfx}", f"{w}/strict.{sfx}"
    lg = open(f"{w}/log.{sfx}", "w")
    targs = ["--tls-cert", f"{w}/c.pem", "--tls-key", f"{w}/k.pem"] if tls else []
    P = subprocess.Popen([hull, f"{w}/app.{rt}", "-p", str(port), "--vm-thread",
                          "--max-run-ms", "300", "--vm-thread-grace-ms", "200"] + targs,
                         stdout=lg, stderr=subprocess.STDOUT,
                         env=dict(os.environ, HULL_OWNER_TRACE=tr, HULL_OWNER_STRICT_LOG=st,
                                  HULL_TEST_LIFECYCLE="1", HULL_TEST_NATIVE_SLEEP="1"))
    lg.flush()
    wait_ready(P, f"{w}/log.{sfx}", port)
    def scen(path, settle=0.4):
        a = len(open(tr).read().splitlines()) if os.path.exists(tr) else 0
        g = req(port, path, tls); time.sleep(settle)
        return g, own(open(tr).read().splitlines()[a:])
    if tls:
        g, seq = scen("/op", 1.5)
        check("js/tls: op: the branch leaves an OP owner to its op (no cancel); its resume ends the request",
              ("abandoned_cancel" in seq, "op_resumed" in seq, seq[-2:] if len(seq) >= 2 else seq),
              (False, True, ["send", "freed"]))
        check("js/tls: op: no raw 503 over TLS; the request is answered once, by its run's outcome",
              (g.count(b"HTTP/1.1 "), g.startswith(b"HTTP/1.1 503 ")), (1, True))
        g, seq = scen("/opsync", 1.5)
        check("js/tls: opsync: a failed synchronous run's op answers the run's outcome (503 time limit)",
              (g.split(b"\r\n")[0], g.endswith(b"time limit") or g.endswith(b"time limit\n"),
               "abandoned_cancel" in seq, seq[-2:] if len(seq) >= 2 else seq),
              (b"HTTP/1.1 503 Service Unavailable", True, False, ["send", "freed"]))
        P.terminate()
        try: P.wait(15)
        except Exception: P.kill(); P.wait()
        lg.close()
        strict = open(st).read().strip() if os.path.exists(st) else ""
        lc = [l for l in open(f"{w}/log.{sfx}").read().splitlines() if "[hull:lifecycle]" in l]
        check("js/tls: no strict stop", strict, "")
        check("js/tls: every lifecycle count back to zero at exit",
              bool(lc) and "lives=0 runs=0 js_conts=0 mp_conts=0 lua_conts=0 holds=0 async_ctxs=0 unended=0 streams=0" in lc[-1], True)
        continue
    g, seq = scen("/released")
    i = seq.index("release") if "release" in seq else -1
    check(f"{rt}: released: standby's claim - the frame-end completion completes nothing, the holder is cancelled",
          seq[i + 1:i + 4] if i >= 0 else seq, ["frame_complete_refused", "abandoned_cancel", "gone"])
    check(f"{rt}: released: never released (completed) after standby took it", "released" in seq, False)
    g, seq = scen("/resumerel", 1.5)
    i = seq.index("release") if "release" in seq else -1
    check(f"{rt}: resumerel: an attached resume carries the claim - completion refused, holder cancelled",
          (seq[i + 1:i + 4] if i >= 0 else seq, "released" in seq), (["frame_complete_refused", "abandoned_cancel", "gone"], False))
    g, seq = scen("/control")
    check(f"{rt}: control: completed in its frame, clean end",
          ("frame_complete" in seq, "released" in seq, g.endswith(b"0\r\n\r\n")), (True, True, True))
    if rt == "js":
        g, seq = scen("/op", 1.5)   # the op resumes only after the native call returned
        check("js: op: the branch leaves an OP owner to its op (no cancel); its resume ends the request",
              ("abandoned_cancel" in seq, "op_resumed" in seq, seq[-2:] if len(seq) >= 2 else seq),
              (False, True, ["send", "freed"]))
        check("js: op: standby answered the plaintext entry 503 (it won the claim and the head)",
              g.startswith(b"HTTP/1.1 503 "), True)
    P.terminate()
    try: P.wait(15)
    except Exception: P.kill(); P.wait()
    lg.close()
    strict = open(st).read().strip() if os.path.exists(st) else ""
    lc = [l for l in open(f"{w}/log.{sfx}").read().splitlines() if "[hull:lifecycle]" in l]
    check(f"{rt}: no strict stop", strict, "")
    check(f"{rt}: every lifecycle count back to zero at exit",
          bool(lc) and "lives=0 runs=0 js_conts=0 mp_conts=0 lua_conts=0 holds=0 async_ctxs=0 unended=0 streams=0" in lc[-1], True)
print(f"e2e_vm_thread_claim: {passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
PY
