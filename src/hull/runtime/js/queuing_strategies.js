// SPDX-License-Identifier: AGPL-3.0-or-later
// Standalone WHATWG queueing strategies; stream queues retain their existing implementation.
(() => {
    "use strict";
    const countSize = { size() { return 1; } }.size;
    const byteLengthSize = { size(chunk) { return chunk.byteLength; } }.size;
    const highWaterMark = init => {
        if (init === null || init === undefined) throw new TypeError("QueuingStrategyInit is required");
        const value = Object(init).highWaterMark;
        if (value === undefined) throw new TypeError("highWaterMark is required");
        return +value;
    };
    class CountQueuingStrategy {
        #highWaterMark;
        constructor(init) { this.#highWaterMark = highWaterMark(init); }
        get highWaterMark() { return this.#highWaterMark; }
        get size() { return countSize; }
    }
    class ByteLengthQueuingStrategy {
        #highWaterMark;
        constructor(init) { this.#highWaterMark = highWaterMark(init); }
        get highWaterMark() { return this.#highWaterMark; }
        get size() { return byteLengthSize; }
    }
    for (const C of [CountQueuingStrategy, ByteLengthQueuingStrategy]) {
        for (const name of ["highWaterMark", "size"]) {
            const descriptor = Object.getOwnPropertyDescriptor(C.prototype, name);
            Object.defineProperty(C.prototype, name, { ...descriptor, enumerable: true });
        }
        Object.defineProperty(C.prototype, Symbol.toStringTag,
            { value: C.name, configurable: true });
        Object.defineProperty(globalThis, C.name,
            { value: C, configurable: true, writable: true });
    }
})();
