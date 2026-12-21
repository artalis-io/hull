// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental byte-stream and BYOB profile; byte tee remains separate. */
interface ReadableByteStreamController {
    readonly byobRequest: ReadableStreamBYOBRequest | null;
    readonly desiredSize: number | null;
    close(): void;
    enqueue(chunk: ArrayBufferView): void;
    error(reason?: unknown): void;
}
interface ReadableStreamBYOBRequest {
    readonly view: Uint8Array | null;
    respond(bytesWritten: number): void;
    respondWithNewView(view: ArrayBufferView): void;
}
declare var ReadableStreamBYOBRequest: {
    readonly prototype: ReadableStreamBYOBRequest;
};
interface ReadableStreamBYOBReader {
    readonly closed: Promise<void>;
    cancel(reason?: unknown): Promise<void>;
    read<T extends ArrayBufferView>(view: T,
        options?: { min?: number }): Promise<ReadableStreamReadResult<T>>;
    releaseLock(): void;
}
declare var ReadableStreamBYOBReader: {
    readonly prototype: ReadableStreamBYOBReader;
    new(stream: ReadableStream<Uint8Array>): ReadableStreamBYOBReader;
};
declare var ReadableByteStreamController: {
    readonly prototype: ReadableByteStreamController;
};
interface ReadableStreamByteSource {
    type: 'bytes';
    autoAllocateChunkSize?: number;
    start?(controller: ReadableByteStreamController): void | PromiseLike<void>;
    pull?(controller: ReadableByteStreamController): void | PromiseLike<void>;
    cancel?(reason?: unknown): void | PromiseLike<void>;
}
interface ReadableStream<T = unknown> {
    getReader(): ReadableStreamDefaultReader<T>;
    getReader(options: { mode: 'byob' }): ReadableStreamBYOBReader;
}
interface ReadableStreamConstructor {
    new(source: ReadableStreamByteSource,
        strategy?: { highWaterMark?: number }): ReadableStream<Uint8Array>;
}
