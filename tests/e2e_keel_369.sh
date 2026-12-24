#!/bin/sh
# e2e_keel_369.sh - the request-smuggling fix in Keel 3.6.9, both runtimes,
# over raw sockets. A request whose Transfer-Encoding does not end in chunked is
# refused at the end of its head and the connection closed with no response;
# nothing after it on the connection is served.
#
#   te-gzip     a POST with Transfer-Encoding: gzip and a second request in the
#               same write: no response, EOF, and no handler ran (before 3.6.9
#               the POST was served and the bytes after it served as /hit).
#   te-empty    a POST with an empty Transfer-Encoding and a second request:
#               the same.
#   http10-te   an HTTP/1.0 GET with Transfer-Encoding: chunked and
#               Connection: keep-alive is not kept alive (RFC 9112 6.1).
#   te-chunked  a Transfer-Encoding ending in chunked is still served.
#   after       the server still answers a new connection.
#
# Requires: build/hull, curl, python3.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
HULL="${HULL:-build/hull}"
case "$HULL" in /*) ;; *) HULL="$(pwd)/$HULL" ;; esac
. "$(cd "$(dirname "$0")" && pwd)/lib/hull_port.sh"
if ! command -v python3 >/dev/null 2>&1; then
    echo "  SKIP: python3 not found"
    exit 0
fi
W=$(mktemp -d)
trap 'kill "${SP:-}" 2>/dev/null; rm -rf "$W"' EXIT
trap 'exit 1' INT TERM
cd "$W" || exit 1
PASSN=0; FAILN=0
pass() { PASSN=$((PASSN + 1)); echo "  PASS: $1"; }
fail() { FAILN=$((FAILN + 1)); echo "  FAIL: $1"; echo "    got: $2"
         echo "    server log (last 10 lines):"; tail -10 "srv_$RT.log" 2>/dev/null | sed 's/^/      /'; }

cat > app.lua <<'L'
app.manifest({ modules = { "hull/http-server@1" } })
local hits = 0
app.get("/ping", function(req, res) hits = hits + 1; res:text("pong") end)
app.post("/ping", function(req, res) hits = hits + 1; res:text("pong") end)
app.get("/hit", function(req, res) hits = hits + 1; res:text("hit") end)
app.get("/count", function(req, res) res:text(tostring(hits)) end)
L
cat > app.js <<'J'
import { app } from "hull:app";
app.manifest({ modules: ["hull/http-server@1"] });
let hits = 0;
app.get("/ping", (req, res) => { hits++; res.text("pong"); });
app.post("/ping", (req, res) => { hits++; res.text("pong"); });
app.get("/hit", (req, res) => { hits++; res.text("hit"); });
app.get("/count", (req, res) => { res.text(String(hits)); });
J

# raw.py PORT HEX [HEX2]: send HEX in one write; with HEX2, first read one
# whole response (head + Content-Length body), then send HEX2. Read until EOF
# (5 s), print what came back with CR removed, then "<EOF>" if the server
# closed or "<OPEN>" if it did not.
cat > raw.py <<'P'
import socket, sys
port = int(sys.argv[1])
s = socket.create_connection(("127.0.0.1", port), timeout=5)
s.sendall(bytes.fromhex(sys.argv[2]))
out, eof = b"", False
def one_response(buf):
    while b"\r\n\r\n" not in buf:
        b = s.recv(65536)
        if not b:
            return buf, True
        buf += b
    head, _, rest = buf.partition(b"\r\n\r\n")
    n = 0
    for line in head.split(b"\r\n")[1:]:
        k, _, v = line.partition(b":")
        if k.strip().lower() == b"content-length":
            n = int(v.strip())
    while len(rest) < n:
        b = s.recv(65536)
        if not b:
            return buf + b, True
        rest += b
    return head + b"\r\n\r\n" + rest, False
try:
    if len(sys.argv) > 3:
        out, eof = one_response(out)
        if not eof:
            s.sendall(bytes.fromhex(sys.argv[3]))
    while not eof:
        b = s.recv(65536)
        if not b:
            eof = True
            break
        out += b
except socket.timeout:
    pass
sys.stdout.write(out.decode("latin-1").replace("\r", ""))
sys.stdout.write("\n<EOF>\n" if eof else "\n<OPEN>\n")
P
hex() { printf "$1" | od -An -tx1 | tr -d ' \n'; }
raw() {   # raw PORT PRINTF-FORMAT [PRINTF-FORMAT]
    if [ $# -gt 2 ]; then
        python3 -I raw.py "$1" "$(hex "$2")" "$(hex "$3")"
    else
        python3 -I raw.py "$1" "$(hex "$2")"
    fi
}
statuses() { grep -oE 'HTTP/1\.[01] [0-9]{3}' | awk '{print $2}' | tr '\n' ' '; }
count() { curl -s -m 5 "http://127.0.0.1:$PORT/count"; }

start_on() {   # start_on PORT - hull_port_retry's start function ($ENTRY, $RT)
    "$HULL" "$ENTRY" -p "$1" > "srv_$RT.log" 2>&1 &
    SP=$!
    for _ in $(seq 1 40); do
        grep -q "listening on http://127.0.0.1:$1 " "srv_$RT.log" 2>/dev/null && return 0
        grep -q 'bind failed' "srv_$RT.log" 2>/dev/null && { wait "$SP" 2>/dev/null; return 2; }
        kill -0 "$SP" 2>/dev/null || return 1
        sleep 0.25
    done
    return 1
}
stop() { kill "$SP" 2>/dev/null; wait "$SP" 2>/dev/null; SP=; }

for ENTRY in app.lua app.js; do
    RT=${ENTRY#app.}
    if ! hull_port_retry 5 start_on; then
        fail "$ENTRY: the server did not start" "$(tail -5 "srv_$RT.log" 2>/dev/null)"
        stop; continue
    fi
    PORT=$HULL_PORT

    OUT=$(raw "$PORT" 'POST /ping HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip\r\n\r\nGET /hit HTTP/1.1\r\nHost: x\r\n\r\n')
    ST=$(printf '%s\n' "$OUT" | statuses)
    if [ -z "$ST" ] && printf '%s\n' "$OUT" | grep -q '^<EOF>$' && [ "$(count)" = "0" ]; then
        pass "$ENTRY: Transfer-Encoding: gzip is refused and the bytes after it are not served"
    else
        fail "$ENTRY: Transfer-Encoding: gzip" "$(printf '%s' "$OUT" | tr '\n' '|') count=$(count)"
    fi

    OUT=$(raw "$PORT" 'POST /ping HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: \r\n\r\nGET /hit HTTP/1.1\r\nHost: x\r\n\r\n')
    ST=$(printf '%s\n' "$OUT" | statuses)
    if [ -z "$ST" ] && printf '%s\n' "$OUT" | grep -q '^<EOF>$' && [ "$(count)" = "0" ]; then
        pass "$ENTRY: an empty Transfer-Encoding is refused and the bytes after it are not served"
    else
        fail "$ENTRY: empty Transfer-Encoding" "$(printf '%s' "$OUT" | tr '\n' '|') count=$(count)"
    fi

    OUT=$(raw "$PORT" 'POST /ping HTTP/1.0\r\nHost: x\r\nConnection: keep-alive\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n')
    if printf '%s\n' "$OUT" | grep -q '^<EOF>$'; then
        pass "$ENTRY: an HTTP/1.0 request with Transfer-Encoding is not kept alive"
    else
        fail "$ENTRY: HTTP/1.0 with Transfer-Encoding" "$(printf '%s' "$OUT" | tr '\n' '|')"
    fi

    N0=$(count)
    OUT=$(raw "$PORT" 'POST /ping HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip, chunked\r\nConnection: close\r\n\r\n0\r\n\r\n')
    ST=$(printf '%s\n' "$OUT" | statuses)
    if [ "$ST" = "200 " ] && [ "$(count)" = "$((N0 + 1))" ]; then
        pass "$ENTRY: a Transfer-Encoding ending in chunked is still served"
    else
        fail "$ENTRY: Transfer-Encoding ending in chunked" "$(printf '%s' "$OUT" | tr '\n' '|') count=$(count)"
    fi

    OUT=$(curl -s -m 5 "http://127.0.0.1:$PORT/ping" -w ' %{http_code}')
    if [ "$OUT" = "pong 200" ]; then
        pass "$ENTRY: the server still serves a new connection"
    else
        fail "$ENTRY: a request after the refusals" "$OUT"
    fi
    stop
done

echo ""
echo "e2e_keel_369: $PASSN passed, $FAILN failed"
[ "$FAILN" -eq 0 ]
