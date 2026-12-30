// SPDX-License-Identifier: AGPL-3.0-or-later
((admit, random) => {
    "use strict";
    const proto = Object.getPrototypeOf(Uint8Array.prototype);
    const get = key => Object.getOwnPropertyDescriptor(proto, key).get;
    const tag = get(Symbol.toStringTag);
    const length = get("byteLength"), offset = get("byteOffset"), buffer = get("buffer");
    const integers = new Set(["Int8Array","Uint8Array","Uint8ClampedArray","Int16Array",
        "Uint16Array","Int32Array","Uint32Array","BigInt64Array","BigUint64Array"]);
    const crypto = Object.freeze({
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
    });
    Object.defineProperty(globalThis, "crypto", {value:crypto});
})
