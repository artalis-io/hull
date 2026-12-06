#!/bin/sh
# E2E: who may write a request's response from outside its own code
# (Keel's authority contract, keel/async.h "Three authorities"; Hull side:
# include/hull/net_life.h).
#
# A `res` kept by app code is reached from outside its request's frames only
# through the pending suspension's token, fetched again for every call:
#   1. while its handler waits on an operation (hull.sleep), another
#      request's handler may still write it - the write lands on that
#      response;
#   2. while its request waits for its body (a parked multipart read) there
#      is no suspension, so the write is refused - and the request still
#      completes normally once the body arrives;
#   3. once the request is over, the write is refused;
#   4. code nested inside the request's own frame (a task's first, inline
#      stretch) is inside the frame: its write is accepted.
# Both runtimes.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u

SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="${HULL:-$SRCDIR/build/hull}"
WORK=$(mktemp -d)
PASS=0
FAIL=0
SERVER_PID=""

cleanup() {
    [ -n "$SERVER_PID" ] && kill "$SERVER_PID" 2>/dev/null
    rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

pass() { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $1"; }
check_contains() {
    case "$2" in
        *"$3"*) pass "$1" ;;
        *) fail "$1 - expected '$3' in: $(printf '%s' "$2" | tr '\r\n' '  ' | cut -c1-300)" ;;
    esac
}
check_absent() {
    case "$2" in
        *"$3"*) fail "$1 - did not expect '$3' in: $(printf '%s' "$2" | tr '\r\n' '  ' | cut -c1-300)" ;;
        *) pass "$1" ;;
    esac
}
free_port() {
    python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])'
}
wait_for_server() {
    i=0
    while [ $i -lt 100 ]; do
        curl -s -o /dev/null --max-time 1 "http://127.0.0.1:$1/health" && return 0
        sleep 0.1
        i=$((i + 1))
    done
    return 1
}

cat > "$WORK/app.lua" <<'EOF'
app.manifest({ modules = { "hull/http-server@1" } })
local kept = nil
app.get("/health", function(req, res) res:text("ok") end)
app.post("/sleeper", function(req, res)
    kept = res
    hull.sleep(1500)
    res:text("sleeper done")
end)
app.post("/upload", function(req, res)
    kept = res
    local n = 0
    for part in req:multipart() do
        part:read()
        n = n + 1
    end
    res:text("upload done " .. n)
end, { multipart = { max_part_size = 1048576 } })
app.get("/task", function(req, res)
    local t = hull.async(function() res:text("from the task"); return 1 end)
    t:wait()
end)
app.get("/poke", function(req, res)
    local ok, err = pcall(function() kept:header("X-Poked", "yes") end)
    res:text(ok and "poked" or ("refused: " .. tostring(err)))
end)
EOF

cat > "$WORK/app.js" <<'EOF'
import { app } from "hull:app";
app.manifest({ modules: ["hull/http-server@1"] });
let kept = null;
app.get("/health", (req, res) => res.text("ok"));
app.post("/sleeper", async (req, res) => {
    kept = res;
    await hull.sleep(1500);
    res.text("sleeper done");
});
app.post("/upload", async (req, res) => {
    kept = res;
    let n = 0;
    for await (const part of req.multipart()) { await part.read(); n++; }
    res.text("upload done " + n);
}, { multipart: { maxPartSize: 1048576 } });
app.get("/task", async (req, res) => {
    await (async () => { res.text("from the task"); })();
});
app.get("/poke", (req, res) => {
    try { kept.header("X-Poked", "yes"); res.text("poked"); }
    catch (e) { res.text("refused: " + e.message); }
});
EOF

for rt in lua js; do
    echo ""
    echo "=== res authority ($rt) ==="
    PORT=$(free_port)
    "$HULL" -p "$PORT" -d :memory: "$WORK/app.$rt" > "$WORK/server_$rt.log" 2>&1 &
    SERVER_PID=$!
    if ! wait_for_server "$PORT"; then
        fail "$rt server startup"
        cat "$WORK/server_$rt.log" | tail -5
        kill "$SERVER_PID" 2>/dev/null; SERVER_PID=""
        continue
    fi

    # 1. Suspended on an operation: the token reaches the response.
    curl -s -i --max-time 10 -X POST "http://127.0.0.1:$PORT/sleeper" > "$WORK/sleeper_$rt.out" &
    CURL_PID=$!
    sleep 0.5
    POKE=$(curl -s --max-time 5 "http://127.0.0.1:$PORT/poke")
    wait "$CURL_PID"
    SLEEPER=$(cat "$WORK/sleeper_$rt.out")
    check_contains "$rt: write while its handler waits on an operation is accepted" "$POKE" "poked"
    check_contains "$rt: that write lands on the waiting request's response" "$SLEEPER" "X-Poked: yes"
    check_contains "$rt: the waiting request still completes" "$SLEEPER" "sleeper done"

    # 2. Waiting for its body: no suspension, nothing outside may reach it.
    OUT=$(python3 - "$PORT" <<'PY'
import socket, sys, time
port = int(sys.argv[1])
A = b'--b\r\nContent-Disposition: form-data; name="a"\r\n\r\nAAA\r\n'
R = b'--b\r\nContent-Disposition: form-data; name="c"\r\n\r\nCCC\r\n--b--\r\n'
def get(path):
    q = socket.create_connection(("127.0.0.1", port)); q.settimeout(5)
    q.sendall(b"GET " + path + b" HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
    g = b""
    try:
        while True:
            x = q.recv(4096)
            if not x: break
            g += x
    except OSError: pass
    q.close()
    return g.split(b"\r\n\r\n", 1)[-1].decode(errors="replace")
c = socket.create_connection(("127.0.0.1", port)); c.settimeout(10)
c.sendall(b"POST /upload HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
          b"Content-Type: multipart/form-data; boundary=b\r\nContent-Length: %d\r\n\r\n"
          % (len(A) + len(R)) + A)
time.sleep(0.5)                       # the handler reads the first part and parks
poke = get(b"/poke")
c.sendall(R)
g = b""
try:
    while True:
        x = c.recv(4096)
        if not x: break
        g += x
except OSError: pass
print("POKE=" + poke)
print("UPLOAD=" + g.decode(errors="replace").replace("\r\n", " | "))
PY
)
    check_contains "$rt: write while its request waits for its body is refused" "$OUT" "POKE=refused"
    check_contains "$rt: the refusal names the body wait" "$OUT" "waits for its body"
    check_contains "$rt: the request still completes once its body arrives" "$OUT" "upload done 2"
    check_absent "$rt: the refused write left nothing on the response" "$OUT" "X-Poked"

    # 4. Nested inside the request's own frame.
    TASK=$(curl -s --max-time 5 "http://127.0.0.1:$PORT/task")
    check_contains "$rt: a task inside the handler's frame writes res" "$TASK" "from the task"

    # 3. Over: refused.
    POKE=$(curl -s --max-time 5 "http://127.0.0.1:$PORT/poke")
    check_contains "$rt: write after the request finished is refused" "$POKE" "has finished"

    kill "$SERVER_PID" 2>/dev/null
    wait "$SERVER_PID" 2>/dev/null
    SERVER_PID=""
done

echo ""
echo "$PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
