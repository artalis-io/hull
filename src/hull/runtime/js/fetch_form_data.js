// SPDX-License-Identifier: AGPL-3.0-or-later
// Post-v1 bounded Body.formData reader. Installed only by its feature switch.
(() => {
    "use strict";
    function findBytes(bytes, pattern, from) {
        for (let at = bytes.indexOf(pattern[0], from); at >= 0;
             at = bytes.indexOf(pattern[0], at + 1)) {
            if (at + pattern.length > bytes.length) return -1;
            let i = 1;
            while (i < pattern.length && bytes[at + i] === pattern[i]) i++;
            if (i === pattern.length) return at;
        }
        return -1;
    }
    function parameters(value, prefix) {
        let at = 0;
        const skip = () => { while (value[at] === " " || value[at] === "\t") at++; };
        skip();
        if (value.slice(at, at + prefix.length).toLowerCase() !== prefix)
            throw new TypeError("Invalid form header");
        at += prefix.length;
        const fields = Object.create(null);
        while (at < value.length) {
            skip();
            if (at === value.length) break;
            if (value[at++] !== ";") throw new TypeError("Invalid form header");
            skip();
            const begin = at;
            while (at < value.length && /[!#$%&'*+.^_`|~0-9A-Za-z-]/.test(value[at])) at++;
            if (at === begin) throw new TypeError("Invalid multipart parameter");
            const key = value.slice(begin, at).toLowerCase();
            skip();
            if (value[at++] !== "=") throw new TypeError("Invalid multipart parameter");
            skip();
            let item = "";
            if (value[at] === '"') {
                at++;
                let closed = false;
                while (at < value.length) {
                    const ch = value[at++];
                    if (ch === '"') { closed = true; break; }
                    if (ch === "\\") {
                        if (at === value.length) break;
                        item += value[at++];
                    } else item += ch;
                }
                if (!closed) throw new TypeError("Invalid multipart parameter");
            } else {
                const start = at;
                while (at < value.length && value[at] !== ";") at++;
                item = value.slice(start, at).trim();
                if (!item || /[\s"\\]/.test(item))
                    throw new TypeError("Invalid multipart parameter");
            }
            if (key in fields) throw new TypeError("Duplicate multipart parameter");
            fields[key] = item;
        }
        return fields;
    }
    function disposition(value) {
        const fields = parameters(value, "form-data");
        if (fields.name === undefined) throw new TypeError("Multipart name is missing");
        for (const key of ["name", "filename"])
            if (fields[key] !== undefined)
                fields[key] = fields[key].replace(/%(0a|0d|22)/gi,
                    (_, hex) => String.fromCharCode(parseInt(hex, 16)));
        return fields;
    }
    function formBoundary(type) {
        const boundary = parameters(type, "multipart/form-data").boundary;
        if (!boundary || boundary.length > 70 || /[^\x20-\x7e]/.test(boundary) ||
            boundary.endsWith(" ")) throw new TypeError("Invalid multipart boundary");
        return boundary;
    }
    function parseMultipart(bytes, type) {
        const boundary = formBoundary(type);
        const marker = new TextEncoder().encode("--" + boundary);
        const nextMarker = new TextEncoder().encode("\r\n--" + boundary);
        const headerEnd = new Uint8Array([13,10,13,10]);
        const form = new FormData();
        let at = marker.length, count = 0;
        if (findBytes(bytes, marker, 0) !== 0) {
            const first = findBytes(bytes, nextMarker, 0);
            if (first < 0) throw new TypeError("Invalid multipart opening boundary");
            at = first + nextMarker.length;
        }
        for (;;) {
            if (bytes[at] === 45 && bytes[at + 1] === 45) {
                at += 2;
                if (at !== bytes.length && (bytes[at] !== 13 || bytes[at + 1] !== 10))
                    throw new TypeError("Invalid multipart closing boundary");
                return form;
            }
            if (bytes[at++] !== 13 || bytes[at++] !== 10)
                throw new TypeError("Invalid multipart boundary");
            if (++count > 4096) throw new RangeError("Too many multipart parts");
            const end = findBytes(bytes, headerEnd, at);
            if (end < 0 || end - at > 8192)
                throw new TypeError("Invalid multipart headers");
            const lines = new TextDecoder().decode(bytes.subarray(at, end)).split("\r\n");
            let fields, mime = "", hasMime = false;
            for (const line of lines) {
                const colon = line.indexOf(":");
                if (colon < 1 || !/^[!#$%&'*+.^_`|~0-9A-Za-z-]+$/.test(line.slice(0, colon)) ||
                    /[\x00-\x08\x0a-\x1f\x7f]/.test(line))
                    throw new TypeError("Invalid multipart header");
                const name = line.slice(0, colon).toLowerCase();
                const value = line.slice(colon + 1).trim();
                if (name === "content-disposition") {
                    if (fields) throw new TypeError("Duplicate multipart disposition");
                    fields = disposition(value);
                } else if (name === "content-type") {
                    if (hasMime) throw new TypeError("Duplicate multipart content type");
                    mime = value;
                    hasMime = true;
                }
            }
            if (!fields) throw new TypeError("Multipart disposition is missing");
            at = end + headerEnd.length;
            let stop = findBytes(bytes, nextMarker, at);
            while (stop >= 0) {
                const after = stop + nextMarker.length;
                if ((bytes[after] === 13 && bytes[after + 1] === 10) ||
                    (bytes[after] === 45 && bytes[after + 1] === 45)) break;
                stop = findBytes(bytes, nextMarker, stop + 1);
            }
            if (stop < 0) throw new TypeError("Incomplete multipart body");
            const data = bytes.subarray(at, stop);
            if (fields.filename === undefined)
                form.append(fields.name, new TextDecoder().decode(data));
            else form.append(fields.name, new File([data], fields.filename,
                {type:mime || "text/plain"}));
            at = stop + nextMarker.length;
        }
    }
    async function readFormData(r, consume) {
        if (typeof FormData !== "function") throw new TypeError("FormData unavailable");
        const type = r.headers.get("content-type") || "";
        const bytes = await consume(r);
        const essence = type.split(";", 1)[0].trim().toLowerCase();
        if (essence === "multipart/form-data") return parseMultipart(bytes, type);
        if (essence === "application/x-www-form-urlencoded") {
            const form = new FormData();
            for (const [name, value] of new URLSearchParams(new TextDecoder().decode(bytes)))
                form.append(name, value);
            return form;
        }
        throw new TypeError("Unsupported form content type");
    }
    return readFormData;
})()
