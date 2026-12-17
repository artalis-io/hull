# Evidence ledger

Clean checkout `b0b12c4db87f01082149aa926fd9119144070b87`. Keel `bedc7c63b9cb8f41ef56271981c33661e6aff804`, WAMR `c3a78cd159e59c86ac4543308bd676ff78d30a93`, `vendor/quickjs/VERSION` 2026-06-04. Darwin 25.6.0 arm64, Apple clang 17.0.0 (clang-1700.6.4.2). The checkout's ignored executable reported `v0.30.3-7-ge36f904b-dirty`. All observations below used an isolated git archive build, default make options, Keel kqueue. The export has no Git metadata, so its version is `hull dev`. SHA-256 `7f012745db348930881737e9289c8d615c4a3910b8c541bc779416aa42853456` identifies this local executable, not a reproducible release digest. An outer sandbox prevented Seatbelt initialization. Reran on the host with Hull's own sandbox active.

## Reproduction

From a checkout containing those submodule objects, run in a fresh disposable directory. The two Python measurement scripts use only the standard library and create probe apps, logs and an inventory there. Never run them against a working application. The server uses loopback. Execute on the same host class, without another load generator, recording cache and CPU state for qualification.

```sh
set -e
notes="$PWD/docs/web_platform"
work="$(mktemp -d)"
git archive b0b12c4db87f01082149aa926fd9119144070b87 | tar -xf - -C "$work"
git -C vendor/keel archive bedc7c63b9cb8f41ef56271981c33661e6aff804 | tar -xf - -C "$work/vendor/keel"
git -C vendor/wamr archive c3a78cd159e59c86ac4543308bd676ff78d30a93 | tar -xf - -C "$work/vendor/wamr"
cd "$work"
make -j6
make -j5 build/test_url build/test_base64 build/test_body build/test_res_stream build/test_module_registry build/test_module_resolver build/test_async_teardown build/test_js build/test_lua
mkdir probe
python3 "$notes/audit.py"
python3 "$notes/server.py"
make -j5 platform
for t in url base64 body res_stream module_registry module_resolver async_teardown js lua
do /usr/bin/time -p "build/test_$t"
done
for t in stream_response http_stream http_redirect req_signal
do /usr/bin/time -p sh "tests/e2e_$t.sh"
done
```

## Actual observations

`app.main` global own property names included Promise, ArrayBuffer, SharedArrayBuffer, all probed numeric view constructors including Float16Array and BigInt arrays, DataView, Atomics, URI helpers, console and hull. No TextEncoder, URL, fetch, Request, Blob, crypto, standard timer global, queueMicrotask, Worker, structuredClone, performance, WebAssembly or WebGPU namespace appeared. `new DataView(b,2,4).setUint16(0,0x1234)` wrote `[0,0,18,52,0,0,0,0]`. Transfer, resize and Atomics.wait were functions. No blocking wait or cross-agent test was run. A separate import probe enumerated 85 registry entries per language. Eight in each language were unavailable as direct imports under those declarations. See [inventory](inventory.md).

| Executable or shell suite | Passed / total | Wall seconds |
|---|---:|---:|
| test_url | 6/6 | 0.34 |
| test_base64 | 7/7 | 0.33 |
| test_body | 23/23 | 0.41 |
| test_res_stream | 5/5 | 0.41 |
| test_module_registry | 29/29 | 0.33 |
| test_module_resolver | 44/44 | 0.32 |
| test_async_teardown | 7/7 | 0.52 |
| test_js | 658/658 | 46.91 |
| test_lua | 652/652 | 51.56 |
| e2e_stream_response | 34/34 | 17.99 |
| e2e_http_stream | 49/49 | 21.16 |
| e2e_http_redirect | 3/3 | 0.58 |
| e2e_req_signal | 38/40 twice | 21.10 first |

**Open baseline finding W0-SIGNAL-1.** `tests/e2e_req_signal.sh:149–160` expects JS callback and Promise reaction on disconnect, including a throwing callback. Both runs saw `active,abort:client_gone:aborted:true aborted` and `active,called aborted`. Missing observations were `promise:client_gone` and `promise` respectively. Lua checks passed. This measures the reaction log, not the internal settlement bit. Inspect tag ownership across `js_req_commit`, `sig_notify_impl`, `hl_js_run_jobs` and the vendored QuickJS tagged queue in an independent fix. Do not mask either failure or allow ordinary cancelled-handler continuations to run. The initial direct shell file invocation lacked execute permission. Reported results use sh.

Bytes on disk, unstripped local products. CLI 11,404,744. `libhull_platform.a` 5,603,792. Archives below use `build/libhull_feature-*.a`. Object archive bytes are not final app sizes. A minimal JS `hull build` after `make platform` refused the missing embedded platform manifest. No verification override used. Signed standalone sizes remain open.

| Feature | Shared | JS | Lua |
|---|---:|---:|---:|
| Runtime | n/a | 3,414,224 | 3,526,224 |
| HTTP | 122,016 | 336,640 | 245,120 |
| WASM | 581,192 | 48,712 | 44,472 |
| Image | 153,544 | 17,848 | 16,336 |
| SQLite binding | n/a | 21,784 | 15,720 |
| TUI | 51,792 | 27,800 | 20,568 |

Fresh processes after one warm-up per case, 21 samples each. Wall includes Python launch through exit, CPU is child user plus system, RSS is Darwin wait4 peak bytes. Empty JS uses async main. Codec calls the existing UTF-8 helper 10,000 times on `Hull é 😀`. Lua validates an already encoded string. These are not equivalent transcoding workloads.

| Case | Wall p50 / p95 ms | CPU p50 ms | Peak RSS p50 bytes |
|---|---:|---:|---:|
| JS empty | 32.433 / 40.021 | 24.385 | 13,910,016 |
| JS 10,000 await 0 | 43.293 / 51.690 | 32.879 | 13,893,632 |
| JS codec | 68.071 / 79.238 | 58.435 | 14,204,928 |
| Lua empty | 49.288 / 55.117 | 39.324 | 16,793,600 |
| Lua codec | 50.969 / 56.194 | 42.473 | 16,777,216 |

One sequential Python HTTPConnection per server, 500 two-byte GETs then 20 one-MiB responses written in 64 pieces. Client wall time includes reading and allocating the full response. Server RSS from ps after connect, small responses and streams. Time to first connect uses 5 ms retry intervals. Single run, no TLS, no saturation inference.

| Runtime | Ready ms | RSS KiB idle / GET / stream | GET p50 / p95 ms | req/s | Stream p50 / p95 ms | MiB/s |
|---|---:|---:|---:|---:|---:|
| JS | 86.27 | 13424 / 13536 / 13664 | 0.112 / 0.425 | 5912 | 1.484 / 2.605 | 616.6 |
| Lua | 67.83 | 16064 / 17408 / 17904 | 0.117 / 0.334 | 6593 | 1.280 / 1.973 | 750.2 |

## Proposed measurement gates

Treat these values as pilot observations. Initially flag an empty CLI median exceeding its measured p95 (40.021 ms JS, 55.117 ms Lua) and 10k await median above 51.690 ms on this host. These loose investigation thresholds use observed spread and are unsuitable as release tolerances. For a pure JS addition allow zero new native feature archives in Lua-only or HTTP-free builds and zero surviving handles after shutdown. The await median difference is 10.86 ms per batch including startup noise. Do not use it as an isolated microtask cost.

Before accepting deltas, run interleaved control/control and control/candidate blocks on release hosts with identical signed inputs, flags, CPU policy and cold/warm split. Use the 95th percentile of absolute paired control differences as each metric's noise allowance. Flag a regression if the lower 95% confidence bound on paired slowdown exceeds that allowance. For throughput invert the direction. Record raw samples, medians, tails, confidence intervals, link maps, faults, steady CPU, peak and post-GC memory. Review reproducible growth explicitly. Recalibrate only on recorded toolchain or hardware changes.

Unmeasured here include signed app sizes, cold-cache starts, allocation counts, copy counts, isolated binding costs, concurrent traffic, long-lived retention, cross-platform results and global installation deltas. Instrument existing VM allocators, off-heap counters and queue transitions in a future test build. Count allocated bytes, high-water marks and bytes copied per payload. Compare empty loop, pure language, native call and tagged await paths. Match exact output bytes and errors, separating required immutable snapshots, conversion and result objects from avoidable temporary strings or double queueing. Repeat on Linux, macOS, Windows/Cosmo and Hull-VM where supported. No Web adapter existed to benchmark.
