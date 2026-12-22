// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental default-reader byte-stream increment; BYOB follows separately. */
interface ReadableByteStreamController {
    readonly byobRequest: null;
    readonly desiredSize: number | null;
    close(): void;
    enqueue(chunk: ArrayBufferView): void;
    error(reason?: unknown): void;
}
declare var ReadableByteStreamController: {
    readonly prototype: ReadableByteStreamController;
};
interface ReadableStreamByteSource {
    type: 'bytes';
    start?(controller: ReadableByteStreamController): void | PromiseLike<void>;
    pull?(controller: ReadableByteStreamController): void | PromiseLike<void>;
    cancel?(reason?: unknown): void | PromiseLike<void>;
}
interface ReadableStream<T = unknown> {
    getReader(): ReadableStreamDefaultReader<T>;
}
interface ReadableStreamConstructor {
    new(source: ReadableStreamByteSource,
        strategy?: { highWaterMark?: number }): ReadableStream<Uint8Array>;
}
