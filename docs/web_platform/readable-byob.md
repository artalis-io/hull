# Experimental BYOB reader and source-driven pull-into

This dependent increment adds `ReadableStreamBYOBReader` to byte streams. It
transfers the caller's buffer on `read(view)`, fills a new view of the same
element type from queued bytes, and honors `min` element counts. It keeps
queued bytes available when a pending reader is released before its minimum
can be met. Pending reads, owner checks, cancellation and errors reuse the
existing ReadableStream machinery.

The dependent source-driven increment exposes `ReadableStreamBYOBRequest` and
tracks pending pull-into descriptors. `byobRequest.view` covers only the
remaining writable bytes. A successful response transfers its buffer and
invalidates the old request and view. Reader release rejects its pending read
while retaining a source-facing descriptor until the source responds or the
stream terminates. Cross-request calls cannot obtain or respond through a
foreign request's writable view.

With `autoAllocateChunkSize`, each pending default read on an empty queue
reserves a buffer of that size. The source can fill `byobRequest.view` and
respond with the number of bytes written, or enqueue a chunk to replace the
reservation. Allocation failure rejects that read. A released reader leaves
only the first pending buffer available to the source.

Both branches of a [byte tee](readable-tee.md) support BYOB reads.
This profile is partial, opt-in and release pending. Native and pinned WPT
qualification must identify its exact revision before integration credit is
awarded.

The JavaScript buffer, pending read operation and native request have separate
lifetimes. A transferred buffer is retained by the pending descriptor until
settlement, error, cancellation or release handoff. Reachability of a reader
or a BYOB request cannot restore native request authority after abandonment.

Normative target: [WHATWG Streams](https://streams.spec.whatwg.org/).
