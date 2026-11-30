#!/bin/sh
# e2e_log_record.sh: log.record writes one bare JSON object per line to stderr
# (include/hull/shared/log_record.h), the line an operator pipes through
# `journalctl -o cat | jq`.
#
# For each runtime: an app.main that writes a record with control bytes, a
# C1 control and bytes that are not UTF-8 (a lone surrogate in JS) next to
# ordinary log.info lines; every stderr line that starts with "{" must parse
# as JSON with python3 and decode to the values given, and the prefixed log
# lines must still be there. A server handler's record is written the same
# way. `-l warn` hides records as it hides log.info. Both runtimes.
#
# SPDX-License-Identifier: AGPL-3.0-or-later

set -e

HULL="${HULL:-build/hull}"
PORT="${PORT:-19931}"
PASS=0
FAIL=0
pass() { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); printf "  FAIL: %s (got: %s)\n" "$1" "$2"; }

if ! command -v python3 >/dev/null 2>&1; then
    echo "SKIP: e2e_log_record needs python3 to read JSON"
    exit 0
fi

HULL=$(cd "$(dirname "$HULL")" && pwd)/$(basename "$HULL")
TMPDIR=$(mktemp -d)
SERVER_PID=""
cleanup() {
    [ -n "$SERVER_PID" ] && kill "$SERVER_PID" 2>/dev/null || true
    rm -rf "$TMPDIR"
}
trap cleanup EXIT

mkdir -p "$TMPDIR/lua" "$TMPDIR/js" "$TMPDIR/srv"
cat > "$TMPDIR/lua/app.lua" <<'EOF'
local app = require("hull.app")
app.manifest({ modules = { "hull/log@1" } })
local log = require("hull.log")
app.main(function(ctx)
    log.info("before")
    log.record({ event = "request", status = 200, ms = 12.5,
                 path = "/a\n\27[2J\194\155", raw = "x\255y",
                 tags = { "a", "b" }, ok = true })
    log.info("after")
    return 0
end)
EOF
cat > "$TMPDIR/js/app.js" <<'EOF'
import { app } from "hull:app";
import { log } from "hull:log";
app.manifest({ modules: ["hull/log@1"] });
app.main(() => {
    log.info("before");
    log.record({ event: "request", status: 200, ms: 12.5,
                 path: "/a\n\x1b[2J\u009b", raw: "x\ud800y",
                 tags: ["a", "b"], ok: true, gone: undefined });
    log.info("after");
    return 0;
});
EOF
cat > "$TMPDIR/srv/app.lua" <<'EOF'
local app = require("hull.app")
app.manifest({ modules = { "hull/http-server@1", "hull/log@1" } })
local log = require("hull.log")
app.get("/hit", function(req, res)
    log.record({ event = "hit", path = req.path })
    res:json({ ok = true })
end)
EOF

# check FILE RAW: every stderr line starting with "{" is JSON; one record.
check() {
    python3 -I - "$1" "$2" <<'EOF'
import json, sys
path, raw = sys.argv[1], "x" + "\ufffd" * int(sys.argv[2]) + "y"
lines = open(path, "rb").read().split(b"\n")
recs = [l for l in lines if l.startswith(b"{")]
assert len(recs) == 1, recs
line = recs[0]
assert all(b >= 0x20 and b != 0x7f for b in line), line
r = json.loads(line.decode("utf-8"))
assert r["event"] == "request" and r["status"] == 200 and r["ms"] == 12.5, r
assert r["path"] == "/a\n\x1b[2J\x9b", r
assert r["raw"] == raw, r
assert r["tags"] == ["a", "b"] and r["ok"] is True, r
assert "gone" not in r, r
text = b"\n".join(lines).decode("utf-8", "replace")
assert "[app] before" in text and "[app] after" in text, text
EOF
}

echo "=== log.record e2e ==="
"$HULL" "$TMPDIR/lua/app.lua" >/dev/null 2>"$TMPDIR/lua.err" || true
if check "$TMPDIR/lua.err" 1 2>"$TMPDIR/py.err"; then
    pass "lua: one bare JSON line, escaped"
else
    fail "lua: one bare JSON line" "$(cat "$TMPDIR/py.err" "$TMPDIR/lua.err")"
fi
"$HULL" "$TMPDIR/js/app.js" >/dev/null 2>"$TMPDIR/js.err" || true
if check "$TMPDIR/js.err" 3 2>"$TMPDIR/py.err"; then
    pass "js: one bare JSON line, escaped"
else
    fail "js: one bare JSON line" "$(cat "$TMPDIR/py.err" "$TMPDIR/js.err")"
fi

for rt in lua js; do
    f="$TMPDIR/$rt/app.$rt"
    "$HULL" -l warn "$f" >/dev/null 2>"$TMPDIR/warn.err" || true
    if grep -q '^{' "$TMPDIR/warn.err" || grep -q 'before' "$TMPDIR/warn.err"; then
        fail "$rt: -l warn hides records" "$(cat "$TMPDIR/warn.err")"
    else
        pass "$rt: -l warn hides records as it hides log.info"
    fi
done

"$HULL" -p "$PORT" "$TMPDIR/srv/app.lua" >/dev/null 2>"$TMPDIR/srv.err" &
SERVER_PID=$!
i=0
while [ $i -lt 50 ]; do
    curl -s "http://127.0.0.1:$PORT/hit?q=1" >/dev/null 2>&1 && break
    sleep 0.1
    i=$((i + 1))
done
curl -s "http://127.0.0.1:$PORT/hit" >/dev/null 2>&1 || true
kill "$SERVER_PID" 2>/dev/null || true
wait "$SERVER_PID" 2>/dev/null || true
SERVER_PID=""
if python3 -I -c '
import json, sys
recs = [json.loads(l) for l in open(sys.argv[1], "rb").read().split(b"\n")
        if l.startswith(b"{")]
assert len(recs) >= 2 and all(r == {"event": "hit", "path": "/hit"} for r in recs), recs
' "$TMPDIR/srv.err" 2>"$TMPDIR/py.err"; then
    pass "server handler: one record per request"
else
    fail "server handler records" "$(cat "$TMPDIR/py.err" "$TMPDIR/srv.err")"
fi

echo ""
echo "Results: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
