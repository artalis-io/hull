#!/bin/sh
# e2e_keel_refusals.sh - Hull handles a refused kl_http_request_await_body /
# kl_http_request_send_response (include/hull/keel_calls.h). Keel's contract
# for a refusal is "-1, nothing changed"; ignored, a parked multipart read
# waited for data Keel would never deliver and the request hung.
#
# Needs a `make HL_KEEL_REFUSE_TEST_HOOKS=1` hull: HULL_TEST_KEEL_REFUSE makes
# every such call refuse. Skips on a hull without the hook.
#
#   - await_body refused (JS and Lua): a multipart upload that needs more of
#     the body than the first read gets a prompt 500 naming the refusal,
#     never a hang;
#   - send_response refused: the resumed response is not sent, and the
#     runner says so (one ERROR naming the call site);
#   - control: the same build with the variable unset serves normally.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u

HULL="${HULL:-build/hull}"
case "$HULL" in /*) ;; *) HULL="$(pwd)/$HULL" ;; esac
PASS=0; FAIL=0
pass() { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $1${2:+ - $2}"; }

if ! strings "$HULL" 2>/dev/null | grep -q HULL_TEST_KEEL_REFUSE; then
    if [ "${HULL_REQUIRE_TEST_HOOKS:-0}" = 1 ]; then
        echo "FAIL: $HULL has no Keel refusal hook and HULL_REQUIRE_TEST_HOOKS=1"
        exit 1
    fi
    echo "SKIP: $HULL has no Keel refusal hook (make HL_KEEL_REFUSE_TEST_HOOKS=1)"
    exit 0
fi

work=$(mktemp -d)
trap 'rm -rf "$work"; [ -n "${SP:-}" ] && kill "$SP" 2>/dev/null' EXIT
cd "$work" || exit 1
head -c 400000 /dev/urandom > big.bin

cat > mp.js <<'JS'
import { app } from "hull:app";
app.manifest({ modules: ["hull/http-server@1"] });
app.post("/up", async (req, res) => {
  let n = 0;
  for await (const part of req.multipart()) { n += (await part.read()).byteLength; }
  res.text("got " + n);
}, { multipart: { maxPartSize: 1 << 20 } });
app.get("/slow", async (req, res) => { await hull.sleep(10); res.text("slow"); });
JS
cat > mp.lua <<'L'
app.manifest({ modules = { "hull/http-server@1" } })
app.post("/up", function(req, res)
  local n = 0
  for part in req:multipart() do n = n + #part:read() end
  res:text("got " .. n)
end, { multipart = { max_part_size = 1048576 } })
app.get("/slow", function(req, res) hull.sleep(10); res:text("slow") end)
L

PORT=$(( 23000 + $$ % 15000 ))
start() {   # start <entry> <refuse-or-empty>
    if [ -n "$2" ]; then
        HULL_TEST_KEEL_REFUSE="$2" "$HULL" "$1" -p "$PORT" > srv.log 2>&1 &
    else
        "$HULL" "$1" -p "$PORT" > srv.log 2>&1 &
    fi
    SP=$!
    i=0
    while [ $i -lt 50 ]; do
        curl -s -o /dev/null "http://127.0.0.1:$PORT/none" 2>/dev/null && return 0
        i=$((i + 1)); sleep 0.1
    done
}
stop() { kill "$SP" 2>/dev/null; wait "$SP" 2>/dev/null; SP=; PORT=$((PORT + 1)); }

for entry in mp.js mp.lua; do
    # control: no refusal
    start "$entry" ""
    OUT=$(curl -s -m 10 -F "f=@big.bin" "http://127.0.0.1:$PORT/up" -w ' %{http_code}')
    [ "$OUT" = "got 400000 200" ] && pass "$entry: control upload served" \
        || fail "$entry: control upload" "$OUT"
    stop

    # await_body refused: a prompt 500, not a hang
    start "$entry" await_body
    OUT=$(curl -s -m 10 -F "f=@big.bin" "http://127.0.0.1:$PORT/up" -o /dev/null -w '%{http_code} %{time_total}')
    CODE=${OUT%% *}; T=${OUT#* }
    if [ "$CODE" = 500 ] && awk "BEGIN{exit !($T < 5)}"; then
        pass "$entry: refused await_body fails the read promptly (500 in ${T}s)"
    else
        fail "$entry: refused await_body" "code=$CODE t=$T (000 = no response)"
    fi
    grep -q 'the server refused to read more of the request body' srv.log \
        && pass "$entry: the error names the refusal" \
        || fail "$entry: refusal message" "$(grep -i error srv.log | tail -2 | tr '\n' ' ')"
    stop

    # send_response refused: not sent, and said so
    start "$entry" send_response
    curl -s -m 3 -o /dev/null "http://127.0.0.1:$PORT/slow" 2>/dev/null
    grep -q 'Keel refused to send the response' srv.log \
        && pass "$entry: a refused send_response is logged with its call site" \
        || fail "$entry: send_response refusal not logged" "$(tail -3 srv.log | tr '\n' ' ')"
    stop
done

echo ""
echo "e2e_keel_refusals: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
