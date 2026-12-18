# Web platform harness qualification

**Gate held for production.** This qualifies detection and accounting in an adapted script shell for the selected inputs. No API received conformance credit. Use the [authoritative compatibility manifest](compatibility.json) and its [generated matrix](compatibility.md) for API decisions. The [observations](qualification-results.json) retain the common results once with separate platform and binary identifiers. See [independent investigations](investigations.md) for request cancellation, two declaration issues and feature discovery, and the [TextEncoder proposal](text_encoder.md) for the next approval decision.

## Reproduce

Start with the [pinned source and submodules](baseline.md) and this revision's test directory, or use a clean checkout with submodules. Build normally first. The additional makefile creates only test executables. Use a dedicated cache outside the checkout.

```sh
python3 docs/web_platform/matrix.py --check
make -f Makefile -f tests/web_platform/tests.mk web-qualification \
    WPT_ROOT="$HOME/.cache/hull-wpt/a1bce5b" WPT_FETCH=1
make check-types
tests/types/node_modules/.bin/tsc -p tests/web_platform
```

Omit WPT_FETCH with a populated cache or pinned upstream tree. In an archive supply `--source-revision` directly to [run.py](../../tests/web_platform/run.py) with `--root` pointing to the cache. Record any local changes independently. The [lock](../../tests/web_platform/upstream.json) covers [upstream](https://github.com/web-platform-tests/wpt/tree/a1bce5bcc65f101c9ce2b6de202bbcd347974286/encoding), BSD-3-Clause [license](../../tests/web_platform/WPT-LICENSE.md), scripts, helpers, metadata, headers, exact titles and expected diagnostics. Review new inputs and their license, independently enumerate titles, diff removed cases, and require review for any change of revision, scope or expectations. A separate local Node 22.22.0 classic-script run of the same upstream harness and helpers agreed on the inventory. No Node installation is needed for the shell runner. That comparison supplies no behavior oracle.

Each file gets a fresh Hull JS test VM. Only reviewed, trusted inputs are suitable. The host does not launch a sandboxed application. It runs classic scripts with `self` aliased to the global, drains Hull jobs, checks unhandled promises and reads the [callback snapshot](../../tests/web_platform/report.js). Input files are capped at 1 MiB, rejection tracking at 128 outstanding entries and normal execution at ten seconds per child. A wall timeout includes process startup. The 40 ms timeout control exercises termination only. No Keel pump, browser origin, header enforcement, DOM, window or worker execution is implied. Do not extend coverage to those variants, harness configuration requiring unavailable globals, timers or I/O without new controls.

The runner initializes every selected slot as unexecuted. Verify one completion, exact ordered registration list and matching individual result names and statuses against [testharness.js conventions](https://web-platform-tests.org/writing-tests/testharness-api.html). Fail closed on missing assets, bad controls, malformed output, unexpected pass, different diagnostic, incomplete run or changed totals. Expected failures require a tracked issue, exact name and diagnostic. No live xfails are granted. A separate missing-cache invocation returned nonzero with 198 unexecuted. The JSON in `build/web-results.json` includes raw callback data, outcomes, timings, file classifications and hashes. CI retains it on failure as well. A successful command means the reviewed baseline reproduced. Any new pass requires triage.

## Observations

| Local environment | Controls | Unit scope | Signal hits live / abandoned | WPT raw fail / planned |
|---|---:|---:|---:|---:|
| macOS ARM64, Apple clang 17 | 29/29 | 12/12 | 1 / 0 | 198/198 |
| Linux ARM64, Debian GCC 14 on LinuxKit | 29/29 | 12/12 | 1 / 0 | 198/198 |
| Linux x86-64, cross-built GCC, emulated Debian userland | 29/29 | 12/12 | 1 / 0 | 198/198 |

* Fourteen executions covered sync success, async success, late handling, assertion failure, exceptions inside and outside tests, unhandled rejection, callback failure, promise failure, missing completion, timeout, optional precondition failure, absent planned case and duplicate title.
* Six classifier checks used real reports for exact failure, wrong error, wrong name, missing issue, unexpected pass and timeout. Seven synthetic report mutations covered missing result, missing or double completion, status mismatch, not-run, empty and abnormal exit. Two cache mutations removed and corrupted a helper.
* The four files registered 1 tail, 111 encodeInto, 79 constructor and 7 surrogate cases. First failures were 147 absent TextEncoder, 39 absent TextDecoder and 12 infrastructure failures. The shared-buffer helper tries WebAssembly.Memory before constructing views. Other prerequisites may be masked by earlier errors. Zero passed. Neither 198 nor 147 represents a count of independent encoder defects.

The existing build matrix now runs these controls on Ubuntu x64 with GCC and clang, Ubuntu ARM64 and macOS 15 when applicable. Hosted CI has not run here. Confirm architecture, default compiler, native x86 execution and signed artifact acceptance independently. For Windows use native process termination with bounded child cleanup, binary hash verification without newline conversion, UTF-8 paths, matching test link inputs and Windows working-set and CPU counters. Exercise stock Windows APE separately. Repeat on Cosmo, Hull-VM, VM-thread and supported feature combinations, including absence in Lua-only builds. Do not extrapolate container results to kernel confinement, instruction accounting or release qualification.

## Pre-change release configuration

Repeat [W0](baseline.md) in a second clean export with `EMBED_PLATFORM=1 HL_APP_BASE_SQLITELESS=1 HL_APP_BASE_TLSLESS=1` on the build and hardening commands. Use the same probe scripts and sample counts. These are local builds before release signing with locally built platform archives. Neither is a signed distribution control.

Darwin executable 25,756,440 bytes, SHA-256 `2b33b94178c2db4ebf606014a8b9e34060b99edde69fd35c3bfad136e934c862`. Hardening reported 3 passes, 5 skips, zero failures and a warning about the missing Hardened Runtime flag. Concurrent build activity makes these **preliminary local observations**.

| 21 processes | Wall median ms | Wall p95 ms | Peak RSS median bytes | CPU median ms |
|---|---:|---:|---:|---:|
| JS empty | 26.787 | 29.095 | 13828096 | 20.163 |
| JS await | 31.666 | 36.493 | 13828096 | 25.220 |
| JS codec | 51.661 | 54.659 | 14123008 | 44.934 |
| Lua empty | 37.842 | 40.957 | 16678912 | 30.468 |
| Lua codec | 40.196 | 44.441 | 16711680 | 32.890 |

| Server | Ready ms / idle KiB | GET p50 / p95 ms, requests/s, RSS KiB | Stream p50 / p95 ms, MiB/s, RSS KiB |
|---|---|---|---|
| JS | 21.26 / 13392 | 0.130 / 0.289, 6691, 13504 | 1.301 / 1.590, 754.8, 13584 |
| Lua | 26.09 / 15904 | 0.126 / 0.249, 6930, 17184 | 1.084 / 1.392, 920.8, 17680 |

Linux ARM64 executable 29,265,992 bytes, SHA-256 `c9f1639e50226733323a28bec470018502708841e82feaff59492fcacb181b9f`. Hardening reported 8 passes, 3 skips and zero failures. LinuxKit lacked Landlock. Hull refused phase two and loopback connection failed. Discard all timing from this attempt. No emulated x86 timing. Before production changes obtain approved release artifacts, retain signatures and provenance, and rerun on quiet matched native hosts with supported sandboxes. Linux wait4 peak RSS uses KiB. Repeat independent runs to establish dispersion and derive budgets, including feature archive sizes and allocation traces. Keep the original W0 regression ledger unchanged.
