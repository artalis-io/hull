#!/usr/bin/env python3
"""A Lua abort notification cannot start outbound HTTP work."""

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
    with tempfile.TemporaryDirectory(prefix="hull-notify-lua-http-") as temp:
        root = Path(temp)
        app = root / "app.lua"
        app.write_text('''
app.manifest({ modules = { "hull/http-server@1", "hull/http-client@1",
                           "hull/web/ws-client@1", "hull/log@1", "hull/timers@1" },
               hosts = { "127.0.0.1" } })
local http = require("hull.http-client")
local ws = require("hull.web.ws-client")
local upstream = "http://127.0.0.1:UPSTREAM_PORT"
local events = {}
local function note(v) events[#events + 1] = v end
app.get("/status", function(req, res) res:text(table.concat(events, ",")) end)
app.get("/n", function(req, res)
  note("r-start")
  req:on_abort(function(reason)
    note("notify")
    local ok = pcall(function() http.get(upstream .. "/direct", { timeout_ms = 1000 }) end)
    note(ok and "direct-started" or "direct-refused")
    ok = pcall(function()
      coroutine.wrap(function() http.get(upstream .. "/direct", { timeout_ms = 1000 }) end)()
    end)
    note(ok and "nested-started" or "nested-refused")
    ok = pcall(function()
      ws.connect("ws://127.0.0.1:UPSTREAM_PORT/ws", {})
    end)
    note(ok and "ws-started" or "ws-refused")
    ok = pcall(function() http.async.get(upstream .. "/sync", { timeout_ms = 1000 }) end)
    note(ok and "async-started" or "async-refused")
  end)
  hull.sleep(5000)
  res:text("unexpected-n-completion")
end)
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
                if not wait_until(lambda: "r-start" in get(port, "/status")):
                    raise RuntimeError("handler did not start")
                n.close()
                if not wait_until(lambda: "async-" in get(port, "/status")):
                    raise RuntimeError("notification did not finish")
                time.sleep(0.2)
                report["events"] = get(port, "/status")
                with upstream.lock:
                    report["upstream_paths"] = list(upstream.paths)
            finally:
                proc.send_signal(signal.SIGTERM)
                report["server_exit"] = proc.wait(timeout=5)
                log.flush()
                report["server_log"] = (root / "server.log").read_text()[-4000:]
    upstream.shutdown()
    upstream.server_close()
    print(json.dumps(report, sort_keys=True))
    if not (report.get("events") ==
            "r-start,notify,direct-refused,nested-refused,ws-refused,async-refused" and
            report.get("upstream_paths") == [] and report.get("server_exit") == 0):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
