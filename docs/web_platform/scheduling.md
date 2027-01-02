# Optional scheduling and platform primitives

Each switch defaults to zero. JavaScript builds include only the selected
declarations. The clock, Base64 and random-byte profiles currently require
explicit module declarations even when another module depends on them.

| Switch | App module | Surface |
|---|---|---|
| HL_ENABLE_WEB_TIMERS | hull/timers@1 for timers | setTimeout, clearTimeout, setInterval, clearInterval and queueMicrotask |
| HL_ENABLE_WEB_PERFORMANCE | hull/time@1 | performance.now in monotonic milliseconds relative to VM installation |
| HL_ENABLE_WEB_BASE64 | hull/encoding@1 | atob and btoa on binary strings |
| HL_ENABLE_WEB_CRYPTO | hull/crypto@1 | crypto.getRandomValues for integer typed arrays up to 65,536 bytes |
| HL_ENABLE_WEB_RANDOM_UUID | hull/crypto@1 and HL_ENABLE_WEB_CRYPTO | crypto.randomUUID for random v4 UUIDs |

Base64 and random bytes also require the DOMException build flag. The Web
decoder discards only Web-allowed whitespace and unused bits before invoking
the strict native decoder. Native callers retain strict decoding. Random
bytes use the charged native random operation. No SubtleCrypto, key operations,
UUID or secure-context model is provided.

Microtasks use QuickJS's tagged job queue. Timers use the existing task queue,
VM thread handoff, loop timers, request teardown and per-entry budgets. They
accept callable callbacks only. The pool holds up to 1,024 pending timers per
VM separately from AbortSignal.timeout. Handles are positive, monotonically
allocated 32-bit integers. Either clear method can cancel either timer type.
Intervals have a 1 ms minimum and rearm before callback entry. HTML nesting
clamps and document-specific scheduling are absent. Async work at app load
and in synchronous middleware remains restricted.

A timer fires as a separate task with no native request authority. This means
a controller created in the scheduling run can reject use by that callback.
Preserve the ownership checks until an explicit safe propagation model exists.
Keep task-adapter diagnostics and production timer tests in separate inventories.
Use tests/web_platform/scheduling.py and utilities.py with the built Hull CLI.

## Request lifetime in the v1 stabilization series

Web timers carry a cancellation scope separate from native request authority.
The originating run and its immediate timer callbacks share that scope.
Another request cannot clear a timer by guessing its ID. Terminal completion,
failure and abandonment cancel outstanding request timers. Synchronous nested
timers inherit the scope. A callback runs without the native request. Normal
promise jobs retain their registration tags. Foreign jobs have restricted
timer admission, and failed tags cannot schedule more work.

If the live HTTP handler has no driving operation and still awaits a promise,
its earliest Web timer can take the existing connection sleep deadline.
A detached task pointer never crosses that wait. The resume checks the serial
and live request before invoking the callback. A pending handler can repark.
The driver does not infer a dependency between arbitrary user promises and
specific timers. An unrelated long timer can therefore extend an undriven
wait. Mixed native waits, timer races, delayed foreign reactions and stream
controller ownership require separate coverage before stabilization closes.

Run tests/web_platform/timer_lifetime.py with the CLI path, then repeat with
--vm-thread. Keep both socket results separate from the CLI scheduling suite.
