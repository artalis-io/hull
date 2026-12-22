#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Linux loopback qualification. Use only with the instrumented notebook."""
from concurrent.futures import ThreadPoolExecutor
from http.client import HTTPConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import math
import os
from pathlib import Path
import resource
import socket
import sqlite3
import statistics
import subprocess
import sys
import tempfile
import threading
import time

now = time.monotonic


def report(stage, **data):
    print(json.dumps(dict(stage=stage, **data)), flush=True)


class Stall(BaseHTTPRequestHandler):
    def setup(self):
        super().setup()
        if self.connection.recv(1, socket.MSG_PEEK) == b"\x16":
            self.server.tls.set()

    def log_message(self, *args):
        pass

    def do_GET(self):
        self.server.arrived.set()
        self.connection.settimeout(10)
        try:
            if not self.connection.recv(1):
                self.server.closed.set()
        except ConnectionResetError:
            self.server.closed.set()


def run(binary, seconds, upstream, directory, fixed):
    db = Path(directory, "notes.db")
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        addr = sock.getsockname()
    cookie = ""

    def call(path, body=None, status=200, session=None, kind="application/json"):
        c = HTTPConnection(*addr, timeout=10)
        try:
            c.request("POST" if body is not None else "GET", path, body,
                      {"Cookie":cookie if session is None else session, "Content-Type":kind})
            r = c.getresponse()
            data = r.read()
            assert r.status == status, (path, r.status, data[:150])
            return data, r.headers
        finally:
            c.close()

    def start():
        t = now()
        p = subprocess.Popen([binary,"--hull-p",str(addr[1]),"--hull-d",str(db)],
                             cwd=directory, env=dict(os.environ,HULL_TEST_LIFECYCLE="1"))
        try:
            for _ in range(300):
                assert p.poll() is None
                try:
                    call("/notes/1",status=401,session="")
                    report("startup",ms=1000*(now()-t),size=binary.stat().st_size)
                    return p
                except ConnectionRefusedError:
                    time.sleep(.01)
            raise TimeoutError("startup")
        except BaseException:
            p.kill()
            p.wait()
            raise

    def stats():
        metrics = json.loads(call("/stats")[0])
        root = Path("/proc",str(proc.pid))
        for line in (root/"status").read_text().splitlines():
            if line.startswith(("VmRSS:","VmHWM:","RssAnon:","RssFile:")):
                k,v,_ = line.split()
                metrics[k[:-1]] = int(v)
        try:
            metrics["fds"] = len(list((root/"fd").iterdir()))
        except PermissionError:
            # A non-dumpable server can still count its own descriptors.
            soft, _ = resource.getrlimit(resource.RLIMIT_NOFILE)
            assert 0 < soft <= 1024 and metrics["fdsBelow1024"] >= 0
            metrics["fds"] = metrics["fdsBelow1024"]
        metrics["dbBytes"] = db.stat().st_size
        return metrics

    def recovered(stage):
        for _ in range(200):
            m = stats()
            if (m["lives"] == 1 and m["livesMade"]-m["livesEnded"] == 1 and
                not any(m[k] for k in ("runs","holds","webTimers","signalTimers","notifications",
                                       "inTransaction","jsConts","asyncCtxs","httpInflight","mpReadBytes"))):
                report(stage, **m)
                return
            time.sleep(.02)
        raise AssertionError(m)

    def opened(path):
        c = socket.create_connection(addr,timeout=6)
        c.setsockopt(socket.SOL_SOCKET,socket.SO_RCVBUF,4096)
        c.sendall(f"GET {path} HTTP/1.1\r\nHost: localhost\r\nCookie: {cookie}\r\n\r\n".encode())
        return c

    def session():
        return call("/session",b"",201)[1]["Set-Cookie"].split(";")[0]

    title = b'{"title":"demo"}'
    kind = "multipart/form-data; boundary=probe"
    prefix = b'--probe\r\nContent-Disposition: form-data; name="file"; filename="a"\r\n\r\n'
    upload = prefix + b'x'*65536 + b'\r\n--probe--\r\n'
    writes = 1

    def batch(n, duration, stage):
        nonlocal writes
        def worker(seed):
            times = []
            count = 0
            while now() < deadline:
                i = 9 if fixed else (len(times)+seed)%10
                t = now()
                if i < 2:
                    call("/notes",title,201)
                    count += 1
                elif i == 2:
                    assert json.loads(call("/upload",upload,200,None,kind)[0])["bytes"] == 65536
                elif i == 3:
                    call("/notes/1",status=404,session=other)
                elif i == 4:
                    call("/rollback",b"",204)
                else:
                    assert json.loads(call("/notes/1")[0])["title"] == "demo"
                times.append((now()-t)*1000)
            return times,count
        with ThreadPoolExecutor(n) as pool:
            begin = now()
            deadline = begin+duration
            jobs = [pool.submit(worker,i) for i in range(n)]
            samples = []
            while now()<deadline:
                samples.append(stats())
                time.sleep(min(.5,max(0,deadline-now())))
            times = []
            for job in jobs:
                values,count = job.result()
                times.extend(values)
                writes += count
        elapsed = now()-begin
        times.sort()
        rate = len(times)/elapsed
        report(stage,concurrency=n,seconds=elapsed,completed=len(times),rps=rate,
               latency_ms={str(q):times[math.ceil(q*len(times)/100)-1] for q in (50,95,99)},
               median_rss_kib=statistics.median(m["VmRSS"] for m in samples),samples=samples)
        recovered("after-"+stage)
        return rate

    proc = start()
    try:
        cookie = session()
        other = session()
        call("/notes",title,201)
        call("/notes/1",status=404,session=other)
        call("/rollback",b"",204)
        call("/upload",prefix+b'x'*65537+b'\r\n--probe--\r\n',413,None,kind)
        recovered("baseline")
        if fixed:
            batch(2,2,"warmup")
            rates = [batch(4,seconds,f"fixed-{i}") for i in range(3)]
            report("fixed",mean=statistics.mean(rates),sd=statistics.stdev(rates))
            return
        call("/tls",status=502)
        assert upstream.tls.wait(2), "missing TLS handshake on plaintext test origin"
        report("rejected-tls")
        t = now()
        call("/deadline",status=504)
        assert upstream.arrived.is_set() and upstream.closed.wait(2)
        elapsed = now()-t
        assert .05 < elapsed < 2,elapsed
        report("deadline",ms=1000*elapsed)
        t = now()
        with HTTPConnectionContext(addr,cookie) as stream:
            assert stream.status==200 and stream.read(1)==b'\0'
            first = (now()-t)*1000
            assert stream.read()==bytes(4194303)
        report("stream",first_byte_ms=first)
        with opened("/large") as slow:
            assert slow.recv(100).startswith(b"HTTP/1.1 200")
            time.sleep(.3)
            report("slow-reader",**stats())
        recovered("after-stream")
        with opened("/full"):
            for _ in range(100):
                if stats()["webTimers"]==1024:
                    break
                time.sleep(.01)
            call("/admission",status=503)
            report("overload",**stats())
        recovered("after-overload")
        call("/admission",status=204)
        batch(2,2,"warmup")
        for n in (4,16):
            rates = [batch(n,seconds,f"load-{n}-{i}") for i in range(3)]
            report("variation",n=n,mean=statistics.mean(rates),sd=statistics.stdev(rates))
        upstream.arrived.clear()
        upstream.closed.clear()
        with opened("/export"), opened("/full"):
            assert upstream.arrived.wait(2)
            time.sleep(.1)
            pending = stats()
            report("before-shutdown",**pending)
            assert pending["webTimers"]==1024 and pending["httpInflight"]>0,pending
            t = now()
            proc.terminate()
            assert proc.wait(9)==0
            report("drained",ms=1000*(now()-t))
            assert upstream.closed.wait(2)
        with sqlite3.connect(db) as con:
            assert con.execute("PRAGMA integrity_check").fetchall()==[("ok",)]
            assert con.execute("SELECT COUNT(*) FROM notes").fetchone()==(writes,)
            assert con.execute("SELECT COUNT(*) FROM notes WHERE owner='probe'").fetchone()==(0,)
        con.close()
        proc = start()
        assert json.loads(call("/notes/1")[0])["title"]=="demo"
        call("/notes/1",status=404,session=other)
        recovered("restart")
        report("pass",committed=writes)
    finally:
        if proc.poll() is None:
            proc.terminate()
            assert proc.wait(9)==0


class HTTPConnectionContext:
    def __init__(self, addr, cookie):
        self.conn = HTTPConnection(*addr, timeout=10)
        self.cookie = cookie

    def __enter__(self):
        self.conn.request("GET","/large",headers={"Cookie":self.cookie})
        return self.conn.getresponse()

    def __exit__(self, *exc):
        self.conn.close()


if __name__=="__main__":
    fixed = sys.argv[3:]==["--fixed"]
    with tempfile.TemporaryDirectory() as tmp, ThreadingHTTPServer(("127.0.0.1",0 if fixed else 17863),Stall) as up:
        up.tls = threading.Event()
        up.arrived = threading.Event()
        up.closed = threading.Event()
        threading.Thread(target=up.serve_forever,daemon=True).start()
        run(Path(sys.argv[1]).resolve(),int(sys.argv[2]),up,tmp,fixed)
