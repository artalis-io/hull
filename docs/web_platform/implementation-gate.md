# Implementation gate · independent qualification tracks

Base branch `feat/req-signal` at `d6b15eccd30bfd7f66acc318343b527be62594bb` with W0 runtime `b0b12c4db` and the [pinned submodules](baseline.md). Results below concern local changes on that base. No merge, release, signing key or repository protection changes.

**Decision: hold.** The corrected [aggregate](https://github.com/artalis-io/hull/actions/runs/50101078731/job/154654477091) failed. No TextEncoder implementation, release or asynchronous qualification. The [run inventory](hosted-results.json) records the six completed attempts, job identities and step omissions. It is an observation and carries no signing authority.

## Hosted prerequisite

The [forced full CI](https://github.com/artalis-io/hull/actions/runs/50072964961), [Windows application](https://github.com/artalis-io/hull/actions/runs/50073160862) and [Windows source](https://github.com/artalis-io/hull/actions/runs/50075157036) dispatches target d6b15eccd. Each predates the TUI correction. All three were workflow_dispatch attempt 1. Treat them separately from any future run of the corrections. The combined native code under review ends at d63c7d558, including the test change in 027f899c2.

The offline CI gate fixtures passed 28/28. The completeness and job-plan checks found all 60 dependencies on the aggregate and 61 mapped jobs including the gate. The four expected build legs are Linux default, Linux Clang, Linux aarch64 and macOS. Check each Web step, report artifact, selected WPT counts and upload. The aggregate observes one build result. It cannot itself prove the four legs ran. See [Release Assurance](release-assurance.md) for the independent source and completeness requirement.

Windows requires separate log review. The source workflow has two jobs. Its dispatched TUI probe participates in the build but the probe run is informational (windows-source-build.yml around L757). The application workflow has two producers, Windows E2E and macOS serve. The trivial APE build step uses continue-on-error (cosmocc-windows-e2e.yml L292). Require its explicit E2E PASS and verify the later HTTP assertions separately. A green conclusion alone cannot establish that control. Neither Windows workflow executes the pinned Web suite.

### Evidence from the initial dispatches

All four CI build legs passed Web controls and artifact upload before failing at the TUI link. For each artifact the archive SHA-256 matched GitHub metadata. The sole web-results.json identified the exact dispatched revision. The pinned WPT revision a1bce5bcc65f101c9ce2b6de202bbcd347974286, input hashes, adapter, lock and driver hashes, all 29 controls, scope and signal checks and complete per-file results matched the local macOS report after excluding elapsed_ms. Each contained 198 classifications and no qualified API claims.

| Artifact | ID | Archive SHA-256 |
|---|---:|---|
| web-controls-ubuntu-24.04-cc | 17137205437 | 9460d0816eef9b8c7bb6cac88637cf21036bc4fb28ea39c9d0baf21b8141f3c6 |
| web-controls-ubuntu-24.04-clang | 17135434640 | 5ef30ea3cf51eb2ae45c996af900d64726d2d8041bbc4def2ca4242a0d1ac4c6 |
| web-controls-ubuntu-24.04-arm-cc | 17134893495 | 93217baf4cfb45776d286a67011cc3e18d79fd8f12a139f414c3a93f18335126 |
| web-controls-macos-15-cc | 17134708982 | c2323c979fe62f352e38434c33a0d0b4ee2df45ab04829507dc8d6c1dd90637e |

The [Windows source unit job](https://github.com/artalis-io/hull/actions/runs/50075157036/job/154380765919) stopped building test_parse_size at mk/tests.mk:737. The archived test-build.log (artifact 17134513639) records missing build/cap_gpu_helper_th.o. Lines 142, 155, 166, 190, 199 and 736 already include the object in the compilation rule, prerequisites and link. The retained log shows the reference but no successful creation of that object. Its absence is unexplained. Preserve both compiler output halves and the Make trace on a controlled Windows reproduction before proposing a correction. The optional TUI runtime probe is unexecuted. The sibling app job succeeded and the source workflow failed.

The [Windows application job](https://github.com/artalis-io/hull/actions/runs/50073160862/job/154437679638) has explicit E2E PASS, blob path success, Lua and JS pong markers and first-run acceptance PASS in its log.

Production TextEncoder remains conditional on hosted success. No encoder binding or declaration was added. The original 198 failures remain 186 unsupported and 12 infrastructure results on all three native hosts. No change to lock, expected outcomes, feature composition or authority. See the [encoder review](encoder-review.md) for private backing limits and [formal plan](programme.md). There are no encoder verification or performance results yet.

The initial 77 hosted job records include 61 successes, 13 failures including the aggregate, two cancellations and one expected benchmark skip. Eleven upstream jobs logged the missing hl_js_async_track dependency (four main builds, Postgres without HTTP, pure compute, MSan, ASan, Cosmo, coverage and GPU). Static analysis also failed. Reproducibility and command broker macOS jobs never acquired a runner. The [gate](https://github.com/artalis-io/hull/actions/runs/50072964961/job/154531862609) received 60 logical results with 49 successes. It accepted only the dispatch-inapplicable benchmark skip, rejected eight failing groups and rejected both abandoned runner results. Windows E2E including second-host portability passed 4/4. The Windows source workflow failed 1/2.

### Corrected dispatches

All target d63c7d558753855c59a9e344c5d1770c302e7d61 on feat/req-signal, attempt 1. [Forced full CI](https://github.com/artalis-io/hull/actions/runs/50101078731) and [Windows E2E](https://github.com/artalis-io/hull/actions/runs/50101085106) and [Windows source](https://github.com/artalis-io/hull/actions/runs/50101090800) remain distinct prerequisites. Both Windows jobs in source passed, including a logged clean test_js_tui_poll probe. All four Windows E2E jobs passed with explicit APE, HTTP and first-run markers. The pass does not resolve why the old intermediate was missing. The hosted TypeScript job succeeded.

All four corrected Web reports matched using the same digest, source, denominator and raw comparison as before. No shared-memory or implementation credit follows from matching the negative baseline.

| Artifact | ID | Archive SHA-256 |
|---|---:|---|
| web-controls-macos-15-cc | 17158832184 | c7a0d6a7a47cc1c9a7dd4a2f56010625f15f0a54c3de5de6b9c0148267d4875b |
| web-controls-ubuntu-24.04-arm-cc | 17150517220 | 5be5049271e77bf5f95a2c1c6fbc95330c5a8a3544c6f8de7af50dea015b938a |
| web-controls-ubuntu-24.04-clang | 17150418284 | 2933fd7f7deb03ec45dc43122517594418910dc804f6e1bb43401ec5792b76e7 |
| web-controls-ubuntu-24.04-cc | 17149399681 | b18df0f971d18ff87f2e06e887e6b88c00ee6c7c2daf93dc98dd13cb3a92ebf5 |

The corrected aggregate evaluated 60 logical jobs, accepted the benchmark skip, counted 55 successes and failed on analyze, build, coverage and sanitizers. Of 77 concrete records, 69 succeeded, six failed before aggregation, the aggregate failed and one was skipped. No cancellations. All four Web controls and uploads ran. macOS completed successfully. Linux default and Clang skipped 46 steps each, ARM64 skipped 49 including three conditional Zig steps. In particular later timer and deadline tests did not run there. Do not equate the completed aggregate with execution of every test. The separate request-signal socket check is outside this CI matrix.

### Other blockers for separate review

* All three Linux build jobs got past unit tests and failed the separate streamed-response E2E (33/34). The JS /busy case got second busy=none res=refused. Two additional unmodified runs per native host reproduced on both Linux hosts twice each. macOS passed twice. A disposable diagnostic copy set SO_RCVBUF to 32768 before connecting on /busy and deferred reading for 350 ms after the request. Each native host then passed 34/34 once, without changing expectations. No fixture change shipped. In tests/e2e_stream_response.sh:183–191 and 320–322, a 4 MiB write is assumed to remain pending. src/hull/cap/res_stream.c:hl_res_stream_write clears writing on synchronous pump completion. src/hull/runtime/js/res_stream.c:write_preflight refuses an overlapping operation only while writing. This supports a timing-sensitive precondition. Require a test-controlled parked-write barrier with explicit witnesses for parked and synchronous completion before revising this fixture. A delay alone is insufficient for qualification.
* ASan + UBSan and coverage stop linking test_lua_tui_poll against hl_lua_async_track at src/hull/runtime/lua/mod_tui.c:524. No sanitizer verdict follows. The existing Lua fixture at tests/hull/test_lua_tui_poll.c:91–100 returns NULL at context creation. Optimized builds can eliminate the later call. Propose a separate test-only fail-fast stub for the unreachable tracking path, retain the blocking-path deadline assertions, verify a forced call stops the fixture, repeat instrumented jobs and confirm production symbol linkage. Do not copy the CLI JS success path into this fixture.
* Both revisions report the same five cppcheck diagnostics. src/hull/runtime/js/dispatch.c:245,252 repeats result != 1 for finish, commit and kill. Review grouping those steps in order. src/hull/runtime/js/res_stream.c:484,486 has three inferred constant conditions at borrowed-view fallback. Review actual out-parameter contracts and failure paths before deciding on a correction. No suppression or runtime changes. These files, the Lua fixture and streamed-response script are unchanged from b0b12c4db.

## TUI test correction

`tests/hull/test_js_tui_poll.c` alone supplies the missing JS tracking seam. It aborts on invalid inputs or an active request and delegates to the existing test tracking hook. It does not enter a production archive. Native full builds on Darwin ARM64 (Apple clang 17), Linux ARM64 and Linux x86-64 (Ubuntu GCC 13.3) each exported hl_js_async_track from the production binary. On each, JS TUI 4/4, Lua TUI 1/1, `make test` 142/142 test executables and `make e2e` 22/22. Each full test log contained 11 framework skips (three Windows, one other OS, five WASM, one thread affinity and one ASan), plus a separate skipped spandiff AOT comparison because wamrc was unavailable. The denominator of 142 counts binaries, not individual assertions.

The [separate tracking probe](notification-contract.md) confirms the normal production wrapper and a remaining foreign-owner review obligation. Neither the test stub nor a passing binary suite establishes request ownership correctness. Keep the two known request-signal failures separate.

## Developer infrastructure

* The internal `unit_scope` operation in `stdlib/cli/lua/hull/project/analyze.lua` uses the generation's existing private per-path units, checks source status and applies the same retained-open lease as declaration queries. No serialization or BuildContext lifetime change.
* The diagnostic-only `feature_references` operation returns candidates for recognized global value reads and unknowns for globalThis, eval, Function and dynamic import. It treats literal globalThis access conservatively too. The JS resolver now walks the parser's actual import arguments and retains dynamic expression byte spans. Import graph and linked archive selection stay outside this unit query. Never use an empty result to remove features or authorize operations.
* `types/hull/core.d.ts` distinguishes a route request from a common request shared with synchronous middleware and SSE. The latter can lack lifecycle fields. Ordinary and multipart route handlers see required readonly state and signal. Mocks that claimed to be complete route requests must supply those fields. Middleware does not acquire them. The callback remains nullable, the Promise describes a value without promising resumption, and no DOM surface is exposed.
* The receiver check in `make check-types` dispatches ordinary, invalid UTF-8 binary and multipart requests through middleware, comparing keys, callable members and writability with the pinned compiler. It also checks identity and terminal state across requests. Native inventories were identical (SHA-256 `26c8ed80912e419954649a54e870476ee8be2093d446b2a3e0aadecd9efaf1bc`). Synthetic removal, addition, writability change and missing-producer controls failed as intended. Restoring the inventory passed. Future producer coverage includes CLI contexts and other returned instances.
* The installer filters `hull/web/<feature>.d.ts` before normal hash ownership processing. Only the optional trusted third result of tool.types_files can supply the profile and selected feature set. Today's two-result native provider selects none. The enabled route was exercised with synthetic fixtures only. A future native provider must derive the versioned profile identity from qualified target configuration. No application file, detected reference, module import or grant selects a declaration. Stale edited Web files require review even under force.
* All three native hosts passed project fixtures 233/233, profile fixtures 14/14, the JS scope corpus with 921 inputs, discovery E2E 90/90, and the original WPT accounting. Darwin also passed make check-types including scaffolds and examples, the standalone request TS fixture, e2e-types 35/35 and e2e-check-types. The [compatibility matrix](compatibility.md) records local declaration progress only. The runtime baseline pin remains historical.

## Combined regression rerun

The first combined run failed js_golden.snapshot_matches on all three systems (141/142). Import metadata had changed the standalone scope output for 42 frozen inputs. The revised resolver opts into import operand traversal and ranges only for retained project units. The new dynamic-import test calls frontendAnalyze and frontendScope in one session and includes a static-import negative control. The original snapshots, WPT inputs and expected results remain unchanged.

On the revised sources each host again passed 142/142 test executables, 22/22 E2E suites, discovery 90/90, all 29 Web controls, both observer cases and the tracking characterization. All 198 upstream cases were accounted for on each. The same skips apply. These are native default-build executable hashes for identification only.

| System | SHA-256 |
|---|---|
| macOS ARM64 | f7917b90b30f39ad3a3843d7ebf28cd471cdd54b042d5716fd90f5ae05aacf1d |
| Linux ARM64 | f273b208ae6786bee3cfb8729c26579cc50397be16e100e8fa4209f1c67cbe2f |
| Linux x86-64 | c52ffae80d682044e4b223753878767c8c2fefa6918ac14836df7dff55d6f002 |

## Pre-API measurement cohort

These exploratory controls used clean non-Git exports of the base with the TUI and developer changes **before** the standalone scope output correction. The recorded hashes identify that intermediate cohort. They do not measure the final developer changes. Use default make options, the same submodules and native host class. Use an empty probe directory with [audit.py](audit.py) and [server.py](server.py), and count bytes of build/hull and build/libhull_feature-js.a. No degraded sandbox. Default builds, 21 CLI processes, one server run per language. The JS codec workload is 10,000 calls of the existing byte-string helper. Values are one control cohort. They do not set a regression budget. Preserve the [signed v0.30.5 controls](native.md) separately.

| Platform | Binary bytes | JS archive bytes | JS startup p50 / p95 ms | Peak KiB / CPU ms | JS codec median ms | Idle KiB | GET/s | Stream MiB/s |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Darwin ARM64 | 11404744 | 3414224 | 33.005 / 37.584 | 13632 / 24.811 | 63.354 | 13504 | 4935 | 637.3 |
| Linux ARM64 | 12422104 | 3845902 | 13.164 / 16.193 | 12312 / 7.574 | 30.383 | 10000 | 10702 | 464.5 |
| Linux x86-64 | 11975256 | 3637726 | 10.764 / 11.438 | 12468 / 6.166 | 29.720 | 10688 | 29493 | 974.9 |

Executable SHA-256 values in table order:

```text
85b694222df68d191692124e3c5c8d43384eb791861acb2dfc4f7792dd0fc382
f19142e71854153ea6280bc5f4dff5aa2b55790fcc333311a03bfb68b2f3c2c1
76db224f8bd00a324776e906a7eb270d65be1a8fe04610a6924c967395b503eb
```

Repeat controls at the exact approved implementation parent, alternating enabled and disabled builds under equal compiler, flags, signing mode, thermal and cache conditions. Measure both methods with separately timed byte-equivalent workloads, allocations, copy volume and peak temporary storage. Do not equate conversion-only counts with end-to-end binding costs. Keep native functional tests, bounded model results, CRust review and CBMC obligations separate.
