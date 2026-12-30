#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Local acceptance probe for the guest notebook, including a real HTTP origin."""
from concurrent.futures import ThreadPoolExecutor
from http.client import HTTPConnection, IncompleteRead
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import json
import socket
import subprocess
import sys
import tempfile
import threading
import time


class Upstream(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.server.mode == "drop":
            return
        self.send_response(200)
        self.send_header("Content-Length", str(256 * 1024))
        self.end_headers()
        if self.server.mode == "stall":
            self.server.waiting.set()
            self.connection.settimeout(4)
            try:
                if not self.connection.recv(1):
                    self.server.closed.set()
            except ConnectionResetError:
                self.server.closed.set()
            return
        self.wfile.write(b"x" * 32768)
        time.sleep(.1)
        if self.server.mode != "truncate":
            self.wfile.write(b"x" * (224 * 1024))


def probe(command):
    with tempfile.TemporaryDirectory() as tmp, ThreadingHTTPServer(("127.0.0.1",17863), Upstream) as up:
        up.mode = "normal"
        up.waiting = threading.Event()
        up.closed = threading.Event()
        threading.Thread(target=up.serve_forever, daemon=True).start()
        with socket.socket() as sock:
            sock.bind(("127.0.0.1",0))
            port = sock.getsockname()[1]
        start = time.monotonic()
        proc = subprocess.Popen([*command, "--hull-d" if len(command)==1 else "-d", ":memory:", "--hull-p" if len(command)==1 else "-p", str(port)], cwd=tmp)
        metrics = {"executable_bytes":Path(command[0]).stat().st_size}
        cookie = ""
        def call(path, body=None, kind="application/json", status=200):
            conn = HTTPConnection("127.0.0.1", port, timeout=6)
            try:
                conn.request("GET" if body is None else "POST", path, body,
                             {"Cookie":cookie, "Content-Type":kind})
                res = conn.getresponse()
                data = res.read()
                assert res.status == status, (path,res.status,data[:120])
                return data, res.headers
            finally:
                conn.close()
        def rss():
            return int(subprocess.check_output(["ps","-o","rss=","-p",str(proc.pid)]))
        try:
            for _ in range(250):
                if proc.poll() is not None:
                    raise RuntimeError("application exited")
                try:
                    call("/notes/1", status=401)
                    break
                except ConnectionRefusedError:
                    time.sleep(.01)
            else:
                raise RuntimeError("startup timeout")
            metrics["ready_ms"] = round((time.monotonic()-start)*1000,2)
            metrics["initial_rss_kib"] = rss()
            cookie = call("/session", b"", status=201)[1]["Set-Cookie"].split(";")[0]
            call("/notes", b"{", status=400)
            call("/notes", b'{"title":"demo"}', status=201)
            def read(_):
                assert json.loads(call("/notes/1")[0])["title"] == "demo"
            read(0)
            original = cookie
            cookie = call("/session", b"", status=201)[1]["Set-Cookie"].split(";")[0]
            call("/notes/1", status=404)
            cookie = original
            prefix = b'--demo\r\nContent-Disposition: form-data; name="part"; filename="a"\r\n\r\n'
            kind = "multipart/form-data; boundary=demo"
            def upload(n, status):
                return call("/upload", prefix + b"a"*n + b"\r\n--demo--\r\n", kind, status)[0]
            assert json.loads(upload(4096,200))["bytes"] == 4096
            upload(68000,413)
            read(0)
            start = time.monotonic()
            with ThreadPoolExecutor(max_workers=8) as pool:
                list(pool.map(read,range(128)))
            metrics["reads_per_sec_8_clients"] = round(128/(time.monotonic()-start),1)
            conn = HTTPConnection("127.0.0.1", port, timeout=6)
            start = time.monotonic()
            conn.request("GET","/export",headers={"Cookie":cookie})
            res = conn.getresponse()
            assert res.status==200, res.status
            assert res.read(1)==b"x"
            metrics["first_byte_ms"] = round((time.monotonic()-start)*1000,2)
            assert res.read()==b"x"*(256*1024-1)
            metrics["stream_ms"] = round((time.monotonic()-start)*1000,2)
            conn.close()
            up.mode = "truncate"
            try:
                call("/export")
            except IncompleteRead as err:
                assert err.partial == b"x" * 32768
            else:
                raise AssertionError("upstream truncation was reported as a clean end")
            up.mode = "drop"
            call("/export",status=502)
            up.mode = "stall"
            with socket.create_connection(("127.0.0.1",port)) as peer:
                peer.sendall(("GET /export HTTP/1.1\r\nHost: local\r\nCookie: "+cookie+"\r\n\r\n").encode())
                assert up.waiting.wait(3)
            assert up.closed.wait(2), "upstream retained"
            up.mode = "normal"
            read(0)
            metrics["recovered_rss_kib"] = rss()
            # Deliver SIGTERM while a stream is still open. Finish the origin
            # response inside the native grace period and check the whole body.
            conn = HTTPConnection("127.0.0.1", port, timeout=6)
            conn.request("GET", "/export", headers={"Cookie":cookie})
            res = conn.getresponse()
            assert res.status == 200 and res.read(1) == b"x"
            start = time.monotonic()
            proc.terminate()
            try:
                assert res.read() == b"x" * (256*1024-1)
            finally:
                conn.close()
            assert proc.wait(timeout=10) == 0
            metrics["drain_ms"] = round((time.monotonic()-start)*1000,2)
            print(json.dumps(metrics),flush=True)
        finally:
            if proc.poll() is None:
                proc.terminate()
            rc = proc.wait(timeout=10)
            up.shutdown()
        assert rc == 0, rc


if __name__ == "__main__":
    probe([str(Path(p).resolve()) for p in sys.argv[1:]])
