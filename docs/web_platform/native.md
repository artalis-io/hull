# Native qualification and release comparison · 17 December 2026

Pushed `feat/req-signal` at `d6b15eccd30bfd7f66acc318343b527be62594bb`. It includes signed-off documentation `1818765a5` and W1 tests over `b0b12c4db`. [Original measurements](baseline.md), [shell definition](qualification.md) and [compatibility manifest](compatibility.json) remain unchanged. No API promotion. See [cancellation design](lifecycle.md), [encoder review](encoder-review.md) and [developer proposals](developer-proposals.md).

## Native shell results

| System | Compiler | Harness | Unit references | WPT raw fail / planned | Live / abandoned reaction hits |
|---|---|---:|---:|---:|---:|
| Darwin ARM64 | Apple clang 17 | 29/29 | 12/12 | 198/198 | 1 / 0 |
| Linux 7.0.0-1024-nvidia ARM64 | Ubuntu GCC 13.3 | 29/29 | 12/12 | 198/198 | 1 / 0 |
| Linux 7.2.15-76070215-generic x86-64 | Ubuntu GCC 13.3 | 29/29 | 12/12 | 198/198 | 1 / 0 |

All three used native compilation and execution. [Report summary and hashes](native-results.json) retain the matching results. The earlier emulated execution remains separate. Every plan contained 186 unsupported and 12 infrastructure results, zero passes. Both promises settled in the native tag experiment. Both native Linux builds passed hardening checks (8 passes each, 3 and 2 skips respectively). Both socket runs reproduced the original Darwin result, 38/40 with the same two missing promise observers. No degraded sandbox mode used.

Build a fresh export with `git archive d6b15eccd` and the two submodule objects in [W0](baseline.md). For Linux transport exclude macOS AppleDouble metadata. A first ARM export included ._ files in the generated JS registry, failed session creation and reported 198 unexecuted. Re-extracting without those metadata files restored the expected registry. Compare a verified offline WPT cache and a separate empty-cache run of the [CI recipe](qualification.md). Run the offline driver with `--source-revision d6b15eccd30bfd7f66acc318343b527be62594bb` in exports. Both cache modes reproduced the baseline on all three systems.

## Hosted checks and gate limits

Feature pushes do not trigger `ci.yml` by default. Dispatched [full CI](https://github.com/artalis-io/hull/actions/runs/50072964961) with force_full, [Windows E2E](https://github.com/artalis-io/hull/actions/runs/50073160862) and [Windows source build](https://github.com/artalis-io/hull/actions/runs/50075157036) with the optional test_js_tui_poll probe. All remained queued at 14:31 UTC. The first CI jobs had no assigned runner. Windows source and application workflows do not run the new shell. No Windows shell qualification claim. Require a reviewed MSYS2 / cosmocc target for web_host and web_scope, explicit child exit and timeout controls under the Windows APE launcher, Python binary-mode input hash checks, complete result upload and the same 29/12/198 accounting before admission.

The build job in `.github/workflows/ci.yml` runs matrix freshness and web-qualification after make, uploads JSON even on failure and has no continue-on-error exception for the step. The types job invokes the two request drift controls. `scripts/ci/job_plan.py` maps build to core-common and types to always. The 61-job map and 60 dependencies passed local consistency checks. All 28 gate fixtures passed. With all other dependencies successful, `ci_gate.py` on a full workflow_dispatch plan returned 0 for successful build and 1 independently for failed, cancelled and skipped build. This tests CI aggregation only. Before accepting hosted qualification inspect all four build legs, runner architectures, raw reports, types and final ci-success. An earlier build failure may prevent execution of the controls.

**Release enforcement gap.** The branch protection query reported main unprotected and the effective main rules endpoint returned an empty list. Tag policy was not established. CI success before tagging is a documented maintainer requirement. `release.yml` starts on version tags and its signing and publication dependencies do not consult ci-success. The check-runs query in `release-acceptance.yml` selects reproducible builds only. Do not rely on an automatic release block from a failed WPT control. Separately approve a required exact-commit check covering trusted workflow identity, full plan, required legs, artifacts and successful gate before signing and publication. Negative controls must reject missing, skipped, pending, stale-SHA, cancelled and failed evidence. No settings, release workflow, signing or tags were changed.

## Isolated linker diagnosis

The same undefined symbol occurs at W0, in the W1 Darwin export, and on both native Linux hosts. `git diff b0b12c4db^ b0b12c4db -- src/hull/runtime/js/mod_tui.c` changes the call at line 574 from hl_async_ctx_track to hl_js_async_track. The real wrapper in `src/hull/runtime/js/async.c:2040` assigns request ownership before forwarding. `mk/tests.mk:885` intentionally links the isolated test with QuickJS and dependency stubs. `tests/hull/test_js_tui_poll.c:112` defines the former seam only. Dead stripping cannot discard the poll path under test.

Propose a separate test-only fix. In a disposable copy add a matching hl_js_async_track stub, assert both arguments and absence of active request life, then delegate to the existing test hl_async_ctx_track with the runtime's async_live list. Compile that copy with the original target's flags and QuickJS objects. **4/4 passed on each native host.** No stub in production, no archive changes. Preserve independent real-wrapper ownership tests. Require unchanged initial failure, passing corrected target, full make test and CI before closing. The original target remains broken on the branch.

## Signed distribution controls

Used [v0.30.5](https://github.com/artalis-io/hull/releases/tag/v0.30.5), local dereferenced tag `11e9bd6c828f94782f9cb2cd9cf98b3da4b8c890`. Downloaded release binaries with hull.sha256 and hull.sha256.sig. The pinned W0 verifier returned OK for `hull verify-release hull.sha256 hull.sha256.sig`. SHA-256 of the signed manifest was `9960787dff1e1d4b1b0c7222f4d138dddb8e9a9874daa1b0275452e301e01ebf`. Verified each completed download against the signed digest before execution and rechecked Linux transfers. This establishes Hull manifest verification only. No signing keys, RC workflow or release publication were used.

| Binary | Bytes | SHA-256 |
|---|---:|---|
| hull-darwin-arm64 | 25506776 | 37753d2209b52a37b38d339453249f4d22b5f8ffde414094b73fce3650933e49 |
| hull-linux-aarch64 | 29268872 | 66bf5277810e3f4812507b399219db3e591fd39b8c05e241e7e38d379d723469 |
| hull-linux-x86_64 | 27700128 | f2722c893d8c2247b0be49baa9f5d948cc6348e3d7ba43cfb78579ffe2460d9d |

Use fresh isolated directories containing the verified asset as build/hull, W0 module_registry.c in its usual path, and an empty probe directory. Run the unchanged [audit](audit.py). The following cells show median / p95 wall ms, median CPU ms and median peak KiB from 21 processes. Convert Darwin wait4 bytes by dividing by 1024. Darwin repeated after concurrent compilation ended. Earlier loaded JS empty median was 46.321 ms. These are individual host observations with different operating systems and hardware. No cross-host speed or regression budget inference.

| Workload | Darwin ARM64 | Linux ARM64 | Linux x86-64 |
|---|---|---|---|
| JS empty | 35.863 / 45.517, 25.205, 13600 | 14.863 / 15.912, 9.855, 12528 | 11.542 / 11.986, 6.870, 11400 |
| JS await | 40.577 / 44.743, 31.269, 13600 | 23.358 / 24.376, 17.964, 12528 | 15.841 / 16.927, 11.143, 11400 |
| JS codec | 68.045 / 75.957, 56.450, 13904 | 29.979 / 45.861, 24.396, 12528 | 29.284 / 29.751, 24.662, 11400 |
| Lua empty | 55.015 / 65.630, 38.858, 16432 | 19.607 / 20.718, 14.313, 12576 | 14.340 / 15.342, 9.786, 11556 |
| Lua codec | 52.909 / 57.364, 42.688, 16464 | 23.772 / 24.956, 18.191, 12592 | 17.086 / 18.630, 12.541, 11560 |

The unchanged [server probe](server.py) failed the JS stream response assertion on every signed host. v0.30.5 predates the streamed-response commit. No Lua streaming observation followed the failed assertion. For common GET measurements only, run a disposable copy restricting the workload list to `[('/', 500, 2)]`, preserving assertions, loopback and readiness checks. Values below give ready ms, idle KiB, p50 / p95 ms, requests per second and final KiB.

| Host | JS | Lua |
|---|---|---|
| Darwin ARM64 | 24.15, 13424, 0.378 / 0.867, 2325, 13504 | 38.32, 16224, 0.351 / 1.150, 2107, 17248 |
| Linux ARM64 | 31.39, 10052, 0.058 / 0.071, 15744, 10116 | 15.73, 12564, 0.054 / 0.068, 17194, 13516 |
| Linux x86-64 | 16.64, 10924, 0.031 / 0.046, 29371, 10924 | 15.83, 12856, 0.031 / 0.034, 31235, 13744 |

Keep these controls separate from the [W0 release-configuration builds](qualification.md). A signed build at the same source revision, streaming comparability and repeated matched-host variance remain open.
