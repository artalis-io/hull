// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental default ReadableStream profile. Optional operations are declared separately. */
interface ReadableStreamReadResult<T> {
    value: T | undefined;
    done: boolean;
}
interface ReadableStreamDefaultController<T> {
    readonly desiredSize: number | null;
    close(): void;
    enqueue(chunk?: T): void;
    error(reason?: unknown): void;
}
declare var ReadableStreamDefaultController: {
    readonly prototype: ReadableStreamDefaultController<unknown>;
};
interface ReadableStreamDefaultReader<T> {
    readonly closed: Promise<void>;
    cancel(reason?: unknown): Promise<void>;
    read(): Promise<ReadableStreamReadResult<T>>;
    releaseLock(): void;
}
declare var ReadableStreamDefaultReader: {
    readonly prototype: ReadableStreamDefaultReader<unknown>;
    new<T>(stream: ReadableStream<T>): ReadableStreamDefaultReader<T>;
};
interface ReadableStreamUnderlyingSource<T> {
    type?: undefined;
    start?(controller: ReadableStreamDefaultController<T>): void | PromiseLike<void>;
    pull?(controller: ReadableStreamDefaultController<T>): void | PromiseLike<void>;
    cancel?(reason?: unknown): void | PromiseLike<void>;
}
interface ReadableStreamQueuingStrategy<T> {
    highWaterMark?: number;
    size?(chunk: T): number;
}
interface ReadableStream<T = unknown> {
    readonly locked: boolean;
    cancel(reason?: unknown): Promise<void>;
    getReader(): ReadableStreamDefaultReader<T>;
}
interface ReadableStreamConstructor {
    readonly prototype: ReadableStream<unknown>;
    new<T = unknown>(source?: ReadableStreamUnderlyingSource<T>,
                     strategy?: ReadableStreamQueuingStrategy<T>): ReadableStream<T>;
}
declare var ReadableStream: ReadableStreamConstructor;
