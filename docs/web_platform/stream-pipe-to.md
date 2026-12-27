# Experimental ReadableStream.pipeTo

`HL_ENABLE_STREAM_PIPE_TO=1` is default off and requires ReadableStream,
WritableStream and AbortSignal. It pipes between standalone Web Stream objects;
Keel response commitment and native HTTP streaming remain separate.

The pipe obtains one reader and writer, propagates backpressure and terminal
conditions, and releases both locks on completion. The originating request's
authority is checked before each continuation. If that request is abandoned,
the pipe releases its locks without invoking further application algorithms.
Native operations remain responsible for their own mandatory cleanup.

Normative target: [WHATWG Streams](https://streams.spec.whatwg.org/).
The feature is experimental, opt-in and release pending.
