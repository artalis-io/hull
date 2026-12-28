// SPDX-License-Identifier: AGPL-3.0-or-later
// Standalone stream piping. The native HTTP transport has a separate lifetime.
((ownerTag, ownerFailed, observeCleanup, streamOps) => {
    "use strict";
    // Capture the stream operations before application code can run. Piping must
    // not dispatch through application-replaced methods on stream instances.
    const readableLocked = Object.getOwnPropertyDescriptor(ReadableStream.prototype, "locked").get;
    const writableLocked = Object.getOwnPropertyDescriptor(WritableStream.prototype, "locked").get;
    const acquireReader = ReadableStream.prototype.getReader;
    const acquireWriter = WritableStream.prototype.getWriter;
    const read = ReadableStreamDefaultReader.prototype.read;
    const cancel = ReadableStreamDefaultReader.prototype.cancel;
    const releaseReader = ReadableStreamDefaultReader.prototype.releaseLock;
    const readerClosed = Object.getOwnPropertyDescriptor(ReadableStreamDefaultReader.prototype, "closed").get;
    const write = WritableStreamDefaultWriter.prototype.write;
    const close = WritableStreamDefaultWriter.prototype.close;
    const abort = WritableStreamDefaultWriter.prototype.abort;
    const releaseWriter = WritableStreamDefaultWriter.prototype.releaseLock;
    const writerReady = Object.getOwnPropertyDescriptor(WritableStreamDefaultWriter.prototype, "ready").get;
    const writerDesiredSize = Object.getOwnPropertyDescriptor(WritableStreamDefaultWriter.prototype, "desiredSize").get;
    const writerClosed = Object.getOwnPropertyDescriptor(WritableStreamDefaultWriter.prototype, "closed").get;
    const addAbort = EventTarget.prototype.addEventListener;
    const removeAbort = EventTarget.prototype.removeEventListener;
    const signalAborted = Object.getOwnPropertyDescriptor(AbortSignal.prototype, "aborted").get;
    const signalReason = Object.getOwnPropertyDescriptor(AbortSignal.prototype, "reason").get;
    const readableOps = streamOps[0], writableOps = streamOps[1];
    const markDisturbed = readableOps.markDisturbed;
    const readableStatus = readableOps.status;
    const readableError = readableOps.error;
    const queueEmpty = readableOps.queueEmpty;
    const writableStatus = writableOps.status;
    const writableError = writableOps.error;
    const writableCloseRequested = writableOps.closeRequested;

    function pipeTo(destination, options = {}) {
        const source = this;
        let preventClose, preventAbort, preventCancel, signal;
        try {
            // Validate both brands and both locks before changing either one.
            if (readableLocked.call(source) || writableLocked.call(destination))
                throw new TypeError("Cannot pipe a locked stream");
            const input = options == null ? {} : Object(options);
            preventAbort = Boolean(input.preventAbort);
            preventCancel = Boolean(input.preventCancel);
            preventClose = Boolean(input.preventClose);
            signal = input.signal;
            if (signal !== undefined) signalAborted.call(signal);
        } catch (error) { return Promise.reject(error); }

        const owner = ownerTag();
        let reader, writer;
        try {
            reader = acquireReader.call(source);
            writer = acquireWriter.call(destination);
            markDisturbed(source);
        } catch (error) {
            if (reader) releaseReader.call(reader);
            return Promise.reject(error);
        }
        let resolveResult, rejectResult;
        const result = new Promise((resolve, reject) => {
            resolveResult = resolve; rejectResult = reject;
        });
        let shutting = false, finished = false, sourceClosed = false, reading = false;
        let lastWrite = Promise.resolve();
        let lastWriteFailed = false, lastWriteError, hasPendingWrite = false;
        let abortListener;
        const initiallyAborted = signal !== undefined && signalAborted.call(signal);

        function finish(reason, success) {
            if (finished) return;
            finished = true;
            if (signal !== undefined && abortListener)
                removeAbort.call(signal, "abort", abortListener);
            releaseReader.call(reader);
            releaseWriter.call(writer);
            if (success) resolveResult(undefined);
            else rejectResult(reason);
        }
        function abandoned() {
            if (!ownerFailed(owner)) return false;
            shutting = true;
            finish(new Error("Stream pipe owner abandoned"), false);
            return true;
        }
        function watch(promise) {
            observeCleanup(promise, abandoned, abandoned);
            return promise;
        }
        function shutdown(reason, actions, success = false) {
            if (shutting || finished) return;
            shutting = true;
            const act = () => {
                if (abandoned() || finished) return;
                if (success && lastWriteFailed) {
                    finish(lastWriteError, false);
                    return;
                }
                let firstFailure = false, firstError;
                const next = index => {
                    if (abandoned() || finished) return;
                    if (index === actions.length) {
                        finish(firstFailure ? firstError : reason,
                            success && !firstFailure);
                        return;
                    }
                    let completion;
                    try { completion = Promise.resolve(actions[index]()); }
                    catch (error) { completion = Promise.reject(error); }
                    watch(completion).then(() => next(index + 1), error => {
                        if (!firstFailure) { firstFailure = true; firstError = error; }
                        next(index + 1);
                    });
                };
                next(0);
            };
            // The final queued write represents all earlier serial writes.
            // With no write in flight, perform terminal actions immediately;
            // deferring them lets a closing destination commit first.
            if (hasPendingWrite) watch(lastWrite.catch(() => undefined)).then(act);
            else act();
        }
        function sourceError(reason) {
            shutdown(reason, preventAbort ? [] : [() => abort.call(writer, reason)]);
        }
        function destinationError(reason) {
            shutdown(reason, preventCancel || readableStatus(source) !== "readable"
                ? [] : [() => cancel.call(reader, reason)]);
        }
        function sourceClose() {
            const status = writableStatus(destination);
            if (status === "errored" || status === "erroring") {
                destinationError(writableError(destination));
                return;
            }
            const actions = preventClose || status === "closed" ? [] :
                writableCloseRequested(destination)
                    ? [() => writerClosed.call(writer)]
                    : [() => close.call(writer)];
            shutdown(undefined, actions, true);
        }
        function pump() {
            if (shutting || finished || abandoned()) return;
            let ready, desiredSize;
            try {
                desiredSize = writerDesiredSize.call(writer);
                if (desiredSize <= 0) ready = writerReady.call(writer);
            }
            catch (error) { destinationError(error); return; }
            const readNext = () => {
                if (shutting || finished || abandoned()) return;
                let next;
                try { reading = true; next = read.call(reader); }
                catch (error) { sourceError(error); return; }
                watch(next).then(item => {
                    reading = false;
                    if (shutting || finished || abandoned()) return;
                    if (item.done) {
                        sourceClose();
                        return;
                    }
                    let written;
                    try { written = write.call(writer, item.value); }
                    catch (error) { destinationError(error); return; }
                    const thisWrite = lastWrite = watch(Promise.resolve(written));
                    hasPendingWrite = true;
                    thisWrite.then(() => {
                        if (lastWrite === thisWrite) hasPendingWrite = false;
                    }, error => {
                        if (lastWrite === thisWrite) hasPendingWrite = false;
                        lastWriteFailed = true;
                        lastWriteError = error;
                        destinationError(error);
                    });
                    if (sourceClosed && queueEmpty(source))
                        sourceClose();
                    else pump();
                }, error => { reading = false; sourceError(error); });
            };
            if (ready) watch(ready).then(readNext, destinationError);
            else readNext();
        }

        // A closed reader can still have a final read result waiting to be
        // delivered. The private queue check avoids dropping that result while
        // allowing an empty closed source to finish under zero backpressure.
        if (signal !== undefined) {
            abortListener = () => {
                if (!initiallyAborted && readableStatus(source) === "errored") {
                    sourceError(readableError(source));
                    return;
                }
                if (!initiallyAborted && readableStatus(source) === "closed" &&
                    queueEmpty(source)) {
                    sourceClose();
                    return;
                }
                const reason = signalReason.call(signal);
                const actions = [];
                if (!preventAbort && writableStatus(destination) !== "closed" &&
                    writableStatus(destination) !== "errored" &&
                    writableStatus(destination) !== "erroring")
                    actions.push(() => abort.call(writer, reason));
                if (!preventCancel && readableStatus(source) === "readable")
                    actions.push(() => cancel.call(reader, reason));
                shutdown(reason, actions);
            };
            addAbort.call(signal, "abort", abortListener);
            if (signalAborted.call(signal)) abortListener();
        }
        if (!shutting) {
            const sourceState = readableStatus(source);
            const destinationState = writableStatus(destination);
            if (sourceState === "errored" && destinationState === "erroring" &&
                !preventAbort)
                destinationError(writableError(destination));
            else if (sourceState === "errored")
                sourceError(readableError(source));
            else if (destinationState === "errored" || destinationState === "erroring")
                destinationError(writableError(destination));
            else if (sourceState === "closed" && queueEmpty(source))
                sourceClose();
            else if (destinationState === "closed")
                destinationError(new TypeError("Destination is closed"));
        }
        watch(readerClosed.call(reader)).then(() => {
            sourceClosed = true;
            if (!reading && queueEmpty(source))
                sourceClose();
        }, sourceError);
        watch(writerClosed.call(writer)).then(() => {
            if (!shutting) destinationError(new TypeError("Destination closed before piping completed"));
        }, destinationError);
        if (!shutting) pump();
        return result;
    }
    Object.defineProperty(ReadableStream.prototype, "pipeTo",
        { value: pipeTo, writable: true, configurable: true, enumerable: true });
    if (streamOps[2]) {
        function pipeThrough(transform, options = {}) {
            const source = this;
            readableLocked.call(source);
            if (transform === null || transform === undefined)
                throw new TypeError("ReadableWritablePair is required");
            const pair = Object(transform);
            const output = pair.readable;
            readableLocked.call(output);
            const input = pair.writable;
            writableLocked.call(input);
            const opts = options == null ? {} : Object(options);
            const preventAbort = Boolean(opts.preventAbort);
            const preventCancel = Boolean(opts.preventCancel);
            const preventClose = Boolean(opts.preventClose);
            const signal = opts.signal;
            if (signal !== undefined) signalAborted.call(signal);
            // Option getters can acquire a lock during dictionary conversion.
            if (readableLocked.call(source) || writableLocked.call(input))
                throw new TypeError("Cannot pipe a locked stream");
            const completion = pipeTo.call(source, input,
                { preventAbort, preventCancel, preventClose, signal });
            // pipeThrough returns the readable side. The internal pipe promise
            // is intentionally handled without exposing a new continuation.
            observeCleanup(completion, () => {}, () => {});
            return output;
        }
        Object.defineProperty(ReadableStream.prototype, "pipeThrough",
            { value: pipeThrough, writable: true, configurable: true,
              enumerable: true });
    }
})
