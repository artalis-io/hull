// SPDX-License-Identifier: AGPL-3.0-or-later
// Standalone Fetch Headers. Transport and Request/Response guards are separate.
(() => {
    "use strict";
    const records = new WeakMap();
    const MAX_FIELD = 65536;
    const MAX_ITEMS = 4096;
    const MAX_BYTES = 262144;
    const token = /^[!#$%&'*+.^_`|~0-9A-Za-z-]+$/;
    const trimHTTP = /^[\t\n\r ]+|[\t\n\r ]+$/g;
    const iteratorPrototype = Object.getPrototypeOf(Object.getPrototypeOf([][Symbol.iterator]()));
    const headerIteratorPrototype = Object.create(iteratorPrototype);
    const cursors = new WeakMap();
    Object.defineProperty(headerIteratorPrototype, "next", {
        value: function next() {
            const cursor = cursors.get(this);
            if (!cursor) throw new TypeError("Invalid Headers iterator");
            return cursor.next();
        }, writable: true, enumerable: true, configurable: true
    });

    function byteString(value) {
        // Web IDL ByteString uses ToString and rejects code points above 255.
        // String concatenation invokes ToString with the string hint and rejects Symbols.
        const s = "".concat(value);
        if (s.length > MAX_FIELD) throw new RangeError("Header field too large");
        for (let i = 0; i < s.length; i++)
            if (s.charCodeAt(i) > 255) throw new TypeError("Header is not a ByteString");
        return s;
    }
    function nameOf(value) {
        const name = byteString(value);
        if (!token.test(name)) throw new TypeError("Invalid header name");
        return name;
    }
    function valueOf(value) {
        const text = byteString(value).replace(trimHTTP, "");
        if (/[\0\n\r]/.test(text)) throw new TypeError("Invalid header value");
        return text;
    }
    function state(self) {
        const s = records.get(self);
        if (!s) throw new TypeError("Invalid Headers receiver");
        return s;
    }
    function required(args, count) {
        if (args.length < count) throw new TypeError("Missing argument");
    }
    function lower(name) { return name.toLowerCase(); }
    const forbidden = new Set(("accept-charset accept-encoding access-control-request-headers " +
        "access-control-request-method available-dictionary connection content-length cookie " +
        "cookie2 date dictionary-id dnt expect host keep-alive origin referer set-cookie " +
        "te trailer transfer-encoding upgrade via").split(" "));
    function allowed(s, name, value, adding = false) {
        if (s.guard === "immutable") throw new TypeError("Headers are immutable");
        if (s.guard === "none") return true;
        const key = lower(name);
        if (s.guard === "response") return key !== "set-cookie" && key !== "set-cookie2";
        if (forbidden.has(key) || /^(sec-|proxy-)/.test(key)) return false;
        if (/^x-(http-method(-override)?|method-override)$/.test(key) && value &&
            value.split(",").some(v => /^(connect|trace|track)$/i.test(v.trim()))) return false;
        if (s.guard !== "no-cors") return true;
        if (!["accept", "accept-language", "content-language", "content-type"].includes(key))
            return false;
        if (value === undefined) return true;
        const old = adding ? combined(s.list, key) : null;
        const field = old === null ? value : old + ", " + value;
        if (field.length > 128) return false;
        if (key.endsWith("language")) return /^[a-zA-Z0-9 *,.;=\-]*$/.test(field);
        if (/[\x00-\x08\x0a-\x1f"():<>?@\[\]\\{}\x7f]/.test(field)) return false;
        return key === "accept" || ["application/x-www-form-urlencoded", "multipart/form-data",
            "text/plain"].includes(lower(field.split(";")[0].trim()));
    }
    function totalOf(list) {
        if (list.length > MAX_ITEMS) throw new RangeError("Too many headers");
        let total = 0;
        for (const [name, value] of list) {
            total += name.length + value.length;
            if (total > MAX_BYTES) throw new RangeError("Headers too large");
        }
        return total;
    }
    function commit(s, list) {
        const total = totalOf(list); // Check before replacing the owned list.
        s.list = list;
        s.total = total;
        s.version++;
    }
    function append(s, name, value) {
        if (!allowed(s, name, value, true)) return;
        const key = lower(name);
        for (const [existing] of s.list)
            if (lower(existing) === key) { name = existing; break; }
        commit(s, s.list.concat([[name, value]]));
    }
    function combined(list, key) {
        const values = [];
        for (const [name, value] of list)
            if (lower(name) === key) values.push(value);
        return values.length ? values.join(", ") : null;
    }
    function sorted(list) {
        const names = [];
        for (const [name] of list) {
            const key = lower(name);
            if (!names.includes(key)) names.push(key);
        }
        names.sort();
        const pairs = [];
        for (const key of names) {
            if (key === "set-cookie") {
                for (const [name, value] of list)
                    if (lower(name) === key) pairs.push([key, value]);
            } else pairs.push([key, combined(list, key)]);
        }
        return pairs;
    }
    function* iterate(s, part) {
        // Web IDL asks for value pairs at each next() call. Recompute them so
        // appends, deletes and sets during iteration are observed. An unchanged
        // list keeps its sorted projection across next() calls.
        let version = -1, pairs = [];
        for (let index = 0;; index++) {
            if (version !== s.version) {
                pairs = sorted(s.list);
                version = s.version;
            }
            if (index >= pairs.length) return;
            const pair = pairs[index];
            yield part === undefined ? pair : pair[part];
        }
    }
    function iterator(s, part) {
        const cursor = iterate(s, part);
        const result = Object.create(headerIteratorPrototype);
        cursors.set(result, cursor);
        return result;
    }

    class Headers {
        constructor(init = undefined) {
            const s = {list: [], total: 0, version: 0, guard: "none"};
            if (init === null) throw new TypeError("HeadersInit must be an object");
            if (init !== undefined) {
                if ((typeof init !== "object" && typeof init !== "function"))
                    throw new TypeError("HeadersInit must be an object");
                if (init[Symbol.iterator] != null) {
                    for (const item of init) {
                        if (Object(item) !== item) throw new TypeError("Expected header pair");
                        const pair = [];
                        for (const field of item) {
                            if (pair.length === 2) throw new TypeError("Expected header pair");
                            pair.push(byteString(field));
                        }
                        if (pair.length !== 2) throw new TypeError("Expected header pair");
                        append(s, nameOf(pair[0]), valueOf(pair[1]));
                    }
                } else {
                    // Web IDL record conversion inspects each own key and
                    // then gets that key's value before advancing to the next.
                    for (const key of Reflect.ownKeys(init)) {
                        const descriptor = Object.getOwnPropertyDescriptor(init, key);
                        if (descriptor && descriptor.enumerable) {
                            const name = nameOf(key);
                            append(s, name, valueOf(init[key]));
                        }
                    }
                }
            }
            records.set(this, s);
        }
        append(name, value) {
            const s = state(this);
            required(arguments, 2);
            append(s, nameOf(name), valueOf(value));
        }
        delete(name) {
            const s = state(this);
            required(arguments, 1);
            const key = lower(nameOf(name));
            if (!allowed(s, key)) return;
            commit(s, s.list.filter(pair => lower(pair[0]) !== key));
        }
        get(name) {
            const s = state(this);
            required(arguments, 1);
            return combined(s.list, lower(nameOf(name)));
        }
        getSetCookie() {
            const s = state(this), values = [];
            for (const [name, value] of s.list)
                if (lower(name) === "set-cookie") values.push(value);
            return values;
        }
        has(name) {
            const s = state(this);
            required(arguments, 1);
            const key = lower(nameOf(name));
            return s.list.some(pair => lower(pair[0]) === key);
        }
        set(name, value) {
            const s = state(this);
            required(arguments, 2);
            name = nameOf(name);
            value = valueOf(value);
            if (!allowed(s, name, value)) return;
            const key = lower(name), list = [];
            let replaced = false;
            for (const pair of s.list) {
                if (lower(pair[0]) !== key) list.push(pair);
                else if (!replaced) { list.push([pair[0], value]); replaced = true; }
            }
            if (!replaced) list.push([name, value]);
            commit(s, list);
        }
        entries() { return iterator(state(this)); }
        keys() { return iterator(state(this), 0); }
        values() { return iterator(state(this), 1); }
        forEach(callback, thisArg = undefined) {
            const s = state(this);
            if (typeof callback !== "function") throw new TypeError("Expected callback");
            for (const [name, value] of iterate(s))
                Reflect.apply(callback, thisArg, [value, name, this]);
        }
    }
    Object.defineProperty(Headers.prototype, Symbol.iterator,
        {value: Headers.prototype.entries, writable: true, configurable: true});
    Object.defineProperty(Headers.prototype, Symbol.toStringTag,
        {value: "Headers", configurable: true});
    Object.defineProperty(globalThis, "Headers",
        {value: Headers, writable: true, configurable: true});
    // Only the native boot installer receives the guard setter.
    return (headers, guard) => {
        const s = state(headers);
        s.guard = guard;
        if (guard !== "immutable") {
            const original = s.list;
            commit(s, []);
            for (const [k,v] of original) append(s, k, v);
        }
        return headers;
    };
})();
