# TextEncoder · proposed first production change

**Decision sought only after W1.** There is no encoder implementation in this change. The scope is a standard stateless UTF-8 encoder in explicitly selected application realms, without a new codec package, transport, permission or implicit global in old profiles. No decoder or streaming claim.

## Contract and oracle

Use WHATWG Encoding [TextEncoderCommon](https://encoding.spec.whatwg.org/#interface-mixin-textencodercommon), [TextEncoder](https://encoding.spec.whatwg.org/#interface-textencoder), [UTF-8 encoder](https://encoding.spec.whatwg.org/#utf-8-encoder), Web IDL [USVString](https://webidl.spec.whatwg.org/#es-USVString), [buffer sources](https://webidl.spec.whatwg.org/#es-buffer-source-types) and [ECMAScript bindings](https://webidl.spec.whatwg.org/#es-binding), plus [ECMAScript typed arrays](https://tc39.es/ecma262/#sec-typedarray-objects). Record specification snapshots and the WPT revision for each accepted change. The approved-in-principle target has this TypeScript surface.

```ts
interface TextEncoderEncodeIntoResult { read: number; written: number }
interface TextEncoder {
    readonly encoding: "utf-8";
    encode(input?: string): Uint8Array;
    encodeInto(source: string, destination: Uint8Array): TextEncoderEncodeIntoResult;
}
declare var TextEncoder: {
    readonly prototype: TextEncoder;
    new(): TextEncoder;
};
```

* Constructor length zero, new required, ignore extra arguments without evaluating conversion hooks. New identity per construction. Validate subclassing and newTarget, receiver brand, detached method calls, inherited getters, toStringTag and descriptor flags. `encoding` is readonly and always returns `"utf-8"`. Preserve hardening. Record differences in mutability explicitly. No reliance on constructor.name, instance properties or instanceof for native branding.
* `encode` length zero. Missing or undefined optional input becomes empty. No replacement of null by empty. Apply Web IDL string conversion exactly once, with string hint, propagating conversion exceptions and rejecting Symbol. Use scalar values with each unmatched UTF-16 surrogate replaced by U+FFFD. Never normalize, strip BOM, add BOM or terminate at embedded NUL. Always return a fresh exact-length Uint8Array in the correct realm, including empty input.
* `encodeInto` length two. Receiver and required argument count first. A supplied undefined source stringifies to `"undefined"`. Convert source before inspecting the destination view. A throwing coercion takes precedence over a wrong destination type. Validate a genuine Uint8Array including subclasses, with the intrinsic byte offset and byte length after conversion. Reject a proxy, DataView, Uint8ClampedArray, Int8Array, other element kinds, naked buffers, resizable and growable backing where Web IDL disallows it. Type errors are distinct from a detached fixed view, for which the upstream case expects zero progress. Test reentrant detachment and view invalidation.
* The IDL permits shared backing. Do not silently drop it, materialize a private copy or enable cross-worker sharing. Establish the required unordered byte-store safety and engine lifetime guarantees for fixed shared views before admitting them. If unprovable, refuse conservatively and mark partial. Never fabricate a WebAssembly object to satisfy WPT's shared fixture.
* Stop before a scalar if its complete encoding will not fit. Read counts UTF-16 units (two per supplementary scalar), written counts bytes. Offset is relative to the supplied view. Leave all unwritten bytes and all bytes outside the view untouched. Return a fresh ordinary result with own numeric read then written, including at zero progress. No partial sequence, queued work or retained encoder state. Conversion exceptions propagate with original identity. Preserve Hull quota, interrupt and allocation failure semantics separately from IDL errors.

## Implementation and reuse decision

Start with a **small QuickJS binding around existing engine primitives**. Inspect `vendor/quickjs/quickjs.c:46216`, where `js_string_toWellFormed` charges work and returns the original well-formed string without allocating another. A W1 exploratory test in the actual host confirmed that isolated leads and trails surrounding ASCII become replacement characters and an astral pair survives. Capture the hardened intrinsic during trusted initialization. Convert once via JS_ToString before invoking it on the primitive. Never call a property supplied by application code. `JS_ToCStringLen2` at line 4928 already meters scans and has an ASCII path. Use the length-aware UTF-8 conversion of the well-formed primitive. Its direct conversion of an ill-formed original would preserve surrogate code points. Test output against independent bytes.

For encode, build an exact-size engine-owned view via JS_NewTypedArray, then copy once from the engine-owned temporary and JS_FreeCString on every exit. For encodeInto, evaluate scanning a bounded prefix of that valid UTF-8 result to count complete scalars and UTF-16 units. Determine the prefix before writing. Do not scan unbounded input twice without measuring costs, especially a very long string with a tiny destination. Compare an intrinsic JS scalar loop with no full UTF-8 staging for this case. Require a separate engine-extension review if neither approach meets memory and latency limits. Do not introduce a second UTF-8 encoder for a speculative speedup.

Validate ClassID against a trusted Uint8Array exemplar and test subclasses, cross-realm views, detached and resizable cases. `JS_GetTypedArrayBuffer` may throw on an out-of-bounds view, and element width cannot distinguish Int8Array. Verify exact engine behavior and available intrinsic getters before committing to this route. Never clear a pending arbitrary exception as a type probe. `src/hull/runtime/js/mod_buffer.c:js_get_buffer` accepts a broader source set, including text and native objects. Do not use it as an unrestricted writable pointer. Review `mod_encoding.c:enc_guard`, `hl_js_budget_charge` and off-heap accounting. Root receiver, converted string, view and backing buffer. Complete all potentially reentrant conversions and fallible preparation first. Revalidate before pointer acquisition. Check sizes with subtraction and multiplication bounds. Never write into a stale pointer, allocate through a callback, yield, detach or call script during a borrow. Free temporary values exactly once on every exit. Do not retain native buffers in the stateless class. No promise, native worker, timer or persistent resource is needed.

Reuse the registration and freeze sequence in `src/hull/runtime/js/{runtime.c,internal.h,harden.c}` with one proposed `text_encoder.c` if native work is justified. `Makefile:1187` globs runtime units. Verify disabled and Lua-only profiles add no encoder reference, JS opt-in pulls no HTTP/TLS/DB/WASM/GPU archive, and worker, tool, plugin and extraction realms have explicit consistent policy. Keep default globals unchanged until approved. Feature selection is not an environment or filesystem grant. No public module-registry entry needed for this pure primitive.

Keep `stdlib/js/hull/encoding.js` strict byte-string behavior intact. Lua strings are bytes, so reuse `stdlib/lua/hull/encoding.lua:M.utf8` on valid scalar UTF-8. Compare normalized output bytes in a shared vector file. Preserve rejection of malformed Lua byte strings. Do not synthesize JS surrogate semantics for arbitrary Lua bytes or add a Lua class. If a separate bounded Lua copy operation becomes useful, approve its byte counts and ownership independently.

Emit reviewed declarations under `types/hwpp/text-encoder.d.ts` only for selected profiles using `stdlib/cli/lua/hull/types.lua`. Confirm `Makefile:1788` embedding and generator ownership/hash records. Check pinned TS typed-array generic variants for fixed/shared typing. Runtime validation remains necessary for non-distinguishable backing stores. Test new, missing argument, wrong view, output shape, module/global shadowing, disabled profile, no document access and stale declaration removal. Add no lib.dom fallback.

## Independent qualification cases

Use the [pinned inventory](../../tests/web_platform/upstream.json) with exact subtest titles. `encodeInto.any.js` has 111 cases including offsets, unsupported view brands, shared helper usage and detached output. `encodeInto-tail-unmodified.any.js` uses TextDecoder too. `textencoder-constructor-non-utf.any.js` includes 40 encoder and 39 decoder cases. `textencoder-utf16-surrogates.any.js` includes six decoder-assisted round trips and an empty-default case. Preserve the full denominator with explicit prerequisites, and add independent Hull byte assertions. The shared helper derives its constructor from WebAssembly.Memory. MessageChannel detaches the view in the final transfer case. Local equivalents using a real shared view or ArrayBuffer.transfer are supplemental tests. Review IDL harness and other encoding cases at the pin before expanding scope.

| Required additional vector | Oracle |
|---|---|
| empty, undefined, null, false, number, Symbol, throwing getter | default/ToString distinction, TypeError or original exception, no destination mutation |
| U+0000, U+007F, U+0080, U+07FF, U+0800 | 00, 7f, c2 80, df bf, e0 a0 80 |
| U+D7FF, U+E000, U+FFFF, U+10000, U+10FFFF | ed 9f bf, ee 80 80, ef bf bf, f0 90 80 80, f4 8f bf bf |
| isolated lead, isolated trail, lead followed by valid pair | ef bf bd per isolated unit, then valid pair unchanged |
| initial U+FEFF, decomposed e + U+0301 | ef bb bf retained, 65 cc 81 without NFC |
| A + euro + U+1F600, capacities 0 through 8 | (0,0), (1,1) for 1–3, (2,4) for 4–7, (4,8) at 8 |
| subview with guards, zero length, detached, shared, resizable, forged constructor | exact sentinels, IDL errors or specified progress, no stale write |
| interrupted conversions, GC stress, tiny heap, injected allocation failure at each stage | no leaks, stale borrow, job, unintended write or changed authority |

Use `tests/hull/runtime/js/test_js.c` for allocator and realm probes, a reviewed WPT-host fixture for pure script assertions, paired Lua fixtures and selected/omitted TS configurations. Require native bounds, prefix correctness, invalid UTF-16 replacement and borrow checks under the formal plan in [programme](programme.md). Measure startup, linked bytes and per-call wall, CPU, peak RSS, temporary allocation and copy counts at 0, 16, 4096 and 1048576 bytes across ASCII, multi-byte and malformed input. Compare current helper plus byte conversion only on equivalent inputs. Compare exact, oversized and tiny reused destinations. Preserve [baseline methodology](baseline.md) and obtain signed release controls before implementation. Publish every unsupported case, do not claim a full profile from this subset. Roll back registration, emitted types and cache version together. No data migration. Require separate approval to start production work.
