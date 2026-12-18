# TextEncoder · private-buffer implementation gate

**Partial, opt-in, pending integration and release qualification.** The [manifest](compatibility.json) keeps the W0 audit revision. The TextEncoder row is an overlay on ca9c1f17ccce97641d64bea7aba1483fbb843a7b. [Results and production file digests](text-encoder-results.json) identify the measured source exports. A frozen-branch CI pass cannot qualify these changes.

## Using the profile

Build the JavaScript runtime with `make HL_ENABLE_TEXT_ENCODER=1`. Use the same flag for subsequent build goals. Run that toolchain's `hull types` to install the corresponding declaration. The default is off. No application import or additional authority is required.

```ts
const encoder = new TextEncoder();
const bytes = encoder.encode("A😀");
const target = new Uint8Array(4);
const {read, written} = encoder.encodeInto("😀!", target);
// read === 2, written === 4
```

The feature lives in the selected JS archive and applies across that build's ordinary app contexts. It has no new feature archive, manifest switch, discovery rule or permission. No worker-realm claim. The disabled build omits the object and fragment. The existing declaration installer gets a trusted profile, still checks file ownership and removes the managed fragment on returning to the disabled toolchain. TypeScript rejects shared views and wrong elements. A fixed-length constraint on an ordinary ArrayBuffer still needs runtime validation. Roll back by rebuilding the disabled toolchain and regenerating managed declarations. Check for application identifiers named TextEncoder before opting in.

Lua strings are byte sequences. With the existing declared hull/encoding module, validate external bytes using `encoding.utf8.decode` and use `encoding.utf8.encode` on valid text. The CLI controls compare byte results and reject invalid bytes during validation. Lua has neither a UTF-16 surrogate input model nor a mutable JS view contract. No duplicate encoder or new Lua API. The existing strict JS byte-string interface keeps its conversion and error behavior.

## Semantics and native boundary

[Encoding §7.4](https://encoding.spec.whatwg.org/#interface-textencoder), [Web IDL USVString](https://webidl.spec.whatwg.org/#es-USVString) and [buffer sources](https://webidl.spec.whatwg.org/#es-buffer-source-types) guide the subset. See [review design](text_encoder.md). The realm bootstrap in src/hull/runtime/js/text_encoder.c runs before application scripts and hardening. The class requires new, ignores extra labels, brands subclasses and rejects proxies and forged receivers. The encoding getter yields utf-8. Enumerable prototype operations are subsequently frozen by Hull. Browser mutability is outside the profile.

Missing or undefined optional input becomes empty. Required argument count precedes conversion. Explicit undefined as the required source becomes the string undefined. Captured string concatenation requests the string hint once for nonstrings and propagates throwing conversions. After coercion, intrinsic typed-array getters validate Uint8Array independently of shadow properties. The ordinary ArrayBuffer resizable getter rejects a shared receiver and resizable stores are refused. Detached fixed views make zero progress. The trusted toWellFormed intrinsic replaces unpaired surrogates without normalization. QuickJS converts the scalar string with explicit length, retaining BOM and embedded zero bytes.

For B writable bytes, at most B UTF-16 units fit. Inspect one extra unit to protect a pair at the boundary. Engine coercion and rope flattening can still process the original input. The C helper guards signed intermediate sizing and charges work before conversion and before output. Only complete UTF-8 sequences count. Four-byte sequences advance read by two units. No second Unicode codec.

QuickJS owns all allocations. Arguments stay rooted, the helper owns the temporary C string, duplicated backing reference and provisional result. It constructs result properties before borrowing bytes, checks offset and capacity by subtraction, performs at most one final nonempty copy and releases all owned temporaries on either path. No JS, scheduling or allocation during the copy. A returned array owns independent storage. No resource survives via a native encoder handle. No Keel or request-lifetime change.

## Bounded conversion check

The [CBMC harness](../../tests/web_platform/encoder_cbmc.c) includes the production C convert function. Run from the repository root with CBMC 6.11.0.

```sh
cbmc tests/web_platform/encoder_cbmc.c -Iinclude --unwind 15 --unwinding-assertions --unsigned-overflow-check
cbmc tests/web_platform/encoder_cbmc.c -Iinclude -DCHECK_REACHABILITY --unwind 15 --cover cover
```

The model supplies zero through three UTF-8 sequences with legal lead ranges and arbitrary continuation payloads, up to 12 bytes. This includes all scalar widths and some invalid payload combinations. An independent oracle accumulates the original widths and UTF-16 counts before conversion. For encodeInto it considers every valid offset and capacity within 14 private bytes. For encode it supplies an exact-size view. An arbitrary byte checks the maximal complete prefix, guards, unused tail and unchanged storage on modeled failure. Ownership flags track the temporary string, backing reference, length value and result through release or return.

On macOS ARM64 at e102c1e85 all 148 properties passed including unwinding checks. A separate reachability run covered 14/14 goals including all 11 modeled failure sites, a full encode, an exact fit at nonzero offset and a partial fit with spare capacity. In a disposable copy, changing the width check to reject exact fits caused the read count, written count and byte comparison to fail.

The model assumes rooted inputs, synchronous engine calls, accurate view metadata, stable storage and no reentry. It abstracts the engine and budget decisions. It does not verify bootstrap coercion, surrogate repair, large inputs, cross-realm behavior or actual engine lifetimes. See the [engine and ownership review](text-encoder-lifetime.md) for the separate CRust projection, QuickJS probes and remaining limits. No upstream result changes.

## Qualification

Use the [locked upstream inventory](../../tests/web_platform/upstream.json) with its unchanged revision, hashes, BSD-3-Clause provenance and baseline. Run in separate build trees.

```sh
make -f Makefile -f tests/web_platform/tests.mk HL_ENABLE_TEXT_ENCODER=1 build/hull web-qualification WPT_ROOT="$WPT_ROOT"
make HL_ENABLE_TEXT_ENCODER=1 test e2e check-types
python3 tests/web_platform/encoder_apps.py "$OFF" build/hull --tsc tests/types/node_modules/.bin/tsc
python3 tests/web_platform/codec_cost.py --encoder
python3 tests/web_platform/encoder_perf.py "$OFF" build/hull
python3 docs/web_platform/matrix.py --check
```

On native macOS ARM64, Linux ARM64 and Linux x86-64 each enabled host matched 29 harness controls, four extra groups, 142/142 test executables and 22/22 standard E2Es. Executable counts can include conditional subtest skips. Both Linux hosts repeated the Web inventory with DEBUG=1 sanitizers. macOS checked types on and off, profile toggling and clean Lua-only exclusion. Both toolchains denied the undeclared filesystem import. Enabled adjudication rejected the frozen host with 147 unexpected slots and failed supplemental controls. The default build retained 186 unsupported and 12 infrastructure results.

| Pinned adapted-shell file | Pass | Infrastructure | Unsupported | Total |
|---|---:|---:|---:|---:|
| encodeInto.any.js | 55 | 56 | 0 | 111 |
| encodeInto-tail-unmodified.any.js | 0 | 1 | 0 | 1 |
| textencoder-constructor-non-utf.any.js | 40 | 0 | 39 | 79 |
| textencoder-utf16-surrogates.any.js | 1 | 6 | 0 | 7 |
| Total per host | 96 | 63 | 39 | 198 |

The results file records every slot in lock order with P, I or U respectively. Zero unexpected or unexecuted slots. No browser or Worker variants inferred.

* TE-SHARED. The standard permits shared stores. Hull deliberately throws TypeError and a direct sentinel test checks no mutation. Independent concurrent storage qualification remains necessary.
* TE-FIXTURES. All 55 upstream shared fixtures depend on the WebAssembly.Memory helper. One catches the helper's own TypeError and would appear green without exercising the operation. Count it as infrastructure. One detached-buffer test needs MessageChannel. Seven encoder checks need TextDecoder. The separate 39 decoder-only checks are unsupported. Direct Hull transfer, surrogate, guard and boundary controls do not replace upstream results.
* TE-RELEASE. Windows, Cosmo, Hull-VM, signed distribution builds and exact candidate hosted CI remain open. No asynchronous qualification follows.

## Cost and resources

The [72 probe rows](text-encoder-cost.csv) cover 1,048,576 repetitions. The instrumented translation unit counts logical allocator requests and explicit memcpy or memmove operations for the first call. Times are process CPU means over ten calls, including any reuse after initial flattening. Peak is the sampled allocator delta above the initial live set. A zero delta can include allocations offset by frees. Input and preallocated destination creation, allocator-internal copies and individual scalar stores are outside the counts. The probe substitutes a charge seam. Injected budget refusal and a restricted heap both left sentinel destinations intact. The original conversion-only CSV reproduced byte for byte on macOS.

For flat ASCII, conversion alone used zero allocations and copies. Encode used seven requests totaling 1,048,872 bytes, encodeInto six totaling 328. Each copied one MiB once. A three-byte destination requested 345 bytes and copied seven including prefix staging. A real QuickJS rope of equal length instead requested 1,048,934 and copied 1,048,583 due to engine flattening. A full input of lone high surrogates required 5,242,905 requested bytes for conversion alone. Encode added the output allocation and copied 3,145,728 output bytes in addition to the engine repair copy. The binding is bounded by the engine heap and work budget, with no constant-space guarantee.

Native optimized CLI development builds, 21 interleaved samples after warm-up. Wall medians in ms include startup. Each workload processes 10,000 copies of a 12-byte UTF-8 sequence. Peak RSS is KiB for the startup process, measured via wait4 on macOS and a separate GNU time series on Linux to avoid inherited Python high-water marks. The results file includes CPU, p95 and byte sizes ordered as disabled then enabled, each pair executable then JS archive.

| Host | Startup off / on | RSS off / on | Strict / encode / encodeInto | JS archive delta bytes |
|---|---:|---:|---:|---:|
| macOS ARM64 | 26.775 / 27.287 | 13264 / 13312 | 58.662 / 32.061 / 35.517 | +6200 |
| Linux ARM64 | 13.725 / 15.192 | 9784 / 9724 | 46.119 / 21.104 / 25.489 | +9134 |
| Linux x86-64 | 13.773 / 13.995 | 9304 / 8828 | 31.752 / 17.830 / 19.996 | +8014 |

The strict interface returns a different representation. Treat it as a valid-text workload comparison only. The conversion-only control isolates additional work. For one MiB flat ASCII the encode / encodeInto CPU rates in MiB/s were approximately 11723 / 1043 on macOS, 1721 / 1176 on Linux ARM64 and 3854 / 1622 on Linux x86-64. These are warm microprobe observations. No regression thresholds, release guarantees or attribution of small wall-time differences follow.

## Signed native composition control

Separate clean optimized exports used the ephemeral platform and developer keys of tests/e2e_composed_sig.sh. A disposable extension after the Lua positive control built JS apps with the system compiler, explicit manifest module arrays and signing. The startup app simply returns zero. Each measured process executed with --verify-sig and had to confirm verification and exit successfully. No verification opt-out was used for these samples. The original signed composition and tamper controls passed in both exports on all three hosts. This exercises the trust path with test keys. It confers no distribution signature or authorization.

One warm-up then 21 samples per workload, original export first, candidate second. The strict input and loop match the CLI comparison. Both candidate encoder workloads construct a 32-byte destination, used only by encodeInto. The results file stores medians in wall ms, peak KiB and CPU ms order, and app and JS archive sizes in bytes. Linux RSS uses a separate timing launcher as above.

| Host | Verified startup ms off / on | Startup RSS KiB off / on | Strict ms off / on | Encode / into ms | Startup executable delta bytes |
|---|---:|---:|---:|---:|---:|
| macOS ARM64 | 41.239 / 41.444 | 12592 / 12672 | 73.147 / 73.436 | 45.739 / 49.386 | +128 |
| Linux ARM64 | 27.214 / 26.877 | 8228 / 8292 | 38.089 / 38.536 | 28.416 / 37.467 | +648 |
| Linux x86-64 | 16.690 / 19.307 | 8500 / 7384 | 32.510 / 37.175 | 23.327 / 24.572 | +152 |

Linux x86-64 had higher startup and legacy workload medians in the second series. Sequential runs allow host load and clock drift. The smaller interleaved CLI difference cannot resolve this. Repeat with randomized signed pairs under controlled load before setting a performance budget. Keep historical release figures independent.

Two controls reproduced existing issues on macOS at the frozen source. Signed JS with an empty object manifest was refused during manifest matching, while an explicit empty modules array worked. Switching a populated dual-runtime build directory to Lua-only left JS references unresolved. Use clean runtime builds for comparisons. Neither issue is resolved by this candidate.
