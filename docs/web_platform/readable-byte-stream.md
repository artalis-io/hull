# Experimental readable byte streams: first increment

`HL_ENABLE_READABLE_BYTE_STREAM=1` is independently default off and requires
`HL_ENABLE_READABLE_STREAM=1`. It accepts `new ReadableStream({ type: "bytes" })`
and exposes `ReadableByteStreamController` under its standard global name.
The first increment supports byte queueing, default readers, close, cancel,
error, and `desiredSize`. It shares the existing stream request owner checks,
queue cap, promise machinery, and VM memory budget.

`enqueue(view)` requires a nonempty `ArrayBufferView`, transfers its backing
`ArrayBuffer` through QuickJS's intrinsic transfer operation, and retains only
the transferred buffer. The original buffer and every view of it detach.
The queued view owns its transferred buffer until read or cleanup. No native
pointer is retained by the JavaScript stream. A queued byte chunk counts by
its byte length, while the existing 1024-entry queue cap limits operation
count. Native HTTP streaming remains separate.

BYOB readers and requests, pull-into descriptors, auto-allocation, and byte
stream tee remain unsupported in this first increment. `getReader({mode:
"byob"})` and `tee()` on a byte stream reject explicitly. The standard
requires these algorithms for full byte-stream compatibility, so this
increment receives only its executed upstream and local-control credit.
It is partial, opt-in and release pending.

Normative target: [WHATWG Streams](https://streams.spec.whatwg.org/).
