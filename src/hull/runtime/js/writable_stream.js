// SPDX-License-Identifier: AGPL-3.0-or-later
// Experimental standalone default WritableStream. Native HTTP streaming is separate.
((ownerTag, ownerFailed, observeCleanup) => {
    "use strict";
    let getStreamState, getControllerState, getWriterState;
    const controllerToken = {};
    const limit = 1024;
    const sameOwner = control => control.owner === 0n || control.owner === ownerTag();
    const ownerError = () => new Error("WritableStream sink belongs to another request");
    const deferred = () => {
        let resolve, reject;
        const promise = new Promise((ok, fail) => { resolve = ok; reject = fail; });
        return { promise, resolve, reject, pending: true };
    };
    const resolve = (record, value) => {
        if (record && record.pending) { record.pending = false; record.resolve(value); }
    };
    const reject = (record, reason) => {
        if (record && record.pending) { record.pending = false; record.reject(reason); }
    };
    const handled = promise => { promise.catch(() => {}); return promise; };
    const streamState = value => {
        const state = getStreamState(value);
        if (!state) throw new TypeError("Invalid WritableStream receiver");
        return state;
    };
    const controllerState = value => {
        const state = getControllerState(value);
        if (!state) throw new TypeError("Invalid WritableStreamDefaultController receiver");
        return state;
    };
    const writerState = value => {
        const state = getWriterState(value);
        if (!state) throw new TypeError("Invalid WritableStreamDefaultWriter receiver");
        return state;
    };
    const object = value => value == null ? {} : Object(value);
    function clearAlgorithms(controller) {
        controller.source = null;
        controller.write = null;
        controller.close = null;
        controller.abort = null;
        controller.size = null;
    }
    function rejectReady(writer, reason) {
        if (!writer) return;
        const state = writerState(writer);
        if (!state.ready.pending) state.ready = deferred();
        reject(state.ready, reason);
        handled(state.ready.promise);
    }
    function rejectClosed(writer, reason) {
        if (!writer) return;
        const state = writerState(writer);
        if (!state.closed.pending) state.closed = deferred();
        reject(state.closed, reason);
        handled(state.closed.promise);
    }
    function updateBackpressure(stream) {
        const state = streamState(stream);
        if (state.status !== "writable" || state.closeRequested) return;
        const control = controllerState(state.controller);
        const backpressure = control.highWaterMark - state.total <= 0;
        if (backpressure === state.backpressure) return;
        const writer = state.writer && writerState(state.writer);
        if (writer) {
            if (backpressure) writer.ready = deferred();
            else resolve(writer.ready, undefined);
        }
        state.backpressure = backpressure;
    }
    function finishErroring(stream) {
        const state = streamState(stream);
        if (state.status !== "erroring" || state.inFlight || !state.started) return;
        /* An abort sink algorithm is application code. A tag-zero cleanup
         * reaction may settle state, but its owner-tagged peer invokes it. */
        const control = controllerState(state.controller);
        if (state.pendingAbort && !sameOwner(control) &&
            !ownerFailed(control.owner)) return;
        const reason = state.error;
        state.status = "errored";
        const pending = state.pendingAbort;
        state.pendingAbort = null;
        const delayedClose = [];
        for (const entry of state.queue.splice(0)) {
            if (pending && entry.close) delayedClose.push(entry.completion);
            else reject(entry.completion, reason);
        }
        const rejectQueuedCloses = () => {
            for (const completion of delayedClose) reject(completion, reason);
        };
        state.total = 0;
        if (!pending) {
            clearAlgorithms(control);
            rejectClosed(state.writer, reason);
            return;
        }
        if (pending.wasAlreadyErroring || ownerFailed(control.owner)) {
            clearAlgorithms(control);
            if (pending.wasAlreadyErroring) reject(pending.completion, reason);
            else resolve(pending.completion, undefined);
            rejectQueuedCloses();
            rejectClosed(state.writer, reason);
            return;
        }
        let result;
        try { result = control.abort ? control.abort.call(control.source, pending.reason) : undefined; }
        catch (error) {
            clearAlgorithms(control);
            reject(pending.completion, error);
            rejectQueuedCloses();
            rejectClosed(state.writer, reason);
            return;
        }
        clearAlgorithms(control);
        observeCleanup(Promise.resolve(result),
            () => {
                resolve(pending.completion, undefined);
                rejectQueuedCloses();
                rejectClosed(state.writer, reason);
            },
            error => {
                reject(pending.completion, error);
                rejectQueuedCloses();
                rejectClosed(state.writer, reason);
            });
    }
    function startErroring(stream, reason) {
        const state = streamState(stream);
        if (state.status === "erroring") { finishErroring(stream); return; }
        if (state.status !== "writable") return;
        state.status = "erroring";
        state.error = reason;
        rejectReady(state.writer, reason);
        finishErroring(stream);
    }
    function advance(stream) {
        const state = streamState(stream);
        if (!state.started || state.inFlight) return;
        if (state.status === "erroring") { finishErroring(stream); return; }
        if (state.status !== "writable" || !state.queue.length) return;
        const control = controllerState(state.controller);
        if (ownerFailed(control.owner)) {
            startErroring(stream, new Error("WritableStream sink owner abandoned"));
            return;
        }
        const entry = state.queue[0];
        state.inFlight = entry;
        let result;
        try {
            const method = entry.close ? control.close : control.write;
            result = method ? (entry.close
                ? method.call(control.source)
                : method.call(control.source, entry.chunk, state.controller)) : undefined;
        } catch (error) {
            state.inFlight = null;
            state.queue.shift();
            if (!entry.close) state.total = Math.max(0, state.total - entry.size);
            reject(entry.completion, error);
            startErroring(stream, error);
            finishErroring(stream);
            return;
        }
        const operation = Promise.resolve(result);
        observeCleanup(operation, () => {
            state.inFlight = null;
            state.queue.shift();
            if (entry.close) {
                state.status = "closed";
                clearAlgorithms(control);
                resolve(entry.completion, undefined);
                if (state.pendingAbort) {
                    resolve(state.pendingAbort.completion, undefined);
                    state.pendingAbort = null;
                }
                if (state.writer) resolve(writerState(state.writer).closed, undefined);
                return;
            }
            state.total = Math.max(0, state.total - entry.size);
            resolve(entry.completion, undefined);
            updateBackpressure(stream);
            if (ownerFailed(control.owner))
                startErroring(stream, new Error("WritableStream sink owner abandoned"));
        }, error => {
            state.inFlight = null;
            state.queue.shift();
            if (!entry.close) state.total = Math.max(0, state.total - entry.size);
            reject(entry.completion, error);
            if (entry.close && state.pendingAbort) {
                reject(state.pendingAbort.completion, error);
                state.pendingAbort = null;
            }
            startErroring(stream, error);
            finishErroring(stream);
        });
        /* Cleanup runs under tag zero. The next sink algorithm must remain
         * a reaction of the creating run, and is dropped if it abandons. */
        operation.then(() => advance(stream), () => finishErroring(stream));
    }
    function close(stream) {
        const state = streamState(stream);
        if (!sameOwner(controllerState(state.controller)))
            return Promise.reject(ownerError());
        if (state.status === "errored" || state.status === "closed" || state.closeRequested)
            return Promise.reject(new TypeError("Stream is closing or closed"));
        state.closeRequested = true;
        if (state.writer) resolve(writerState(state.writer).ready, undefined);
        const completion = deferred();
        state.queue.push({ close: true, completion });
        advance(stream);
        return completion.promise;
    }
    function abort(stream, reason) {
        const state = streamState(stream);
        if (!sameOwner(controllerState(state.controller)))
            return Promise.reject(ownerError());
        if (state.status === "closed" || state.status === "errored")
            return Promise.resolve(undefined);
        controllerState(state.controller).abortController.abort(reason);
        if (state.status === "closed" || state.status === "errored")
            return Promise.resolve(undefined);
        if (state.pendingAbort) return state.pendingAbort.completion.promise;
        const completion = deferred();
        const wasAlreadyErroring = state.status === "erroring";
        state.pendingAbort = { completion, reason, wasAlreadyErroring };
        if (!wasAlreadyErroring) startErroring(stream, reason);
        return completion.promise;
    }
    class WritableStreamDefaultController {
        #state;
        static { getControllerState = value => value.#state; }
        constructor() {
            if (arguments[0] !== controllerToken) throw new TypeError("Illegal constructor");
            this.#state = arguments[1];
        }
        get signal() { return controllerState(this).abortController.signal; }
        error(reason) { startErroring(controllerState(this).stream, reason); }
    }
    class WritableStreamDefaultWriter {
        #state;
        static { getWriterState = value => value.#state; }
        constructor(stream) {
            if (arguments.length === 0) throw new TypeError("Stream is required");
            const state = streamState(stream);
            if (!sameOwner(controllerState(state.controller))) throw ownerError();
            if (state.writer) throw new TypeError("Stream is locked");
            const ready = deferred(), closed = deferred();
            this.#state = { stream, ready, closed };
            state.writer = this;
            if (state.status === "closed") {
                resolve(ready, undefined);
                resolve(closed, undefined);
            } else if (state.status === "errored") {
                rejectReady(this, state.error);
                rejectClosed(this, state.error);
            } else if (state.status === "erroring") {
                rejectReady(this, state.error);
            } else if (!state.backpressure || state.closeRequested)
                resolve(ready, undefined);
        }
        get closed() { return writerState(this).closed.promise; }
        get ready() { return writerState(this).ready.promise; }
        get desiredSize() {
            const writer = writerState(this);
            if (!writer.stream) throw new TypeError("Writer was released");
            const stream = streamState(writer.stream);
            if (stream.status === "errored" || stream.status === "erroring") return null;
            if (stream.status === "closed") return 0;
            return controllerState(stream.controller).highWaterMark - stream.total;
        }
        abort(reason) {
            const writer = writerState(this);
            return writer.stream ? abort(writer.stream, reason)
                                 : Promise.reject(new TypeError("Writer was released"));
        }
        close() {
            const writer = writerState(this);
            return writer.stream ? close(writer.stream)
                                 : Promise.reject(new TypeError("Writer was released"));
        }
        write(chunk) {
            const writer = writerState(this);
            if (!writer.stream) return Promise.reject(new TypeError("Writer was released"));
            const streamObject = writer.stream;
            const stream = streamState(streamObject);
            const control = controllerState(stream.controller);
            if (!sameOwner(control)) return Promise.reject(ownerError());
            let size;
            try {
                const sizeAlgorithm = control.size;
                size = sizeAlgorithm ? Number(sizeAlgorithm(chunk)) : 1;
            }
            catch (error) { startErroring(streamObject, error); return Promise.reject(error); }
            if (!Number.isFinite(size) || size < 0) {
                const error = new RangeError("Invalid chunk size");
                startErroring(streamObject, error);
                return Promise.reject(error);
            }
            if (!writer.stream || stream.writer !== this)
                return Promise.reject(new TypeError("Writer was released"));
            if (stream.status === "errored" || stream.status === "erroring")
                return Promise.reject(stream.error);
            if (stream.status === "closed" || stream.closeRequested)
                return Promise.reject(new TypeError("Stream is closing or closed"));
            if (stream.queue.length >= limit)
                return Promise.reject(new RangeError("WritableStream queue capacity exceeded"));
            const completion = deferred();
            stream.queue.push({ close: false, chunk, size, completion });
            stream.total += size;
            updateBackpressure(writer.stream);
            advance(writer.stream);
            return completion.promise;
        }
        releaseLock() {
            const writer = writerState(this);
            if (!writer.stream) return;
            const stream = streamState(writer.stream);
            stream.writer = null;
            writer.stream = null;
            const error = new TypeError("Writer was released");
            rejectReady(this, error);
            rejectClosed(this, error);
        }
    }
    class WritableStream {
        #state;
        static { getStreamState = value => value.#state; }
        constructor(underlyingSink = {}, strategy = {}) {
            if (underlyingSink === null) throw new TypeError("Underlying sink is null");
            const source = object(underlyingSink);
            const settings = object(strategy);
            if (source.type !== undefined) throw new RangeError("Invalid WritableStream sink type");
            const size = settings.size;
            if (size !== undefined && typeof size !== "function")
                throw new TypeError("Strategy size must be callable");
            const highWaterMark = settings.highWaterMark === undefined
                ? 1 : Number(settings.highWaterMark);
            if (Number.isNaN(highWaterMark) || highWaterMark < 0)
                throw new RangeError("Invalid highWaterMark");
            const start = source.start, write = source.write;
            const closeAlgorithm = source.close, abortAlgorithm = source.abort;
            for (const method of [start, write, closeAlgorithm, abortAlgorithm])
                if (method !== undefined && typeof method !== "function")
                    throw new TypeError("Underlying sink algorithm must be callable");
            const control = { stream: this, source, size, highWaterMark,
                start, write, close: closeAlgorithm, abort: abortAlgorithm,
                abortController: new AbortController(), owner: ownerTag() };
            const controller = new WritableStreamDefaultController(controllerToken, control);
            this.#state = { status: "writable", error: undefined, writer: null,
                controller, queue: [], total: 0, inFlight: null, started: false,
                closeRequested: false, pendingAbort: null,
                backpressure: highWaterMark <= 0 };
            let result;
            try { result = start ? start.call(source, controller) : undefined; }
            catch (error) { startErroring(this, error); throw error; }
            const operation = Promise.resolve(result);
            observeCleanup(operation, () => {
                const state = streamState(this);
                state.started = true;
                if (ownerFailed(control.owner))
                    startErroring(this, new Error("WritableStream sink owner abandoned"));
            }, error => {
                streamState(this).started = true;
                startErroring(this, error);
            });
            /* The cleanup observer cannot invoke application sink methods. */
            operation.then(() => advance(this), () => finishErroring(this));
        }
        get locked() { return streamState(this).writer !== null; }
        abort(reason) {
            return streamState(this).writer
                ? Promise.reject(new TypeError("Stream is locked")) : abort(this, reason);
        }
        close() {
            return streamState(this).writer
                ? Promise.reject(new TypeError("Stream is locked")) : close(this);
        }
        getWriter() { return new WritableStreamDefaultWriter(this); }
    }
    for (const C of [WritableStream, WritableStreamDefaultWriter,
                     WritableStreamDefaultController]) {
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
    return Object.freeze({
        status(stream) { return streamState(stream).status; },
        error(stream) { return streamState(stream).error; },
        closeRequested(stream) { return streamState(stream).closeRequested; }
    });
})
