#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
import http.client
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

APP = '''
import {app} from "hull:app";
app.manifest({modules:["hull/http-server@1","hull/timers@1"]});
const web = handler => hullWebHandler("https://service.test", handler);
let notified = 0, retained, nativeNotified = 0, nativeReason;
app.get("/native", (req,res) => res.text(retained ? [retained.aborted,retained.reason,notified].join(",") : "0"));
app.get("/observers", (_,res) => res.text([nativeNotified,nativeReason,retained?.aborted,retained?.reason].join(",")));
app.post("/echo/:id", web(async (req, context) => {
    if (!(req instanceof Request) || "params" in req || "ctx" in req)
        throw new Error("request authority");
    return new Response(await req.bytes(), {status:201, headers:{
        "x-url":req.url, "x-param":context.params.id, "x-test":req.headers.get("x-test")
    }});
}));
app.get("/empty", web(() => new Response(null, {status:204})));
app.get("/bad", web(() => ({})));
app.get("/framing", web(() => new Response("wrong", {headers:{"content-length":"5"}})));
const waitWeb = web(async req => {
    retained = req.signal;
    req.signal.addEventListener("abort", () => { notified++; });
    await hull.sleep(3000);
    return new Response("late");
});
app.get("/wait", waitWeb);
app.get("/wait-native", (req,res) => {
    req.signal.onabort = reason => { nativeNotified++; nativeReason = reason; };
    return waitWeb(req,res);
});
app.get("/wait-native-throw", (req,res) => {
    req.signal.onabort = reason => {
        nativeNotified++; nativeReason = reason;
        throw new Error("native observer failure");
    };
    return waitWeb(req,res);
});
app.get("/chunks/:mode", web((req, context) => {
    let n = 0;
    return new Response(new ReadableStream({
        pull(c) {
            if (context.params.mode === "early") throw new Error("before");
            if (n++ === 0) c.enqueue(new Uint8Array([0,255]));
            else if (context.params.mode === "late") throw new Error("after");
            else if (n <= 32) c.enqueue(new Uint8Array(32768));
            else c.close();
        }
    }, {highWaterMark:0}));
}));
'''


def exercise(hull, options, redirect=False):
    with tempfile.TemporaryDirectory() as directory:
        source = APP
        if redirect:
            source = source.replace('app.get("/empty",',
                'app.get("/redirect", web(() => Response.redirect("https://service.test/next", 303)));\n'
                'app.get("/empty",')
        Path(directory, "app.js").write_text(source)
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        def request(path, body=None):
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            try:
                conn.request("GET" if body is None else "POST", path, body,
                             {"Host": "untrusted.test", "X-Test": "value",
                              "X-Forwarded-Host": "proxy.test"})
                res = conn.getresponse()
                return res.status, res.headers, res.read()
            finally:
                conn.close()

        proc = subprocess.Popen([hull, "app.js", "-p", str(port), "-d", ":memory:", *options],
                                cwd=directory)
        try:
            for _ in range(150):
                if proc.poll() is not None:
                    raise RuntimeError("Hull exited")
                try:
                    if request("/native")[2] == b"0":
                        break
                except ConnectionRefusedError:
                    time.sleep(.02)
            else:
                raise RuntimeError("server unavailable")
            status, h, data = request("/echo/43?a=1&a=%20", b"a\0\xff")
            print(status, h, data[:60], flush=True)
            assert status == 201 and data == b"a\0\xff"
            assert h["x-url"] == "https://service.test/echo/43?a=1&a=%20"
            assert h["x-param"] == "43" and h["x-test"] == "value"
            if redirect:
                status, h, data = request("/redirect")
                assert status == 303 and h["location"] == "https://service.test/next" and data == b""
            assert request("/empty")[0] == 204
            assert request("/bad")[0] == 500
            assert request("/framing")[0] == 500
            assert request("/chunks/early")[0] == 500
            assert request("/chunks/ok")[2] == b"\0\xff" + bytes(31 * 32768)
            try:
                request("/chunks/late")
            except http.client.IncompleteRead as error:
                assert error.partial == b"\0\xff"
            else:
                raise AssertionError("late failure must truncate")
            with socket.create_connection(("127.0.0.1", port)) as peer:
                peer.sendall(b"GET /wait HTTP/1.1\r\nHost: local\r\n\r\n")
                time.sleep(.1)
            for _ in range(50):
                if request("/native")[2] == b"true,client_gone,0":
                    break
                time.sleep(.02)
            else:
                raise AssertionError(request("/native")[2])
            print("web_handler_audit50.native_observer_before_adapter", flush=True)
            with socket.create_connection(("127.0.0.1", port)) as peer:
                peer.sendall(b"GET /wait-native HTTP/1.1\r\nHost: local\r\n\r\n")
                time.sleep(.1)
            for _ in range(50):
                if request("/observers")[2] == b"1,client_gone,true,client_gone":
                    break
                time.sleep(.02)
            else:
                raise AssertionError(("web_handler_audit50.native_observer_before_adapter", request("/observers")[2]))
            print("web_handler_audit50.throwing_observer_still_aborts", flush=True)
            with socket.create_connection(("127.0.0.1", port)) as peer:
                peer.sendall(b"GET /wait-native-throw HTTP/1.1\r\nHost: local\r\n\r\n")
                time.sleep(.1)
            for _ in range(50):
                if request("/observers")[2] == b"2,client_gone,true,client_gone":
                    break
                time.sleep(.02)
            else:
                raise AssertionError(("web_handler_audit50.throwing_observer_still_aborts", request("/observers")[2]))
            print("WEB_HANDLER_PASS", options)
        finally:
            proc.terminate()
            proc.wait(timeout=10)


if __name__ == "__main__":
    options = sys.argv[2:]
    redirect = "--redirect" in options
    options = [option for option in options if option != "--redirect"]
    exercise(Path(sys.argv[1]).resolve(), options, redirect)
