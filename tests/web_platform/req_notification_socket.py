#!/usr/bin/env python3
"""Probe native async admission from a terminal request's notification."""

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

from req_owner_socket import free_port, get, wait_until


class Upstream(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self):
        self.paths = []
        self.lock = threading.Lock()
        super().__init__(("127.0.0.1", 0), Handler)


class Handler(socketserver.BaseRequestHandler):
    def handle(self):
        data = self.request.recv(4096)
        path = data.split(b" ")[1].decode() if b" " in data else "?"
        with self.server.lock:
            self.server.paths.append(path)
        if path == "/direct":
            self.request.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok")
            return
        self.request.settimeout(30)
        try:
            while self.request.recv(4096):
                pass
        except OSError:
            pass


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--hull", type=Path, required=True)
    parser.add_argument("--vm-thread", action="store_true")
    parser.add_argument("--expect-accepted", action="store_true",
                        help="negative control for a candidate that still permits notification effects")
    args = parser.parse_args()
    upstream = Upstream()
    threading.Thread(target=upstream.serve_forever, daemon=True).start()
    report = {"mode": "vm-thread" if args.vm_thread else "event-loop"}
    with tempfile.TemporaryDirectory(prefix="hull-notify-") as temp:
        root = Path(temp)
        app = root / "app.js"
        app.write_text('''
import { app } from "hull:app";
import { httpClient } from "hull:http-client";
app.manifest({ modules: ["hull/http-server@1", "hull/http-client@1", "hull/log@1", "hull/timers@1"], hosts: ["127.0.0.1"] });
const upstream = "http://127.0.0.1:UPSTREAM_PORT";
const events = [];
app.get("/status", (req, res) => res.text(events.join(",")));
app.get("/n", async (req, res) => {
  req.signal.onabort = () => {
    events.push("notify");
    try { httpClient.get(upstream + "/direct", { timeoutMs: 1000 }); events.push("direct-started"); }
    catch (e) { events.push("direct-refused"); }
    try { httpClient.async.get(upstream + "/sync", { timeoutMs: 20000 }); events.push("sync-started"); }
    catch (e) { events.push("sync-refused"); }
    Promise.resolve().then(() => {
      events.push("notify-job");
      try { httpClient.async.get(upstream + "/job", { timeoutMs: 20000 }); events.push("job-started"); }
      catch (e) { events.push("job-refused"); }
    });
  };
  await hull.sleep(5000);
  res.text("unexpected-n-completion");
});
'''.replace("UPSTREAM_PORT", str(upstream.server_address[1])))
        port = free_port()
        with (root / "server.log").open("w+") as log:
            cmd = [str(args.hull.resolve()), str(app), "-p", str(port), "-d", ":memory:"]
            if args.vm_thread:
                cmd.append("--vm-thread")
            proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)
            try:
                if not wait_until(lambda: ready(port, proc)):
                    raise RuntimeError("Hull did not start")
                n = socket.create_connection(("127.0.0.1", port), timeout=3)
                n.sendall(b"GET /n HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
                time.sleep(0.1)
                n.close()
                report["notified"] = wait_until(lambda: "notify" in get(port, "/status"))
                time.sleep(0.3)
                report["events"] = get(port, "/status")
                with upstream.lock:
                    report["upstream_paths"] = sorted(upstream.paths)
            finally:
                proc.send_signal(signal.SIGTERM)
                report["server_exit"] = proc.wait(timeout=5)
                log.flush()
                report["server_log"] = (root / "server.log").read_text()[-4000:]
    upstream.shutdown()
    upstream.server_close()
    print(json.dumps(report, sort_keys=True))
    if not args.expect_accepted:
        ok = (report.get("notified") and "direct-refused" in report.get("events", "")
              and "sync-refused" in report.get("events", "")
              and "job-started" not in report.get("events", "")
              and not report.get("upstream_paths") and report.get("server_exit") == 0)
    else:
        ok = (report.get("notified") and report.get("upstream_paths")
              and report.get("server_exit") == 0)
    if not ok:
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
