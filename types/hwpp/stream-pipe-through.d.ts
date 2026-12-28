// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental standalone ReadableStream.pipeThrough profile. */
interface ReadableWritablePair<I = unknown, O = unknown> {
    readable: ReadableStream<O>;
    writable: WritableStream<I>;
}
interface ReadableStream<T = unknown> {
    pipeThrough<O>(transform: ReadableWritablePair<T, O>,
                   options?: StreamPipeOptions): ReadableStream<O>;
}
