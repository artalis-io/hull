// SPDX-License-Identifier: AGPL-3.0-or-later
// Optional File extension; installed only after Blob and before app code.
(() => {
    "use strict";
    const { usv, state, prepareBits, buildConverted, mime } = globalThis.__hullBlobInternal;
    const files = new WeakSet();
    const now = Date.now.bind(Date);
    function fileState(value) {
        if (!files.has(value)) throw new TypeError("Invalid File receiver");
        return state(value);
    }
    class File extends Blob {
        constructor(fileBits, fileName, opts) {
            if (arguments.length < 2) throw new TypeError("File requires bits and name");
            if (fileBits === undefined) throw new TypeError("File bits must be a sequence");
            // Web IDL converts arguments left to right, then dictionary members
            // alphabetically: endings, lastModified, type.
            const bits = prepareBits(fileBits);
            const name = usv(fileName);
            if (opts !== undefined && opts !== null &&
                typeof opts !== "object" && typeof opts !== "function")
                throw new TypeError("File options must be a dictionary");
            const o = opts === undefined || opts === null ? {} : Object(opts);
            const rawEndings = o.endings;
            const endings = rawEndings === undefined ? "transparent" : "".concat(rawEndings);
            if (endings !== "transparent" && endings !== "native")
                throw new TypeError("Invalid endings");
            const rawModified = o.lastModified;
            let modified;
            if (rawModified !== undefined) {
                const n = +rawModified;
                modified = Number.isFinite(n) && n !== 0
                    ? Number(BigInt.asIntN(64, BigInt(Math.trunc(n)))) : 0;
            }
            const type = mime(o.type);
            const content = buildConverted(bits, { endings, type });
            super(); // establish Blob's private state before replacing its empty value
            const r = state(this);
            r.parts = content.parts; r.size = content.size; r.type = content.type;
            r.name = name;
            r.lastModified = modified === undefined ? now() : modified;
            files.add(this);
        }
        get name() { return fileState(this).name; }
        get lastModified() { return fileState(this).lastModified; }
    }
    Object.defineProperty(File.prototype, Symbol.toStringTag, { value: "File", configurable: true });
    Object.defineProperty(File, "length", { value: 2 });
    for (const key of ["name", "lastModified"])
        Object.defineProperty(File.prototype, key, {
            ...Object.getOwnPropertyDescriptor(File.prototype, key), enumerable: true
        });
    Object.defineProperty(globalThis, "File", { value: File, writable: true, configurable: true });
})();
