# Incoming Web request streams (experimental)

This post-v1 increment is separate from the frozen Web Server Profile v1.
Build the [composed Fetch profile](composed-fetch.md) with
`HL_ENABLE_WEB_HANDLER=1 HL_ENABLE_WEB_REQUEST_STREAM=1`. Both switches
default to off. Register a body-capable route with `{rawStream: true}`:

```js
app.post("/upload", hullWebHandler("https://service.example", async request => {
    let size = 0;
    for await (const chunk of request.body) size += chunk.byteLength;
    return Response.json({size});
}), {rawStream: true});
```

Keel's existing streaming route supplies raw bytes to `Request.body` in
transport order. The native request gets a single-use `req.rawChunks()`
iterator; the Web adapter acquires only that scoped iterator. A retained
standard Request cannot regain native request authority after its handler
ends. Native `req.multipart()` remains the separate streaming upload API.
`rawStream` and `multipart` route options are mutually exclusive. GET,
HEAD and wildcard routes cannot select `rawStream`.

Only one chunk is held by the native reader, at most 256 KiB. Keel pauses
reads until JavaScript copies that chunk. Keel's server-wide
`--body-max-size` still limits the whole request. Aggregating a body with
`Request.bytes()`, `text()`, `json()` or `blob()` retains the Fetch profile's
4 MiB limit; streaming reads can process larger bodies within the server
limit. Canceling the Web body drops a parked read and pauses transport until
the response ends. A disconnected or expired request cannot resume a read.

The opt-in build and live negative control are in
`tests/web_platform/incoming_stream.py`. Enabled and disabled builds, both
native Linux architectures, sanitizers and source-specific review remain
required before this increment can be submitted as a qualified candidate.
