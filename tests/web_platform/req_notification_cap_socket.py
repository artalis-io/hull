#!/usr/bin/env python3
"""Exercise the request notification reservation boundary (test cap = 2)."""

# SPDX-License-Identifier: AGPL-3.0-or-later

import argparse
import json
import os
import signal
import socket
import subprocess
import tempfile
import time
from pathlib import Path

from req_owner_socket import free_port, get, wait_until


def open_request(port, path):
    sock = socket.create_connection(("127.0.0.1", port), timeout=3)
    sock.sendall(f"GET {path} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n".encode())
    return sock


def body(port, path):
    return get(port, path).strip()


def ready(port, process):
    if process.poll() is not None:
        raise RuntimeError(f"Hull exited {process.returncode}")
    try:
        return body(port, "/status") == ""
    except (OSError, RuntimeError):
        return False


def run(hull, rt, root):
    source = {
        "js": '''
import { app } from "hull:app";
app.manifest({ modules: ["hull/http-server@1", "hull/timers@1"] });
const seen = [];
app.get("/status", (q, r) => r.text(seen.join(",")));
app.get("/stats", (q, r) => r.json(hull._testLifecycleStats()));
app.get("/watch/:name", async (q, r) => {
  const name = q.params.name;
  q.signal.onabort = () => seen.push("abort:" + name);
  seen.push("armed:" + name);
  await hull.sleep(10000);
  r.text("unexpected");
});
app.get("/try", (q, r) => {
  let callback = "accepted", promise = "accepted";
  try { q.signal.onabort = () => seen.push("try"); }
  catch (e) { callback = e.name; }
  try { void q.signal.promise; }
  catch (e) { promise = e.name; }
  r.text(callback + "/" + promise);
});
app.get("/rejected-wait", async (q, r) => {
  try { q.signal.onabort = () => seen.push("BAD:rejected-notify"); }
  catch (e) { seen.push("rejected-start:" + e.name); }
  await hull.sleep(10000);
  seen.push("BAD:rejected-resume");
  r.text("unexpected");
});
''',
        "lua": '''
app.manifest({ modules = { "hull/http-server@1", "hull/timers@1" } })
local seen = {}
app.get("/status", function(q, r) r:text(table.concat(seen, ",")) end)
app.get("/stats", function(q, r)
  collectgarbage("collect"); collectgarbage("collect")
  r:json(hull._test_lifecycle_stats())
end)
app.get("/watch/:name", function(q, r)
  local name = q.params.name
  q:on_abort(function() table.insert(seen, "abort:" .. name) end)
  table.insert(seen, "armed:" .. name)
  hull.sleep(10000)
  r:text("unexpected")
end)
app.get("/try", function(q, r)
  local ok = pcall(function() q:on_abort(function() table.insert(seen, "try") end) end)
  r:text(ok and "accepted" or "rejected")
end)
app.get("/rejected-wait", function(q, r)
  local ok = pcall(function() q:on_abort(function() table.insert(seen, "BAD:rejected-notify") end) end)
  table.insert(seen, ok and "BAD:accepted" or "rejected-start")
  hull.sleep(10000)
  table.insert(seen, "BAD:rejected-resume")
  r:text("unexpected")
end)
''',
    }[rt]
    app = root / f"app.{rt}"
    app.write_text(source)
    port = free_port()
    log_path = root / f"server-{rt}.log"
    clients = []
    with log_path.open("w+") as log:
        process = subprocess.Popen(
            [str(hull), str(app), "-p", str(port), "-d", ":memory:"],
            env=dict(os.environ, HULL_TEST_LIFECYCLE="1"),
            stdout=log, stderr=subprocess.STDOUT,
        )
        try:
            assert wait_until(lambda: ready(port, process))
            for name in ("a", "b"):
                clients.append(open_request(port, f"/watch/{name}"))
                assert wait_until(lambda: f"armed:{name}" in body(port, "/status"))
            saturated = body(port, "/try")
            assert saturated == ("RangeError/RangeError" if rt == "js" else "rejected"), saturated
            clients.pop(0).close()
            assert wait_until(lambda: "abort:a" in body(port, "/status")), body(port, "/status")
            recovered = body(port, "/try")
            assert recovered == ("accepted/accepted" if rt == "js" else "accepted"), recovered
            # Repeated boundary: b still owns one reservation; c takes the other.
            clients.append(open_request(port, "/watch/c"))
            assert wait_until(lambda: "armed:c" in body(port, "/status"))
            repeated = body(port, "/try")
            assert repeated == saturated, repeated
            rejected = open_request(port, "/rejected-wait")
            assert wait_until(lambda: "rejected-start" in body(port, "/status"))
            rejected.close()
            if not wait_until(lambda: json.loads(body(port, "/stats"))["lives"] == 3):
                raise AssertionError(f"rejected cleanup: {body(port, '/stats')}; {body(port, '/status')}")
            assert "BAD:" not in body(port, "/status")
            clients.pop(0).close()  # b
            clients.pop(0).close()  # c
            assert wait_until(lambda: all(f"abort:{x}" in body(port, "/status") for x in ("a", "b", "c")))
            assert wait_until(lambda: json.loads(body(port, "/stats"))["lives"] == 1)
            seen = body(port, "/status")
            assert "BAD:" not in seen, seen
            # Shutdown while two accepted observers are outstanding.
            clients.extend((open_request(port, "/watch/d"), open_request(port, "/watch/e")))
            assert wait_until(lambda: all(f"armed:{x}" in body(port, "/status") for x in ("d", "e")))
            assert body(port, "/try") == saturated
            start = time.monotonic()
            process.send_signal(signal.SIGTERM)
            # The documented default graceful drain is 5 s; allow process
            # teardown after that bound before declaring a shutdown failure.
            assert process.wait(timeout=8) == 0
            return {"runtime": rt, "saturation": saturated, "recovery": recovered,
                    "repeat": repeated, "shutdown": "clean", "shutdown_s": round(time.monotonic() - start, 3),
                    "seen": seen}
        finally:
            for client in clients:
                client.close()
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
            log.flush()
            log_text = log_path.read_text()
            assert "AddressSanitizer" not in log_text and "Assertion" not in log_text, log_text[-2000:]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--hull", type=Path, required=True)
    parser.add_argument("--runtime", choices=("js", "lua"))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="hull-notify-cap-") as temp:
        for rt in ((args.runtime,) if args.runtime else ("js", "lua")):
            print(json.dumps(run(args.hull.resolve(), rt, Path(temp)), sort_keys=True))


if __name__ == "__main__":
    main()
