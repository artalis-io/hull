# Synchronous Blob foundation

`HL_ENABLE_BLOB=1` enables the standalone `Blob` constructor in JavaScript and
the Lua `hull.encoding.blob` module. The default build omits both. Lua apps
declare `hull/encoding@1`; this remains a pure module without filesystem or
network authority. Hull's existing `hull:blob` and `hull.blob` APIs are
content-addressed storage capabilities and are unrelated to this Web API.

The constructor accepts strings, ArrayBuffer, typed arrays, DataView and other
Blob instances. BufferSource contents are copied at construction. Blob parts
and slices share private owned byte segments; no method in this profile returns
the backing arrays. `size`, `type` and `slice` are synchronous. Text input uses
USVString replacement and UTF-8. MIME type normalization follows the File API
ASCII rule. The `endings: "native"` path converts CR and CRLF to LF on Hull's
supported Unix hosts.

Each Blob is limited to 4 MiB of content. Native bulk copies are charged to
the instruction budget before execution, and allocations remain inside the
QuickJS heap limit. The limit is a documented Hull resource bound, not a Web
platform size limit. Lua takes UTF-8 text strings and explicit raw byte
wrappers (`blob.bytes(raw)`); its slices retain immutable Lua strings.

This profile omits asynchronous `stream()`, `text()`, `arrayBuffer()` and
`bytes()`, as well as FileReader and serialization. It is partial and
release pending. The separate File extension will be qualified on top of it.
