#!/usr/bin/env python3
"""Probe whether a Lua abort notification can survive a native wait."""

# SPDX-License-Identifier: AGPL-3.0-or-later

import argparse
import json
import signal
import socket
import subprocess
import tempfile
import time
from pathlib import Path

from req_owner_socket import free_port, get, wait_until


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--hull", type=Path, required=True)
    parser.add_argument("--vm-thread", action="store_true")
    parser.add_argument("--direct-yield", action="store_true",
                        help="probe an unowned coroutine.yield() in on_abort")
    parser.add_argument("--expect-yield", action="store_true",
                        help="negative control for a notification that can still yield")
    args = parser.parse_args()
    report = {"mode": "vm-thread" if args.vm_thread else "event-loop",
              "direct_yield": args.direct_yield}
    with tempfile.TemporaryDirectory(prefix="hull-notify-lua-") as temp:
        root = Path(temp)
        app = root / "app.lua"
        source = '''
app.manifest({ modules = { "hull/http-server@1", "hull/timers@1", "hull/log@1" } })
local events = {}
local function note(v) events[#events + 1] = v end
app.get("/status", function(req, res) res:text(table.concat(events, ",")) end)
app.get("/n", function(req, res)
  note("r-start")
  req:on_abort(function(reason)
    note("notify")
    hull.sleep(100)
    note("after-yield")
  end)
  hull.sleep(5000)
  res:text("unexpected-r-completion")
end)
'''
        if args.direct_yield:
            source = source.replace("hull.sleep(100)", "coroutine.yield()")
        app.write_text(source)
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
                report["request_started"] = wait_until(lambda: "r-start" in get(port, "/status"))
                n.close()
                report["notified"] = wait_until(lambda: "notify" in get(port, "/status"))
                report["after_yield"] = wait_until(lambda: "after-yield" in get(port, "/status"), 0.7)
                report["events"] = get(port, "/status")
            finally:
                proc.send_signal(signal.SIGTERM)
                report["server_exit"] = proc.wait(timeout=5)
                log.flush()
                report["server_log"] = (root / "server.log").read_text()[-4000:]
    print(json.dumps(report, sort_keys=True))
    ok = (report.get("request_started") and report.get("notified") and
          report.get("server_exit") == 0 and
          report.get("after_yield") == args.expect_yield)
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
