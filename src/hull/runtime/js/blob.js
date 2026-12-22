// SPDX-License-Identifier: AGPL-3.0-or-later
// File API foundation. Backing byte arrays are private and never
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
    const detached = Object.getOwnPropertyDescriptor(AB.prototype, "detached").get;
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
    function dictionary(value) {
        if (value == null) return {};
        if (Object(value) !== value) throw new TypeError("Expected a property bag");
        return value;
    }
    function options(value) {
        if (value === undefined || value === null) return { type: "", endings: "transparent" };
        const o = dictionary(value);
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
        if (value instanceof AB && detached.call(value)) return [];
        if (value instanceof AB) return [[snapshot(value, 0, abLength.call(value)), 0, abLength.call(value)]];
        if (kind === "buffer") {
            const isDataView = value instanceof DataView;
            const buffer = (isDataView ? dvBuffer : typedBuffer).call(value);
            if (buffer instanceof AB && detached.call(buffer)) return [];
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
        if (Object(bits) !== bits) throw new TypeError("Expected a sequence of Blob parts");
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
    function integer(value, fallback) {
        if (value === undefined) return fallback;
        const n = +value; // Web IDL's ToNumber rejects BigInt.
        // Web IDL [Clamp] rounds exact halves to the nearest even integer.
        if (Number.isNaN(n)) return 0;
        const floor = Math.floor(n);
        return n - floor === 0.5 && floor % 2 === 0 ? floor : Math.round(n);
    }
    function bound(index, size) {
        return Math.min(Math.max(index < 0 ? size + index : index, 0), size);
    }
    function copyBytes(record) {
        charge(record.size);
        const result = new U8(record.size);
        let offset = 0;
        for (const [bytes, lo, hi] of record.parts) {
            set.call(result, new U8(bytes.buffer, lo, hi - lo), offset);
            offset += hi - lo;
        }
        return result;
    }

    // Only copies leave the private segment list. Advance once per chunk,
    // preserving decoder state across both slice and chunk boundaries.
    function streamOf(record, text) {
        const decoder = text ? new TextDecoder() : null;
        let part = 0, cursor = 0;
        return new ReadableStream({
            type: text ? undefined : "bytes",
            pull(controller) {
                while (part < record.parts.length) {
                    const [bytes, lo, hi] = record.parts[part];
                    const start = lo + cursor;
                    const size = Math.min(65536, hi - start);
                    if (start + size === hi) { ++part; cursor = 0; }
                    else cursor += size;
                    if (!size) continue;
                    const chunk = snapshot(bytes.buffer, start, size);
                    const value = decoder ? decoder.decode(chunk, {stream:true}) : chunk;
                    if (!value.length) continue;
                    controller.enqueue(value);
                    return;
                }
                if (decoder) {
                    const tail = decoder.decode();
                    if (tail) controller.enqueue(tail);
                }
                controller.close();
                if (!text && controller.byobRequest) controller.byobRequest.respond(0);
            }
        });
    }
    class Blob {
        constructor(blobParts, opts) { records.set(this, build(blobParts, opts)); }
        async arrayBuffer() { return copyBytes(state(this)).buffer; }
        async bytes() { return copyBytes(state(this)); }
        async text() { return new TextDecoder().decode(copyBytes(state(this))); }
        stream() { return streamOf(state(this), false); }
        textStream() { return streamOf(state(this), true); }
        get size() { return state(this).size; }
        get type() { return state(this).type; }
        slice(start = 0, end, contentType = "") {
            const r = state(this);
            const from = bound(integer(start, 0), r.size);
            const to = Math.max(from, bound(integer(end, r.size), r.size));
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
    if (typeof TextDecoder !== "function") delete Blob.prototype.text;
    if (typeof ReadableByteStreamController !== "function") delete Blob.prototype.stream;
    if (typeof ReadableStream !== "function" || typeof TextDecoder !== "function")
        delete Blob.prototype.textStream;
    for (const name of ["arrayBuffer", "bytes", "text", "stream", "textStream"]) {
        if (Object.hasOwn(Blob.prototype, name))
            Object.defineProperty(Blob.prototype, name, {enumerable: true});
    }
    Object.defineProperty(Blob.prototype, Symbol.toStringTag, { value: "Blob", configurable: true });
    Object.defineProperty(Blob, "length", { value: 0 });
    Object.defineProperty(Blob.prototype, "slice", {
        ...Object.getOwnPropertyDescriptor(Blob.prototype, "slice"), enumerable: true
    });
    Object.defineProperty(Blob.prototype, "size", { ...Object.getOwnPropertyDescriptor(Blob.prototype, "size"), enumerable: true });
    Object.defineProperty(Blob.prototype, "type", { ...Object.getOwnPropertyDescriptor(Blob.prototype, "type"), enumerable: true });
    // Clone from the private record. Only immutable backing segments are
    // shared. Never consult a subclass constructor or shadowed metadata.
    function cloneBlob(input, FileCtor) {
        const r = records.get(input);
        if (!r) return undefined;
        const copy = Object.hasOwn(r, "name")
            ? new FileCtor([], r.name, {lastModified: r.lastModified})
            : new Blob();
        records.set(copy, {...r});
        return copy;
    }
    // Removed after File, FormData and structuredClone boot.
    Object.defineProperty(globalThis, "__hullBlobInternal", {
        value: Object.freeze({ usv, state, dictionary, prepareBits, buildConverted, mime, cloneBlob }), configurable: true
    });
    Object.defineProperty(globalThis, "Blob", { value: Blob, writable: true, configurable: true });
})();
