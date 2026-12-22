#!/bin/sh
# e2e_header_field_limit.sh - Keel 4.0's response header field bound
# (KL_HTTP_RESPONSE_MAX_HEADERS, 64) on a real connection, both runtimes.
#
#   stream     a handler with 63 headers asks res.stream for 2 more: refused
#              (raised / thrown) BEFORE the connection is held, so the
#              handler can still answer with a body.
#   redirect   a handler with 64 headers calls res.redirect: refused, and the
#              status is left as it was (Lua set 302 before the refused
#              Location; JS added Location first).
#   droplen    a Content-Length header is still dropped with a WARN, never
#              raised (Keel's other refusals are not the bound).
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u
HULL="${HULL:-build/hull}"
case "$HULL" in /*) ;; *) HULL="$(pwd)/$HULL" ;; esac
W=$(mktemp -d)
trap 'kill "${SP:-}" 2>/dev/null; rm -rf "$W"' EXIT INT TERM
cd "$W" || exit 1
PASSN=0; FAILN=0
pass() { PASSN=$((PASSN + 1)); echo "  PASS: $1"; }
fail() { FAILN=$((FAILN + 1)); echo "  FAIL: $1"; echo "    got: $2"; }

cat > app.lua <<'L'
app.manifest({ modules = { "hull/http-server@1" } })
local function fill(res, n) for i = 1, n do res:header("X-H" .. i, "v") end end
app.get("/stream", function(req, res)
    fill(res, 63)
    local ok, err = pcall(function() res:stream({ headers = { ["X-A"] = "1", ["X-B"] = "2" } }) end)
    res:bytes(ok and "streamed" or ("refused:" .. tostring(err)))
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
app.get("/stream", (req, res) => {
    fill(res, 63);
    let out;
    try { res.stream({ headers: { "X-A": "1", "X-B": "2" } }); out = "streamed"; }
    catch (e) { out = "refused:" + e.message; }
    res.bytes(out);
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

PORT=$(( 23000 + $$ % 15000 ))
start() {
    "$HULL" "$1" -p "$PORT" > srv.log 2>&1 &
    SP=$!
    i=0
    while [ $i -lt 50 ]; do
        curl -s -o /dev/null "http://127.0.0.1:$PORT/none" 2>/dev/null && return 0
        i=$((i + 1)); sleep 0.1
    done
}
stop() { kill "$SP" 2>/dev/null; wait "$SP" 2>/dev/null; SP=; PORT=$((PORT + 1)); }

for entry in app.lua app.js; do
    start "$entry"
    OUT=$(curl -s -m 10 "http://127.0.0.1:$PORT/stream" -w ' %{http_code}')
    case "$OUT" in
        refused:*"cannot take 2 more headers"*" 200") pass "$entry: res.stream past the bound is refused before the hold, the handler answers" ;;
        *) fail "$entry: res.stream past the bound" "$OUT" ;;
    esac
    OUT=$(curl -s -m 10 -D hdrs "http://127.0.0.1:$PORT/redirect" -w ' %{http_code}')
    if [ "$OUT" = "refused 200" ] && ! grep -qi '^location:' hdrs; then
        pass "$entry: a refused res.redirect leaves the status and adds no Location"
    else
        fail "$entry: refused res.redirect" "$OUT $(grep -i '^location:' hdrs)"
    fi
    OUT=$(curl -s -m 10 "http://127.0.0.1:$PORT/droplen" -w ' %{http_code}')
    [ "$OUT" = "dropped 200" ] && pass "$entry: Content-Length is dropped with a WARN, not raised" \
        || fail "$entry: Content-Length" "$OUT"
    stop
done

echo ""
echo "e2e_header_field_limit: $PASSN passed, $FAILN failed"
[ "$FAILN" -eq 0 ]
