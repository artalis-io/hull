#!/usr/bin/env python3
"""A JS abort notification cannot send on a captured WS client."""

# SPDX-License-Identifier: AGPL-3.0-or-later

import argparse
import json
import signal
import socket
import subprocess
import tempfile
from pathlib import Path

from req_owner_socket import free_port, get, wait_until


def ready(port, proc):
    if proc.poll() is not None:
        raise RuntimeError(f"Hull exited {proc.returncode}")
    try:
        get(port, "/status", timeout=0.3)
        return True
    except (OSError, RuntimeError):
        return False


def status(port):
    state, count, events = get(port, "/status").split(";", 2)
    return state, int(count), events


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--hull", type=Path, required=True)
    parser.add_argument("--vm-thread", action="store_true")
    parser.add_argument("--expect-effects", action="store_true",
                        help="negative control: signed parent permits sends")
    args = parser.parse_args()
    port = free_port()
    report = {"mode": "vm-thread" if args.vm_thread else "event-loop"}
    with tempfile.TemporaryDirectory(prefix="hull-notify-js-ws-client-") as temp:
        root = Path(temp)
        app = root / "app.js"
        app.write_text('''
import { app } from "hull:app";
import { wsClient } from "hull:web:ws-client";
app.manifest({ modules: ["hull/http-server@1", "hull/web/ws-server@1",
                         "hull/web/ws-client@1", "hull/http-client@1",
                         "hull/log@1", "hull/timers@1"],
               hosts: ["127.0.0.1:PORT"] });
let client, opened = false;
const messages = [], events = [];
app.ws("/stream", { onMessage(c, msg) { messages.push(msg); } });
app.get("/status", (req, res) =>
  res.text((opened ? "open" : "closed") + ";" + messages.length + ";" + events.join(",")));
app.get("/setup", (req, res) => {
  client = wsClient.connect("ws://127.0.0.1:PORT/stream", {
    onOpen() { opened = true; },
  });
  res.text("setup");
});
app.get("/u", (req, res) => {
  let ok = true;
  try { client.send("u"); } catch (e) { ok = false; }
  events.push(ok ? "u-send" : "u-refused");
  res.text(ok ? "sent" : "refused");
});
app.get("/n", async (req, res) => {
  events.push("r-start");
  req.signal.onabort = () => {
    events.push("notify");
    let ok = true;
    try { client.send("text"); } catch (e) { ok = false; }
    events.push(ok ? "send-started" : "send-refused");
    ok = true;
    try { client.sendBinary("binary"); } catch (e) { ok = false; }
    events.push(ok ? "binary-started" : "binary-refused");
    ok = true;
    try { client.ping("ping"); } catch (e) { ok = false; }
    events.push(ok ? "ping-started" : "ping-refused");
  };
  await hull.sleep(5000);
  res.text("unexpected-n-completion");
});
'''.replace("PORT", str(port)))
        with (root / "server.log").open("w+") as log:
            cmd = [str(args.hull.resolve()), str(app), "-p", str(port), "-d", ":memory:"]
            if args.vm_thread:
                cmd.append("--vm-thread")
            proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)
            try:
                if not wait_until(lambda: ready(port, proc)):
                    raise RuntimeError("Hull did not start")
                report["setup"] = get(port, "/setup")
                if not wait_until(lambda: status(port)[0] == "open"):
                    raise RuntimeError("WebSocket client did not open")
                request = socket.create_connection(("127.0.0.1", port), timeout=3)
                request.sendall(b"GET /n HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
                if not wait_until(lambda: "r-start" in status(port)[2]):
                    raise RuntimeError("request did not start")
                request.close()
                if not wait_until(lambda: "ping-" in status(port)[2]):
                    raise RuntimeError("notification did not finish")
                n_count = 2 if args.expect_effects else 0
                if not wait_until(lambda: status(port)[1] >= n_count):
                    raise RuntimeError("notification frames did not arrive")
                report["n_messages"] = status(port)[1]
                report["u_result"] = get(port, "/u")
                if not wait_until(lambda: status(port)[1] >= n_count + 1):
                    raise RuntimeError("live U frame did not arrive")
                report["state"], report["messages"], report["events"] = status(port)
            finally:
                proc.send_signal(signal.SIGTERM)
                report["server_exit"] = proc.wait(timeout=5)
                log.flush()
                report["server_log"] = (root / "server.log").read_text()[-4000:]
    print(json.dumps(report, sort_keys=True))
    expected_events = "r-start,notify," + ",".join(
        f"{item}-{'started' if args.expect_effects else 'refused'}"
        for item in ("send", "binary", "ping")) + ",u-send"
    if (report.get("setup") != "setup" or report.get("state") != "open" or
            report.get("n_messages") != (2 if args.expect_effects else 0) or
            report.get("messages") != (3 if args.expect_effects else 1) or
            report.get("events") != expected_events or
            report.get("u_result") != "sent" or report.get("server_exit") != 0):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
