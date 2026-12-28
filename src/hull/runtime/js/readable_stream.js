// SPDX-License-Identifier: AGPL-3.0-or-later
// Experimental standalone default ReadableStream. Native HTTP streaming is separate.
((ownerTag, ownerFailed, observeCleanup, features) => {
    "use strict";
    let getStreamState, getControllerState, getReaderState;
    const controllerToken = {};
    const limit = 1024;
    const teeEnabled = (features & 1) !== 0;
    const iterationEnabled = (features & 2) !== 0;
    const byteEnabled = (features & 4) !== 0;
    let getByteControllerState;
    let getBYOBReaderState;
    let getBYOBRequestState;
    const transferBuffer = ArrayBuffer.prototype.transfer;
    const arrayBufferLength = Object.getOwnPropertyDescriptor(ArrayBuffer.prototype,
        "byteLength").get;
    const typedArrayPrototype = Object.getPrototypeOf(Uint8Array.prototype);
    const typedBuffer = Object.getOwnPropertyDescriptor(typedArrayPrototype, "buffer").get;
    const typedOffset = Object.getOwnPropertyDescriptor(typedArrayPrototype, "byteOffset").get;
    const typedLength = Object.getOwnPropertyDescriptor(typedArrayPrototype, "byteLength").get;
    const typedElementLength = Object.getOwnPropertyDescriptor(typedArrayPrototype, "length").get;
    const dataBuffer = Object.getOwnPropertyDescriptor(DataView.prototype, "buffer").get;
    const dataOffset = Object.getOwnPropertyDescriptor(DataView.prototype, "byteOffset").get;
    const dataLength = Object.getOwnPropertyDescriptor(DataView.prototype, "byteLength").get;
    const setBytes = Uint8Array.prototype.set;
    const viewTypes = [Uint8Array, Uint8ClampedArray, Int8Array, Uint16Array,
        Int16Array, Uint32Array, Int32Array, Float32Array, Float64Array,
        BigUint64Array, BigInt64Array].filter(type => typeof type === "function");
    const OwnerError = Error;
    const deferred = () => {
        let resolve, reject;
        const promise = new Promise((ok, fail) => { resolve = ok; reject = fail; });
        return { promise, resolve, reject };
    };
    const streamState = stream => {
        const state = getStreamState(stream);
        if (!state) throw new TypeError("Invalid ReadableStream receiver");
        return state;
    };
    const controllerState = controller => {
        const byteState = getByteControllerState(controller);
        if (byteState) return byteState;
        const state = getControllerState(controller);
        if (!state) throw new TypeError("Invalid ReadableStreamDefaultController receiver");
        return state;
    };
    const readerState = reader => {
        const byobState = getBYOBReaderState(reader);
        if (byobState) return byobState;
        const state = getReaderState(reader);
        if (!state) throw new TypeError("Invalid ReadableStreamDefaultReader receiver");
        return state;
    };
    const sameOwner = control => control.owner === 0n || control.owner === ownerTag();
    const ownerError = () => new OwnerError("ReadableStream source belongs to another request");
    const object = value => value == null ? {} : Object(value);
    function clearAlgorithms(controller) {
        controller.source = null;
        controller.pull = null;
        controller.cancel = null;
        controller.size = null;
    }
    function byobViewInfo(view, allowEmpty = false) {
        if (!ArrayBuffer.isView(view)) throw new TypeError("BYOB view is required");
        let buffer, offset, length, elementSize, constructor;
        try {
            buffer = typedBuffer.call(view);
            offset = typedOffset.call(view);
            length = typedLength.call(view);
            const elements = typedElementLength.call(view);
            elementSize = elements ? length / elements : 1;
            constructor = viewTypes.find(type => view instanceof type);
            if (!constructor) throw new TypeError("Unsupported typed array view");
        } catch (error) {
            if (!(view instanceof DataView)) throw error;
            buffer = dataBuffer.call(view);
            offset = dataOffset.call(view);
            length = dataLength.call(view);
            elementSize = 1;
            constructor = DataView;
        }
        if (allowEmpty) {
            // A zero-length attached buffer is valid input to the response
            // algorithm; its length is checked against the descriptor later.
            try { new Uint8Array(buffer, 0, 0); }
            catch (_) { throw new TypeError("BYOB view has detached storage"); }
        } else if (length === 0 || arrayBufferLength.call(buffer) === 0)
            throw new TypeError("BYOB view must have attached storage");
        return {buffer, offset, length, elementSize, constructor};
    }
    function byobResult(request) {
        const length = request.filled / request.elementSize;
        return request.constructor === DataView
            ? new DataView(request.buffer, request.offset, request.filled)
            : new request.constructor(request.buffer, request.offset, length);
    }
    function invalidateBYOBRequest(control) {
        const request = control.byobRequest;
        if (!request) return;
        const state = getBYOBRequestState(request);
        state.controller = null;
        state.view = null;
        control.byobRequest = null;
    }
    function transferPendingView(control) {
        if (!control.byobRequest) return;
        const request = control.pendingPullIntos[0];
        request.buffer = transferBuffer.call(request.buffer);
        invalidateBYOBRequest(control);
    }
    function queueReleasedBytes(control, request) {
        if (request.filled === 0) return;
        if (control.queue.length >= limit) {
            const error = new RangeError("Readable byte queue capacity exceeded");
            errorStream(control.stream, error);
            throw error;
        }
        // A released reader's descriptor can still be filled by its source.
        // Clone its prefix before discarding it; the descriptor's storage is
        // not returned to the next reader.
        let chunk;
        try {
            chunk = new Uint8Array(request.buffer.slice(request.offset,
                request.offset + request.filled));
        } catch (error) {
            errorStream(control.stream, error);
            throw error;
        }
        control.queue.push({chunk, size: request.filled});
        control.total += request.filled;
        request.filled = 0;
    }
    function settleBYOB(control, reader, request, done = false) {
        let value;
        try { value = byobResult(request); }
        catch (error) { errorStream(control.stream, error); return; }
        invalidateBYOBRequest(control);
        control.pendingPullIntos.shift();
        reader.requests.shift();
        request.resolve({value, done});
    }
    function fulfillDefaultRead(control, reader, value) {
        const request = reader.requests.shift();
        // An enqueued chunk replaces the buffer reserved for this read.
        if (control.pendingPullIntos[0] === request)
            control.pendingPullIntos.shift();
        request.resolve({value, done: false});
    }
    function commitBYOBResponse(control, buffer, count) {
        const descriptor = control.pendingPullIntos[0];
        const stream = streamState(control.stream);
        descriptor.buffer = buffer;
        invalidateBYOBRequest(control);
        if (stream.status === "closed") {
            if (descriptor.readerType !== "byob")
                control.pendingPullIntos.shift();
            const reader = stream.reader && readerState(stream.reader);
            if (reader && reader.byob) {
                while (reader.requests.length) {
                    const request = reader.requests[0];
                    if (control.pendingPullIntos[0] !== request) break;
                    settleBYOB(control, reader, request, true);
                }
            }
            return;
        }
        descriptor.filled += count;
        if (descriptor.readerType === "none") {
            queueReleasedBytes(control, descriptor);
            control.pendingPullIntos.shift();
        }
        // A released descriptor can feed a replacement reader's buffer.
        processBYOB(control);
        callPull(stream.controller);
    }
    function processBYOB(control) {
        const stream = streamState(control.stream);
        const reader = stream.reader && readerState(stream.reader);
        if (!reader || stream.status !== "readable") return;
        while (reader.requests.length) {
            const request = reader.requests[0];
            if (control.pendingPullIntos[0] !== request) {
                // A default reader without auto allocation has no descriptor.
                if (reader.byob || !control.queue.length) break;
                const head = control.queue.shift();
                control.total -= head.size;
                fulfillDefaultRead(control, reader, head.chunk);
                continue;
            }
            const available = Math.min(control.total,
                request.length - request.filled);
            let remaining = available;
            if (remaining > 0) {
                try {
                    transferPendingView(control);
                    const target = new Uint8Array(request.buffer,
                        request.offset, request.length);
                    while (remaining > 0) {
                        const entry = control.queue[0];
                        const count = Math.min(remaining, entry.size);
                        const part = new Uint8Array(entry.chunk.buffer,
                            entry.chunk.byteOffset, count);
                        setBytes.call(target, part, request.filled);
                        request.filled += count;
                        control.total -= count;
                        remaining -= count;
                        if (count === entry.size) control.queue.shift();
                        else {
                            entry.chunk = new Uint8Array(entry.chunk.buffer,
                                entry.chunk.byteOffset + count, entry.size - count);
                            entry.size -= count;
                        }
                    }
                } catch (error) { errorStream(control.stream, error); return; }
                if (stream.status !== "readable") return;
            }
            if (request.filled >= request.minBytes) {
                if (request.filled % request.elementSize !== 0) {
                    const remainder = request.filled % request.elementSize;
                    const start = request.offset + request.filled - remainder;
                    let tail;
                    try {
                        tail = new Uint8Array(request.buffer.slice(start,
                            start + remainder));
                    } catch (error) { errorStream(control.stream, error); return; }
                    control.queue.unshift({chunk: tail, size: remainder});
                    control.total += remainder;
                    request.filled -= remainder;
                }
                settleBYOB(control, reader, request);
                continue;
            }
            if (control.closeRequested && control.total === 0 &&
                request.filled % request.elementSize !== 0) {
                errorStream(control.stream,
                    new TypeError("Incomplete BYOB element at stream close"));
                return;
            }
            break;
        }
        if (control.closeRequested && control.total === 0)
            finishClose(control.stream);
    }
    function finishClose(stream, cancelPending = false) {
        const state = streamState(stream);
        if (state.status !== "readable") return;
        state.status = "closed";
        if (!cancelPending) clearAlgorithms(controllerState(state.controller));
        const reader = state.reader && readerState(state.reader);
        if (reader) {
            reader.closed.resolve(undefined);
            if (!reader.byob || cancelPending ||
                controllerState(state.controller).pendingPullIntos.length === 0) {
                for (const request of reader.requests.splice(0)) {
                    if (reader.byob && !cancelPending)
                        request.resolve({ value: byobResult(request), done: true });
                    else request.resolve({ value: undefined, done: true });
                }
            }
        }
        if (state.byte && cancelPending) {
            const control = controllerState(state.controller);
            invalidateBYOBRequest(control);
            control.pendingPullIntos.length = 0;
        }
    }
    function errorStream(stream, reason) {
        const state = streamState(stream);
        if (state.status !== "readable") return;
        state.status = "errored";
        state.error = reason;
        const controller = controllerState(state.controller);
        if (state.byte) {
            invalidateBYOBRequest(controller);
            controller.pendingPullIntos.length = 0;
        }
        controller.queue.length = 0;
        controller.total = 0;
        clearAlgorithms(controller);
        const reader = state.reader && readerState(state.reader);
        if (reader) {
            reader.closed.reject(reason);
            reader.closed.promise.catch(() => {});
            for (const request of reader.requests.splice(0)) request.reject(reason);
        }
    }
    function watchOwner(promise, control) {
        observeCleanup(promise, () => {
            if (ownerFailed(control.owner))
                errorStream(control.stream,
                    new OwnerError("ReadableStream source owner abandoned"));
        });
    }
    function desired(controller) {
        const state = controllerState(controller);
        const stream = streamState(state.stream);
        if (stream.status === "errored") return null;
        if (stream.status === "closed") return 0;
        return state.highWaterMark - state.total;
    }
    function callPull(controller) {
        const state = controllerState(controller);
        const stream = streamState(state.stream);
        if (stream.status === "readable" && ownerFailed(state.owner)) {
            errorStream(state.stream, new Error("ReadableStream source owner expired"));
            return;
        }
        if (stream.status === "readable" && !sameOwner(state)) {
            errorStream(state.stream, ownerError());
            return;
        }
        if (!state.started || state.closeRequested || stream.status !== "readable") return;
        const reader = stream.reader && readerState(stream.reader);
        if ((!reader || reader.requests.length === 0) && desired(controller) <= 0) return;
        if (state.pulling) { state.pullAgain = true; return; }
        state.pulling = true;
        let result;
        try { result = state.pull ? state.pull.call(state.source, controller) : undefined; }
        catch (error) { state.pulling = false; errorStream(state.stream, error); return; }
        const settled = Promise.resolve(result);
        settled.then(() => {
            state.pulling = false;
            if (state.pullAgain) { state.pullAgain = false; callPull(controller); }
        }, error => { state.pulling = false; errorStream(state.stream, error); });
        watchOwner(settled, state);
    }
    function cancel(stream, reason) {
        const state = streamState(stream);
        const source = controllerState(state.controller);
        if (!sameOwner(source) && !ownerFailed(source.owner))
            return Promise.reject(ownerError());
        state.disturbed = true;
        if (state.status === "closed") return Promise.resolve(undefined);
        if (state.status === "errored") return Promise.reject(state.error);
        const controller = controllerState(state.controller);
        controller.queue.length = 0;
        controller.total = 0;
        finishClose(stream, true);
        if (ownerFailed(controller.owner)) {
            clearAlgorithms(controller);
            return Promise.resolve(undefined);
        }
        let result;
        try {
            result = controller.cancel
                ? controller.cancel.call(controller.source, reason) : undefined;
        } catch (error) {
            clearAlgorithms(controller);
            return Promise.reject(error);
        }
        clearAlgorithms(controller);
        const completion = deferred();
        observeCleanup(Promise.resolve(result),
            () => completion.resolve(undefined),
            error => completion.reject(error));
        return completion.promise;
    }
    class ReadableStreamDefaultController {
        #state;
        static { getControllerState = controller => controller.#state; }
        constructor() {
            if (arguments[0] !== controllerToken)
                throw new TypeError("Illegal constructor");
            this.#state = arguments[1];
        }
        get desiredSize() { return desired(this); }
        close() {
            const state = controllerState(this);
            const stream = streamState(state.stream);
            if (stream.status !== "readable" || state.closeRequested)
                throw new TypeError("Stream is not open");
            state.closeRequested = true;
            if (state.queue.length === 0) finishClose(state.stream);
        }
        enqueue(chunk) {
            const state = controllerState(this);
            const stream = streamState(state.stream);
            if (stream.status !== "readable" || state.closeRequested)
                throw new TypeError("Stream is not open");
            const reader = stream.reader && readerState(stream.reader);
            if (reader && reader.requests.length) {
                reader.requests.shift().resolve({ value: chunk, done: false });
            } else {
                let size;
                try { size = state.size ? Number(state.size(chunk)) : 1; }
                catch (error) { errorStream(state.stream, error); throw error; }
                if (!Number.isFinite(size) || size < 0) {
                    const error = new RangeError("Invalid chunk size");
                    errorStream(state.stream, error);
                    throw error;
                }
                if (state.queue.length >= limit) {
                    const error = new RangeError("ReadableStream queue capacity exceeded");
                    errorStream(state.stream, error);
                    throw error;
                }
                state.queue.push({ chunk, size });
                state.total += size;
            }
            callPull(this);
        }
        error(reason) { errorStream(controllerState(this).stream, reason); }
    }
    class ReadableByteStreamController {
        #state;
        static { getByteControllerState = value => #state in value ? value.#state : undefined; }
        constructor() {
            if (arguments[0] !== controllerToken)
                throw new TypeError("Illegal constructor");
            this.#state = arguments[1];
        }
        get byobRequest() {
            const state = getByteControllerState(this);
            if (!state)
                throw new TypeError("Invalid ReadableByteStreamController receiver");
            if (!sameOwner(state)) throw ownerError();
            if (!state.pendingPullIntos.length) return null;
            if (!state.byobRequest) {
                const descriptor = state.pendingPullIntos[0];
                const view = new Uint8Array(descriptor.buffer,
                    descriptor.offset + descriptor.filled,
                    descriptor.length - descriptor.filled);
                state.byobRequest = new ReadableStreamBYOBRequest(
                    controllerToken, this, view);
            }
            return state.byobRequest;
        }
        get desiredSize() {
            if (!getByteControllerState(this))
                throw new TypeError("Invalid ReadableByteStreamController receiver");
            return desired(this);
        }
        close() {
            const state = getByteControllerState(this);
            if (!state) throw new TypeError("Invalid ReadableByteStreamController receiver");
            if (!sameOwner(state)) throw ownerError();
            const stream = streamState(state.stream);
            if (stream.status !== "readable" || state.closeRequested)
                throw new TypeError("Stream is not open");
            const reader = stream.reader && readerState(stream.reader);
            if (reader && reader.byob && reader.requests.length &&
                (state.total + reader.requests[0].filled) %
                    reader.requests[0].elementSize !== 0 && state.total === 0) {
                const error = new TypeError("Incomplete BYOB element at stream close");
                errorStream(state.stream, error);
                throw error;
            }
            state.closeRequested = true;
            processBYOB(state);
            if (state.queue.length === 0 && stream.status === "readable")
                finishClose(state.stream);
        }
        enqueue(chunk) {
            const state = getByteControllerState(this);
            if (!state) throw new TypeError("Invalid ReadableByteStreamController receiver");
            if (!sameOwner(state)) throw ownerError();
            if (!ArrayBuffer.isView(chunk))
                throw new TypeError("Byte stream chunk must be an ArrayBufferView");
            let backing, byteOffset, byteLength;
            try {
                backing = typedBuffer.call(chunk);
                byteOffset = typedOffset.call(chunk);
                byteLength = typedLength.call(chunk);
            } catch (_) {
                backing = dataBuffer.call(chunk);
                byteOffset = dataOffset.call(chunk);
                byteLength = dataLength.call(chunk);
            }
            if (byteLength === 0)
                throw new TypeError("Byte stream chunk must not be empty");
            const stream = streamState(state.stream);
            if (stream.status !== "readable" || state.closeRequested)
                throw new TypeError("Stream is not open");
            const reader = stream.reader && readerState(stream.reader);
            if ((!reader || reader.requests.length === 0 || reader.byob) &&
                state.queue.length >= limit) {
                const error = new RangeError("Readable byte queue capacity exceeded");
                errorStream(state.stream, error);
                throw error;
            }
            // QuickJS transfers the backing ArrayBuffer and detaches the
            // caller's view. The stream retains only the transferred buffer.
            const buffer = transferBuffer.call(backing);
            transferPendingView(state);
            if (state.pendingPullIntos.length &&
                state.pendingPullIntos[0].readerType === "none") {
                queueReleasedBytes(state, state.pendingPullIntos.shift());
            }
            const view = new Uint8Array(buffer, byteOffset, byteLength);
            if (reader && !reader.byob && reader.requests.length &&
                state.queue.length) {
                const head = state.queue.shift();
                state.total -= head.size;
                fulfillDefaultRead(state, reader, head.chunk);
            }
            if (reader && reader.requests.length && !reader.byob)
                fulfillDefaultRead(state, reader, view);
            else {
                state.queue.push({ chunk: view, size: byteLength });
                state.total += byteLength;
            }
            processBYOB(state);
            callPull(this);
        }
        error(reason) {
            const state = getByteControllerState(this);
            if (!state) throw new TypeError("Invalid ReadableByteStreamController receiver");
            if (!sameOwner(state)) throw ownerError();
            errorStream(state.stream, reason);
        }
    }
    class ReadableStreamBYOBRequest {
        #state;
        static { getBYOBRequestState = value => #state in value ? value.#state : undefined; }
        constructor() {
            if (arguments[0] !== controllerToken)
                throw new TypeError("Illegal constructor");
            this.#state = {controller: arguments[1], view: arguments[2]};
        }
        get view() {
            const state = getBYOBRequestState(this);
            if (!state) throw new TypeError("Invalid ReadableStreamBYOBRequest receiver");
            if (state.controller &&
                !sameOwner(getByteControllerState(state.controller)))
                throw ownerError();
            return state.view;
        }
        respond(bytesWritten) {
            const state = getBYOBRequestState(this);
            if (!state || !state.controller)
                throw new TypeError("BYOB request is invalidated");
            const control = getByteControllerState(state.controller);
            if (!sameOwner(control)) throw ownerError();
            if (arrayBufferLength.call(state.view.buffer) === 0)
                throw new TypeError("BYOB request view is detached");
            const count = Number(bytesWritten);
            if (!Number.isSafeInteger(count) || count < 0)
                throw new TypeError("Invalid BYOB byte count");
            const stream = streamState(control.stream);
            if (stream.status === "closed" ? count !== 0 :
                stream.status !== "readable" || count === 0)
                throw new TypeError("Invalid BYOB response length");
            if (count > state.view.byteLength)
                throw new RangeError("BYOB response exceeds the view");
            const descriptor = control.pendingPullIntos[0];
            commitBYOBResponse(control,
                transferBuffer.call(descriptor.buffer), count);
        }
        respondWithNewView(view) {
            const state = getBYOBRequestState(this);
            if (!state || !state.controller)
                throw new TypeError("BYOB request is invalidated");
            const control = getByteControllerState(state.controller);
            if (!sameOwner(control)) throw ownerError();
            const info = byobViewInfo(view, true);
            const descriptor = control.pendingPullIntos[0];
            const stream = streamState(control.stream);
            if (stream.status === "closed" ? info.length !== 0 :
                stream.status !== "readable" || info.length === 0)
                throw new TypeError("Invalid BYOB response length");
            if (info.offset !== descriptor.offset + descriptor.filled ||
                arrayBufferLength.call(info.buffer) !== descriptor.bufferLength ||
                info.length > descriptor.length - descriptor.filled)
                throw new RangeError("BYOB view does not match pending storage");
            commitBYOBResponse(control,
                transferBuffer.call(info.buffer), info.length);
        }
    }
    function releaseReader(reader) {
        const state = readerState(reader);
        if (!state.stream) return;
        const stream = streamState(state.stream);
        const control = controllerState(stream.controller);
        if (control.pendingPullIntos.length) {
            const first = control.pendingPullIntos[0];
            first.readerType = "none";
            control.pendingPullIntos.length = 1;
        }
        const error = new TypeError("Reader was released");
        for (const request of state.requests.splice(0)) request.reject(error);
        stream.reader = null;
        state.stream = null;
        state.closed.reject(error);
        state.closed.promise.catch(() => {});
        if (stream.status !== "readable") {
            state.closed = deferred();
            state.closed.reject(error);
            state.closed.promise.catch(() => {});
        }
    }
    class ReadableStreamDefaultReader {
        #state;
        static { getReaderState = reader => reader.#state; }
        constructor(stream) {
            if (arguments.length === 0) throw new TypeError("Stream is required");
            const state = streamState(stream);
            if (!sameOwner(controllerState(state.controller))) throw ownerError();
            if (state.reader) throw new TypeError("Stream is locked");
            const closed = deferred();
            this.#state = { stream, requests: [], closed };
            state.reader = this;
            if (state.status === "closed") closed.resolve(undefined);
            else if (state.status === "errored") {
                closed.reject(state.error);
                closed.promise.catch(() => {});
            }
        }
        get closed() { return readerState(this).closed.promise; }
        cancel(reason) {
            const state = readerState(this);
            if (!state.stream) return Promise.reject(new TypeError("Reader was released"));
            return cancel(state.stream, reason);
        }
        read() {
            const state = readerState(this);
            if (!state.stream) return Promise.reject(new TypeError("Reader was released"));
            const stream = streamState(state.stream);
            if (!sameOwner(controllerState(stream.controller)))
                return Promise.reject(ownerError());
            stream.disturbed = true;
            if (stream.status === "closed")
                return Promise.resolve({ value: undefined, done: true });
            if (stream.status === "errored") return Promise.reject(stream.error);
            const controller = controllerState(stream.controller);
            if (controller.queue.length) {
                const entry = controller.queue.shift();
                controller.total = Math.max(0, controller.total - entry.size);
                if (controller.closeRequested && controller.queue.length === 0)
                    finishClose(state.stream);
                else callPull(stream.controller);
                return Promise.resolve({ value: entry.chunk, done: false });
            }
            if (state.requests.length >= limit)
                return Promise.reject(new RangeError("ReadableStream read capacity exceeded"));
            const request = deferred();
            const length = controller.autoAllocateChunkSize;
            if (length !== undefined) {
                let buffer;
                try { buffer = new ArrayBuffer(length); }
                catch (error) { return Promise.reject(error); }
                Object.assign(request, {
                    buffer, offset: 0, length, bufferLength: length,
                    elementSize: 1, constructor: Uint8Array,
                    minBytes: 1, filled: 0, readerType: "default"
                });
                controller.pendingPullIntos.push(request);
            }
            state.requests.push(request);
            callPull(stream.controller);
            return request.promise;
        }
        releaseLock() { releaseReader(this); }
    }
    class ReadableStreamBYOBReader {
        #state;
        static { getBYOBReaderState = value => #state in value ? value.#state : undefined; }
        constructor(stream) {
            if (arguments.length === 0) throw new TypeError("Stream is required");
            const state = streamState(stream);
            if (!state.byte) throw new TypeError("BYOB requires a byte stream");
            if (!sameOwner(controllerState(state.controller))) throw ownerError();
            if (state.reader) throw new TypeError("Stream is locked");
            const closed = deferred();
            this.#state = {stream, requests: [], closed, byob: true};
            state.reader = this;
            if (state.status === "closed") closed.resolve(undefined);
            else if (state.status === "errored") {
                closed.reject(state.error);
                closed.promise.catch(() => {});
            }
        }
        get closed() { return readerState(this).closed.promise; }
        cancel(reason) {
            const state = readerState(this);
            if (!state.stream) return Promise.reject(new TypeError("Reader was released"));
            return cancel(state.stream, reason);
        }
        read(view, options = {}) {
            const state = readerState(this);
            let info, min;
            try {
                info = byobViewInfo(view);
                const opts = object(options);
                min = opts.min === undefined ? 1 : Number(opts.min);
                if (!Number.isSafeInteger(min) || min < 0)
                    throw new TypeError("Invalid BYOB minimum");
                if (min === 0) throw new TypeError("BYOB minimum must be positive");
                if (min * info.elementSize > info.length)
                    throw new RangeError("BYOB minimum exceeds view length");
            } catch (error) { return Promise.reject(error); }
            if (!state.stream) return Promise.reject(new TypeError("Reader was released"));
            const stream = streamState(state.stream);
            if (!sameOwner(controllerState(stream.controller)))
                return Promise.reject(ownerError());
            stream.disturbed = true;
            if (stream.status === "errored") return Promise.reject(stream.error);
            if (state.requests.length >= limit)
                return Promise.reject(new RangeError("BYOB read capacity exceeded"));
            let buffer;
            try { buffer = transferBuffer.call(info.buffer); }
            catch (error) { return Promise.reject(error); }
            const request = Object.assign(deferred(), {
                buffer, offset: info.offset, length: info.length,
                bufferLength: arrayBufferLength.call(buffer),
                elementSize: info.elementSize, constructor: info.constructor,
                minBytes: min * info.elementSize, filled: 0,
                readerType: "byob"
            });
            if (stream.status === "closed") {
                request.resolve({value: byobResult(request), done: true});
                return request.promise;
            }
            state.requests.push(request);
            const control = controllerState(stream.controller);
            control.pendingPullIntos.push(request);
            processBYOB(control);
            callPull(stream.controller);
            return request.promise;
        }
        releaseLock() { releaseReader(this); }
    }
    class ReadableStream {
        #state;
        static { getStreamState = stream => stream.#state; }
        constructor(underlyingSource = {}, strategy = {}) {
            if (underlyingSource === null) throw new TypeError("Underlying source is null");
            const source = object(underlyingSource);
            const settings = object(strategy);
            const sourceType = source.type;
            const bytes = sourceType !== undefined;
            if (bytes) {
                const type = String(sourceType);
                if (type !== "bytes") throw new TypeError("Invalid ReadableStream source type");
                if (!byteEnabled) throw new RangeError("Byte ReadableStreams are unsupported");
            }
            const size = settings.size;
            if (bytes && size !== undefined)
                throw new RangeError("Byte stream strategy size is unsupported");
            if (size !== undefined && typeof size !== "function")
                throw new TypeError("Strategy size must be callable");
            const highWaterMark = settings.highWaterMark === undefined
                ? (bytes ? 0 : 1) : Number(settings.highWaterMark);
            if (Number.isNaN(highWaterMark) || highWaterMark < 0)
                throw new RangeError("Invalid highWaterMark");
            const pull = source.pull, cancelAlgorithm = source.cancel;
            const start = source.start;
            let autoAllocateChunkSize;
            if (bytes) {
                autoAllocateChunkSize = source.autoAllocateChunkSize;
                if (autoAllocateChunkSize !== undefined) {
                    autoAllocateChunkSize = Math.trunc(+autoAllocateChunkSize);
                    if (!Number.isSafeInteger(autoAllocateChunkSize) ||
                        autoAllocateChunkSize <= 0)
                        throw new TypeError("Invalid autoAllocateChunkSize");
                }
            }
            if (start !== undefined && typeof start !== "function")
                throw new TypeError("Underlying start must be callable");
            if (pull !== undefined && typeof pull !== "function")
                throw new TypeError("Underlying pull must be callable");
            if (cancelAlgorithm !== undefined && typeof cancelAlgorithm !== "function")
                throw new TypeError("Underlying cancel must be callable");
            const control = { stream: this, source, queue: [], total: 0,
                highWaterMark, size, pull, cancel: cancelAlgorithm,
                pendingPullIntos: [], byobRequest: null, autoAllocateChunkSize,
                owner: ownerTag(),
                started: false, pulling: false, pullAgain: false, closeRequested: false };
            const controller = bytes
                ? new ReadableByteStreamController(controllerToken, control)
                : new ReadableStreamDefaultController(controllerToken, control);
            this.#state = { status: "readable", error: undefined, reader: null,
                controller, disturbed: false, byte: bytes };
            let result;
            try {
                if (start !== undefined) result = start.call(source, controller);
            } catch (error) { errorStream(this, error); throw error; }
            const settled = Promise.resolve(result);
            settled.then(() => {
                control.started = true;
                callPull(controller);
            }, error => errorStream(this, error));
            watchOwner(settled, control);
        }
        get locked() { return streamState(this).reader !== null; }
        cancel(reason) {
            if (streamState(this).reader) return Promise.reject(new TypeError("Stream is locked"));
            return cancel(this, reason);
        }
        getReader(options = {}) {
            if (options !== null && typeof options !== "object" &&
                typeof options !== "function")
                throw new TypeError("Reader options must be a dictionary");
            const mode = options == null ? undefined : Object(options).mode;
            if (mode !== undefined) {
                if (String(mode) === "byob" && byteEnabled)
                    return new ReadableStreamBYOBReader(this);
                throw new TypeError("Invalid ReadableStream reader mode");
            }
            return new ReadableStreamDefaultReader(this);
        }
    }
    if (teeEnabled) {
        function tee() {
            const source = this;
            const sourceState = streamState(source);
            const bytes = sourceState.byte;
            if (sourceState.reader) throw new TypeError("Stream is locked");
            let reader = new ReadableStreamDefaultReader(source);
            sourceState.disturbed = true;
            const owner = ownerTag();
            const canceled = [false, false];
            const reasons = [undefined, undefined];
            const cancelCompletion = deferred();
            let controllers = [null, null], reading = false, pending = null;
            let finished = false, released = false;
            let sourceClosed = false, sourceErrored = false, sourceError;
            function release() {
                if (released) return;
                released = true;
                reader.releaseLock();
            }
            function closeBranches(index, value) {
                if (finished) return;
                finished = true;
                for (let i = 0; i < 2; i++) {
                    if (canceled[i]) continue;
                    const controller = controllers[i];
                    try {
                        controller.close();
                        if (!bytes) continue;
                        const request = controller.byobRequest;
                        if (!request) continue;
                        // The source owns the initiating buffer until its read ends.
                        if (i === index && value !== undefined)
                            request.respondWithNewView(value);
                        else request.respond(0);
                    } catch (error) { controller.error(error); }
                }
                cancelCompletion.resolve(undefined);
                release();
            }
            function failBranches(reason, cancelSource = false) {
                if (finished) return;
                finished = true;
                for (let i = 0; i < 2; i++)
                    if (!canceled[i]) errorStream(branches[i], reason);
                cancelCompletion.resolve(undefined);
                if (cancelSource && !ownerFailed(owner)) {
                    const completion = reader.cancel(reason);
                    observeCleanup(completion, () => {}, () => {});
                }
                release();
            }
            function distributeBytes(index, request, value) {
                // Clone only the visible bytes before transferring the original.
                const target = request ? index : 0;
                const other = 1 - target;
                // Even after cancellation, a BYOB buffer belongs to its reader.
                const copy = !canceled[other] && (request || !canceled[target])
                    ? new Uint8Array(value) : value;
                if (!canceled[target]) {
                    if (request) request.respondWithNewView(value);
                    else controllers[target].enqueue(value);
                }
                if (!canceled[other]) controllers[other].enqueue(copy);
            }
            function pull(index) {
                if (finished || (canceled[0] && canceled[1]))
                    return Promise.resolve(undefined);
                if (ownerFailed(owner)) {
                    failBranches(new OwnerError("ReadableStream tee owner abandoned"));
                    return Promise.resolve(undefined);
                }
                if (reading) return bytes ? undefined : pending;
                reading = true;
                const request = bytes && controllers[index].byobRequest;
                if (bytes && Boolean(request) !== Boolean(readerState(reader).byob)) {
                    reader.releaseLock();
                    reader = request ? new ReadableStreamBYOBReader(source)
                                     : new ReadableStreamDefaultReader(source);
                    watchReader(reader);
                }
                const result = request ? reader.read(request.view) : reader.read();
                observeCleanup(result, () => {
                    if (ownerFailed(owner))
                        failBranches(new OwnerError("ReadableStream tee owner abandoned"));
                }, () => {
                    if (ownerFailed(owner))
                        failBranches(new OwnerError("ReadableStream tee owner abandoned"));
                });
                pending = result.then(({value, done}) => {
                    if (!bytes) reading = false;
                    if (finished) return;
                    if (ownerFailed(owner)) {
                        failBranches(new OwnerError("ReadableStream tee owner abandoned"));
                        return;
                    }
                    if (done) { closeBranches(index, value); return; }
                    try {
                        if (bytes) distributeBytes(index, request, value);
                        else for (let i = 0; i < 2; i++) {
                            if (!canceled[i]) controllers[i].enqueue(value);
                        }
                    } catch (error) { failBranches(error, true); return; }
                    reading = false;
                    if (sourceErrored) failBranches(sourceError);
                    else if (sourceClosed) closeBranches();
                    else if (bytes) {
                        // A partial BYOB response may leave demand on either branch.
                        for (const controller of controllers) callPull(controller);
                    }
                }, error => { reading = false; failBranches(error); });
                return bytes ? undefined : pending;
            }
            function cancelBranch(index, reason) {
                canceled[index] = true;
                reasons[index] = reason;
                if (canceled[0] && canceled[1] && !finished) {
                    finished = true;
                    if (ownerFailed(owner)) {
                        cancelCompletion.resolve(undefined);
                        release();
                    } else {
                        const completion = reader.cancel(reasons);
                        observeCleanup(completion,
                            () => { cancelCompletion.resolve(undefined); release(); },
                            error => { cancelCompletion.reject(error); release(); });
                    }
                }
                return cancelCompletion.promise;
            }
            const branches = [0, 1].map(index => new ReadableStream({
                type: bytes ? "bytes" : undefined,
                start(controller) { controllers[index] = controller; },
                pull() { return pull(index); },
                cancel(reason) { return cancelBranch(index, reason); }
            }));
            function watchReader(current) {
                // Switching reader modes rejects the previous closed promise.
                const closed = current.closed;
                closed.then(() => {
                    if (reader !== current) return;
                    if (reading) sourceClosed = true;
                    else closeBranches();
                }, error => {
                    if (reader !== current) return;
                    if (reading) { sourceErrored = true; sourceError = error; }
                    else failBranches(error);
                });
                observeCleanup(closed, () => {
                    if (ownerFailed(owner))
                        failBranches(new OwnerError("ReadableStream tee owner abandoned"));
                }, () => {
                    if (ownerFailed(owner))
                        failBranches(new OwnerError("ReadableStream tee owner abandoned"));
                });
            }
            watchReader(reader);
            return branches;
        }
        Object.defineProperty(ReadableStream.prototype, "tee",
            {value: tee, writable: true, configurable: true, enumerable: true});
    }
    if (iterationEnabled) {
        const iteratorStates = new WeakMap();
        const asyncIteratorPrototype = Object.getPrototypeOf(
            Object.getPrototypeOf(async function* () {}).prototype);
        const iteratorPrototype = Object.create(asyncIteratorPrototype);
        const iteratorState = iterator => {
            const state = iteratorStates.get(iterator);
            if (!state) throw new TypeError("Invalid ReadableStream async iterator");
            return state;
        };
        function flushAbandoned(state) {
            if (!ownerFailed(state.owner)) return;
            state.done = true;
            if (state.reader) {
                state.reader.releaseLock();
                state.reader = null;
            }
            for (const task of state.queue.splice(0))
                task.completion.reject(new OwnerError("ReadableStream iterator owner abandoned"));
        }
        function finishIteration(state, task, failed, value) {
            state.running = false;
            if (failed) task.completion.reject(value);
            else task.completion.resolve(value);
            flushAbandoned(state);
        }
        function runNextIteration(state) {
            if (state.running || state.queue.length === 0) return;
            flushAbandoned(state);
            if (state.queue.length) runIteration(state, state.queue.shift());
        }
        function runIteration(state, task) {
            state.running = true;
            // Cleanup can settle the iterator after its request abandons, but
            // only the owner-tagged reaction may start the next source read.
            observeCleanup(task.completion.promise,
                () => flushAbandoned(state), () => flushAbandoned(state));
            task.completion.promise.then(
                () => runNextIteration(state), () => runNextIteration(state));
            if (ownerFailed(state.owner)) {
                finishIteration(state, task, true,
                    new OwnerError("ReadableStream iterator owner abandoned"));
                return;
            }
            if (task.kind === "next") {
                if (state.done) {
                    finishIteration(state, task, false,
                        {value: undefined, done: true});
                    return;
                }
                let result;
                try { result = state.reader.read(); }
                catch (error) { finishIteration(state, task, true, error); return; }
                observeCleanup(Promise.resolve(result), value => {
                    if (ownerFailed(state.owner)) {
                        state.reader.releaseLock();
                        state.reader = null;
                        state.done = true;
                        finishIteration(state, task, true,
                            new OwnerError("ReadableStream iterator owner abandoned"));
                        return;
                    }
                    if (value.done) {
                        state.reader.releaseLock();
                        state.reader = null;
                        state.done = true;
                    }
                    finishIteration(state, task, false, value);
                }, error => {
                    state.reader.releaseLock();
                    state.reader = null;
                    state.done = true;
                    finishIteration(state, task, true, error);
                });
                return;
            }
            if (state.done) {
                finishIteration(state, task, false,
                    {value: task.value, done: true});
                return;
            }
            let result;
            try {
                result = state.preventCancel
                    ? Promise.resolve(undefined) : state.reader.cancel(task.value);
            } catch (error) {
                state.reader.releaseLock();
                state.reader = null;
                state.done = true;
                finishIteration(state, task, true, error);
                return;
            }
            // Web IDL releases the lock before the cancellation settles.
            state.reader.releaseLock();
            state.reader = null;
            state.done = true;
            observeCleanup(Promise.resolve(result), () =>
                finishIteration(state, task, ownerFailed(state.owner),
                    ownerFailed(state.owner)
                        ? new OwnerError("ReadableStream iterator owner abandoned")
                        : {value: task.value, done: true}), error =>
                finishIteration(state, task, true, error));
        }
        function enqueueIteration(iterator, kind, value) {
            const state = iteratorState(iterator);
            if (!sameOwner(state)) return Promise.reject(ownerError());
            if (state.queue.length >= limit)
                return Promise.reject(new RangeError("ReadableStream iterator capacity exceeded"));
            const task = {kind, value, completion: deferred()};
            if (state.running) state.queue.push(task);
            else runIteration(state, task);
            return task.completion.promise;
        }
        Object.defineProperties(iteratorPrototype, {
            next: {value: function next() {
                return enqueueIteration(this, "next", undefined);
            }, writable: true, configurable: true, enumerable: true},
            return: {value: function iteratorReturn(value) {
                return enqueueIteration(this, "return", value);
            }, writable: true, configurable: true, enumerable: true}
        });
        Object.defineProperty(iteratorPrototype.return, "name", {value: "return"});
        function values(options = {}) {
            if (options !== null && typeof options !== "object" &&
                typeof options !== "function")
                throw new TypeError("Iterator options must be a dictionary");
            const preventCancel = options == null ? false : Boolean(options.preventCancel);
            const reader = new ReadableStreamDefaultReader(this);
            try {
                const iterator = Object.create(iteratorPrototype);
                iteratorStates.set(iterator, {reader, owner: ownerTag(),
                    preventCancel, done: false, running: false, queue: []});
                return iterator;
            } catch (error) {
                reader.releaseLock();
                throw error;
            }
        }
        Object.defineProperty(ReadableStream.prototype, "values",
            {value: values, writable: true, configurable: true, enumerable: true});
        Object.defineProperty(ReadableStream.prototype, Symbol.asyncIterator,
            {value: values, writable: true, configurable: true, enumerable: true});
    }
    const globals = [ReadableStream, ReadableStreamDefaultController,
                     ReadableStreamDefaultReader];
    if (byteEnabled) globals.push(ReadableByteStreamController,
        ReadableStreamBYOBReader, ReadableStreamBYOBRequest);
    for (const C of globals) {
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
    // Kept only by the boot installer while pipeTo captures internal stream
    // operations. No application-visible name or property is introduced.
    return Object.freeze({
        disturbed(stream) { return streamState(stream).disturbed; },
        markDisturbed(stream) { streamState(stream).disturbed = true; },
        status(stream) { return streamState(stream).status; },
        error(stream) { return streamState(stream).error; },
        queueEmpty(stream) {
            const state = streamState(stream);
            return controllerState(state.controller).queue.length === 0;
        }
    });
})
