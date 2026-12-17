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
#   - (JS) a stream opened while another op holds the connection takes the
#     hold when that op resumes;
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
    [ -n "$KEEP" ] && echo "kept $T" || rm -rf "$T"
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
cat > "$T/client.py" <<'EOF'
import hashlib, socket, sys, time
port, method, path, mode = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4]
arg = int(sys.argv[5]) if len(sys.argv) > 5 else 0
if mode == "overlap":
    # Bound the receive window before the handshake. Do not drain even the
    # head until the server has attempted the second write.
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32768)
    s.settimeout(10)
    s.connect(("127.0.0.1", port))
else:
    s = socket.create_connection(("127.0.0.1", port))
s.settimeout(10)
s.sendall(f"{method} {path} HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".encode())
if mode == "overlap":
    import http.client
    # The first response has started. The same event loop must finish its
    # current JS checkpoint before it can dispatch the control request.
    if not s.recv(1, socket.MSG_PEEK): sys.exit("stream never started")
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    c.request("GET", "/observed")
    reply = c.getresponse()
    observed = reply.read()
    c.close()
    if reply.status != 200 or observed != b"pending busy":
        sys.exit("missing overlap witness: %r" % observed)
t0 = time.time()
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
if mode == "overlap":
    expected = b"x" * (8 * 1048576) + b" busy=busy res=refused"
    print("ended=%d exact=%d" % (ended, body == expected))
elif mode == "full":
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
    for (let sent = 0; sent < n * 1048576; sent += chunk) await s.write(piece);
    log.info("big done ms=" + (Date.now() - t0));
});
app.get("/hang", async (req, res) => {
    const s = res.stream(), piece = "z".repeat(65536);
    try { for (;;) await s.write(piece); }
    catch (e) { log.info("hang write failed code=" + e.code); }
});
app.get("/early", async (req, res) => {
    const s = res.stream();
    await s.write("all of it");
    log.info("closed=" + s.close());
    await hull.sleep(300);
    log.info("after close ran");
});
app.get("/handover", async (req, res) => {
    const p = hull.sleep(30);          // made first: it holds the connection
    const s = res.stream();            // the stream takes the hold when p resumes
    await s.write("a");
    await p;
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
let stashed = null;
app.get("/stash1", async (req, res) => { stashed = res; await hull.sleep(300); res.text("one"); });
app.get("/stash2", (req, res) => {
    let code = "allowed";
    try { stashed.stream(); } catch (e) { code = "refused"; }
    res.text("stash=" + code);
});
app.get("/errafterclose", (req, res) => { const s = res.stream(); s.write("done"); s.close(); throw new Error("late"); });
app.get("/errafterclose2", async (req, res) => { const s = res.stream(); await s.write("done"); s.close(); await hull.sleep(5); throw new Error("late"); });
app.get("/bytes", async (req, res) => {
    const s = res.stream();
    let coerced = false;
    for (const bad of [42, { toString() { coerced = true; return "wrong"; } }]) {
        let refused = false;
        try { s.write(bad); } catch (e) { refused = e instanceof TypeError; }
        if (!refused || coerced) throw new Error("invalid byte input accepted or coerced");
    }
    const a = new Uint8Array([65, 66, 67]);
    const written = s.write(a.subarray(1, 2));
    a[1] = 88;
    await written;
    await s.write(a.buffer);
});
let observed = "unreached";
app.get("/observed", (req, res) => res.text(observed));
app.get("/busy", async (req, res) => {
    const s = res.stream();
    const control = req.query.control === "1";
    const first = s.write(control ? "one" : "x".repeat(8 * 1048576));
    let state = "pending";
    first.then(() => { state = "fulfilled"; }, () => { state = "rejected"; });
    // A settled write queues its observer before this continuation. There
    // is no intervening Keel turn between sampling and the overlap attempt.
    await Promise.resolve();
    const before = state;
    let code = "none";
    try { s.write("second"); } catch (e) { code = e.code; }
    observed = before + " " + code;
    await first;
    if (control) {
        await s.write(" " + observed);
        return;
    }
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
    local ok, err = pcall(function() while true do s:write(piece) end end)
    log.info("hang write failed: " .. tostring(err):match("%[hull:(%w+)%]"))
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
app.get("/errafterclose", function(req, res) local s = res:stream(); s:write("done"); s:close(); error("late") end)
app.get("/errafterclose2", function(req, res) local s = res:stream(); s:write("done"); s:close(); hull.sleep(5); error("late") end)
app.get("/busy", function(req, res)
    local s = res:stream()
    local ok = pcall(function() res:json({ a = 1 }) end)
    s:write("busy=n/a res=" .. (ok and "allowed" or "refused"))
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

for rt in js lua; do
    echo "=== $rt"
    PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
    "$HULL" "$T/$rt/app.$rt" -p "$PORT" > "$T/$rt.log" 2>&1 &
    SERVER_PID=$!
    for i in 1 2 3 4 5 6 7 8 9 10; do
        python3 -c "import socket; socket.create_connection(('127.0.0.1',$PORT)).close()" 2>/dev/null && break
        sleep 0.2
    done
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
    got=$(C GET "/big?mb=8" slow 16384)
    case "$got" in "ended=1 len=8388608 sha=$want_sha "*) pass "$rt: slow reader: writer parks, all bytes in order" ;;
                   *) fail "$rt: slow reader" "$got" ;; esac

    # Hangup while a write is parked.
    expect_line "$rt: client hangs up mid-stream" "$(C GET /hang hangup 200000)" "closed"
    sleep 0.5
    if [ "$rt" = js ]; then want="hang write failed code=closed"; else want="hang write failed: closed"; fi
    if grep -q "$want" "$T/$rt.log"; then pass "$rt: the parked write failed coded closed"
    else fail "$rt: parked write after hangup" "$(grep -i hang "$T/$rt.log" | tail -2)"; fi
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
        expect_line "js: a stream opened under another op's hold takes it over" \
            "$(C GET /handover full)" "ended=1 body=b'ab'"
        expect_line "js: a stream waiting on nothing Hull drives is cut short" \
            "$(C GET /nondriven full)" "ended=0 body=b'before'"
        expect_line "js: invalid bytes refused, borrowed slice copied, whole buffer accepted" \
            "$(C GET /bytes full)" "ended=1 body=b'BAXC'"
        expect_line "js: completed write permits a second write" \
            "$(C GET '/busy?control=1' full)" "ended=1 body=b'onesecond fulfilled none'"
        expect_line "js: pending write refuses overlap and res.json, then drains exactly" \
            "$(C GET /busy overlap)" "ended=1 exact=1"
    else
        expect_line "lua: a failing handler with a stream is cut short" \
            "$(C GET /nondriven full)" "ended=0 body=b'before'"
        expect_line "lua: res:json after res:stream is refused" \
            "$(C GET /busy full)" "ended=1 body=b'busy=n/a res=refused'"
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
    expect_line "$rt: an error after close() leaves the response complete (sync)" \
        "$(C GET /errafterclose full)" "ended=1 body=b'done'"
    expect_line "$rt: an error after close() leaves the response complete (after a wait)" \
        "$(C GET /errafterclose2 full)" "ended=1 body=b'done'"
    if [ "$rt" = js ]; then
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

    if (cd "$T/$rt" && "$HULL" test . > "$T/$rt.test.log" 2>&1); then
        pass "$rt: hull test captures the streamed bytes in-process"
    else fail "$rt: hull test" "$(tail -5 "$T/$rt.test.log")"; fi
done

echo
echo "e2e_stream_response: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
