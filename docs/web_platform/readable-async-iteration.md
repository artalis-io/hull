# Experimental ReadableStream async iteration

`HL_ENABLE_READABLE_ASYNC_ITERATION=1` adds `ReadableStream.prototype.values`
and `ReadableStream.prototype[Symbol.asyncIterator]` to the default-stream
profile. It requires `HL_ENABLE_READABLE_STREAM=1` and is independently
default off. Byte streams and BYOB are outside this increment.

The iterator holds one default reader. `return()` releases its lock
synchronously when no read is pending, and cancels the source unless
`preventCancel` is true. Pending iterator operations are ordered; a bounded
queue refuses more than 1024 waiting operations. The underlying source is
never invoked from Hull's tag-zero cleanup jobs. A retained iterator from a
different live request cannot resume its source callback under that request's
authority. Abandonment rejects outstanding work and releases the reader when
its underlying operation settles.

This profile is partial, opt-in and release pending. Its reference algorithm
is [WHATWG Streams asynchronous iteration](https://streams.spec.whatwg.org/#rs-async-iterator).
