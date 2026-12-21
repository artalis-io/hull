// SPDX-License-Identifier: AGPL-3.0-or-later
// Experimental default TransformStream over the existing stream primitives.
(() => {
    "use strict";
    let getTransformState, getControllerState;
    const token = {};
    const readableEnqueue = ReadableStreamDefaultController.prototype.enqueue;
    const readableClose = ReadableStreamDefaultController.prototype.close;
    const readableError = ReadableStreamDefaultController.prototype.error;
    const writableError = WritableStreamDefaultController.prototype.error;
    const readableDesired = Object.getOwnPropertyDescriptor(
        ReadableStreamDefaultController.prototype, "desiredSize").get;
    const deferred = () => {
        let resolve, reject;
        const promise = new Promise((ok, fail) => { resolve = ok; reject = fail; });
        return { promise, resolve, reject };
    };
    function stateOf(stream) {
        const state = getTransformState(stream);
        if (!state) throw new TypeError("Invalid TransformStream receiver");
        return state;
    }
    function controlOf(controller) {
        const state = getControllerState(controller);
        if (!state) throw new TypeError("Invalid TransformStreamDefaultController receiver");
        return state;
    }
    function setBackpressure(state, value) {
        if (state.backpressure === value) return;
        state.backpressure = value;
        if (value) state.backpressureChange = deferred();
        else state.backpressureChange.resolve(undefined);
    }
    function errorBoth(state, reason) {
        if (state.errored) return;
        state.errored = true;
        state.error = reason;
        if (state.readableController) readableError.call(state.readableController, reason);
        if (state.writableController) writableError.call(state.writableController, reason);
        setBackpressure(state, false);
        state.transformer = null;
    }
    function runCancel(state, reason, origin) {
        if (state.cancelPromise) {
            if (origin === "writable" && state.cancelOrigin === "readable") {
                state.cancelOverride = true;
                state.cancelOverrideReason = reason;
            }
            return state.cancelPromise;
        }
        if (state.flushing) return Promise.resolve(undefined);
        const completion = deferred();
        state.cancelPromise = completion.promise;
        state.cancelOrigin = origin;
        let outcome;
        state.cancelCallbackActive = true;
        try { outcome = state.cancel ? state.cancel.call(state.transformer, reason) : undefined; }
        catch (error) {
            state.cancelCallbackActive = false;
            errorBoth(state, error);
            completion.reject(error);
            return state.cancelPromise;
        }
        state.cancelCallbackActive = false;
        Promise.resolve(outcome).then(() => {
            if (state.cancelErrorDuringCallback) completion.reject(state.error);
            else if (state.cancelOverride) {
                errorBoth(state, state.cancelOverrideReason);
                completion.reject(state.cancelOverrideReason);
            } else {
                errorBoth(state, reason);
                completion.resolve(undefined);
            }
        }, error => {
            errorBoth(state, error);
            completion.reject(error);
        });
        return state.cancelPromise;
    }
    class TransformStreamDefaultController {
        #state;
        static { getControllerState = value => value.#state; }
        constructor() {
            if (arguments[0] !== token) throw new TypeError("Illegal constructor");
            this.#state = arguments[1];
        }
        get desiredSize() {
            const state = controlOf(this);
            return readableDesired.call(state.readableController);
        }
        enqueue(chunk) {
            const state = controlOf(this);
            if (state.errored) throw new TypeError("TransformStream is errored");
            try { readableEnqueue.call(state.readableController, chunk); }
            catch (error) {
                if (state.readableCanceled) throw error;
                if (state.errored) throw state.error;
                errorBoth(state, error); throw error;
            }
            if (readableDesired.call(state.readableController) <= 0)
                setBackpressure(state, true);
        }
        error(reason) {
            const state = controlOf(this);
            if (state.cancelCallbackActive) state.cancelErrorDuringCallback = true;
            errorBoth(state, reason);
        }
        terminate() {
            const state = controlOf(this);
            if (state.terminated) return;
            state.terminated = true;
            if (state.errored) return;
            try {
                if (!state.readableCanceled)
                    readableClose.call(state.readableController);
            }
            catch (error) { errorBoth(state, error); throw error; }
            state.terminationReason = new TypeError("TransformStream terminated");
            if (state.writableController)
                writableError.call(state.writableController, state.terminationReason);
            state.transformer = null;
            setBackpressure(state, false);
        }
    }
    class TransformStream {
        #state;
        static { getTransformState = value => value.#state; }
        constructor(transformer = {}, writableStrategy = {}, readableStrategy = {}) {
            if (transformer === null) throw new TypeError("Transformer is null");
            const input = Object(transformer);
            if (input.readableType !== undefined || input.writableType !== undefined)
                throw new RangeError("TransformStream byte types are unsupported");
            const start = input.start, transform = input.transform, flush = input.flush;
            const cancel = input.cancel;
            for (const method of [start, transform, flush, cancel])
                if (method !== undefined && typeof method !== "function")
                    throw new TypeError("Transformer algorithm is not callable");
            const readableSettings = readableStrategy == null ? {} : Object(readableStrategy);
            const readableSize = readableSettings.size;
            const readableHighWaterMark = readableSettings.highWaterMark;
            const actualReadableStrategy = {
                size: readableSize,
                highWaterMark: readableHighWaterMark === undefined ? 0 : readableHighWaterMark
            };
            const state = { readable: null, writable: null, readableController: null,
                writableController: null, transformer: input, start, transform, flush,
                cancel,
                backpressure: true, backpressureChange: deferred(),
                errored: false, error: undefined, terminated: false,
                flushing: false, cancelPromise: null, cancelOrigin: null,
                cancelOverride: false, cancelOverrideReason: undefined,
                readableCanceled: false, cancelCallbackActive: false,
                cancelErrorDuringCallback: false, waitingWrites: 0,
                abortBeforeWrite: false, abortReason: undefined };
            const controller = new TransformStreamDefaultController(token, state);
            const started = deferred();
            this.#state = state;
            state.readable = new ReadableStream({
                start(readableController) { state.readableController = readableController; return started.promise; },
                pull() { setBackpressure(state, false); },
                cancel(reason) {
                    state.readableCanceled = true;
                    return runCancel(state, reason, "readable");
                }
            }, actualReadableStrategy);
            state.writable = new WritableStream({
                start(writableController) {
                    state.writableController = writableController;
                    writableController.signal.addEventListener("abort", () => {
                        if (state.waitingWrites === 0) return;
                        state.abortBeforeWrite = true;
                        state.abortReason = writableController.signal.reason;
                        readableError.call(state.readableController, state.abortReason);
                        setBackpressure(state, false);
                    });
                    let outcome;
                    try { outcome = start ? start.call(input, controller) : undefined; }
                    catch (error) { errorBoth(state, error); throw error; }
                    Promise.resolve(outcome).then(started.resolve, error => {
                        errorBoth(state, error);
                        started.reject(error);
                    });
                    return started.promise;
                },
                write(chunk) {
                    const perform = () => {
                        if (state.abortBeforeWrite) throw state.abortReason;
                        if (state.errored) throw state.error;
                        if (state.terminated) throw state.terminationReason;
                        let outcome;
                        try {
                            outcome = state.transform
                                ? state.transform.call(state.transformer, chunk, controller)
                                : controller.enqueue(chunk);
                        } catch (error) { errorBoth(state, error); throw error; }
                        return Promise.resolve(outcome).catch(error => {
                            errorBoth(state, error); throw error;
                        });
                    };
                    if (!state.backpressure) return perform();
                    state.waitingWrites++;
                    return state.backpressureChange.promise.then(() => {
                        state.waitingWrites--;
                        return perform();
                    }, error => {
                        state.waitingWrites--;
                        throw error;
                    });
                },
                close() {
                    if (state.cancelPromise) return state.cancelPromise;
                    state.flushing = true;
                    let outcome;
                    try {
                        outcome = state.flush
                            ? state.flush.call(state.transformer, controller) : undefined;
                    } catch (error) { errorBoth(state, error); throw error; }
                    return Promise.resolve(outcome).then(() => {
                        if (state.errored) throw state.error;
                        if (!state.terminated && !state.readableCanceled)
                            readableClose.call(state.readableController);
                        state.transformer = null;
                    }, error => { errorBoth(state, error); throw error; });
                },
                abort(reason) {
                    return runCancel(state, reason, "writable");
                }
            }, writableStrategy);
        }
        get readable() { return stateOf(this).readable; }
        get writable() { return stateOf(this).writable; }
    }
    for (const C of [TransformStream, TransformStreamDefaultController]) {
        for (const name of Object.getOwnPropertyNames(C.prototype)) {
            if (name === "constructor") continue;
            const descriptor = Object.getOwnPropertyDescriptor(C.prototype, name);
            Object.defineProperty(C.prototype, name, { ...descriptor, enumerable: true });
        }
        Object.defineProperty(C.prototype, Symbol.toStringTag,
            { value: C.name, configurable: true });
        Object.defineProperty(globalThis, C.name,
            { value: C, configurable: true, writable: true });
    }
})
