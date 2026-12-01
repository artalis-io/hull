# TLA+ models for docs/design/gateway_server_gaps.md

| Model | What it checks |
|---|---|
| `HullWaiter.tla` | One `hull.waiter()` (D3), runtime behaviour: wake before wait, duplicate wake, timeouts over repeated waits with deadline ids, a deadline already in the loop's firing batch, cancellation, wake before delivery, teardown. Invariants: `Conservation`, `SingleResolution`, `AtMostOnce`, `NoDeliverToDead`, `HeldMatchesState`, `NoStaleDeadline`, `FiredIsCurrent`, `TornOnlyAtTeardown`. Liveness: `EventuallyResolved`, `QueuedNotified`, `WaitEnds` (each "unless torn down"); action property `Final`. |
| `GatewayQueue.tla` | The gateway's slot-keyed admission ledger and queue on the waiter and `req.state` (application code, not Hull). A transfer is one assignment of a slot's owner; a release can be interrupted before it, or after it with the wake hint lost; the offered request claims by polling; ended owners are swept; requests hang up or fail at any phase. Invariants: `OneSlotEach`, `RunOwns`. Properties: `NoReclaimLive`, `NoResurrect`, `Terminates`, `AllFreeAtEnd`. |
| `ResponseOwner.tla` | Who owns a request's connection (D1a), runtime behaviour: handler, op and detached frames, an adopted holder, an early close with the run going on, the release through the holder's deadline, hang-ups from the loop and inside a frame, failed arming, a failed head, undriven waits, two keep-alive requests. Invariants: `NothingBad`, `AnsweredOnce`, `OwnerIsKeels`, `FreeOnlyInFrame`, `SettledOnce`, `AnsweredSettled`, `DueIsReleasing`, `StreamHolds`, `CommitReleases`, `EndProcessed`, `NoHeldEnd`, `NoUndrivenHold`, `NoReadHoldsEnd`. Properties: `CommittedSurvives`, `NoRegain`, `RefusalChangesNothing`, `Resolved`, `RunEnds`. |
| `EntryExit.tla` | When a finished response is handed to Keel (D1a "Release"): the exit of the outermost entry, the deadline fallback, nested dispatch, entries that never return, hang-ups, teardown. Invariants: `NothingBad`, `AnsweredOnce`, `DueIsReleasing`, `DueOnce`, `NoStaleDue`, `NoneWaits`, `Bounded`, `NestedInExit`, `NoTeardownLoss`. Properties: `EnterClean`, `Delivered`. |

`onUndelivered` in HullWaiter is the callback being called with the value (value delivery). Whether
the callback then succeeds is the application's concern. GatewayQueue therefore assumes no fast
path succeeds: only the sweep's release is fair.

## Fairness

- **HullWaiter:** only the runtime's own deferred steps are weakly fair:
  - the 0 ms delivery (`Resume`);
  - the deferred `onUndelivered` call;
  - an armed deadline expiring (`Expire`), and once expired, running (`Deliver`).

  `Wait`, `Wake` (application), `Cancel` (the world) and `Teardown` are not fair.
- **GatewayQueue:** these steps are weakly fair:
  - `Arrive`, `Finish` (a relay ends by its own deadlines);
  - `Claim` (an offered request polls on its wait timeout; no wake is needed);
  - `Release` of an ended owner's slot (the sweep);
  - sending or losing the wake hint, as a pair.

  `End` (a hangup or a failed run) is not fair. Teardown is not modelled: the ledger is process memory.
- **ResponseOwner:** weakly fair: a frame's end, a run leaving its frame, the holder's deadline, and op resumes. `Hangup`, `Start` and `NextRequest` are not.
- **EntryExit:** weakly fair: an entry's return, its cleanup, the exit, the sweep, and the ceiling. Entering, hanging up, ending a run, getting stuck and teardown are not.

## Running

```sh
make check-tla          # = sh scripts/check_tla.sh
```

**Toolchain**
- TLC is pinned to `tla2tools.jar` **v1.7.4** (TLC 2.19, 2024-08-08), SHA-256 `936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88`, from github.com/tlaplus/tlaplus releases. The script downloads it once into `build/tla/` and checks the hash.
- `TLA_JAR=/path/to/tla2tools.jar` uses a local copy, which is still checked.
- It needs Java 11 or later: `brew install openjdk` (keg-only; then `JAVA=$(brew --prefix openjdk)/bin/java`), or `apt install default-jre-headless`.
- Do not use the `v1.8.0` download: it is a rolling pre-release whose jar changes.

To run a single model by hand:

```sh
java -cp tla2tools.jar tlc2.TLC -workers auto HullWaiter.tla
java -cp tla2tools.jar tlc2.TLC -workers auto GatewayQueue.tla
```

Terminal states are expected (`CHECK_DEADLOCK FALSE`).

## Results (2026-12-01, TLC 2.19)

| Model | Configuration | Distinct states | Result |
|---|---|---|---|
| HullWaiter | 3 waits, 2 refused wakes | 200 | clean |
| GatewayQueue | 4 requests, 2 slots | 51,289 | clean |
| ResponseOwner | 2 requests, 2 detached ops, 3 ops per run | 161,727 | clean |
| EntryExit | 3 requests, 2 completions per exit, 4 entries | 3,725 | clean |

## Reachability

`<module>.reach` lists state predicates the model must reach. `make check-tla` negates each as the
only invariant and fails if TLC does not violate it: a model that never reaches the states it is
about passes for nothing.

## Fault variants

`mutants/<name>/` holds a copy of one model with one injected fault, its `.cfg`, and `EXPECT`: the
violation TLC must report. `make check-tla` fails if any variant is not caught. All 47 are
caught (the 21 `O*` variants are listed in D1a; the 15 `E*` are named after their fault):

| Variant | Fault | Caught by |
|---|---|---|
| `W1_duplicate_wake` | a second wake is accepted | `Conservation` |
| `W2_cancel_drops_value` | cancellation loses a held value | `Conservation` |
| `W3_deliver_to_dead` | a value is delivered to a dead waiter | `Conservation` |
| `W4_stale_deadline_across_waits` | a deadline ends its wait at expiry and runs again later, ending the next wait | `FiredIsCurrent` |
| `W5_deadline_beats_wake` | a deadline in the firing batch ends a wait that an accepted wake made pending | `HeldMatchesState` |
| `G1_no_sweep` | no recovery sweep; fast paths can fail | `Terminates` (liveness) |
| `G2_pop_before_assign` | the releaser pops the ticket, then is interrupted before assigning the slot | `Terminates` |
| `G3_sweep_live_owner` | the sweep takes a slot from a request that may still execute | `RunOwns` |
| `G4_claim_dead` | an ended request claims a slot | `NoResurrect` |
| `G5_wake_only` | a waiter claims only on a wake, which an interruption can lose | `Terminates` |
| `G6_free_then_assign` | the transfer frees the slot first and assigns it in a later, interruptible step | `Terminates` |

A variant's model is the base model with the change described. Regenerate one by editing a
copy of the base model; keep the change to the one fault.
