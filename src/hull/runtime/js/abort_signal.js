// SPDX-License-Identifier: AGPL-3.0-or-later
// Experimental standalone abort semantics. Request abandonment remains native.
((scheduleTimeout, trustedEvent) => {
    "use strict";
    const records = new WeakMap();
    const controllers = new WeakMap();
    const token = {};
    const abortError = () => new DOMException("", "AbortError");
    const record = value => {
        const state = records.get(value);
        if (!state) throw new TypeError("Invalid AbortSignal receiver");
        return state;
    };
    function signalAbort(signal, reason) {
        const state = record(signal);
        if (state.aborted) return;
        state.aborted = true;
        state.reason = reason;
        // Flattened root links ensure all dependents become aborted before
        // any abort event handler can inspect another dependent.
        const pending = [];
        for (const dependent of state.dependents) {
            const child = record(dependent);
            if (child.aborted) continue;
            child.aborted = true;
            child.reason = reason;
            pending.push(dependent);
        }
        for (const dependent of pending) {
            const child = record(dependent);
            for (const root of child.roots)
                record(root).dependents.delete(dependent);
            child.roots.length = 0;
        }
        state.dependents.clear();
        signal.dispatchEvent(trustedEvent("abort"));
        for (const dependent of pending)
            dependent.dispatchEvent(trustedEvent("abort"));
    }
    class AbortSignal extends EventTarget {
        constructor(secret) {
            if (secret !== token) throw new TypeError("Illegal constructor");
            super();
            records.set(this, { aborted: false, reason: undefined,
                roots: [], dependents: new Set(), onabort: null });
        }
        get aborted() { return record(this).aborted; }
        get reason() { return record(this).reason; }
        throwIfAborted() {
            const state = record(this);
            if (state.aborted) throw state.reason;
        }
        get onabort() { return record(this).onabort; }
        set onabort(value) {
            const state = record(this);
            if (state.onabort) this.removeEventListener("abort", state.onabort);
            state.onabort = typeof value === "function" ? value : null;
            if (state.onabort) this.addEventListener("abort", state.onabort);
        }
        static abort(reason) {
            const signal = new AbortSignal(token);
            const state = record(signal);
            state.aborted = true;
            state.reason = reason === undefined ? abortError() : reason;
            return signal;
        }
        static timeout(milliseconds) {
            if (arguments.length === 0) throw new TypeError("Timeout is required");
            const number = +milliseconds;
            if (!Number.isFinite(number) || number < 0 || number > 86400000)
                throw new TypeError("Timeout is outside the supported range");
            const signal = new AbortSignal(token);
            scheduleTimeout(Math.trunc(number), () =>
                signalAbort(signal, new DOMException("", "TimeoutError")));
            return signal;
        }
        static any(signals) {
            const inputs = [];
            for (const value of signals) {
                record(value);
                inputs.push(value);
            }
            const signal = new AbortSignal(token);
            const state = record(signal);
            for (const input of inputs) {
                if (record(input).aborted) {
                    state.aborted = true;
                    state.reason = record(input).reason;
                    return signal;
                }
            }
            const roots = new Set();
            for (const input of inputs) {
                const parent = record(input);
                if (parent.roots.length) {
                    for (const root of parent.roots) roots.add(root);
                } else roots.add(input);
            }
            state.roots = Array.from(roots);
            for (const root of roots) record(root).dependents.add(signal);
            return signal;
        }
    }
    class AbortController {
        constructor() { controllers.set(this, new AbortSignal(token)); }
        get signal() {
            const signal = controllers.get(this);
            if (!signal) throw new TypeError("Invalid AbortController receiver");
            return signal;
        }
        abort(reason) {
            const signal = this.signal;
            if (record(signal).aborted) return;
            signalAbort(signal, reason === undefined ? abortError() : reason);
        }
    }
    for (const C of [AbortSignal, AbortController]) {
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
    for (const name of ["abort", "any", "timeout"])
        Object.defineProperty(AbortSignal, name, { enumerable: true });
})
