# Experimental ReadableStream.pipeThrough

`HL_ENABLE_STREAM_PIPE_THROUGH=1` is default off and requires the separate
`pipeTo` feature. It accepts a standard readable/writable pair and returns its
readable side. It uses the private, boot-captured `pipeTo` algorithm and marks
the internal completion promise handled. It does not expose a native transport
stream or commit a Keel HTTP response.

The pair can be a `TransformStream` when that separate feature is enabled. The
profile is partial, opt-in and release pending.

Normative target: [WHATWG Streams](https://streams.spec.whatwg.org/).
