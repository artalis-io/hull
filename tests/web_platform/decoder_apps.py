"""Check dual-runtime readers, declaration upgrade and downgrade."""
# SPDX-License-Identifier: AGPL-3.0-or-later
import subprocess
import sys
import tempfile
from pathlib import Path

off, on, tsc = map(lambda x: Path(x).resolve(), sys.argv[1:])
lua = r'''
local utf = require("hull.encoding").utf8
app.manifest({modules={"hull/encoding@1"}})
app.main(function(ctx)
    assert(utf.decode("\255") == nil)
    if ON then
        local d = utf.new_decoder()
        local stream = {stream=true}
        assert(d:decode("\239",stream) == "")
        assert(d:decode("\187\191\226",stream) == "")
        assert(d:decode("\130\172\0\255") == "€\0�")
        local f = utf.new_decoder({fatal=true})
        local s, why = f:decode("\255A",stream)
        assert(s == nil and why == "invalid_utf8")
        assert(f:decode() == "")
        assert(utf.new_decoder({ignore_bom=true}):decode("\239\187\191") == "\239\187\191")
    else
        assert(utf.new_decoder == nil)
    end
    ctx.stdout:write("ok")
    return 0
end)
'''
ts = '''
const d = new TextDecoder("utf8", {fatal:true,ignoreBOM:false});
const s: string = d.decode(new DataView(new ArrayBuffer(4)), {stream:true});
d.decode(new Uint16Array(2));
d.decode();
// @ts-expect-error a string is not a buffer
d.decode("x");
// @ts-expect-error shared backing
d.decode(new Uint8Array(new SharedArrayBuffer(1)));
// @ts-expect-error read only
d.fatal = false;
// @ts-expect-error outside profile
new TextDecoderStream();
'''
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    entry = root / 'app.lua'
    decl = root / 'types/hull/web/text-decoder.d.ts'
    for binary in (off, on, off):
        enabled = binary == on
        entry.write_text(lua.replace('ON', str(enabled).lower()))
        assert subprocess.check_output([binary, entry], text=True) == 'ok'
        subprocess.run([binary, 'types', root], check=True)
        subprocess.run([binary, 'types', root, '--check'], check=True)
        assert decl.exists() == enabled
        fixture = root / 'reader.ts'
        fixture.write_text(ts if enabled else '// @ts-expect-error disabled\nnew TextDecoder();')
        subprocess.run([tsc, '--noEmit', '--strict', '--lib', 'es2023', '--target', 'es2023',
                        '--ignoreConfig', fixture, *([decl] if enabled else [])], check=True)
