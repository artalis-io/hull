# Experimental TransformStream

`HL_ENABLE_TRANSFORM_STREAM=1` is default off and requires ReadableStream and
WritableStream. It exposes the standard `TransformStream` and
`TransformStreamDefaultController` globals. Its readable and writable sides
use the existing standalone stream queues and ownership checks. It is not a
Keel transport stream and does not commit an HTTP response.

The initial profile covers default streams. Byte streams, BYOB and native
transport binding are separate increments. The profile is partial, opt-in and
release pending.

Normative target: [WHATWG Streams](https://streams.spec.whatwg.org/).
