"""Interleaved native CLI wall time including startup. No sandbox overrides."""
# SPDX-License-Identifier: AGPL-3.0-or-later
import json
import os
from pathlib import Path
import platform
import statistics
import subprocess
import sys
import tempfile
import time

binaries = [Path(p).resolve() for p in sys.argv[1:]]
if len(binaries) != 2:
    raise SystemExit("usage: encoder_perf.py disabled-hull enabled-hull")
cases = {"off": (0, ""), "on": (1, ""),
         "strict": (0, "encoding.utf8.encode(input).length"),
         "encode": (1, "e.encode(input).length"),
         "into": (1, "e.encodeInto(input,dest).written")}
samples = {key: [] for key in cases}
size = 10000 * len("Hull é 😀".encode())
with tempfile.TemporaryDirectory() as tmp:
    for key, (which, expr) in cases.items():
        app = Path(tmp, key)
        app.mkdir()
        code = 'import {app} from "hull:app";'
        if key == "strict":
            code += 'import {encoding} from "hull:encoding";app.manifest({modules:["hull/encoding@1"]});'
        else:
            code += 'app.manifest({});'
        code += 'app.main(()=>{'
        if expr:
            if which:
                code += 'const e=new TextEncoder();'
            if key == "into":
                code += 'const dest=new Uint8Array(32);'
            code += 'const input="Hull é 😀";let bytes=0;for(let i=0;i<10000;i++)bytes+=' + expr
            code += ';if(bytes!==' + str(size) + ')throw Error("wrong length");'
        (app / 'app.js').write_text(code + 'return 0;});')
    for i in range(22):
        for key in (cases if i % 2 else reversed(cases)):
            start = time.perf_counter_ns()
            p = subprocess.Popen([binaries[cases[key][0]], Path(tmp,key,'app.js')])
            _, status, usage = os.wait4(p.pid, 0)
            p.returncode = os.waitstatus_to_exitcode(status)
            if p.returncode:
                raise SystemExit(key + " failed")
            row = [(time.perf_counter_ns()-start)/1e6, usage.ru_maxrss / (1024 if sys.platform=="darwin" else 1),
                   (usage.ru_utime+usage.ru_stime)*1000]
            if i:
                samples[key].append(row)
    if sys.platform.startswith("linux"):
        # A Python parent's RSS can set a high-water floor across exec.
        # Measure a separate series from a small native parent. Keep the
        # timing samples independent of the additional launcher.
        for i in range(21):
            for key in (cases if i % 2 else reversed(cases)):
                usage = subprocess.check_output(
                    ["/usr/bin/time", "-f", "%M", binaries[cases[key][0]],
                     Path(tmp,key,'app.js')], stderr=subprocess.STDOUT, text=True)
                samples[key][i][1] = int(usage)
medians = {k:[round(statistics.median(col),3) for col in zip(*v)] for k,v in samples.items()}
print(json.dumps(dict(system=platform.platform(),bytes_per_workload=size,
    median_wall_ms_peak_KiB_cpu_ms=medians,
    p95_ms={k:round(sorted(row[0] for row in rows)[19],3) for k,rows in samples.items()},
    sizes=[[p.stat().st_size,(p.parent/'libhull_feature-js.a').stat().st_size] for p in binaries],
    samples=samples)))
