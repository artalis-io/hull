// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental default TransformStream profile. */
interface TransformStreamDefaultController<O = unknown> {
    readonly desiredSize: number | null;
    enqueue(chunk?: O): void;
    error(reason?: unknown): void;
    terminate(): void;
}
declare var TransformStreamDefaultController: {
    readonly prototype: TransformStreamDefaultController<unknown>;
};
interface TransformStreamTransformer<I, O> {
    start?(controller: TransformStreamDefaultController<O>): void | PromiseLike<void>;
    transform?(chunk: I, controller: TransformStreamDefaultController<O>): void | PromiseLike<void>;
    flush?(controller: TransformStreamDefaultController<O>): void | PromiseLike<void>;
}
interface TransformStream<I = unknown, O = unknown> {
    readonly readable: ReadableStream<O>;
    readonly writable: WritableStream<I>;
}
declare var TransformStream: {
    readonly prototype: TransformStream<unknown, unknown>;
    new<I = unknown, O = unknown>(transformer?: TransformStreamTransformer<I, O>,
        writableStrategy?: WritableStreamQueuingStrategy<I>,
        readableStrategy?: ReadableStreamQueuingStrategy<O>): TransformStream<I, O>;
};
