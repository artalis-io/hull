# TLA+ models for docs/design/gateway_server_gaps.md

| Model | What it checks |
|---|---|
| `HullWaiter.tla` | One `hull.waiter()` (D3): wake before wait, duplicate wake, timeout, cancellation, wake before delivery. `Conservation`, `SingleResolution`, `AtMostOnce`, `NoDeliverToDead`, `HeldMatchesState`; liveness `EventuallyResolved`, `QueuedNotified`. |
| `GatewayQueue.tla` | The gateway's admission queue built on the waiter and `req.signal` (application code, not Hull): no inference slot is lost or invented when a request hangs up at any phase. `SlotConservation`, `NoOverAdmit`, `HeldOnlyLive`, `NoResurrect`; liveness `Terminates`, `AllFreeAtEnd`. |

Run (Java 11+, `tla2tools.jar` 1.8.0 from github.com/tlaplus/tlaplus releases):

```sh
java -cp tla2tools.jar tlc2.TLC -workers auto HullWaiter.tla
java -cp tla2tools.jar tlc2.TLC -workers auto GatewayQueue.tla
```

Both are clean (2026-12-01): HullWaiter 20 distinct states; GatewayQueue 2,017 (4 requests, 2
slots), 21,333 (5 requests, 2 slots), 2,665 (4 requests, 1 slot). Terminal states are
expected (`CHECK_DEADLOCK FALSE`).

Each model was checked against injected faults, each caught:

| Fault | Caught by |
|---|---|
| a hangup after a wake drops the slot (no `onUndelivered`) | `SlotConservation` |
| the releaser hands a slot to a dead ticket | `NoResurrect` |
| cancellation loses a held value | `Conservation` |
| a second wake is accepted | `Conservation` |
| a value is delivered to a dead waiter | `Conservation` |
