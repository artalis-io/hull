# Experimental JavaScript Fetch and FileAPI profile

This composition is default off. Enable the following flags together to
exercise the full JavaScript profile. The native HTTP client must be built.

```sh
make -j6 build/hull \
  HL_ENABLE_EVENT_TARGET=1 HL_ENABLE_DOM_EXCEPTION=1 HL_ENABLE_ABORT_SIGNAL=1 \
  HL_ENABLE_READABLE_STREAM=1 HL_ENABLE_READABLE_BYTE_STREAM=1 \
  HL_ENABLE_READABLE_TEE=1 HL_ENABLE_READABLE_ASYNC_ITERATION=1 \
  HL_ENABLE_WRITABLE_STREAM=1 HL_ENABLE_QUEUING_STRATEGIES=1 \
  HL_ENABLE_STREAM_PIPE_TO=1 HL_ENABLE_STREAM_PIPE_THROUGH=1 \
  HL_ENABLE_TRANSFORM_STREAM=1 HL_ENABLE_STRUCTURED_CLONE=1 \
  HL_ENABLE_TEXT_ENCODER=1 HL_ENABLE_TEXT_DECODER=1 HL_ENABLE_HEADERS=1 \
  HL_ENABLE_URL_SEARCH_PARAMS=1 HL_ENABLE_URL=1 HL_ENABLE_BLOB=1 \
  HL_ENABLE_FILE=1 HL_ENABLE_FORM_DATA=1 HL_ENABLE_FETCH=1
```

## Availability

The JavaScript candidates come from the TextEncoder and UTF-8 TextDecoder
stack at cc17cf169, URL and URLSearchParams at 36ba2a8e4, Headers at
524735a38, and Blob, File and FormData at e72a06756. The combined profile
includes additional consumption methods, header guards and Fetch objects.
Lua counterparts and their manifest declarations are described below.

Blob and File expose bytes and arrayBuffer. TextDecoder adds text. Readable
byte streams add stream, including BYOB readers. TextDecoder with a default
ReadableStream adds textStream. Copies protect the private segments shared
by Blob slices. The text stream preserves decoder state across boundaries.
The maximum Blob size is 4 MiB.

The Fetch flag requires the codecs, Headers, URL, AbortSignal, Blob, byte
streams and tee. File and FormData are optional. Request and Response accept
text, private byte buffers and views, Blob, URLSearchParams and readable
streams. With FormData enabled they also encode multipart bodies. Cloning
splits a body with tee. Body readers reject locked or disturbed streams and
buffer at most 4 MiB. Reading the body stream directly avoids that aggregation.

## Network behavior and limitations

The global fetch implementation dynamically imports hull:http-client.
Applications must declare hull/http-client@1 and allowed hosts in their
manifest. Native module admission, deadlines, buffering and host checks still
apply. Use an absolute HTTP or HTTPS URL. An app has no browser document
base URL. Request uploads are buffered. The response reads from the native
stream on demand. Canceling a body closes the native stream. Abort before
headers rejects with the signal reason. In Fetch builds the parked native
header promise exposes cancelPending(), which closes the existing Keel
client and returns its slot through the stream close path. The continuation
wakes on the event loop. Once headers settle, cancellation uses the response
handle, including when header settlement raced with the abort.

This server profile does not follow redirects, implement browser origins,
CORS enforcement, cookies, caching or browser credentials. The mode value
controls request header filtering only. Native headers use a name-to-value
map, so the bridge cannot preserve every duplicate field. Native response
headers are immutable through the Web interface. Response metadata is
partial. Multipart decoding, Body.formData(), network streaming uploads,
Unicode domain conversion and transferable streams remain open.

With `HL_ENABLE_RESPONSE_REDIRECT=1`, `Response.redirect(absoluteURL, status)` constructs an immutable-header
redirect response for a Web server handler. It accepts 301, 302 (default),
303, 307 and 308. Hull has no document base URL, so relative targets are
rejected. Constructing a redirect response does not make outbound `fetch`
follow redirects.

The local suite checks object semantics and the denied-module path. The
loopback test below checks real network delivery through the Hull CLI. Do not treat
these experimental APIs as a release-qualified browser environment.

## Fetch integration checks

With the same feature flags as above, replace the target `build/hull` with
`-f Makefile -f tests/web_platform/fetch_native.mk test-fetch-native`.
The test executable loads QuickJS and Hull's native HTTP module, replacing
the Keel client callbacks only for the test stream object. It checks host
denial, binary and multipart echo, immutable headers, native pause and resume,
body cancellation, and signal timeouts during uploads, reads and delayed
headers. A successful run leaves no outstanding HTTP requests.

For live HTTP, build `build/hull` as shown above and run
`python3 tests/web_platform/fetch_loopback.py build/hull` from the repository
root. This requires permission to bind a loopback listener and run Hull's
sandbox. It runs the same JavaScript assertions against a local echo server.
Only the callback fixture counts pauses, resumes and outstanding clients.

## Supplemental codec checks

Run the pinned TextDecoder worktree's shell qualification first. The diagnostic
below takes its runner, verified WPT root, the same classic-script test host,
a combined encoder and decoder report, and a separate output path.

```sh
python3 tests/web_platform/codec_direct.py "$runner" "$wpt" "$host" "$baseline" direct.json
```

The diagnostic reruns three files. It constructs shared buffers directly and
uses structuredClone transfer to detach a private buffer. It preserves the
pinned source files and checks every unaffected result against the baseline.
The direct variant measures invalid destinations and detachment without
requiring WebAssembly.Memory or MessageChannel. Shared codec input and output
remain unsupported. Report the two variants separately.

## Resource limits and shutdown

The native fixture also uses 8 MiB and 64 MiB VM configurations. Each stream
reserves a default 1 MiB native response buffer. The smaller configuration
exhausts the off-heap byte allowance first. The larger one reaches the
64-client ceiling. On refusal, the native JS stream bridge charges for one
collection and retries admission once. Live bodies still count against both
limits. Consume or cancel an unused response explicitly for prompt release.

The fixture discards a full batch, waits for the last native completion to
return, fills the budget again, checks refusal and recovers a slot by
canceling a body. It also checks a 4 MiB upload, refusal one byte above the
limit, and cancellation of an oversized stream source. At shutdown the test
retains an unread response, a pending read and a request awaiting headers.
The production stop_async hook must clear tracked operations, clients, slots
and held bytes before the VM and loop are freed.

## Generated declarations

With the complete profile built and the pinned TypeScript compiler installed,
run `python3 tests/web_platform/check_generated_types.py build` from the
repository root. Use `--tsc PATH` for a compiler in another checkout.
The check extracts Web API declarations from the generated registry and
headers, compares their bytes with the sources, and compiles the consumer
fixture in strict mode. Pass `--disabled` with a disabled build directory
to check that its registry omits the Web API declarations.

## Lua counterparts

The UTF-8 reader, header and query lists, Blob, File and FormData share
their build flags with JavaScript. They are default off. To build and test
the Lua-only profile, run the following command from the repository root.

```sh
make -j6 RUNTIME=lua -f Makefile -f tests/web_platform/lua_web.mk \
  HL_ENABLE_TEXT_DECODER=1 HL_ENABLE_HEADERS=1 HL_ENABLE_URL_SEARCH_PARAMS=1 \
  HL_ENABLE_BLOB=1 HL_ENABLE_FILE=1 HL_ENABLE_FORM_DATA=1 \
  build/hull test-lua-web
```

Omit `RUNTIME=lua` to test the combined runtime. The fixture loads embedded
modules through the application require gate. It checks both cold and cached
imports, disabled features, malformed UTF-8, size limits and ordered lists.

| Lua access | Manifest declaration | Build flag |
|---|---|---|
| `require("hull.encoding").utf8.new_decoder` | `hull/encoding@1` | `HL_ENABLE_TEXT_DECODER` |
| `hull.encoding.headers` | `hull/encoding@1` | `HL_ENABLE_HEADERS` |
| `hull.encoding.url_search_params` | `hull/encoding@1` | `HL_ENABLE_URL_SEARCH_PARAMS` |
| `hull.encoding.blob` | `hull/encoding@1` | `HL_ENABLE_BLOB` |
| `hull.encoding.file` | `hull/encoding/file@1` | `HL_ENABLE_FILE` |
| `hull.encoding.form_data` | `hull/encoding/form_data@1` | `HL_ENABLE_FORM_DATA` |

File requires Blob at build time. Its manifest entry admits encoding and
time so a missing lastModified can default to the current time. FormData
requires File and admits its dependencies transitively. The encoding module
alone remains pure. Supply a list of pairs when duplicate fields or input
order matter. Lua map keys are sorted for deterministic construction.

```lua
local encoding = require("hull.encoding")
local reader = encoding.utf8.new_decoder({fatal = true})
assert(reader:decode("\xe2", {stream = true}) == "")
assert(reader:decode("\x82\xac") == "€")

local blob = require("hull.encoding.blob")
local form = require("hull.encoding.form_data").new()
form:append("sample", blob.new({blob.bytes("\0\xff")}), "sample.bin")
assert(form:get("sample"):bytes() == "\0\xff")
```

The existing one-shot UTF-8 decoder remains strict. The new reader accepts
`ignore_bom` and `fatal` options. Flush with `reader:decode()`. Fatal errors
return `nil, "invalid_utf8"` and reset the reader. The shared decoder caps
input plus queued bytes at 16 MiB. The VM heap can impose a smaller limit.

Blob and File expose synchronous `:bytes()`, `:slice()` and, with the
decoder enabled, `:text()`. Lua strings represent bytes. Wrap arbitrary
binary parts with `blob.bytes`. Plain string parts must be valid UTF-8.
The Blob limit is 4 MiB. The header and query modules are standalone lists.
These additions do not provide Lua equivalents of the JavaScript URL,
Fetch, structuredClone or Web Streams APIs.
