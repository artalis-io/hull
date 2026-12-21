// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental default ReadableStream async iteration. */
interface ReadableStreamIteratorOptions {
    preventCancel?: boolean;
}
interface ReadableStream<T = unknown> {
    values(options?: ReadableStreamIteratorOptions): AsyncIterableIterator<T>;
    [Symbol.asyncIterator](): AsyncIterableIterator<T>;
}
