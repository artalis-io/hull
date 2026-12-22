#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Native app-level checks with and without the manifest entries."""
from scheduling import run
from pathlib import Path
import sys


if __name__ == "__main__":
    hull = Path(sys.argv[1]).resolve()
    run(hull, "[]", """
    let refused = 0;
    for (const call of [() => atob(""), () => btoa(""), () => performance.now(),
                        () => crypto.getRandomValues(new Uint8Array(4))]) {
        try { call(); } catch (e) { if (e instanceof TypeError) refused++; }
    }
    check(refused === 4);
    """)
    run(hull, '["hull/crypto@1","hull/time@1","hull/encoding@1","hull/timers@1"]', r"""
    const t = performance.now();
    await new Promise(resolve => setTimeout(resolve, 10));
    check(performance.now() > t);
    function throws(fn, name) {
        try { fn(); } catch (e) { check(e.name === name); return; }
        throw new Error("expected " + name);
    }
    check(atob("") === "" && btoa("") === "");
    check(atob(" Z\nh== ") === "f" && atob("Zm9") === "fo");
    check(btoa("\x00\xff") === "AP8=");
    let bytes = "";
    for (let i=0; i<256; ++i) bytes += String.fromCharCode(i);
    check(atob(btoa(bytes)) === bytes);
    for (const s of ["A","a===","AA=","A_AA","AA\u00a0","=a=="])
        throws(() => atob(s), "InvalidCharacterError");
    throws(() => btoa("\u0100"), "InvalidCharacterError");
    const a = new Uint8Array(70);
    const v = new Uint32Array(a.buffer,4,16);
    check(crypto.getRandomValues(v) === v);
    check(!a[3] && !a[68] && a.some(x => x));
    crypto.getRandomValues(new Uint8Array(0));
    crypto.getRandomValues(new Uint8Array(65536));
    throws(() => crypto.getRandomValues(new Uint8Array(65537)), "QuotaExceededError");
    throws(() => crypto.getRandomValues(new Float64Array(4)), "TypeMismatchError");
    throws(() => crypto.getRandomValues(new DataView(a.buffer)), "TypeMismatchError");
    """)
    print("UTILITIES_PASS")
