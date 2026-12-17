#!/bin/sh
# e2e_security_profile.sh - the security receipt and the `hardened` profile
# (M3; docs/design/security_receipt.md), on both runners:
#
#   server (serve.c, `hull app.lua`):
#     - --security-receipt-fd writes one JSON receipt; its binary_sha256 is
#       the running hull's; the startup INFO line is logged;
#     - --security-profile=hardened refuses to start, exit 1, naming exactly
#       the mechanisms the receipt lists as missing, and serves nothing;
#     - it contradicts --no-sandbox / --allow-degraded-sandbox /
#       --allow-core-dumps; HULL_SECURITY_PROFILE selects it too; an unknown
#       profile and a descriptor not open for writing are refused.
#   app.main runner (serve_cli.c, a BUILT app without HTTP; skipped when this
#   hull cannot build apps):
#     - the receipt is written; `hardened` refuses before app.main runs.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -u

HULL="${HULL:-build/hull}"
case "$HULL" in /*) ;; *) HULL="$(pwd)/$HULL" ;; esac
PASS=0; FAIL=0; SKIP=0
pass() { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $1${2:+ - $2}"; }
skip() { SKIP=$((SKIP + 1)); echo "  SKIP: $1"; }

command -v python3 >/dev/null 2>&1 || { echo "e2e_security_profile: python3 needed"; exit 0; }

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -c1-64
    else shasum -a 256 "$1" | cut -c1-64; fi
}

# jq-free reader: field <file> <python expression over d>
field() { python3 -I -c "import json,sys; d=json.load(open(sys.argv[1])); print($2)" "$1"; }

PORT=$(( 21000 + $$ % 15000 ))

# ── server runner ────────────────────────────────────────────────────
mkdir -p "$work/srv"
cat > "$work/srv/app.lua" <<'L'
app.manifest({ modules = { "hull/http-server@1" } })
app.get("/", function(req, res) res:text("served") end)
L

cd "$work/srv" || exit 1
( exec "$HULL" app.lua -p "$PORT" --security-receipt-fd 3 3>"$work/receipt.json" ) \
    > "$work/srv.log" 2>&1 &
SP=$!
BODY=""; i=0
while [ $i -lt 80 ]; do
    BODY=$(curl -s "http://127.0.0.1:$PORT/" 2>/dev/null) && [ -n "$BODY" ] && break
    i=$((i + 1)); sleep 0.1
done
kill "$SP" 2>/dev/null; wait "$SP" 2>/dev/null
[ "$BODY" = "served" ] && pass "default profile serves" \
    || fail "default profile serves" "$(tail -3 "$work/srv.log" | tr '\n' ' ')"

if [ -s "$work/receipt.json" ] && field "$work/receipt.json" 'd["receipt"]' >/dev/null 2>&1; then
    pass "receipt is one JSON object"
    [ "$(field "$work/receipt.json" 'd["receipt"]')" = 1 ] \
        && pass "receipt version 1" || fail "receipt version"
    [ "$(field "$work/receipt.json" 'd["profile"]["name"]')" = default ] \
        && pass "receipt names the profile in force" || fail "receipt profile name"
    [ "$(field "$work/receipt.json" 'd["subject"]["binary_sha256"]')" = "$(sha256_of "$HULL")" ] \
        && pass "binary_sha256 is the running hull's" || fail "binary_sha256 mismatch"
    [ "$(field "$work/receipt.json" 'len(d["mechanisms"])')" -ge 20 ] \
        && pass "every mechanism listed" || fail "mechanism count"
    KSUP=$(field "$work/receipt.json" '[m for m in d["mechanisms"] if m["name"]=="sandbox.kernel"][0]["supported"]')
    KACT=$(field "$work/receipt.json" '[m for m in d["mechanisms"] if m["name"]=="sandbox.kernel"][0]["activated"]')
    if [ "$KSUP" = True ]; then
        [ "$KACT" = True ] && pass "kernel sandbox observed in effect" \
            || fail "kernel sandbox not observed" "activated=$KACT"
    else
        skip "no kernel sandbox on this host"
    fi
    [ "$(field "$work/receipt.json" '[m for m in d["mechanisms"] if m["name"]=="policy.sealed"][0]["activated"]')" = True ] \
        && pass "sealed policy observed" || fail "policy.sealed"
else
    fail "receipt is one JSON object" "$(head -c 200 "$work/receipt.json")"
fi
grep -q '\[security\] profile=default' "$work/srv.log" \
    && pass "startup INFO line logged" || fail "no [security] line"

# hardened: refuses, names exactly what the receipt calls missing
MISSING=$(field "$work/receipt.json" '" ".join(sorted(d["profile"]["missing"]))' 2>/dev/null)
ELIG=$(field "$work/receipt.json" 'd["profile"]["eligible"]' 2>/dev/null)
"$HULL" app.lua -p "$((PORT + 1))" --security-profile hardened > "$work/h.log" 2>&1 &
HP=$!
sleep 1.5
BODY=$(curl -s "http://127.0.0.1:$((PORT + 1))/" 2>/dev/null)
if kill -0 "$HP" 2>/dev/null; then
    kill "$HP"; wait "$HP" 2>/dev/null
    if [ -z "$MISSING" ] && [ "$ELIG" = True ]; then
        pass "hardened starts where the receipt meets it"
    else
        fail "hardened started although the receipt lists: $MISSING"
    fi
else
    wait "$HP"; RC=$?
    [ "$RC" = 1 ] && pass "hardened refuses with exit 1" || fail "hardened exit" "rc=$RC"
    [ -z "$BODY" ] && pass "nothing served before the refusal" || fail "served under hardened"
    NAMED=$(sed -n 's/.*hardened profile: \([a-z_.]*\) not in effect.*/\1/p' "$work/h.log" | sort | tr '\n' ' ' | sed 's/ $//')
    if [ "$ELIG" = True ]; then
        [ "$NAMED" = "$MISSING" ] && pass "refusal names exactly the receipt's missing list ($NAMED)" \
            || fail "refusal list" "named='$NAMED' receipt='$MISSING'"
        # A missing ELF marking (the Ubuntu-built aarch64 case) is named as
        # the marking, not as an inactive protection.
        case " $MISSING " in
            *_marking*)
                grep -q 'hardened profile: binary\.[a-z]*_marking not in effect (ELF not marked' "$work/h.log" \
                    && pass "a missing ELF marking is named as such" \
                    || fail "marking refusal text" "$(grep _marking "$work/h.log" | head -1)" ;;
        esac
    else
        grep -q 'not eligible' "$work/h.log" && pass "ineligible build refused" \
            || fail "ineligible refusal" "$(tail -2 "$work/h.log")"
    fi
fi

# contradictions and bad values, all before any app code
for bad in --no-sandbox --allow-degraded-sandbox --allow-core-dumps; do
    OUT=$("$HULL" app.lua -p "$((PORT + 2))" --security-profile hardened "$bad" 2>&1); RC=$?
    if [ "$RC" != 0 ] && echo "$OUT" | grep -q -- "contradicts $bad\|not eligible"; then
        pass "hardened contradicts $bad"
    else
        fail "hardened with $bad" "rc=$RC $(echo "$OUT" | tail -1)"
    fi
done
OUT=$(HULL_SECURITY_PROFILE=hardened "$HULL" app.lua -p "$((PORT + 3))" --no-sandbox 2>&1); RC=$?
[ "$RC" != 0 ] && pass "HULL_SECURITY_PROFILE=hardened is the profile" \
    || fail "HULL_SECURITY_PROFILE ignored"
OUT=$("$HULL" app.lua -p "$((PORT + 3))" --security-profile strict 2>&1); RC=$?
[ "$RC" != 0 ] && echo "$OUT" | grep -q 'unknown profile' \
    && pass "unknown profile refused" || fail "unknown profile" "rc=$RC"
OUT=$("$HULL" app.lua -p "$((PORT + 3))" --security-receipt-fd 0 0</dev/null 2>&1); RC=$?
[ "$RC" != 0 ] && echo "$OUT" | grep -q 'not open for writing' \
    && pass "read-only receipt descriptor refused" || fail "receipt fd 0" "rc=$RC"

# ── app.main runner (a built app without HTTP) ───────────────────────
mkdir -p "$work/cli"
cat > "$work/cli/app.lua" <<'L'
app.manifest({})
app.main(function(ctx)
    ctx.stdout:write("main ran\n")
    return 0
end)
L
cd "$work/cli" || exit 1
# --no-verify-platform: a locally built hull carries no platform manifest;
# the app's own signature is not what this test is about.
if "$HULL" build --no-verify-platform -o "$work/cli/tool" . > "$work/build.log" 2>&1 \
   && [ -x "$work/cli/tool" ]; then
    OUT=$(./tool --security-receipt-fd 3 3>"$work/cli_receipt.json" 2>"$work/cli.log"); RC=$?
    [ "$RC" = 0 ] && [ "$OUT" = "main ran" ] && pass "built CLI runs with a receipt" \
        || fail "built CLI run" "rc=$RC $(tail -2 "$work/cli.log" | tr '\n' ' ')"
    if field "$work/cli_receipt.json" 'd["receipt"]' >/dev/null 2>&1; then
        pass "app.main runner writes the receipt"
        [ "$(field "$work/cli_receipt.json" 'd["subject"]["binary_sha256"]')" = "$(sha256_of "$work/cli/tool")" ] \
            && pass "binary_sha256 is the built app's" || fail "built binary_sha256"
    else
        fail "app.main runner receipt" "$(head -c 200 "$work/cli_receipt.json")"
    fi
    CMISS=$(field "$work/cli_receipt.json" '" ".join(d["profile"]["missing"])' 2>/dev/null)
    OUT=$(./tool --security-profile hardened 2>"$work/cli_h.log"); RC=$?
    if [ -n "$CMISS" ] || [ "$ELIG" != True ]; then
        [ "$RC" = 1 ] && [ -z "$OUT" ] && pass "hardened refuses before app.main" \
            || fail "CLI hardened" "rc=$RC out='$OUT'"
    else
        [ "$RC" = 0 ] && pass "hardened runs where the receipt meets it" \
            || fail "CLI hardened refused a met receipt" "rc=$RC"
    fi
else
    # Skipped only when the failure names the missing platform library
    # (e2e_state_dir_built.sh's rule); any other build failure is a failure.
    case "$(cat "$work/build.log")" in
        *"platform library not embedded"*|*"cannot find libhull_platform.a"*)
            skip "no platform library to compose (make platform, or an EMBED_PLATFORM=1 hull)" ;;
        *) fail "hull build of the CLI app" "$(tail -3 "$work/build.log" | tr '\n' ' ')" ;;
    esac
fi

echo ""
echo "e2e_security_profile: $PASS passed, $FAIL failed, $SKIP skipped"
[ "$FAIL" = 0 ]
