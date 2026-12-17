"""Collect real dispatch objects that cannot be observed by walking exports."""
# SPDX-License-Identifier: AGPL-3.0-or-later
import http.client
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

APP = r'''
import { app } from "hull:app";
app.manifest({modules:["hull/http-server@1"]});
let middleware, first;
function describe(value) {
    const keys = {};
    for (let obj = value; obj && obj !== Object.prototype; obj = Object.getPrototypeOf(obj)) {
        for (const key of Reflect.ownKeys(obj)) {
            if (typeof key !== "string") throw Error("unreviewed symbol " + String(key));
            if (Object.hasOwn(keys, key)) continue;
            const d = Object.getOwnPropertyDescriptor(obj, key);
            keys[key] = d.get ? (d.set ? "accessor" : "getter") :
                typeof d.value === "function" ? "function" : d.writable ? "data" : "readonly";
        }
    }
    return keys;
}
app.use("*", "/*", (req) => { middleware = describe(req); return 0; });
function capture(req, res) {
    const signal = req.signal;
    if (req.state !== "active" || signal.reason !== undefined || signal.aborted ||
        signal.onabort !== null || signal !== req.signal || signal.promise !== signal.promise)
        throw Error("unexpected initial lifecycle");
    if (first && first.state !== "completed") throw Error("stale request state");
    if (!first) first = req;
    res.text(JSON.stringify({middleware, request:describe(req), signal:describe(signal)}));
}
app.get("/ordinary", capture);
app.post("/binary", capture);
app.post("/multipart", capture, {multipart:{}});
'''


def produce(binary, root):
    (root / "app.js").write_text(APP)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    process = subprocess.Popen([binary, "app.js", "-p", str(port)], cwd=root)
    try:
        for _ in range(500):
            if process.poll() is not None:
                raise RuntimeError("receiver fixture exited before readiness")
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=1):
                    break
            except OSError:
                time.sleep(0.01)
        else:
            raise TimeoutError("receiver fixture did not start")
        results = {}
        for label, body, kind in [
            ("ordinary", None, "text/plain"),
            ("binary", b"\xff", "application/octet-stream"),
            ("multipart", b"--x\r\nContent-Disposition: form-data; name=\"f\"\r\n\r\n1\r\n--x--\r\n",
             "multipart/form-data; boundary=x"),
        ]:
            client = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            try:
                client.request("GET" if body is None else "POST", "/" + label, body,
                               {"Content-Type": kind})
                response = client.getresponse()
                if response.status != 200:
                    raise RuntimeError(f"{label} failed: HTTP {response.status}")
                results[label] = json.loads(response.read())
            finally:
                client.close()
        return results
    finally:
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
                raise


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        print(json.dumps(produce(Path(sys.argv[1]).resolve(), Path(work)), sort_keys=True))
