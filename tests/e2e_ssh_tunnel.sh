#!/bin/sh
# E2E for hull/ssh over a WebSocket tunnel.
#
# The unit suites drive ssh.connect against a FAKE relay, which proves the
# composition and the exact upgrade bytes but never opens a socket. This puts
# real sockets, real RFC 6455 framing and a real SSH server underneath it.
#
# Two parts, because one of them needs a peer not every host has:
#
#   THE SEAM (always runs). A Python WebSocket-to-TCP relay
#   (tests/fixtures/ws_tcp_shim.py) in front of a trivial TCP listener.
#   Checks that the upgrade happens over a real socket, the caller's headers
#   arrive verbatim, an Access-style 403 is reported as upgrade_refused
#   rather than a manifest denial, and BOTH manifest grants bite.
#
#   THE LIVE SESSION (runs when sshd is available). The same relay in front
#   of an actual OpenSSH sshd: full curve25519 / ed25519 / aes256-gcm
#   handshake, publickey auth, exec, exit status - every byte through the
#   tunnel.
#
# The live session is what proves the feature. The seam checks are what still
# run on a host without sshd, and they are not a consolation prize: the
# tunnel seam is where the bugs are, and they test it directly.
#
# A THIRD part runs when openssl is present: the same relay behind TLS, with
# a private CA, which is what a real tunnel actually is. It checks the rung
# that matters most - that the DEFAULT refuses a certificate it has no reason
# to trust - and then that --ca-bundle makes it trust that one and only that
# one.
#
# Usage: sh tests/e2e_ssh_tunnel.sh
#        HULL_E2E_REQUIRE_SSHD=1 sh tests/e2e_ssh_tunnel.sh
#
# The live session SKIPS when sshd is absent, which is right on a developer
# laptop and wrong in CI: a job that installs openssh-server and then quietly
# tests nothing is worse than a red one. HULL_E2E_REQUIRE_SSHD=1 turns that
# skip into a failure, and ci.yml sets it. Same reasoning as the
# EMBED_PLATFORM check in e2e-htmx-playwright-build.
#
# Requires: build/hull, python3, ssh-keygen. The TLS part also needs openssl,
# and the live session an sshd. ssh-keygen is required throughout rather than
# only for the live half because ssh.connect parses the key BEFORE it dials -
# correctly, a bad key should not cost a connection - so even the seam checks
# need a real one. It ships with openssh-client, which the live half's sshd does not.
# SPDX-License-Identifier: AGPL-3.0-or-later

set -e

# Both runtimes. The suite runs once per runtime (HULL_E2E_RUNTIME=lua|js picks
# one): the JS app is the twin of the Lua one, through hull:ssh, and every
# assertion is the same, so the two clients are held to one behaviour.
RT="${HULL_E2E_RUNTIME:-}"
if [ -z "$RT" ]; then
    _rc=0
    HULL_E2E_RUNTIME=lua sh "$0" "$@" || _rc=1
    HULL_E2E_RUNTIME=js sh "$0" "$@" || _rc=1
    exit $_rc
fi
case "$RT" in
    lua) EXT=lua; FALLBACK_WANT=2 ;;   # stats().auth_key is 1-based in Lua
    js)  EXT=js;  FALLBACK_WANT=1 ;;   # and authKey 0-based in JS
    *)   echo "e2e_ssh_tunnel: HULL_E2E_RUNTIME must be lua or js"; exit 1 ;;
esac

SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
HULL="$SRCDIR/build/hull"
SHIM="$SRCDIR/tests/fixtures/ws_tcp_shim.py"
PASS=0
FAIL=0
WORK=""
SHIM_PID=""
PEER_PID=""
SSHD_PID=""

if [ ! -x "$HULL" ]; then
    echo "e2e_ssh_tunnel: hull binary not found at $HULL - run 'make' first"
    exit 1
fi
if ! command -v python3 >/dev/null 2>&1; then
    echo "e2e_ssh_tunnel: python3 required"
    exit 1
fi
if ! command -v ssh-keygen >/dev/null 2>&1; then
    echo "e2e_ssh_tunnel: ssh-keygen required (openssh-client)"
    exit 1
fi

pass() { echo "  PASS: [$RT] $1"; PASS=$((PASS + 1)); }
fail() { echo "  FAIL: [$RT] $1${2:+ - got: $2}"; FAIL=$((FAIL + 1)); }

cleanup() {
    [ -n "$SHIM_PID" ] && kill "$SHIM_PID" 2>/dev/null || true
    [ -n "$PEER_PID" ] && kill "$PEER_PID" 2>/dev/null || true
    [ -n "$SSHD_PID" ] && kill "$SSHD_PID" 2>/dev/null || true
    [ -n "$WORK" ] && rm -rf "$WORK" || true
}
trap cleanup EXIT INT TERM

WORK=$(mktemp -d 2>/dev/null || mktemp -d -t hullssh)

# ONE ed25519 client key for the whole run. ssh.connect parses the key before
# it dials, so every app dir needs a real one - a placeholder fails at
# privatekey.load and never reaches the tunnel the test is about.
ssh-keygen -q -t ed25519 -N '' -f "$WORK/client_key" </dev/null
chmod 600 "$WORK/client_key"
# A key sshd does not know: offered first, to prove the next key is tried.
ssh-keygen -q -t ed25519 -N '' -f "$WORK/decoy_key" </dev/null
chmod 600 "$WORK/decoy_key"

# Assert on a KEY=VALUE line the app printed. Unique variable names: POSIX sh
# has no locals, so a name reused here would clobber the caller's.
assert_line() {
    a_out="$1"; a_key="$2"; a_want="$3"; a_lbl="$4"
    # A Lua print is a log record ("HH:MM:SS INFO  [app] k=v", audit 29).
    a_got=$(printf '%s\n' "$a_out" | sed -n "s/^\\(.*\\[app\\] \\)\\{0,1\\}${a_key}=\\(.*\\)$/\\2/p" | head -1)
    if [ "$a_got" = "$a_want" ]; then pass "$a_lbl"
    else fail "$a_lbl" "${a_key}=${a_got:-<missing>} (wanted $a_want)"
    fi
}

assert_contains() {
    case "$2" in
        *"$3"*) pass "$1" ;;
        *)      fail "$1" "$(printf '%s' "$2" | head -c 160)" ;;
    esac
}

# Ports without the free-port race (tests/lib/hull_port.sh): the listeners
# written here bind port 0 and report the port they got; sshd, which takes a
# fixed one, is started again on a fresh port if its bind fails.
. "$(dirname "$0")/lib/hull_port.sh"

wait_for_file() {
    _i=0
    while [ ! -f "$1" ]; do
        _i=$((_i + 1))
        [ "$_i" -gt 100 ] && return 1
        sleep 0.1 2>/dev/null || sleep 1
    done
    return 0
}

start_shim() {
    # $1 = target port, rest = extra args. Listens on a port the kernel picks
    # and sets SHIM_PORT to it, so no other process can take it first.
    s_target="$1"; shift
    rm -f "$WORK/shim-ready" "$WORK/headers.txt"
    python3 "$SHIM" --listen 0 \
        --target-host 127.0.0.1 --target-port "$s_target" \
        --headers-out "$WORK/headers.txt" \
        --ready-file "$WORK/shim-ready" "$@" 2>"$WORK/shim.log" &
    SHIM_PID=$!
    SHIM_PORT=$(hull_port_ready_file "$WORK/shim-ready") ||
        { echo "shim did not start"; cat "$WORK/shim.log"; exit 1; }
}

stop_shim() {
    [ -n "$SHIM_PID" ] && kill "$SHIM_PID" 2>/dev/null || true
    SHIM_PID=""
}

# Write app.lua (write_app_lua; write_app_js below is its twin). Ports must be literals: the manifest takes integers, and a
# "$VAR" env ref is only allowed for hosts. So the app is generated per run
# with the ports the kernel just handed us - which also lets the deny cases
# use a deliberately wrong grant.
#
# $1 app dir  $2 ssh host  $3 ssh port  $4 relay host  $5 relay port
# $6 grant-hosts  $7 grant-ports  $8 tunnel-hosts  $9 tunnel-ports
write_app_lua() {
    mkdir -p "$1"
    cp "${CLIENT_KEY:-$WORK/client_key}" "$1/client_key"   # CLIENT_KEY: another key type
    cp "$WORK/decoy_key" "$1/decoy_key"
    chmod 600 "$1/client_key" "$1/decoy_key"
    cat > "$1/app.lua" <<LUA
app.manifest({
    modules = { "hull/ssh@1", "hull/fs@1", "hull/time@1" },
    fs = { read = { "client_key", "decoy_key" } },
    ssh = {
        connect = { hosts = { $6 }, ports = { $7 }, users = { "$SSH_LOGIN" } },
        tunnel  = { hosts = { $8 }, ports = { $9 } },
    },
})

local ssh = require("hull.ssh")
local fs  = require("hull.fs")

local TUNNEL = {
    host = "$4",
    port = $5,
    tls  = false,             -- see the header of tests/e2e_ssh_tunnel.sh
    headers = {
        "Cf-Access-Client-Id: e2e.access",
        "Cf-Access-Client-Secret: e2e-secret",
        "Cf-Access-Jump-Destination: $2:$3",
    },
}

app.main(function()
    local key = fs.read("client_key")
    local trust = ssh.memory_store()

    -- First connect: the host key is unknown, and hull/ssh refuses rather
    -- than deciding for us. The reason carries the blob, so accepting it is
    -- an explicit act and the reconnect is a second real tunnel.
    local conn, err = ssh.connect{
        host = "$2", port = $3, user = "$SSH_LOGIN",
        key = key, trust = trust, tunnel = TUNNEL,
    }
    if not conn then
        print("first_code=" .. tostring(err.code))
        if err.code ~= "host_unknown" then
            print("detail=" .. tostring(err.detail or err.status))
            return 1
        end
        print("fingerprint_shape=" .. tostring(err.fingerprint:match("^SHA256:") ~= nil))
        ssh.accept_host(trust, "$2", err.key_blob, $3)   -- keyed by host AND port
        conn, err = ssh.connect{
            host = "$2", port = $3, user = "$SSH_LOGIN",
            key = key, trust = trust, tunnel = TUNNEL,
        }
    end
    if not conn then
        print("second_code=" .. tostring(err.code))
        print("detail=" .. tostring(err.detail or err.status))
        return 1
    end
    print("connected=yes")
    print("negotiated_kex=" .. tostring(conn:negotiated().kex))
    print("negotiated_cipher=" .. tostring(conn:negotiated().cipher_c2s))
    print("negotiated_hostkey=" .. tostring(conn:negotiated().host_key))

    local r = conn:exec("echo hull-tunnel-ok")
    print("exec_status=" .. tostring(r.status))
    print("exec_stdout=" .. tostring((r.stdout or ""):gsub("%s+$", "")))

    -- A non-zero remote exit is a SUCCESSFUL call with a non-zero status,
    -- not an error. Worth asserting through a tunnel too: a relay that ate
    -- the exit-status message would look like success.
    local r2 = conn:exec("exit 3")
    print("exit3_status=" .. tostring(r2.status))

    -- One transport, one host key (platform gap 4): a pending trust takes
    -- the key this connection presents, exposes it with the session id, and
    -- accept_host then records it in a real store.
    local pending = ssh.pending_trust()
    local pconn, perr = ssh.connect{
        host = "$2", port = $3, user = "$SSH_LOGIN",
        key = key, trust = pending, tunnel = TUNNEL,
    }
    print("pending_connected=" .. tostring(pconn ~= nil) .. (pconn and "" or (":" .. tostring(perr.code))))
    if pconn then
        local hk = pconn:host_key()
        print("pending_trust_pending=" .. tostring(pconn:trust_pending()))
        print("pending_key_same=" .. tostring(hk.blob == conn:host_key().blob))
        print("pending_key_type=" .. tostring(hk.type) .. "/" .. tostring(hk.algorithm))
        print("pending_fingerprint_same=" .. tostring(hk.fingerprint == pconn:fingerprint()))
        print("pending_session_id_len=" .. tostring(#pconn:session_id()))
        print("pending_session_id_distinct=" .. tostring(pconn:session_id() ~= conn:session_id()))
        local fresh = ssh.memory_store()
        local aok = pconn:accept_host(fresh)
        local _, aerr = pconn:accept_host(fresh)
        print("pending_accept=" .. tostring(aok) .. "/" .. tostring(aerr and aerr.code))
        local _, nerr = pconn:accept_host(pending)
        print("pending_not_a_store=" .. tostring(nerr and nerr.code))
        local _, uerr = ssh.connect{
            host = "$2", port = $3, user = "$SSH_LOGIN",
            key = key, trust = pending, tunnel = TUNNEL,
        }
        print("pending_reuse=" .. tostring(uerr and uerr.code))
        pconn:close()
    end

    -- The rest of what hull/ssh does, against a real sshd. Run once (the first
    -- session), not for every key type below: it moves a few megabytes.
    if "${FULL_INTEROP:-0}" == "1" then
        -- Fan-out from app.main: four connections, each running a 1 s
        -- command, through hull.map. Run in turn this takes 4 s or more;
        -- concurrently, about one command's time plus the connects.
        local time = require("hull.time")
        local t0 = time.now_ms()
        local outs = hull.map({ 1, 2, 3, 4 }, function(i)
            local c = assert(ssh.connect{
                host = "$2", port = $3, user = "$SSH_LOGIN",
                key = key, trust = trust, tunnel = TUNNEL,
            })
            local r = c:exec("sleep 1; echo fan-" .. i)
            c:close()
            return (r.stdout:gsub("%s+$", ""))
        end, { limit = 4 })
        local took = time.now_ms() - t0
        print("fanout_outputs=" .. table.concat(outs, ","))
        print("fanout_concurrent=" .. tostring(took < 3000) .. ":" .. took .. "ms")

        -- Several keys: the one sshd does not know is refused, the next is
        -- offered on the same connection, and the handle says which won.
        local decoy = fs.read("decoy_key")
        local ck, ce = ssh.connect{
            host = "$2", port = $3, user = "$SSH_LOGIN",
            keys = { decoy, key }, trust = trust, tunnel = TUNNEL,
        }
        print("fallback_key=" .. tostring(ck and ck:stats().auth_key
                                           or ("error:" .. tostring(ce and ce.code))))
        if ck then ck:close() end
        local _, de = ssh.connect{
            host = "$2", port = $3, user = "$SSH_LOGIN",
            keys = { decoy }, trust = trust, tunnel = TUNNEL,
        }
        print("decoy_only_code=" .. tostring(de and de.code))

        -- chacha20-poly1305, forced by offering nothing else. It needs strict
        -- KEX (Terrapin), so the offer carries our marker; sshd has offered
        -- the server side since 9.6. 2 MB of output crosses sshd's 1M
        -- RekeyLimit, so a rekey runs under chacha too.
        local cc, cce = ssh.connect{
            host = "$2", port = $3, user = "$SSH_LOGIN",
            key = key, trust = trust, tunnel = TUNNEL,
            offer = {
                kex = { "curve25519-sha256", "kex-strict-c-v00@openssh.com" },
                host_key = { "ssh-ed25519", "ecdsa-sha2-nistp256", "ecdsa-sha2-nistp384",
                             "rsa-sha2-512", "rsa-sha2-256" },
                cipher = { "chacha20-poly1305@openssh.com" },
                mac = { "hmac-sha2-256" },
                compression = { "none" },
            },
        }
        if cc then
            print("chacha_cipher=" .. tostring(cc:negotiated().cipher_c2s))
            local got = 0
            local rc = cc:exec("head -c 2000000 /dev/zero",
                               { on_stdout = function(c) got = got + #c end })
            print("chacha_bytes=" .. tostring(rc and got))
            print("chacha_rekeyed=" .. tostring(cc:stats().rekeys >= 1))
            -- Streamed stdin under chacha: the writer's between-writes check
            -- has to size frames whose length is encrypted.
            local left, back = 16, 0
            local rs2 = cc:exec("cat", {
                stdin = function()
                    if left == 0 then return nil end
                    left = left - 1
                    return string.rep("c", 65536)
                end,
                on_stdout = function(c) back = back + #c end,
                timeout_ms = 60000,
            })
            print("chacha_stdin=" .. tostring(rs2 and back))
            cc:close()
        else
            print("chacha_cipher=error:" .. tostring(cce and cce.code)
                  .. ":" .. tostring(cce and cce.detail))
        end
        -- stdin reaches the command, and EOF ends it
        local rs = conn:exec("cat", { stdin = "hull-stdin-ok" })
        print("stdin_echo=" .. tostring(rs and rs.stdout))

        -- Streamed stdin, both directions at once: 5 MB fed through cat
        -- from a source while its output streams back. A client that only
        -- wrote until done before reading would wedge here on full buffers.
        local block, left = string.rep("s", 64 * 1024), 80
        local back = 0
        local rstream, estream = conn:exec("cat", {
            stdin = function()
                if left == 0 then return nil end
                left = left - 1
                return block
            end,
            on_stdout = function(c) back = back + #c end,
            timeout_ms = 60000,
        })
        print("stdin_streamed=" .. tostring(rstream and back
                                            or ("error:" .. tostring(estream and estream.code))))

        -- Streamed output, long enough that sshd (RekeyLimit 1M in its
        -- config) starts a key exchange in the middle of it: the transport
        -- absorbs the server's KEXINIT and the stream carries on.
        local got, chunks = 0, 0
        local rb = conn:exec("head -c 3000000 /dev/zero", {
            on_stdout = function(c) got = got + #c; chunks = chunks + 1 end,
        })
        print("streamed_bytes=" .. tostring(got))
        print("streamed_in_chunks=" .. tostring(chunks > 1))
        print("streamed_buffered=" .. tostring(rb and #rb.stdout))
        print("server_rekeyed=" .. tostring(conn:stats().rekeys >= 1))

        -- The output cap refuses rather than truncating
        local _, em = conn:exec("head -c 100000 /dev/zero", { max_output = 1000 })
        print("max_output_code=" .. tostring(em and em.code))

        -- A key exchange this side asks for, then the session still works
        local before = conn:stats().rekeys
        print("client_rekey=" .. tostring(conn:rekey()))
        print("rekey_counted=" .. tostring(conn:stats().rekeys == before + 1))
        local ra = conn:exec("echo after-rekey")
        print("after_rekey=" .. tostring((ra.stdout or ""):gsub("%s+$", "")))

        -- SFTP: the subsystem the config enables, used for real
        local f, fe = conn:sftp()
        if not f then
            print("sftp_open=" .. tostring(fe and fe.code))
        else
            local data = string.rep("hull-sftp ", 20000)      -- 200 KB, several windows
            local name = "hull_e2e_sftp.txt"
            print("sftp_write=" .. tostring(f:write(name, data)))
            print("sftp_read_back=" .. tostring(f:read(name) == data))
            local a = f:stat(name)
            print("sftp_size=" .. tostring(a and a.size))
            local found = false
            for _, e in ipairs(f:list(".") or {}) do
                if e.filename == name then found = true end
            end
            print("sftp_listed=" .. tostring(found))
            print("sftp_remove=" .. tostring(f:remove(name)))
            local _, gone = f:stat(name)
            print("sftp_gone=" .. tostring(gone and gone.code))
            f:close()
            -- exec still works after an sftp session on the same connection
            local rx = conn:exec("echo after-sftp")
            print("after_sftp=" .. tostring((rx.stdout or ""):gsub("%s+$", "")))
        end

        -- The direct path: the same host, dialled without the relay
        local d, de = ssh.connect{
            host = "$2", port = $3, user = "$SSH_LOGIN", key = key, trust = trust,
        }
        if d then
            local rd = d:exec("echo hull-direct-ok")
            print("direct=" .. tostring((rd.stdout or ""):gsub("%s+$", "")))
            d:close()
        else
            print("direct=" .. tostring(de and de.code) .. " " .. tostring(de and de.detail))
        end
    end

    conn:close()
    print("done=yes")
    return 0
end)
LUA
}

# The JS twin of write_app_lua: the same calls through hull:ssh, printing the
# same KEY=VALUE lines. Failures come back as rejections carrying `.code`
# (Lua's nil, { code }), and stats().authKey is 0-based (Lua: 1-based).
write_app_js() {
    mkdir -p "$1"
    cp "${CLIENT_KEY:-$WORK/client_key}" "$1/client_key"
    cp "$WORK/decoy_key" "$1/decoy_key"
    chmod 600 "$1/client_key" "$1/decoy_key"
    cat > "$1/app.js" <<JS
import { app } from "hull:app";
import { ssh } from "hull:ssh";
import { fs } from "hull:fs";
import { time } from "hull:time";

app.manifest({
    modules: ["hull/ssh@1", "hull/fs@1", "hull/time@1"],
    fs: { read: ["client_key", "decoy_key"] },
    ssh: {
        connect: { hosts: [ $6 ], ports: [ $7 ], users: ["$SSH_LOGIN"] },
        tunnel:  { hosts: [ $8 ], ports: [ $9 ] },
    },
});

const TUNNEL = {
    host: "$4",
    port: $5,
    tls: false,               // see the header of tests/e2e_ssh_tunnel.sh
    headers: [
        "Cf-Access-Client-Id: e2e.access",
        "Cf-Access-Client-Secret: e2e-secret",
        "Cf-Access-Jump-Destination: $2:$3",
    ],
};

// A failed call is a rejection carrying the code; this gives back
// [value, error] like Lua's (value | nil, err).
async function attempt(p) {
    try { return [await p, null]; } catch (e) { return [null, e]; }
}
const trimEnd = (s) => String(s === null || s === undefined ? "" : s).replace(/\s+$/, "");

app.main(async () => {
    const key = fs.read("client_key");
    const trust = ssh.memoryStore();

    let [conn, err] = await attempt(ssh.connect({
        host: "$2", port: $3, user: "$SSH_LOGIN",
        key, trust, tunnel: TUNNEL,
    }));
    if (!conn) {
        console.log("first_code=" + String(err && err.code));
        if (!err || err.code !== "host_unknown") {
            console.log("detail=" + String(err && (err.detail || err.status || err.message)));
            return 1;
        }
        console.log("fingerprint_shape=" + String(/^SHA256:/.test(err.fingerprint)));
        await ssh.acceptHost(trust, "$2", err.keyBlob, $3);   // keyed by host AND port
        [conn, err] = await attempt(ssh.connect({
            host: "$2", port: $3, user: "$SSH_LOGIN",
            key, trust, tunnel: TUNNEL,
        }));
    }
    if (!conn) {
        console.log("second_code=" + String(err && err.code));
        console.log("detail=" + String(err && (err.detail || err.status || err.message)));
        return 1;
    }
    console.log("connected=yes");
    console.log("negotiated_kex=" + String(conn.negotiated().kex));
    console.log("negotiated_cipher=" + String(conn.negotiated().cipherC2s));
    console.log("negotiated_hostkey=" + String(conn.negotiated().hostKey));

    const r = await conn.exec("echo hull-tunnel-ok");
    console.log("exec_status=" + String(r.status));
    console.log("exec_stdout=" + trimEnd(r.stdout));

    const r2 = await conn.exec("exit 3");
    console.log("exit3_status=" + String(r2.status));

    // One transport, one host key (platform gap 4) - the Lua leg's twin.
    const pending = ssh.pendingTrust();
    const [pconn, perr] = await attempt(ssh.connect({
        host: "$2", port: $3, user: "$SSH_LOGIN",
        key, trust: pending, tunnel: TUNNEL,
    }));
    console.log("pending_connected=" + String(pconn !== null) + (pconn ? "" : ":" + String(perr && perr.code)));
    if (pconn) {
        const hk = pconn.hostKey();
        console.log("pending_trust_pending=" + String(pconn.trustPending()));
        console.log("pending_key_same=" + String(hk.blob === conn.hostKey().blob));
        console.log("pending_key_type=" + String(hk.type) + "/" + String(hk.algorithm));
        console.log("pending_fingerprint_same=" + String(hk.fingerprint === pconn.fingerprint()));
        console.log("pending_session_id_len=" + String(pconn.sessionId().length));
        console.log("pending_session_id_distinct=" + String(pconn.sessionId() !== conn.sessionId()));
        const fresh = ssh.memoryStore();
        const [aok] = await attempt(pconn.acceptHost(fresh));
        const [, aerr] = await attempt(pconn.acceptHost(fresh));
        console.log("pending_accept=" + String(aok) + "/" + String(aerr && aerr.code));
        const [, nerr] = await attempt(pconn.acceptHost(pending));
        console.log("pending_not_a_store=" + String(nerr && nerr.code));
        const [, uerr] = await attempt(ssh.connect({
            host: "$2", port: $3, user: "$SSH_LOGIN",
            key, trust: pending, tunnel: TUNNEL,
        }));
        console.log("pending_reuse=" + String(uerr && uerr.code));
        pconn.close();
    }

    if ("${FULL_INTEROP:-0}" === "1") {
        const t0 = time.nowMs();
        const outs = await hull.map([1, 2, 3, 4], async (i) => {
            const c = await ssh.connect({
                host: "$2", port: $3, user: "$SSH_LOGIN",
                key, trust, tunnel: TUNNEL,
            });
            const rr = await c.exec("sleep 1; echo fan-" + i);
            c.close();
            return trimEnd(rr.stdout);
        }, { limit: 4 });
        const took = time.nowMs() - t0;
        console.log("fanout_outputs=" + outs.join(","));
        console.log("fanout_concurrent=" + String(took < 3000) + ":" + took + "ms");

        const decoy = fs.read("decoy_key");
        const [ck, ce] = await attempt(ssh.connect({
            host: "$2", port: $3, user: "$SSH_LOGIN",
            keys: [decoy, key], trust, tunnel: TUNNEL,
        }));
        console.log("fallback_key=" + (ck ? String(ck.stats().authKey)
                                          : "error:" + String(ce && ce.code)));
        if (ck) ck.close();
        const [, de] = await attempt(ssh.connect({
            host: "$2", port: $3, user: "$SSH_LOGIN",
            keys: [decoy], trust, tunnel: TUNNEL,
        }));
        console.log("decoy_only_code=" + String(de && de.code));

        const [cc, cce] = await attempt(ssh.connect({
            host: "$2", port: $3, user: "$SSH_LOGIN",
            key, trust, tunnel: TUNNEL,
            offer: {
                kex: ["curve25519-sha256", "kex-strict-c-v00@openssh.com"],
                hostKey: ["ssh-ed25519", "ecdsa-sha2-nistp256", "ecdsa-sha2-nistp384",
                          "rsa-sha2-512", "rsa-sha2-256"],
                cipher: ["chacha20-poly1305@openssh.com"],
                mac: ["hmac-sha2-256"],
                compression: ["none"],
            },
        }));
        if (cc) {
            console.log("chacha_cipher=" + String(cc.negotiated().cipherC2s));
            let got = 0;
            const [rc] = await attempt(cc.exec("head -c 2000000 /dev/zero",
                                       { onStdout: (c) => { got += c.length; } }));
            console.log("chacha_bytes=" + String(rc ? got : rc));
            console.log("chacha_rekeyed=" + String(cc.stats().rekeys >= 1));
            let left = 16, back = 0;
            const [rs2] = await attempt(cc.exec("cat", {
                stdin: () => {
                    if (left === 0) return null;
                    left--;
                    return "c".repeat(65536);
                },
                onStdout: (c) => { back += c.length; },
                timeoutMs: 60000,
            }));
            console.log("chacha_stdin=" + String(rs2 ? back : rs2));
            cc.close();
        } else {
            console.log("chacha_cipher=error:" + String(cce && cce.code)
                        + ":" + String(cce && cce.detail));
        }
        const [rs] = await attempt(conn.exec("cat", { stdin: "hull-stdin-ok" }));
        console.log("stdin_echo=" + String(rs && rs.stdout));

        const block = "s".repeat(64 * 1024);
        let left2 = 80, back2 = 0;
        const [rstream, estream] = await attempt(conn.exec("cat", {
            stdin: () => {
                if (left2 === 0) return null;
                left2--;
                return block;
            },
            onStdout: (c) => { back2 += c.length; },
            timeoutMs: 60000,
        }));
        console.log("stdin_streamed=" + (rstream ? String(back2)
                                         : "error:" + String(estream && estream.code)));

        let got2 = 0, chunks = 0;
        const rb = await conn.exec("head -c 3000000 /dev/zero", {
            onStdout: (c) => { got2 += c.length; chunks++; },
        });
        console.log("streamed_bytes=" + String(got2));
        console.log("streamed_in_chunks=" + String(chunks > 1));
        console.log("streamed_buffered=" + String(rb && rb.stdout.length));
        console.log("server_rekeyed=" + String(conn.stats().rekeys >= 1));

        const [, em] = await attempt(conn.exec("head -c 100000 /dev/zero", { maxOutput: 1000 }));
        console.log("max_output_code=" + String(em && em.code));

        const before = conn.stats().rekeys;
        console.log("client_rekey=" + String(await conn.rekey()));
        console.log("rekey_counted=" + String(conn.stats().rekeys === before + 1));
        const ra = await conn.exec("echo after-rekey");
        console.log("after_rekey=" + trimEnd(ra.stdout));

        const [f, fe] = await attempt(conn.sftp());
        if (!f) {
            console.log("sftp_open=" + String(fe && fe.code));
        } else {
            const data = "hull-sftp ".repeat(20000);      // 200 KB, several windows
            const name = "hull_e2e_sftp.txt";
            console.log("sftp_write=" + String(await f.write(name, data)));
            console.log("sftp_read_back=" + String((await f.read(name)) === data));
            const a = await f.stat(name);
            console.log("sftp_size=" + String(a && a.size));
            let found = false;
            for (const e of (await f.list(".")).entries) {
                if (e.filename === name) found = true;
            }
            console.log("sftp_listed=" + String(found));
            console.log("sftp_remove=" + String(await f.remove(name)));
            const [, gone] = await attempt(f.stat(name));
            console.log("sftp_gone=" + String(gone && gone.code));
            await f.close();
            const rx = await conn.exec("echo after-sftp");
            console.log("after_sftp=" + trimEnd(rx.stdout));
        }

        const [d, dde] = await attempt(ssh.connect({
            host: "$2", port: $3, user: "$SSH_LOGIN", key, trust,
        }));
        if (d) {
            const rd = await d.exec("echo hull-direct-ok");
            console.log("direct=" + trimEnd(rd.stdout));
            d.close();
        } else {
            console.log("direct=" + String(dde && dde.code) + " " + String(dde && dde.detail));
        }
    }

    conn.close();
    console.log("done=yes");
    return 0;
});
JS
}

write_app() {
    if [ "$RT" = "js" ]; then write_app_js "$@"; else write_app_lua "$@"; fi
}

# Every case talks to a loopback peer, so a run that has not finished within
# the cap below is not slow, it is stuck. Bounded here rather than left to the caller's
# budget: a suite that HANGS spends a CI job's whole allowance and reports
# nothing, where one that fails prints which assertion never arrived.
#
# It is not hypothetical. On a cosmo APE on Windows the outbound connect
# never completes (docs/windows_e2e_status.md), and without this the suite
# sat there until the runner killed it.
#
# Arguments after the directory are passed to hull BEFORE the app path, which
# is where its own flags go. That is the only reason this takes them: the TLS
# section needs --ca-bundle / --no-ca-bundle, and spelling those invocations
# out separately meant a second copy of the timeout guard above - which is
# what was missed, so macOS (no GNU coreutils, hence no `timeout`) failed
# three TLS assertions with "timeout: command not found" while Linux passed.
#
# The cap is a hang guard, not a performance bound: on a Windows runner it is
# 60 s. There the live session's app (several MB through the tunnel, pipe
# reads polled at the host's ~15.6 ms timer quantum) needs ~13.5 s on a fast
# runner and crossed 20 s on runners ~1.5x slower, on every revision tried -
# a functional test must not be a hardware benchmark. Each app's wall time is
# printed (a "timing:" line, asserting nothing) so a slowdown stays visible.
case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*) APP_CAP_S=60 ;;
    *)                    APP_CAP_S=20 ;;
esac
now_ms() { python3 -c 'import time; print(int(time.time() * 1000))'; }
run_app() {
    r_dir="$1"; shift
    _t0=$(now_ms)
    if command -v timeout >/dev/null 2>&1; then
        (cd "$r_dir" && timeout "$APP_CAP_S" "$HULL" --no-sandbox "$@" "app.$EXT" 2>&1) || true
    else
        (cd "$r_dir" && "$HULL" --no-sandbox "$@" "app.$EXT" 2>&1) || true
    fi
    # To stderr: the caller captures stdout as the app's output.
    echo "  timing: $(basename "$r_dir") $(( $(now_ms) - _t0 )) ms (cap ${APP_CAP_S} s)" >&2
}

echo "e2e_ssh_tunnel: hull/ssh through a WebSocket relay ($RT)"

# ── The seam: tunnel plumbing, no SSH server needed ─────────────────────
echo
echo "The tunnel seam (real socket, real frames)"

SSH_LOGIN="${USER:-$(id -un 2>/dev/null || echo tester)}"

# A TCP peer that says something SSH-shaped and then nothing. Enough to prove
# bytes crossed the tunnel in both directions and reached the SSH transport;
# the handshake then fails, which the live session below does properly.
python3 -c "
import os, socket
srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(('127.0.0.1', 0)); srv.listen(4)
open('$WORK/peer-ready.tmp', 'w').write('%d\\n' % srv.getsockname()[1])
os.replace('$WORK/peer-ready.tmp', '$WORK/peer-ready')
while True:
    c, _ = srv.accept()
    try:
        c.sendall(b'SSH-2.0-E2EFake\r\n')
        c.recv(65536)
    except OSError:
        pass
    finally:
        c.close()
" &
PEER_PID=$!
PEER_PORT=$(hull_port_ready_file "$WORK/peer-ready") || { echo "peer did not start"; exit 1; }

# Headers arrive verbatim, over a real socket.
start_shim "$PEER_PORT"; RELAY_PORT=$SHIM_PORT
write_app "$WORK/a1" "127.0.0.1" "$PEER_PORT" "127.0.0.1" "$RELAY_PORT" \
    '"127.0.0.1"' "$PEER_PORT" '"127.0.0.1"' "$RELAY_PORT"
OUT=$(run_app "$WORK/a1")
SEEN=$(cat "$WORK/headers.txt" 2>/dev/null || echo "")
stop_shim

assert_contains "seam: the relay saw a WebSocket upgrade" "$SEEN" "Upgrade: websocket"
assert_contains "seam: Cf-Access-Client-Id arrived verbatim" "$SEEN" "Cf-Access-Client-Id: e2e.access"
assert_contains "seam: Cf-Access-Client-Secret arrived verbatim" "$SEEN" "Cf-Access-Client-Secret: e2e-secret"
assert_contains "seam: Cf-Access-Jump-Destination names the target" "$SEEN" "Cf-Access-Jump-Destination: 127.0.0.1:$PEER_PORT"
# It got past the upgrade and into SSH: the failure is a protocol one, not an
# upgrade one and not a manifest denial.
case "$OUT" in
    *first_code=upgrade_*|*first_code=denied*)
        fail "seam: reached the SSH transport through the tunnel" "$OUT" ;;
    *first_code=*)
        pass "seam: reached the SSH transport through the tunnel" ;;
    *)  fail "seam: reached the SSH transport through the tunnel" "$OUT" ;;
esac

# An Access-style 403 from a REAL relay is reported as upgrade_refused.
start_shim "$PEER_PORT" --require-header "Cf-Access-Client-Id: nope.access"; RELAY_PORT=$SHIM_PORT
write_app "$WORK/a2" "127.0.0.1" "$PEER_PORT" "127.0.0.1" "$RELAY_PORT" \
    '"127.0.0.1"' "$PEER_PORT" '"127.0.0.1"' "$RELAY_PORT"
OUT=$(run_app "$WORK/a2")
stop_shim
assert_line "$OUT" "first_code" "upgrade_refused" "seam: a 403 from the relay is upgrade_refused, not denied"

# The relay grant bites: a relay the manifest does not name is refused,
# and refused BEFORE a socket is opened (the shim is not even running).
write_app "$WORK/a3" "127.0.0.1" "$PEER_PORT" "127.0.0.1" "$RELAY_PORT" \
    '"127.0.0.1"' "$PEER_PORT" '"relay.invalid"' "$RELAY_PORT"
OUT=$(run_app "$WORK/a3")
assert_line "$OUT" "first_code" "denied" "seam: a relay outside ssh.tunnel.hosts is denied"
assert_contains "seam: the denial names the tunnel list" "$OUT" "ssh.tunnel.hosts"

# The destination grant still bites THROUGH a tunnel. This is the one that
# matters: an allowed relay must not become a way to reach any host behind it.
start_shim "$PEER_PORT"; RELAY_PORT=$SHIM_PORT
write_app "$WORK/a4" "10.9.9.9" "$PEER_PORT" "127.0.0.1" "$RELAY_PORT" \
    '"127.0.0.1"' "$PEER_PORT" '"127.0.0.1"' "$RELAY_PORT"
OUT=$(run_app "$WORK/a4")
stop_shim
assert_line "$OUT" "first_code" "denied" "seam: an allowed relay does not widen the destination"
assert_contains "seam: the denial names the connect list" "$OUT" "ssh.connect.hosts"

kill "$PEER_PID" 2>/dev/null || true
PEER_PID=""

# ── TLS: the relay behind a certificate, and who is willing to trust it ──
echo
echo "A TLS relay, and the trust decision"

if ! command -v openssl >/dev/null 2>&1; then
    echo "  SKIP: no openssl, cannot mint a private CA"
else
    mkdir -p "$WORK/tls"
    # A private CA, and a localhost cert it signed. The point is that the
    # embedded Mozilla bundle has never heard of this CA - so a default build
    # MUST refuse it, and only --ca-bundle should change that.
    #
    # Each openssl call closes stdin and ends in `|| true`. stdin because a
    # -subj openssl rejects makes `openssl req` fall back to PROMPTING, which
    # in a suite with no terminal waits until the job's budget is gone; and
    # `|| true` because `set -e` is on, so a failure would otherwise abort the
    # whole run before reaching the SKIP below that explains it. Both were
    # observed: a shell that rewrites /CN=... as a path hit them in order.
    # MSYS_NO_PATHCONV is what stops that rewriting on Git Bash; it is inert
    # everywhere else.
    MSYS_NO_PATHCONV=1 openssl req -x509 -newkey rsa:2048 \
        -keyout "$WORK/tls/ca.key" -out "$WORK/tls/ca.pem" \
        -days 2 -nodes -subj "/CN=hull-e2e-ca" \
        </dev/null >/dev/null 2>&1 || true
    MSYS_NO_PATHCONV=1 openssl req -new -newkey rsa:2048 \
        -keyout "$WORK/tls/srv.key" -out "$WORK/tls/srv.csr" \
        -nodes -subj "/CN=localhost" \
        </dev/null >/dev/null 2>&1 || true
    echo 'subjectAltName=DNS:localhost,IP:127.0.0.1' > "$WORK/tls/ext.cnf"
    openssl x509 -req -in "$WORK/tls/srv.csr" -CA "$WORK/tls/ca.pem" \
        -CAkey "$WORK/tls/ca.key" -CAcreateserial -out "$WORK/tls/srv.pem" \
        -days 2 -extfile "$WORK/tls/ext.cnf" \
        </dev/null >/dev/null 2>&1 || true

    if [ ! -s "$WORK/tls/srv.pem" ]; then
        echo "  SKIP: openssl could not mint the test CA"
    else
        # Written to a FILE through a quoted heredoc rather than passed to
        # `python3 -c`, so no layer between here and python can touch what is
        # inside the string literals. The -c form carried a `\r\n` that one
        # editing pass turned into a real newline, and python then refused the
        # whole script for an unterminated literal - which reads as "the peer
        # did not start", a mile from the actual cause.
        cat > "$WORK/peer2.py" <<'PY'
import os, socket, sys
port, ready = int(sys.argv[1]), sys.argv[2]
srv = socket.socket()
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(('127.0.0.1', port))
srv.listen(4)
open(ready + '.tmp', 'w').write('%d\n' % srv.getsockname()[1])
os.replace(ready + '.tmp', ready)
while True:
    c, _ = srv.accept()
    try:
        c.sendall(b'SSH-2.0-E2EFake\r\n')
        c.recv(65536)
    except OSError:
        pass
    finally:
        c.close()
PY
        python3 "$WORK/peer2.py" 0 "$WORK/peer2-ready" &
        PEER_PID=$!
        PEER2_PORT=$(hull_port_ready_file "$WORK/peer2-ready") ||
            { echo "peer did not start"; exit 1; }

        start_shim "$PEER2_PORT" \
            --tls-cert "$WORK/tls/srv.pem" --tls-key "$WORK/tls/srv.key"
        TLS_PORT=$SHIM_PORT

        # `localhost` rather than 127.0.0.1: the certificate names it, and a
        # hostname is what a real relay is reached by.
        write_app "$WORK/t1" "127.0.0.1" "$PEER2_PORT" "localhost" "$TLS_PORT" \
            '"127.0.0.1"' "$PEER2_PORT" '"localhost"' "$TLS_PORT"
        # Not `sed -i`: BSD sed wants an argument after -i and GNU sed does
        # not, so the one spelling that works on both is a temp file.
        sed -e 's/tls  = false/tls  = true/' -e 's/tls: false/tls: true/' \
            "$WORK/t1/app.$EXT" > "$WORK/t1/app.tmp"
        mv "$WORK/t1/app.tmp" "$WORK/t1/app.$EXT"

        # 1. The default trust anchor must REFUSE this certificate. If this
        #    passes, verification is not on and every other TLS assertion here
        #    is worthless.
        #    A certificate refusal is a failed CONNECTION, not the manifest:
        #    it once surfaced as `denied`, which sent operators to the
        #    manifest for a TLS problem.
        OUT=$(run_app "$WORK/t1")
        case "$OUT" in
            *"first_code=connect_failed"*)
                pass "tls: the default anchor refuses an untrusted CA" ;;
            *)  fail "tls: the default anchor refuses an untrusted CA" "$OUT" ;;
        esac

        # 2. --ca-bundle makes it trust THAT CA, and the tunnel comes up.
        #    `-l debug`: an app.main app prints Hull's notes (the anchor in use)
        #    only at a debug level.
        OUT=$(run_app "$WORK/t1" -l debug --ca-bundle "$WORK/tls/ca.pem")
        case "$OUT" in
            *"first_code=denied"*|*"first_code=upgrade_"*|*"first_code=connect_failed"*)
                fail "tls: --ca-bundle is honoured" "$OUT" ;;
            *"first_code="*)
                pass "tls: --ca-bundle is honoured" ;;
            *)  fail "tls: --ca-bundle is honoured" "$OUT" ;;
        esac
        assert_contains "tls: the override is the anchor actually used" "$OUT" \
            "CA bundle (override)"

        # 3. --no-ca-bundle also reaches it, and says out loud that it is not
        #    verifying. A silent version of this flag would be the dangerous
        #    one.
        OUT=$(run_app "$WORK/t1" --no-ca-bundle)
        assert_contains "tls: --no-ca-bundle warns that verification is off" \
            "$OUT" "verification disabled"

        stop_shim
        kill "$PEER_PID" 2>/dev/null || true
        PEER_PID=""
    fi
fi

# ── The live session: a real SSH server behind the relay ────────────────
echo
echo "A live session: a real OpenSSH server behind the relay"

SSHD=""
for cand in /usr/sbin/sshd /usr/local/sbin/sshd /opt/homebrew/sbin/sshd; do
    [ -x "$cand" ] && SSHD="$cand" && break
done
[ -z "$SSHD" ] && SSHD=$(command -v sshd 2>/dev/null || true)

if [ -z "$SSHD" ] || ! command -v ssh-keygen >/dev/null 2>&1; then
    if [ "${HULL_E2E_REQUIRE_SSHD:-0}" = "1" ]; then
        fail "live: sshd was required but not found (HULL_E2E_REQUIRE_SSHD=1)"
    else
        echo "  SKIP: no sshd / ssh-keygen here (the seam checks above still ran)"
    fi
else
    mkdir -p "$WORK/sshd"
    ssh-keygen -q -t ed25519 -N '' -f "$WORK/sshd/host_key" </dev/null
    cp "$WORK/client_key.pub" "$WORK/sshd/authorized_keys"
    chmod 600 "$WORK/sshd/host_key" "$WORK/sshd/authorized_keys"

    # A throwaway sshd on a high port, run as the invoking user - which is the
    # only login it can authenticate, and the one we use. StrictModes off
    # because the key material lives in a temp dir, not in ~/.ssh.
    cat > "$WORK/sshd/sshd_config" <<CFG
ListenAddress 127.0.0.1
HostKey $WORK/sshd/host_key
AuthorizedKeysFile $WORK/sshd/authorized_keys
StrictModes no
UsePAM no
PasswordAuthentication no
KbdInteractiveAuthentication no
PubkeyAuthentication yes
PidFile $WORK/sshd/pid
LogLevel VERBOSE
Subsystem sftp internal-sftp
# Small, so the 3 MB streamed below makes sshd start a key exchange mid-stream.
RekeyLimit 1M
CFG

    # Start sshd on $1 and wait for it to say it is listening (its own log
    # line, not a connect, which another process on the port would answer
    # too). 0 listening, 2 the bind failed (hull_port_retry tries another
    # port), 1 anything else.
    start_sshd_on() {
        SSH_PORT=$1
        "$SSHD" -f "$WORK/sshd/sshd_config" -p "$1" -D -e >"$WORK/sshd/log" 2>&1 &
        SSHD_PID=$!
        _i=0
        while [ "$_i" -lt 100 ]; do
            grep -q "Server listening on 127.0.0.1 port $1" "$WORK/sshd/log" 2>/dev/null && return 0
            if ! kill -0 "$SSHD_PID" 2>/dev/null; then
                wait "$SSHD_PID" 2>/dev/null || true
                grep -q -i -e 'address already in use' -e 'cannot bind' "$WORK/sshd/log" && return 2
                return 1
            fi
            _i=$((_i + 1))
            sleep 0.1 2>/dev/null || sleep 1
        done
        return 1
    }
    # Sets _ok.
    start_sshd() {
        _ok=0
        hull_port_retry 5 start_sshd_on && _ok=1
        return 0
    }
    start_sshd

    if [ "$_ok" -ne 1 ]; then
        if [ "${HULL_E2E_REQUIRE_SSHD:-0}" = "1" ]; then
            fail "live: sshd would not start (HULL_E2E_REQUIRE_SSHD=1)"
        else
            echo "  SKIP: sshd would not start on this host"
        fi
        sed 's/^/    sshd: /' "$WORK/sshd/log" 2>/dev/null | head -10
    else
        start_shim "$SSH_PORT"; RELAY_PORT=$SHIM_PORT
        FULL_INTEROP=1 write_app "$WORK/b1" "127.0.0.1" "$SSH_PORT" "127.0.0.1" "$RELAY_PORT" \
            '"127.0.0.1"' "$SSH_PORT" '"127.0.0.1"' "$RELAY_PORT"
        OUT=$(run_app "$WORK/b1")
        SEEN=$(cat "$WORK/headers.txt" 2>/dev/null || echo "")
        stop_shim

        assert_line "$OUT" "first_code" "host_unknown" "live: an unknown host key is refused, not assumed"
        assert_line "$OUT" "fingerprint_shape" "true" "live: the refusal carries a SHA256 fingerprint"
        assert_line "$OUT" "connected" "yes" "live: connected through the relay after accepting the key"
        assert_line "$OUT" "negotiated_kex" "curve25519-sha256" "live: negotiated curve25519-sha256 through the tunnel"
        assert_line "$OUT" "negotiated_cipher" "aes256-gcm@openssh.com" "live: negotiated aes256-gcm through the tunnel"
        assert_line "$OUT" "negotiated_hostkey" "ssh-ed25519" "live: the Ed25519 host key was used"
        assert_line "$OUT" "exec_status" "0" "live: exec succeeded over the tunnel"
        assert_line "$OUT" "exec_stdout" "hull-tunnel-ok" "live: command output came back through the tunnel"
        assert_line "$OUT" "exit3_status" "3" "live: a non-zero remote exit is a status, not an error"
        assert_line "$OUT" "pending_connected" "true" "live: a pending trust connects to a host no store knows"
        assert_line "$OUT" "pending_trust_pending" "true" "live: the connection says its trust is pending"
        assert_line "$OUT" "pending_key_same" "true" "live: host_key().blob is the key the store-trusted connection saw"
        assert_line "$OUT" "pending_key_type" "ssh-ed25519/ssh-ed25519" "live: host_key() names the key type and the negotiated algorithm"
        assert_line "$OUT" "pending_fingerprint_same" "true" "live: host_key().fingerprint is conn:fingerprint()"
        assert_line "$OUT" "pending_session_id_len" "32" "live: session_id() is the 32-byte exchange hash"
        assert_line "$OUT" "pending_session_id_distinct" "true" "live: each connection has its own session id"
        assert_line "$OUT" "pending_accept" "true/already_trusted" "live: accept_host records the key once into a real store"
        assert_line "$OUT" "pending_not_a_store" "not_a_store" "live: a pending trust is refused as the store to accept into"
        assert_line "$OUT" "pending_reuse" "already_used" "live: a pending trust is single use"
        assert_line "$OUT" "fallback_key" "$FALLBACK_WANT" "live: a refused key gives way to the next"
        assert_line "$OUT" "decoy_only_code" "auth_failed" "live: an unknown key alone is auth_failed"
        assert_line "$OUT" "chacha_cipher" "chacha20-poly1305@openssh.com" "live: chacha20-poly1305 negotiated under strict KEX"
        assert_line "$OUT" "chacha_bytes" "2000000" "live: 2 MB through chacha20-poly1305"
        assert_line "$OUT" "chacha_rekeyed" "true" "live: a rekey under chacha20-poly1305"
        assert_line "$OUT" "chacha_stdin" "1048576" "live: 1 MB of streamed stdin under chacha20-poly1305"
        assert_line "$OUT" "fanout_outputs" "fan-1,fan-2,fan-3,fan-4" "live: hull.map over four connections, results in order"
        a_fan=$(printf '%s\n' "$OUT" | sed -n 's/^.*fanout_concurrent=//p' | head -1)
        case "$a_fan" in
            true:*) pass "live: hull.map ran the four connections concurrently (${a_fan#true:})" ;;
            *)      fail "live: hull.map ran the four connections concurrently" "fanout_concurrent=${a_fan:-<missing>}" ;;
        esac
        assert_line "$OUT" "stdin_echo" "hull-stdin-ok" "live: stdin reaches the command"
        assert_line "$OUT" "stdin_streamed" "5242880" "live: 5 MB of stdin streamed while its output came back"
        assert_line "$OUT" "streamed_bytes" "3000000" "live: 3 MB streamed through on_stdout"
        assert_line "$OUT" "streamed_in_chunks" "true" "live: delivered as it arrived, in chunks"
        assert_line "$OUT" "streamed_buffered" "0" "live: a streamed stream is not also buffered"
        assert_line "$OUT" "server_rekeyed" "true" "live: sshd's mid-stream key exchange was absorbed"
        assert_line "$OUT" "max_output_code" "output_too_large" "live: max_output refuses, not truncates"
        assert_line "$OUT" "client_rekey" "true" "live: a client-initiated key exchange completes"
        assert_line "$OUT" "rekey_counted" "true" "live: and is counted"
        assert_line "$OUT" "after_rekey" "after-rekey" "live: the session works under the new keys"
        assert_line "$OUT" "sftp_write" "true" "live: sftp writes a 200 KB file"
        assert_line "$OUT" "sftp_read_back" "true" "live: sftp reads it back unchanged"
        assert_line "$OUT" "sftp_size" "200000" "live: sftp stat reports its size"
        assert_line "$OUT" "sftp_listed" "true" "live: sftp lists it"
        assert_line "$OUT" "sftp_remove" "true" "live: sftp removes it"
        assert_line "$OUT" "sftp_gone" "no_such_file" "live: and it is gone"
        assert_line "$OUT" "after_sftp" "after-sftp" "live: exec works after an sftp session"
        assert_line "$OUT" "direct" "hull-direct-ok" "live: the direct path, without the relay"
        assert_line "$OUT" "done" "yes" "live: the session closed cleanly"

        # Two upgrades: one per connect. The host-key accept is a real
        # reconnect through a real relay, not a cached handle.
        UPGRADES=$(grep -c '^GET / HTTP/1.1$' "$WORK/headers.txt" 2>/dev/null || echo 0)
        if [ "$UPGRADES" -ge 2 ]; then
            pass "live: the reconnect after accepting the host key is a second real tunnel"
        else
            fail "live: the reconnect after accepting the host key is a second real tunnel" "$UPGRADES upgrades"
        fi

        # A server whose ONLY host key is ECDSA or RSA: the same connection,
        # the key verified through crypto.verify against a key OpenSSH made
        # and a signature OpenSSH produced. Each is a fresh sshd, so the
        # trust store starts empty and the accept-then-reconnect runs again.
        for spec in "ecdsa 256 ecdsa-sha2-nistp256" "ecdsa 384 ecdsa-sha2-nistp384" "rsa 3072 rsa-sha2-512"; do
            set -- $spec
            kill "$SSHD_PID" 2>/dev/null; wait "$SSHD_PID" 2>/dev/null || true
            rm -f "$WORK/sshd/host_key" "$WORK/sshd/host_key.pub"
            ssh-keygen -q -t "$1" -b "$2" -N '' -f "$WORK/sshd/host_key" </dev/null
            chmod 600 "$WORK/sshd/host_key"
            start_sshd
            if [ "$_ok" -ne 1 ]; then
                fail "live: sshd with only a $3 host key would not start"
                continue
            fi
            start_shim "$SSH_PORT"; RELAY_PORT=$SHIM_PORT
            write_app "$WORK/hk_$1$2" "127.0.0.1" "$SSH_PORT" "127.0.0.1" "$RELAY_PORT" \
                '"127.0.0.1"' "$SSH_PORT" '"127.0.0.1"' "$RELAY_PORT"
            HK_OUT=$(run_app "$WORK/hk_$1$2")
            stop_shim
            assert_line "$HK_OUT" "first_code" "host_unknown" "live $3: an unknown host key is refused first"
            assert_line "$HK_OUT" "connected" "yes" "live $3: connected after accepting the key"
            assert_line "$HK_OUT" "negotiated_hostkey" "$3" "live $3: negotiated $3"
            assert_line "$HK_OUT" "exec_stdout" "hull-tunnel-ok" "live $3: command output came back"
            if ! printf '%s\n' "$HK_OUT" | grep -qE '(^|\[app\] )connected=yes$'; then
                printf '%s\n' "$HK_OUT" | sed 's/^/    /'
                tail -10 "$WORK/sshd/log" 2>/dev/null | sed 's/^/    sshd: /'
            fi
        done

        # An RSA USER key against the same real sshd: rsa-sha2-512 signed by
        # crypto.sign over the key hull.ssh.privatekey rebuilt from the
        # OpenSSH file (the CRT values derived, not read).
        ssh-keygen -q -t rsa -b 3072 -N '' -f "$WORK/client_rsa" </dev/null
        chmod 600 "$WORK/client_rsa"
        cat "$WORK/client_rsa.pub" >> "$WORK/sshd/authorized_keys"
        start_shim "$SSH_PORT"; RELAY_PORT=$SHIM_PORT
        CLIENT_KEY="$WORK/client_rsa" write_app "$WORK/rsa_user" "127.0.0.1" "$SSH_PORT" \
            "127.0.0.1" "$RELAY_PORT" '"127.0.0.1"' "$SSH_PORT" '"127.0.0.1"' "$RELAY_PORT"
        RSA_OUT=$(run_app "$WORK/rsa_user")
        stop_shim
        assert_line "$RSA_OUT" "connected" "yes" "live: an RSA user key authenticates"
        assert_line "$RSA_OUT" "exec_stdout" "hull-tunnel-ok" "live: and runs a command"
        if ! printf '%s\n' "$RSA_OUT" | grep -qE '(^|\[app\] )connected=yes$'; then
            printf '%s\n' "$RSA_OUT" | sed 's/^/    /'
            tail -10 "$WORK/sshd/log" 2>/dev/null | sed 's/^/    sshd: /'
        fi

        # And an ECDSA user key (P-256): the SEC1 PEM rebuilt from the OpenSSH
        # file signs ES256, sent as mpint r, mpint s.
        ssh-keygen -q -t ecdsa -b 256 -N '' -f "$WORK/client_ecdsa" </dev/null
        chmod 600 "$WORK/client_ecdsa"
        cat "$WORK/client_ecdsa.pub" >> "$WORK/sshd/authorized_keys"
        start_shim "$SSH_PORT"; RELAY_PORT=$SHIM_PORT
        CLIENT_KEY="$WORK/client_ecdsa" write_app "$WORK/ecdsa_user" "127.0.0.1" "$SSH_PORT" \
            "127.0.0.1" "$RELAY_PORT" '"127.0.0.1"' "$SSH_PORT" '"127.0.0.1"' "$RELAY_PORT"
        EC_OUT=$(run_app "$WORK/ecdsa_user")
        stop_shim
        assert_line "$EC_OUT" "connected" "yes" "live: an ECDSA user key authenticates"
        assert_line "$EC_OUT" "exec_stdout" "hull-tunnel-ok" "live: and runs a command"
        if ! printf '%s\n' "$EC_OUT" | grep -qE '(^|\[app\] )connected=yes$'; then
            printf '%s\n' "$EC_OUT" | sed 's/^/    /'
            tail -10 "$WORK/sshd/log" 2>/dev/null | sed 's/^/    sshd: /'
        fi

        if [ "$FAIL" -ne 0 ]; then
            echo "  --- app output ---"
            printf '%s\n' "$OUT" | sed 's/^/    /'
            echo "  --- sshd log (tail) ---"
            tail -20 "$WORK/sshd/log" 2>/dev/null | sed 's/^/    /'
        fi
    fi
fi

echo
echo "e2e_ssh_tunnel [$RT]: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ] || exit 1
