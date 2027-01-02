// SPDX-License-Identifier: AGPL-3.0-or-later
// Experimental server profile. The native HTTP module retains all network checks.
((guard, streams, boundary, formDataReader, redirectEnabled) => {
    "use strict";
    const requests = new WeakMap(), responses = new WeakMap();
    const limit = 4 * 1024 * 1024;
    function record(table, self) {
        const r = table.get(self);
        if (!r) throw new TypeError("Invalid Fetch receiver");
        return r;
    }
    function available(body) {
        if (body && (body.locked || streams.disturbed(body)))
            throw new TypeError("Body is locked or already used");
    }
    function multipart(form, delimiter) {
        const parts = [];
        const lines = value => value.replace(/\r\n?|\n/g, "\r\n");
        const escape = value => value.replace(/[\r\n"]/g, encodeURIComponent);
        for (const [name, value] of FormData.prototype.entries.call(form)) {
            const field = escape(lines(name));
            const prefix = "--" + delimiter + '\r\nContent-Disposition: form-data; name="' + field + '"';
            if (typeof value === "string") {
                parts.push(prefix + "\r\n\r\n", lines(value));
            } else {
                const mime = value.type || "application/octet-stream";
                parts.push(prefix + '; filename="' + escape(value.name) +
                    '"\r\nContent-Type: ' + mime + "\r\n\r\n", value);
            }
            parts.push("\r\n");
        }
        parts.push("--" + delimiter + "--\r\n");
        return new Blob(parts);
    }
    function extract(value, headers) {
        if (value == null) return null;
        if (value instanceof ReadableStream) {
            available(value);
            return value;
        }
        let blob, type;
        if (value instanceof Blob) {
            blob = value;
            type = value.type;
        } else if (typeof FormData === "function" && value instanceof FormData) {
            const delimiter = boundary();
            type = "multipart/form-data; boundary=" + delimiter;
            blob = multipart(value, delimiter);
        } else {
            if (value instanceof URLSearchParams) {
                type = "application/x-www-form-urlencoded;charset=UTF-8";
                value = value.toString();
            } else if (!(value instanceof ArrayBuffer) && !ArrayBuffer.isView(value)) {
                type = "text/plain;charset=UTF-8";
                value = "".concat(value);
            }
            blob = new Blob([value]);
        }
        if (type && !headers.has("content-type")) headers.set("content-type", type);
        return Blob.prototype.stream.call(blob);
    }
    async function consume(r, signal) {
        const body = r.body;
        if (!body) return new Uint8Array();
        available(body);
        const reader = body.getReader();
        const chunks = [];
        let size = 0;
        // Timer signals can fire outside the stream owner's run. Register the
        // reaction here so only the owning run touches the reader.
        let stop;
        if (signal) {
            new Promise(resolve => { stop = () => resolve(); }).then(() => {
                reader.cancel(signal.reason).catch(() => {});
            });
        }
        try {
            signal?.addEventListener("abort", stop, {once:true});
            signal?.throwIfAborted();
            for (;;) {
                const {done, value} = await reader.read();
                signal?.throwIfAborted();
                if (done) break;
                if (!(value instanceof Uint8Array)) throw new TypeError("Expected bytes");
                size += value.byteLength;
                if (size > limit) throw new RangeError("Body exceeds 4 MiB");
                if (value.byteLength) chunks.push(new Uint8Array(value));
            }
        } catch (error) {
            reader.cancel(error).catch(() => {});
            throw error;
        } finally {
            signal?.removeEventListener("abort", stop);
            reader.releaseLock();
        }
        const out = new Uint8Array(size);
        let offset = 0;
        for (const chunk of chunks) { out.set(chunk, offset); offset += chunk.length; }
        return out;
    }
    function bodyMethods(table) {
        const methods = {
            get body() { return record(table, this).body; },
            get bodyUsed() {
                const body = record(table, this).body;
                return body !== null && streams.disturbed(body);
            },
            get headers() { return record(table, this).headers; },
            get url() { return record(table, this).url; },
            async bytes() { return consume(record(table, this)); },
            async arrayBuffer() { return (await consume(record(table, this))).buffer; },
            async text() { return new TextDecoder().decode(await consume(record(table, this))); },
            async json() { return JSON.parse(new TextDecoder().decode(await consume(record(table, this)))); },
            async blob() {
                const r = record(table, this);
                return new Blob([await consume(r)], {type:r.headers.get("content-type") || ""});
            },
            clone() {
                const r = record(table, this);
                available(r.body);
                const result = Object.create(table === requests ? Request.prototype : Response.prototype);
                const copy = {...r, headers:guard(new Headers(r.headers), r.guard)};
                if (table === requests) copy.signal = AbortSignal.any([r.signal]);
                if (r.body) [r.body, copy.body] = r.body.tee();
                table.set(result, copy);
                return result;
            }
        };
        if (typeof formDataReader === "function")
            methods.formData = async function formData() { return formDataReader(record(table, this), consume); };
        return methods;
    }
    class Request {
        constructor(input, init = {}) {
            if (!arguments.length) throw new TypeError("Request URL required");
            init ??= {};
            const prior = requests.get(input);
            const url = new URL(prior ? prior.url : input);
            if (url.username || url.password) throw new TypeError("URL credentials are forbidden");
            let method = "".concat(init.method ?? prior?.method ?? "GET");
            if (!/^[!#$%&'*+.^_`|~0-9A-Za-z-]+$/.test(method) || /^(CONNECT|TRACK|TRACE)$/i.test(method))
                throw new TypeError("Invalid HTTP method");
            if (/^(GET|HEAD|POST|DELETE|PUT|OPTIONS)$/i.test(method)) method = method.toUpperCase();
            const mode = init.mode ?? prior?.mode ?? "cors";
            if (!["cors", "same-origin", "no-cors"].includes(mode) ||
                (mode === "no-cors" && !["GET","HEAD","POST"].includes(method)))
                throw new TypeError("Invalid request mode or method");
            const kind = mode === "no-cors" ? mode : "request";
            const headers = guard(new Headers(init.headers ?? prior?.headers), kind);
            const source = init.signal === undefined ? prior?.signal : init.signal;
            const signal = AbortSignal.any(source == null ? [] : [source]);
            const value = init.body ?? prior?.body;
            if (value != null && (method === "GET" || method === "HEAD"))
                throw new TypeError("GET and HEAD cannot have bodies");
            let body = extract(value, headers);
            if (body && body === prior?.body) {
                const reader = body.getReader();
                streams.markDisturbed(body);
                body = new ReadableStream({
                    async pull(c) {
                        const next = await reader.read();
                        if (next.done) c.close();
                        else c.enqueue(next.value);
                    },
                    cancel(reason) { return reader.cancel(reason); }
                });
            }
            requests.set(this, {url:url.href, method, mode, headers, signal, body, guard:kind});
        }
        get method() { return record(requests, this).method; }
        get signal() { return record(requests, this).signal; }
        get mode() { return record(requests, this).mode; }
    }
    class Response {
        constructor(body = null, init = {}) {
            init ??= {};
            const status = Math.trunc(+(init.status ?? 200));
            if (!(status >= 200 && status <= 599)) throw new RangeError("Invalid status");
            if (body != null && [204,205,304].includes(status)) throw new TypeError("Body forbidden");
            const statusText = "".concat(init.statusText ?? "");
            if (/[^\t\x20-\x7e\x80-\xff]/.test(statusText)) throw new TypeError("Invalid status text");
            const headers = guard(new Headers(init.headers), "response");
            responses.set(this, {url:"", status, statusText, headers, guard:"response",
                body:extract(body, headers)});
        }
        get status() { return record(responses, this).status; }
        get statusText() { return record(responses, this).statusText; }
        get ok() { const n = record(responses, this).status; return n >= 200 && n <= 299; }
        static json(data, init = {}) {
            const text = JSON.stringify(data);
            if (text === undefined) throw new TypeError("Value is not JSON");
            const headers = new Headers(init?.headers);
            if (!headers.has("content-type")) headers.set("content-type", "application/json");
            return new Response(text, {...init, headers});
        }
    }
    if (redirectEnabled) Object.defineProperty(Response, "redirect", {value:function redirect(url, status = 302) {
            // Hull has no document base URL, so redirect targets must be absolute.
            const target = new URL(url).href;
            const code = Math.trunc(+status) & 0xffff;
            if (![301, 302, 303, 307, 308].includes(code))
                throw new RangeError("Invalid redirect status");
            const result = new Response(null, {status:code, headers:{location:target}});
            guard(result.headers, "immutable");
            record(responses, result).guard = "immutable";
            return result;
    }, configurable:true, writable:true});
    for (const [C, table] of [[Request,requests],[Response,responses]]) {
        Object.defineProperties(C.prototype, Object.getOwnPropertyDescriptors(bodyMethods(table)));
        for (const key of Object.keys(Object.getOwnPropertyDescriptors(C.prototype))) {
            if (key !== "constructor") Object.defineProperty(C.prototype, key, {enumerable:true});
        }
        Object.defineProperty(C.prototype, Symbol.toStringTag, {value:C.name, configurable:true});
        Object.defineProperty(globalThis, C.name, {value:C, configurable:true, writable:true});
    }

    async function fetch(input, init = {}) {
        const request = new Request(input, init);
        const r = requests.get(request);
        r.signal.throwIfAborted();
        const url = new URL(r.url);
        if (!["http:", "https:"].includes(url.protocol)) throw new TypeError("Expected HTTP(S)");
        url.hash = "";
        const {httpClient} = await import("hull:http-client");
        r.signal.throwIfAborted();
        const headers = Object.create(null);
        for (const [name, value] of r.headers) headers[name] = value;
        const body = r.body ? await consume(r, r.signal) : null;
        r.signal.throwIfAborted();
        const pending = httpClient.async.stream(r.method, url.href, {headers, body});
        let native, controller;
        const cleanup = () => r.signal.removeEventListener("abort", stop);
        let closed = false;
        const close = () => {
            cleanup();
            if (native && !closed) {
                closed = true;
                native.close();
            }
        };
        let rejectAbort;
        const aborted = new Promise((_, reject) => { rejectAbort = reject; });
        function stop() { rejectAbort(r.signal.reason); }
        // Keep controller and native handle operations in the fetching run.
        aborted.catch(reason => {
            try { if (controller) controller.error(reason); }
            finally {
                if (!native) pending.cancelPending?.();
                close();
            }
        });
        r.signal.addEventListener("abort", stop, {once:true});
        try {
            native = await Promise.race([pending, aborted]);
            r.signal.throwIfAborted();
            const empty = r.method === "HEAD" || [204,205,304].includes(native.status);
            const stream = empty ? null : new ReadableStream({
                type:"bytes",
                start(c) { controller = c; },
                async pull(c) {
                    try {
                        const bytes = await native.read();
                        if (bytes === null) {
                            c.close();
                            if (c.byobRequest) c.byobRequest.respond(0);
                            close();
                        } else c.enqueue(new Uint8Array(bytes));
                    } catch (error) { close(); throw error; }
                },
                cancel:close
            });
            const response = new Response(stream, {status:native.status, headers:native.headers});
            const data = responses.get(response);
            data.url = url.href;
            data.guard = "immutable";
            guard(data.headers, data.guard);
            if (empty) close();
            return response;
        } catch (error) {
            close();
            if (!native && r.signal.aborted) pending.then(s => s.close(), () => {});
            throw error;
        }
    }
    Object.defineProperty(globalThis, "fetch", {value:fetch, writable:true, configurable:true});
    return {guard, requests, responses, available};
})
