# Synchronous File extension

`HL_ENABLE_FILE=1` requires `HL_ENABLE_BLOB=1`. It installs JavaScript `File`
as a subclass of the opt-in `Blob` constructor and enables Lua
`hull.encoding.file` under the existing pure `hull/encoding@1` manifest module.
It carries the same 4 MiB content bound and private byte ownership contract.

Constructed files retain their supplied USVString name, including path
separators, and expose `lastModified` in Unix milliseconds. The optional
`lastModified` value follows Web IDL signed 64-bit conversion in JavaScript;
the default comes from the current wall clock. `slice` returns a Blob. Lua
uses UTF-8 names and a Lua number for the timestamp.

This profile does not read host filesystem paths or grant filesystem
authority. As with Blob, asynchronous consumption, streams, FileReader and
serialization remain unsupported. File is partial and release pending.
