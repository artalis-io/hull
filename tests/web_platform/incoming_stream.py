#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Live negative controls for the opt-in incoming Web request stream."""
import http.client
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

APP = '''
import {app} from "hull:app";
app.manifest({modules:["hull/http-server@1","hull/timers@1"]});
const web = handler => hullWebHandler("https://service.test", handler);
let retained;
app.get("/health", (_, res) => res.text("ok"));
app.post("/echo", web(async req => {
    retained = req;
    return new Response(await req.bytes(), {headers:{"content-type":"application/octet-stream"}});
}), {rawStream:true});
app.post("/count", web(async req => {
    let total = 0;
    const reader = req.body.getReader();
    for (;;) {
        const {value, done} = await reader.read();
        if (done) break;
        total += value.byteLength;
    }
    return new Response(String(total));
}), {rawStream:true});
app.post("/ignore", web(req => { retained = req; return new Response("ignored"); }), {rawStream:true});
app.post("/cancel", web(async req => {
    const reader = req.body.getReader();
    const pending = reader.read();
    await Promise.resolve();
    if (hull._testLifecycleStats().mpConts < 1)
        throw new Error("cancel control did not park a native read");
    await reader.cancel();
    const result = await pending;
    return new Response(result.done ? "canceled" : "bad");
}), {rawStream:true});
app.get("/retained", web(async () => {
    try { await retained.body.getReader().read(); return new Response("bad"); }
    catch { return new Response("expired"); }
}));
app.post("/hold", web(async req => {
    retained = req;
    await hull.sleep(500);
    return new Response("held");
}), {rawStream:true});
app.get("/foreign", web(async () => {
    try { await retained.body.getReader().read(); return new Response("bad"); }
    catch { return new Response("foreign rejected"); }
}));
'''


def run(hull, options):
    with tempfile.TemporaryDirectory() as directory:
        Path(directory, "app.js").write_text(APP)
        log_path = Path(directory, "server.log")
        strict_path = Path(directory, "owner-strict.log")
        log = log_path.open("w")
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        proc = subprocess.Popen([hull, "app.js", "-p", str(port), "-d", ":memory:",
                                 "--body-max-size", "8m", *options],
                                cwd=directory, stdout=log, stderr=subprocess.STDOUT,
                                env=dict(os.environ, HULL_TEST_LIFECYCLE="1",
                                         HULL_OWNER_STRICT_LOG=str(strict_path)))

        def request(path, body=None):
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            try:
                conn.request("GET" if body is None else "POST", path, body,
                             {"Host":"untrusted.test"})
                res = conn.getresponse()
                return res.status, res.read()
            finally:
                conn.close()

        try:
            for _ in range(150):
                if proc.poll() is not None:
                    raise RuntimeError("Hull exited before serving")
                try:
                    if request("/health") == (200, b"ok"):
                        break
                except ConnectionRefusedError:
                    time.sleep(.02)
            else:
                raise RuntimeError("server unavailable")

            payload = bytes(range(256)) * 3000
            assert request("/echo", payload) == (200, payload)
            assert request("/count", b"z" * (6 * 1024 * 1024)) == (200, b"6291456")
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            try:
                conn.putrequest("POST", "/count")
                conn.putheader("Transfer-Encoding", "chunked")
                conn.endheaders()
                for chunk in (b"a" * 32768, b"b" * 65536):
                    conn.send(("%x\r\n" % len(chunk)).encode() + chunk + b"\r\n")
                conn.send(b"0\r\n\r\n")
                res = conn.getresponse()
                assert (res.status, res.read()) == (200, b"98304")
            finally:
                conn.close()
            with socket.create_connection(("127.0.0.1", port), timeout=5) as peer:
                peer.sendall(b"POST /count HTTP/1.1\r\nHost: local\r\n"
                             b"Content-Length: 8388609\r\n\r\n")
                peer.settimeout(5)
                assert peer.recv(4096).startswith(b"HTTP/1.1 413")
            assert request("/health") == (200, b"ok")

            # A stalled upload that is never read must still complete its
            # response; the reader's queued state must not leak to /health.
            with socket.create_connection(("127.0.0.1", port), timeout=5) as peer:
                peer.sendall(b"POST /ignore HTTP/1.1\r\nHost: local\r\nContent-Length: 1000000\r\n\r\n"
                             b"x" * 32)
                peer.settimeout(5)
                reply = b""
                while b"ignored" not in reply and len(reply) < 8192:
                    part = peer.recv(4096)
                    if not part:
                        break
                    reply += part
                assert b"ignored" in reply, reply
            assert request("/health") == (200, b"ok")

            with socket.create_connection(("127.0.0.1", port), timeout=5) as peer:
                peer.sendall(b"POST /hold HTTP/1.1\r\nHost: local\r\nContent-Length: 1000000\r\n\r\n")
                time.sleep(.05)
                assert request("/foreign") == (200, b"foreign rejected")
                peer.settimeout(5)
                reply = b""
                while b"held" not in reply and len(reply) < 8192:
                    part = peer.recv(4096)
                    if not part:
                        break
                    reply += part
                assert b"held" in reply, reply
            assert request("/health") == (200, b"ok")
            assert request("/retained") == (200, b"expired")

            with socket.create_connection(("127.0.0.1", port), timeout=5) as peer:
                peer.sendall(b"POST /cancel HTTP/1.1\r\nHost: local\r\nContent-Length: 1000000\r\n\r\n")
                peer.settimeout(5)
                reply = b""
                while b"canceled" not in reply and len(reply) < 8192:
                    part = peer.recv(4096)
                    if not part:
                        break
                    reply += part
                assert b"canceled" in reply, reply
            assert request("/health") == (200, b"ok")

            # Disconnect while the handler awaits more body bytes. The next
            # request must not inherit its body reader or request authority.
            with socket.create_connection(("127.0.0.1", port), timeout=5) as peer:
                peer.sendall(b"POST /echo HTTP/1.1\r\nHost: local\r\nContent-Length: 1000000\r\n\r\n"
                             b"x" * 4096)
            time.sleep(.1)
            assert request("/health") == (200, b"ok")
            print("INCOMING_STREAM_PASS", flush=True)
        finally:
            proc.terminate()
            proc.wait(timeout=10)
            log.close()
            lines = log_path.read_text(errors="replace").splitlines()
            counts = [line for line in lines if "[hull:lifecycle]" in line]
            zero = "lives=0 runs=0 js_conts=0 mp_conts=0 lua_conts=0 holds=0 async_ctxs=0 unended=0 streams=0"
            assert counts and zero in counts[-1], "\n".join(lines[-20:])
            assert not any("finished response was handed to Keel by its deadline" in line
                           for line in lines), "\n".join(lines[-20:])
            assert not strict_path.exists() or not strict_path.read_text().strip(), strict_path.read_text()


if __name__ == "__main__":
    run(str(Path(sys.argv[1]).resolve()), sys.argv[2:])
