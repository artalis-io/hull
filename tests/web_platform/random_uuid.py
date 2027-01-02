#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Native capability and v4 shape checks for crypto.randomUUID()."""
from pathlib import Path
import sys

from scheduling import run


if __name__ == "__main__":
    hull = Path(sys.argv[1]).resolve()
    if len(sys.argv) > 2 and sys.argv[2] == "--disabled":
        run(hull, "[]", 'check(typeof crypto === "object" && crypto.randomUUID === undefined);')
        print("RANDOM_UUID_DISABLED_PASS")
        raise SystemExit(0)
    run(hull, "[]", '''
    let denied = false;
    try { crypto.randomUUID(); } catch (e) { denied = e instanceof TypeError; }
    check(denied);
    ''')
    run(hull, '["hull/crypto@1"]', '''
    const id = crypto.randomUUID();
    check(/^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/.test(id));
    let badReceiver = false;
    try { crypto.randomUUID.call(null); }
    catch (e) { badReceiver = e instanceof TypeError; }
    check(badReceiver);
    ''')
    print("RANDOM_UUID_PASS")
