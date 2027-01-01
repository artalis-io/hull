#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Loopback control for buffered Web-handler form bodies."""
import http.client
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

APP = '''
import {app} from "hull:app";
app.manifest({modules:["hull/http-server@1"]});
app.post("/form", hullWebHandler("http://service.test", async request => {
    try {
        const form = await request.formData();
        const file = form.get("file");
        return Response.json({names:form.getAll("name"),
            file:file ? {name:file.name, bytes:Array.from(await file.bytes())} : null});
    } catch (error) {
        return Response.json({error:error.name}, {status:400});
    }
}));
'''


def exercise(hull):
    with tempfile.TemporaryDirectory() as directory:
        Path(directory, "app.js").write_text(APP)
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        proc = subprocess.Popen([hull, "app.js", "-p", str(port), "-d", ":memory:"],
                                cwd=directory)
        try:
            def post(content_type, body):
                conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                try:
                    conn.request("POST", "/form", body, {"Content-Type": content_type})
                    response = conn.getresponse()
                    return response.status, json.loads(response.read())
                finally:
                    conn.close()

            for _ in range(150):
                if proc.poll() is not None:
                    raise RuntimeError("Hull exited before serving")
                try:
                    post("application/x-www-form-urlencoded", b"")
                    break
                except ConnectionRefusedError:
                    time.sleep(.02)
            else:
                raise RuntimeError("server unavailable")

            status, data = post("application/x-www-form-urlencoded",
                                b"name=first&name=second")
            assert status == 200 and data == {"names": ["first", "second"], "file": None}
            boundary = b"test-boundary"
            body = (b"--" + boundary + b'\r\nContent-Disposition: form-data; name="name"\r\n\r\n'
                    b"binary\r\n--" + boundary +
                    b'\r\nContent-Disposition: form-data; name="file"; filename="a.bin"\r\n'
                    b"Content-Type: application/octet-stream\r\n\r\n\0\xff\r\n--" + boundary + b"--\r\n")
            status, data = post("multipart/form-data; boundary=test-boundary", body)
            assert status == 200 and data == {"names": ["binary"],
                                              "file": {"name": "a.bin", "bytes": [0, 255]}}
            status, data = post("multipart/form-data; boundary=test-boundary", body[:-8])
            assert status == 400 and data == {"error": "TypeError"}
            print("FORM_DATA_HANDLER_PASS", flush=True)
        finally:
            proc.terminate()
            proc.wait(timeout=10)


if __name__ == "__main__":
    exercise(str(Path(sys.argv[1]).resolve()))
