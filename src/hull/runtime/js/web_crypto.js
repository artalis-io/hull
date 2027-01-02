// SPDX-License-Identifier: AGPL-3.0-or-later
((admit, random, uuidEnabled) => {
    "use strict";
    const proto = Object.getPrototypeOf(Uint8Array.prototype);
    const get = key => Object.getOwnPropertyDescriptor(proto, key).get;
    const tag = get(Symbol.toStringTag);
    const length = get("byteLength"), offset = get("byteOffset"), buffer = get("buffer");
    const integers = new Set(["Int8Array","Uint8Array","Uint8ClampedArray","Int16Array",
        "Uint16Array","Int32Array","Uint32Array","BigInt64Array","BigUint64Array"]);
    const hex = "0123456789abcdef";
    const methods = {
        getRandomValues(view) {
            if (this !== crypto || !ArrayBuffer.isView(view))
                throw new TypeError("Expected an ArrayBufferView");
            admit();
            if (!integers.has(tag.call(view)))
                throw new DOMException("Expected integer array", "TypeMismatchError");
            const n = length.call(view);
            if (n > 65536) throw new DOMException("Too many bytes", "QuotaExceededError");
            const bytes = new Uint8Array(buffer.call(view), offset.call(view), n);
            if (n) bytes.set(new Uint8Array(random(n)));
            return view;
        }
    };
    if (uuidEnabled) methods.randomUUID = function randomUUID() {
        if (this !== crypto) throw new TypeError("Invalid Crypto receiver");
        admit();
        const bytes = new Uint8Array(random(16));
        bytes[6] = (bytes[6] & 15) | 64;
        bytes[8] = (bytes[8] & 63) | 128;
        let text = "";
        for (let i = 0; i < bytes.length; i++) {
            if (i === 4 || i === 6 || i === 8 || i === 10) text += "-";
            text += hex[bytes[i] >> 4] + hex[bytes[i] & 15];
        }
        return text;
    };
    const crypto = Object.freeze(methods);
    Object.defineProperty(globalThis, "crypto", {value:crypto});
})
