# Experimental BYOB reader: queued-byte increment

This dependent increment adds `ReadableStreamBYOBReader` to byte streams. It
transfers the caller's buffer on `read(view)`, fills a new view of the same
element type from queued bytes, and honors `min` element counts. It keeps
queued bytes available when a pending reader is released before its minimum
can be met. Pending reads, owner checks, cancellation and errors reuse the
existing ReadableStream machinery.

The increment does not yet expose `ReadableStreamBYOBRequest`, perform
underlying-source pull-into operations, or support auto-allocation or byte tee.
Those are separate algorithmic and ownership increments. It is partial,
opt-in and release pending; native and WPT qualification must identify this
exact revision before integration credit is awarded.

The JavaScript buffer, pending read operation and native request have separate
lifetimes. A transferred buffer is retained by the stream's pending read until
settlement or reader release. Reachability of a reader cannot restore native
request authority after abandonment.

Normative target: [WHATWG Streams](https://streams.spec.whatwg.org/).
