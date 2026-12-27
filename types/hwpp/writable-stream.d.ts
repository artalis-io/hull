// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental standalone default WritableStream profile. */
interface WritableStreamDefaultController {
    readonly signal: AbortSignal;
    error(reason?: unknown): void;
}
declare var WritableStreamDefaultController: {
    readonly prototype: WritableStreamDefaultController;
};
interface WritableStreamDefaultWriter<T = unknown> {
    readonly closed: Promise<void>;
    readonly ready: Promise<void>;
    readonly desiredSize: number | null;
    abort(reason?: unknown): Promise<void>;
    close(): Promise<void>;
    releaseLock(): void;
    write(chunk?: T): Promise<void>;
}
declare var WritableStreamDefaultWriter: {
    readonly prototype: WritableStreamDefaultWriter<unknown>;
    new<T>(stream: WritableStream<T>): WritableStreamDefaultWriter<T>;
};
interface WritableStreamUnderlyingSink<T> {
    start?(controller: WritableStreamDefaultController): void | PromiseLike<void>;
    write?(chunk: T, controller: WritableStreamDefaultController): void | PromiseLike<void>;
    close?(): void | PromiseLike<void>;
    abort?(reason?: unknown): void | PromiseLike<void>;
}
interface WritableStreamQueuingStrategy<T> {
    highWaterMark?: number;
    size?(chunk: T): number;
}
interface WritableStream<T = unknown> {
    readonly locked: boolean;
    abort(reason?: unknown): Promise<void>;
    close(): Promise<void>;
    getWriter(): WritableStreamDefaultWriter<T>;
}
declare var WritableStream: {
    readonly prototype: WritableStream<unknown>;
    new<T = unknown>(sink?: WritableStreamUnderlyingSink<T>,
                     strategy?: WritableStreamQueuingStrategy<T>): WritableStream<T>;
};
