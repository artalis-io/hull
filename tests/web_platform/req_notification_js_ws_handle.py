#!/usr/bin/env python3
"""A JS abort notification cannot send on a captured WS server handle."""

# SPDX-License-Identifier: AGPL-3.0-or-later

import argparse
import base64
import json
import os
import signal
import socket
import subprocess
import tempfile
from pathlib import Path

from req_owner_socket import free_port, get, wait_until


def open_websocket(port):
    peer = socket.create_connection(("127.0.0.1", port), timeout=3)
    key = base64.b64encode(os.urandom(16)).decode("ascii")
    peer.sendall(("GET /stream HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                  "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                  f"Sec-WebSocket-Key: {key}\r\n"
                  "Sec-WebSocket-Version: 13\r\n\r\n").encode("ascii"))
    head = b""
    while b"\r\n\r\n" not in head:
        part = peer.recv(1)
        if not part:
            raise RuntimeError("WebSocket peer closed during handshake")
        head += part
    if b" 101 " not in head:
        raise RuntimeError(f"WebSocket upgrade failed: {head!r}")
    return peer


def recv_frames(peer):
    peer.settimeout(0.3)
    frames = []
    try:
        while True:
            head = peer.recv(2)
            if not head:
                break
            while len(head) < 2:
                head += peer.recv(2 - len(head))
            opcode, size = head[0] & 15, head[1] & 127
            if size == 126:
                size = int.from_bytes(peer.recv(2), "big")
            elif size == 127:
                size = int.from_bytes(peer.recv(8), "big")
            if head[1] & 0x80:
                raise RuntimeError("server sent a masked frame")
            payload = b""
            while len(payload) < size:
                payload += peer.recv(size - len(payload))
            frames.append({"opcode": opcode, "payload": payload.decode("utf-8", "replace")})
    except socket.timeout:
        pass
    return frames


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
    parser.add_argument("--expect-effects", action="store_true",
                        help="negative control: parent permits WS sends from N")
    args = parser.parse_args()
    port = free_port()
    report = {"mode": "vm-thread" if args.vm_thread else "event-loop"}
    with tempfile.TemporaryDirectory(prefix="hull-notify-js-ws-handle-") as temp:
        root = Path(temp)
        app = root / "app.js"
        app.write_text('''
import { app } from "hull:app";
import { wsServer } from "hull:web:ws-server";
app.manifest({ modules: ["hull/http-server@1", "hull/web/ws-server@1",
                         "hull/log@1", "hull/timers@1"] });
let conn;
const events = [];
app.ws("/stream", {
  onOpen(c) { conn = c; },
  onClose(c) { if (conn === c) conn = undefined; },
});
app.get("/status", (req, res) =>
  res.text((conn ? "open" : "closed") + ";" + events.join(",")));
app.get("/u", (req, res) => {
  let ok = true;
  try { conn.send("u"); } catch (e) { ok = false; }
  events.push(ok ? "u-send" : "u-refused");
  res.text(ok ? "sent" : "refused");
});
app.get("/n", async (req, res) => {
  events.push("r-start");
  req.signal.onabort = () => {
    events.push("notify");
    let ok = true;
    try { conn.send("text"); } catch (e) { ok = false; }
    events.push(ok ? "send-started" : "send-refused");
    ok = true;
    try { conn.sendBinary("binary"); } catch (e) { ok = false; }
    events.push(ok ? "binary-started" : "binary-refused");
    ok = true;
    try { conn.ping("ping"); } catch (e) { ok = false; }
    events.push(ok ? "ping-started" : "ping-refused");
    ok = true;
    try { wsServer.broadcast("/stream", "broadcast"); } catch (e) { ok = false; }
    events.push(ok ? "broadcast-started" : "broadcast-refused");
  };
  await hull.sleep(5000);
  res.text("unexpected-n-completion");
});
''')
        with (root / "server.log").open("w+") as log:
            cmd = [str(args.hull.resolve()), str(app), "-p", str(port), "-d", ":memory:"]
            if args.vm_thread:
                cmd.append("--vm-thread")
            proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)
            peer = None
            try:
                if not wait_until(lambda: ready(port, proc)):
                    raise RuntimeError("Hull did not start")
                peer = open_websocket(port)
                if not wait_until(lambda: get(port, "/status").startswith("open;")):
                    raise RuntimeError("WebSocket did not open")
                request = socket.create_connection(("127.0.0.1", port), timeout=3)
                request.sendall(b"GET /n HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
                if not wait_until(lambda: "r-start" in get(port, "/status")):
                    raise RuntimeError("request did not start")
                request.close()
                if not wait_until(lambda: "broadcast-" in get(port, "/status")):
                    raise RuntimeError("notification did not finish")
                report["u_result"] = get(port, "/u")
                report["events"] = get(port, "/status")
                report["frames"] = recv_frames(peer)
            finally:
                if peer is not None:
                    peer.close()
                proc.send_signal(signal.SIGTERM)
                report["server_exit"] = proc.wait(timeout=5)
                log.flush()
                report["server_log"] = (root / "server.log").read_text()[-4000:]
    print(json.dumps(report, sort_keys=True))
    expected = "open;r-start,notify," + ",".join(
        f"{item}-{'started' if args.expect_effects else 'refused'}"
        for item in ("send", "binary", "ping", "broadcast")) + ",u-send"
    expected_frames = ([1, 2, 9, 1] if args.expect_effects else []) + [1]
    if (report.get("events") != expected or
            [f["opcode"] for f in report.get("frames", [])] != expected_frames or
            report.get("frames", [])[-1:][0]["payload"] != "u" or
            report.get("u_result") != "sent" or
            report.get("server_exit") != 0):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
