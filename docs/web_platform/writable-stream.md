# Experimental default WritableStream profile

`HL_ENABLE_WRITABLE_STREAM=1` is default off and requires
`HL_ENABLE_ABORT_SIGNAL=1`. JavaScript exposes the standard
`WritableStream`, `WritableStreamDefaultWriter`, and
`WritableStreamDefaultController` global names. The controller's `signal`
is an AbortSignal; abort dispatch is synchronous while sink work and writer
promises settle asynchronously.

This increment provides standalone default writable sinks, ordered writes,
writer locking and release, ready and closed promises, desired size and
backpressure, close, abort, error, and bounded queueing. It uses QuickJS
promises and Hull's existing request-run ownership tags. A sink callback
registered by an abandoned request is not invoked by a later request;
internal settlement still clears the stream's queue and promises. No
standalone WritableStream has HTTP response commitment or native transport
authority.

At most 1024 writes may be queued per stream. An additional write is rejected
with RangeError while accepted writes and a queued close retain their normal
settlement path. This is a Hull resource deviation. All terminal paths release
references to sink callbacks and the sink object after their final use.

Transfer, built-in queuing strategies, TransformStream, piping and byte stream
composition remain outside this experimental increment. The normative target
is [WHATWG Streams](https://streams.spec.whatwg.org/). Pinned WPT, native,
sanitizer, ownership, static composition and integrated lifecycle qualification
are required before release. This profile is partial, opt-in and release pending.
