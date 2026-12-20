#!/usr/bin/env python3
"""An abort notification cannot start an outbound WebSocket handle."""

# SPDX-License-Identifier: AGPL-3.0-or-later

import argparse
import json
import signal
import socket
import subprocess
import tempfile
import threading
import time
from pathlib import Path

from req_notification_socket import Upstream
from req_owner_socket import free_port, get, wait_until


def ready(port, proc):
    if proc.poll() is not None:
        raise RuntimeError(f"Hull exited {proc.returncode}")
    try:
        get(port, "/status", timeout=0.3)
        return True
    except (OSError, RuntimeError):
        return False


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--hull", type=Path, required=True)
    parser.add_argument("--vm-thread", action="store_true")
    args = parser.parse_args()
    upstream = Upstream()
    threading.Thread(target=upstream.serve_forever, daemon=True).start()
    report = {"mode": "vm-thread" if args.vm_thread else "event-loop"}
    with tempfile.TemporaryDirectory(prefix="hull-notify-ws-") as temp:
        root = Path(temp)
        app = root / "app.js"
        app.write_text('''
import { app } from "hull:app";
import { wsClient } from "hull:web:ws-client";
app.manifest({ modules: ["hull/http-server@1", "hull/http-client@1",
                          "hull/web/ws-client@1", "hull/log@1", "hull/timers@1"],
               hosts: ["127.0.0.1"] });
const upstream = "ws://127.0.0.1:UPSTREAM_PORT/ws";
const events = [];
app.get("/status", (req, res) => res.text(events.join(",")));
app.get("/n", async (req, res) => {
  req.signal.onabort = () => {
    events.push("notify");
    try { wsClient.connect(upstream, {}); events.push("ws-started"); }
    catch (e) { events.push("ws-refused"); }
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
                if not wait_until(lambda: "ws-" in get(port, "/status")):
                    raise RuntimeError("notification did not run")
                time.sleep(0.2)
                report["events"] = get(port, "/status")
                with upstream.lock:
                    report["upstream_paths"] = list(upstream.paths)
            finally:
                proc.send_signal(signal.SIGTERM)
                try:
                    report["server_exit"] = proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    report["server_exit"] = proc.wait(timeout=5)
                log.flush()
                report["server_log"] = (root / "server.log").read_text()[-4000:]
    upstream.shutdown()
    upstream.server_close()
    print(json.dumps(report, sort_keys=True))
    if not (report.get("events") == "notify,ws-refused" and
            report.get("upstream_paths") == [] and report.get("server_exit") == 0):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
