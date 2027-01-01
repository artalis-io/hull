#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""A Web-handler build without HL_ENABLE_WEB_REQUEST_STREAM keeps buffered routes."""
import http.client
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

APP = '''
import {app} from "hull:app";
app.manifest({modules:["hull/http-server@1"]});
app.post("/check", (req, res) => {
    res.text([typeof req.rawChunks, req.body].join("|"));
}, {rawStream:true});
'''

with tempfile.TemporaryDirectory() as directory:
    Path(directory, "app.js").write_text(APP)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    hull = str(Path(sys.argv[1]).resolve())
    proc = subprocess.Popen([hull, "app.js", "-p", str(port), "-d", ":memory:",
                             *sys.argv[2:]], cwd=directory)
    try:
        for _ in range(150):
            if proc.poll() is not None:
                raise RuntimeError("Hull exited before serving")
            try:
                conn = http.client.HTTPConnection("127.0.0.1", port, timeout=1)
                conn.request("POST", "/check", b"buffered")
                response = conn.getresponse()
                result = response.status, response.read()
                conn.close()
                assert result == (200, b"undefined|buffered"), result
                print("INCOMING_STREAM_DISABLED_PASS", flush=True)
                break
            except ConnectionRefusedError:
                time.sleep(.02)
        else:
            raise RuntimeError("server unavailable")
    finally:
        proc.terminate()
        proc.wait(timeout=10)
