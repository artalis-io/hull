# W2b UTF-8 TextDecoder

Partial, opt-in and release pending. Build with HL_ENABLE_TEXT_DECODER=1.
HL_ENABLE_TEXT_ENCODER is independent. No extra capability or dependency.
The JavaScript global and managed declarations follow the JS build.
Lua applications use require("hull.encoding").utf8.new_decoder({fatal=true,
ignore_bom=false}) and reader:decode(bytes, {stream=true}). Calling
reader:decode() flushes. Malformed fatal input returns nil, "invalid_utf8".
The existing strict helpers retain their contracts.

Reviewed against [Encoding](https://github.com/whatwg/encoding/tree/2e7ee1f8bbbb92f5d35a932e72fb01f8e1bc84ca)
and [Web IDL](https://github.com/whatwg/webidl/tree/beb2ef47be490cdb95dc03de7db31173cdc746e5).
Only the six UTF-8 labels are accepted. Other encodings throw RangeError.
Only fixed private buffers and views are supported. Shared and resizable
stores throw TypeError. Detached sources contribute zero bytes.
There is no TextDecoderStream or browser or worker environment.

## Ownership and limits

The bootstrap captures intrinsic getters before lockdown. Conversion runs
before reading the current private state and final view range. Nested option
access can advance the stream or transfer the source. QuickJS roots arguments
through the call. Each backing pointer is borrowed only for the checked copy,
with no callbacks or allocations during the borrow. Lua strings are immutable
and rooted on the stack. The combined prefix and input are capped at 16 MiB.
Work is charged before staging at one unit plus one per combined byte,
covering snapshot, scan, worst-case replacement and serialization. Scratch
takes 4n+1 bytes. Validated output occupies at most 3n UTF-8 bytes and n
UTF-16 units. Engine heap limits can refuse smaller requests.

Only a successful streaming call can retain up to three copied bytes and a
BOM decision. A fatal error discards input and resets both, including when
streaming. No partial result is returned. Allocation and budget errors before
commit leave the previous state intact. The JS tuple is private and native
scratch is freed on both outcomes. Lua staging uses GC-owned userdata so
allocation exceptions unwind without an external resource. Dropping a reader
needs no flush or native finalizer. Engine GC, allocation APIs, JS private
fields, exception delivery and Lua stack rooting remain trusted.

## Reproduction and limits

Run make -f Makefile -f tests/web_platform/tests.mk web-qualification
with WPT_ROOT set to a cache and WPT_FETCH=1 to populate it. Use both feature
flags for the combined run. The original 198 shell tests retain their lock.
The seven round trips and tail checks collectively gain seven passes, and
the UTF-8 constructor gains one. The other 38 decoder labels are unsupported.
55 shared-storage cases and one MessageChannel case remain blocked.
The separate decoder.json inventory pins ten files at the same WPT revision.
Of 421 shell tests 64 pass, seven are blocked on shared storage and 350
require unsupported encodings, including mixed tests whose UTF-8 portions
cannot earn separate credit. No Window or Worker variant is claimed.
Local controls never add upstream credit.

Run cbmc tests/web_platform/decoder_cbmc.c -Iinclude --unwind 6
--unwinding-assertions --unsigned-overflow-check. The production core sees
zero through four arbitrary bytes and arbitrary flags. The checks cover
access bounds, expansion, pending length, flush, reset, BOM and an invalid
continuation example. Use -DCHECK_REACHABILITY --cover cover instead of
unwinding assertions for the five witnesses. This is no induction over
arbitrary streams. CRust checks only a trusted projection of the retained
source and owned snapshot during copy. It does not model either GC.

After a native build run python3 tests/web_platform/codec_cost.py --decoder
with optional --sanitize. The probe instruments QuickJS and the binding,
counts explicit memory operations and tests each first-call allocation
and charge refusal under forced GC. QuickJS can keep the original string
allocation when a final shrink fails. The probe checks every output byte
in that case. Timings are local measurements with instrumentation.
