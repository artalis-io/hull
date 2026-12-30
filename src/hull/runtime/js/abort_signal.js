// SPDX-License-Identifier: AGPL-3.0-or-later
// Experimental standalone abort semantics. Request abandonment remains native.
((scheduleTimeout, trustedEvent, PrivateWeakRef) => {
    "use strict";
    // A live root must not own a discarded dependent. The weak constructor
    // is private to this boot closure and is never exposed to application JS.
    let record;
    const token = {};
    const deref = PrivateWeakRef.prototype.deref;
    const abortError = () => new DOMException("", "AbortError");
    function prune(root) {
        const state = record(root);
        state.cursor ??= state.dependents.values();
        // Incremental sweep bounds cleanup work during each new composition.
        for (let i = 0; i < 16; i++) {
            const next = state.cursor.next();
            if (next.done) {
                state.cursor = state.dependents.values();
                break;
            }
            if (!deref.call(next.value)) state.dependents.delete(next.value);
        }
    }
    function signalAbort(signal, reason) {
        const state = record(signal);
        if (state.aborted) return;
        state.aborted = true;
        state.reason = reason;
        // Flattened root links ensure all dependents become aborted before
        // any abort event handler can inspect another dependent.
        const pending = [];
        for (const link of state.dependents) {
            const dependent = deref.call(link);
            if (!dependent) continue;
            const child = record(dependent);
            if (child.aborted) continue;
            child.aborted = true;
            child.reason = reason;
            pending.push(dependent);
        }
        for (const dependent of pending) {
            const child = record(dependent);
            for (const [root, link] of child.links)
                record(root).dependents.delete(link);
            child.links.length = 0;
            child.roots.length = 0;
        }
        state.dependents.clear();
        state.cursor = null;
        signal.dispatchEvent(trustedEvent("abort"));
        for (const dependent of pending)
            dependent.dispatchEvent(trustedEvent("abort"));
    }
    class AbortSignal extends EventTarget {
        #state;
        static { record = value => value.#state; }
        constructor(secret) {
            if (secret !== token) throw new TypeError("Illegal constructor");
            super();
            this.#state = { aborted: false, reason: undefined,
                roots: [], links: [], dependents: new Set(), cursor: null,
                onabort: null };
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
            for (const root of roots) {
                const link = new PrivateWeakRef(signal);
                record(root).dependents.add(link);
                state.links.push([root, link]);
                prune(root);
            }
            return signal;
        }
    }
    class AbortController {
        #signal = new AbortSignal(token);
        get signal() { return this.#signal; }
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
