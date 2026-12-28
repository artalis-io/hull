#!/bin/sh
# e2e_stream_pipeline.sh - A9 at the pinned Keel: a streamed response
# (res.stream(), D1b) with a second request sent on the same connection,
# in its own TLS record (or TCP segment), after the stream started - both
# runtimes, plaintext and TLS, with and without --vm-thread. The oracle is
# the owner trace (A7: completion is not delivery); a strict build writes it
# (make EXTRA_CFLAGS=-DHL_OWNER_STRICT), else this skips.
#
#   For each send delay (20 ms and up: its own segment / record) (the second request arriving before the first
#   write's wake, while the run sleeps, around the run's end):
#   - the first request's terminal transition (released) precedes every
#     event of the second request's life, and only `freed` of the first
#     follows - no dispatch nested inside the holder's completion (A5);
#   - both are answered, in order, the stream ending cleanly;
#   - zero strict stops, no completion by deadline, lifecycle zero at exit.
#
# Not here (blocked on the Keel prerequisites): the same with Keel's
# carry-due scheduling (a second request already inside the TLS engine at
# completion - baseline B2) and the --vm-thread FREE leg (end keep-alive).
# A request in the same segment as the first is not served by the pinned
# Keel (baseline B3, inherited); not asserted.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
HULL="${HULL:-build/hull}"
HULL=$(cd "$(dirname "$HULL")" && pwd)/$(basename "$HULL")
grep -aq HULL_OWNER_TRACE "$HULL" || { echo "SKIP: needs make EXTRA_CFLAGS=-DHL_OWNER_STRICT"; exit 0; }
command -v openssl >/dev/null 2>&1 || { echo "SKIP: needs openssl"; exit 0; }
W=$(mktemp -d)
trap 'rc=$?; if [ $rc -ne 0 ] || [ -n "${KEEP:-}" ]; then echo "kept $W (exit $rc)"; else rm -rf "$W"; fi' EXIT INT TERM
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$W/k.pem" -out "$W/c.pem" \
    -days 1 -subj "/CN=localhost" </dev/null >/dev/null 2>&1

cat > "$W/app.js" <<'EOF'
import { app } from "hull:app";
app.manifest({ modules: ["hull/http-server@1"] });
app.get("/s", async (req, res) => {
    const s = res.stream();
    await s.write("a".repeat(70000));     // may park (TLS records)
    await hull.sleep(150);
    await s.write("b");
    await hull.sleep(150);
    await s.write("c");                    // the run's end commits the holder
});
app.get("/after", (q, r) => r.text("after"));
EOF
cat > "$W/app.lua" <<'EOF'
app.manifest({ modules = { "hull/http-server@1" } })
app.get("/s", function(req, res)
    local s = res:stream()
    s:write(string.rep("a", 70000))
    hull.sleep(150)
    s:write("b")
    hull.sleep(150)
    s:write("c")
end)
app.get("/after", function(q, r) r:text("after") end)
EOF

python3 - "$HULL" "$W" <<'PY'
import os, socket, ssl, subprocess, sys, time
def stall_stacks(pid, out):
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
    stall_stacks(P.pid, logpath + ".stall-stacks")
    raise SystemExit("server not ready after %.0f s:\n%s" % (timeout, open(logpath, errors="replace").read()[-1500:]))
hull, w = sys.argv[1:3]
passed = failed = 0
def check(name, got, want):
    global passed, failed
    if got == want: passed += 1; print("  PASS:", name)
    else: failed += 1; print("  FAIL:", name); print("    got ", got); print("    want", want)

def lives(trace):
    cur, seq, ev = {}, 0, []
    for l in trace:
        if " " not in l: continue
        a, n = l.split(" ", 1)
        if a == "0": continue
        if n == "new": seq += 1; cur[a] = seq
        if a in cur: ev.append((cur[a], n))
        if n == "freed" and a in cur: del cur[a]
    out = {}
    for i, n in ev: out.setdefault(i, []).append(n)
    return [out[i] for i in sorted(out)], ev

def dechunk(b):
    out, i = b"", 0
    while True:
        j = b.find(b"\r\n", i)
        if j < 0: return out, False
        n = int(b[i:j].split(b";")[0], 16)
        if n == 0: return out, True
        out += b[j + 2:j + 2 + n]; i = j + 2 + n + 2

def one(rt, mode, vmt, delay):
    s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
    tag = f"{rt}.{mode}.{'vmt' if vmt else 'loop'}.{'seg' if delay < 0 else int(delay * 1000)}"
    tr, st, lp = f"{w}/trace.{tag}", f"{w}/strict.{tag}", f"{w}/log.{tag}"
    lg = open(lp, "w")
    args = [hull, f"{w}/app.{rt}", "-p", str(port)]
    if mode == "tls": args += ["--tls-cert", f"{w}/c.pem", "--tls-key", f"{w}/k.pem"]
    if vmt: args += ["--vm-thread"]
    P = subprocess.Popen(args, stdout=lg, stderr=subprocess.STDOUT,
                         env=dict(os.environ, HULL_OWNER_TRACE=tr, HULL_OWNER_STRICT_LOG=st,
                                  HULL_TEST_LIFECYCLE="1"))
    lg.flush()
    wait_ready(P, lp, port)
    c = socket.create_connection(("127.0.0.1", port))
    if mode == "tls":
        cx = ssl.create_default_context(); cx.check_hostname = False; cx.verify_mode = ssl.CERT_NONE
        c = cx.wrap_socket(c, server_hostname="localhost")
    if delay < 0:   # B3: both in one write (one segment / record)
        c.sendall(b"GET /s HTTP/1.1\r\nHost: x\r\n\r\nGET /after HTTP/1.1\r\nHost: x\r\n\r\n")
    else:
        c.sendall(b"GET /s HTTP/1.1\r\nHost: x\r\n\r\n")
        time.sleep(delay)
        c.sendall(b"GET /after HTTP/1.1\r\nHost: x\r\n\r\n")   # its own record / segment
    c.settimeout(6); g = b""
    try:
        while not g.endswith(b"after"):
            x = c.recv(65536)
            if not x: break
            g += x
    except OSError: pass
    c.close(); time.sleep(0.3)
    P.terminate()
    try: P.wait(15)
    except Exception: P.kill(); P.wait()
    lg.close()
    log = open(lp, errors="replace").read()
    trace = open(tr).read().splitlines() if os.path.exists(tr) else []
    strict = open(st).read().strip() if os.path.exists(st) else ""
    lc = [l for l in log.splitlines() if "[hull:lifecycle]" in l]
    zero = bool(lc) and "lives=0 runs=0 js_conts=0 mp_conts=0 lua_conts=0 holds=0 async_ctxs=0 unended=0 streams=0" in lc[-1]
    ls, ev = lives(trace)
    if len(ls) >= 2:
        termk = [k for k, (i, n) in enumerate(ev) if i == 1 and n in ("send", "released")]
        second = min(k for k, (i, n) in enumerate(ev) if i == 2)
        after = {n for k, (i, n) in enumerate(ev) if i == 1 and k > second}
        order = "sequential" if termk and termk[-1] < second and after <= {"freed"} else "nested"
    else:
        order = "lives=%d" % len(ls)
    h1 = g.find(b"\r\n\r\n")
    body, clean = dechunk(g[h1 + 4:]) if h1 >= 0 else (b"", False)
    want = b"a" * 70000 + b"bc"
    if delay < 0:
        # Inherited (B3): the pinned Keel may not serve a request that came
        # in the same segment; Hull's side is asserted, Keel's recorded.
        print(f"  INFO: {tag}: same-segment second request served by Keel: {g.endswith(b'after')} ({order})")
        check(f"{tag}: the stream whole and ended cleanly", (body == want, clean), (True, True))
        check(f"{tag}: if the second request ran, it started after the stream's request ended",
              order in ("sequential", "lives=1"), True)
    else:
        check(f"{tag}: the second request starts after the stream's request ended", order, "sequential")
        check(f"{tag}: both answered in order, the stream whole and ended cleanly",
              (body == want, clean, g.endswith(b"after")), (True, True, True))
    check(f"{tag}: the stream's request ends released, then freed", ls[0][-2:] if ls else None, ["released", "freed"])
    check(f"{tag}: no strict stop, no deadline completion, lifecycle zero",
          (strict, log.count("by its deadline"), zero), ("", 0, True))

for rt in ("js", "lua"):
    for mode in ("plain", "tls"):
        for vmt in (False, True):
            for delay in (-1, 0.02, 0.05, 0.2, 0.32):
                one(rt, mode, vmt, delay)
print(f"e2e_stream_pipeline: {passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
PY
