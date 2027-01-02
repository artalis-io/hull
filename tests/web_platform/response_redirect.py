#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Standalone Response.redirect semantics in the opt-in Fetch build."""
from pathlib import Path
import sys

from scheduling import run


if __name__ == "__main__":
    hull = Path(sys.argv[1]).resolve()
    if len(sys.argv) > 2 and sys.argv[2] == "--disabled":
        run(hull, "[]", 'check(typeof Response === "function" && Response.redirect === undefined);')
        print("RESPONSE_REDIRECT_DISABLED_PASS")
        raise SystemExit(0)
    run(hull, "[]", r'''
    function throws(fn, name) {
        try { fn(); } catch (e) { check(e.name === name); return; }
        throw new Error("expected " + name);
    }
    const r = Response.redirect("https://example.test/a/../next?q=1", 307);
    check(r.status === 307 && r.headers.get("location") === "https://example.test/next?q=1");
    check(r.body === null && r.url === "" && r.statusText === "");
    check(Response.redirect("https://example.test/").status === 302);
    throws(() => r.headers.set("location", "https://other.test/"), "TypeError");
    throws(() => r.headers.delete("location"), "TypeError");
    throws(() => r.clone().headers.set("location", "https://other.test/"), "TypeError");
    throws(() => Response.redirect("https://example.test/", 200), "RangeError");
    throws(() => Response.redirect("/relative"), "TypeError");
    ''')
    print("RESPONSE_REDIRECT_PASS")
