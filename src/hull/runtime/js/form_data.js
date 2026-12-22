// SPDX-License-Identifier: AGPL-3.0-or-later
// Standalone ordered entry list. No DOM form or Fetch transport linkage.
(() => {
    "use strict";
    const records = new WeakMap();
    const BlobCtor = globalThis.Blob;
    const FileCtor = globalThis.File;
    const blobSize = Object.getOwnPropertyDescriptor(BlobCtor.prototype, "size").get;
    const blobType = Object.getOwnPropertyDescriptor(BlobCtor.prototype, "type").get;
    const fileName = Object.getOwnPropertyDescriptor(FileCtor.prototype, "name").get;
    const fileModified = Object.getOwnPropertyDescriptor(FileCtor.prototype, "lastModified").get;
    const usv = value => {
        const text = "".concat(value);
        let out = "";
        for (let i = 0; i < text.length; i++) {
            const c = text.charCodeAt(i);
            if (c >= 0xD800 && c <= 0xDBFF) {
                const next = text.charCodeAt(i + 1);
                if (next >= 0xDC00 && next <= 0xDFFF) {
                    out += text[i] + text[++i]; continue;
                }
                out += "\uFFFD";
            } else out += c >= 0xDC00 && c <= 0xDFFF ? "\uFFFD" : text[i];
        }
        return out;
    };
    function list(value) {
        const rows = records.get(value);
        if (!rows) throw new TypeError("Invalid FormData receiver");
        return rows;
    }
    function entry(name, value, filename, argc) {
        if (argc < 2) throw new TypeError("FormData requires name and value");
        const key = usv(name);
        let binary = false;
        try { blobSize.call(value); binary = true; }
        catch (error) {
            if (value instanceof BlobCtor) throw error;
        }
        if (!binary) {
            if (argc > 2) throw new TypeError("Filename requires a Blob value");
            return [key, usv(value)];
        }
        // Web IDL converts an undefined optional filename to "missing".
        const filenameGiven = argc > 2 && filename !== undefined;
        let nameValue;
        let modified;
        let isFile = false;
        try {
            nameValue = fileName.call(value);
            modified = fileModified.call(value);
            isFile = true;
        } catch (error) {
            if (value instanceof FileCtor) throw error;
        }
        if (filenameGiven) nameValue = usv(filename);
        else if (!isFile) nameValue = "blob";
        // The BlobPart constructor retains private immutable segments.
        const file = isFile && !filenameGiven ? value :
            new FileCtor([value], nameValue, {
                type: blobType.call(value),
                lastModified: isFile ? modified : undefined
            });
        return [key, file];
    }
    class FormData {
        constructor(form) {
            if (arguments.length) throw new TypeError("HTML form construction is unavailable");
            records.set(this, []);
        }
        append(name, value, filename) {
            list(this).push(entry(name, value, filename, arguments.length));
        }
        set(name, value, filename) {
            const rows = list(this);
            const row = entry(name, value, filename, arguments.length);
            let first = -1;
            for (let i = 0; i < rows.length; i++) {
                if (rows[i][0] !== row[0]) continue;
                if (first < 0) { first = i; rows[i] = row; }
                else rows.splice(i--, 1);
            }
            if (first < 0) rows.push(row);
        }
        delete(name) {
            const rows = list(this), key = usv(name);
            for (let i = 0; i < rows.length; i++)
                if (rows[i][0] === key) rows.splice(i--, 1);
        }
        get(name) {
            const rows = list(this), key = usv(name);
            for (const row of rows) if (row[0] === key) return row[1];
            return null;
        }
        getAll(name) {
            const rows = list(this), key = usv(name);
            const result = [];
            for (const row of rows) if (row[0] === key) result.push(row[1]);
            return result;
        }
        has(name) {
            const rows = list(this), key = usv(name);
            return rows.some(row => row[0] === key);
        }
        *entries() {
            const rows = list(this);
            for (let i = 0; i < rows.length; i++) yield [rows[i][0], rows[i][1]];
        }
        *keys() {
            const rows = list(this);
            for (let i = 0; i < rows.length; i++) yield rows[i][0];
        }
        *values() {
            const rows = list(this);
            for (let i = 0; i < rows.length; i++) yield rows[i][1];
        }
        forEach(callback, thisArg = undefined) {
            const rows = list(this);
            if (typeof callback !== "function") throw new TypeError("Callback must be callable");
            for (let i = 0; i < rows.length; i++)
                callback.call(thisArg, rows[i][1], rows[i][0], this);
        }
        [Symbol.iterator]() { return this.entries(); }
    }
    for (const name of Object.getOwnPropertyNames(FormData.prototype)) {
        if (name === "constructor") continue;
        const descriptor = Object.getOwnPropertyDescriptor(FormData.prototype, name);
        Object.defineProperty(FormData.prototype, name, { ...descriptor, enumerable: true });
    }
    Object.defineProperty(FormData.prototype, Symbol.toStringTag,
        { value: "FormData", configurable: true });
    Object.defineProperty(globalThis, "FormData",
        { value: FormData, configurable: true, writable: true });
})();
