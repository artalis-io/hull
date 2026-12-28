# Cancellation decision for review · own the registration

This revises the direct-then exception considered in [the original design](lifecycle.md). Retain that model as a historical experiment. **Recommend no special treatment for then or await.** Ordinary continuations belong to the run that registered them. Only an explicit lifecycle subscription gets a new notification owner. No change to production behavior or to the two socket expectations is included.

## What QuickJS can distinguish

At `vendor/quickjs/quickjs.c:21835–21889` the async-function resume path creates internal resolving functions and calls perform_promise_then. The public js_promise_then path at 55060 creates a result capability and calls the same function. The implementation can distinguish these call sites while registering them. The host sees the saved tag at dispatch. Neither that tag nor callback identity expresses a user's purpose. Async generators, module evaluation, Promise assimilation and chaining also register reactions. An internal resolver class is an engine detail. A public then invocation may be forwarding work to another continuation.

Compare `p.then(report)` with `async function f(){report(await p)}`, `Promise.race([p]).then(report)` and `new Promise(r => p.then(r)).then(report)`. With an ordinary fulfilled native promise and a side-effect-only report, all can request the same visible effect. Their intermediate jobs, returned promises, error propagation and relative ordering can differ. The direct callback can itself be the entire remainder of the handler. Conversely an await may perform only cleanup. An exception for the direct public call makes isolation depend on code style, transpilation and refactoring. Arbitrary nesting makes a complete classification by intent unavailable.

The [test host](../../tests/web_platform/host.c) adds `--observers` and `--retired`. Register nine forms under R, drain assimilation jobs, optionally abandon R, then register a live observer under U, resolve and register a late read under U. Check exact sorted multisets and an empty queue. Native Darwin ARM64 and Linux ARM64 and x86-64 all produced the same result.

| Forms | Live R | Retired R |
|---|---:|---:|
| Direct, borrowed then, await, async then, finally, race, forwarding, chain, thenable adoption | 9 | 0 |
| Live U before and after settlement | 2 | 2 |

This witnesses suppression and non-vacuous settlement. Sorting deliberately makes no scheduling claim. The fixture has no HTTP connection or transaction. It cannot certify Keel delivery or confinement.

### Ownership witness independent of the TUI test

The additional `--tracking` mode calls the **production** hl_js_async_track wrapper on synthetic operations in the initialized VM. It checks linked-list membership, the stop function, the active, absent and aborted owner cases and unlink restoration. On all three platforms setting a different current job tag while retaining an active request life still attached the operation to that life. This is a controlled wrapper-level witness. No socket path or application reachability is inferred from setting the tag. The isolated TUI fixture rejects active request life and cannot certify this case. Before any notification exception, show that an actual interleaved U job cannot be attached to R or inherit its connection, transaction or timer. Require a real barrier-controlled interleaving and review of js_track_owner and the binding admission sites.

## Alternatives

| Choice | Consequence | Decision |
|---|---|---|
| Promote direct then reactions | Would satisfy the two direct examples, but equivalent continuations and combinators diverge. Requires a reviewed vendor change | Reject |
| Preserve R until the notification checkpoint | Ordinary queued R work and transactions could cross the termination boundary | Reject |
| Explicit bounded callback, existing onabort and Lua on_abort | Clear opt-in to a distinct owner. Ordinary Promise retains ordinary registration rules | Recommend |
| Separate durable background task | Appropriate for explicitly authorized work beyond a request. Requires separate lifetime, accounting, shutdown and authority rules | Outside this decision |

Preserve promise identity. Settle the watched signal in the VM notification entry before invoking the latest listener. U observers run at their own eligible checkpoint. R reactions, including finally and chain observers, remain suppressed. Work attached in N is not a continuation permit. N may perform bounded synchronous terminal bookkeeping only. Retire N before draining jobs that might otherwise extend it. Every native entry point including captured handles must enforce N's restrictions. Foreign jobs must run against their own live context or remain queued until safe. A synchronous callback can call arbitrary closures or communicate with U through shared memory. The contract is about native authority and continuation ownership, not heap isolation. Never rely on JS cleanup for resource safety.

The existing socket suite expects two direct R observers. Approval would be an explicit compatibility decision. Keep those failures visible until then. Require a separate change with paired witnesses for R suppression, listener completion, independent live settlement, late reads, rejection handling and unchanged transaction tests. Consider an explicit multiple-observer subscription only if the existing replaceable callback proves inadequate. Do not silently reinterpret Promise.then.

## Refined mapping and proof obligations

| Model fact or transition | Implementation at b0b12c4db | Remaining obligation |
|---|---|---|
| Open R and acquire life | `dispatch.c:144–165`, `hl_js_req_life_arm` and `hl_js_req_signal_install` | Stable generation and ownership on every attachment |
| First terminal wins | `include/hull/shared/req_life.h:hl_req_life_commit` and hl_req_life_kill | Distinguish terminal, live and responded. No duplicate terminal or post-kill response |
| Revoke R, stop owned operations | `req_signal.c:js_req_commit`, `async.c:hl_js_run_tag_abandon`, hl_async_teardown_run_owned | Abort is distinct from normal disown. Check foreign run attachment in js_track_owner |
| Timer owns the notification root | `req_signal.c:sig_notify_fire`, sig_teardown_stop and sig_unroot | Prove timer cancellation versus VM handoff has one owner even if posting fails |
| Deliver N | `sig_notify_impl` resets active fields and arms HL_RUN_CALLBACK | A callback budget alone does not establish restricted authority. Add explicit context enforcement only after approval |
| Resolve and dispatch or drop | `quickjs.c:55004` and trigger_promise_reactions, `runtime.c:hl_js_run_jobs` | Preserve R filter and U identity. No admission of jobs spawned by N beyond its synchronous cutoff |
| Transaction boundary | hl_db_registry_guard_stale_txns, hl_js_run_tag_txn_check and hl_js_entry_end_txn_check | Roll back only the owning transaction. Never inherit a transaction via the current drain |
| Release and shutdown | sig_drop_values, js_sig_finalizer, hl_req_life_release and native completion callbacks | Distinguish unroot from final release, require worker acknowledgment and no post-free VM access |

All unqualified C paths above are under `src/hull/runtime/js`. The [refinement](../../tests/web_platform/notification_owners.py) checks 216 combinations of owner, syntax, shutdown, budget and unrelated-run liveness. It rejects promotion by then, promotion by await and transaction inheritance. The original model's reaction edge describes the former proposal only. The refinement replaces that admission rule, without claiming their Cartesian product has been verified. Timers, instruction accounting, native authority and worker races require the separate native and Keel gates in the original proposal.

[ECMAScript Promise reactions](https://tc39.es/ecma262/multipage/control-abstraction-objects.html#sec-performpromisethen) and [Await](https://tc39.es/ecma262/multipage/control-abstraction-objects.html#await) provide no general request cancellation permission. [DOM abort](https://dom.spec.whatwg.org/#abortsignal-signal) has synchronous abort steps and event dispatch. Hull's deferred disconnect notification and abandoned-job policy are host restrictions. Do not translate them into a general AbortSignal or global promise policy. Asynchronous API qualification remains closed.

## Socket fixture correction candidate

The original real-socket fixture expected two ordinary Promise reactions
registered by R to run after R was abandoned. That contradicts the
registration-owner rule above. The test-only review branch changes those
two expectations to require **absence** of R's reactions while still
requiring the explicit `onabort` callback, aborted state, one upstream
disconnect and no post-`await` code. Its existing late-read case remains a
positive U observer: U registers after the notification and receives the
settled reason. The independent `--retired` shell control observes a settled
signal with R's reaction suppressed and U's callbacks running.

The original 38/40 socket output is retained as historical evidence. The
revised fixture retains the same 40 assertions and unmodified production
behavior; it is a separate compatibility decision, not a way to waive the
native-effect admission gate. That gate remains open until notification code
cannot start native effects or schedule surviving N continuations.
