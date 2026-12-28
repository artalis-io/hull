#!/bin/sh
# E2E streaming-multipart tests - exercises req:multipart() (Lua) and
# req.multipart() (JS) against real multipart/form-data uploads.
#
# Architecture:
#   1. Generate small/medium/large/binary payloads under a tmp dir.
#   2. For each runtime, start a Hull app that echoes part metadata +
#      byte counts back as JSON.
#   3. Drive uploads via curl -F (which produces standards-compliant
#      multipart/form-data bodies that span socket reads) and verify
#      the JSON response matches expected byte counts / orderings.
#
# Each scenario exercises a different code path:
#   - tiny single field           - synchronous fast path (no yield)
#   - many small fields           - multi-PART_BEGIN / drain via read()
#   - 2 MB / 5 MB binary upload   - chunks() over NEED_DATA cycles
#   - mixed text + binary + text  - ordering across yields
#   - empty file                  - zero-byte PART_DATA path
#   - 10x keep-alive same conn    - no per-request leak in cont/iter
#   - max-part-size enforcement   - parser ERROR surfaces to handler
#
# Usage: sh tests/e2e_multipart.sh
#        RUNTIME=lua sh tests/e2e_multipart.sh
#        RUNTIME=js  sh tests/e2e_multipart.sh
#
# SPDX-License-Identifier: AGPL-3.0-or-later

set -e

SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="$SRCDIR/build/hull"
PASS=0
FAIL=0
RUNTIME=${RUNTIME:-all}
SERVER_PID=""

if [ ! -x "$HULL" ]; then
    echo "e2e_multipart: hull binary not found at $HULL - run 'make' first"
    exit 1
fi

fail() {
    echo "  FAIL: $1"
    FAIL=$((FAIL + 1))
}

pass() {
    echo "  PASS: $1"
    PASS=$((PASS + 1))
}

check_contains() {
    # $1 = description, $2 = response body, $3 = expected substring
    case "$2" in
        *"$3"*) pass "$1" ;;
        *)      fail "$1 - expected '$3' in: $2" ;;
    esac
}

check_not_contains() {
    # $1 = description, $2 = response body, $3 = unexpected substring
    case "$2" in
        *"$3"*) fail "$1 - did NOT expect '$3' in: $2" ;;
        *)      pass "$1" ;;
    esac
}

wait_for_server() {
    _port=$1
    for _i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
        if curl -s "http://127.0.0.1:$_port/health" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.3
    done
    echo "  server did not start on port $_port"
    return 1
}

stop_pid() {
    if [ -n "$1" ]; then
        kill "$1" 2>/dev/null || true
        wait "$1" 2>/dev/null || true
    fi
}

cleanup() {
    stop_pid "$SERVER_PID"
    if [ -n "$TMPDIR_WORK" ] && [ -d "$TMPDIR_WORK" ]; then
        rm -rf "$TMPDIR_WORK"
    fi
}
trap cleanup EXIT

# ── Step 1: Build payloads + fixture apps ───────────────────────────

TMPDIR_WORK=$(mktemp -d 2>/dev/null || mktemp -d -t hull_mp_e2e)

# Payload files. /dev/urandom gives us bytes that DEFINITELY include
# non-ASCII and non-UTF-8 sequences - this catches any UTF-8-validating
# conversion that would silently mangle binary data.
dd if=/dev/urandom of="$TMPDIR_WORK/small.bin"  bs=1     count=64    2>/dev/null
dd if=/dev/urandom of="$TMPDIR_WORK/medium.bin" bs=1024  count=2048  2>/dev/null   # 2 MB
dd if=/dev/urandom of="$TMPDIR_WORK/large.bin"  bs=1024  count=5120  2>/dev/null   # 5 MB
: > "$TMPDIR_WORK/empty.bin"
# Hash files via sha256 so we can verify byte-fidelity round-trip.
# `shasum -a 256` is portable on macOS and Linux.
hash_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}
HASH_SMALL=$(hash_file  "$TMPDIR_WORK/small.bin")
HASH_MEDIUM=$(hash_file "$TMPDIR_WORK/medium.bin")
HASH_LARGE=$(hash_file  "$TMPDIR_WORK/large.bin")
HASH_EMPTY=$(hash_file  "$TMPDIR_WORK/empty.bin")

# Drip-feeding client for scenario 17: sends one text field of 4000 bytes
# in 80 segments with a pause between them, so the handler parks on
# NEED_DATA dozens of times inside one part:read(). Optional arguments
# (count of 7-digit numbers, segment size, pause) make the large variant.
PY=""
for p in python3 python; do
    if command -v "$p" >/dev/null 2>&1 && "$p" -c "import socket" >/dev/null 2>&1; then
        PY="$p"; break
    fi
done
cat > "$TMPDIR_WORK/drip.py" <<'EOF'
import socket, sys, time
port = int(sys.argv[1])
if len(sys.argv) > 2:
    value = "".join("%07d" % i for i in range(int(sys.argv[2])))
    step, pause = int(sys.argv[3]), float(sys.argv[4])
else:
    value = "".join("%04d" % i for i in range(1000))   # 4000 bytes, every offset distinct
    step, pause = 50, 0.01
b = "dripboundary"
body = ("--%s\r\nContent-Disposition: form-data; name=\"drip\"\r\n\r\n%s\r\n--%s--\r\n"
        % (b, value, b)).encode()
head = ("POST /upload HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n"
        "Content-Type: multipart/form-data; boundary=%s\r\nContent-Length: %d\r\n\r\n"
        % (b, len(body))).encode()
s = socket.create_connection(("127.0.0.1", port), timeout=20)
s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
s.sendall(head)
for off in range(0, len(body), step):
    s.sendall(body[off:off + step])
    time.sleep(pause)
resp = b""
while True:
    chunk = s.recv(65536)
    if not chunk:
        break
    resp += chunk
text = resp.decode("latin-1")
print("drip-ok" if ('"value":"%s"' % value) in text else "drip-bad: " + text[:300])
EOF

# Header-flood client for scenario 21 (audit 34): opens a part and sends
# its header line as an endless run of 'a' bytes, never "\r\n\r\n".
# Prints "cut <seconds> <status-line>" once the server answers or drops
# the connection, or "uncut <seconds> <bytes>" if it is still reading
# after the time limit (a route whose header buffer was unlimited).
cat > "$TMPDIR_WORK/hdrflood.py" <<'EOF'
import socket, sys, time, select
port, path, limit = int(sys.argv[1]), sys.argv[2], float(sys.argv[3])
s = socket.create_connection(("127.0.0.1", port), timeout=5)
s.sendall(("POST %s HTTP/1.1\r\nHost: 127.0.0.1\r\n"
           "Content-Type: multipart/form-data; boundary=B\r\n"
           "Content-Length: 100000000000\r\n\r\n--B\r\nX-a: " % path).encode())
chunk = b"a" * 65536
sent, t0, resp = 0, time.time(), None
while time.time() - t0 < limit:
    r, w, _ = select.select([s], [s], [], 0.5)
    if r:
        try:
            resp = s.recv(4096)
        except OSError:
            resp = b""
        break
    if w:
        try:
            sent += s.send(chunk)
        except OSError:
            resp = b""
            break
dt = time.time() - t0
if resp is None:
    print("uncut %.2f %d" % (dt, sent))
else:
    line = resp.split(b"\r\n", 1)[0].decode("latin-1") or "closed"
    print("cut %.2f %s" % (dt, line))
EOF

# ── Lua fixture ──────────────────────────────────────────────────────

cat > "$TMPDIR_WORK/app.lua" <<'EOF'
app.manifest({
    name    = "mp-e2e-lua",
    version = "0.0.1",
    modules = { "hull/http-server@1", "hull/json@1", "hull/crypto@1", "hull/encoding@1" },
})

local crypto = require("hull.crypto")
local hex = require("hull.encoding").hex

-- /health - pre-body, so it doesn't need the multipart route's body reader.
app.get("/health", function(req, res) res:text("ok") end)

-- Default upload route - generous size cap. Hashes file parts so the
-- test can verify byte fidelity.
app.post("/upload", function(req, res)
    local parts = {}
    for part in req:multipart() do
        if part.filename then
            -- File: stream via chunks(), accumulate for a hash so the
            -- e2e harness can verify byte-fidelity round-trip.
            local total = 0
            local chunks = {}
            for chunk in part:chunks() do
                total = total + #chunk
                chunks[#chunks + 1] = chunk
            end
            local full = table.concat(chunks)
            -- hull.crypto.sha256 returns the 32 raw bytes; sent as hex.
            table.insert(parts, {
                name         = part.name,
                filename     = part.filename,
                content_type = part.content_type,
                size         = total,
                sha256       = hex.encode(crypto.sha256(full)),
            })
        else
            -- Text field: read() the whole body.
            table.insert(parts, {
                name  = part.name,
                value = part:read(),
            })
        end
    end
    res:json({ ok = true, parts = parts })
end, { multipart = { max_part_size = 64 * 1024 * 1024 } })

-- A Part the iterator has moved past is refused (audit 9 L5): its
-- read() used to consume the NEXT part's body.
app.post("/upload-stale", function(req, res)
    local step = req:multipart()
    local first = step()
    local second = step()
    local ok, err = pcall(first.read, first)
    -- Its metadata is its own, read after the iterator moved on (audit 10).
    res:json({ stale_refused = not ok, error = tostring(err),
               first_name = first.name, second_name = second.name,
               second = second:read() })
end, { multipart = { max_part_size = 64 * 1024 * 1024 } })

-- A handler that fails after its body parked: the 500 keeps the header
-- earlier middleware set (audit 17; the JS multipart resume dropped it).
app.use("*", "/upload-throw", function(_req, res)
    res:header("X-Mw-Kept", "yes")
    return 0
end)
app.post("/upload-throw", function(req, res)
    res:header("X-Handler-Dropped", "yes")
    for part in req:multipart() do
        for _ in part:chunks() do end
    end
    error("handler failed after the body")
end, { multipart = { max_part_size = 64 * 1024 * 1024 } })

-- Size-capped route - anything over 1 KiB rejected mid-stream. We
-- expect a 5xx (the handler raises on parser error, dispatch writes
-- 500) and the test asserts on it.
app.post("/upload-tiny", function(req, res)
    local count = 0
    for part in req:multipart() do
        count = count + 1
    end
    res:json({ ok = true, count = count })
end, { multipart = { max_part_size = 1024 } })

-- chunks() drain skip - user code reads PART_BEGIN but never iterates
-- chunks. Iterator's auto-drain logic should still advance to the next
-- part cleanly.
app.post("/upload-skip", function(req, res)
    local names = {}
    for part in req:multipart() do
        -- Skip the body entirely (don't call read or chunks).
        names[#names + 1] = part.name
    end
    res:json({ ok = true, names = names })
end, { multipart = { max_part_size = 64 * 1024 * 1024 } })

-- Cap-enforcement routes - handler wraps the iterator in pcall so
-- we get a structured 4xx response (the realistic user-code pattern
-- for handling parser errors).
local function run_cap_route(req, res)
    local count = 0
    local ok, err = pcall(function()
        for _ in req:multipart() do count = count + 1 end
    end)
    if ok then
        res:json({ ok = true, count = count })
    else
        res:status(413)
        res:json({ ok = false, count = count, error = tostring(err) })
    end
end

-- max_parts: count cap. > N parts → TOO_MANY_PARTS. Cap fires
-- between PART_END and the next PART_BEGIN - handler is alive at
-- that point, pcall catches the error, structured 413 is flushed
-- before Keel closes the connection.
app.post("/upload-parts-cap", run_cap_route,
    { multipart = { max_parts = 2 } })

-- max_headers_size: per-part header byte cap. With a short first
-- part the handler is alive when the cap fires on the SECOND part's
-- header parse → pcall catches → structured 413.
app.post("/upload-headers-cap", run_cap_route,
    { multipart = { max_headers_size = 128 } })

-- max_total_size: whole-body byte cap. The cap fires inside the
-- body-reader's on_data when accumulated bytes exceed the limit.
-- Closed end-to-end by Keel v2.2.0 streaming-async: the handler is
-- invoked BEFORE leftover is fed, parks on NEED_DATA, then on_data
-- resumes it with HL_MP_RESUME_ERROR - pcall catches, 413 lands.
app.post("/upload-total-cap", run_cap_route,
    { multipart = { max_total_size = 512 } })

-- Audit 34: caps a route leaves unset are Hull's defaults, never
-- unlimited. /upload-defaults sets only max_part_size (the documented
-- pattern), /upload-nocaps sets nothing: a never-ending part header is
-- cut off at the 16 KiB header default, and with no caps at all the
-- body total defaults to the server body limit (-b, 1 MB here).
app.post("/upload-defaults", run_cap_route,
    { multipart = { max_part_size = 8 * 1024 * 1024 } })
app.post("/upload-nocaps", run_cap_route, { multipart = {} })

-- Streaming-async sync-completion: handler returns 401 BEFORE
-- iterating req:multipart(). Exercises Keel v2.2.0's H1 keep-alive
-- force-off contract - leftover body bytes are stranded, so the
-- dispatch layer must NOT keep the connection alive. We assert the
-- absence of "Connection: keep-alive" in the response (Keel only
-- emits that header when keep_alive=1, so its absence is the signal
-- that the force-off fired).
app.post("/upload-sync-reject", function(_req, res)
    res:status(401)
    res:json({ ok = false, error = "unauthorized" })
end, { multipart = { max_total_size = 64 * 1024 * 1024 } })

-- Hasher edge-case routes (TC4-6): chained update, double digest,
-- update-after-digest. Each route returns either the digest or the
-- error message captured via pcall.
local function safe_hash_op(fn)
    local ok, val = pcall(fn)
    if ok then return { ok = true, value = val } end
    return { ok = false, error = tostring(val) }
end

app.get("/hash-chained", function(_req, res)
    res:json(safe_hash_op(function()
        local h = crypto.create_sha256()
        return hex.encode(h:update("a"):update("b"):update("c"):digest())
    end))
end)

app.get("/hash-double-digest", function(_req, res)
    res:json(safe_hash_op(function()
        local h = crypto.create_sha256()
        h:update("abc"):digest()
        return h:digest()  -- should error
    end))
end)

app.get("/hash-update-after-digest", function(_req, res)
    res:json(safe_hash_op(function()
        local h = crypto.create_sha256()
        h:update("abc"):digest()
        h:update("more")  -- should error
        return "should-not-reach"
    end))
end)
EOF

# ── JS fixture ───────────────────────────────────────────────────────

cat > "$TMPDIR_WORK/app.js" <<'EOF'
import { app } from "hull:app";
import { crypto } from "hull:crypto";
import { encoding } from "hull:encoding";

app.manifest({
    name    : "mp-e2e-js",
    version : "0.0.1",
    modules : ["hull/http-server@1", "hull/crypto@1", "hull/encoding@1"],
});

// QuickJS doesn't bundle TextDecoder - minimal ASCII decoder is enough
// for text fields the test harness sends (curl -F sends 7-bit ASCII).
function bufToString(buf) {
    const u8 = new Uint8Array(buf);
    let s = "";
    for (let i = 0; i < u8.length; i++) s += String.fromCharCode(u8[i]);
    return s;
}

app.get("/health", async (req, res) => res.text("ok"));

app.post("/upload", async (req, res) => {
    const parts = [];
    for await (const part of req.multipart()) {
        if (part.filename) {
            let total = 0;
            // Accumulate raw bytes so we can hash for round-trip checking.
            const buffers = [];
            for await (const chunk of part.chunks()) {
                total += chunk.byteLength;
                buffers.push(new Uint8Array(chunk));
            }
            const all = new Uint8Array(total);
            let off = 0;
            for (const b of buffers) { all.set(b, off); off += b.byteLength; }
            // hull.crypto.sha256 accepts ArrayBuffer (binary-safe) and
            // returns the 32 raw bytes; sent as hex.
            parts.push({
                name        : part.name,
                filename    : part.filename,
                contentType : part.contentType,
                size        : total,
                sha256      : encoding.hex.encode(crypto.sha256(all.buffer)),
            });
        } else {
            const buf = await part.read();
            parts.push({ name: part.name, value: bufToString(buf) });
        }
    }
    res.json({ ok: true, parts });
}, { multipart: { maxPartSize: 64 * 1024 * 1024 } });

// A Part the iterator has moved past is refused (audit 9, the Lua twin's
// L5): its read() used to consume the NEXT part's body.
app.post("/upload-stale", async (req, res) => {
    const it = req.multipart();
    const first = (await it.next()).value;
    const second = (await it.next()).value;
    let staleRefused = false, error = "";
    try { await first.read(); }
    catch (e) { staleRefused = true; error = String(e && e.message || e); }
    let chunksRefused = false;
    try { first.chunks(); } catch (e) { chunksRefused = true; }
    // Its metadata is its own, read after the iterator moved on (audit 10).
    res.json({ stale_refused: staleRefused, chunks_refused: chunksRefused,
               first_name: first.name, second_name: second.name,
               error, second: bufToString(await second.read()) });
}, { multipart: { maxPartSize: 64 * 1024 * 1024 } });

// js_multipart_audit44.read_after_spent_is_arraybuffer: read() of a part
// already read (spent) resolved an empty STRING; every other read() resolves
// an ArrayBuffer.
app.post("/upload-reread", async (req, res) => {
    const it = req.multipart();
    const part = (await it.next()).value;
    const first = await part.read();
    const again = await part.read();
    res.json({ first: bufToString(first),
               again_is_buffer: again instanceof ArrayBuffer,
               again_len: typeof again === "string" ? -1 : again.byteLength });
}, { multipart: { maxPartSize: 64 * 1024 * 1024 } });

// A handler that fails after its body parked (see the Lua sibling).
app.use("*", "/upload-throw", (_req, res) => {
    res.header("X-Mw-Kept", "yes");
    return 0;
});
app.post("/upload-throw", async (req, res) => {
    res.header("X-Handler-Dropped", "yes");
    for await (const part of req.multipart()) {
        for await (const _ of part.chunks()) { /* drain */ }
    }
    throw new Error("handler failed after the body");
}, { multipart: { maxPartSize: 64 * 1024 * 1024 } });

app.post("/upload-tiny", async (req, res) => {
    let count = 0;
    for await (const part of req.multipart()) { count++; }
    res.json({ ok: true, count });
}, { multipart: { maxPartSize: 1024 } });

app.post("/upload-skip", async (req, res) => {
    const names = [];
    for await (const part of req.multipart()) {
        names.push(part.name);
    }
    res.json({ ok: true, names });
}, { multipart: { maxPartSize: 64 * 1024 * 1024 } });

// Cap-enforcement routes - handler wraps the iterator in try/catch
// so we get a structured 413 response (the realistic user-code
// pattern for handling parser errors).
async function runCapRoute(req, res) {
    let count = 0;
    try {
        for await (const _ of req.multipart()) { count++; }
        res.json({ ok: true, count });
    } catch (e) {
        res.status(413);
        res.json({ ok: false, count, error: String(e && e.message || e) });
    }
}

// max_total_size closed end-to-end by Keel v2.2.0 (see Lua sibling).
app.post("/upload-parts-cap",   runCapRoute, { multipart: { maxParts: 2 } });
app.post("/upload-headers-cap", runCapRoute, { multipart: { maxHeadersSize: 128 } });
app.post("/upload-total-cap",   runCapRoute, { multipart: { maxTotalSize: 512 } });
// Audit 34: unset caps take Hull's defaults (see Lua sibling).
app.post("/upload-defaults", runCapRoute, { multipart: { maxPartSize: 8 * 1024 * 1024 } });
app.post("/upload-nocaps",   runCapRoute, { multipart: {} });

// Streaming-async sync-completion (see Lua sibling for the contract).
app.post("/upload-sync-reject", async (_req, res) => {
    res.status(401);
    res.json({ ok: false, error: "unauthorized" });
}, { multipart: { maxTotalSize: 64 * 1024 * 1024 } });

// Hasher edge-case routes (TC4-6).
function safeHashOp(fn) {
    try { return { ok: true, value: fn() }; }
    catch (e) { return { ok: false, error: String(e && e.message || e) }; }
}

app.get("/hash-chained", async (_req, res) => {
    res.json(safeHashOp(() => {
        const h = crypto.createSha256();
        return encoding.hex.encode(h.update("a").update("b").update("c").digest());
    }));
});

app.get("/hash-double-digest", async (_req, res) => {
    res.json(safeHashOp(() => {
        const h = crypto.createSha256();
        h.update("abc").digest();
        return h.digest();
    }));
});

app.get("/hash-update-after-digest", async (_req, res) => {
    res.json(safeHashOp(() => {
        const h = crypto.createSha256();
        h.update("abc").digest();
        h.update("more");
        return "should-not-reach";
    }));
});
EOF

# ── Step 2: per-runtime test run ─────────────────────────────────────

run_multipart_tests() {
    LABEL=$1
    PORT=$2
    APP=$3

    echo ""
    echo "=== E2E multipart: $LABEL runtime (port $PORT) ==="

    "$HULL" -p "$PORT" -l debug "$APP" >/dev/null 2>&1 &
    SERVER_PID=$!

    if ! wait_for_server "$PORT"; then
        fail "$LABEL - Hull server startup"
        stop_pid "$SERVER_PID"
        SERVER_PID=""
        return
    fi
    pass "$LABEL - Hull server started"

    # ── Scenario 1: single small text field (sync path, no yield) ──
    RESP=$(curl -sS -X POST "http://127.0.0.1:$PORT/upload" -F "alpha=hello")
    check_contains "$LABEL tiny single field: ok"         "$RESP" '"ok":true'
    check_contains "$LABEL tiny single field: name"       "$RESP" '"name":"alpha"'
    check_contains "$LABEL tiny single field: value"      "$RESP" '"value":"hello"'

    # ── Scenario 2: ten text fields in one body ──
    RESP=$(curl -sS -X POST "http://127.0.0.1:$PORT/upload" \
        -F "a=1" -F "b=2" -F "c=3" -F "d=4" -F "e=5" \
        -F "f=6" -F "g=7" -F "h=8" -F "i=9" -F "j=10")
    check_contains "$LABEL 10 fields: ok"                 "$RESP" '"ok":true'
    check_contains "$LABEL 10 fields: first"              "$RESP" '"name":"a","value":"1"'
    check_contains "$LABEL 10 fields: last"               "$RESP" '"name":"j","value":"10"'

    # ── Scenario 3: 64-byte binary file (small, single PART_DATA likely) ──
    RESP=$(curl -sS -X POST "http://127.0.0.1:$PORT/upload" \
        -F "f=@$TMPDIR_WORK/small.bin")
    check_contains "$LABEL small bin: filename"           "$RESP" '"filename":"small.bin"'
    check_contains "$LABEL small bin: size 64"            "$RESP" '"size":64'
    check_contains "$LABEL small bin: hash match"         "$RESP" "\"sha256\":\"$HASH_SMALL\""

    # ── Scenario 4: 2 MB binary upload - exercises NEED_DATA cycles ──
    RESP=$(curl -sS -X POST "http://127.0.0.1:$PORT/upload" \
        -F "f=@$TMPDIR_WORK/medium.bin")
    check_contains "$LABEL 2 MB bin: filename"            "$RESP" '"filename":"medium.bin"'
    check_contains "$LABEL 2 MB bin: size 2097152"        "$RESP" '"size":2097152'
    check_contains "$LABEL 2 MB bin: hash match"          "$RESP" "\"sha256\":\"$HASH_MEDIUM\""

    # ── Scenario 5: 5 MB binary upload - heavy NEED_DATA churn ──
    RESP=$(curl -sS -X POST "http://127.0.0.1:$PORT/upload" \
        -F "f=@$TMPDIR_WORK/large.bin")
    check_contains "$LABEL 5 MB bin: filename"            "$RESP" '"filename":"large.bin"'
    check_contains "$LABEL 5 MB bin: size 5242880"        "$RESP" '"size":5242880'
    check_contains "$LABEL 5 MB bin: hash match"          "$RESP" "\"sha256\":\"$HASH_LARGE\""

    # ── Scenario 6: mixed text + binary + text in one body ──
    RESP=$(curl -sS -X POST "http://127.0.0.1:$PORT/upload" \
        -F "user=alice" \
        -F "tag=blue" \
        -F "f=@$TMPDIR_WORK/medium.bin" \
        -F "trailer=done")
    check_contains "$LABEL mixed: user field"             "$RESP" '"name":"user","value":"alice"'
    check_contains "$LABEL mixed: tag field"              "$RESP" '"name":"tag","value":"blue"'
    check_contains "$LABEL mixed: file size"              "$RESP" '"size":2097152'
    check_contains "$LABEL mixed: file hash match"        "$RESP" "\"sha256\":\"$HASH_MEDIUM\""
    check_contains "$LABEL mixed: trailer field"          "$RESP" '"name":"trailer","value":"done"'

    # ── Scenario 7: empty file (zero-byte PART_DATA path) ──
    RESP=$(curl -sS -X POST "http://127.0.0.1:$PORT/upload" \
        -F "f=@$TMPDIR_WORK/empty.bin")
    check_contains "$LABEL empty file: filename"          "$RESP" '"filename":"empty.bin"'
    check_contains "$LABEL empty file: size 0"            "$RESP" '"size":0'
    check_contains "$LABEL empty file: hash match"        "$RESP" "\"sha256\":\"$HASH_EMPTY\""

    # ── Scenario 8: 10 consecutive keep-alive uploads on same conn ──
    # curl reuses connections across multiple -F-wielding requests.
    KEEPALIVE_OK=true
    for i in 1 2 3 4 5 6 7 8 9 10; do
        RESP=$(curl -sS -X POST "http://127.0.0.1:$PORT/upload" \
            -F "iter=$i" -F "f=@$TMPDIR_WORK/small.bin" 2>/dev/null)
        case "$RESP" in
            *'"ok":true'*'"size":64'*) ;;
            *) KEEPALIVE_OK=false ; break ;;
        esac
    done
    if [ "$KEEPALIVE_OK" = "true" ]; then
        pass "$LABEL 10x keep-alive consecutive uploads"
    else
        fail "$LABEL 10x keep-alive consecutive uploads - last response: $RESP"
    fi

    # ── Scenario 9: max-part-size enforcement ──
    # The /upload-tiny route caps at 1 KiB. medium.bin is 2 MB, so the
    # parser raises ERROR on PART_TOO_LARGE; our handler raises; dispatch
    # writes a 500. We just check the status code via -w because the
    # body is intentionally not structured JSON in this case.
    #
    # The server may close the connection mid-upload faster than curl
    # can finish sending, which exits curl non-zero with no usable
    # http_code (curl may have already emitted "100" for an interim
    # Continue response). Two-step assign-with-fallback is the right
    # idiom: STATUS=stdout on success, "000" on curl error. Earlier
    # version used `|| echo 000` inside the subshell which APPENDED
    # to partial output → STATUS="100000" → case didn't match.
    STATUS=$(curl -sS -o /dev/null -w '%{http_code}' \
        -X POST "http://127.0.0.1:$PORT/upload-tiny" \
        -F "f=@$TMPDIR_WORK/medium.bin" 2>/dev/null) || STATUS=000
    case "$STATUS" in
        5*)   pass "$LABEL max-part-size enforced (got $STATUS)" ;;
        4*)   pass "$LABEL max-part-size enforced (got $STATUS)" ;;
        000)  pass "$LABEL max-part-size enforced (server closed conn mid-upload)" ;;
        *)  fail "$LABEL max-part-size enforced - expected 4xx/5xx, got $STATUS" ;;
    esac

    # ── Scenario 10: PART_DATA auto-drain (skip body) ──
    # /upload-skip iterates only the part-meta of three fields and
    # never reads body. Iterator's auto-drain must advance past each
    # part's PART_DATA events cleanly.
    RESP=$(curl -sS -X POST "http://127.0.0.1:$PORT/upload-skip" \
        -F "alpha=1" -F "beta=2" -F "gamma=3")
    check_contains "$LABEL skip: ok"                       "$RESP" '"ok":true'
    check_contains "$LABEL skip: alpha listed"             "$RESP" 'alpha'
    check_contains "$LABEL skip: beta listed"              "$RESP" 'beta'
    check_contains "$LABEL skip: gamma listed"             "$RESP" 'gamma'

    # ── Scenario 11: max_parts enforcement ──
    # /upload-parts-cap caps at 2 parts. Four parts → the parser raises
    # TOO_MANY_PARTS on the 3rd PART_BEGIN. By that point the handler
    # has iterated 2 parts and is alive - pcall/try-catch surfaces the
    # error and the handler flushes a structured 413.
    RESP=$(curl --max-time 5 -sS -o /tmp/.mp_resp -w '%{http_code}' \
        -X POST "http://127.0.0.1:$PORT/upload-parts-cap" \
        -F "a=1" -F "b=2" -F "c=3" -F "d=4" 2>/dev/null)
    check_contains "$LABEL max_parts: 413 status"      "$RESP" "413"
    check_contains "$LABEL max_parts: ok=false"        "$(cat /tmp/.mp_resp)" '"ok":false'
    check_contains "$LABEL max_parts: count=2 before error" "$(cat /tmp/.mp_resp)" '"count":2'

    # ── Scenario 12: max_headers_size enforcement ──
    # /upload-headers-cap caps per-part headers at 128 bytes. We send a
    # short first part (under the cap) followed by a part with a very
    # long field name. The cap fires when the parser hits the SECOND
    # part's Content-Disposition line - handler is alive, pcall catches.
    # `{1..50}` brace expansion is a bashism; dash leaves it literal,
    # which makes HUGE_NAME = "name_" and the headers cap never fires.
    # `seq` is POSIX and portable across macOS + Ubuntu + Cosmo.
    HUGE_NAME=$(printf 'name_%.0s' $(seq 1 50))  # 250 chars
    RESP=$(curl --max-time 5 -sS -o /tmp/.mp_resp -w '%{http_code}' \
        -X POST "http://127.0.0.1:$PORT/upload-headers-cap" \
        -F "ok=first" \
        -F "${HUGE_NAME}=second" 2>/dev/null)
    check_contains "$LABEL max_headers_size: 413 status" "$RESP" "413"
    check_contains "$LABEL max_headers_size: ok=false"   "$(cat /tmp/.mp_resp)" '"ok":false'

    # ── Scenario 13: max_total_size enforcement (Keel v2.2.0) ──
    # /upload-total-cap caps total body bytes at 512. We POST a single
    # field whose value alone exceeds the cap. The handler is invoked
    # BEFORE leftover is fed (streaming-async dispatch), parks on
    # NEED_DATA, then on_data resumes it with ERROR when the cap
    # trips - pcall/try-catch catches and a structured 413 lands.
    BIG_VAL=$(head -c 2048 /dev/urandom | xxd -p | tr -d '\n')
    RESP=$(curl --max-time 5 -sS -o /tmp/.mp_resp -w '%{http_code}' \
        -X POST "http://127.0.0.1:$PORT/upload-total-cap" \
        -F "blob=$BIG_VAL" 2>/dev/null)
    check_contains "$LABEL max_total_size: 413 status" "$RESP" "413"
    check_contains "$LABEL max_total_size: ok=false"   "$(cat /tmp/.mp_resp)" '"ok":false'
    rm -f /tmp/.mp_resp

    # ── Scenario 13b: streaming-async sync-completion (Keel v2.2.0 H1) ──
    # /upload-sync-reject is a streaming-multipart route whose handler
    # responds 401 WITHOUT iterating req:multipart(). The body bytes
    # are stranded - Keel's H1 fix must force keep-alive off so they
    # don't bleed into a subsequent request on the same connection.
    # Curl `-D` dumps response headers; we assert (a) status 401 and
    # (b) absence of "Connection: keep-alive" (Keel only emits that
    # header when keep_alive=1, so its absence is the signal).
    BODY=$(head -c 4096 /dev/urandom | xxd -p | tr -d '\n')
    RESP=$(curl --max-time 5 -sS -o /tmp/.mp_resp -D /tmp/.mp_hdrs \
                -w '%{http_code}' \
        -X POST "http://127.0.0.1:$PORT/upload-sync-reject" \
        -F "blob=$BODY" 2>/dev/null)
    check_contains "$LABEL sync-reject: 401 status" "$RESP" "401"
    check_contains "$LABEL sync-reject: error body" \
        "$(cat /tmp/.mp_resp)" '"error":"unauthorized"'
    if grep -qi "Connection: keep-alive" /tmp/.mp_hdrs 2>/dev/null; then
        fail "$LABEL sync-reject: keep-alive NOT forced off (H1 regression)"
    else
        pass "$LABEL sync-reject: keep-alive forced off"
    fi
    rm -f /tmp/.mp_resp /tmp/.mp_hdrs

    # ── Scenario 14: chained hasher (TC4) ──
    # h.update("a").update("b").update("c").digest() === sha256("abc")
    RESP=$(curl -sS "http://127.0.0.1:$PORT/hash-chained")
    check_contains "$LABEL hash chained: ok"    "$RESP" '"ok":true'
    check_contains "$LABEL hash chained: value" "$RESP" \
        '"value":"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"'

    # ── Scenario 15: double digest rejected (TC5) ──
    RESP=$(curl -sS "http://127.0.0.1:$PORT/hash-double-digest")
    check_contains "$LABEL hash double-digest: not ok"      "$RESP" '"ok":false'
    check_contains "$LABEL hash double-digest: error text"  "$RESP" 'digest'

    # ── Scenario 16: update after digest rejected (TC6) ──
    RESP=$(curl -sS "http://127.0.0.1:$PORT/hash-update-after-digest")
    check_contains "$LABEL hash update-after-digest: not ok"     "$RESP" '"ok":false'
    check_contains "$LABEL hash update-after-digest: error text" "$RESP" 'after digest'

    # ── Scenario 17: a text field drip-fed across many parks ──
    # part:read() / part.read() on a field whose bytes arrive one small
    # segment at a time: every segment is a NEED_DATA park. The value
    # must come back whole (Lua used to drop the bytes read before each
    # park and leave one stack slot behind per park).
    if [ -n "$PY" ]; then
        DRIP=$("$PY" "$TMPDIR_WORK/drip.py" "$PORT" 2>&1)
        check_contains "$LABEL drip-fed field: whole value" "$DRIP" "drip-ok"
        # A 2.1 MB field over ~130 parks: the accumulator grows across
        # them (it used to be re-copied whole at every park, O(n^2)).
        DRIP=$("$PY" "$TMPDIR_WORK/drip.py" "$PORT" 300000 16384 0.005 2>&1)
        check_contains "$LABEL drip-fed large field: whole value" "$DRIP" "drip-ok"
    else
        echo "  SKIP: $LABEL drip-fed field (needs python)"
    fi

    # ── Scenario 18: a stale Part is refused (audit 9 L5; JS twin) ──
    RESP=$(curl -sS -X POST "http://127.0.0.1:$PORT/upload-stale" \
        -F "a=one" -F "b=two")
    check_contains "$LABEL stale part: read refused" "$RESP" '"stale_refused":true'
    check_contains "$LABEL stale part: error text"   "$RESP" 'no longer current'
    check_contains "$LABEL stale part: next intact"  "$RESP" '"second":"two"'
    # audit 10: a kept Part reports its own name, not the current part's
    check_contains "$LABEL stale part: own name"     "$RESP" '"first_name":"a"'
    check_contains "$LABEL stale part: next name"    "$RESP" '"second_name":"b"'
    if [ "$LABEL" = "js" ]; then
        check_contains "$LABEL stale part: chunks refused" "$RESP" '"chunks_refused":true'
        # js_multipart_audit44.read_after_spent_is_arraybuffer
        RESP=$(curl -sS -X POST "http://127.0.0.1:$PORT/upload-reread" -F "a=one")
        check_contains "js_multipart_audit44.read_after_spent_is_arraybuffer: first read" \
            "$RESP" '"first":"one"'
        check_contains "js_multipart_audit44.read_after_spent_is_arraybuffer: ArrayBuffer" \
            "$RESP" '"again_is_buffer":true'
        check_contains "js_multipart_audit44.read_after_spent_is_arraybuffer: empty" \
            "$RESP" '"again_len":0'
    fi

    # ── Scenario 19: a handler failing after a parked body (audit 17) ──
    # The 2 MB upload parks the handler on NEED_DATA, so the failure
    # surfaces from the multipart resume: the 500 keeps the header the
    # middleware set and drops the handler's own.
    STATUS=$(curl --max-time 10 -sS -o /dev/null -D "$TMPDIR_WORK/throw_hdrs" \
        -w '%{http_code}' -X POST "http://127.0.0.1:$PORT/upload-throw" \
        -F "f=@$TMPDIR_WORK/medium.bin" 2>/dev/null) || STATUS=000
    check_contains "$LABEL parked handler error: 500" "$STATUS" "500"
    if grep -qi "^X-Mw-Kept: yes" "$TMPDIR_WORK/throw_hdrs" 2>/dev/null; then
        pass "$LABEL parked handler error: middleware header kept"
    else
        fail "$LABEL parked handler error: middleware header kept - $(cat "$TMPDIR_WORK/throw_hdrs" 2>/dev/null)"
    fi
    if grep -qi "^X-Handler-Dropped" "$TMPDIR_WORK/throw_hdrs" 2>/dev/null; then
        fail "$LABEL parked handler error: handler header dropped"
    else
        pass "$LABEL parked handler error: handler header dropped"
    fi

    # ── Scenario 21: unset caps are bounded (audit 34) ──
    # A route that set only max_part_size had no header, input-buffer or
    # total cap: a never-ending part header was buffered and rescanned
    # per chunk for the whole 30 s body deadline. It is now cut off at
    # the 16 KiB header default, quickly and with the RSS bounded.
    if [ -n "$PY" ]; then
        RSS0=$(ps -o rss= -p "$SERVER_PID" 2>/dev/null | tr -d ' ')
        FLOOD=$("$PY" "$TMPDIR_WORK/hdrflood.py" "$PORT" /upload-defaults 8 2>&1)
        case "$FLOOD" in
            "cut "*" HTTP/1.1 413"*|"cut "*" closed")
                SECS=$(echo "$FLOOD" | awk '{print int($2)}')
                if [ "$SECS" -lt 3 ]; then
                    pass "$LABEL endless part header cut off ($FLOOD)"
                else
                    fail "$LABEL endless part header cut off too slowly: $FLOOD"
                fi ;;
            *) fail "$LABEL endless part header cut off - $FLOOD" ;;
        esac
        FLOOD=$("$PY" "$TMPDIR_WORK/hdrflood.py" "$PORT" /upload-nocaps 8 2>&1)
        case "$FLOOD" in
            "cut "*) pass "$LABEL endless part header cut off, no caps set" ;;
            *)       fail "$LABEL endless part header cut off, no caps set - $FLOOD" ;;
        esac
        RSS1=$(ps -o rss= -p "$SERVER_PID" 2>/dev/null | tr -d ' ')
        if [ -z "$RSS0" ] || [ -z "$RSS1" ]; then
            # MSYS's ps reports no RSS for a native (APE) process.
            echo "  SKIP: $LABEL header flood: RSS bounded (no RSS reading here)"
        elif [ $((RSS1 - RSS0)) -lt 32768 ]; then
            pass "$LABEL header flood: RSS bounded (${RSS0}K -> ${RSS1}K)"
        else
            fail "$LABEL header flood: RSS bounded (${RSS0}K -> ${RSS1}K)"
        fi
    else
        echo "  SKIP: $LABEL header flood (needs python)"
    fi
    # With no caps at all the body total is the server body limit (1 MiB):
    # a file just over it is refused, a small field still goes through.
    # Just over (1 MiB + 1 KiB), not 2 MB: the cap ends the stream and the
    # server drains at most 64 KiB / 500 ms of the body after answering,
    # so a file a megabyte over left that much in flight, the close reset
    # the connection, and on a loaded runner curl read no status (000).
    head -c 1049600 "$TMPDIR_WORK/medium.bin" > "$TMPDIR_WORK/over_total.bin"
    STATUS=$(curl --max-time 10 -sS -o /tmp/.mp_resp -w '%{http_code}' \
        -X POST "http://127.0.0.1:$PORT/upload-nocaps" \
        -F "f=@$TMPDIR_WORK/over_total.bin" 2>/dev/null) || STATUS=000
    check_contains "$LABEL no caps: body over the default total refused" "$STATUS" "413"
    RESP=$(curl --max-time 5 -sS -X POST "http://127.0.0.1:$PORT/upload-nocaps" \
        -F "a=1" -F "b=2" 2>/dev/null)
    check_contains "$LABEL no caps: small body accepted" "$RESP" '"count":2'
    rm -f /tmp/.mp_resp

    # ── Sanity: post-multipart requests still work (no per-request
    # leak that wedges the connection state) ──
    RESP=$(curl -sS "http://127.0.0.1:$PORT/health")
    check_contains "$LABEL post-multipart /health responds" "$RESP" "ok"

    stop_pid "$SERVER_PID"
    SERVER_PID=""
}

if [ "$RUNTIME" != "js" ]; then
    run_multipart_tests "lua" 17811 "$TMPDIR_WORK/app.lua"
fi

if [ "$RUNTIME" != "lua" ]; then
    run_multipart_tests "js"  17812 "$TMPDIR_WORK/app.js"
fi

# ── Scenario 20 (JS): part.read() is bounded by the JS heap (audit 18) ──
# part.read() buffered a whole part on the server allocator, uncharged and
# with no cap (the route's multipart caps defaulted to unlimited), and past
# the heap the ArrayBuffer copy's JS_EXCEPTION was RESOLVED as the value.
# Under an 8 MB heap a field one byte over 8 MiB is refused with a rejection
# the handler catches; a 2 MB one still reads whole. The refused field is
# one byte over on purpose: the refusal ends the stream and the handler
# answers at once, and the server drains at most 64 KiB / 500 ms of the body
# after an early answer, so a field megabytes over the limit left megabytes
# in flight, the close reset the connection, and on a loaded runner curl's
# send failed ("Broken pipe") before it read the 413. One byte over is
# refused on the chunk that carries the field's last byte, so only the
# closing boundary is left to drain.
if [ "$RUNTIME" != "lua" ]; then
    echo ""
    echo "=== E2E multipart: js part.read() under a small heap ==="
    # Text fields (curl -F "name=<file" sends a file's bytes as a field value).
    head -c 8388609 /dev/zero | tr '\0' 'h' > "$TMPDIR_WORK/huge.txt"
    head -c 2097152 /dev/zero | tr '\0' 'm' > "$TMPDIR_WORK/medium.txt"
    cat > "$TMPDIR_WORK/heap_app.js" <<'EOF2'
import { app } from "hull:app";

app.manifest({
    name    : "mp-heap-js",
    version : "0.0.1",
    modules : ["hull/http-server@1"],
});

app.get("/health", async (req, res) => res.text("ok"));

app.post("/read", async (req, res) => {
    try {
        for await (const part of req.multipart()) {
            const buf = await part.read();
            res.json({ ok: true, size: buf.byteLength });
            return;
        }
        res.json({ ok: true, size: -1 });
    } catch (e) {
        res.status(413);
        res.json({ ok: false, error: String(e && e.message || e) });
    }
// A streaming multipart route needs the multipart option (any caps); without
// it the body is buffered under the default body limit and req.multipart()
// has nothing to read.
}, { multipart: { maxPartSize: 64 * 1024 * 1024 } });
EOF2
    "$HULL" -m 8M -p 17813 -l debug "$TMPDIR_WORK/heap_app.js" \
        >"$TMPDIR_WORK/heap_server.log" 2>&1 &
    SERVER_PID=$!
    if wait_for_server 17813; then
        RESP=$(curl --max-time 20 -sS -X POST "http://127.0.0.1:17813/read" \
            -F "big=<$TMPDIR_WORK/huge.txt" 2>/dev/null || true)
        check_contains "js part.read over the heap: rejected" "$RESP" '"ok":false'
        check_contains "js part.read over the heap: reason" "$RESP" 'heap limit'
        RESP=$(curl --max-time 20 -sS -X POST "http://127.0.0.1:17813/read" \
            -F "small=<$TMPDIR_WORK/medium.txt" 2>/dev/null || true)
        check_contains "js part.read under the heap: whole" "$RESP" '"size":2097152'

        # Audit 19: the cap was per part, so concurrent slow uploads each
        # held up to the heap limit off the heap (256 connections x 64 MB).
        # Two 4.5 MB fields read at once, each under the 8 MB heap alone,
        # are more than it together: one is refused. Rate-limited so the
        # two overlap for their whole length.
        head -c 4718592 /dev/zero | tr '\0' 'c' > "$TMPDIR_WORK/four.txt"
        curl --max-time 40 -sS --limit-rate 1M -X POST \
            "http://127.0.0.1:17813/read" -F "a=<$TMPDIR_WORK/four.txt" \
            > "$TMPDIR_WORK/conc_a.json" 2>/dev/null &
        CA=$!
        curl --max-time 40 -sS --limit-rate 1M -X POST \
            "http://127.0.0.1:17813/read" -F "b=<$TMPDIR_WORK/four.txt" \
            > "$TMPDIR_WORK/conc_b.json" 2>/dev/null &
        CB=$!
        wait "$CA" 2>/dev/null || true
        wait "$CB" 2>/dev/null || true
        RESP="$(cat "$TMPDIR_WORK/conc_a.json" "$TMPDIR_WORK/conc_b.json" 2>/dev/null)"
        check_contains "js concurrent part.read over the heap: one refused" \
            "$RESP" 'larger than the heap limit together'
        # The refused read's buffer is handed back: a read still fits.
        RESP=$(curl --max-time 20 -sS -X POST "http://127.0.0.1:17813/read" \
            -F "small=<$TMPDIR_WORK/medium.txt" 2>/dev/null || true)
        check_contains "js part.read after the concurrent refusal: whole" \
            "$RESP" '"size":2097152'
    else
        fail "js small-heap server startup"
    fi
    stop_pid "$SERVER_PID"
    SERVER_PID=""
    if [ "$FAIL" -gt 0 ]; then
        echo "  --- small-heap server log (tail) ---"
        tail -n 30 "$TMPDIR_WORK/heap_server.log" 2>/dev/null || true
    fi
fi

# Audit 20: a JS multipart handler that reads its parts and then awaits a
# promise Hull does not drive was never answered: no op held the
# connection, no read was parked on it, and the multipart resume (unlike
# an async one) neither ended the request nor answered it. The client
# waited until it gave up, and the res stayed live for the handler to write
# into later. It is ended now, with a 500.
if [ "$RUNTIME" != "lua" ]; then
    echo ""
    echo "=== E2E multipart: js handler awaiting an undriven promise after the parts ==="
    cat > "$TMPDIR_WORK/gate_app.js" <<'EOF2'
import { app } from "hull:app";

app.manifest({
    name    : "mp-gate-js",
    version : "0.0.1",
    modules : ["hull/http-server@1"],
});

app.get("/health", async (req, res) => res.text("ok"));

app.post("/gate", async (req, res) => {
    for await (const part of req.multipart()) {
        await part.read();
    }
    await new Promise(() => {});   /* settled by nothing Hull drives */
    res.json({ ok: true });
}, { multipart: { maxPartSize: 1024 * 1024 } });
EOF2
    "$HULL" -p 17814 "$TMPDIR_WORK/gate_app.js" \
        >"$TMPDIR_WORK/gate_server.log" 2>&1 &
    SERVER_PID=$!
    if wait_for_server 17814; then
        CODE=$(curl --max-time 10 -sS -o /dev/null -w '%{http_code}' -X POST \
            "http://127.0.0.1:17814/gate" -F "a=hello" 2>/dev/null || echo "timeout")
        check_contains "js multipart then an undriven await: answered 500" "$CODE" "500"
        RESP=$(curl --max-time 5 -sS "http://127.0.0.1:17814/health" 2>/dev/null || true)
        check_contains "js multipart then an undriven await: server still serves" "$RESP" "ok"
    else
        fail "js multipart gate server startup"
    fi
    stop_pid "$SERVER_PID"
    SERVER_PID=""
fi

# ── Scenario 20b: no op starts while a read is parked (both runtimes) ──
# Some bindings run app code after their gate (an argument's toString or
# valueOf, an option getter). That code could park a multipart read, and the
# op made right after ran detached beside it: the request was never
# answered. Every op is now refused there, coded wait_refused, and the
# request is answered. The client sends the first part, then the rest only
# once the conversion's read has parked (the app counts parks, /parked), so
# that read really waits - no timing assumption.
if [ "$RUNTIME" != "lua" ]; then
    echo ""
    echo "=== E2E multipart: an op made while app code parked a read (js) ==="
    cat > "$TMPDIR_WORK/park_app.js" <<'EOF2'
import { app } from "hull:app";
import { db } from "hull:db";
import { worker } from "hull:worker";

app.manifest({ name: "mp-park-js", version: "0.0.1",
               modules: ["hull/http-server@1", "hull/db@1", "hull/worker@1"] });

app.get("/health", async (req, res) => res.text("ok"));
let parked = 0;
app.get("/parked", (req, res) => res.text(String(parked)));

const mp = { multipart: { maxPartSize: 1024 * 1024 } };
const parkAnd = (it, v) => { it.next().catch(() => {}); parked++; return v; };
const ops = {
    db:     (it) => db.default().async.query({ toString: () => parkAnd(it, "SELECT 1") }),
    sleep:  (it) => hull.sleep({ valueOf: () => parkAnd(it, 5) }),
    worker: (it) => worker.dispatch(() => 1, { get x() { return parkAnd(it, 1); } }),
};
for (const name of Object.keys(ops)) {
    app.post("/" + name, async (req, res) => {
        const it = req.multipart()[Symbol.asyncIterator]();
        await it.next();
        let out = "started";
        try { await ops[name](it); } catch (e) { out = String(e.code); }
        res.json({ op: name, out });
    }, mp);
}
EOF2
    PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
    "$HULL" -p "$PORT" -d :memory: "$TMPDIR_WORK/park_app.js" >"$TMPDIR_WORK/park_server.log" 2>&1 &
    SERVER_PID=$!
    if wait_for_server "$PORT"; then
        for op in db sleep worker; do
            OUT=$(python3 - "$PORT" "$op" <<'PY'
import socket, sys, time
port, op = int(sys.argv[1]), sys.argv[2]
A = b'--b\r\nContent-Disposition: form-data; name="a"\r\n\r\nAAA\r\n'
R = b'--b\r\nContent-Disposition: form-data; name="c"\r\n\r\nCCC\r\n--b--\r\n'
def parked():
    q = socket.create_connection(("127.0.0.1", port)); q.settimeout(5)
    q.sendall(b"GET /parked HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
    g = b""
    try:
        while True:
            x = q.recv(999)
            if not x: break
            g += x
    except OSError: pass
    q.close()
    try: return int(g.split(b"\r\n\r\n", 1)[1])
    except (IndexError, ValueError): return -1
n0 = parked()
c = socket.create_connection(("127.0.0.1", port)); c.settimeout(5)
c.sendall(b"POST /%s HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Type: multipart/form-data; boundary=b\r\nContent-Length: %d\r\n\r\n" % (op.encode(), len(A) + len(R)) + A)
end = time.monotonic() + 10
while parked() < n0 + 1 and time.monotonic() < end:   # the conversion's read parked
    time.sleep(0.01)
if parked() < n0 + 1:
    print("NOT-PARKED the conversion's read never parked")   # fails both checks below
    sys.exit(0)
try: c.sendall(R)
except OSError: pass
g = b""
try:
    while True:
        x = c.recv(9999)
        if not x: break
        g += x
except OSError as e: g += b" [" + type(e).__name__.encode() + b"]"
print(g.split(b"\r\n")[0].decode(), g.rsplit(b"\r\n\r\n", 1)[-1].decode())
PY
)
            check_contains "js $op made while a read is parked: answered" "$OUT" "HTTP/1.1 200"
            check_contains "js $op made while a read is parked: refused, coded" "$OUT" "wait_refused"
        done
        RESP=$(curl --max-time 5 -sS "http://127.0.0.1:$PORT/health" 2>/dev/null || true)
        check_contains "js op beside a parked read: server still serves" "$RESP" "ok"
    else
        fail "js park server startup"
    fi
    stop_pid "$SERVER_PID"
    SERVER_PID=""
fi

# ── Scenario 20c: a read the run left parked is dropped (F4) ──
# A handler that answers with a read still parked ends its run; the read is
# unregistered then (ResponseOwner.tla FrameEnd). Left registered, the next
# chunk of body resumed it and ran the app's code on a connection that was
# answering, or serving the next request.
if [ "$RUNTIME" != "lua" ]; then
    echo ""
    echo "=== E2E multipart: a read left parked when the handler answers (js) ==="
    cat > "$TMPDIR_WORK/left_app.js" <<'EOF2'
import { app } from "hull:app";
import { log } from "hull:log";
app.manifest({ name: "mp-left-js", version: "0.0.1", modules: ["hull/http-server@1", "hull/log@1"] });
app.get("/health", async (req, res) => res.text("ok"));
app.post("/left", async (req, res) => {
    const it = req.multipart()[Symbol.asyncIterator]();
    await it.next();
    it.next().then(() => log.info("LEFT-READ-RAN"), () => log.info("LEFT-READ-RAN"));
    res.json({ answered: true });
}, { multipart: { maxPartSize: 1024 * 1024 } });
EOF2
    PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
    "$HULL" -p "$PORT" "$TMPDIR_WORK/left_app.js" >"$TMPDIR_WORK/left_server.log" 2>&1 &
    SERVER_PID=$!
    if wait_for_server "$PORT"; then
        OUT=$(python3 - "$PORT" <<'PY'
import socket, sys, time
port = int(sys.argv[1])
A = b'--b\r\nContent-Disposition: form-data; name="a"\r\n\r\nAAA\r\n'
R = b'--b\r\nContent-Disposition: form-data; name="c"\r\n\r\nCCC\r\n--b--\r\n'
c = socket.create_connection(("127.0.0.1", port)); c.settimeout(5)
c.sendall(b"POST /left HTTP/1.1\r\nHost: x\r\nContent-Type: multipart/form-data; boundary=b\r\nContent-Length: %d\r\n\r\n" % (len(A) + len(R)) + A)
g = b""
while b"answered" not in g:
    x = c.recv(9999)
    if not x: break
    g += x
time.sleep(0.3)
try: c.sendall(R)
except OSError: pass
time.sleep(0.8)
print(g.split(b"\r\n")[0].decode())
PY
)
        check_contains "js left read: the handler's answer" "$OUT" "HTTP/1.1 200"
        if grep -q "LEFT-READ-RAN" "$TMPDIR_WORK/left_server.log"; then
            fail "js left read: no app code runs for it after the answer"
        else
            pass "js left read: no app code runs for it after the answer"
        fi
        RESP=$(curl --max-time 5 -sS "http://127.0.0.1:$PORT/health" 2>/dev/null || true)
        check_contains "js left read: server still serves" "$RESP" "ok"
    else
        fail "js left server startup"
    fi
    stop_pid "$SERVER_PID"
    SERVER_PID=""
fi

# ── Scenario 21: a size refusal skips its part, not the stream (#1014) ──
# A part.read() refused for size errored the whole JS stream: the handler
# had to answer with the rest of the body in flight, Keel's bounded drain
# (64 KiB / 500 ms) could not take it, the close reset the connection, and
# the client often lost the 413. Now only the part is refused: the iterator
# skips the rest of it, the next part reads whole, a second read() of the
# refused part raises, and a handler that answers after the loop always
# gets its answer through. Lua kept its stream, but held the partial
# accumulator until __gc and let a second read() return the part's tail.
mp_refusal_app() {
    if [ "$1" = "lua" ]; then
        cat <<'EOF2'
app.manifest({
    name    = "mp-refuse-lua",
    version = "0.0.1",
    modules = { "hull/http-server@1" },
})

app.get("/health", function(req, res) res:text("ok") end)

app.post("/refuse", function(req, res)
    local out = { refused = false }
    for part in req:multipart() do
        if part.name == "big" then
            local ok, err = pcall(part.read, part)
            if not ok then
                out.refused = true
                out.reason = tostring(err)
                local ok2, err2 = pcall(part.read, part)
                out.reread_refused = (not ok2) and tostring(err2):find("refused for size", 1, true) ~= nil
            end
        else
            out[part.name] = part:read()
        end
    end
    if out.refused then res:status(413) end
    res:json(out)
end, { multipart = { max_part_size = 64 * 1024 * 1024 } })
EOF2
    else
        cat <<'EOF2'
import { app } from "hull:app";

app.manifest({
    name    : "mp-refuse-js",
    version : "0.0.1",
    modules : ["hull/http-server@1"],
});

app.get("/health", async (req, res) => res.text("ok"));

app.post("/refuse", async (req, res) => {
    const out = { refused: false };
    for await (const part of req.multipart()) {
        if (part.name === "big") {
            try {
                await part.read();
            } catch (e) {
                out.refused = true;
                out.reason = String(e && e.message || e);
                try { await part.read(); out.reread_refused = false; }
                catch (e2) { out.reread_refused = String(e2.message).includes("refused for size"); }
            }
        } else {
            out[part.name] = (await part.read()).byteLength;
        }
    }
    if (out.refused) res.status(413);
    res.json(out);
}, { multipart: { maxPartSize: 64 * 1024 * 1024 } });
EOF2
    fi
}

head -c 12582912 /dev/zero | tr '\0' 'r' > "$TMPDIR_WORK/refuse_big.txt"
REFUSE_PORT=17815
for RT in lua js; do
    [ "$RUNTIME" != "all" ] && [ "$RUNTIME" != "$RT" ] && continue
    echo ""
    echo "=== E2E multipart: $RT size refusal skips its part (#1014) ==="
    mp_refusal_app "$RT" > "$TMPDIR_WORK/refuse_app.$RT"
    "$HULL" -m 8M -p "$REFUSE_PORT" "$TMPDIR_WORK/refuse_app.$RT" \
        >"$TMPDIR_WORK/refuse_server.log" 2>&1 &
    SERVER_PID=$!
    if wait_for_server "$REFUSE_PORT"; then
        # Repeated: the lost answer was a race (a few in 100 under load).
        LOST=0
        i=0
        while [ "$i" -lt 10 ]; do
            RESP=$(curl --max-time 30 -sS -w ' code=%{http_code}' -X POST \
                "http://127.0.0.1:$REFUSE_PORT/refuse" \
                -F "big=<$TMPDIR_WORK/refuse_big.txt" -F "after=tail-ok" \
                2>/dev/null || true)
            case "$RESP" in *'code=413'*) ;; *) LOST=$((LOST + 1)) ;; esac
            i=$((i + 1))
        done
        check_contains "$RT size refusal: answered 413 every time (lost $LOST/10)" \
            "lost=$LOST" "lost=0"
        check_contains "$RT size refusal: refused"          "$RESP" '"refused":true'
        if [ "$RT" = "js" ]; then
            check_contains "$RT size refusal: next part whole" "$RESP" '"after":7'
        else
            check_contains "$RT size refusal: next part whole" "$RESP" '"after":"tail-ok"'
        fi
        check_contains "$RT size refusal: re-read refused"  "$RESP" '"reread_refused":true'
        if [ "$RT" = "js" ]; then
            check_contains "$RT size refusal: reason" "$RESP" 'heap limit'
        else
            check_contains "$RT size refusal: reason" "$RESP" 'reading a part'
        fi
        RESP=$(curl --max-time 5 -sS "http://127.0.0.1:$REFUSE_PORT/health" 2>/dev/null || true)
        check_contains "$RT size refusal: server still serves" "$RESP" "ok"
    else
        fail "$RT size-refusal server startup"
    fi
    stop_pid "$SERVER_PID"
    SERVER_PID=""
    if [ "$FAIL" -gt 0 ]; then
        echo "  --- size-refusal server log (tail) ---"
        tail -n 20 "$TMPDIR_WORK/refuse_server.log" 2>/dev/null || true
    fi
done

# ── The raised server body limit stays off buffered routes ──────────
# Keel's server body limit bounds every route; Hull raises it at startup for
# a multipart route that needs more (kl_http_server_set_max_body_size). A
# buffered route must still stay under --body-max-size, a multipart route
# above it must take its upload, and an app cap with no ceiling must not lift
# the limit past HL_MULTIPART_SERVER_LIMIT_MAX (4 GiB).
RAISE_PORT=17835
head -c 500000 /dev/urandom > "$TMPDIR_WORK/raise_buf.bin"
head -c 3000000 /dev/urandom > "$TMPDIR_WORK/raise_up.bin"
for RT in lua js; do
    [ "$RUNTIME" != "all" ] && [ "$RUNTIME" != "$RT" ] && continue
    echo ""
    echo "=== E2E multipart: $RT raised body limit ==="
    if [ "$RT" = lua ]; then
        cat > "$TMPDIR_WORK/raise_app.lua" <<'EOF'
app.manifest({ modules = { "hull/http-server@1" } })
app.get("/health", function(req, res) res:text("ok") end)
app.post("/buf", function(req, res) res:text("len=" .. #(req.body or "")) end)
app.post("/up", function(req, res)
  local n = 0
  for part in req:multipart() do n = n + #part:read() end
  res:text("got " .. n)
end, { multipart = { max_total_size = 64 * 1048576, max_part_size = 32 * 1048576 } })
app.post("/huge", function(req, res) res:text("x") end,
  { multipart = { max_part_size = 1 << 62 } })
EOF
    else
        cat > "$TMPDIR_WORK/raise_app.js" <<'EOF'
import { app } from "hull:app";
app.manifest({ modules: ["hull/http-server@1"] });
app.get("/health", (req, res) => res.text("ok"));
app.post("/buf", (req, res) => res.text("len=" + (req.body ? req.body.length : 0)));
app.post("/up", async (req, res) => {
  let n = 0;
  for await (const part of req.multipart()) { n += (await part.read()).byteLength; }
  res.text("got " + n);
}, { multipart: { maxTotalSize: 64 * 1048576, maxPartSize: 32 * 1048576 } });
app.post("/huge", (req, res) => res.text("x"), { multipart: { maxPartSize: 2 ** 52 } });
EOF
    fi
    "$HULL" -p "$RAISE_PORT" --body-max-size 64K "$TMPDIR_WORK/raise_app.$RT" \
        >"$TMPDIR_WORK/raise_server.log" 2>&1 &
    SERVER_PID=$!
    if wait_for_server "$RAISE_PORT"; then
        CODE=$(curl --max-time 10 -sS -o /dev/null -w '%{http_code}' -X POST \
            --data-binary @"$TMPDIR_WORK/raise_buf.bin" \
            "http://127.0.0.1:$RAISE_PORT/buf" 2>/dev/null || true)
        check_contains "$RT raised limit: buffered route over --body-max-size refused" \
            "code=$CODE" "code=413"
        RESP=$(curl --max-time 30 -sS -X POST -F "f=@$TMPDIR_WORK/raise_up.bin" \
            "http://127.0.0.1:$RAISE_PORT/up" 2>/dev/null || true)
        check_contains "$RT raised limit: multipart route takes its upload" \
            "$RESP" "got 3000000"
        check_contains "$RT raised limit: raise capped at 4 GiB" \
            "$(cat "$TMPDIR_WORK/raise_server.log")" "raised to 4294967296"
    else
        fail "$RT raised-limit server startup"
        tail -n 20 "$TMPDIR_WORK/raise_server.log" 2>/dev/null || true
    fi
    stop_pid "$SERVER_PID"
    SERVER_PID=""
done

# ── Summary ──────────────────────────────────────────────────────────

TOTAL=$((PASS + FAIL))
echo ""
if [ "$FAIL" -eq 0 ]; then
    echo "$PASS/$TOTAL e2e multipart tests passed"
else
    echo "$FAIL/$TOTAL e2e multipart tests FAILED"
    exit 1
fi
