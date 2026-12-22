// SPDX-License-Identifier: AGPL-3.0-or-later
((classOf, detach) => {
    "use strict";
    const getter = (prototype, key) =>
        Object.getOwnPropertyDescriptor(prototype, key).get;
    const cloneBlob = globalThis.__hullBlobInternal?.cloneBlob;
    const FileCtor = globalThis.File;
    const bufferClass = classOf(new ArrayBuffer(0));
    const detached = getter(ArrayBuffer.prototype, "detached");
    const resizable = getter(ArrayBuffer.prototype, "resizable");
    const typed = Object.getPrototypeOf(Uint8Array.prototype);
    const views = new Map();
    for (const C of [Int8Array, Uint8Array, Uint8ClampedArray, Int16Array,
        Uint16Array, Int32Array, Uint32Array, Float32Array, Float64Array,
        BigInt64Array, BigUint64Array, globalThis.Float16Array]) {
        if (C) views.set(classOf(new C(0)), C);
    }
    const dataClass = classOf(new DataView(new ArrayBuffer(0)));
    const arrayClass = classOf([]), objectClass = classOf({});
    const dateClass = classOf(new Date(0)), regexpClass = classOf(/x/);
    const mapClass = classOf(new Map()), setClass = classOf(new Set());
    const errorClass = classOf(new Error());
    const boxed = new Map([Boolean, Number, String, BigInt].map(C =>
        [classOf(Object(C(0))), C.prototype.valueOf]));
    const flagNames = ["hasIndices", "global", "ignoreCase", "multiline",
        "dotAll", "unicode", "unicodeSets", "sticky"];

    function refuse() {
        throw new DOMException("Value cannot be cloned", "DataCloneError");
    }
    function checkBuffer(buffer) {
        if (classOf(buffer) !== bufferClass || detached.call(buffer) ||
            resizable.call(buffer)) refuse();
    }
    function bytes(buffer) {
        checkBuffer(buffer);
        return new Uint8Array(buffer);
    }
    function cloneError(value) {
        if (value instanceof DOMException)
            return new DOMException(value.message, value.name);
        const name = value.name;
        const C = [TypeError, RangeError, URIError, SyntaxError, EvalError,
            ReferenceError].find(type => type.name === name) || Error;
        const message = Object.getOwnPropertyDescriptor(value, "message");
        return message && "value" in message ? new C("".concat(message.value)) : new C();
    }
    const api = {
        structuredClone(value, options = {}) {
            if (!arguments.length) throw new TypeError("A value is required");
            if (options != null && typeof options !== "object" &&
                typeof options !== "function") throw new TypeError("Invalid clone options");
            const list = options == null ? undefined : options.transfer;
            const transfers = new Set();
            if (list !== undefined) {
                for (const item of list) {
                    if (item === null || (typeof item !== "object" &&
                        typeof item !== "function")) throw new TypeError("Expected an object");
                    checkBuffer(item);
                    if (transfers.has(item)) refuse();
                    transfers.add(item);
                }
            }
            const seen = new Map();
            function clone(input) {
                if (typeof input === "function" || typeof input === "symbol") refuse();
                if (input === null || typeof input !== "object") return input;
                if (seen.has(input)) return seen.get(input);
                if (cloneBlob) {
                    const copy = cloneBlob(input, FileCtor);
                    if (copy !== undefined) {
                        seen.set(input, copy);
                        return copy;
                    }
                }
                const kind = classOf(input);
                let out;
                if (kind === bufferClass) {
                    const source = bytes(input);
                    out = new ArrayBuffer(source.length);
                    if (!transfers.has(input)) new Uint8Array(out).set(source);
                } else if (kind === dataClass || views.has(kind)) {
                    const data = kind === dataClass;
                    const proto = data ? DataView.prototype : typed;
                    const buffer = clone(getter(proto, "buffer").call(input));
                    const offset = getter(proto, "byteOffset").call(input);
                    const length = getter(proto, data ? "byteLength" : "length").call(input);
                    const C = data ? DataView : views.get(kind);
                    out = new C(buffer, offset, length);
                } else if (kind === arrayClass || kind === objectClass) {
                    const array = kind === arrayClass;
                    const proto = Object.getPrototypeOf(input);
                    if (!array && proto !== null && proto !== Object.prototype) refuse();
                    out = array ? new Array(input.length) : {};
                    seen.set(input, out);
                    for (const key of Object.keys(input)) {
                        if (!Object.hasOwn(input, key)) continue;
                        Object.defineProperty(out, key, {value: clone(input[key]),
                            writable: true, enumerable: true, configurable: true});
                    }
                } else if (kind === mapClass) {
                    out = new Map();
                    seen.set(input, out);
                    for (const [k, v] of Array.from(Map.prototype.entries.call(input)))
                        out.set(clone(k), clone(v));
                } else if (kind === setClass) {
                    out = new Set();
                    seen.set(input, out);
                    for (const v of Array.from(Set.prototype.values.call(input)))
                        out.add(clone(v));
                } else if (kind === dateClass) {
                    out = new Date(Date.prototype.getTime.call(input));
                } else if (kind === regexpClass) {
                    let flags = "";
                    flagNames.forEach((name, i) => {
                        if (Object.hasOwn(RegExp.prototype, name) &&
                            getter(RegExp.prototype, name).call(input)) flags += "dgimsuvy"[i];
                    });
                    out = new RegExp(getter(RegExp.prototype, "source").call(input), flags);
                } else if (boxed.has(kind)) {
                    out = Object(boxed.get(kind).call(input));
                } else if (kind === errorClass) {
                    out = cloneError(input);
                    seen.set(input, out);
                    const cause = Object.getOwnPropertyDescriptor(input, "cause");
                    if (cause && "value" in cause)
                        Object.defineProperty(out, "cause", {value: clone(cause.value),
                            writable: true, configurable: true});
                } else refuse();
                seen.set(input, out);
                return out;
            }
            const result = clone(value);
            // Getters may mutate or detach a listed buffer. Revalidate every
            // entry and finish all allocating work before detaching any of them.
            for (const buffer of transfers) {
                checkBuffer(buffer);
                if (seen.has(buffer)) new Uint8Array(seen.get(buffer)).set(bytes(buffer));
            }
            // Enter native code once so an interrupt cannot split the commit.
            if (transfers.size) Reflect.apply(detach, undefined, Array.from(transfers));
            return result;
        }
    };
    Object.defineProperty(globalThis, "structuredClone", {
        value: api.structuredClone, writable: true, configurable: true
    });
})
