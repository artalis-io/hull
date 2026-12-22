#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Exercise Keel sockets and TLS with temporary test-only trust roots."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile
import threading


class Peer(BaseHTTPRequestHandler):
    def do_GET(self):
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


def certificate(name, host):
    Path(name + ".cnf").write_text(f"""[req]
distinguished_name=dn
prompt=no
x509_extensions=ext
[dn]
CN={host}
[ext]
basicConstraints=critical,CA:TRUE
subjectAltName=DNS:{host},IP:127.0.0.1
""")
    subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-nodes", "-x509",
                    "-days", "1", "-sha256", "-config", name + ".cnf",
                    "-keyout", name + ".key", "-out", name + ".crt"],
                   check=True, stderr=subprocess.PIPE)


def run(hull, tls, trusted, host):
    with ThreadingHTTPServer(("127.0.0.1", 0), Peer) as server:
        server.closed = threading.Event()
        if tls:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain("peer.crt", "peer.key")
            server.socket = ctx.wrap_socket(server.socket, server_side=True)
        origin = f"{'https' if tls else 'http'}://{host}:{server.server_port}"
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        success = trusted and (not tls or host == "127.0.0.1")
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
            ca = "peer.crt" if trusted else "other.crt"
            result = subprocess.run([hull, "--ca-bundle", ca, "app.js"], timeout=12,
                                    check=True, stdout=subprocess.PIPE, text=True)
            if "PASS" not in result.stdout.splitlines():
                raise RuntimeError("application did not complete")
            if not tls and not server.closed.wait(1):
                raise RuntimeError("pre-header client remained open")
            print(origin, ca, "accepted" if success else "rejected", flush=True)
        finally:
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    import os
    hull = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as directory:
        os.chdir(directory)
        certificate("peer", "peer.test")
        certificate("other", "other.test")
        run(hull, False, True, "127.0.0.1")
        run(hull, True, True, "127.0.0.1")
        run(hull, True, False, "127.0.0.1")
        run(hull, True, True, "localhost")
