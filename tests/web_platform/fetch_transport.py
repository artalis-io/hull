#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Exercise Keel sockets and TLS with temporary test-only trust roots."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import os
import ssl
import subprocess
import sys
import tempfile
import threading


class Peer(BaseHTTPRequestHandler):
    def do_POST(self):
        # Do not consume the upload until the deadline has elapsed.
        self.server.upload.set()
        self.server.release.wait(3)
        self.connection.settimeout(2)
        try:
            while self.connection.recv(65536):
                pass
        except ConnectionResetError:
            pass
        self.server.upload_closed.set()

    def do_GET(self):
        self.server.received.set()
        if self.path == "/wait":
            self.connection.settimeout(3)
            try:
                if not self.connection.recv(1):
                    self.server.closed.set()
            except ConnectionResetError:
                self.server.closed.set()
            return
        if self.path == "/drop":
            return
        if self.path == "/redirect":
            self.send_response(302)
            self.send_header("Location", "http://denied.invalid/next")
        else:
            self.send_response(200)
        self.send_header("Content-Length", "9" if self.path == "/partial" else "2")
        self.end_headers()
        self.wfile.write(b"ok")


def certificate(name, host, ip):
    Path(name + ".cnf").write_text(f"""[req]
distinguished_name=dn
prompt=no
x509_extensions=ext
[dn]
CN={host}
[ext]
basicConstraints=critical,CA:TRUE
subjectAltName=DNS:{host},IP:{ip}
""")
    subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-nodes", "-x509",
                    "-days", "1", "-sha256", "-config", name + ".cnf",
                    "-keyout", name + ".key", "-out", name + ".crt"],
                   check=True, stderr=subprocess.PIPE)


def run(hull, tls, trusted, name):
    host = "127.0.0.1"
    with ThreadingHTTPServer(("127.0.0.1", 0), Peer) as server:
        server.closed = threading.Event()
        server.upload = threading.Event()
        server.upload_closed = threading.Event()
        server.release = threading.Event()
        server.received = threading.Event()
        if tls:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(name + ".crt", name + ".key")
            server.socket = ctx.wrap_socket(server.socket, server_side=True)
        origin = f"{'https' if tls else 'http'}://{host}:{server.server_port}"
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        success = trusted and name == "peer"
        Path("app.js").write_text('''import {app} from "hull:app";
app.manifest({modules:["hull/http-client@1"], hosts:["127.0.0.1","localhost"]});
app.main(async ctx => {
    const base = "ORIGIN";
    async function rejects(work) {
        try { await work(); } catch (e) { return e; }
        throw new Error("expected rejection");
    }
    if (SUCCESS) {
        if ((await (await fetch(base)).text()) !== "ok") throw new Error("echo");
        await rejects(() => fetch(base + "/drop"));
        await rejects(async () => (await fetch(base + "/partial")).text());
        const redirect = await fetch(base + "/redirect");
        if (redirect.status !== 302) throw new Error("redirect");
        await redirect.body.cancel();
        if (base.startsWith("http:")) {
            const upload = AbortSignal.timeout(300);
            const bytes = new Uint8Array(4 * 1024 * 1024);
            if (await rejects(() => fetch(base + "/upload", {
                signal:upload, method:"POST", body:bytes
            })) !== upload.reason) throw new Error("upload abort");
            const signal = AbortSignal.timeout(150);
            if (await rejects(() => fetch(base + "/wait", {signal})) !== signal.reason)
                throw new Error("abort reason");
        }
        if ((await (await fetch(base)).text()) !== "ok") throw new Error("recovery");
    } else await rejects(() => fetch(base));
    ctx.stdout.write("PASS\\n");
});
'''.replace("ORIGIN", origin).replace("SUCCESS", str(success).lower()))
        try:
            ca = name + ".crt" if trusted else "other.crt"
            result = subprocess.run([hull, "--ca-bundle", ca, "app.js"], timeout=12,
                                    check=True, stdout=subprocess.PIPE, text=True)
            if "PASS" not in result.stdout.splitlines():
                raise RuntimeError("application did not complete")
            server.release.set()
            if server.received.is_set() != success:
                raise RuntimeError("unexpected HTTP delivery")
            if not tls and (not server.upload.is_set() or not server.upload_closed.wait(3)):
                raise RuntimeError("upload was not started or remained open")
            if not tls and not server.closed.wait(1):
                raise RuntimeError("pre-header client remained open")
            print(origin, ca, "accepted" if success else "rejected", flush=True)
        finally:
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    hull = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as directory:
        os.chdir(directory)
        certificate("peer", "peer.test", "127.0.0.1")
        certificate("other", "other.test", "127.0.0.2")
        run(hull, False, True, "peer")
        run(hull, True, True, "peer")
        run(hull, True, False, "peer")
        run(hull, True, True, "other")
