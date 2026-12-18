# Independent findings at b0b12c4db87f01082149aa926fd9119144070b87

Local issue register, all open. W1 changes no production code or declarations. The two signal failures remain release blockers for asynchronous Web APIs.

## W0-SIGNAL-1 · pre-registered Promise reactions discarded on disconnect

**Finding.** Hull retires the registering request's run before publishing the abort. The signal can be fulfilled while its pre-registered reaction is suppressed. This is a conflict between cancellation and notification semantics. Both the engine tag rule and the host filter are doing what their respective source comments specify. No Keel timing or WPT adapter is needed to reproduce it.

1. `src/hull/runtime/js/dispatch.c:159–165` arms request life and installs the signal. `req_signal.c:220–225` saves `js->entry_tag`. `js_sig_promise` caches a native Promise and resolver. The two cases at `tests/e2e_req_signal.sh:77,85` register then handlers during that request.
2. `vendor/quickjs/quickjs.c:55029` records the current job tag on each pending reaction. The await machinery shares this mechanism. `src/hull/runtime/js/req_signal.c:180–202` retires owned operations, calls `hl_js_run_tag_abandon` on the request tag and posts a zero-delay notification. `async.c:508–519` marks that tag failed. Dead-tag collection accounts for pending reactions via `JS_ForEachLiveJobTag`.
3. `sig_notify_impl` enters a separate callback budget, resolves first, invokes onabort directly, catches callback errors, then drains jobs. `quickjs.c:54275–54278` enqueues the reaction with the saved registration tag, restoring the resolver's tag afterward. Thus the direct callback runs but `runtime.c:1742–1746` explicitly discards that queued reaction.
4. The integration logs in [W0](baseline.md) show exactly this split with and without a throwing listener. A missing reaction log alone cannot prove settlement. The independent [native experiment](../../tests/web_platform/host.c) checks `JS_PromiseState == JS_PROMISE_FULFILLED`, the queued tag, its failed bit, executed count, empty final queue and JS side effect. Only the abandonment call differs. No HTTP, network, Keel timer or WPT script runs. `build/web_host --live` observes one hit. `--abandon` observes zero hits. Both report settled. This establishes the sufficient mechanism separately from the end-to-end observation. It does not instrument the live request's promise state.

**Proposed separate fix.** Keep general registration ownership, dead-tag collection, transaction fences and run retirement. First settle the contract for awaiting the signal inside the cancelled handler. The existing test expects explicitly registered signal reactions to run while ordinary awaited I/O must stay dead. Prefer a narrowly marked notification Promise whose directly registered reactions from that specific owner can be transferred once to a fresh, connectionless notification run when the abort is committed. Preserve normal semantics for unrelated registrants, chained promises, late reads and successful completion. Resolve before invoking onabort, drain afterward. Evaluate whether this can be expressed safely in the embedding. A normal Promise resolver under a new tag already fails this experiment. A then wrapper alone cannot cover native await. A QuickJS patch would require explicit review, provenance, update and verification work. An alternative is an explicitly callback-only notification contract with a deliberate compatibility decision about the existing promise. No such decision is assumed.

Do not revive an entire request, remove the failed-tag check, globally retag reactions, weaken transaction guards, or edit away the failed assertions. Review separately the pin's commit-message concern at `async.c:js_track_owner` about foreign runs attaching work to the active life. The tag probe has no active connection and reproduces without owner tracking.

**Acceptance.** Keep the general abandonment probe green. Add a dedicated abort-signal positive test for the approved contract. Require all 40 original socket checks, late observers, multiple listeners, request completion, throw, callback budget exhaustion, onabort replacement, concurrent unrelated transactions, nested reactions, awaits on cancelled I/O, GC, shutdown and VM-thread scheduling on supported targets. Verify no dead request writes, stale transaction, owner leak or duplicate notification. Until then no asynchronous Web API qualification.

## W0-TYPES-STATE · missing request lifecycle state

`types/hull/core.d.ts:22–54` lacks the state getter installed by `src/hull/runtime/js/req_signal.c:js_req_state`. Validate readonly access and the exact active, completed, aborted and failed union against `include/hull/shared/req_life.h`. Check each request creation path, including middleware and captured requests, before promising unconditional availability. Owner proposed for triage is the HTTP binding maintainer.

## W0-TYPES-SIGNAL · missing request signal

The same interface lacks the object installed by `hl_js_req_signal_install`. It has aborted, reason, onabort and promise. Do not type it as a DOM AbortSignal or the CLI MainSignal. Verify property optionality, nullability, reason, stable identity, late access and the separate settlement decision above. Owner proposed for triage is the runtime and declarations maintainer.

The isolated [fixture](../../tests/web_platform/request.ts) uses the existing type environment. TypeScript 7.0.2 without the two expectation comments produced two TS2339 errors. Each expectation is independent, so adding either member makes its directive stale and the CI probe fail until replaced with positive and negative shape checks. The request path is a positive control.

## Detecting drift systematically

Extend the existing `tests/types/inventory.sh` and `drift.mjs` export-to-type assertions in a future tooling change. Today's export probe cannot discover a request created only during dispatch.

* Define reviewed producers for server handlers, middleware, multipart, response streams, CLI context, test context, DB connections, worker results, selected Web globals and returned instances. Run safe, deterministic fixtures in real and captured dispatch. Enumerate own descriptors and public prototypes, including symbols and nonenumerables, without calling arbitrary getters. Record receiver, lifecycle phase, selected modules, target and producer failure. Require an expected producer inventory so that missing producers cannot silently pass.
* Generate isolated bidirectional key assertions against the corresponding TS interfaces. Account for optional fields, inherited members, callability, readonly/accessor behavior, overloads and feature-dependent declarations. Use explicit allowlists for language internals with rationale and expiry. Pair positive calls with negative compiler fixtures for unsupported operations. Dynamic values need behavioral assertions as well as key comparisons.
* Compare available versus absent configurations, regenerate clean types, check the version/hash record, snapshot profiles and run the pinned compiler. Fail on extra types, missing runtime fields, unreviewed conditional members or stale expectations. Publish diffs by receiver and flavor. Do not introduce lib.dom or expose test-only globals in apps.

## Unit-level discovery result

[scope.c](../../tests/web_platform/scope.c) uses `hl_js_session_analyze` with the existing `hull:source:lextest` frontendAnalyze and frontendScope drivers in one fresh session. The frontend already retains a unit ID even when no declaration exists. The missing public integration is at the ProjectDiscovery handle/path boundary. Reuse that unit and its lease rather than reparsing or requiring annotations. This is a test of the lower-level contract only.

The twelve cases in [run.py](../../tests/web_platform/run.py) check global value reads, byte ranges, direct calls, aliases, parameter shadowing, import bindings, a dependency file, imported Hull crypto, property names, comments, literal and computed globalThis, TS-only references, TS value aliases and malformed code. A malformed unit can still return an empty successful scope. The analysis diagnostics take precedence. Scope alone loses the distinction between globalThis.fetch and globalThis[key]. Both remain unknown until a syntax-aware member query exists. Import and dependency units are exercised independently, without a production import-graph traversal.

The test maps reads only to hypothetical feature candidates. It loads no application, resolves no hosts, creates no grant and writes no manifest. It cannot certify a composition or authority boundary by itself. Retain the resolver and denial tests. Future integration must assert identical effective grants and denied I/O across direct, dynamic and generated uses, verify import graph closure with cycles, and compare link maps under explicit feature declarations.

## Baseline build issue

`make test` in the pinned macOS source export stopped linking `test_js_tui_poll` because `hl_js_async_track` was unresolved. This is independent of the web test binary. Do not alter the TUI test or remove the regular gate in this milestone. `make e2e` passed 22/22. The narrower runtime test results and failed request-signal expectations remain recorded in [the original ledger](baseline.md).
