#!/usr/bin/env python3
"""Barrier-controlled foreign Promise job versus abandoned HTTP request."""

# SPDX-License-Identifier: AGPL-3.0-or-later

import argparse
import json
import signal
import socket
import socketserver
import subprocess
import tempfile
import threading
import time
from pathlib import Path


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def get(port, path, timeout=3):
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as sock:
        sock.settimeout(timeout)
        sock.sendall(f"GET {path} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n".encode())
        chunks = []
        while True:
            part = sock.recv(65536)
            if not part:
                break
            chunks.append(part)
    raw = b"".join(chunks)
    if b"\r\n\r\n" not in raw:
        raise RuntimeError(f"missing HTTP response: {raw!r}")
    return raw.split(b"\r\n\r\n", 1)[1].decode()


def wait_until(predicate, seconds=8):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if predicate():
            return True
        time.sleep(0.05)
    return False


class Upstream(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self):
        self.opened = threading.Event()
        self.closed = threading.Event()
        super().__init__(("127.0.0.1", 0), Handler)


class Handler(socketserver.BaseRequestHandler):
    def handle(self):
        self.request.settimeout(30)
        self.request.recv(4096)
        self.server.opened.set()
        try:
            while self.request.recv(4096):
                pass
        except OSError:
            pass
        self.server.closed.set()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--hull", type=Path, required=True)
    parser.add_argument("--vm-thread", action="store_true")
    args = parser.parse_args()
    upstream = Upstream()
    worker = threading.Thread(target=upstream.serve_forever, daemon=True)
    worker.start()
    report = {"mode": "vm-thread" if args.vm_thread else "event-loop"}
    with tempfile.TemporaryDirectory(prefix="hull-owner-") as temp:
        root = Path(temp)
        app = root / "app.js"
        app.write_text('''
import { app } from "hull:app";
import { httpClient } from "hull:http-client";
app.manifest({ modules: ["hull/http-server@1", "hull/http-client@1", "hull/log@1", "hull/timers@1"], hosts: ["127.0.0.1"] });
const upstream = "http://127.0.0.1:UPSTREAM_PORT/hold";
let release;
const gate = new Promise(r => { release = r; });
const events = [];
app.get("/status", (req, res) => res.text(events.join(",")));
app.get("/arm", (req, res) => {
  gate.then(() => {
    events.push("u-job");
    httpClient.async.get(upstream, { timeoutMs: 20000 }).then(
      () => events.push("u-done"), () => events.push("u-reject"));
  });
  res.text("armed");
});
app.get("/r", async (req, res) => {
  req.signal.onabort = () => events.push("r-abort");
  release();
  await hull.sleep(5000);
  res.text("unexpected-r-completion");
});
'''.replace("UPSTREAM_PORT", str(upstream.server_address[1])))
        port = free_port()
        log_path = root / "server.log"
        with log_path.open("w+") as log:
            cmd = [str(args.hull.resolve()), str(app), "-p", str(port), "-d", ":memory:"]
            if args.vm_thread:
                cmd.append("--vm-thread")
            proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)
            try:
                if not wait_until(lambda: ready(port, proc)):
                    raise RuntimeError("Hull did not start")
                report["armed"] = get(port, "/arm")
                r = socket.create_connection(("127.0.0.1", port), timeout=3)
                r.sendall(b"GET /r HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
                report["upstream_opened"] = upstream.opened.wait(8)
                if not report["upstream_opened"]:
                    raise RuntimeError("foreign job did not open outbound socket")
                r.close()
                report["abort_observed"] = wait_until(lambda: "r-abort" in get(port, "/status"))
                if not report["abort_observed"]:
                    raise RuntimeError("request abandonment not observed")
                report["upstream_closed_after_abort"] = upstream.closed.wait(0.7)
                report["events"] = get(port, "/status")
            finally:
                proc.send_signal(signal.SIGTERM)
                try:
                    report["server_exit"] = proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    report["server_exit"] = proc.wait(timeout=5)
                report["upstream_closed_after_shutdown"] = upstream.closed.wait(5)
                log.flush()
                report["server_log"] = log_path.read_text()[-4000:]
    upstream.shutdown()
    upstream.server_close()
    print(json.dumps(report, sort_keys=True))
    if not (report.get("armed") == "armed" and report.get("upstream_opened") and
            report.get("abort_observed") and not report.get("upstream_closed_after_abort") and
            report.get("upstream_closed_after_shutdown") and report.get("server_exit") == 0):
        raise SystemExit(1)


def ready(port, proc):
    if proc.poll() is not None:
        raise RuntimeError(f"Hull exited {proc.returncode}")
    try:
        get(port, "/status", timeout=0.3)
        return True
    except (OSError, RuntimeError):
        return False


if __name__ == "__main__":
    main()
