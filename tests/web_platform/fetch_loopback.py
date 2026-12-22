#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Run the native Fetch assertions against the real Hull CLI and loopback."""
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


class Echo(BaseHTTPRequestHandler):
    def do_POST(self):
        if self.path not in ("/echo", "/form", "/large"):
            return self.send_error(404)
        if self.path == "/form" and not self.headers.get_boundary():
            return self.send_error(400)
        data = self.rfile.read(int(self.headers["Content-Length"]))
        self.respond(len(data))
        self.wfile.write(data)

    def respond(self, length):
        self.send_response(201)
        self.send_header("Content-Length", str(length))
        self.send_header("X-Test", "fixture")
        self.send_header("Set-Cookie", "a=b")
        self.end_headers()

    def do_GET(self):
        if self.path == "/late/stall":
            time.sleep(0.2)
        elif self.path != "/stall":
            return self.send_error(404)
        # Withhold the advertised byte until the client closes or times out.
        try:
            self.respond(1)
            self.connection.settimeout(5)
            self.connection.recv(1)
        except (BrokenPipeError, ConnectionResetError):
            # An aborted request can reset the socket before headers arrive.
            return


def application(port):
    source = Path(__file__).with_name("fetch_native.js").read_text()
    source = source.replace("http://example.test", f"http://127.0.0.1:{port}")
    return '''import {app} from "hull:app";
app.manifest({modules:["hull/http-client@1"], hosts:["127.0.0.1"]});
app.main(async ctx => {
    await (
''' + source + '''
    );
    ctx.stdout.write("FETCH_LOOPBACK_PASS\\n");
});
'''


def main():
    hull = Path(sys.argv[1] if len(sys.argv) > 1 else "build/hull").resolve()
    with tempfile.TemporaryDirectory() as directory, ThreadingHTTPServer(("127.0.0.1", 0), Echo) as server:
        Path(directory, "app.js").write_text(application(server.server_port))
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            result = subprocess.run([hull, "app.js"], cwd=directory, timeout=20,
                                    stdout=subprocess.PIPE, text=True, check=True)
            print(result.stdout, end="")
            if "FETCH_LOOPBACK_PASS" not in result.stdout.splitlines():
                raise SystemExit("Hull exited before Fetch checks completed")
        finally:
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    main()
