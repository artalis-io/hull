#!/bin/sh
# e2e_header_field_limit.sh - Keel 4.0's response header field bound
# (KL_HTTP_RESPONSE_MAX_HEADERS, 64) on a real connection, both runtimes.
#
#   stream     a handler with 63 headers asks res.stream for 2 more: refused
#              (raised / thrown) BEFORE the connection is held. A refused
#              call changes nothing (D1a), so the handler opens the stream
#              again with no option headers and streams on it, and the 63
#              headers go out on the stream. In Lua a check made after the
#              hold would refuse that second open (caught by mutation). In JS
#              a second open adopts a holder already armed (hl_js_hold_open),
#              so the order is not visible from app code there; there the
#              case checks the refusal and that the response stays usable.
#   redirect   a handler with 64 headers calls res.redirect: refused, and the
#              status is left as it was (Lua set 302 before the refused
#              Location; JS added Location first).
#   droplen    a Content-Length header is still dropped with a WARN, never
#              raised (Keel's other refusals are not the bound); the WARN is in
#              the server log.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
HULL="${HULL:-build/hull}"
case "$HULL" in /*) ;; *) HULL="$(pwd)/$HULL" ;; esac
. "$(cd "$(dirname "$0")" && pwd)/lib/hull_port.sh"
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
local function fill(res, n) for i = 1, n do res:header("X-H" .. i, "v") end end
app.get("/stream", function(req, res)
    fill(res, 63)
    local ok, err = pcall(function() res:stream({ headers = { ["X-A"] = "1", ["X-B"] = "2" } }) end)
    if ok then res:bytes("streamed-past-the-bound") return end
    local s = res:stream({})
    s:write("refused:" .. tostring(err))
    s:close()
end)
app.get("/redirect", function(req, res)
    fill(res, 64)
    local ok = pcall(function() res:redirect("/elsewhere") end)
    res:bytes(ok and "redirected" or "refused")
end)
app.get("/droplen", function(req, res)
    local ok = pcall(function() res:header("Content-Length", "5") end)
    res:bytes(ok and "dropped" or "raised")
end)
L
cat > app.js <<'J'
import { app } from "hull:app";
app.manifest({ modules: ["hull/http-server@1"] });
const fill = (res, n) => { for (let i = 1; i <= n; i++) res.header("X-H" + i, "v"); };
app.get("/stream", async (req, res) => {
    fill(res, 63);
    let msg;
    try { res.stream({ headers: { "X-A": "1", "X-B": "2" } }); }
    catch (e) { msg = e.message; }
    if (msg === undefined) { res.bytes("streamed-past-the-bound"); return; }
    const s = res.stream({});
    await s.write("refused:" + msg);
    s.close();
});
app.get("/redirect", (req, res) => {
    fill(res, 64);
    let out;
    try { res.redirect("/elsewhere"); out = "redirected"; } catch (e) { out = "refused"; }
    res.bytes(out);
});
app.get("/droplen", (req, res) => {
    let out;
    try { res.header("Content-Length", "5"); out = "dropped"; } catch (e) { out = "raised"; }
    res.bytes(out);
});
J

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
    OUT=$(curl -s -m 10 -D shdrs "http://127.0.0.1:$PORT/stream" -w ' %{http_code}')
    case "$OUT" in
        refused:*"cannot take 2 more headers"*" 200")
            # exactly the 63 handler headers, and neither option header: a
            # refusal that added one option header before raising (Lua pairs
            # order varies per run) leaves X-A or X-B on the stream
            NH=$(grep -ci '^x-h[0-9]*: v' shdrs)
            if [ "$NH" -eq 63 ] && grep -qi '^x-h63: v' shdrs && grep -qi '^transfer-encoding: chunked' shdrs \
               && ! grep -qi '^x-a:' shdrs && ! grep -qi '^x-b:' shdrs; then
                pass "$ENTRY: res.stream past the bound is refused before the hold; a second open streams with the 63 headers"
            else
                fail "$ENTRY: the stream after the refusal" "$(tr -d '\r' < shdrs | tr '\n' '|')"
            fi ;;
        *) fail "$ENTRY: res.stream past the bound" "$OUT" ;;
    esac
    OUT=$(curl -s -m 10 -D hdrs "http://127.0.0.1:$PORT/redirect" -w ' %{http_code}')
    if [ "$OUT" = "refused 200" ] && ! grep -qi '^location:' hdrs; then
        pass "$ENTRY: a refused res.redirect leaves the status and adds no Location"
    else
        fail "$ENTRY: refused res.redirect" "$OUT $(grep -i '^location:' hdrs)"
    fi
    LOGN=$(wc -l < "srv_$RT.log")   # the WARN must come from this request
    OUT=$(curl -s -m 10 "http://127.0.0.1:$PORT/droplen" -w ' %{http_code}')
    sleep 0.2
    if [ "$OUT" = "dropped 200" ] && tail -n "+$((LOGN + 1))" "srv_$RT.log" | grep -q 'a header was dropped - Keel refused it'; then
        pass "$ENTRY: Content-Length is dropped with a WARN, not raised"
    else
        fail "$ENTRY: Content-Length" "$OUT"
    fi
    stop
done

echo ""
echo "e2e_header_field_limit: $PASSN passed, $FAILN failed"
[ "$FAILN" -eq 0 ]
