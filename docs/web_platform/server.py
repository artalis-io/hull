# Exploratory measurement only. Run inside a disposable source export.
import subprocess as s, socket, http.client, time, statistics, pathlib
if pathlib.Path('.git').exists() or pathlib.Path('server').exists():
    raise SystemExit('Use a fresh disposable source export without a server directory.')
for lang, code in [('js', 'import {app} from "hull:app";app.manifest({modules:["hull/http-server@1"]});\napp.get("/",(q,r)=>r.text("ok"));app.get("/s",async(q,r)=>{const a=r.stream(),b="x".repeat(16384);for(let i=0;i<64;i++)await a.write(b)})'), ('lua', 'app.manifest({modules={"hull/http-server@1"}})\napp.get("/",function(q,r) r:text("ok") end)\napp.get("/s",function(q,r) local a,b=r:stream(),string.rep("x",16384) for i=1,64 do a:write(b) end end)')]:
    f = pathlib.Path('server/app.' + lang)
    f.parent.mkdir(exist_ok=True)
    f.write_text(code)
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    t = time.monotonic()
    p = s.Popen(['build/hull', str(f), '-p', str(port)], stderr=open(lang + '.log', 'w'))

    def rss():
        return int(s.check_output(['ps', '-o', 'rss=', '-p', str(p.pid)]))
    try:
        for i in range(500):
            try:
                h = http.client.HTTPConnection('127.0.0.1', port, timeout=3)
                h.connect()
                break
            except OSError:
                time.sleep(0.005)
        print(lang, 'ready ms', round(1000 * (time.monotonic() - t), 2), 'idle KiB', rss())
        for path, n, size in [('/', 500, 2), ('/s', 20, 1048576)]:
            times = []
            for i in range(n):
                t = time.monotonic()
                h.request('GET', path)
                r = h.getresponse()
                assert r.status == 200 and len(r.read()) == size
                times.append(1000 * (time.monotonic() - t))
            print(path, statistics.median(times), sorted(times)[int(0.95 * n) - 1], n * 1000 / sum(times), rss())
    finally:
        p.terminate()
        p.wait(timeout=6)
