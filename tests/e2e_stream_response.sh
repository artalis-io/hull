#!/bin/sh
# e2e_stream_response.sh: res.stream() (docs/design/gateway_server_gaps.md
# D1, §3), both runtimes, against a real server and a raw-socket client:
#   - a streamed POST: an early head, SSE comments and events framed as
#     Keel frames them, a clean end (terminating chunk);
#   - a synchronous handler's stream ends cleanly when it returns;
#   - a handler that fails after the head is cut short: no terminating
#     chunk, the connection closes (truncation is observable);
#   - backpressure: a slow reader parks the writer; the handler finishes
#     only after the reader drained, and every byte arrives in order;
#   - a write larger than the stream capacity is split and arrives whole;
#   - a client that hangs up while a write is parked: the write fails
#     coded "closed", the server keeps serving;
#   - an early close: the client has the whole response at once, and the
#     handler goes on after it (a hangup after the close changes nothing);
#   - (JS) res.stream() while another op holds the connection is refused
#     busy (D1a), and opens once that op resumed;
#   - a stream left waiting on nothing Hull drives is cut short;
#   - a second write while one is in progress is refused "busy"; res.json
#     after res.stream() is refused;
#   - the in-process `hull test` dispatch captures the streamed bytes.
#
# SPDX-License-Identifier: AGPL-3.0-or-later

set -e

HULL="${HULL:-build/hull}"
PASS=0
FAIL=0
pass() { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $1 (got: $2)"; }

if ! command -v python3 >/dev/null 2>&1; then
    echo "SKIP: e2e_stream_response needs python3 for the raw client"
    exit 0
fi

HULL=$(cd "$(dirname "$HULL")" && pwd)/$(basename "$HULL")
T=$(mktemp -d "${TMPDIR:-/tmp}/hrs.XXXXXX")
T=$(cd "$T" && pwd -P)
SERVER_PID=""
cleanup() {
    if [ -n "$SERVER_PID" ]; then
        kill "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
    if [ "$FAIL" -ne 0 ] || [ -n "${KEEP:-}" ]; then echo "kept $T"; else rm -rf "$T"; fi
}
trap cleanup EXIT

# The client: one request on a raw socket; prints a one-line verdict.
#   client.py PORT METHOD PATH MODE [ARG]
#   MODE full    : read to EOF; print "ended=<0|1> body=<repr>" (ended: the
#                  terminating chunk arrived), the body de-chunked
#   MODE len     : as full, print "ended=.. len=<n> sha=<hex>"
#   MODE slow N  : read N bytes per 10 ms to EOF; print "ended=.. len=.. ms=.."
#   MODE hangup N: read N body bytes, then close; print "closed"
#   MODE early   : read until the terminating chunk; print "ms=<to end>" and
#                  close at once
#   MODE late    : as full, after not reading for 0.5 s
cat > "$T/client.py" <<'EOF'
import hashlib, socket, sys, time
port, method, path, mode = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4]
arg = int(sys.argv[5]) if len(sys.argv) > 5 else 0
s = socket.create_connection(("127.0.0.1", port))
s.settimeout(10)
s.sendall(f"{method} {path} HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".encode())
t0 = time.time()
if mode == "late":   # do not read for a while (the writer parks), then as full
    time.sleep(0.5); mode = "full"
raw = b""
def read_some(n=65536):
    global raw
    try:
        d = s.recv(n)
    except socket.timeout:
        print("TIMEOUT raw=%r" % raw[-120:]); sys.exit(0)
    raw += d
    return d
while b"\r\n\r\n" not in raw:
    if not read_some(): break
head, _, rest = raw.partition(b"\r\n\r\n")
raw = rest
if mode == "hangup":
    while len(raw) < arg and read_some(): pass
    s.close(); print("closed"); sys.exit(0)
def dechunk(data):
    out, ended = b"", False
    while True:
        i = data.find(b"\r\n")
        if i < 0: break
        size = int(data[:i].split(b";")[0] or b"0", 16)
        if size == 0: ended = True; break
        if len(data) < i + 2 + size + 2: break
        out += data[i+2:i+2+size]
        data = data[i+2+size+2:]
    return out, ended
if mode == "early":
    while not dechunk(raw)[1]:
        if not read_some(): break
    print("ms=%d" % ((time.time() - t0) * 1000)); s.close(); sys.exit(0)
if mode == "slow":
    while True:
        try:
            d = s.recv(arg)
        except socket.timeout:
            print("TIMEOUT len=%d" % len(raw)); sys.exit(0)
        if not d: break
        raw += d
        time.sleep(0.01)
else:
    while read_some(): pass
if b"transfer-encoding: chunked" in head.lower():
    body, ended = dechunk(raw)
else:   # a buffered answer (res.text): the body as sent
    body, ended = raw, True
if mode == "full":
    print("ended=%d body=%r" % (ended, body))
else:
    print("ended=%d len=%d sha=%s ms=%d" % (ended, len(body),
          hashlib.sha256(body).hexdigest()[:16], (time.time() - t0) * 1000))
EOF

mkdir -p "$T/js/tests" "$T/lua/tests"
cat > "$T/js/app.js" <<'EOF'
import { app } from "hull:app";
import { log } from "hull:log";
app.manifest({ modules: ["hull/http-server@1", "hull/log@1"] });
app.post("/sse", async (req, res) => {
    const s = res.stream({ status: 200, headers: { "Content-Type": "text/event-stream" } });
    await s.comment("queued");
    await hull.sleep(10);
    await s.event("tick", "a\r\nb", "1");
    await s.event(null, "c");
});
app.get("/sync", (req, res) => { const s = res.stream(); s.write("hello "); s.write("world"); });
app.get("/fail", async (req, res) => { const s = res.stream(); await s.write("partial"); await hull.sleep(5); throw new Error("boom"); });
app.get("/big", async (req, res) => {
    const n = Number(req.query.mb || 1), chunk = Number(req.query.chunk || 65536);
    const s = res.stream(), t0 = Date.now();
    const piece = "y".repeat(chunk);
    let parks = 0;
    for (let sent = 0; sent < n * 1048576; sent += chunk) {
        const p = s.write(piece);
        if (await parked(p)) parks++;
        await p;
    }
    log.info("big done mb=" + n + " parks=" + parks + " ms=" + (Date.now() - t0));
});
app.get("/hang", async (req, res) => {
    const s = res.stream(), piece = "z".repeat(65536);
    req.signal.onabort = () => log.info("hang abort notified");
    try {
        for (;;) {
            await s.write(piece);
            if (req.signal.aborted) log.info("BAD: hang continuation after abort");
        }
    } catch (e) {
        if (req.signal.aborted) log.info("BAD: hang catch after abort");
        else log.info("hang pre-abort failure code=" + e.code);
    }
});
// The client goes away while the stream is idle (no write parked): the
// stream retires with the request (D1 "Retained references"). The request's
// ordinary continuation must stay suppressed after abandonment; no late
// write may reach the response Keel released.
// One writer at a time (D1a "One writer"): a heartbeat of the same run
// tries to comment every 1 ms while the data loop writes to a slow reader.
// A comment admitted after Keel took a write's last piece but before that
// write's wake ran would be resumed by the wrong wake: the data write's
// await would never settle and the handler never finish.
app.get("/twowriters", async (req, res) => {
    const s = res.stream(), piece = "w".repeat(65536);
    let stop = false, admitted = 0, refused = 0;
    const hb = (async () => {
        while (!stop) {
            await hull.sleep(1);
            if (stop) break;
            try { const p = s.comment("hb"); admitted++; await p; }
            catch (e) { if (e.code === "busy") refused++; else throw e; }
        }
    })();
    for (let i = 0; i < 160; i++) await s.write(piece);
    stop = true; await hb;
    log.info("twowriters done admitted=" + admitted + " refused=" + refused);
});
// After the client went away, the stream's run must not resume. No late
// write may reach another request (the slot may serve another client).
app.get("/hangA", async (req, res) => {
    const s = res.stream();
    await s.write("A");
    await hull.sleep(700);
    try { await s.write("LATE-A"); log.info("hangA late write ok"); }
    catch (e) { log.info("hangA late write refused code=" + e.code); }
});
app.get("/hangB", async (req, res) => {
    const s = res.stream();
    await s.write("B");
    await hull.sleep(1200);
    await s.write("B2");
});
app.get("/hangidle", async (req, res) => {
    const s = res.stream();
    await s.write("first");
    await hull.sleep(400);
    try { await s.write("after"); log.info("idle write ok"); }
    catch (e) { log.info("idle write failed code=" + e.code + " closed=" + s.closed); }
});
app.get("/early", async (req, res) => {
    const s = res.stream();
    await s.write("all of it");
    log.info("closed=" + s.close());
    await hull.sleep(300);
    log.info("after close ran");
});
app.get("/handover", async (req, res) => {
    const p = hull.sleep(30);          // made first: it holds the connection (OP)
    let code = "none";
    try { res.stream(); } catch (e) { code = e.code; }   // refused busy (D1a)
    await p;                           // its resume: the connection is free
    const s = res.stream();            // armed in the resume's frame
    await s.write(code + ":a");
    await hull.sleep(10);
    await s.write("b");
});
app.get("/nondriven", async (req, res) => {
    const s = res.stream();
    await s.write("before");
    await new Promise(() => {});
});
app.use("GET", "/mw/*", (req, res) => {
    let code = "allowed";
    try { res.stream(); } catch (e) { code = "refused"; }
    res.header("X-Mw", code);
    return 0;
});
app.get("/mw/x", (req, res) => { res.text("mw=" + req.headers["x-mw"]); });
// A refused res.stream() changes nothing (D1a): its headers are not added.
app.use("GET", "/mw2/*", (req, res) => {
    try { res.stream({ headers: { "X-Leak": "1" } }); } catch (e) {}
    return 0;
});
app.get("/mw2/x", (req, res) => { res.text("plain"); });
app.get("/badstatus", (req, res) => {
    let code = "none";
    try { res.stream({ status: 1e10 }); } catch (e) { code = e.name; }
    try { res.stream({ status: Infinity }); } catch (e) { code += "," + e.name; }
    res.text("status=" + code);
});
let stashed = null;
// A handler waiting on a promise Hull does not drive: its request is over,
// and its code runs in the drain of the request that settles the gate.
let gate = null, vres = null, stolen = "not-run";
app.get("/foreign1", async () => { await new Promise((r) => { gate = r; });
    try { vres.stream(); stolen = "allowed"; } catch (e) { stolen = "refused"; } });
app.get("/foreign2", async (req, res) => { vres = res; gate(); await null; await null; await null; res.text("mine:" + stolen); });
app.get("/stash1", async (req, res) => { stashed = res; await hull.sleep(300); res.text("one"); });
app.get("/stash2", (req, res) => {
    let code = "allowed";
    try { stashed.stream(); } catch (e) { code = "refused"; }
    res.text("stash=" + code);
});
// A4: a stream is driven only by its own run, executing as the active entry.
let kept = null, keptGate = null, foreignCode = "not-run";
app.get("/own1", async (req, res) => {
    const s = res.stream(); kept = s; await s.write("a");
    await hull.sleep(300); await s.write("b");
});
app.get("/own2", (req, res) => {
    const out = [];
    for (const f of [() => kept.write("x"), () => kept.event("e", "d"), () => kept.comment("c"), () => kept.close()]) {
        try { f(); out.push("allowed"); } catch (e) { out.push(e.code); }
    }
    res.text("own=" + out.join(","));
});
app.get("/fown1", async (req, res) => {
    const s = res.stream(); await s.write("a");
    await new Promise((r) => { keptGate = r; });   // undriven: the request ends here
    try { s.write("late"); foreignCode = "allowed"; } catch (e) { foreignCode = e.code; }
});
app.get("/fown2", async (req, res) => { keptGate(); await null; await null; await null; res.text("f=" + foreignCode); });
app.get("/errafterclose", (req, res) => { const s = res.stream(); s.write("done"); s.close(); throw new Error("late"); });
app.get("/errafterclose2", async (req, res) => { const s = res.stream(); await s.write("done"); s.close(); await hull.sleep(5); throw new Error("late"); });
// A write that parked: one whose promise is still pending after the
// microtask turns an accepted write's settles in (a parked write settles
// only from a later loop turn, its 0 ms wake). Independent of buffer sizes.
async function parked(p) {
    let settled = false;
    p.then(() => { settled = true; }, () => { settled = true; });
    await null; await null; await null;
    return !settled;
}
app.get("/busy", async (req, res) => {
    const s = res.stream();
    // The client does not read yet (MODE late): write until one write parks.
    const piece = "x".repeat(65536);
    let first = null, n = 0;
    while (first === null && n < 4096) {
        const p = s.write(piece); n++;
        if (await parked(p)) first = p;
    }
    if (first === null) { await s.write(" never-parked"); return; }
    let code = "none";
    try { s.write("second"); } catch (e) { code = e.code; }
    await first;
    let resCode = "none";
    try { res.json({ a: 1 }); } catch (e) { resCode = "refused"; }
    await s.write(" busy=" + code + " res=" + resCode);
});
EOF
cat > "$T/js/tests/test_stream.js" <<'EOF'
test("res.stream is captured in-process", () => {
    const r = test.get("/sync");
    test.eq(r.status, 200);
    test.eq(r.body, "hello world");
});
EOF
cat > "$T/lua/app.lua" <<'EOF'
local log = require("hull.log")
app.manifest({ modules = { "hull/http-server@1", "hull/log@1" } })
app.post("/sse", function(req, res)
    local s = res:stream({ status = 200, headers = { ["Content-Type"] = "text/event-stream" } })
    s:comment("queued")
    hull.sleep(10)
    s:event("tick", "a\r\nb", "1")
    s:event(nil, "c")
end)
app.get("/sync", function(req, res) local s = res:stream(); s:write("hello "); s:write("world") end)
app.get("/fail", function(req, res) local s = res:stream(); s:write("partial"); hull.sleep(5); error("boom") end)
app.get("/big", function(req, res)
    local n, chunk = tonumber(req.query.mb or "1"), tonumber(req.query.chunk or "65536")
    local s, t0 = res:stream(), hull.time and 0 or 0
    local piece = string.rep("y", chunk)
    local sent = 0
    while sent < n * 1048576 do s:write(piece); sent = sent + chunk end
    log.info("big done")
end)
app.get("/hang", function(req, res)
    local s, piece = res:stream(), string.rep("z", 65536)
    req:on_abort(function() log.info("hang abort notified") end)
    local ok, err = pcall(function()
        while true do
            s:write(piece)
            if req:aborted() then log.info("BAD: hang continuation after abort") end
        end
    end)
    if req:aborted() then log.info("BAD: hang catch after abort")
    else log.info("hang pre-abort failure: " .. tostring(err):match("%[hull:(%w+)%]")) end
end)
app.get("/early", function(req, res)
    local s = res:stream()
    s:write("all of it")
    log.info("closed=" .. tostring(s:close()))
    hull.sleep(300)
    log.info("after close ran")
end)
app.get("/nondriven", function(req, res)
    local s = res:stream()
    s:write("before")
    error("lua handlers cannot wait on an undriven promise; fail instead")
end)
app.use("GET", "/mw/*", function(req, res)
    local ok = pcall(function() res:stream() end)
    res:header("X-Mw", ok and "allowed" or "refused")
    return 0
end)
app.get("/mw/x", function(req, res) res:text("mw=" .. tostring(req.headers["x-mw"])) end)
app.use("GET", "/mw2/*", function(req, res)
    pcall(function() res:stream({ headers = { ["X-Leak"] = "1" } }) end)
    return 0
end)
app.get("/mw2/x", function(req, res) res:text("plain") end)
app.get("/errafterclose", function(req, res) local s = res:stream(); s:write("done"); s:close(); error("late") end)
app.get("/errafterclose2", function(req, res) local s = res:stream(); s:write("done"); s:close(); hull.sleep(5); error("late") end)
app.get("/busy", function(req, res)
    local s = res:stream()
    local ok = pcall(function() res:json({ a = 1 }) end)
    s:write("busy=n/a res=" .. (ok and "allowed" or "refused"))
end)
-- A4: a stream is driven only by its own run, executing as the active entry.
local kept, kept_co
local function code_of(f)
    local ok, err = pcall(f)
    if ok then return "allowed" end
    return tostring(err):match("%[hull:([%w_]+)%]") or tostring(err)
end
app.get("/own1", function(req, res)
    local s = res:stream(); kept = s; s:write("a")
    -- a coroutine made by this request, resumed later from another's entry
    kept_co = coroutine.create(function() return code_of(function() s:write("x") end) end)
    -- a task of this request is not its run
    local t = hull.async(function() return code_of(function() s:write("t") end) end)
    local tcode = t:wait()
    hull.sleep(300); s:write("b:" .. tostring(tcode))
end)
app.get("/own2", function(req, res)
    local out = {}
    for _, f in ipairs({ function() kept:write("x") end, function() kept:event("e", "d") end,
                         function() kept:comment("c") end, function() kept:close() end }) do
        out[#out + 1] = code_of(f)
    end
    local _, cocode = coroutine.resume(kept_co)
    res:text("own=" .. table.concat(out, ",") .. " co=" .. tostring(cocode))
end)
app.get("/hangA", function(req, res)
    local s = res:stream()
    s:write("A")
    hull.sleep(700)
    log.info("hangA late write " .. code_of(function() s:write("LATE-A") end))
end)
app.get("/hangB", function(req, res)
    local s = res:stream()
    s:write("B")
    hull.sleep(1200)
    s:write("B2")
end)
app.get("/hangidle", function(req, res)
    local s = res:stream()
    s:write("first")
    hull.sleep(400)
    local code = code_of(function() s:write("after") end)
    log.info("idle write " .. code .. " closed=" .. tostring(s:closed()))
end)
EOF
cat > "$T/lua/tests/test_stream.lua" <<'EOF'
test("res:stream is captured in-process", function()
    local r = test.get("/sync")
    test.eq(r.status, 200)
    test.eq(r.body, "hello world")
end)
EOF

expect_line() {   # expect_line LABEL GOT WANT
    if [ "$2" = "$3" ]; then pass "$1"; else fail "$1" "$2"; fi
}

for rt in ${RT:-js lua}; do
    echo "=== $rt"
    PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
    HULL_TEST_LIFECYCLE=1 HULL_OWNER_STRICT_LOG="$T/$rt.strict" HULL_OWNER_TRACE="$T/$rt.trace" \
        "$HULL" "$T/$rt/app.$rt" -p "$PORT" > "$T/$rt.log" 2>&1 &
    SERVER_PID=$!
    # Ready when the server logged that it listens and accepts; one that
    # exits or never gets there fails the run (its log kept).
    ready=0
    for i in $(seq 1 200); do
        if ! kill -0 "$SERVER_PID" 2>/dev/null; then break; fi
        if grep -q "listening on" "$T/$rt.log" 2>/dev/null &&
           python3 -c "import socket; socket.create_connection(('127.0.0.1',$PORT)).close()" 2>/dev/null; then
            ready=1; break
        fi
        sleep 0.05
    done
    if [ "$ready" -ne 1 ]; then
        if kill -0 "$SERVER_PID" 2>/dev/null; then   # stalled: keep its stacks
            if command -v sample >/dev/null 2>&1; then sample "$SERVER_PID" 2 -file "$T/$rt.stall-stacks" >/dev/null 2>&1
            elif command -v gdb >/dev/null 2>&1; then gdb -p "$SERVER_PID" -batch -ex "thread apply all bt" > "$T/$rt.stall-stacks" 2>&1; fi
        fi
        fail "$rt: server ready" "$(tail -20 "$T/$rt.log")"
        echo; echo "e2e_stream_response: $PASS passed, $FAIL failed"; exit 1
    fi
    C() { python3 "$T/client.py" "$PORT" "$@"; }

    expect_line "$rt: streamed POST, SSE framing, clean end" \
        "$(C POST /sse full)" \
        "ended=1 body=b': queued\\nevent: tick\\nid: 1\\ndata: a\\ndata: b\\n\\ndata: c\\n\\n'"
    expect_line "$rt: sync handler stream ends cleanly" \
        "$(C GET /sync full)" "ended=1 body=b'hello world'"
    expect_line "$rt: failure after the head is cut short (no terminating chunk)" \
        "$(C GET /fail full)" "ended=0 body=b'partial'"

    # A 3 MiB single write (> the 1 MiB stream capacity) arrives whole.
    got=$(C GET "/big?mb=3&chunk=3145728" len)
    case "$got" in ended=1\ len=3145728\ *) pass "$rt: a write larger than the capacity is split and arrives whole" ;;
                   *) fail "$rt: large write" "$got" ;; esac

    # Backpressure: 8 MiB read 16 KiB per 10 ms (~1.6 MB/s). The writer
    # parks; every byte arrives, in order (the sha of 8 MiB of 'y').
    want_sha=$(python3 -c 'import hashlib; print(hashlib.sha256(b"y"*8*1048576).hexdigest()[:16])')
    tlines0=0; [ -f "$T/$rt.trace" ] && tlines0=$(wc -l < "$T/$rt.trace")
    got=$(C GET "/big?mb=8" slow 16384)
    case "$got" in "ended=1 len=8388608 sha=$want_sha "*) pass "$rt: slow reader: all bytes in order" ;;
                   *) fail "$rt: slow reader" "$got" ;; esac
    # That the writer actually parked, not that the buffers happened to
    # hold it: JS counts writes still pending after their microtask turns;
    # Lua's parked writes are waits in the owner trace (strict builds).
    if [ "$rt" = js ]; then
        parks=$(grep -o 'big done mb=8 parks=[0-9]*' "$T/$rt.log" | tail -1 | sed 's/.*parks=//')
        if [ "${parks:-0}" -gt 0 ]; then pass "js: slow reader: the writer parked ($parks writes)"
        else fail "js: slow reader parked" "parks=${parks:-none}"; fi
    elif [ -s "$T/$rt.trace" ]; then
        waits=$(tail -n +$((tlines0 + 1)) "$T/$rt.trace" | grep -c 'wait conn=0')
        if [ "$waits" -gt 0 ]; then pass "lua: slow reader: the writer parked ($waits waits)"
        else fail "lua: slow reader parked" "waits=0"; fi
    fi

    # Keel may fail the parked write before cancellation commits, ending the
    # run normally, or cancellation may commit first and deliver onabort.
    # Ordinary handler code must never resume after commit (§3 "What the
    # handler sees"). A terminal observation and final cleanup are required.
    expect_line "$rt: client hangs up mid-stream" "$(C GET /hang hangup 200000)" "closed"
    for i in $(seq 1 40); do
        if grep -q 'hang abort notified\|hang pre-abort failure' "$T/$rt.log"; then break; fi
        sleep 0.05
    done
    if grep -q 'hang abort notified' "$T/$rt.log"; then pass "$rt: hangup committed abort"
    elif grep -q 'hang pre-abort failure.*closed' "$T/$rt.log"; then pass "$rt: hangup failed the write before abort"
    else fail "$rt: hangup terminal observation" "$(grep -i hang "$T/$rt.log" | tail -2)"; fi
    if grep -q 'BAD: hang ' "$T/$rt.log"; then fail "$rt: abandoned handler resumed" "$(grep 'BAD: hang ' "$T/$rt.log" | tail -2)"
    else pass "$rt: abandoned handler did not resume"; fi
    if [ "$rt" = js ]; then
        got=$(C GET /twowriters slow 32768)
        case "$got" in ended=1\ *) pass "js: two writers of one run: the stream completes" ;;
                       *) fail "js: two writers" "$got" ;; esac
        if grep -q "twowriters done" "$T/$rt.log"; then
            pass "js: two writers of one run: every write settled ($(grep -o 'admitted=[0-9]* refused=[0-9]*' "$T/$rt.log" | tail -1))"
        else fail "js: two writers settled" "the handler never finished"; fi
    fi
    got=$(python3 - "$PORT" <<'EOF'
import socket, sys, time
port = int(sys.argv[1]); leaked = total = 0
for rnd in range(3):
    a = socket.create_connection(("127.0.0.1", port))
    a.sendall(b"GET /hangA HTTP/1.1\r\nHost: x\r\n\r\n"); time.sleep(0.15); a.recv(4096)
    a.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, b"\x01\x00\x00\x00\x00\x00\x00\x00"); a.close()
    time.sleep(0.2)
    bs = []
    for i in range(4):
        b = socket.create_connection(("127.0.0.1", port)); b.settimeout(5)
        b.sendall(b"GET /hangB HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"); bs.append(b)
    for b in bs:
        g = b""
        try:
            while True:
                x = b.recv(65536)
                if not x: break
                g += x
        except OSError: pass
        total += 1
        if b"LATE-A" in g: leaked += 1
        b.close()
print("leaked=%d/%d" % (leaked, total))
EOF
)
    expect_line "$rt: a write after the client went away reaches no other request" "$got" "leaked=0/12"
    n=$(grep -c 'hangA late write' "$T/$rt.log" || true)
    if [ "$n" = 0 ]; then pass "$rt: abandoned request continuation stays suppressed"
    else fail "$rt: abandoned continuation ran" "$(grep 'hangA late write' "$T/$rt.log" | sort | uniq -c | tr '\n' ' ')"; fi
    expect_line "$rt: client hangs up while the stream is idle" "$(C GET /hangidle hangup 5)" "closed"
    sleep 0.8
    if ! grep -q 'idle write' "$T/$rt.log"; then
        pass "$rt: idle abandoned continuation stays suppressed"
    else fail "$rt: idle abandoned continuation ran" "$(grep 'idle write' "$T/$rt.log" | tail -1)"; fi
    expect_line "$rt: the server keeps serving after the hangup" \
        "$(C GET /sync full)" "ended=1 body=b'hello world'"

    # Early close: the whole response in well under the handler's 300 ms
    # sleep, and the handler goes on after it - even though the client
    # hangs up as soon as it has the response.
    got=$(C GET /early early); ms=${got#ms=}
    if [ "$ms" -lt 250 ]; then pass "$rt: early close commits the response at once (${ms} ms)"
    else fail "$rt: early close" "$got"; fi
    sleep 0.6
    if grep -q "after close ran" "$T/$rt.log" && grep -q "closed=true" "$T/$rt.log"; then
        pass "$rt: the handler ran on after close(), despite the hangup"
    else fail "$rt: run after close" "$(grep -E 'closed=|after close' "$T/$rt.log" | tail -3)"; fi

    if [ "$rt" = js ]; then
        expect_line "js: res.stream() under an op's hold is refused busy; after its resume it opens" \
            "$(C GET /handover full)" "ended=1 body=b'busy:ab'"
        expect_line "js: a stream waiting on nothing Hull drives is cut short" \
            "$(C GET /nondriven full)" "ended=0 body=b'before'"
        got=$(C GET /busy late)
        case "$got" in ended=1\ *busy=busy\ res=refused\') pass "js: a second write in progress is refused busy; res.json refused" ;;
                       *) fail "js: busy / res refusal" "$(printf '%s' "$got" | tail -c 80)" ;; esac
    else
        expect_line "lua: a failing handler with a stream is cut short" \
            "$(C GET /nondriven full)" "ended=0 body=b'before'"
        expect_line "lua: res:json after res:stream is refused" \
            "$(C GET /busy full)" "ended=1 body=b'busy=n/a res=refused'"
        C GET /own1 full > "$T/own1.out" &
        OWN_PID=$!
        sleep 0.15
        expect_line "lua: another request's code cannot write, event, comment or close a stream; nor a coroutine of the stream's request resumed from it (not_owner)" \
            "$(C GET /own2 full)" "ended=1 body=b'own=not_owner,not_owner,not_owner,not_owner co=not_owner'"
        wait "$OWN_PID"
        expect_line "lua: a task of the stream's request is refused (not_owner); the owner is unaffected" \
            "$(cat "$T/own1.out")" "ended=1 body=b'ab:not_owner'"
    fi

    # The middleware sets X-Mw on the response; the handler cannot read
    # response headers, so the check is the response header itself.
    got=$(python3 - "$PORT" <<'EOF'
import socket, sys
s = socket.create_connection(("127.0.0.1", int(sys.argv[1]))); s.settimeout(10)
s.sendall(b"GET /mw/x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
d = b""
while True:
    c = s.recv(65536)
    if not c: break
    d += c
print("refused" if b"x-mw: refused" in d.lower() else "other")
EOF
)
    expect_line "$rt: res.stream() is refused in middleware" "$got" "refused"
    got=$(python3 - "$PORT" <<'EOF'
import socket, sys
s = socket.create_connection(("127.0.0.1", int(sys.argv[1]))); s.settimeout(10)
s.sendall(b"GET /mw2/x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
d = b""
while True:
    c = s.recv(65536)
    if not c: break
    d += c
print(("leaked" if b"x-leak" in d.lower() else "clean") + (" plain" if d.endswith(b"plain") else " other"))
EOF
)
    expect_line "$rt: a refused res.stream() adds none of its headers" "$got" "clean plain"
    if [ "$rt" = js ]; then
        expect_line "js: an out-of-range status is a RangeError, and res stays usable" \
            "$(C GET /badstatus full)" "ended=1 body=b'status=RangeError,RangeError'"
    fi
    expect_line "$rt: an error after close() leaves the response complete (sync)" \
        "$(C GET /errafterclose full)" "ended=1 body=b'done'"
    expect_line "$rt: an error after close() leaves the response complete (after a wait)" \
        "$(C GET /errafterclose2 full)" "ended=1 body=b'done'"
    if [ "$rt" = js ]; then
        C GET /foreign1 full > /dev/null
        expect_line "js: another run's code cannot open a stream on the request that resumed it" \
            "$(C GET /foreign2 full)" "ended=1 body=b'mine:refused'"
        C GET /own1 full > "$T/own1.out" &
        OWN_PID=$!
        sleep 0.1
        expect_line "js: another request's code cannot write, event, comment or close a stream (not_owner)" \
            "$(C GET /own2 full)" "ended=1 body=b'own=not_owner,not_owner,not_owner,not_owner'"
        wait "$OWN_PID"
        expect_line "js: the stream's owner is unaffected by the refused calls" \
            "$(cat "$T/own1.out")" "ended=1 body=b'ab'"
        C GET /fown1 full > /dev/null
        expect_line "js: the stream's own run, executing in another request's drain, is refused (not_owner)" \
            "$(C GET /fown2 full)" "ended=1 body=b'f=not_owner'"
        C GET /stash1 full > "$T/stash1.out" &
        STASH_PID=$!
        sleep 0.1
        got=$(C GET /stash2 full)
        wait "$STASH_PID"
        case "$got" in *"stash=refused"*) pass "js: res.stream() on another request's res is refused" ;;
                                        *) fail "js: stashed res" "$got" ;; esac
    fi

    kill "$SERVER_PID" 2>/dev/null || true
    wait "$SERVER_PID" 2>/dev/null || true
    SERVER_PID=""
    # A1 / A3: no refused owner transition (strict builds write the log),
    # and every lives / runs / holds / continuations / contexts / streams
    # count back to zero at exit.
    if [ -s "$T/$rt.strict" ]; then fail "$rt: strict stops" "$(head -3 "$T/$rt.strict")"
    else pass "$rt: no strict stop"; fi
    # A7: every holder completed at its frame's end or by an exit - never
    # by its deadline (a release-observable sign of a misplaced completion).
    dl=$(grep -c 'by its deadline' "$T/$rt.log" || true)
    if [ "$dl" -eq 0 ]; then pass "$rt: no response completed by its deadline"
    else fail "$rt: deadline completions" "$dl"; fi
    lc=$(grep '\[hull:lifecycle\]' "$T/$rt.log" | tail -1)
    case "$lc" in *"lives=0 runs=0 js_conts=0 mp_conts=0 lua_conts=0 holds=0 async_ctxs=0 unended=0 streams=0"*)
        pass "$rt: every lifecycle count back to zero at exit" ;;
        *) fail "$rt: lifecycle at exit" "$lc" ;; esac

    if (cd "$T/$rt" && "$HULL" test . > "$T/$rt.test.log" 2>&1); then
        pass "$rt: hull test captures the streamed bytes in-process"
    else fail "$rt: hull test" "$(tail -5 "$T/$rt.test.log")"; fi
done

echo
echo "e2e_stream_response: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
