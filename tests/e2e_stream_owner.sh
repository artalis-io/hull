#!/bin/sh
# e2e_stream_owner.sh - where a res.stream() holder is completed
# (docs/design/gateway_server_gaps.md D1b.2 rules 1-2; A5, A7; ResponseOwner
# O22 / O23). Owner-trace oracle (completion is not delivery): needs a strict
# build (make EXTRA_CFLAGS=-DHL_OWNER_STRICT), else it skips.
#
#   inframe    close() in the handler's dispatch frame, then more of the
#              handler's code (an op made after close): completed at the
#              frame's END - after that code - and never listed (rule 1).
#   resume     the stream opened and closed in an attached op's resume (a
#              Keel frame of the connection): completed at its end.
#   endframe   a synchronous handler returns with the stream open: the
#              run's end commits it, completed at the dispatch frame's end.
#   detached   close() in a detached resume: listed, completed by that
#              entry's exit (due-join | exit | due-complete), no frame end.
#   enddet     the run ends in a detached resume with the stream open: the
#              same through the list.
#   adopt_a/b  (JS) the stream opened after `await Promise.all([...])`,
#              its status and headers chosen from what came back, in both
#              resume orders: from a detached continuation it adopts the
#              run's holder through its token (D1a; Keel's ruling: a stream
#              may be begun through the token), from the holder op's own
#              resume it arms one. Either way it streams.
# Each: the request's owner sequence, zero strict stops, every lifecycle
# count (streams included) back to zero at exit.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
HULL="${HULL:-build/hull}"
HULL=$(cd "$(dirname "$HULL")" && pwd)/$(basename "$HULL")
grep -aq HULL_OWNER_TRACE "$HULL" || { echo "SKIP: needs make EXTRA_CFLAGS=-DHL_OWNER_STRICT"; exit 0; }
W=$(mktemp -d)
trap 'rc=$?; if [ $rc -ne 0 ] || [ -n "${KEEP:-}" ]; then echo "kept $W (exit $rc)"; else rm -rf "$W"; fi' EXIT INT TERM

cat > "$W/app.js" <<'EOF'
import { app } from "hull:app";
app.manifest({ modules: ["hull/http-server@1"] });
app.get("/inframe", (req, res) => {
    const s = res.stream(); s.write("x"); s.close();
    hull.sleep(1);            // code after close(), in the same frame
});
app.get("/resume", async (req, res) => {
    await hull.sleep(5);      // takes the connection; its resume is a Keel frame
    const s = res.stream(); await s.write("x"); s.close();
});
app.get("/endframe", (req, res) => { const s = res.stream(); s.write("x"); });
app.get("/detached", async (req, res) => {
    const s = res.stream(); await s.write("x");
    await hull.sleep(5);      // detached: the stream holds the connection
    s.close();
});
app.get("/enddet", async (req, res) => {
    const s = res.stream(); await s.write("x");
    await hull.sleep(5);
});
for (const [path, a, b] of [["/adopt_a", 5, 60], ["/adopt_b", 60, 5]]) {
    app.get(path, async (req, res) => {
        const [x, y] = await Promise.all([hull.sleep(a).then(() => "first"),
                                          hull.sleep(b).then(() => "second")]);
        const s = res.stream({ status: 201, headers: { "X-Picked": x + "-" + y } });
        await s.write("x"); s.close();
    });
}
EOF
cat > "$W/app.lua" <<'EOF'
app.manifest({ modules = { "hull/http-server@1" } })
app.get("/inframe", function(req, res)
    local s = res:stream(); s:write("x"); s:close()
    hull.sleep(1)             -- code after close(): this wait is made in the same frame
end)
app.get("/resume", function(req, res)
    hull.sleep(5)             -- takes the connection; its resume is a Keel frame
    local s = res:stream(); s:write("x"); s:close()
end)
app.get("/endframe", function(req, res) local s = res:stream(); s:write("x") end)
app.get("/detached", function(req, res)
    local s = res:stream(); s:write("x")
    hull.sleep(5)             -- detached: the stream holds the connection
    s:close()
end)
app.get("/enddet", function(req, res)
    local s = res:stream(); s:write("x")
    hull.sleep(5)
end)
EOF

python3 - "$HULL" "$W" "${RT:-js lua}" <<'PY'
import os, socket, subprocess, sys, time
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
hull, w, rts = sys.argv[1], sys.argv[2], sys.argv[3].split()
passed = failed = 0
def check(name, got, want):
    global passed, failed
    if got == want: passed += 1; print("  PASS:", name)
    else: failed += 1; print("  FAIL:", name); print("    got ", got); print("    want", want)

def req(port, path):
    c = socket.create_connection(("127.0.0.1", port)); c.settimeout(5)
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

def life_seq(lines):
    """The single request's events in global order, with the owner-less
    (address 0) events interleaved where they happened."""
    out, me = [], None
    for l in lines:
        if " " not in l: continue
        a, n = l.split(" ", 1)
        if n == "new" and me is None: me = a
        if a == "0" or a == me: out.append(n if a == me else "0:" + n)
    return out

for rt in rts:
    s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
    tr, st = f"{w}/trace.{rt}", f"{w}/strict.{rt}"
    lg = open(f"{w}/log.{rt}", "w")
    P = subprocess.Popen([hull, f"{w}/app.{rt}", "-p", str(port)], stdout=lg, stderr=subprocess.STDOUT,
                         env=dict(os.environ, HULL_OWNER_TRACE=tr, HULL_OWNER_STRICT_LOG=st, HULL_TEST_LIFECYCLE="1"))
    lg.flush()
    wait_ready(P, f"{w}/log.{rt}", port)
    def scen(path):
        a = len(open(tr).read().splitlines()) if os.path.exists(tr) else 0
        g = req(port, path); time.sleep(0.15)
        return g, life_seq(open(tr).read().splitlines()[a:])
    g, seq = scen("/inframe")
    ended = g.endswith(b"0\r\n\r\n")
    check(f"{rt}: inframe: clean end", ended, True)
    fc = seq.index("frame_complete") if "frame_complete" in seq else -1
    wt = seq.index("wait conn=0") if "wait conn=0" in seq else -1
    check(f"{rt}: inframe: completed at the frame's end, after code that followed close() (O22)",
          (fc > wt >= 0, seq[fc + 1] if 0 <= fc < len(seq) - 1 else None), (True, "released"))
    check(f"{rt}: inframe: never listed", [x for x in seq if x.startswith("0:")], [])
    g, seq = scen("/resume")
    check(f"{rt}: resume: clean end", g.endswith(b"0\r\n\r\n"), True)
    check(f"{rt}: resume: completed at the attached resume's frame end, never listed",
          ("frame_complete" in seq, [x for x in seq if x.startswith("0:")], seq[seq.index("frame_complete") + 1] if "frame_complete" in seq else None),
          (True, [], "released"))
    g, seq = scen("/endframe")
    check(f"{rt}: endframe: the run's end commits the open stream, completed in its frame",
          (g.endswith(b"0\r\n\r\n"), "frame_complete" in seq, [x for x in seq if x.startswith("0:")]), (True, True, []))
    for path in ("/detached", "/enddet"):
        g, seq = scen(path)
        tag = path.strip("/")
        check(f"{rt}: {tag}: clean end", g.endswith(b"0\r\n\r\n"), True)
        i = seq.index("release") if "release" in seq else -1
        check(f"{rt}: {tag}: listed and completed by the entry's exit, never in a frame (O23)",
              (seq[i + 1:i + 5] if i >= 0 else None, "frame_complete" in seq),
              (["0:due-join", "0:exit", "0:due-complete", "released"], False))
    if rt == "js":
        for path in ("/adopt_a", "/adopt_b"):
            g, seq = scen(path)
            tag = path.strip("/")
            head = g.split(b"\r\n\r\n", 1)[0].lower()
            check(f"{rt}: {tag}: streamed with the status and header chosen after the waits",
                  (head.split(b"\r\n", 1)[0], b"x-picked: first-second" in head, g.endswith(b"0\r\n\r\n")),
                  (b"http/1.1 201 created", True, True))
            check(f"{rt}: {tag}: one holder, completed (stream_open then released)",
                  (seq.count("hold"), "stream_open" in seq, seq[-2:] if len(seq) >= 2 else seq),
                  (1, True, ["released", "freed"]))
    P.terminate()
    try: P.wait(10)
    except Exception: P.kill(); P.wait()
    lg.close()
    strict = open(st).read().strip() if os.path.exists(st) else ""
    lc = [l for l in open(f"{w}/log.{rt}").read().splitlines() if "[hull:lifecycle]" in l]
    check(f"{rt}: no strict stop", strict, "")
    check(f"{rt}: every lifecycle count back to zero at exit (streams included)",
          bool(lc) and "lives=0 runs=0 js_conts=0 mp_conts=0 lua_conts=0 holds=0 async_ctxs=0 unended=0 streams=0" in lc[-1], True)
    dl = sum(1 for l in open(f"{w}/log.{rt}").read().splitlines() if "by its deadline" in l)
    check(f"{rt}: no completion by a deadline (A7)", dl, 0)
print(f"e2e_stream_owner: {passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
PY
