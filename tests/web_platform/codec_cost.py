"""Measure the pinned QuickJS string primitives after a normal JS build."""
# SPDX-License-Identifier: AGPL-3.0-or-later
import os
import sys
from pathlib import Path
import subprocess
import tempfile

source = Path("vendor/quickjs/quickjs.c").read_text()
for name, counter in [("malloc", "allocs"), ("realloc", "resizes")]:
    site = f"    return __js_{name}(&rt->malloc_ctx,"
    if source.count(site) != 1:
        raise SystemExit(f"Review changed QuickJS {name} path")
    if "--decoder" in sys.argv:
        source = source.replace(site, "    if (size && nth && ++calls == nth) return NULL;\n" + site)
    source = source.replace(site, f"    {counter}++; requested += size;\n" + site)
decoder = "--decoder" in sys.argv
if decoder:
    site = "        str = js_realloc_rt(s->ctx->rt, str, sizeof(JSString) +"
    assert source.count(site) == 1
    source = source.replace(site, "        if (nth) shrink = calls + 1;\n" + site)
encoder = "--encoder" in sys.argv or decoder
if encoder:
    for name in ("malloc", "realloc"):
        begin = source.index(f"return __js_{name}(&rt->malloc_ctx,")
        end = source.index(";", begin)
        source = (source[:begin] + "void *block = " + source[begin+7:end+1]
                  + " if (JS_GetMallocSize(rt) > peak) peak = JS_GetMallocSize(rt); return block;"
                  + source[end+1:])
with tempfile.TemporaryDirectory() as work:
    tmp = Path(work)
    (tmp / "measured_quickjs.c").write_text(source)
    binary = tmp / "cost"
    objs = [f"build/qjs_{name}.o" for name in ("libregexp", "libunicode", "cutils", "dtoa")]
    version = Path("vendor/quickjs/VERSION").read_text().strip()
    subprocess.run([os.environ.get("CC", "cc"), "-O2", "-std=gnu11", "-D_GNU_SOURCE",
                    f'-DCONFIG_VERSION="{version}"', *(["-DHL_ENABLE_TEXT_ENCODER", "-Iinclude", "-Isrc/hull/runtime/js"] if encoder else []),
                    *(["-DHL_ENABLE_TEXT_DECODER", "-fwrapv"] if decoder else []),
                    *(["-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if "--sanitize" in sys.argv else []),
                    "-Ivendor/quickjs", "-I", tmp,
                    Path(__file__).with_suffix(".c"), *objs, "-lm", "-lpthread",
                    "-o", binary], check=True)
    subprocess.run([binary], check=True)
