#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Keep the server VM responsive while bounded crypto runs on pool workers."""
import concurrent.futures
import http.client
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time


APP = '''
import {app} from "hull:app";
import {db as dbModule} from "hull:db";
const db = dbModule.default();
app.manifest({modules:["hull/http-server@1", "hull/crypto@1", "hull/db@1"]});
let started = 0, finished = 0;
app.get("/status", (_, res) => res.text(`${started},${finished}`));
app.get("/ping", (_, res) => res.text("pong"));
app.get("/db", async (_, res) => {
    const rows = await db.async.query("SELECT 1 AS answer");
    return res.text(String(rows[0].answer));
});
app.get("/slow", async (_, res) => {
    const key = await crypto.subtle.importKey("raw", new Uint8Array([1]),
        "PBKDF2", false, ["deriveBits"]);
    started++;
    await crypto.subtle.deriveBits({name:"PBKDF2", hash:"SHA-256",
        salt:new Uint8Array([2]), iterations:1000000}, key, 256);
    finished++;
    return res.text("done");
});
'''


def exercise(hull, options=()):
    with tempfile.TemporaryDirectory() as directory:
        Path(directory, "app.js").write_text(APP)
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]

        def request(path):
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
            try:
                conn.request("GET", path)
                response = conn.getresponse()
                return response.status, response.read()
            finally:
                conn.close()

        proc = subprocess.Popen([hull, "app.js", "-p", str(port), "-d", ":memory:", *options],
                                cwd=directory, stdout=subprocess.DEVNULL,
                                stderr=subprocess.PIPE, text=True)
        try:
            for _ in range(150):
                if proc.poll() is not None:
                    raise AssertionError(f"Hull exited: {proc.stderr.read()}")
                try:
                    if request("/ping") == (200, b"pong"):
                        break
                except (ConnectionRefusedError, ConnectionResetError):
                    time.sleep(.02)
            else:
                raise AssertionError("server unavailable")

            with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
                slow = pool.submit(request, "/slow")
                other = pool.submit(request, "/slow")
                for _ in range(100):
                    status, body = request("/status")
                    assert status == 200
                    if body == b"2,0":
                        break
                    if slow.done() or other.done():
                        raise AssertionError("crypto completed before worker saturation control")
                    time.sleep(.01)
                else:
                    raise AssertionError("both crypto workers did not start")
                assert request("/ping") == (200, b"pong")
                assert request("/db") == (200, b"1"), "crypto workers starved db.async"
                assert slow.result(timeout=30) == (200, b"done")
                assert other.result(timeout=30) == (200, b"done")
            assert request("/status") == (200, b"2,2")

            # A disconnected owner must not retain its authority or prevent
            # a new request from using the worker slot after termination.
            peer = socket.create_connection(("127.0.0.1", port), timeout=5)
            peer.sendall(b"GET /slow HTTP/1.1\r\nHost: local\r\n\r\n")
            for _ in range(100):
                status, body = request("/status")
                assert status == 200
                if body.startswith(b"3,"):
                    break
                time.sleep(.01)
            else:
                raise AssertionError("disconnect operation did not start")
            peer.close()
            assert request("/ping") == (200, b"pong")
            for _ in range(300):
                if request("/slow") == (200, b"done"):
                    break
            else:
                raise AssertionError("worker slot did not recover")
            previous = int(request("/status")[1].split(b",")[0])
            with socket.create_connection(("127.0.0.1", port), timeout=5) as pending:
                pending.sendall(b"GET /slow HTTP/1.1\r\nHost: local\r\n\r\n")
                for _ in range(100):
                    status, body = request("/status")
                    assert status == 200
                    if int(body.split(b",")[0]) > previous:
                        break
                    time.sleep(.01)
                else:
                    raise AssertionError("shutdown operation did not start")
                proc.terminate()
                proc.wait(timeout=30)
        finally:
            if proc.poll() is None:
                proc.terminate()
            try:
                proc.wait(timeout=30)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise AssertionError("shutdown did not drain crypto worker")
            if proc.returncode != 0:
                raise AssertionError(f"Hull exited {proc.returncode}: {proc.stderr.read()}")


if __name__ == "__main__":
    exercise(str(Path(sys.argv[1]).resolve()), sys.argv[2:])
    print("WEB_SUBTLE_HTTP_PASS")
