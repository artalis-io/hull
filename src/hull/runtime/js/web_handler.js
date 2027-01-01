// SPDX-License-Identifier: AGPL-3.0-or-later
// Adapt an ordinary Hull route. Only the native handler owns the transport.
((internals, checkpoint) => {
    "use strict";
    const {guard, requests, responses, available} = internals;
    const framing = new Set(["connection", "transfer-encoding", "keep-alive",
        "content-length", "upgrade", "te", "trailer", "proxy-connection"]);
    function hullWebHandler(origin, handler) {
        const base = new URL(origin);
        if (!["http:", "https:"].includes(base.protocol) ||
            base.href !== base.origin + "/" || typeof handler !== "function")
            throw new TypeError("Expected a fixed HTTP(S) origin and a handler");
        const trusted = base.origin;
        return async function route(req, res) {
            checkpoint();
            if (!req.path.startsWith("/") || /[#?\\]/.test(req.path) || req.rawQuery.includes("#"))
                throw new TypeError("Invalid request target");
            const url = trusted + req.path + (req.rawQuery ? "?" + req.rawQuery : "");
            const controller = new AbortController();
            const priorAbort = req.signal.onabort;
            req.signal.onabort = reason => {
                try {
                    if (priorAbort) priorAbort(reason);
                } finally {
                    controller.abort(reason);
                }
            };
            // Acquire only the scoped body iterator. A retained standard
            // Request must not retain the native request or its authority.
            const chunks = req.rawChunks?.();
            const body = chunks ? new ReadableStream({
                async pull(controller) {
                    const {value, done} = await chunks.next();
                    if (done) controller.close();
                    else controller.enqueue(new Uint8Array(value));
                },
                cancel() { return chunks.return?.(); }
            }, {highWaterMark:0}) :
                (req.bodyBytes ?? (req.body ? new TextEncoder().encode(req.body) : null));
            const request = new Request(url, {method:req.method, body, signal:controller.signal});
            const data = requests.get(request);
            data.headers = guard(new Headers(req.headers), "immutable");
            data.guard = "immutable";
            const result = await handler(request, {params:req.params, ctx:req.ctx});
            const response = responses.get(result);
            if (!response) throw new TypeError("Expected Response");
            available(response.body);
            const reader = response.body?.getReader();
            let complete = false;
            try {
                const headers = Object.create(null);
                for (const [name, value] of response.headers) {
                    if (framing.has(name)) throw new TypeError("Transport owns " + name);
                    headers[name] = value;
                }
                if (!reader || req.method === "HEAD") {
                    res.status(response.status);
                    for (const name of Object.keys(headers)) res.header(name, headers[name]);
                    res.bytes("");
                    return;
                }
                // Validate the first read before committing. Native dispatch fails
                // an open stream on rejection, including a failed subsequent read.
                let output;
                for (;;) {
                    const {value, done} = await reader.read();
                    if (!done && !(value instanceof Uint8Array))
                        throw new TypeError("Expected a byte chunk");
                    output ??= res.stream({status:response.status, headers});
                    if (done) break;
                    if (value.byteLength) await output.write(value);
                }
                if (!output.close()) throw new Error("Response closed early");
                complete = true;
            } finally {
                if (reader) {
                    if (!complete) reader.cancel().catch(() => {});
                    reader.releaseLock();
                }
            }
        };
    }
    Object.defineProperty(globalThis, "hullWebHandler", {value:hullWebHandler});
})
