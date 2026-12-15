# WAMR out-of-tree patches + test-toolchain pins

Hull vendors WAMR as a git submodule (`vendor/wamr`) pinned to a fixed commit. Any
Hull-specific change to WAMR is carried as a **numbered out-of-tree patch** applied
into an isolated staged build tree (`build/wamr-staged/`) - the submodule checkout
is NEVER left dirty and is NEVER silently mutated. A deterministic
verify-base + dry-run step gates the build so a WAMR upgrade that makes a patch
stale fails loudly.

**Pinned WAMR base commit:** `c3a78cd159e59c86ac4543308bd676ff78d30a93`
(WAMR-2.4.1-218-gc3a78cd1). Every patch below is expressed against this base; the
apply step refuses to run if `vendor/wamr` is not at this commit.

## Test-toolchain bootstrap pin - WASI-SDK 25.0

**Trust basis: this is a repository-maintainer trust decision, NOT verification
against an upstream-published checksum.** WASI-SDK's GitHub release publishes no
`SHA256SUMS`/per-asset digest, and the pinned WAMR revision's own
`.github/actions/install-wasi-sdk-wabt` downloads WASI-SDK without verifying a
checksum. WASI-SDK's documented install method is "download the versioned GitHub
release artifact for your platform" (https://github.com/WebAssembly/wasi-sdk).
We therefore bootstrap-pin the artifact: download it ONCE over TLS from the exact
official release URL, record its identifying metadata + our computed SHA-256 here,
and require every later local/CI fetch to match this SHA-256 exactly. The pin is
never silently refreshed if the upstream asset changes - a mismatch is a hard
failure to be investigated by a maintainer.

This toolchain is **test-only**: it builds the `.wasm`/`.aot` fixtures for WAMR's
upstream unit-test suites. It is not part of Hull's shipped build.

| field | value |
|-------|-------|
| release tag | `wasi-sdk-25` |
| asset name | `wasi-sdk-25.0-arm64-macos.tar.gz` |
| platform | arm64 macOS (this host) |
| GitHub asset id | `212790089` |
| size (bytes) | `104133504` |
| asset updated_at | `2024-12-12T02:52:00Z` |
| official URL | `https://github.com/WebAssembly/wasi-sdk/releases/download/wasi-sdk-25/wasi-sdk-25.0-arm64-macos.tar.gz` |
| **SHA-256 (maintainer bootstrap pin)** | `e1e529ea226b1db0b430327809deae9246b580fa3cae32d31c82dfe770233587` |
| bundled clang | `19.1.5-wasi-sdk` (target `wasm32-unknown-wasi`) |
| cache location | `$HOME/.hull/toolcache/wasi-sdk-25.0-arm64-macos` |

Linux/x86_64 CI would pin `wasi-sdk-25.0-x86_64-linux.tar.gz` separately (its own
asset id + SHA-256) the first time it is provisioned, following the same process.

## Test-toolchain bootstrap pin - LLVM 18.1.8 (for wamrc / AOT fixtures)

Same maintainer-trust bootstrap-pin model as WASI-SDK (no upstream digest is
published by the LLVM release; we download once over TLS and pin our computed
SHA-256, never silently refreshed). **Required because** the pinned WAMR revision
compiles its AOT compiler (`wamrc`) against LLVM **18.1.8**
(`build-scripts/build_llvm.py` -> `llvmorg-18.1.8`); the host's default Homebrew
LLVM 22 removed the `PGOOptions` API `aot_llvm_extra.cpp` uses and cannot build
wamrc. wamrc is needed to produce the `.aot` fixtures for the upstream unit-test
baseline AND to validate the read-only patch's AOT enforcement site.

**Strictly a Phase 0 TEST/BUILD tool.** It is isolated under
`$HOME/.hull/toolcache`, is not installed globally, does not touch `/opt` or the
user's default compiler, and is passed to the WAMR/wamrc build ONLY via explicit
`LLVM_DIR` (and `PATH` where needed). It **must not** enter Hull's runtime
dependency graph or shipped SBOM - Hull's runtime links no LLVM; wamrc is an
optional side-loaded AOT tool.

| field | value |
|-------|-------|
| release tag | `llvmorg-18.1.8` |
| asset name | `clang+llvm-18.1.8-arm64-apple-macos11.tar.xz` |
| platform | arm64 macOS (this host) |
| GitHub asset id | `188772339` |
| size (bytes) | `838639376` |
| asset updated_at | `2024-08-28T04:35:04Z` |
| official URL | `https://github.com/llvm/llvm-project/releases/download/llvmorg-18.1.8/clang+llvm-18.1.8-arm64-apple-macos11.tar.xz` |
| **SHA-256 (maintainer bootstrap pin)** | `4573b7f25f46d2a9c8882993f091c52f416c83271db6f5b213c93f0bd0346a10` |
| `clang --version` | `clang version 18.1.8` |
| `llvm-config --version` | `18.1.8` |
| cache location | `$HOME/.hull/toolcache/clang+llvm-18.1.8-arm64-apple-macos11` |
| `LLVM_DIR` (wamrc build) | `<cache>/lib/cmake/llvm` |

Linux/x86_64 CI would pin `clang+llvm-18.1.8-x86_64-linux-gnu-ubuntu-*.tar.xz`
separately (own asset id + SHA-256) by the same process.

WABT: only provisioned if the baseline configuration or the selected upstream
tests actually require `wat2wasm` (the shared-heap fixtures are C, so likely not).
If required, `wabt-1.0.37` is pinned by the same documented bootstrap process.

## Test-toolchain pin - WABT 1.0.37 (for the memory.init fixture)

`memory.init` needs a passive data segment, which C-to-wasm (WASI-SDK clang)
cannot express, so the read-only matrix fixture is authored as a checked-in
`.wat` (`tests/unit/shared-heap/wasm-apps/test_readonly.wat`) and assembled by
`wat2wasm`. WABT is provisioned by the same isolated, pinned model, **but unlike
WASI-SDK / LLVM it is verified against an upstream-published checksum**: the
WABT release publishes a per-asset `.sha256`, which we downloaded and matched
exactly (not merely a maintainer bootstrap pin).

| field | value |
|-------|-------|
| release tag | `1.0.37` |
| asset name | `wabt-1.0.37-macos-14.tar.gz` |
| platform | arm64 macOS (this host) |
| GitHub asset id | `234231869` |
| size (bytes) | `3779425` |
| asset updated_at | `2025-03-03T17:32:51Z` |
| official URL | `https://github.com/WebAssembly/wabt/releases/download/1.0.37/wabt-1.0.37-macos-14.tar.gz` |
| **SHA-256** | `a996907cbdf1bdcd56d66d382dd1b031450bb7326bbfd0f43a04486b620bed1c` |
| checksum basis | **matches upstream-published** `wabt-1.0.37-macos-14.tar.gz.sha256` (asset id `234231873`) |
| `wat2wasm --version` | `1.0.36 (git~1.0.37)` |
| cache location | `$HOME/.hull/toolcache/wabt-1.0.37` |

Strictly a **test tool**: it assembles one test fixture and never enters Hull's
runtime graph or SBOM. The fixture is regenerated deterministically by CMake
only when a pinned `-DWAT2WASM_BIN=<path>` is supplied (no `find_program()`
fallback, so the build never depends on an ambient `wat2wasm`); otherwise the
committed `test_readonly.wasm` is used as-is. Regenerate manually with:

```
$HOME/.hull/toolcache/wabt-1.0.37/bin/wat2wasm \
  tests/unit/shared-heap/wasm-apps/test_readonly.wat -o test_readonly.wasm
```

## Interpreter enforcement checkpoint (patch 0002, site 1) - COMPLETE

Read-only store enforcement is wired for every store family via a store-only
`CHECK_SHARED_HEAP_STORE_OVERFLOW` (loads keep the read path untouched):

- scalar i32/i64 + narrow, and every SIMD `v128.store` / `storeN_lane`, route
  through `CHECK_MEMORY_OVERFLOW_STORE` (defined in BOTH the SW and HW
  bound-check macro branches);
- `memory.init` / `memory.copy`(dst) / `memory.fill` route through
  `CHECK_BULK_MEMORY_OVERFLOW_STORE` on the SW branch AND through an inline
  read-only dest trap on the HW branch (the bulk ops don't use the macro there);
  `memory.copy` **source** is left a plain read (read-only source permitted);
- the read-only trap is gated on non-zero length, so a zero-length bulk op
  writes nothing and does not trap on permission alone (WASM bounds semantics),
  while an invalid zero-length address still traps via the normal bounds check.

**Validated in BOTH bound-check configurations, identical matrix:**

| config | build | shared_heap_test | full suite |
|--------|-------|-----------------:|-----------:|
| HW bound check (WAMR default) | `build/wamr-ut/all` | 33 / 0 | 103 / 0 |
| SW bound check (Hull ships `WAMR_DISABLE_HW_BOUND_CHECK`) | `build/wamr-ut-sw` | 33 / 0 | 103 / 0 |

The 11 new `shared_heap_test` cases cover: Detail-2 reject; all 9 scalar store
families trap; all 5 SIMD store/lane families trap; explicit load-only returns
the correct value; `memory.copy` read-only-source-OK vs read-only-dest-trap;
`memory.fill` + `memory.init` dest trap; zero-length no-trap-on-valid +
trap-on-invalid; boundary-straddle + uint32-overflow fail closed with backing
bytes unchanged; a successful invocation after every trap class; and a writable
equivalent for every operation class. SIMD is enabled in the shared-heap test
build (`WAMR_BUILD_SIMD 1`, matching Hull) so the v128 families are reachable.

The baseline suites are unchanged (aot 57, memory64 12, interpreter 1); the
shared-heap suite grew 22 -> 33, so the total is 92 -> 103, still 0 failures.

## AOT increment 1 (site 2 groundwork) -- versioned and lockstep

The AOT read-only plumbing is NOT a behaviorally-inert metadata add: inserting
`shared_heap_read_only` into `AOTModuleInstanceExtra` shifts `common` and every
later field, which is a **versioned ABI break**. It is handled as one:

- **Deterministic field offset.** `read_only` is placed immediately after
  `shared_heap` (offset **40**), BEFORE `common`. `common` carries
  conditionally-compiled fields whose size differs between the wamrc build and
  the runtime build; a position after it made wamrc and the runtime disagree on
  `read_only`'s offset (wamrc read 220, the runtime had it elsewhere) and the
  mismatched entry-load faulted the chain path into a spurious OOB. Offset 40 is
  stable because all preceding fields are unconditional.
- **ABI audit.** The AOT codegen reads AOTModuleInstanceExtra by `offsetof`
  only (no literal offsets), and audited to touch **no field past `read_only`**
  (only `base_addr_adj`/`start_off`/`end_off`/`shared_heap`/`read_only`, all
  <= 40). So the `common` shift changes no generated offset -- it is purely a
  versioned layout change. `aot_runtime.c` (compiled into BOTH wamrc and the
  runtime) now static-asserts `offsetof(read_only)==40` AND
  `offsetof(common)==48`, plus the pre-existing 0/8/16/24/32 asserts.
- **Version bump landed atomically.** `AOT_CURRENT_VERSION` 6 -> 7 (`core/config.h`)
  is part of the SAME change as the layout shift. wamrc stamps version 7; the
  runtime's `aot_compatible_version` accepts only 7. A version-6 artifact (old
  layout) is refused before any code runs, and a version-7 artifact is refused
  by an unpatched (version-6) runtime. Proven by
  `test_aot_version7_enforced_version6_rejected` (loads v7, patches the version
  field to 6 in-buffer, asserts the load is rejected with a version error).
- **Matched-heap permission.** The chain helper
  `wasm_runtime_check_and_update_last_used_shared_heap` gained a `read_only`
  out-param and writes the MATCHED heap's `read_only` into the func-context cache
  together with `base_addr_adj`/`start_off`/`end_off`, so the permission always
  belongs to the heap that formed the address (never a stale value from another
  attached span). The enforcement (site-2) reads this cache in the
  `app_addr_in_cache_shared_heap` convergence block, reached by both the direct
  cache-hit and the chain-hit, before native-address formation.

**Deterministic fixture generation.** Ad-hoc looped `wamrc` invocations silently
produced stale/mismatched `.aot` (a wamrc drifted from the runtime with nothing
rejecting it). Replaced by `tests/unit/shared-heap/gen_readonly_fixtures.sh`:
explicit input/output paths, checked exit status per call, rejects missing /
zero-length / wrong-magic / wrong-version / duplicate-output artifacts, and
records sha256 + AOT version per file into `fixtures.manifest`. Wired into CMake
(`-DWAMRC_BIN=<path>` -> `gen_ro_aot_fixtures` target); identical locally and in
CI. Full version-7 baseline (regenerated through the script): shared_heap 34,
aot 57, memory64 12, interpreter 1 = **104 / 0**.

## AOT increment 2 (site 2 enforcement) -- COMPLETE, both bound-check configs

The read-only store trap is emitted in the AOT codegen:

- **`is_store` threaded** through `aot_check_memory_overflow` ->
  `aot_check_shared_heap_memory_overflow` and the bulk equivalent
  (`check_bulk_memory_overflow` -> `aot_check_bulk_memory_shared_heap_memory_overflow`).
  Loads pass `false` (byte-identical to the pre-enforcement baseline); the store
  opcodes pass `true`: scalar `i32/i64.store`+narrow, `f32/f64.store`, SIMD
  `v128.store`/`store_lane` (simd_load_store.c), bulk `memory.copy`(dest only,
  source stays a load) / `memory.fill`, and the stringref encodes. Atomics
  (SHARED_MEMORY, compiled out in Hull; a read-only heap is never an atomic
  target) are threaded for signature-correctness only.
- **Permission branch dominates address formation.** `build_shared_heap_store_ro_trap`
  is emitted inside `app_addr_in_cache_shared_heap` -- the convergence block both
  the direct cache-hit and the chain-hit reach -- BEFORE
  `build_get_maddr_in_cache_shared_heap`. IR (verified by `opt -passes=verify`):
  `shared_heap_ro = load i8` -> `is_readonly = icmp ne` ->
  `br %is_readonly, got_exception, shared_heap_store_ok`, and
  `maddr_cache_shared_heap` forms only inside `shared_heap_store_ok`. The maddr
  phi incoming is the current block (the store-permitted block), not the
  cache block. Ordinary linear-memory stores are untouched (the trap is only in
  the shared-heap branch).
- **Matched-heap permission.** Because the chain helper wrote the matched heap's
  `read_only` into the cache together with `base_addr_adj`, and the trap reads
  that cache in the same block that forms the address from `base_addr_adj`, the
  permission always belongs to the heap that forms the address. Proven for BOTH
  cache directions by the alternating-heaps test (writable-cached -> read-only
  store traps; read-only-cached -> writable store succeeds), AOT and interp.
- **Bulk zero-length** is gated: `build_shared_heap_store_ro_trap` AND-s the
  read-only condition with `len_nonzero` for bulk ops, so a zero-length op does
  not trap on permission alone.
- **`memory.init`** is a runtime call (`aot_memory_init`), not codegen, so its
  write-path trap lives in `aot_runtime.c`: after `wasm_runtime_validate_app_addr`
  (which serves reads), a new chain-aware `wasm_runtime_shared_heap_is_readonly`
  (zero-length-gated) traps a read-only destination.

**Full Phase 0 evidence, both bound-check configurations** (regenerated v7
fixtures via `gen_readonly_fixtures.sh`):

| suite | HW bound check | SW bound check (Hull ships) |
|---|---:|---:|
| shared_heap_test | 40 / 0 | 40 / 0 |
| aot_test | 57 / 0 | 57 / 0 |
| memory64_test | 12 / 0 | 12 / 0 |
| interpreter_test | 1 / 0 | 1 / 0 |
| **total** | **110 / 0** | **110 / 0** |

The AOT matrix (`test_readonly.aot`, version 7) covers all store families trap,
loads return correct values, `memory.copy` read-only-source-OK / dest-trap,
`memory.fill`/`memory.init` dest-trap, zero-length no-trap, boundary/overflow
fail-closed with backing unchanged, writable-heap all-classes, and
recover-after-trap -- identical to the interpreter matrix, plus the
alternating-heaps stale-cache test in both directions. LLVM verification passes
on representative scalar/SIMD/copy/fill modules; `memory.init` is exercised by
the runtime test.

## Unpatched upstream baseline (Phase 0, before any permission change)

Established on the staged tree carrying ONLY the test-harness path-portability
change (patch 0001), read-only permission patch (0002) ABSENT. Confirmed the
staged tree differs from pinned WAMR (`c3a78cd1`) by **only** the 3 portability
CMakeLists (`tests/unit/{custom-section,running-modes,shared-heap}/CMakeLists.txt`).

- **Host/tools:** arm64 macOS (Darwin 25.3.0), cmake 3.29.0, gtest via
  FetchContent, WASI-SDK 25.0 (clang 19.1.5), LLVM 18.1.8 -> wamrc 2.4.3.
- **Config:** top-level `tests/unit` driver, `-DWASI_SDK_DIR=<cache>`,
  `-DLLVM_DIR=<llvm-18.1.8>/lib/cmake/llvm`, `-DCMAKE_BUILD_TYPE=Release`,
  platform darwin, `WAMR_BUILD_TARGET=AARCH64`. Fixtures: `.wasm` via WASI-SDK
  clang, `.aot` via wamrc `--enable-shared-heap|--enable-shared-chain`.

| suite (unit target) | required-set role | tests | failures | machine output |
|---|---|------:|---------:|---|
| `shared_heap_test` | shared heap (interp + AOT); includes bulk-memory-into-heap cases | 22 | 0 | `wamr-baseline-c3a78cd1/shared_heap.json` |
| `memory64_test` | Memory64 (interp + AOT) | 12 | 0 | `…/memory64_test.json` |
| `interpreter_test` | interpreter | 1 | 0 | `…/interpreter_test.json` |
| `aot_test` | AOT (embeds the LLVM-18.1.8 AOT compiler) | 57 | 0 | `…/aot_test.json` |
| **total** | | **92** | **0** | (durable: `$HOME/.hull/toolcache/wamr-baseline-c3a78cd1/`) |

- **bulk memory:** no dedicated upstream unit dir; covered by the shared-heap
  suite's `*_chain_rmw_bulk_memory*` cases (green above).
- **SIMD:** no dedicated upstream unit suite exists. The read-only patch (0002)
  touches the `v128.store*` write path, so patch 0002 MUST add its own SIMD
  store-into-RO-heap trap coverage (Hull-tree C-API test + a WAMR-unit `TEST_F`),
  since there is no upstream SIMD suite to regress against.

Both gates to proceed to patch 0002 are met: every required baseline suite is
GREEN, and the staged-tree diff is portability-only.

## Carriage + apply/verify tooling

`scripts/wamr_apply_patches.sh` applies 0001+0002 onto a clean checkout of the
pinned base into `build/wamr-patched` (vendor/wamr is never mutated) and is the
deterministic gate: **verify-base** (submodule at the pinned commit, not dirty),
**stale-patch** (each patch's sha-256 matches the recorded pin), **offset**
(`git apply --check` exact-context), **tamper** (`--reverse --check`), and
**unexpected-source** (the changed/new file SET must equal exactly what the
patches declare -- else fail). `make wamr-patch` produces the tree; `make
wamr-patch-check` is the `--dry-run` CI gate (wired into `.github/workflows/ci.yml`,
fails on stale/offset/unexpected-source).

**A stock `make` builds against the patched tree automatically.** `WAMR_DIR`
defaults to `build/wamr-patched` (an `?=` default), and the apply is a stamped,
locked prerequisite of `$(BUILDDIR)` (see `mk/vendor/wamr.mk`), so the first
compile stages + patches the tree before any Hull source that includes the
patched WAMR headers is built. Nothing is dormant behind an override; a clean
`make` and every CI build compile the enforced runtime. The apply is skipped for
read-only goals (`make help`, `make clean`, the registry checks) because none of
them pull `$(BUILDDIR)`, and concurrent/parallel applies serialise on an atomic
`mkdir` lock.

### `WAMR_DIR=vendor/wamr` is a development escape hatch only

Overriding `WAMR_DIR=vendor/wamr` compiles the pristine, UNPATCHED submodule.
This is supported ONLY for development (e.g. bisecting an upstream regression
against the pristine tree). It is safe in Phase 0 because a shared heap with no
read-only span is memory-safe on the unpatched runtime -- the patches add an
*enforcement* path that nothing yet depends on for safety.

**A future mapped-spans layer MUST refuse to build against an unpatched
runtime.** Once read-only zero-copy spans exist, the write-trap enforcement is a
safety invariant, not an optimisation: on `WAMR_DIR=vendor/wamr` a read-only
span would be silently *writable*, a security regression. When that layer lands
it must hard-error out of the build when a spans-enabled target is requested
against `vendor/wamr` (gate it in the `else` branch of the `WAMR_DIR` ifeq in
`mk/vendor/wamr.mk`).

## Hull validation against the staged patched tree (Phase 0 gate)

| check | result |
|---|---|
| clean `make` (arm64 macOS) against `build/wamr-patched` | PASS (exit 0) |
| compute unit suites (`test_wasm`, `test_wasm_buffer`) | 58/58, 12/12 |
| compute e2e (`e2e-compute`: interp + AOT + shared segments + `app.main`) | 20/20 |
| ASan/UBSan compute suites | 58/58, 12/12, no ASan/UBSan report |
| version-7 AOT end to end through Hull's wamrc -> runtime (AOT cache regen) | PASS (20/20 incl. AOT) |
| pure-compute + DB-off flavor (`HL_ENABLE_HTTP=0 HL_ENABLE_DB=0`) | PASS (exit 0) |
| `vendor/wamr` pristine at pinned base after all work | 0 dirty files |
| final staged audit (`build/wamr-patched` == pinned + 0001 + 0002) | PASS (reverse-check + 22-file set) |

Host survival after a trap is proven at the WAMR layer (the recover-after-trap /
alternating-heaps unit cases, 110/110 both bound-check configs) and at the Hull
layer (the gas-exhaustion + compute suites run to completion). Static analysis
of the vendored WAMR change is by clean `-Wall` compilation of the AOT compiler +
LLVM `opt -passes=verify`; Hull's own scan-build/cppcheck targets `src/` (not
vendored code) and is unaffected. MSan is Linux/clang-only (not runnable on this
macOS host); Cosmopolitan and the Linux ASan/MSan legs run in CI. Feature
composition (`--with=`) does not touch the compute/WAMR path.

## Patch 0002 compatibility hardening (three ABI/lockstep details)

Before wiring the enforcement sites, three compatibility hazards a new
permission field introduces were closed:

**1. Every `SharedHeapInitArgs` construction site zero-initializes.** A struct
field appended to a public init-args type is garbage at any caller that
partially initializes a stack instance. Audited every construction site in the
staged WAMR tree AND Hull's source:

| site | init form | `read_only` value |
|---|---|---|
| `tests/unit/shared-heap/shared_heap_test.cc` (21 sites) | `SharedHeapInitArgs args = {};` | 0 (writable) |
| `samples/shared-heap/src/{main,shared_heap_chain}.c` | `memset(&heap_init_args, 0, sizeof(...))` | 0 (writable) |
| Hull `src/hull/cap/wasm_data.c:415` | `memset(&heap_args, 0, sizeof(heap_args))` | 0 (writable) |

All sites zero/`{}`-initialize, so `read_only` defaults **false** (writable)
everywhere -- no existing caller changes behavior. Coverage: the existing
`shared_heap_test` rmw cases create writable heaps via `= {}` and store into
them; they would fail if zero-init yielded `read_only=true`, so they are the
regression guard for the default.

**2. `read_only=true` on a non-preallocated (runtime-owned) heap is rejected,
not silently ignored.** `read_only` is only coherent for a caller-owned
`pre_allocated_addr` buffer (a file-backed PROT_READ mapping); the
runtime-managed malloc heap must stay writable. `wasm_runtime_create_shared_heap`
now fails closed (`LOG_WARNING` + `NULL`) when `read_only && !pre_allocated_addr`,
so an incoherent request is a hard configuration error rather than a permission
that is dropped on the floor.

**3. Patched wamrc and runtime stay lockstep; incompatible AOT artifacts are
rejected.** Two independent mechanisms:

- *Hull build identity (cache invalidation).* Hull's compute-AOT cache key
  already folds in `wamrc_version = "wamrc-sha256=" .. sha256(wamrc contents)`
  (`stdlib/cli/lua/hull/aot_cache.lua`). The patched wamrc is a different binary
  (different bytes) than an unpatched one, so its sha256 differs, so the cache
  key differs: the cache can never serve an artifact built by one across a build
  using the other. This is content-hash-of-the-compiler, the strongest possible
  identity -- no change needed, documented here as the invalidation guarantee.
- *WAMR loader version (hard rejection).* The AOT enforcement codegen (the
  aot_emit_memory.c site) emits a load of `shared_heap_read_only` at its struct
  offset; an `.aot` carrying that codegen must NOT load against an unpatched
  runtime that lacks the field. `AOT_CURRENT_VERSION` (`core/config.h`, currently
  `6`, checked by `aot_compatible_version` in `aot_loader.c`) is bumped to `7`
  **in the same hunk that adds the codegen**, so a patched-wamrc `.aot` (version
  7) is rejected with a version mismatch by any unpatched runtime (which expects
  6), and vice versa. Safe for Hull because Hull always builds wamrc + runtime
  from the same staged tree, and regenerates `.aot` through the wamrc-sha-keyed
  cache. The version bump is coupled to the AOT-visible codegen and to the
  layout change together (see below), so the two never diverge.

**Accurate ABI statement.** `AOTModuleInstanceExtra.read_only` is NOT merely
appended. It is INSERTED at **deterministic offset 40**, immediately after
`shared_heap` (offset 32) and **before `common`** -- so it SHIFTS `common` and
every field after it. This placement is required for correctness: a struct-END
placement lands *after* `common`, whose size differs between the wamrc build and
the runtime build (conditionally-compiled members), which made wamrc and the
runtime disagree on the field's offset (wamrc read 220, the runtime had it
elsewhere) and faulted the AOT chain path into a spurious trap. Offset 40 is
stable because every preceding field is unconditional. The shift is a genuine
ABI break, made safe by the atomic `AOT_CURRENT_VERSION` 6->7 bump (version-7
lockstep, proven v6 rejection) and by static assertions compiled into BOTH the
wamrc and runtime configs: the preserved fixed-prefix asserts
(`stack_sizes==0`, `shared_heap_base_addr_adj==8`, `shared_heap_start_off==16`,
`shared_heap_end_off==24`, `shared_heap==32`) plus
`offsetof(shared_heap_read_only)==40` and `offsetof(common)==48` (the shifted
position). The audited AOT codegen reads no field past `read_only`, so the shift
changes no generated offset -- it is a pure versioned layout change.

## Patch series (against the pinned base)

Extracted into `patches/wamr/`. Base commit
`c3a78cd159e59c86ac4543308bd676ff78d30a93`. Applying 0001 then 0002 then 0003 to
a fresh checkout of the base yields a tree byte-identical to the validated staged
source (proven by `scripts/wamr_apply_patches.sh` reverse-check + changed-file-set
audit). Deterministic apply/verify + CI dry-run live in that script.

| # | file | bytes | purpose | patch sha-256 |
|---|------|------:|---------|---------------|
| 0001 | `0001-tests-unit-wasi-sdk-dir-overridable.patch` | 1528 | TEST-HARNESS ONLY: wrap the hard-coded `set(WASI_SDK_DIR "/opt/wasi-sdk")` in `tests/unit/{custom-section,running-modes,shared-heap}/CMakeLists.txt` with `if(NOT WASI_SDK_DIR)` so a cached/env `WASI_SDK_DIR` overrides it. No test source/fixture/flag/assertion change. | `423beeae0e94454381ce0d805e9985c5cd94e14e511981c629af186676411698` |
| 0002 | `0002-shared-heap-readonly-permission.patch` | 81832 | Read-only shared-heap permission: metadata (`SharedHeapInitArgs.read_only`, `WASMSharedHeap.read_only`, interp/AOT extra caches), AOT ABI versioning (`AOT_CURRENT_VERSION` 6->7 + deterministic offset 40 + asserts), interpreter enforcement (`wasm_interp_fast.c`), AOT enforcement (`aot_emit_memory.{c,h}`, `aot_llvm.{c,h}`, `simd/simd_load_store.c`, `aot_emit_stringref.c`, `aot_runtime.c` memory.init), the deterministic fixture generator, the `test_readonly.wat` fixture source, and the full trap/matrix tests. | `310706eb6a36ae33756c85997b6599b4855d279e350ba7dae7c5b0353a6c8177` |
| 0003 | `0003-shared-heap-destroy.patch` | 10293 | Per-heap shared-heap destruction (design: `docs/wamr_shared_heap_destroy_design.md`). Adds `wasm_runtime_destroy_shared_heap` (fail-closed: identity-search before deref, then detached + unchained + pre-allocated under `shared_heap_list_lock`, unlink+free in one critical section), the MANDATORY registration check in `attach_shared_heap_internal` (membership confirmed before any deref/mutation; the former inner `attached_count++` lock is subsumed into the single top-level critical section), the one-line `read_only` reset in `detach_shared_heap_internal`, and a TEST-ONLY `wasm_runtime_shared_heap_count` list-length probe. Two files: `core/iwasm/common/wasm_memory.c`, `core/iwasm/include/wasm_export.h`. Orthogonal to 0002's interp/AOT store-gate sites. | `e8f3362cfef0dccc975c3e687390429f06a0d0c63d73f3959be7a5c36f1f1d2c` |
| 0004 | `0004-shared-heap-guarded-subrange.patch` | 12856 | Guarded-subrange read-only spans (Design B; design: `docs/wamr_shared_heap_guarded_subrange_design.md`). Adds a per-heap valid sub-window (`WASMSharedHeap.valid_offset`/`valid_size`, `SharedHeapInitArgs.valid_offset`/`valid_size`) so a pre-allocated heap exposes only `[valid_offset, valid_offset+valid_size)` inside the reserved `[0, size)` region; native base = `map_base`, reserved size = `map_len`, so the reserved range always sits inside the mmap (a missed guard is an in-mapping over-read, never SIGBUS). Placement/overlap keep the reserved `size` (`start_off`, chaining); only the access bound moves: `update_last_used_shared_heap` derives the cached lower bound `start_off+valid_offset` and upper bound `+valid_size-1` (interp + AOT read them as runtime fields, so NO emitted-code change and NO AOT version bump), plus the `is_app_addr`/`is_native_addr` chain-walk valid sub-window and the reset memset. `valid_size==0` => full heap (back-compat; runtime-managed forced full). `create` rejects nonzero-offset-with-full-size, `valid_offset+valid_size>size`, overflow, and a sub-window on a non-pre-allocated heap. Three files: `core/iwasm/interpreter/wasm_runtime.h`, `core/iwasm/include/wasm_export.h`, `core/iwasm/common/wasm_memory.c`. | `e5bf6e04b89d878745198421ad9cbf94ac567edf07297887354b35d98b7f4dbd` |
| 0005 | `0005-memory64-public-accessor.patch` | 2053 | Public read of the internal `is_memory64` flag (`wasm_runtime_memory_is_memory64`), so `cap/wasm.c` detects Memory64 without a WAMR-internal header. `core/iwasm/common/wasm_memory.c`, `core/iwasm/include/wasm_export.h`. | `b7d211638ebb9fc44602819134111709fe88c0f89a2533aac776ce0b002f9924` |
| 0006 | `0006-quick-aot-signature-msan-unpoison.patch` | ~1.7K | **MSan shadow-gap false-positive suppression (NOT a C uninitialized-read defect).** `wasm_native_lookup_quick_aot_entry` builds `char signature[16] = {0}` via indexed writes and `strcmp`s it (through `bsearch`). `= {0}` zero-initializes all 16 bytes → **no UB**. WAMR objects are **intentionally not `-fsanitize=memory`-instrumented** (mk/vendor/wamr.mk; sanitizer instrumentation is an explicit `WAMR_TSAN=1` opt-in with no MSan analog - proven by the actual compile command, not comments), so the MSan-intercepted `strcmp` reads shadow this TU never maintained and reports it uninitialized - a **shadow-gap false positive**. (An explicit terminator AND an `__has_feature`-guarded un-poison were both tried and proved ineffective - the former is redundant, the latter compiles out because `__has_feature(memory_sanitizer)` is false in the uninstrumented WAMR TU.) Fix: pass a build-level `-DHL_MSAN` to WAMR under the msan target (`mk/tests.mk`) and, guarded on `#if defined(HL_MSAN)`, `__msan_unpoison(signature, sizeof(signature))` the complete buffer immediately before `bsearch` (the MSan runtime is linked because Hull TUs are instrumented). Keeps `test_wasm_spans` under MSan; **zero** in normal builds (verified: no `__msan_unpoison` symbol). Two hunks (guarded include + call) + the `mk/tests.mk` define. See "Patch 0006" below. | `a9b72f211084737317d39a5872161db27d799f09a59cd4d1c16acc4bb53379d2` |
| 0007 | `0007-hull-terminate-and-post-instantiate-hook.patch` | ~9K | **Wall-clock termination that lands (audit 5 M2).** Without a thread manager `wasm_runtime_terminate` only sets the instance exception, which nothing reads while a loop runs, and WAMR meters no AOT code - so an AOT `(loop br 0)` ran forever. The fast interpreter now polls the exception every 4096 dispatched instructions (in `CHECK_INSTRUCTION_LIMIT`, read under `exception_lock`); wamrc emits a volatile check of `cur_exception[0]` at every loop header (`aot_compile_check_terminate`, branching to the function's exception return); and `wasm_runtime_set_post_instantiate_hook` brackets the start / `__post_instantiate` / `__wasm_call_ctors` functions an instantiation runs, so an embedder can bind a watchdog to the not-yet-returned instance; and wamrc stamps every AOT file it writes (`HULL_AOT_STAMP` in the target-info `reserved` field) so the runtime and `hull build` can refuse AOT code from an unpatched wamrc (round-6 M2); since audit 31 the stamp (version 2) also records whether memory and native-stack bounds checks were generated, and both are required. Without a thread manager `exception_lock` / `exception_unlock` were no-op macros, so the watchdog's terminate and the executing thread's own exception writes raced on `cur_exception` (TSan); they now serialise on one process-wide mutex made with the runtime env, and `wasm_runtime_copy_exception` (locked) is exported for the embedder's own reads. Hull's watchdog is `cap/wasm_watchdog.c`. See "Patch 0007" below. | `07b7844606d5c32e54f4201b8282ed45e2ce240e867aedf2d72737e614fb4d51` |
| 0008 | `0008-shared-heap-chain-valid-window.patch` | 1836 | **The chain lookup honours the valid sub-window (audit 19).** `wasm_runtime_check_and_update_last_used_shared_heap`, which an AOT module compiled with `--enable-shared-chain` calls to find the heap an address is in, matched each heap's whole reserved region, so it ignored the `[valid_offset, + valid_size)` window 0004 carves for a mapped span and let such code read the page slop around it. It now matches the window, as the single-heap bounds in `wasm_memory.c` do; `base_addr_adj` stays keyed off the reserved start. Hull's own wamrc builds with `--enable-shared-heap` (no chain), and since audit 19 a build embeds AOT from the app tree only under `--trust-prebuilt-aot`, so this closes the last way to it. | `0c8c50854dc31eeb28d0e583974280f06c074c0f574d1ff1065c61e34eded4c1` |
| 0009 | `0009-ems-heap-node-bounds.patch` | 9002 | **The app-heap allocator's corruption checks cover the whole node.** WAMR's `ems` allocator keeps its free-list and tree nodes inside the inserted app heap, which lives in guest linear memory, and its `BH_ENABLE_GC_CORRUPTION_CHECK` checks (`hmu_is_in_heap`) tested only that a node's START address was below the heap end before the host read or wrote the node's fields (or a free chunk up to the size in its header). Hull builds with `WASM_DISABLE_HW_BOUND_CHECK=1` (no guard region), and a 1-initial / 1-max-page module's heap ends exactly where the mapping does. Every check now requires the whole accessed range in `[base, end)` (`hmu_range_in_heap`, overflow-safe; tree / normal nodes by their struct size, a chunk by its recorded size, the previous-chunk footer only past the first 4 bytes); `remove_tree_node` checks a node before reading `p->parent`, and `gc_realloc_vo` checks the old header before reading it. A failed check is heap corruption, handled as before (`is_heap_corrupted`, the call fails). Rated A3 / Medium in audit 44 (a hostile module corrupting its own app-heap metadata made the host read / write past the end of linear memory; A2 too for a planted `.wasm` run in development); regression test `wamr_audit44.ems_node_past_heap_end_is_corruption` (`tests/hull/cap/test_wamr_ems.c`: a free-tree node whose header is in the heap and whose fields cross the heap end, before a PROT_NONE page - the allocation faults with 0009 reverted and reports heap corruption with it). One file: `core/shared/mem-alloc/ems/ems_alloc.c`. | `ed411e1167b3abff5f6e0fb6952d05d978fc3cedae46840aabad8750023737e9` |
| 0010 | `0010-cet-bti-invoke-native.patch` | 3562 | **The assembly invokers carry the CET / BTI markings.** The linker ANDs the GNU property note over every input object, so `invokeNative` - the one hand-written assembly object Hull links - dropped the whole binary's CET (x86-64 IBT + SHSTK) and BTI / PAC (aarch64) note. `invokeNative_em64_simd.s` gets an `endbr64` at its entry and a `.note.gnu.property` declaring `__CET__` when the build asks for it (`-fcf-protection` defines `__CET__`); `invokeNative_aarch64_simd.s` a `bti c` and real return-address signing (`paciasp` at entry, `autiasp` before `ret`: x30 is saved to x20 signed and restored, SP is back to its entry value) plus a note declaring BTI / PAC under `__ARM_FEATURE_BTI_DEFAULT` / `_PAC_DEFAULT` (`-mbranch-protection=standard`). All as `hint` encodings, so older assemblers accept them. Nothing changes without those flags (cosmo, macOS's `invokeNative_osx_universal.s`). Hull assembles the ELF invokers with `-x assembler-with-cpp` (`mk/vendor/wamr.mk`): a plain `.s` is not preprocessed, so its `#if` lines were comments and `__CET__` assembled as an undefined symbol. Two files under `core/iwasm/common/arch/`. | `9600bb195f87c6da6242d3a6ce96138e4773eb786fe84ffac5ea2491f06cc8a6` |

The three patches are kept SEPARATE so the test-harness portability change (0001),
the read-only enforcement (0002), and the lifecycle/reclamation change (0003) are
independently reviewable. Generated `.wasm`/`.aot` fixtures are NOT in the patches
(they are produced deterministically at build time from `test_readonly.wat` by
pinned WABT + wamrc via the CMake wiring / `gen_readonly_fixtures.sh`).

**Patch 0003 test coverage.** The #307 unit/race/fail-closed matrix is exercised
by a Hull-tree C-API test, `tests/hull/cap/test_wasm_shared_heap_destroy.c`,
rather than the WAMR cmake unit harness: it runs directly under Hull's normal /
ASan+UBSan / MSan / TSan builds (the cmake harness would need a separate
sanitizer-instrumented build plus the WASI-SDK fixture toolchain), covering
no-list-growth (via the count probe), the fail-closed matrix, chained head/body
rejection + destroy-after-unchain, attach-with-a-destroyed-pointer, the detach
`read_only` reset, concurrent create/destroy churn, and a same-pointer
double-destroy race. Adding upstream-style WAMR-unit `TEST_F`s is a follow-up if
0003 is offered upstream.

**Files touched by 0002 (16 WAMR source files + 2 test files + 2 new fixtures):**
`core/config.h`; `core/iwasm/include/wasm_export.h`;
`core/iwasm/interpreter/{wasm_runtime.h, wasm_interp_fast.c}`;
`core/iwasm/common/{wasm_memory.c, wasm_memory.h, wasm_runtime_common.c, wasm_runtime_common.h}`;
`core/iwasm/aot/{aot_runtime.c, aot_runtime.h}`;
`core/iwasm/compilation/{aot_emit_memory.c, aot_emit_memory.h, aot_llvm.c, aot_llvm.h, aot_emit_stringref.c, simd/simd_load_store.c}`;
`tests/unit/shared-heap/{CMakeLists.txt, shared_heap_test.cc}`; new
`tests/unit/shared-heap/gen_readonly_fixtures.sh` and
`tests/unit/shared-heap/wasm-apps/test_readonly.wat`.

## Patch 0006 - quick-AOT signature MSan false-positive un-poison

**Surfaced by** the hull.fs checkpoint-1 resolver work (#397): its MSan job failed
inside vendored WAMR, unrelated to the resolver's logic. Investigated as a real
sanitizer finding (not excluded).

### Not a C uninitialized-read defect
`wasm_native_lookup_quick_aot_entry` (`core/iwasm/common/wasm_native.c`) computes a
function-type signature string:
```c
char signature[16] = { 0 };
...
signature[j++] = '(';
for (params) signature[j++] = 'i'|'I';
signature[j++] = ')';
signature[j++] = (result_count == 0) ? 'v' : ('i'|'I');
key.signature = signature;
bsearch(&key, quick_aot_entries, ..., quick_aot_entry_cmp);  /* -> strcmp */
```
**`char signature[16] = { 0 }` initializes all 16 bytes to zero** (guaranteed by C),
so the string is well-terminated after the indexed writes and there is **no
undefined behavior** - WAMR is not relying on indeterminate storage. A conforming
optimizer may elide physical zeroing only while preserving that observable
initialization.

The mechanism is a **shadow gap, not a program defect**. WAMR objects are
**intentionally not `-fsanitize=memory`-instrumented** - proven by the actual
compile command, not comments: `mk/vendor/wamr.mk` sets `WAMR_CFLAGS :=` to a fixed
`-O2 -w` base and adds a sanitizer only under the explicit `WAMR_TSAN=1` opt-in
(no MSan analog), and `make MSAN=1 -n` on `build/wamr_core/iwasm/common/wasm_native.o`
deterministically shows `-O2 -w` with no `-fsanitize=memory`. Because `wasm_native.c`
is uninstrumented, its stores to `signature` do not update MSan's shadow, so MSan's
`strcmp` interceptor (always active) reads stale/poisoned shadow left on the stack
by previously-executed instrumented code and reports a false positive. It is
layout-sensitive (the shadow is usually clean; the checkpoint-1 change's footprint
makes it poisoned). The bytes read do not affect the comparison, so the read cannot
affect behavior.

### Two prior attempts, and why they failed
1. **Explicit terminator** (`signature[j] = '\0';`): semantically redundant (the
   `= {0}` already initializes the buffer), so it changed nothing; the composed MSan
   validation still failed with the identical frame.
2. **`__has_feature(memory_sanitizer)`-guarded un-poison:** compiled **out** - since
   WAMR is uninstrumented, `__has_feature(memory_sanitizer)` is false inside
   `wasm_native.c` even in an MSan build, so the annotation never reached the object.
   The composed validation again failed identically.

### The change (build-level HL_MSAN un-poison)
The finding is at an **uninstrumented-WAMR / MSan-intercepted-`strcmp` boundary**, so
the guard must reflect the OVERALL build being MSan, not this TU's own instrumentation.
`mk/tests.mk`'s MSan block passes `WAMR_CFLAGS += -DHL_MSAN`; the patch then, guarded
on `#if defined(HL_MSAN)`, un-poisons the complete buffer immediately before the
`bsearch`:
```c
#if defined(HL_MSAN)
    bh_assert(j < sizeof(signature));
    __msan_unpoison(signature, sizeof(signature));
#endif
    key.signature = signature;
```
plus a matching `#if defined(HL_MSAN)`-guarded `#include <sanitizer/msan_interface.h>`
at file scope. The MSan runtime is linked (Hull's own TUs are instrumented), so
`__msan_unpoison` resolves from an uninstrumented TU. This annotates exactly the
known false-positive shadow state on the complete object, keeps `test_wasm_spans` (and
the rest of `wasm_native.c`) under MSan, and is a strict no-op in every non-MSan build.
**Verified deterministically (fixtures, not comments):** `make MSAN=1 -n` shows
`-DHL_MSAN` on the `wasm_native.o` command; a normal build's `wasm_native.o` references
no `__msan_unpoison` symbol. Not a whole-test exclusion.

### Investigation record (checkpoint-1 MSan, WAMR base c3a78cd1 / 2.4.1-218)
- **Read site** `wasm_native.c:1525` `wasm_native_lookup_quick_aot_entry`; **inlined
  into** `load_from_sections` (`wasm_loader.c`), reached from `wasm_runtime_load`
  at `tests/hull/cap/test_wasm_spans.c:120` (module load - BEFORE any Hull-fs code
  runs, so the resolver logic is not on the stack).
- **Stage-2 checklist (all clear):** the module's two func types are `(i32)->()`
  and `(i32)->(i32)`; `WASMFuncType.types[]` is a flexible-array member sized
  `param_count+result_count`, allocated by `loader_malloc` (non-zeroing) and each
  entry written (`wasm_loader.c:1829`/`1847`). The lookup reads only written indices
  (`types[0..param_count]`) - **no over-read, no unwritten `types[]` index, no
  struct-padding read**. The flagged value is NOT in `types[]`; it is the
  `signature` stack buffer's terminator region, which `= {0}` initializes. So the
  checklist finds no genuine uninitialized read - consistent with an
  optimizer/instrumentation false positive.
- **Layout sensitivity:** clean `main` and a control (`main` + a comparably-placed
  dummy cap TU) both PASS MSan; #397 fails. The false positive is exposed by the
  change's binary-layout/heap footprint, not by any resolver logic (which is not on
  the stack). `track_origins=2` reproduced on the #397 config (did NOT mask it) and
  produced the stack origin above.
- **Upstream:** there is no bug to fix upstream (`= {0}` is sufficient in conforming
  C). The `__msan_unpoison` annotation is a Hull-local sanitizer accommodation for a
  toolchain false positive, kept as an out-of-tree patch rather than pushed upstream
  (WAMR does not carry MSan annotations in this path). If a future clang/MSan no
  longer mis-instruments the optimized `strcmp`, this patch can simply be dropped.

Covered by the existing `test_wasm_spans` / `test_wasm` suites under the MSan CI
leg (the false positive manifests there); the change turns that leg green on the
composed resolver branch without reducing coverage.

## Patch 0007 - terminate check + post-instantiate hook (wall-clock bound)

**Why.** Gas (`wasm_runtime_set_instruction_count_limit`) is read only by the
interpreters; WAMR's AOT code is never metered, and the functions an
instantiation runs itself start with no limit at all. Hull bounds every guest
execution by wall-clock time instead (`cap/wasm_watchdog.c`): one thread holds
the armed deadlines and calls `wasm_runtime_terminate()` on the instance of each
one that passes. In this build (`WASM_ENABLE_THREAD_MGR=0`) that call only
writes the instance's `cur_exception`, so on its own it never stopped anything.

**The change.**
- `interpreter/wasm_interp_fast.c`: `CHECK_INSTRUCTION_LIMIT` (run at every
  dispatch) also, every 4096 instructions, reads `module->cur_exception[0]`
  through a `volatile` pointer and jumps to `got_exception` when it is set.
- `compilation/aot_emit_function.c` + `aot_emit_control.c`: a new
  `aot_compile_check_terminate` emits a VOLATILE load of `cur_exception[0]`
  and a branch to the function's exception return, at the header of every
  `loop` (so every iteration passes it). Non-volatile, LICM would hoist it.
  Calls already check the exception after returning, so the trap unwinds every
  frame. One byte load + branch per iteration.
- `common/wasm_runtime_common.{c,h}`, `include/wasm_export.h`,
  `interpreter/wasm_runtime.c`, `aot/aot_runtime.c`:
  `wasm_runtime_set_post_instantiate_hook(hook)`; the hook runs with
  `entering = true` just before `execute_post_instantiate_functions` and
  `false` right after (also on its failure path), on the instantiating thread,
  with the new instance.
- `compilation/aot_emit_aot_file.c` + `aot/aot_runtime.h` (round-6 M2; audit 31): wamrc
  writes `HULL_AOT_STAMP` - `"HULL"` (0x48554C4C) in the high 32 bits, the
  stamp version (2) in the low 16 bits and flag bits above it - into the
  target-info section's `reserved` u64 of every AOT file. Upstream writes 0
  there and its loader reads and ignores the field, so the format and the
  loader are unchanged. Audit 31 added the flags: 0x10000 when the code was
  generated with memory bounds checks (`comp_ctx->enable_bound_check`),
  0x20000 with native-stack bounds checks (`enable_stack_bound_check`) - set
  from what wamrc actually did, not from the command line.

**Consequence.** An `.aot` produced by a wamrc without this patch has no
loop-header check, and nothing in the file used to say so: the watchdog could
stop such code only at its next host call, so a `(loop br 0)` ran forever.
The stamp makes the provenance checkable. `hl_cap_wasm_load` reads it
(`include/hull/cap/wasm_aot_stamp.h`, header-only, unit-tested on hand-made
AOT headers in `test_wasm.c` `aot_stamp_check` /
`unstamped_aot_refused_with_wasm_fallback`) and refuses an `.aot` without the
current stamp - from the VFS or, in development, from disk - falling back to
the module's `.wasm` in the interpreter when there is one (gas and the
watchdog bound it, so the fallback is safe) and failing the load otherwise.
`hull build` (`aot_stamp_status` in `build.lua`) checks every AOT it compiles
or takes from the AOT cache: the first unstamped output means the `wamrc` it
found is not Hull's, so it warns, deletes the output, stops compiling AOT and
ships the `.wasm`; an unstamped file it compiled is never embedded. WAMR
selects the AOT loader by the file's magic, not its name, so the runtime and
`hull build` classify by the bytes: AOT code under a `.wasm` name is held to
the stamp (`unstamped_aot_named_wasm_refused`; the build fails on one), and
`hull build` warns about a committed `*.aot.*` without it (one it embeds under `--trust-prebuilt-aot`; by default it embeds no committed AOT, and the runtime loads no AOT from disk - the stamp says where a file claims to come from, not who made it; audit 19). The AOT cache keys on
the wamrc binary's content, so entries from another wamrc are never hits.
**Bump** `HULL_AOT_STAMP_VERSION` here and `HL_AOT_STAMP_VERSION` in the
header together whenever the code-generation contract changes. The stamp
guards against an UNPATCHED wamrc, not a hostile one (whoever supplies native
code can stamp it); provenance of embedded AOT is the app signature's job.

**Bounds checks (audit 31).** Hull ships SOFTWARE bounds checks.
The runtime is built with `WASM_DISABLE_HW_BOUND_CHECK=1` (`mk/vendor/wamr.mk`;
before audit 31 this was already the effective config, because WAMR's
`platform_internal.h` enables HW checks only under `BUILD_TARGET_X86_64` /
`_AARCH64` and Hull's make passes `BUILD_TARGET="AARCH64"`, a different macro):
linear memory is mapped at its exact size, with no guard region, and the
interpreter checks every access. wamrc's default on a 64-bit target is the
opposite - no software checks, relying on the 8 GiB guard region a HW-bound
runtime reserves - so `hull build`'s AOT (`wamrc --enable-shared-heap` alone)
did unchecked native loads and stores at `mem_base + addr`: a guest could read
and write host memory. Now `hull build` passes `--bounds-checks=1
--stack-bounds-checks=1` (`AOT_WAMRC_FLAGS` in `build.lua`, folded into the AOT
cache key with a contract token, so no older cached entry is reused), the stamp
records both, and the runtime (`hl_aot_stamp_check` -> `HL_AOT_STAMP_NO_BOUNDS`)
and `hull build` refuse AOT without both bits - falling back to the `.wasm`
like an unstamped file; a version-1 stamp (a wamrc from before) is stale.
HW bound checks were deliberately NOT turned on: they install WAMR's own
SIGSEGV / SIGBUS handler (Hull has its own SIGBUS guard for mapped files) and
reserve 8 GiB of address space per instance, which Hull's live-instance
accounting and the compute ceilings do not model. Covered by
`tests/e2e_compute_aot_bounds.sh` (`hull build` of a module that loads / stores
at 1 GiB: AOT loaded, both trap, the server keeps serving) and
`test_wasm.c` `aot_stamp_check` / `aot_without_bounds_checks_refused`.

**Covered by** `tests/hull/cap/test_wasm.c` (`watchdog_stops_unmetered_loop`,
`watchdog_stops_start_function`, `load_refuses_module_whose_start_never_returns`)
on the interpreter, and `wasm_spans.watchdog_stop_survives_span_info_validate`
(a host call that used to erase the terminate); the AOT loop-header path and
the stamp a real wamrc writes need wamrc (CI's wamrc jobs), the stamp parser
and the refusal run on hand-made headers everywhere.
