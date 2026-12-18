"""Profile visibility, module boundaries and byte parity using real CLI applications."""
# SPDX-License-Identifier: AGPL-3.0-or-later
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("disabled", type=Path)
parser.add_argument("enabled", type=Path)
parser.add_argument("--tsc", type=Path)
args = parser.parse_args()
off, on = args.disabled.resolve(), args.enabled.resolve()
js = '''import {app} from "hull:app";
app.manifest({});
app.main(ctx => {
    const bytes = new TextEncoder().encode("A¥€😀");
    ctx.stdout.write(Array.from(bytes).join(","));
    return 0;
});'''
lua = '''local encoding = require("hull.encoding")
app.manifest({ modules = {"hull/encoding@1"} })
app.main(function(ctx)
    local text = assert(encoding.utf8.decode("A¥€😀"))
    local bytes = encoding.utf8.encode(text)
    assert(encoding.utf8.decode(string.char(255)) == nil)
    ctx.stdout:write(table.concat({string.byte(bytes, 1, #bytes)}, ","))
    return 0
end)'''
expected = ",".join(map(str, "A¥€😀".encode()))


def check(actual, target):
    if actual != target:
        raise ValueError((actual, target))


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    for lang, body in [("js", js), ("lua", lua)]:
        path = root / lang
        path.mkdir()
        entry = path / ("app." + lang)
        entry.write_text(body)
        for binary in (on, off):
            if lang == "js" and binary == off:
                entry.write_text(js.replace("new TextEncoder().encode(\"A¥€😀\")", "typeof TextEncoder"))
                check(subprocess.check_output([binary, entry], text=True), ",".join("undefined"))
                entry.write_text(js)
            else:
                check(subprocess.check_output([binary, entry], text=True), expected)
            if lang == "js":
                entry.write_text('import {fs} from "hull:fs";\n' + js.replace(
                    'new TextEncoder().encode("A¥€😀")', '[]'))
                denied = subprocess.run([binary, entry], capture_output=True, text=True)
                check(denied.returncode != 0 and "module 'hull/fs'" in denied.stderr
                      and "not declared" in denied.stderr, True)
                entry.write_text(js)
    for binary in (off, on, off):
        subprocess.run([binary, "types", root], check=True)
        subprocess.run([binary, "types", root, "--check"], check=True)
        decl = root / "types/hull/web/text-encoder.d.ts"
        check(decl.is_file(), binary == on)
        if args.tsc:
            (root / "fixture.ts").write_text("""
const e = new TextEncoder();
const out: Uint8Array<ArrayBuffer> = e.encode();
const result: TextEncoderEncodeIntoResult = e.encodeInto("abc", out);
// @ts-expect-error wrong element type
e.encodeInto("a", new Int8Array(4));
// @ts-expect-error shared backing
e.encodeInto("a", new Uint8Array(new SharedArrayBuffer(4)));
// @ts-expect-error missing destination
e.encodeInto("a");
// @ts-expect-error no decoder in this profile
new TextDecoder();
""" if binary == on else "// @ts-expect-error disabled profile\nnew TextEncoder();")
            subprocess.run([args.tsc, "--noEmit", "--strict", "--lib", "es2023",
                            "--target", "es2023", "--ignoreConfig", root / "fixture.ts",
                            *([decl] if binary == on else [])], check=True)
print("CLI bytes, profile ownership and selection passed")
