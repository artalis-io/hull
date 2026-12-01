# TLA+ models for docs/design/gateway_server_gaps.md

| Model | What it checks |
|---|---|
| `HullWaiter.tla` | One `hull.waiter()` (D3), runtime behaviour: wake before wait, duplicate wake, timeouts over repeated waits with deadline ids, a deadline already in the loop's firing batch, cancellation, wake before delivery, teardown. Invariants: `Conservation`, `SingleResolution`, `AtMostOnce`, `NoDeliverToDead`, `HeldMatchesState`, `NoStaleDeadline`, `FiredIsCurrent`, `TornOnlyAtTeardown`. Liveness: `EventuallyResolved`, `QueuedNotified`, `WaitEnds` (each "unless torn down"); action property `Final`. |
| `GatewayQueue.tla` | The gateway's reservation ledger and queue on the waiter, `req.signal` and `req.state` (application code, not Hull), with hangups at every phase, failed runs with no notification, and notifications that fail. Invariants: `SlotConservation`, `NoOverAdmit`, `LiveHasEntry`. Properties: `NoResurrect`, `Terminates`, `AllFreeAtEnd`. |

`onUndelivered` in HullWaiter is the callback being called with the value (value delivery). Whether
the callback then succeeds is the application's concern, modelled in GatewayQueue (`NotifyOK` /
`NotifyFail`).

## Fairness

- **HullWaiter:** only the runtime's own deferred steps are weakly fair:
  - the 0 ms delivery (`Resume`);
  - the deferred `onUndelivered` call;
  - an armed deadline expiring (`Expire`), and once expired, running (`Deliver`).

  `Wait`, `Wake` (application), `Cancel` (the world) and `Teardown` are not fair.
- **GatewayQueue:** these steps are weakly fair:
  - `Arrive`, `Resume`, `Finish` (a relay ends by its own deadlines);
  - the notification call (`NotifyOK \/ NotifyFail` together: it happens, its success is not assumed);
  - `Sweep`.

  `Hangup` and `Fail` are not fair. Teardown is not modelled: the ledger is process memory.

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
| GatewayQueue | 4 requests, 2 slots | 9,448 | clean |

## Fault variants

`mutants/<name>/` holds a copy of one model with one injected fault, its `.cfg`, and `EXPECT`: the
violation TLC must report. `make check-tla` fails if any variant is not caught. All nine are
caught:

| Variant | Fault | Caught by |
|---|---|---|
| `W1_duplicate_wake` | a second wake is accepted | `Conservation` |
| `W2_cancel_drops_value` | cancellation loses a held value | `Conservation` |
| `W3_deliver_to_dead` | a value is delivered to a dead waiter | `Conservation` |
| `W4_stale_deadline_across_waits` | a deadline ends its wait at expiry and runs again later, ending the next wait | `FiredIsCurrent` |
| `W5_deadline_beats_wake` | a deadline in the firing batch ends a wait that an accepted wake made pending | `HeldMatchesState` |
| `G1_no_sweep` | the ledger has no recovery sweep, while notifications can fail | `Terminates` (liveness) |
| `G2_release_not_idempotent` | a second release frees a slot again | `SlotConservation` |
| `G3_sweep_live_owner` | the sweep releases a live request's entry | `LiveHasEntry` |
| `G4_wake_dead_ticket` | the releaser hands a slot to a dead ticket | `NoResurrect` |

A variant's model is the base model with the change described. Regenerate one by editing a
copy of the base model; keep the change to the one fault.
