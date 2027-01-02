# Hull Web Server Profile v1

Initial scope frozen on 22 December 2026 at tree `6ba41913a757f3c02f368e4926f6e2c53761a2c6`,
based on main `15fcf8d5e8b2669833cfe7b7f313ce939b4d9dae`. Stabilization can
correct the behavior below without expanding the surface. This experimental
Hull compatibility profile makes no general Web Platform or ECMA-429 claim.
All profile switches default to zero. The profile was unavailable in
that historical main revision and in the examined v0.30.5 release.
The [normative capability matrix](capability-matrix-v1.md) identifies current
main-source availability, later extensions and explicit gaps without
changing this frozen scope or its qualification attribution.

## Build and application contract

Use the full flag list in [composed Fetch](composed-fetch.md), plus
`HL_ENABLE_WEB_HANDLER=1` and the four switches in
[scheduling](scheduling.md). Keep native JS, HTTP server and HTTP client
support. SQLite and the Lua runtime are needed for their respective
application and parity tests. Individual switches carry their own dependency
checks. Application manifests still control module and host admission.

| Surface | Supported subset and dependencies |
|---|---|
| Events and cancellation | DOMException, Event, CustomEvent, EventTarget, AbortController and AbortSignal including timeout and any. Standalone targets have no DOM tree. |
| Streams | ReadableStream, default and byte controllers, default and BYOB readers, BYOB requests, tee, async iteration, WritableStream, writers, TransformStream, pipeTo, pipeThrough and byte-length and count queuing strategies. The composed build includes each prerequisite switch. [BYOB limits](readable-byob.md) apply. |
| Data | UTF-8 TextEncoder and TextDecoder, URL, URLSearchParams, Headers, Blob, File, FormData and bounded [structuredClone](structured-clone.md). File requires Blob. Blob text and stream methods depend on codecs and the corresponding streams. |
| HTTP | Request, Response and fetch with explicit absolute HTTP(S) URLs, a native client, host authorization, buffered uploads and demand-driven reads. Server routes require native HTTP server support, the Fetch stack and the handler switch. |
| Tasks and utilities | Callable setTimeout and setInterval, either clear method, queueMicrotask, performance.now, atob, btoa and crypto.getRandomValues for integer typed arrays. Base64 and random bytes require DOMException. Manifest gates are listed in the scheduling guide. |
| Native interoperability | Both route styles use Keel. Native middleware owns session state and route context. Native DB, multipart iteration, streaming writes, server capabilities and executable composition remain available. Lua has separate UTF-8, Headers, URLSearchParams, Blob, File and FormData modules with their own gates and tests. |

Use [the adapter contract](server-handler.md) for trusted origin selection.
Only the optional context exposes native params and middleware data. A
retained Request does not grant transport authority. Native headers can
lose duplicates. Incoming standard bodies are buffered. Native multipart
is separate. The first stream read precedes commitment. Subsequent writes
await backpressure. Early errors can send 500, and late errors must fail the
transmission. A returned Response alone cannot certify client receipt.
BuildContext supplies build-plugin actions. ProjectDiscovery discovers
annotated declarations. Neither selects this profile.

## Bounds and deviations

* The default JS heap is 64 MiB with a 1 MiB stack. Native memory, time,
  instruction, stream queue and response budgets apply independently.
  The VM allows up to 1,024 watched requests, 1,024 Web timers and a
  separate 1,024 signal timers. Intervals have a 1 ms minimum. Web timer
  IDs are positive and monotonic through INT32_MAX. Signal timeouts
  accept up to 86,400,000 ms.
* Blob, aggregated Body reads and buffered Fetch uploads have a 4 MiB
  bound. The VM admits at most 64 native HTTP operations. Each native
  stream reserves a default 1 MiB buffer and memory admission can bind
  earlier. Explicitly consume or cancel bodies. The adapter does not
  add transport limits to standalone Headers, which cap a field at
  65,536 characters, the list at 4,096 items and content at 262,144
  bytes. URLSearchParams limits the list to 4,096 pairs and 65,536
  combined string units. Random fills accept up to 65,536 bytes.
* Freeze and descriptor restrictions, run ownership and capability
  enforcement remain intentional. Unsupported Unicode hosts and A-labels
  are refused. No new IDNA dependency is approved. Shared storage,
  browser rendering, navigation, DOM trees and browser storage are absent.
* No browser-origin enforcement, CORS enforcement, automatic cookies,
  credential store, relative Fetch base, cache or automatic redirects.
  Native session cookies are application-managed. Streaming network
  uploads, Body.formData(), transferable streams, trailer fidelity,
  general client WebSocket and EventSource globals, compression and
  encoding streams and SubtleCrypto are outside this freeze. Any later
  redirect support must reauthorize every resolved destination before
  connecting and define replay, credentials, limits and cancellation.

## Qualification and release

Linux x86-64 and ARM64 have run opt-in native regression and unsigned
development executables. Results belong to specific trees, feature sets,
inventories and host configurations. Keep incomplete files, runtime
diagnostics and harness adaptations separate from unmodified WPT results.
The TypeScript notebook is a loopback acceptance fixture. The benchmark
protocol is in [backend qualification](backend-qualification.md).

Keep default-off through independent review, genuine author certification,
actual required PR checks, qualification of the resulting merge candidates,
and applicable release gates. Preserve the repository release and acceptance
workflows, signed platform composition, artifact integrity and provenance,
private signing controls and production-trusted Hull-VM deployment checks.
Development builds using --no-verify-platform cannot establish any of these.
No release authority is granted by this document.
