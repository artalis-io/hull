#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Real sockets and native timers. HULL_TEST_LIFECYCLE is required."""
import http.client
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

APP = """
import {app} from "hull:app";
app.manifest({modules:["hull/http-server@1","hull/timers@1"]});
let id, ticks=0, jobs=0, late=0, signal;
const web = handler => hullWebHandler("http://localhost", handler);
app.get("/stats", (_,r)=>r.json({...hull._testLifecycleStats(),ticks,jobs,late,aborted:signal?.aborted}));
app.get("/clear", (_,r)=>{ clearTimeout(id); r.text("ok"); });
app.get("/park",web(async req=>{
    signal=req.signal;
    id=setInterval(()=>{
        if (++ticks===3) {
            clearInterval(id);
            clearTimeout(id);
            queueMicrotask(()=>{ jobs++; setInterval(()=>late++,1000); });
        }
    },25);
    await hull.sleep(5000);
    return new Response("late");
}));
app.get("/finish",web(()=>{ setInterval(()=>late++,20); return new Response("ok"); }));
app.get("/fail",web(()=>{ setTimeout(()=>late++,20); throw Error("intentional"); }));
app.get("/repeat",web(async ()=>{
    let count=0;
    await new Promise(resolve=>{
        const current=setInterval(()=>{
            if (++count===3) {
                clearTimeout(current);
                setTimeout(resolve,5);
            }
        },5);
    });
    await new Promise(resolve=>setTimeout(resolve,5));
    return new Response(String(count));
}));
app.get("/abandon",web(async ()=>{
    await new Promise(resolve=>setTimeout(resolve,250));
    late++;
    return new Response("late");
}));
app.get("/nested",web(async ()=>{
    const result=await new Promise(resolve=>setTimeout(()=>{
        queueMicrotask(()=>{
            try { setTimeout(()=>resolve("ok"),5); }
            catch(e) { resolve(String(e)); }
        });
    },5));
    return new Response(result);
}));
app.get("/only",web(async ()=>{
    await new Promise(resolve=>setTimeout(resolve,10));
    return new Response("resumed");
}));
"""


def exercise(binary, flags):
    with tempfile.TemporaryDirectory() as tmp:
        Path(tmp,"app.js").write_text(APP)
        with socket.socket() as s:
            s.bind(("127.0.0.1",0))
            addr=s.getsockname()
        proc=subprocess.Popen([binary,"app.js","-d",":memory:","-p",str(addr[1]),*flags],
                              cwd=tmp,env=dict(os.environ,HULL_TEST_LIFECYCLE="1"))
        def get(path,status=200):
            c=http.client.HTTPConnection(*addr,timeout=3)
            try:
                c.request("GET",path)
                r=c.getresponse()
                data=r.read()
                assert r.status==status,(path,r.status,data)
                return data
            finally:
                c.close()
        def until(predicate):
            for _ in range(200):
                assert proc.poll() is None
                try:
                    state=json.loads(get("/stats"))
                    if predicate(state):
                        return state
                except ConnectionRefusedError:
                    pass
                time.sleep(.01)
            raise AssertionError(state)
        try:
            base=until(lambda s: s["webTimers"]==0)
            nested=get("/nested")
            assert nested==b"ok",nested
            get("/finish")
            get("/fail",500)
            with socket.create_connection(addr) as parked:
                parked.sendall(b"GET /park HTTP/1.1\r\nHost: localhost\r\n\r\n")
                until(lambda s:s["webTimers"]==1 and s["ticks"]==0)
                get("/clear")
                until(lambda s:s["jobs"]==1 and s["webTimers"]==1)
            end=until(lambda s:s["aborted"] and not s["notifications"] and not s["webTimers"])
            assert end["ticks"]==3 and end["late"]==0,end
            for key in ("runs","lives","jsConts","asyncCtxs","holds","staleActive"):
                assert end[key]==base[key],(key,base,end)
            assert end["livesMade"]-end["livesEnded"]==base["livesMade"]-base["livesEnded"]
            print("TIMER_SCOPE_PASS",flags,end,flush=True)
            data=get("/only")
            assert data==b"resumed",data
            assert get("/repeat")==b"3"
            with socket.create_connection(addr) as abandoned:
                abandoned.sendall(b"GET /abandon HTTP/1.1\r\nHost: localhost\r\n\r\n")
                until(lambda s:s["webTimers"]==1)
            until(lambda s:not s["webTimers"] and not s["notifications"])
            time.sleep(.3)
            final=json.loads(get("/stats"))
            assert final["late"]==0 and final["runs"]==0,final
            print("TIMER_DRIVER_PASS",flags,final,flush=True)
        finally:
            proc.terminate()
            assert proc.wait(8)==0


if __name__=="__main__":
    exercise(Path(sys.argv[1]).resolve(),sys.argv[2:])
