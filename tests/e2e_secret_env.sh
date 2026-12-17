#!/bin/sh
# e2e_secret_env.sh - a declared secret leaves the environment (H9) and every
# "$VAR" reference to it still resolves, on both runners: the app.main runner
# (serve_cli.c) and the server (serve.c). The app's default database DSN is
# "$HT_DB", declared in `secrets`; the app reads and writes it. Controls: the
# secret is not readable through env.get (it is not in `env`), and an
# undeclared "$VAR" still refuses to load.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u

HULL="${HULL:-build/hull}"
case "$HULL" in /*) ;; *) HULL="$(pwd)/$HULL" ;; esac
PASS=0; FAIL=0
pass() { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $1${2:+ - $2}"; }

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# ── app.main runner ──────────────────────────────────────────────────
mkdir -p "$work/cli"
cat > "$work/cli/app.lua" <<'L'
app.manifest({
    modules = { "hull/db@1", "hull/env@1" },
    secrets = { "HT_DB" },
    databases = { named = { default = "$HT_DB" } },
})
local db = require("hull.db")
local env = require("hull.env")
app.main(function(ctx)
    local c = db.default()
    c.exec("CREATE TABLE IF NOT EXISTS t (x INTEGER)")
    c.exec("INSERT INTO t (x) VALUES (?)", { 7 })
    local rows = c.query("SELECT SUM(x) AS s FROM t")
    ctx.stdout:write("sum=" .. tostring(rows[1].s) .. "\n")
    -- not in `env`: refused (raises) or nil, never the value
    local ok, v = pcall(env.get, "HT_DB")
    ctx.stdout:write("env_get=" .. ((ok and v) and tostring(v) or "refused") .. "\n")
    return 0
end)
L
OUT=$(cd "$work/cli" && HT_DB=secret_cli.db "$HULL" app.lua 2>&1)
echo "$OUT" | grep -q "^sum=7$" \
    && pass "app.main: \$HT_DB (a secret) resolved after the scrub" \
    || fail "app.main: database through \$HT_DB" "$(echo "$OUT" | tail -3 | tr '\n' ' ')"
[ -f "$work/cli/secret_cli.db" ] \
    && pass "app.main: the DSN named by the secret was opened" \
    || fail "app.main: secret_cli.db not created"
echo "$OUT" | grep -q "^env_get=refused$" \
    && pass "app.main: env.get cannot read a secret" \
    || fail "app.main: env.get of a secret" "$(echo "$OUT" | grep env_get)"

# ── server ───────────────────────────────────────────────────────────
mkdir -p "$work/srv"
cat > "$work/srv/app.lua" <<'L'
app.manifest({
    modules = { "hull/db@1", "hull/http-server@1" },
    secrets = { "HT_DB" },
    databases = { named = { default = "$HT_DB" } },
})
local db = require("hull.db")
app.get("/", function(req, res)
    local c = db.default()
    c.exec("CREATE TABLE IF NOT EXISTS t (x INTEGER)")
    c.exec("INSERT INTO t (x) VALUES (?)", { 5 })
    local rows = c.query("SELECT SUM(x) AS s FROM t")
    res:text("sum=" .. tostring(rows[1].s))
end)
L
PORT=$(( 20000 + $$ % 20000 ))
( cd "$work/srv" && HT_DB=secret_srv.db exec "$HULL" app.lua -p "$PORT" ) > "$work/srv.log" 2>&1 &
SP=$!
BODY=""
i=0
while [ $i -lt 60 ]; do
    BODY=$(curl -s "http://127.0.0.1:$PORT/" 2>/dev/null) && [ -n "$BODY" ] && break
    i=$((i + 1)); sleep 0.1
done
kill "$SP" 2>/dev/null; wait "$SP" 2>/dev/null
[ "$BODY" = "sum=5" ] \
    && pass "server: \$HT_DB (a secret) resolved after the scrub" \
    || fail "server: database through \$HT_DB" "body='$BODY' $(tail -3 "$work/srv.log" | tr '\n' ' ')"

# ── control: an undeclared reference still refuses to load ──────────
mkdir -p "$work/bad"
cat > "$work/bad/app.lua" <<'L'
app.manifest({ modules = { "hull/db@1" }, databases = { named = { default = "$HT_DB" } } })
app.main(function() return 0 end)
L
OUT=$(cd "$work/bad" && HT_DB=x.db "$HULL" app.lua 2>&1); rc=$?
[ "$rc" != 0 ] \
    && pass "an undeclared \$HT_DB still refuses to load" \
    || fail "undeclared \$VAR loaded" "$OUT"

echo ""
echo "e2e_secret_env: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
