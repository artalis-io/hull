# Qualification, sequencing and decisions

Draft for `b0b12c4db87f01082149aa926fd9119144070b87`. Read [assessment](assessment.md), [baseline](baseline.md) and [matrix](compatibility.md) together. No production authorization assumed.

## Dependency order

```text
profile + realm policy + evidence harness + TS and Lua fixtures
    → QuickJS view qualification → encoder → decoder → encoding streams
    → exceptions → events → cancellation ← tagged jobs + approved timer policy
    → URL + live query pairs → transport agreement
    → header list and guards
views + cancellation + jobs → streams → byte streams → native source/sink
views + immutable storage → Blob/File → FormData ← multipart limits
streams + text + Blob/File + FormData → Body → Request/Response ← Headers + URL
Request/Response + policy + native source + redirect guard → outbound Fetch
Request/Response + trusted base + request lifetime + sink → inbound adapter
streams → compression
events + URL + policy → WebSocket
Fetch + UTF-8 streaming + timers → EventSource
views + entropy → random APIs
views + job lifecycle + opaque key policy → subtle operations
```

Pure constructors and algorithms can progress independently. No buffering fallback should be represented as full Fetch. A subset can be accepted with a smaller, separately named result denominator. Do not mark the entire family green.

| Stage | Cost / risk | Exit evidence required in addition to common gates |
|---|---|---|
| W0 source and decision record | M / medium | Reproducible pin, registry and evidence gaps reviewed. Assign W0-SIGNAL-1, W0-TYPES-1 and unowned tests. |
| W1 evidence harness only | M / medium | Recover every selected test or report infrastructure status. Demonstrate deliberate failure, timeout and missing fixture detection. Freeze baseline, signed control build and reporting schema. |
| W2a TextEncoder | M / medium | Complete first-slice criteria below. No new feature dependency for ordinary apps. |
| W2b decoder, exception and event foundations | H / high | UTF-8 replacement, BOM, flush, invalid labels, brands, listener order, nested dispatch and cancellation of listeners verified. Keep other decoders explicitly unsupported. |
| W2c job ordering and cancellation | H / high | W0-SIGNAL-1 resolved independently. Ordering traces match selected tests across CLI, requests, timers and VM thread. No callback after owner retirement. Explicit approval for timeout authority. |
| W2d URL and Headers | XL / high | URL corpus, live pairs, header duplication and guards pass declared subset. Differential transport tests reject ambiguous destinations. |
| W3 streams before transport | XL / high | Reader/writer locks, desired size, error propagation, cancellation, pipe and tee limits measured. Byte streams and BYOB have separate results. No hangs with slow peers. |
| W4 memory and multipart | H / high | Immutable slice and file metadata, ordered entries, parse/serialize round trips, boundary, limit and cleanup tests pass. No path grants. |
| W5a Body and HTTP objects | XL / high | Single-use, clone, locked streams, MIME, null bodies, abort and exception vectors pass for every advertised reader. |
| W5b client and server adapters | XL / high | Separate inbound and outbound suites. Denied hops issue no I/O, errors settle once, status vs network failures distinct, real sockets demonstrate bounds under disconnect. |
| W6 crypto, staged independently | H to XL / high | RNG and UUID first. Then SHA-256. Separate approval and vectors for every key algorithm, format, backend and refusal. |
| W7 timers, clocks, sockets, SSE, codecs | H per family / high | Owner cancellation and clock policy approved. Real peers confirm reconnect, protocol and close state. Compression output capped. Each ships independently. |
| W8 compute and concurrency review | XL / high | Written accept or defer per surface. No new sharing absent isolation, metering and teardown evidence. Deferral is a valid result. |
| W9 migration and tooling consolidation | M / medium | Per-slice types, discovery and parity already required. Regenerate opt-in templates and check old and new workspaces, diagnostics and signed builds. |
| W10 application qualification | H / medium | Repeat blinded bakeoff, publish costs and regressions, confirm unchanged legacy acceptance and release gates. |

## W1 first implementation proposal, test-only

After approval, add `tests/web_platform/upstream.json` for WPT revision, license, selected file paths, hashes, META scripts and variants. Add `tests/web_platform/run.py` as an offline orchestration tool, `tests/web_platform/harness.js` as a test-only reporting bridge, `tests/web_platform/expectations.json` and `tests/e2e_web_platform.sh` for repository-style invocation. Add a dedicated optional target in `mk/tests.mk` and a pinned offline job in `.github/workflows/ci.yml` after validating the adapter. Keep application VMs and release artifacts unchanged. Use `tests/types/inventory.sh` and `tests/types/drift.mjs` as models for inventory reporting. No WPT fetch at application startup or build time. The only interface is a test runner taking the Hull executable, read-only suite root, profile and output path.

[WPT upstream tree](https://github.com/web-platform-tests/wpt/tree/a1bce5bcc65f101c9ce2b6de202bbcd347974286) pinned to `a1bce5bcc65f101c9ce2b6de202bbcd347974286`. Verified [root BSD-3-Clause license](https://github.com/web-platform-tests/wpt/blob/a1bce5bcc65f101c9ce2b6de202bbcd347974286/LICENSE.md). Preserve copyright, conditions and disclaimer, inspect per-file notices and transitive resources before redistribution. No upstream files vendored. Four candidate encoding inputs verified by SHA-256 under [encoding](https://github.com/web-platform-tests/wpt/tree/a1bce5bcc65f101c9ce2b6de202bbcd347974286/encoding). These are selections, not the complete suite.

| File | SHA-256 | Initial routing |
|---|---|---|
| encodeInto-tail-unmodified.any.js | f539ceb43b89d785fa818970c8e8e6523ed26b8f12898723d014fe5d458cf6f3 | Pure test body, needs harness |
| encodeInto.any.js | b2c34ea99026d067f5130159ad09c4be48db7a17613047410b8f2079b67656d3 | Needs /common/sab.js, self and shared fixture. Detached subtest uses absent MessageChannel. Record separately. |
| textencoder-constructor-non-utf.any.js | 7d475912b1eb15e8bdd27f1b35797d1949c142134874715349a4679ba34a3c5d | Load encoding/resources/encodings.js in order |
| textencoder-utf16-surrogates.any.js | 9f62d3946b7734822ce9a1be906f9204718315df50c034f779afae894ae0753f | Some cases use TextDecoder. Until available, retain blocked results and add independent exact-byte cases. |

Use [testharness.js conventions](https://web-platform-tests.org/writing-tests/testharness-api.html). Direct input includes pure JSON URL vectors and byte fixtures. JS tests need a host harness even when their bodies run unchanged. Try unmodified testharness in a test-only realm first. Check classic-script global semantics, META ordering, same-realm declarations, self, callbacks and timers. If unsupported, label a limited assertion adapter as adapted coverage and compare it with upstream on a reference host. Never supply the API under test or silently rewrite expectations. No pretending a Hull realm is a Window or a dedicated worker. Use local HTTP/TLS peers and per-fixture host grants for network tests. Cross-origin navigation, service worker lifetime, layout and document tests stay browser-only. Missing channels, server fixtures, testdriver or isolation headers are infrastructure limitations unless demonstrably irrelevant. Use [Test262](https://github.com/tc39/test262) for engine behavior, WebAssembly spec tests and WebGPU CTS for future reviews, each with a separate approved pin before use.

One disposable process per file/variant with fixed wall, heap, output and job limits. Collect subtest and completion callbacks, host exit code, diagnostics and elapsed time. Every result carries Hull revision, binary digest, target/flags, profile, upstream revision/path/hash, variant, subtest, adapter version, raw result, classification, reason and issue owner. Keep passing, failing, unsupported, browser-only, capability-restricted, infrastructure-blocked and expected-failure-with-issue separate. Preserve actual failures beneath expected statuses. Count files, variants and subtests independently. Missing tests, unexpected passes, crash, timeout, empty completion, changed hashes and stale exclusions fail review. Compare pinned expectations in CI. Review upstream bumps as explicit diffs, retaining old results. W1 passes when a known-good fixture, intentional assertion failure, denied peer, timeout and missing helper all classify correctly and produce reproducible totals. Record test wall time and RSS. Revert test-only files and CI target independently if necessary. No runtime rollback needed.

## W2a first production proposal, subject to separate approval

**Why this slice.** It tests standard globals, hardened prototypes, conversion, typed-array writes, type declarations, portability and accounting without new I/O. URL would require a substantially larger normalization and IDNA review. Starting with AbortSignal would compound the open lifecycle failure. A fetch wrapper would conflate at least six prerequisites.

Target [Encoding sections 7.3 and 7.4](https://encoding.spec.whatwg.org/#interface-textencoder), [UTF-8 encoder](https://encoding.spec.whatwg.org/#utf-8-encoder), [Web IDL strings](https://webidl.spec.whatwg.org/#es-USVString), [buffer source types](https://webidl.spec.whatwg.org/#es-buffer-source-types) and [ECMAScript typed arrays](https://tc39.es/ecma262/#sec-typedarray-objects). Proposed app-only interface in the selected realm follows this shape.

```ts
interface TextEncoderEncodeIntoResult { read: number; written: number }
interface TextEncoder {
    readonly encoding: "utf-8";
    encode(input?: string): Uint8Array;
    encodeInto(source: string, destination: Uint8Array): TextEncoderEncodeIntoResult;
}
declare var TextEncoder: { new(): TextEncoder; readonly prototype: TextEncoder };
```

Check Web IDL result dictionary optionality and TS baseline conventions before emitting final declarations. Constructor requires new and ignores extra labels. Preserve receiver branding, property descriptors, name, length, prototype and toStringTag where hardening permits. Report frozen descriptors as profile deviations. Missing or undefined optional input becomes empty, null converts to text, Symbol throws, and user conversion exceptions propagate. Replace isolated surrogates by U+FFFD. Never drop NUL. Return a new array each time. Count read in UTF-16 code units and written in octets. Never consume a partial scalar. A four-byte emoji with three bytes left consumes zero. Write only in the destination subview, leaving all other bytes intact.

**Expected files and boundaries**

1. New `src/hull/runtime/js/text_encoder.c` for the class and binding, `src/hull/runtime/js/internal.h` for its initializer and `src/hull/runtime/js/runtime.c:hl_js_init` for gated installation before hardening. Review `src/hull/runtime/js/harden.c` to verify the new prototype graph is frozen. Only adjust registration coverage if needed. `Makefile:1187` globs JS sources. Verify archive selection and Lua-only absence. No Keel, QuickJS fork, capability, manifest, Lua or stdlib codec changes expected. Start in an explicitly enabled test build, leaving default exposure and final profile selector for approval.
2. Use `vendor/quickjs/quickjs.h` functions JS_ToString, JS_ToCStringLen2, JS_NewTypedArray, JS_GetClassID and JS_GetTypedArrayBuffer as candidates. Inspect `src/hull/runtime/js/mod_encoding.c:enc_guard` and `mod_buffer.c:js_get_buffer` for charging and cleanup patterns. Do not use the latter as a writable-view validator. Prototype a bounded scalar loop over length-delimited engine output, comparing a hardened JS implementation as a control. QuickJS normal string conversion can encode lone surrogates as WTF-8. Validate replacement and pair handling, reuse valid engine UTF-8 bytes. No second general codec library. Lua validates already encoded bytes via `stdlib/lua/hull/encoding.lua`.
3. New opt-in declaration source `types/hwpp/text-encoder.d.ts` outside the default glob, emitted only for the selected build via `stdlib/cli/lua/hull/types.lua`. Check inclusion rules for `Makefile` and `src/hull/commands/types.c`. Add `tests/types/fixtures/web_platform.ts` with matching selected and excluded configs, `tests/hull/runtime/js/test_js.c` for realm and budget tests, `tests/web_platform/text_encoder.js` and `tests/web_platform/text_encoder.lua` for parity vectors. Update W1 expectations, matrix and `docs/agent_guide.md` only from reviewed results.

**Native obligations.** Root receiver and arguments, check arity, perform potentially reentrant source conversion once, then validate destination using intrinsic brand rather than constructor names or element width. A spoofed object, other integer view, proxy or DataView is not Uint8Array. Verify detached destination zero progress separately from wrong type. JS_GetTypedArrayBuffer can throw on out-of-bounds views. Do not swallow arbitrary exceptions. Apply Web IDL fixed-length restrictions and AllowShared separately. Validate safe shared writes with the engine memory model or withhold that case and report partial support. No cross-VM sharing change. Check offset, available range, overflow in all size arithmetic and temporary memory cap before writing. Precharge work and allocations. No callback, allocation that could reenter, yield or unroot while a raw pointer is live. Free every temporary on all exits, including OOM. No finalizer for pure state if avoidable. If public engine APIs cannot distinguish required cases safely, stop at partial or seek separate review, never reach through private engine layout.

**Qualification.** Run the four files above plus relevant IDL, cross-realm and shared-view cases as infrastructure permits. Test empty, odd surrogate runs, non-BMP, U+0000, BOM, offset, tail sentinel, zero length, wrong receivers, throwing value conversion, detachment during conversion, resizable and shared views, large inputs and forced allocation failures. Differential valid-text comparison with JS byte helper converted to Uint8Array and Lua bytes. Compare invalid cases to independent golden vectors. Measure constructor and call overhead, 0/16/4096/1048576-byte ASCII, mixed scalar and invalid inputs, short destinations, repeated reuse, allocations, copies, peak memory, archive and application deltas against [baseline](baseline.md). No material change to disabled builds. Roll back opt-in registration and its linked declaration together, restore prior profile ID and invalidate affected cache entries. No stored-data migration. Release requires no unexplained failures, all in-scope cases accounted for, preserved hardening, clean standard gates, platform review and explicit maintainer approval. Missing applicable cases prevent a full claim.


## Common evidence and formal obligations

Every API needs eight independent fields in the future results manifest. Record implementation revision, platform, owner, artifact and disposition for each. No green aggregate if evidence is missing.

1. Specification and IDL assertions, observable errors, lifecycle identity, ordering, interoperability and deviations.
2. Positive and denied manifest cases, extraction without effects, no new grants, destination checks and unchanged sandbox audits.
3. Allocation failure, GC pressure, double close, shutdown while pending, timeout versus completion, reentrancy, sanitizers and leak accounting.
4. Supported Linux, Darwin, Windows and Cosmo flavors, native and VM-thread where applicable, plus Hull-VM review. Explicitly record unavailable targets.
5. JS/Lua trace pairs with normalized byte counts, errors, cleanup and authority. Document language-only cases.
6. Declaration inventory and positive and negative compilation using the matching emitted profile.
7. Signed control and candidate measurements, budgets and link maps per [baseline](baseline.md).
8. Unchanged example acceptance, old app builds, CLI and server tests, plugins, signing and upgrade/rollback tests.

Separate **implemented**, **tested**, **conformant for named scope**, **formally checked under assumptions** and **release-qualified**. Follow `scripts/check_invariants.py`, `tests/check_invariants_selftest.sh`, `scripts/check_regression_test.sh`, `.github/workflows/{ci,audit-regression,fuzz-nightly,nightly,release-acceptance,release-acceptance-windows,release}.yml` and existing review and signing processes. WPT is additive. Preserve current qualification of untouched components. No new release or signing action here.

A tracked whole-word search of non-vendor sources and a path search did not identify in-tree CRust annotations or CBMC harnesses by those names. No claim about external suites, Hull-VM qualification or proof transfer. Obtain the maintainer's canonical revisions, annotation dialect, tool versions, trusted boundaries and required reports before touching affected native code. Existing runtime assertions, invariant scripts, sanitizer runs and unit tests cannot substitute for them.

| Future verification unit | Invariant to express in existing ownership notation once confirmed | Bounded experiment and trusted premises |
|---|---|---|
| UTF-8 scalar loop | Source view read-only, exclusive bounded destination, no overflow, whole scalar prefix, count units correct, unwritten bytes unchanged | CBMC candidate over small input and output lengths including pairs, invalid units and every capacity. Model arithmetic at target widths. Trust engine string conversion only after differential tests. |
| Buffer/view | Retain owner across borrow, no detach or release during use, exactly one free, no cross-language dangling ref | Model borrow, close, cancel, GC, OOM, transfer refusal. Treat allocator and VM root API as premises. Test actual GC separately. |
| Async driver | One terminal winner, at most one settlement, owner unlinked before release, no work after shutdown | Nondeterministic completion, timeout, cancellation, VM dispatch and shutdown ordering. Trust delivery only within documented backend constraints. Check progress separately under fairness assumptions. |
| Streams | Queued plus reserved bytes within cap, exclusive lock, no post-terminal writes, bounded pending reads | Short traces with full/empty queue, pause, writable wakeup, competing close, error, tee and cancellation. Keel contracts remain premises. |
| Policy and keys | Effective grants never expand, all hops checked, denied path causes zero submissions, no key export beyond usages | Stub transport as counted calls. Inspect sealed state before and after each transition. Trust OS isolation and validated crypto backend separately. |

For every future check publish exact source, harness, bounds, unwind assertions, assumptions, unsupported C constructs, solver version, failing trace and residual obligations. Bounded success is scoped to the explored state space. No new formal verification was performed.

## Application comparison after qualification

No prior bakeoff specification was located by filename in this pin. Recover and hash the original specification, acceptance tests, change requests, review rubric and agent protocol before claiming replication. If unavailable, preregister a replacement and label it a new study. Freeze real application requirements before measuring, including denied operations, streaming and deployment. Keep original Hull, Web-first Hull JS, Web-first Hull TS, Node TS and Go as five separate arms.

Use independent clean workspaces, equal tools, prompt and time budgets, version-pinned models and price schedules. Randomize arm order within scenario and seed blocks. Repeat builds with independent agents, paired change requests and blinded human review where practical. Run identical black-box acceptance, load and negative security checks on equivalent targets. Keep capability enforcement and operational policy separately scored from functional results. Preserve every failed attempt, censoring and intervention. Collect first-pass acceptance, failed checks, review rejections, retries, clarification and intervention counts, documentation accesses, input/output/cached tokens and cost, source/test lines, feedback latency, startup, CPU, RSS, throughput, artifact bytes, deployment requirements, change success, blinded handover time and maintainability score. Publish distributions, paired effects, uncertainty, run logs with secrets excluded and sensitivity to prior familiarity. Separate first-build familiarity from deployment and lifecycle quality. No benchmark-specific platform exceptions.

## Approval docket

* Accept a test-only W1 and commission independent investigation of W0-SIGNAL-1. Confirm baseline commit versus the eventual post-rebase target.
* Supply canonical external verification and VM qualification references and a signed control environment. Confirm supported targets, review owners, performance methodology and WPT pin/licensing process.
* Decide profile opt-in and version selection, global collision and frozen descriptor policy, excluded realms and TypeScript emission. Recommendation is unchanged defaults, no silent feature grant and diagnostics on ambiguous discovery.
* Separately authorize the TextEncoder scope, including the shared/detached view decision. Decide whether missing applicable cases block exposure or remain explicitly experimental. Prefer experimental until fully evidenced.
* Before later stages decide timer and clock access, abort notification ordering, URL/IDNA completeness, trusted inbound base, sensitive headers, redirect and credential policy, buffering/tee limits, streaming uploads and body ownership.
* Approve crypto algorithms and formats individually. Keep persistent workers, cross-agent sharing, implicit storage, general WASM and GPU globals deferred. Any new dependency, public deprecation or sandbox adjustment requires its own review.
* Confirm bakeoff provenance, independent-run budget and release evidence publication. No migration or benchmark execution at this gate.
