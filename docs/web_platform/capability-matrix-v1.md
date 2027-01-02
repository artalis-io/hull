# Hull Web Server Profile v1 capability matrix

This document defines the **Hull Web Server Profile v1** application-facing compatibility boundary. It is a Hull-specific server profile, not a claim of complete Web Platform or ECMA-429 conformance. The initial scope was frozen at tree `6ba41913a757f3c02f368e4926f6e2c53761a2c6` on 22 December 2026. The statuses below describe source present in main at `703e8ae8b7b60bfe6d549abd21abc73dadeed1dd`, including separately merged later extensions. They do not imply release qualification.

Every Web switch defaults to **off**. A surface marked supported exists only in a build that enables its stated prerequisites, and an operation requiring a native capability still needs the application's manifest grant. The [composition guide](composed-fetch.md), [handler contract](server-handler.md) and [scheduling guide](scheduling.md) specify the actual switches, ownership rules and limits. Native APIs remain available under their existing contracts.

“Supported” means the stated method or interface is implemented within this profile. “Supported with documented limits” means it is implemented but has the bounds or deviations named here and in the linked reference. “Planned” is absent from the source identified above and has no delivery promise. “Unsupported” is intentionally outside this server profile. “Native Hull alternative available” means applications can use the existing `hull:` API, without presenting it as a Web API.

| Surface | Classification | Dependencies and contract |
|---|---|---|
| `DOMException`, `Event`, `CustomEvent`, `EventTarget` | Supported | Opt-in DOMException and event switches; standalone event targets have no DOM tree. Runtime hardening still applies. |
| `AbortController`, `AbortSignal`, `AbortSignal.timeout()`, `AbortSignal.any()` | Supported with documented limits | Opt-in event/abort dependencies; timeout at most 86,400,000 ms; callbacks and request cancellation obey owner and shutdown rules. |
| `ReadableStream`, byte/BYOB readers, tee and async iteration; `WritableStream`, `TransformStream`, `pipeTo`, `pipeThrough`, queuing strategies | Supported with documented limits | Composed stream switches; bounded queues, byte-transfer and [BYOB limits](readable-byob.md), run ownership and cancellation. Standalone streams do not own an HTTP transport. |
| `TextEncoder`, `TextDecoder`, `URL`, `URLSearchParams`, `Headers` | Supported with documented limits | Explicit codec, URL and Headers switches; UTF-8 codec profile, bounded fields/pairs and deliberate refusal of unsupported Unicode and A-label hosts. Standalone Headers limits are independent of native transport limits. |
| `Blob`, `File`, `FormData`, `structuredClone()` | Supported with documented limits | Explicit data/stream dependencies; 4 MiB Blob ceiling, bounded cloning and no shared storage or transferable streams. |
| `Request`, `Response`, body readers and `Response.json()` | Supported with documented limits | Opt-in Fetch composition; aggregate body reads capped at 4 MiB. Metadata and native duplicate-header fidelity are partial. |
| `fetch()` over HTTP(S) | Supported with documented limits | `HL_ENABLE_FETCH`, `hull/http-client@1`, manifest host allowlist and the existing Keel client. Absolute URLs only; verified HTTPS, cancellation and demand-driven response reads. Uploads are buffered and automatic redirects are absent. No browser origin, CORS, cookies, credential store or cache is implied. |
| Hull Web handler taking `Request` plus optional native context and returning `Response` or `Promise<Response>` | Supported with documented limits | `HL_ENABLE_WEB_HANDLER`, native HTTP server and Fetch profile; explicit trusted origin. Native routing, session and transport state stay outside standard objects. Both handler styles share Keel, request lifecycle, backpressure and response commitment. The handler registration is Hull-specific, not a Web standard entrypoint. |
| `setTimeout`, `clearTimeout`, `setInterval`, `clearInterval`, `queueMicrotask`, `performance.now`, `atob`, `btoa`, `crypto.getRandomValues()` | Supported with documented limits | Separate scheduling/utility switches and manifest gates. Timers, instruction work, random fill, notification capacity and ownership have the [published bounds](scheduling.md). |

## Separately merged post-v1 extensions

These additions are **not retroactively part of the frozen v1 scope**. They remain default-off and retain their own qualification and release gates.

| Surface | Classification | Boundary |
|---|---|---|
| `Request.formData()` and `Response.formData()` | Supported with documented limits | Merged in #1403. Bounded aggregate multipart decoding; native `req.multipart()` remains the streaming alternative for large uploads. See [reader contract](request-form-data.md). |
| Incoming Web `Request.body` stream bridge | Supported with documented limits | Merged in #1404. Retains native request ownership, cancellation and resource accounting; see [incoming stream contract](incoming-request-stream.md). |
| `Response.redirect()` | Supported with documented limits | Merged in #1405. Absolute target only, statuses 301/302/303/307/308, immutable location headers. It constructs a server response and does not make outbound Fetch follow redirects. |
| `crypto.randomUUID()` | Supported with documented limits | Merged in #1406. Requires the opt-in Web Crypto and random UUID switches, `hull/crypto@1`, and the existing native random source. The existing native UUID helper remains available. |

## Gaps and native coexistence

| Surface or task | Classification | Boundary or native alternative |
|---|---|---|
| Automatic Fetch redirect following | Planned | A later increment must authorize **every** destination, bound hops and replay, handle method and credential changes, and share cancellation and deadline budgets. Native HTTP redirect behavior must not be copied without this review. |
| `crypto.subtle` server subset | Planned | Separate implementation for digest, HMAC, AES-GCM, PBKDF2/HKDF and symmetric raw/JWK keys. Not included in v1. Native `hull:crypto`, JWT and OIDC functionality remains available. |
| Standard `WebSocket` and `EventSource` client globals | Planned | Separate client increments. Native WebSocket client exists. Hull's native WebSocket and SSE **server** APIs remain first-class; `EventSource` itself is a client interface. |
| Streaming outbound Fetch uploads, complete duplicate headers and trailers, compression and encoding streams | Planned | These are remaining interoperability work, with no v1 support claim. Native streaming and codecs remain available where documented. |
| SQLite/PostgreSQL access, sessions/authentication, native routing parameters and large multipart iteration | Native Hull alternative available | Use explicit `hull:` modules and the optional handler context; there is no corresponding general-purpose Web server database/session API in this profile. No native request authority is attached to retained standard objects. |
| Browser rendering, navigation, DOM trees, browser storage, browser credential handling and browser CORS enforcement | Unsupported | Outside the server profile. Applications enforce their own server origin, authentication and cookie policies. |
| Shared storage and full Unicode/IDNA hostname normalization | Unsupported | Deliberate hardening and no-new-dependency IDNA policy. Unsupported hosts are refused rather than incompletely normalized. |

## Resource policy and specification deviations

The 4 MiB aggregate body/Blob limit, bounded stream queues, 1,024 Web timers, 64 native HTTP operations, random-fill ceiling, capability gates and default-off switches are **resource or deployment policy**. They do not mean the underlying method is absent. Browser-specific origin/CORS/cookie behavior, automatic redirects, streaming network uploads, missing client globals and the excluded Web Crypto algorithms are **implementation or scope gaps**. Immutable intrinsics, frozen descriptors, request-run ownership and absent shared storage are intentional hardening deviations; WPT diagnostics must identify them without changing upstream test results.

Integration into main is not release qualification. Existing signing, provenance, production-trusted Hull-VM and deployment gates still apply; development executables using `--no-verify-platform` do not satisfy them. No Web switch becomes default-on through this matrix.
