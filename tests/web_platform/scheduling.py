#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Native task and microtask checks, without installing harness shims."""
from pathlib import Path
import subprocess
import sys
import tempfile


def run(binary, modules, body):
    with tempfile.TemporaryDirectory() as tmp:
        Path(tmp, "app.js").write_text('''import {app} from "hull:app";
app.manifest({modules:MODULES});
app.main(async ctx => {
    function check(ok) { if (!ok) throw new Error("scheduling assertion failed"); }
    BODY
    ctx.stdout.write("PASS\\n");
});
'''.replace("MODULES", modules).replace("BODY", body))
        proc = subprocess.run([binary, "app.js"], cwd=tmp, timeout=8,
                              stdout=subprocess.PIPE, text=True, check=True)
        if "PASS" not in proc.stdout.splitlines():
            raise RuntimeError("application did not complete")


if __name__ == "__main__":
    hull = Path(sys.argv[1]).resolve()
    run(hull, "[]", """
    let refused = false;
    try { setTimeout(() => {}, 1); } catch (e) { refused = e instanceof TypeError; }
    check(refused);
    let value = 0;
    queueMicrotask(() => { value++; });
    await Promise.resolve();
    check(value === 1);
    """)
    run(hull, '["hull/timers@1"]', """
    const order = [];
    let refused = 0;
    for (const fn of [setTimeout, setInterval, queueMicrotask]) {
        try { fn("bad"); } catch (e) { if (e instanceof TypeError) refused++; }
    }
    check(refused === 3);
    const canceled = setTimeout(() => order.push("canceled"), 0);
    clearInterval(canceled);
    clearTimeout(canceled);
    await new Promise(resolve => {
        setTimeout((a,b) => { order.push(a+b); resolve(); }, 0, 2, 3);
        queueMicrotask(() => { order.push(1); queueMicrotask(() => order.push(3)); });
        Promise.resolve().then(() => order.push(2));
    });
    check(order.join() === "1,2,3,5");
    let ticks = 0;
    await new Promise(resolve => {
        const id = setInterval(() => {
            if (++ticks === 3) { clearTimeout(id); resolve(); }
        }, 2);
    });
    const ids = [];
    try { for (let i=0; i<1025; ++i) ids.push(setTimeout(() => {}, 60000)); }
    catch (e) { check(e instanceof RangeError); }
    check(ids.length === 1024);
    ids.forEach(clearTimeout);
    await new Promise(resolve => setTimeout(resolve, 10));
    check(ticks === 3);
    setInterval(() => {}, 60000);
    """)
    print("SCHEDULING_PASS")
