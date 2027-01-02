#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Check embedded Web API declarations in a composed or disabled build."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--handler", action="store_true")
    parser.add_argument("--timers", action="store_true")
    parser.add_argument("--performance", action="store_true")
    parser.add_argument("--base64", action="store_true")
    parser.add_argument("--crypto", action="store_true")
    parser.add_argument("--random-uuid", action="store_true")
    parser.add_argument("--response-redirect", action="store_true")
    parser.add_argument("--subtle-crypto", action="store_true")
    parser.add_argument("--form-data-reader", action="store_true")
    parser.add_argument("--disabled", action="store_true")
    parser.add_argument("--tsc", default="tests/types/node_modules/.bin/tsc")
    args = parser.parse_args()
    registry = (args.build / "types_registry.c").read_text()
    entries = re.findall(r'\{\s*"hwpp/([^"]+)",\s*(\w+),', registry)
    expected = set() if args.disabled else {p.name for p in Path("types/hwpp").glob("*.d.ts")}
    if not args.handler:
        expected.discard("web-handler.d.ts")
    if not args.timers:
        expected.discard("web-timers.d.ts")
    if not args.performance:
        expected.discard("web-performance.d.ts")
    if not args.base64:
        expected.discard("web-base64.d.ts")
    if not args.crypto:
        expected.discard("web-crypto.d.ts")
    if not args.random_uuid:
        expected.discard("web-random-uuid.d.ts")
    if not args.response_redirect:
        expected.discard("fetch-redirect.d.ts")
    if not args.subtle_crypto:
        expected.discard("web-subtle-crypto.d.ts")
    if not args.form_data_reader:
        expected.discard("fetch-form-data-reader.d.ts")
    if len(entries) != len(expected) or {k for k, _ in entries} != expected:
        raise SystemExit("Unexpected Web API declaration inventory")
    print(f"{args.build}: {len(entries)} Web API declarations")
    if args.disabled:
        return
    with tempfile.TemporaryDirectory() as tmp:
        files = []
        for name, symbol in entries:
            header = (args.build / (symbol + ".h")).read_text()
            data = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})", header))
            if data != (Path("types/hwpp") / name).read_bytes():
                raise SystemExit("Embedded declaration differs from source " + name)
            path = Path(tmp) / name
            path.write_bytes(data)
            files.append(path)
        if args.handler:
            files.extend(Path("types/hull").rglob("*.d.ts"))
        if args.form_data_reader:
            files.append(Path("tests/web_platform/form_data_reader.ts"))
        if args.random_uuid:
            files.append(Path("tests/web_platform/random_uuid.ts"))
        if args.response_redirect:
            files.append(Path("tests/web_platform/response_redirect.ts"))
        if args.subtle_crypto:
            files.append(Path("tests/web_platform/subtle_crypto.ts"))
        subprocess.run([args.tsc, "--noEmit", "--strict", "--lib", "es2022",
                        "--ignoreConfig", *files, "tests/web_platform/composed_fetch.ts"],
                       check=True)


if __name__ == "__main__":
    main()
