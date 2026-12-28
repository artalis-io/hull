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

The initial byte-controller increment is independently reviewed. The
dependent [BYOB profile](readable-byob.md) adds readers and source-facing
pull-into descriptors, including default-reader buffers when the source sets
`autoAllocateChunkSize`. [Byte tee](readable-tee.md) also requires
`HL_ENABLE_READABLE_TEE=1`. The original byte-stream WPT denominator
remains 248; upstream credit depends on complete execution at the exact
revision. The profile is partial, opt-in and release pending.

Normative target: [WHATWG Streams](https://streams.spec.whatwg.org/).
