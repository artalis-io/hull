"""Measure the pinned QuickJS string primitives after a normal JS build."""
# SPDX-License-Identifier: AGPL-3.0-or-later
import os
from pathlib import Path
import subprocess
import tempfile

source = Path("vendor/quickjs/quickjs.c").read_text()
for name, counter in [("malloc", "allocs"), ("realloc", "resizes")]:
    site = f"    return __js_{name}(&rt->malloc_ctx,"
    if source.count(site) != 1:
        raise SystemExit(f"Review changed QuickJS {name} path")
    source = source.replace(site, f"    {counter}++; requested += size;\n" + site)
with tempfile.TemporaryDirectory() as work:
    tmp = Path(work)
    (tmp / "measured_quickjs.c").write_text(source)
    binary = tmp / "cost"
    objs = [f"build/qjs_{name}.o" for name in ("libregexp", "libunicode", "cutils", "dtoa")]
    version = Path("vendor/quickjs/VERSION").read_text().strip()
    subprocess.run([os.environ.get("CC", "cc"), "-O2", "-std=gnu11", "-D_GNU_SOURCE",
                    f'-DCONFIG_VERSION="{version}"', "-Ivendor/quickjs", "-I", tmp,
                    Path(__file__).with_suffix(".c"), *objs, "-lm", "-lpthread",
                    "-o", binary], check=True)
    subprocess.run([binary], check=True)
