// SPDX-License-Identifier: AGPL-3.0-or-later
// Synchronous File API foundation. Backing byte arrays are private and never
// returned to application code. Slices and Blob parts share owned segments.
(() => {
    "use strict";
    const records = new WeakMap();
    const MAX_BYTES = 4 * 1024 * 1024;
    const charge = globalThis.__hullBlobCharge;
    delete globalThis.__hullBlobCharge;
    const AB = ArrayBuffer;
    const U8 = Uint8Array;
    const isView = AB.isView;
    const abLength = Object.getOwnPropertyDescriptor(AB.prototype, "byteLength").get;
    const typedProto = Object.getPrototypeOf(U8.prototype);
    const typedLength = Object.getOwnPropertyDescriptor(typedProto, "byteLength").get;
    const typedOffset = Object.getOwnPropertyDescriptor(typedProto, "byteOffset").get;
    const typedBuffer = Object.getOwnPropertyDescriptor(typedProto, "buffer").get;
    const dvLength = Object.getOwnPropertyDescriptor(DataView.prototype, "byteLength").get;
    const dvOffset = Object.getOwnPropertyDescriptor(DataView.prototype, "byteOffset").get;
    const dvBuffer = Object.getOwnPropertyDescriptor(DataView.prototype, "buffer").get;
    const set = U8.prototype.set;

    function usv(value) {
        const s = "".concat(value); // Web IDL ToString rejects Symbol.
        let out = "";
        for (let i = 0; i < s.length; i++) {
            const c = s.charCodeAt(i);
            if (c >= 0xD800 && c <= 0xDBFF) {
                const d = s.charCodeAt(i + 1);
                if (d >= 0xDC00 && d <= 0xDFFF) { out += s[i] + s[++i]; continue; }
                out += "\uFFFD";
            } else out += c >= 0xDC00 && c <= 0xDFFF ? "\uFFFD" : s[i];
        }
        return out;
    }
    function utf8(s) {
        // USVString above has removed lone surrogates.
        let length = 0;
        for (let i = 0; i < s.length; i++) {
            const c = s.codePointAt(i);
            if (c > 0xFFFF) i++;
            length += c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
            if (length > MAX_BYTES) throw new RangeError("Blob exceeds byte limit");
        }
        charge(length);
        const bytes = new U8(length);
        let at = 0;
        for (let i = 0; i < s.length; i++) {
            const c = s.codePointAt(i);
            if (c > 0xFFFF) i++;
            if (c < 0x80) bytes[at++] = c;
            else if (c < 0x800) {
                bytes[at++] = 0xC0 | c >> 6; bytes[at++] = 0x80 | c & 63;
            } else if (c < 0x10000) {
                bytes[at++] = 0xE0 | c >> 12;
                bytes[at++] = 0x80 | c >> 6 & 63;
                bytes[at++] = 0x80 | c & 63;
            } else {
                bytes[at++] = 0xF0 | c >> 18;
                bytes[at++] = 0x80 | c >> 12 & 63;
                bytes[at++] = 0x80 | c >> 6 & 63;
                bytes[at++] = 0x80 | c & 63;
            }
        }
        return bytes;
    }
    function mime(value) {
        if (value === undefined) return "";
        let s = "".concat(value);
        for (let i = 0; i < s.length; i++)
            if (s.charCodeAt(i) < 0x20 || s.charCodeAt(i) > 0x7E) return "";
        return s.toLowerCase();
    }
    function options(value) {
        if (value === undefined || value === null) return { type: "", endings: "transparent" };
        if (typeof value !== "object" && typeof value !== "function")
            throw new TypeError("Blob options must be a dictionary");
        const o = Object(value);
        const rawEndings = o.endings;
        const endings = rawEndings === undefined ? "transparent" : "".concat(rawEndings);
        if (endings !== "transparent" && endings !== "native") throw new TypeError("Invalid endings");
        return { type: mime(o.type), endings };
    }
    function snapshot(buffer, offset, length) {
        if (length > MAX_BYTES) throw new RangeError("Blob exceeds byte limit");
        charge(length);
        const bytes = new U8(length);
        set.call(bytes, new U8(buffer, offset, length));
        return bytes;
    }
    function convertPart(value) {
        const existing = records.get(value);
        if (existing) return { kind: "blob", value: existing };
        if (value instanceof AB || isView(value)) return { kind: "buffer", value };
        return { kind: "text", value: usv(value) };
    }
    function part(converted, endings) {
        const { kind, value } = converted;
        if (kind === "blob") return value.parts;
        if (value instanceof AB) return [[snapshot(value, 0, abLength.call(value)), 0, abLength.call(value)]];
        if (kind === "buffer") {
            const isDataView = value instanceof DataView;
            const buffer = (isDataView ? dvBuffer : typedBuffer).call(value);
            const offset = (isDataView ? dvOffset : typedOffset).call(value);
            const length = (isDataView ? dvLength : typedLength).call(value);
            return [[snapshot(buffer, offset, length), 0, length]];
        }
        let s = value;
        if (endings === "native") s = s.replace(/\r\n|\r/g, "\n"); // supported hosts use LF
        const bytes = utf8(s);
        return [[bytes, 0, bytes.length]];
    }
    function prepareBits(bits) {
        if (bits === undefined) bits = [];
        if (bits === null || (typeof bits !== "object" && typeof bits !== "function"))
            throw new TypeError("Blob parts must be a sequence");
        // Web IDL converts the sequence before its following dictionary.
        // The iterable is acquired once, and failures close it via for-of.
        const converted = [];
        for (const bit of bits) converted.push(convertPart(bit));
        return converted;
    }
    function buildConverted(converted, o) {
        const parts = [];
        let size = 0;
        for (const bit of converted) {
            for (const item of part(bit, o.endings)) {
                const len = item[2] - item[1];
                if (size + len > MAX_BYTES) throw new RangeError("Blob exceeds byte limit");
                parts.push(item); size += len;
            }
        }
        return { parts, size, type: o.type };
    }
    function build(bits, opt) {
        return buildConverted(prepareBits(bits), options(opt));
    }
    function state(value) {
        const r = records.get(value);
        if (!r) throw new TypeError("Invalid Blob receiver");
        return r;
    }
    function clampedSliceInteger(value, fallback) {
        if (value === undefined) return fallback;
        const n = +value; // Web IDL's ToNumber rejects BigInt.
        if (Number.isNaN(n) || n === 0) return 0;
        // [Clamp] long long rounds half to even and saturates. Blob's own
        // bounded size lets us saturate earlier without changing slice bounds.
        if (n >= MAX_BYTES) return MAX_BYTES;
        if (n <= -MAX_BYTES) return -MAX_BYTES;
        const magnitude = Math.abs(n);
        const whole = Math.floor(magnitude);
        const fraction = magnitude - whole;
        const rounded = whole + (fraction > 0.5 || (fraction === 0.5 && whole % 2 === 1) ? 1 : 0);
        return n < 0 ? -rounded : rounded;
    }
    function bound(index, size) {
        return Math.min(Math.max(index < 0 ? size + index : index, 0), size);
    }
    class Blob {
        constructor(blobParts, opts) { records.set(this, build(blobParts, opts)); }
        get size() { return state(this).size; }
        get type() { return state(this).type; }
        slice(start = 0, end, contentType = "") {
            const r = state(this);
            const from = bound(clampedSliceInteger(start, 0), r.size);
            const to = Math.max(from, bound(clampedSliceInteger(end, r.size), r.size));
            const parts = [];
            let cursor = 0;
            for (const [bytes, lo, hi] of r.parts) {
                const len = hi - lo;
                const a = Math.max(from - cursor, 0);
                const b = Math.min(to - cursor, len);
                if (b > a) parts.push([bytes, lo + a, lo + b]);
                cursor += len;
                if (cursor >= to) break;
            }
            const result = Object.create(Blob.prototype);
            records.set(result, { parts, size: to - from, type: mime(contentType) });
            return result;
        }
    }
    Object.defineProperty(Blob.prototype, Symbol.toStringTag, { value: "Blob", configurable: true });
    Object.defineProperty(Blob, "length", { value: 0 });
    Object.defineProperty(Blob.prototype, "slice", {
        ...Object.getOwnPropertyDescriptor(Blob.prototype, "slice"), enumerable: true
    });
    Object.defineProperty(Blob.prototype, "size", { ...Object.getOwnPropertyDescriptor(Blob.prototype, "size"), enumerable: true });
    Object.defineProperty(Blob.prototype, "type", { ...Object.getOwnPropertyDescriptor(Blob.prototype, "type"), enumerable: true });
    // The install hook removes this before any application code. The optional
    // File boot code uses it only during VM initialization.
    Object.defineProperty(globalThis, "__hullBlobInternal", {
        value: Object.freeze({ usv, state, prepareBits, buildConverted, mime }), configurable: true
    });
    Object.defineProperty(globalThis, "Blob", { value: Blob, writable: true, configurable: true });
})();
