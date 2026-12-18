# Exploratory measurement only. Run inside a disposable source export.
import subprocess as s, re, json, time, statistics, pathlib, os
P = pathlib.Path
if P('.git').exists() or not P('probe').is_dir() or any(P('probe').iterdir()):
    raise SystemExit('Use a disposable source export with an empty probe directory.')
H = str(P('build/hull').resolve())

def run(lang, code):
    f = P('probe/app.' + lang)
    f.write_text(code)
    r = s.run([H, str(f)], capture_output=True, text=True, timeout=5)
    if r.returncode:
        return '!' + r.stderr.splitlines()[0][:155]
    return r.stdout
js = 'import {app} from "hull:app";'
inv = {}
for m in re.findall('^        \\.name = "([^"]+)"', P('src/hull/module_registry.c').read_text(), re.M):
    mod = '' if m == 'hull/app' else '"' + m + '@1"'
    j = run('js', js + 'import * as M from "' + m.replace('/', ':') + '";app.manifest({modules:[' + mod + ']});app.main(c=>{let a=[];function scan(o,p,d){if(d>3||!o||typeof o!=="object")return;for(let k of Object.keys(o)){a.push(p+k);scan(o[k],p+k+".",d+1)}}scan(M,"",0);c.stdout.write(a.sort().join(" "));return 0})')
    l = run('lua', 'app.manifest({modules={' + mod + '}}) local M=' + ('app' if not mod else 'require("' + m.replace('/', '.') + '")') + '\napp.main(function(c) local a={} local function scan(o,p,d) if d>3 or type(o)~="table" then return end for k,v in pairs(o) do a[#a+1]=p..k scan(v,p..k..".",d+1) end end scan(M,"",0) table.sort(a) c.stdout:write(table.concat(a," ")) return 0 end)')
    inv[m] = [j, l]
P('inventory.json').write_text(json.dumps(inv, indent=1))
print(run('js', js + 'app.manifest({});app.main(c=>{let b=new ArrayBuffer(8),v=new DataView(b,2,4);v.setUint16(0,0x1234);c.stdout.write(JSON.stringify([Object.getOwnPropertyNames(globalThis),Array.from(new Uint8Array(b)),typeof b.transfer,typeof b.resize,typeof Atomics.wait]));return 0})'))
for lang, base, loop in [('js', js + 'app.manifest({});app.main(async c=>{', 'for(let i=0;i<10000;i++)await 0;'), ('lua', 'app.manifest({}) app.main(function(c) ', '')]:
    for mode in ['empty', 'await', 'codec']:
        if lang == 'lua' and mode == 'await':
            continue
        code = base + (loop if mode == 'await' else '') + ('return 0})' if lang == 'js' else 'return 0 end)')
        if mode == 'codec':
            code = js + 'import {encoding} from "hull:encoding";app.manifest({modules:["hull/encoding@1"]});app.main(c=>{for(let i=0;i<10000;i++)encoding.utf8.encode("Hull é 😀");return 0})' if lang == 'js' else 'app.manifest({modules={"hull/encoding@1"}}) local e=require("hull.encoding") app.main(function(c) for i=1,10000 do e.utf8.encode("Hull é 😀") end return 0 end)'
        if run(lang, code).startswith('!'):
            print(run(lang, code))
            continue
        rows = []
        for i in range(21):
            t = time.perf_counter_ns()
            p = s.Popen([H, 'probe/app.' + lang], stdout=s.DEVNULL, stderr=s.DEVNULL)
            _, status, u = os.wait4(p.pid, 0)
            p.returncode = status
            assert not status
            rows.append([round((time.perf_counter_ns() - t) / 1000000.0, 3), u.ru_maxrss, round(1000 * (u.ru_utime + u.ru_stime), 3)])
        print(lang, mode, [statistics.median(c) for c in zip(*rows)], sorted((r[0] for r in rows))[19])
