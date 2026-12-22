# Experimental Web handlers

The adapter is an opt-in route callback for Hull's existing HTTP server. Enable
the [Fetch profile](composed-fetch.md) and add `HL_ENABLE_WEB_HANDLER=1`.
The native server must be enabled. Apps still declare `hull/http-server@1`.
Ordinary Hull callbacks, middleware, multipart iterators and request ownership
continue to work. All new build switches default to zero.

```ts
import {app} from "hull:app";
app.manifest({modules:["hull/http-server@1"]});

app.get("/users/:id", hullWebHandler("https://service.example", (request, context) =>
    Response.json({id:context.params.id, url:request.url})
));
app.get("/health", (_req, res) => res.text("ok"));
```

The optional second handler parameter carries the native route parameter map
and middleware context. A handler can return a Response synchronously or in a
Promise. The adapter checks the internal Response brand and body state. No
request, socket, response writer, route parameters or database capability is
attached to a standard object.

## Inbound policy

Use one configured HTTP(S) origin without credentials, path, query or fragment.
The origin is application configuration. The request's Host, Forwarded and
X-Forwarded-Host fields never select it. Deployments that need virtual hosting
must validate authority in their existing ingress policy. This adapter does
not authenticate a Host header or implement browser origin or CORS checks.

The URL uses the native routing path plus a non-enumerable native rawQuery
snapshot so that repeated keys and escapes survive. An empty query delimiter
is lost. Native headers are copied from Hull's lower-case map and made
immutable. That map cannot recover repeated values or oversized names skipped
by native conversion. Standalone Headers limits remain independent. Buffered
bodies use the binary snapshot when present and UTF-8 bytes otherwise, subject
to the existing 4 MiB Blob ceiling. Streaming multipart routes use native
req.multipart() separately. Arbitrary streaming uploads, trailers, byte-exact
raw targets and duplicate header lists need more work.

The native request's onabort slot feeds an AbortController. On disconnect
Hull retires owned network operations and abandons the request run before
delivering the notification. A retained request signal reflects client_gone.
Listeners registered by the abandoned run stay revoked. Applications must
rely on native teardown for resource release. The adapter currently occupies
the single notification slot. A generic retained JavaScript stream with
custom cleanup requires additional lifetime qualification.

## Commitment and failure

The adapter validates the response and rejects explicit framing headers.
Native code owns framing, header limits and send budgets. A null body or HEAD
uses the buffered empty path. A stream is read once before res.stream commits
the head. Each Uint8Array is written with an awaited native write. There is
at most one write in flight. Normal completion closes the stream. Exceptions
propagate to native dispatch, which can still send a 500 before commitment
and fails the open transmission after commitment. A failed transfer must
never be accepted as a clean truncated body. The caller does not receive a
network delivery acknowledgment from close(). Handler completion and client
receipt are separate outcomes.

Run `python3 tests/web_platform/web_handler.py build/hull` with and without
`--vm-thread`. Run `python3 tests/web_platform/fetch_transport.py build/hull`
with OpenSSL available for temporary fixture generation. The tests use
loopback sockets and preserve native sandbox and TLS enforcement.

## Outbound Fetch

Fetch uses Hull's existing Keel stream client. Its native pending promise
holds a cancellation operation only during the header wait. Closing returns
the client, buffer accounting and in-flight slot through the same path as a
body close. A zero-delay wake lets the parked continuation observe closure.
The late-handle cleanup still covers simultaneous header settlement. Failure
to allocate that wake remains an exceptional path.

The profile exposes redirect responses without following Location. A future
follow implementation needs a bounded hop count, URL resolution, validation
of scheme and credentials, native capability admission for every new target
before network I/O, cross-origin credential stripping, redirect method and body
replay rules, one cancellation/deadline budget and disposal of previous bodies.
A permitted first host grants no authority over a second. Relative input URLs,
browser cookies, browser credentials and browser CORS are excluded. There is
no browser origin boundary. Network uploads are buffered before transmission.
