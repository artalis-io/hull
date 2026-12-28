// SPDX-License-Identifier: AGPL-3.0-or-later
(decode => {
"use strict";
function expose(C) {
    const p = C.prototype;
    for (const k of Object.getOwnPropertyNames(p))
        if (k !== "constructor") Object.defineProperty(p, k, { enumerable: true });
    Object.defineProperty(p, Symbol.toStringTag, { value: C.name, configurable: true });
    Object.defineProperty(globalThis, C.name, { value: C, configurable: true, writable: true });
}
function string(v) {
    const s = "".concat(v);
    if (s.length > 65536) throw new RangeError("Web string too large");
    return s;
}
