# Design: What the herding-sparks gateway needs from Hull's server side

- **Status:** Decisions taken (2026-12-01, §8, two review rounds). D1-D3 and D5 are ready for implementation review.
  D4 waits on its own security review (§4.4). Nothing here is built.
- **Owner:** TBD
- **Related:**
  - herding-sparks `scripts/gateway.py` (hs-gateway, 4476 lines) and its stack review (`stack-review.md` §6, in the herding-sparks repository).
  - [platform_gaps_hsctl.md](platform_gaps_hsctl.md): the `@state/` root.
  - The gateway gaps closed in v0.30.2:
    - absolute `fs.read` grants (#1258);
    - `log.record` (#1259);
    - `fs.stat` uid / gid, plus `app.process()` / `app.binary()` (#1260);
    - `hull/net/unix-socket` (#1261).
  - CLAUDE.md: "VM thread", "App Lifecycle", "Teardown order", "No transaction across a wait",
    "Request concurrency and input caps", "Path traversal blocked".
  - TLA+ models: [tla/HullWaiter.tla](tla/HullWaiter.tla), [tla/GatewayQueue.tla](tla/GatewayQueue.tla).

## 1. Context

hs-gateway is an internet-facing, OpenAI-compatible HTTP proxy in front of local model servers:
- authentication by API key;
- per-principal admission with a fair queue;
- quotas from a usage ledger, and drain;
- a relay of the backend's SSE stream.

It also has an admin CLI half that hs-privd and operators run as root.

**Principle: Hull adds only generic server primitives.** Routing, admission, the queue
discipline, quotas, capacity files and everything model-specific stay in the gateway's
application code. Nothing in this design knows about inference. Each primitive is something any
streaming proxy, long-poll endpoint or job server would use.

What `gateway.py` (`G:` below) needs from its runtime:

- **A streamed response to a POST.**
  - A queued request gets a `200 text/event-stream` head at once, then `: queued` every 15 s (G:2672-2703).
  - Once admitted, the backend's SSE events are re-framed to the client. After 15 s of backend silence the gateway sends `: keepalive`, but only on an event boundary (G:208, G:1723-1729).
  - An error after the head has gone out is sent as an SSE event (G:1634, G:2426-2430).
- **Client hangup.**
  - The work is cancelled.
  - The upstream connection is aborted, which is how the backend stops generating.
  - The request is logged as `499 client_disconnected` (G:1793-1820, G:2435).
  - A request that hangs up while queued has its ticket dropped (G:2679-2692).
- **A queue.** A queued request waits until another request's completion hands it a slot.
- **Files outside the app.** The root CLI writes these files:
  - the credential store, with `flock`, an atomic replace and `0:hs-gateway` 0640 (G:578-614);
  - the drain file, deleted when fully undrained (G:849-882);
  - `ingress.json` and `dedicated.json`.

  The server replaces `/run/hs-gateway/monitor.json` as group `hs-metrics` 0640 (G:2134-2165).
- **Small things.**
  - A 1800 s upstream head timeout (G:1689-1697).
  - The host name (G:2388).
  - Reading `.jsonl.gz` day files (G:4107).

## 2. What Hull and Keel do today

| Need | Today | Where |
|---|---|---|
| Streamed response to a POST | No. `app.sse` registers GET routes only and uses Keel's SSE helpers. A normal route's `Response` has no incremental write. | `runtime/js/routes.c:753`, `runtime/lua/routes.c:616` |
| Keel streamed responses | **HTTP/1.1, in the vendored 3.6.0** (`bedc7c6`). `kl_http_response_begin_stream` sends the head eagerly. Bounded writes go through `kl_http_response_stream_try_writev` (all-or-nothing: `ACCEPTED` / `WOULD_BLOCK` / `TOO_LARGE` / `CLOSED` / `ERROR`). A writable edge (`kl_http_response_stream_on_writable`) re-arms a refused write. Each response has a `stream_capacity`, 1 MiB by default. | `vendor/keel/include/keel/http_response.h:199-340` |
| Keel streamed responses over HTTP/2 | **Not in 3.6.0.** The vendored session's `submit_response` takes a whole body. **Upstream Keel main has it** (`b43d3110`, #538, 2026-11-27; unreleased after 3.6.0): the session's `submit_stream_response` / `resume_body` / `reset_stream` serve the same `kl_http_response_begin_stream` over HTTP/2, with per-stream buffers and per-stream cancellation (RST_STREAM). Hull does not serve HTTP/2 at all today. | upstream `include/keel/http2_server.h:150-167` |
| Truncation | `kl_async_cancel` on the op suspending a streamed response closes the connection without sending anything more, so HTTP/1.1 has no terminating chunk. Upstream Keel resets the HTTP/2 stream. | `async.h:89-117` |
| Exactly-once terminal | Keel guarantees one terminal per op: `kl_async_complete` (`on_resume`) or `kl_async_cancel` (`on_cancel`). | `async.h:33-40` |
| Hangup, to Keel | A suspended connection's client hangup cancels its op (`suspended_hangup`, CANCEL by default). | `http_server.h:231` |
| Hangup, to the app | No. The holder's cancel kills the request's life (`hl_req_life_kill`) and the run is failed, so no app code runs. | `runtime/js/async.c` (hold op, resume wiring) |
| Upstream abort on hangup | **No (verified).** Cancelling a parked `http.async.stream` read only unparks it (`hs_on_request_cancel`). The client connection to the backend stays open until the app calls `close()` or the object is collected, so the backend keeps generating. | `runtime/js/mod_http_client.c:1082` |
| A request waiting for another | **Refused.** A handler left waiting on a promise Hull does not drive is ended at once. Lua has private park / wake tokens (`hull._token` / `_park` / `_wake`, deferred through a 0 ms timer); JS has none. | `runtime/js/async.c:392`, `runtime/lua/async.c:1652` |
| Absolute writes, delete, lock, group | No. `fs.write` reaches only the app root and `@state/`. `hl_cap_fs_delete` is not exposed to apps. | `cap/fs.c`, `cap/fs_policy.c` |
| Upstream head timeout | `http.async.stream` `timeoutMs` is clamped to 10 min (`idleTimeoutMs` ≤ 1 h, `lifeMs` ≤ 24 h). | `types/hull/modules/http-client.d.ts:30-35` |
| Fetches in flight | At most 64 per VM (`HL_HTTP_MAX_INFLIGHT`). | `include/hull/limits/http.h:118` |

## 3. Request cancellation: one model for D1, D2 and D3

A request's **life** (`HlReqLife`) has exactly one terminal transition:

| Terminal | Cause | Committed when |
|---|---|---|
| **completed** | The response was committed. A buffered response was handed to Keel (`kl_async_complete`, or the handler returned), or a stream was ended (`close()` succeeded, or the run completed). | at that call |
| **aborted** (`client_gone`) | Keel cancelled the request's holder op because the client hung up. | in the holder's `on_cancel` |
| **failed** | The run failed: an uncaught error, a tripped budget, a transaction held across a wait, or teardown. | where the run is failed |

Whichever commits first wins, and the others are no-ops. A hangup after the response was
committed is not an abort. A hangup between the handler's return and Keel's flush happens after
commit, so it is not an abort either. The terminal is readable at any time as `req.state` (D2):
`"active"` until one of the three commits.

**Abort is processed in two phases. Cancellation is committed before any notification.**

1. **Commit**, inside the holder's `on_cancel`. No app code runs here, and nothing in it waits.
   - (a) Mark the life aborted, with its reason.
   - (b) **Logically cancel** every runtime-owned resource of the request (§3.1): flip it to a state that refuses further use, and **initiate** its transport abort, if any. Each step is a non-blocking call that returns at once. Physical I/O retirement and storage reclamation happen later (§3.2).
   - (c) Queue the notifications, in this order: each waiter's `onUndelivered` for a value it held (D3), then the request's `onabort` (D2).
2. **Notify.** A 0 ms backend timer runs each queued notification as an entry of its own (§3.3).

**Runtime-owned resources of a request** are those created while the request's live life was the
active one. That is the existing ownership rule for ops (CLAUDE.md "an op belongs to a request
only while the request's live life is the active one"). They are:

- its response stream (D1);
- the Hull ops it has parked, attached or detached;
- the outbound HTTP connections it opened (`http.fetch`, `http.async.*`, `http.async.stream`), aborted at the transport;
- its waiter waits (D3);
- its multipart reads;
- its locks (D4).

Retiring them depends on no app callback: an `onabort` that throws, never runs or was never set
changes nothing about them.

**Compatibility.** Today, a fetch a handler started without awaiting it keeps running after its
request hangs up. Under this design it is aborted with the request. Work that must outlive its
request is started outside one, from a `hull:_task` / `hull._task` task or a timer. The run
already ends on a hangup today, so nothing the handler awaited changes.

**What the handler sees.** Nothing changes from today. The run is failed at commit, and code after
its pending `await` (Lua: after its parked yield) does not run. **`finally` blocks are not
guaranteed to execute after a disconnect.** Cleanup goes in `onabort`, or in the resources'
own retirement. Letting the handler continue with its waits rejected ("cancellation unwinding")
is deferred to a separate design and audit (§9).

### 3.1 Retirement

| Resource | Logical cancellation (at commit, synchronous) | Physical retirement and reclamation (later; owner) |
|---|---|---|
| response stream | state `cancelled`; writable edge removed (`kl_http_response_stream_on_writable(res, NULL, NULL)`); the response pointer dropped; a parked write's continuation cancelled | Keel is already closing the connection (its `on_cancel` path); Keel frees the connection and response. The write's held copy is freed when its continuation is destroyed (§D1 "Retained references"). |
| parked Hull op | its continuation is cancelled (existing `hl_async_ctx_cancel`; Lua abandoned-coroutine mark) | Work the op started (a pool job, a timer) may still be outstanding. Keel's `on_cancel` contract (`async.h:89-98`) is followed: the ctx is marked dead and freed by whichever of the work and the cancel finishes last. This is the existing `HlAsyncCtx` machinery. |
| outbound HTTP | `hl_http_stream_close` / the fetch's equivalent: the stream state becomes `CLOSED`, timers cancelled, `kl_http_client_cancel` (Keel: "removes watcher, closes socket") + `kl_http_client_free`, the backend op cancelled. That it never waits on the peer, TLS included, is asserted by `signal.commit_nonblocking` (§6.2) | The kernel finishes the close. The JS / Lua object is reclaimed by the collector, its finalizer seeing a closed stream. |
| waiter wait | waiter `dead`; deadline timer cancelled; a held value queued for `onUndelivered` | Slot freed by the last of object / ctx / timers (D3) |
| multipart read | existing path | existing path |
| lock | `flock(LOCK_UN)` and descriptor closed (D4) | - |

Each logical cancellation runs once. A resource retired earlier (closed by the app, completed) is
skipped.

### 3.2 Logical cancellation is synchronous; physical retirement is not awaited

Commit makes every resource **unusable** and **starts** its teardown. It never waits for the
teardown to finish: no `poll`, no join, no flush, no `close_notify`. The event loop goes on at
once. What finishes later is owned by the existing mechanisms that already own it:
- Keel's connection release, after `on_cancel` returns;
- the `HlAsyncCtx` dead-mark and refcount for work still in flight;
- the kernel's socket close;
- the garbage collector for script objects.

After commit, nothing Hull holds can produce a byte to the client, send another byte upstream,
resume the handler or run app code, other than the queued notifications. That is the property the
tests check (§6). Physical resources (memory, descriptors held by in-flight pool work) are
reclaimed within the bound of that work's own deadline, which is unchanged from today.

### 3.3 Notification entries

`onabort` and `onUndelivered` each run as a new entry kind. They follow the entry contract:

- They are never run inline from a Keel callback.
- Each one arms the budget, with the callback limit `HL_RUN_CALLBACK`, so 5 s by default.
- The stale-transaction guard runs at both ends.
- JS ends them through `hl_js_entry_end_txn_check`.
- Under `--vm-thread` they run through `hl_vmt_run`.
- Teardown cancels a notification not yet run, and it never runs after that.
- They have no request and no response. `res` and stream writes raise `closed`.

A notification that throws, trips its budget or holds a transaction is logged once and is not
retried. What it was told about is gone anyway: Hull's own resources were retired in phase 1.
**A notification is best effort for the application.** Its failure is not a Hull fault, but the
application must not rely on it for correctness. The gateway's ledger recovers without it (§5).

At most one `onabort` entry runs per request (D2), and at most one `onUndelivered` entry per
accepted value (D3). So the notifications a request can cause are bounded by the request and its
waiters, never by app code repeating a registration.

## 4. Design

### D1. `res.stream()`: one object, raw writes and SSE helpers

```javascript
app.post("/v1/chat/completions", async (req, res) => {
    const s = res.stream({ status: 200, headers: {
        "Content-Type": "text/event-stream", "Cache-Control": "no-cache", "X-Accel-Buffering": "no" } });
    await s.comment("queued");                    // ": queued\n\n"
    await s.event(null, JSON.stringify(chunk));   // "data: ...\n\n"
    await s.write(bytes);                         // raw bytes
    await s.close();                              // clean end
});
```

```lua
local s = res:stream({ status = 200, headers = { ["Content-Type"] = "text/event-stream" } })
s:comment("queued"); s:event(nil, json.encode(chunk)); s:write(bytes); s:close()
```

**Transport-neutral API.** Nothing in the API names a transport mechanism: there are no chunks, no
`Connection`, and no flush. `res.stream()` sends the head immediately, and the body framing is
the transport's own.

- HTTP/1.1 uses chunked transfer coding (vendored Keel).
- HTTP/2 uses DATA frames, through the same `kl_http_response_begin_stream` once Keel is bumped past 3.6.0 and Hull serves HTTP/2. That needs no API change.
- On a transport that cannot stream, `res.stream()` raises code `unsupported`. With today's Keel that cannot happen, because Hull serves only HTTP/1.1.

**State machine.** There is one stream per response:

```
open ──close() ok──────────▶ ended      (terminal: kl_http_response_end_stream, then kl_async_complete)
  │ ──run fails / error────▶ failed     (terminal: kl_async_cancel → truncated)
  └──client gone───────────▶ cancelled  (terminal: Keel cancelled the op; §3)
```

**Exactly-once terminal handling**
- Each stream reaches exactly one terminal state.
- The transition is guarded by the stream's state and by Keel's one-terminal-per-op contract.
- `close()` in a terminal state is a no-op that resolves to `false`; `true` means this call ended the stream.
- When the handler's run completes, Hull ends a still-open stream cleanly.
- If the run fails, Hull moves the stream to `failed`.

**Observable truncation.** `failed` never sends a clean end:
- On HTTP/1.1 the connection closes with no terminating chunk, so a client sees an incomplete body.
- On HTTP/2 the stream is reset (upstream Keel `reset_stream`).
- An app that wants the client to see a reason writes its own error event first. The gateway does.
- A Keel `ERROR` on a write (transport or allocation) also moves the stream to `failed`.

**Bounded backpressure.**
- Every write goes through `kl_http_response_stream_try_writev`, admitted whole or not at all.
- On `WOULD_BLOCK` the write parks on the writable edge (`kl_http_response_stream_on_writable`) and retries from the piece that was refused.
- **At most one write may be in progress per stream**, parked or not. A write made while another is in progress is refused with code `busy` instead of being queued. JS code must `await` each write, and a Lua write yields.

**Buffer ownership.** A write **copies** its argument when it is called, before it returns or parks.
- The caller may reuse or change its string, `ArrayBuffer`, typed array, `MappedBuffer` or `WasmBuffer` as soon as the call returns. A JS `await` is not needed for that, only for ordering.
- The copy is taken after the binding's last app code, as every JS binding takes buffer bytes (CLAUDE.md "A JS binding takes buffer bytes after its last app code"), so a getter cannot detach or resize the source under it.
- An `event` or `comment` is formatted into the same copy (below).

**Memory bound.** Nothing is unbounded, and both terms reuse limits that already exist:
- **In Keel, per stream:** at most `stream_capacity` (`KlHttpServerConfig.stream_capacity`, 1 MiB by default, applied to every streamed response, `app.sse` included) of accepted, unsent bytes. A write larger than the capacity is admitted as capacity-sized pieces, one at a time, so Keel never holds more than the capacity.
- **In Hull, per stream:** the one in-progress write's copy, until its last piece is accepted.
- **Per VM, for all streams:** every copy is held on the VM's off-heap total (`HlOffheapHold`, `shared/offheap.h`), the same budget that bounds async compute inputs, `http.fetch` bodies and `db.async` copies, capped at the VM heap limit. A write that does not fit is refused with code `too_large` before anything is copied. So no write is larger than the heap limit, and all in-progress writes of a VM together stay under it.
- **For the process:** at most `--max-connections` × `stream_capacity` in Keel, plus the heap limit off the heap, per VM.
- A write is charged to the run's budget before the copy (`hl_work_send_units` / `hl_work_sse_units`), so a loop of writes pays for what it copies.

**Partial-write failure.** A write split into pieces can fail after some pieces were accepted (`ERROR`, or `CLOSED` because the client went away). Then:
- the stream becomes `failed` (on `ERROR`) or `cancelled` (on `CLOSED`), never `ended`;
- the write rejects (JS) or raises (Lua) with code `closed`;
- the rest of the copy is freed;
- the client never sees a clean end after a partial write. The terminal is `kl_async_cancel` (truncation), or the connection was already gone.

An `event` or `comment` is one piece unless it alone exceeds the capacity, so in practice an event is never cut at a frame boundary the client can see.

**SSE framing and validation.** `event` and `comment` format exactly as Keel's `kl_http_sse_event` / `kl_http_sse_comment` do (`vendor/keel/src/protocols/http/http_sse.c`), into the write's copy. Keel's helpers write through the unbounded stream writer, so Hull cannot call them on a bounded stream; a conformance test checks Hull's bytes against Keel's for the same input.
- `event(name, data, id)`: an `event:` line, an `id:` line, then one `data:` line per line of `data`, and a blank line.
  - `data` is split on LF, CR and CRLF, as the SSE parser splits.
  - A `name` or `id` holding CR or LF is refused with code `invalid` (Keel refuses it too: it would inject fields).
  - An `id` holding NUL is refused, since clients ignore such an id.
  - A NUL in `data` is passed through: it is data.
- `comment(text)`: one `: ` line per line of `text`, split the same way.
- `write(bytes)` is not validated. It is raw, and the app owns its framing.

**Retained references.** On any terminal state (`ended`, `failed`, `cancelled`):
- the writable edge is removed;
- the stream's `KlHttpResponse` pointer is dropped and never used again, since Keel reuses it for the connection's next request (Keel's streaming contract, "Lifetime", in `vendor/keel`);
- the in-progress write's copy is freed, and its off-heap hold given back;
- the JS / Lua stream object keeps only its terminal state, so a later call raises `closed`, and its finalizer frees nothing twice.

The handler's `req` and `res` objects already follow the request's life (`HlReqLife`), and are unchanged.

**Safe downstream cancellation.**
- The stream is the request's holder while it is open: opening it suspends the connection with the stream's op.
- That also satisfies Keel's rule that the writable edge fires only while the connection is suspended.
- Every op the handler starts while the stream is open runs detached: the upstream request, waits, sleeps.
- When the client hangs up, Keel cancels the stream's op, and §3's commit retires everything, a parked write included.
- No byte is ever written after that: the stream is `cancelled`, and Keel answers `CLOSED` for a released response.

**Other rules**
- Headers set with `res.header` before `res.stream()` are part of the head.
- After `res.stream()`, the other body calls (`json` / `text` / `html` / `bytes`) and a second `res.stream()` raise.
- Status must be 200-599, and not 204 or 304.
- No compression is applied.
- Every call goes through the binding dispatcher.
- A parked write runs the wait gates first, so it is refused inside a transaction or in middleware, and its parked time is excluded from the meter.
- The run deadline (`request_ms`) bounds each uninterrupted stretch.
- `hull test`'s in-process dispatch has no connection, so there `res.stream()` collects the bytes into the test response, and a write never parks.

`app.sse` is unchanged. A stream kept past its run (fan-out) is not supported; use `app.sse` / `ws`.

### D2. `req.signal`: deferred notification, no unwinding

The shape mirrors `app.main`'s `ctx.signal`:

```javascript
req.signal.aborted       // false, then true once §3's commit ran
req.signal.reason        // undefined, then "client_gone"
req.signal.onabort = (reason) => { queue.drop(ticket); log.record({ status: 499 }); };
await req.signal.promise // resolves with the reason; never rejects
```

```lua
req:aborted()            -- nil, then "client_gone"
req:on_abort(function(reason) queue.drop(ticket); log.record({ status = 499 }) end)
```

**`req.state`** (Lua `req:state()`): `"active"`, then exactly one of `"completed"`,
`"aborted"` or `"failed"`, the §3 terminal. It is readable after the request, from any entry
holding the `req` object. It is what an application's recovery path checks to tell a finished
request from a live one, because a **failed** run (an uncatchable error, a tripped budget, a
held transaction) never aborts and so gets no `onabort` (§5). It is read-only. Two small changes carry it:
- `HlReqLife` gains a `terminal` field. Today it records only `live` (0 / 1, `shared/req_life.h`). Each of the three commits sets the field once.
- The `req` object holds a reference to the life, in both runtimes. Today only multipart iterators hold one; the plain JS `req` object made by `hl_js_make_request` does not.

A life is a small heap record, freed by its last reference, so a `req` kept in a closure keeps
only that record alive.

**One notification per request, and a registration cutoff.** The signal has a notification state
with three stages: *armed* (from request start), *scheduled* (an entry is queued) and *done*
(the entry ran, or will never run).

| When | Assign `onabort` (or Lua `on_abort`) | Read `promise` |
|---|---|---|
| active | stored; a later assignment replaces it, `null` removes it; nothing is scheduled | a pending promise is created |
| aborted, not yet scheduled | stored, and **the one** notification entry is scheduled | created, and the entry is scheduled |
| aborted, scheduled | replaces / removes the stored callback; **no second entry**. The scheduled entry calls whatever is stored when it runs, possibly nothing | the existing promise |
| aborted, done (**the cutoff**) | ignored: nothing is stored or scheduled | an already-resolved promise; its reactions run in the reading run's own drain, not as a notification |
| completed or failed | ignored; never called | a promise that never settles (the request did not abort) |

- **At commit**, the notification entry is scheduled only if a callback is stored or the promise was created. Otherwise the stage goes straight to *done*, and nothing is allocated for a request nobody watches.
- **The entry** resolves the promise first (with the reason; its reactions run in this entry's drain), then calls the stored callback, if any, with the reason. It then drops both, and the stage is *done*.
- **Bounded:** a request schedules at most one notification entry over its whole life, whatever the app assigns, how often, or when. Repeated late registration after *done* is ignored, and so is any registration on a request that did not abort.
- **Callback failure** (it throws, trips its budget, holds a transaction) is logged once. The promise was resolved before the call, so it is not affected. Nothing is retried (§3.3). It cannot leak a runtime resource: those were retired at commit.
- Lua has no promise. `req:aborted()` is the flag, and `req:on_abort(fn)` follows the same table.

**Ordering**
- `aborted` and `req.state` flip at commit (phase 1).
- The promise and the callback run at notification (phase 2), never inline from the code that triggered or registered them.
- A request completed before its hangup is never aborted (§3).

**Retirement of the signal.** The callback reference and the promise's resolving functions are released when the stage reaches *done*, or when the request completes or fails. The `req` object may outlive the request in closures. `aborted`, `reason` and `state` keep answering from the life's record, which the `req` object holds (above).

**Explicit links to other resources.** For an operation that is not request-owned (§3, started outside the request) but should stop with it, pass `{ signal: req.signal }`. This works for `http.fetch`, `http.async.*`, `hull.sleep` and `waiter.wait`. An operation given an already-aborted signal is refused before it starts, with code `aborted`.

### D3. `hull.waiter()`: single consumer, single resolution

```javascript
const w = hull.waiter({ onUndelivered: (resv) => ledger.release(resv) });   // best effort
queue.push({ principal, w });
for (;;) {
    const r = await w.wait(15000);           // { woken: true, value } | { woken: false }
    if (r.woken) break;
    await s.comment("queued");
}
// in the request that finishes:
for (let next; (next = queue.shift()); )
    if (next.w.wake(resv)) break;            // false: that waiter is dead or already resolved
```

```lua
local w = hull.waiter({ on_undelivered = function(resv) ledger.release(resv) end })
local woken, value = w:wait(15000)
if next_ticket.w:wake(resv) then ... end
```

**States:** `idle`, `waiting`, `latched`, `pending`, `delivered`, `dead`. The model is
[tla/HullWaiter.tla](tla/HullWaiter.tla).

| From | Event | To | Notes |
|---|---|---|---|
| idle | `wait(ms)` | waiting | parks (a Hull op with a deadline, 1 ms to 24 h) |
| waiting | deadline | idle | `wait` returns `{ woken: false }`; the waiter may wait again |
| idle | `wake(v)` | latched | **wake before wait:** `true`; the next `wait` returns `v` without parking |
| waiting | `wake(v)` | pending | `true`; delivery is deferred to a 0 ms timer |
| pending | the timer runs | delivered | `wait` returns `{ woken: true, value: v }` |
| latched | `wait(ms)` | delivered | returns at once |
| pending | the deadline fires | pending | **timeout vs wake:** the wake was accepted first and wins. The deadline timer is cancelled at accept, and one already in the loop's firing batch (too late to cancel) runs as a no-op |
| any later wait | an earlier wait's deadline runs | unchanged | **stale deadline:** each deadline belongs to one wait (an id); one that runs after its wait was woken, cancelled or replaced does nothing. A new wait can only start after the previous one's own deadline has run, so a stale deadline of an earlier wait cannot end a later one (`FiredIsCurrent`) |
| latched, pending | the waiter is cancelled | dead | **wake before delivery:** the value goes to `onUndelivered(v)` (§3 phase 1c) |
| idle, waiting | the waiter is cancelled | dead | nothing to return |
| any | `wake(v)` once a value was accepted (latched, pending, delivered) | unchanged | **duplicate wake:** `false`; the caller keeps `v` |
| dead | `wake(v)` | dead | `false`; the caller keeps `v` |

**Waiting rules**
- A waiter is cancelled by any of these:
  - its request's abort or failure, when it was parked or held a value for that request;
  - `w.close()`;
  - garbage collection while latched;
  - teardown, which runs no notification.
- Only one `wait` may be parked at a time. A second one is refused with code `busy`.
- `wait` runs the wait gates: it is refused inside a transaction, in middleware, and outside a run.

**Waking rules**
- `wake` may be called from any entry. It never resumes another run inline: the delivery timer is a loop-level entry, as with Lua's `hull._wake`.

**Values**
- A value is any same-VM value: a Lua registry reference, or a JS dup. The waiter holds it from accept until delivery or `onUndelivered`, and releases it after.

**Guarantee: a successful `wake` does not guarantee eventual delivery.** It guarantees that the
value reaches exactly one of `wait` or `onUndelivered`, once, unless the process is torn down
first. The model checks this as `Conservation`, `SingleResolution`, `AtMostOnce` and
`EventuallyResolved`.
- **Value delivery is not application success.** `onUndelivered(v)` is called with the value; that is all Hull promises. The callback may throw or trip its budget before it does anything with it (§3.3). Anything whose correctness matters (a reservation) must be recoverable without the callback, as in §5.
- **Teardown** is the one exception to resolution. Queued deliveries and notifications are dropped and nothing runs. Values held then are gone with the process, and so is any in-memory state they referred to.

**The capacity case is the application's, not Hull's.** Hull holds no inference resource and no
reservation. The gateway keeps an authoritative ledger of its own (§5). A wake hands it nothing
more than a value. The ledger, not the callback, is what keeps a slot from leaking when the woken
request dies before it resumes.

[tla/GatewayQueue.tla](tla/GatewayQueue.tla) models that application pattern with N requests and C
slots, with these adversities:
- hangups at every phase;
- runs that fail with no notification;
- notifications that fail (`NotifyFail`).

It checks `SlotConservation`, `NoOverAdmit`, `LiveHasEntry` and `NoResurrect`, plus the liveness
properties `Terminates` and `AllFreeAtEnd` under the fairness assumptions stated in §6. It is
the gateway's pattern, not Hull code.

**Implementation.** One heap slot is shared by the waiter object, the parked op's ctx, the delivery
timer and the deadline timer, and is freed by whichever releases it last. Each wait's deadline
carries the wait's id, and it acts only if that id is still the parked wait's. This is how Lua's
`HlParkSlot` already works. JS gets a twin. The private `hull._token` / `_park` / `_wake` stay
as they are.

### D4. Absolute writes, `fs.remove`, `fs.lock`: pending security review

**Status: approved in principle.** Implementation waits on its own security review (§4.4). The
proposal it reviews:

```javascript
fs: {
    write: [
        "/run/hs-gateway/",
        { path: "/var/lib/herding-sparks/gateway/credentials.json", mode: "640", group: "hs-gateway" },
        { path: "/run/herding-sparks/gateway-drain.json", mode: "644" },
        { path: "/var/lib/herding-sparks/gateway/.lock", lock: true },
    ],
}
```

#### 4.1 Permissions are manifest-enforced

**Mode and group come from the grant.**
- A call's `mode` may only narrow the grant's mode. With neither set, the default is 0644.
- The group is resolved by name once at startup, before phase 1 of the sandbox (`getgrnam`). The gid is sealed into the policy, and an unknown group fails the manifest.
- There is no owner change: a file is owned by its writer.

**A write is an atomic replace**, in this order:
1. create a temp file 0600 beside the target (`O_EXCL | O_NOFOLLOW`);
2. write it and `fsync`;
3. `fchown(-1, gid)`;
4. `fchmod(mode)`;
5. rename it over the target.

A failed `fchown` or `fchmod` fails the write and unlinks the temp file. No file is ever visible
with a looser mode than granted.

#### 4.2 Safe path resolution

**Shared with the reads.** Absolute writes use the same resolver as #1258's absolute reads:
- the grant's directory is anchored as a held descriptor;
- every component is walked from it;
- no symbolic link is followed below the anchor;
- the leaf is opened with `O_NOFOLLOW`;
- `.hull` is reserved.

**Refused grants**
- Everything #1258 refuses: `/`, home and above, `~/.hull`, and overlaps with the app or state directory.
- Anything under `/proc`, `/sys` and `/dev`.
- A file grant reaches its name, plus Hull's temp names beside it, and nothing else in the directory.

**Kernel grant**
- The granted directory gets `rwc`: Seatbelt `subpath`, unveil, Landlock.
- The capability layer is narrower, and is the boundary for a file grant.

**Live databases.** A write or remove of a live database file is refused (`database_file_in_use`), as today.

#### 4.3 `fs.remove(path)` and `fs.lock(path, { timeoutMs })`

**`fs.remove(path)`**
- It unlinks one file, or a symbolic link as a name, under a write grant.
- It does not remove directories and is not recursive.

**`fs.lock(path, { timeoutMs })`** takes an exclusive `flock` on a file under a `lock: true` grant:
- The lock file is created 0600 if it is missing.
- It is non-blocking: `LOCK_NB` is polled every 10 ms as a Hull-driven wait until `timeoutMs` (default 5 s, at most 60 s), and a timeout fails with code `timeout`.
- It is compatible with any other `flock` user on the same file, so the Python gateway CLI and a Hull one can run side by side.

**Who owns a lock.** The owner is the **execution scope** that took it: the run, meaning the entry and every continuation of it. The lock is released automatically, exactly once, when that scope terminates for any reason:
- completion;
- an uncaught exception;
- a tripped budget or deadline;
- a held transaction;
- the request's abort (§3, phase 1);
- teardown.

A lock is **not** released when the run merely waits: it is held across its own awaits / yields. It is also released by `release()`, which is idempotent, and its descriptor is closed when the lock object is collected.

#### 4.4 Security review checklist (to be done before implementation)

1. **Threat model**
   - An app with absolute write grants is the new attacker capability.
   - What a compromised VM can do with each grant shape: a directory, a file, a lock.
2. **TOCTOU**
   - The anchor descriptor's lifetime versus a directory replaced after startup.
   - Rename-over behaviour when the target is a directory or a socket.
3. **Group resolution**
   - NSS before the sandbox.
   - A group renumbered after startup.
   - `fchown` as root to a group outside the process's groups.
4. **Landlock coarseness**
   - The directory-level `rwc` grant on Linux versus a file grant.
   - What the capability layer must refuse: other names in the directory, and hard links.
5. **Running as root**
   - Root-owned output.
   - `O_NOFOLLOW` plus the anchors against a planted link in a root-written directory.
6. **Locks**
   - Lock-file creation in a shared directory.
   - Release on every scope end (§4.3), including the Lua abandoned-coroutine and JS failed-tag paths.
7. **Interaction with `--verify-sig`**, the manifest seal, and `hull inspect` disclosure.
8. **Stable lock-file identity.** `flock` locks an inode, not a name. If the lock file is unlinked or replaced while held, two lockers hold "the lock" on different inodes. To review:
   - Hull never removes or replaces a `lock: true` file. `fs.remove` and the atomic-replace write refuse it.
   - After `flock` succeeds, Hull compares `fstat` of the descriptor with a fresh `fstatat` (dev, ino) of the name. On a mismatch it unlocks and retries within `timeoutMs`.
   - The Python gateway does not do this check, so mixed operation is only as safe as the Python side: no one may delete the `.lock`.
9. **Crash durability.**
   - A write is durable once it returns: the temp file is fsynced, renamed over, and the directory fsynced. That is today's `fs.write` path (`cap/fs.c`, `hl_meter_fsync` of the file and of the parent), unchanged.
   - A crash before the rename leaves the old file intact plus an orphaned temp. The review must decide whether the orphan is swept, by name pattern and age, or left.
   - A crash releases every `flock` (the kernel drops it with the descriptor), so a crashed holder never wedges the lock.
   - `fs.remove` is not fsynced by default. To decide: an option, or always.
10. **Capability-layer enforcement versus kernel granularity.** The boundary differs per kernel, and the review must state it per platform:
    - The capability layer enforces the grant exactly: one file name, its temp names, the lock flag, mode and group.
    - Seatbelt can express a file grant as a `literal` plus the temp names.
    - Landlock can only grant the directory (file rules cannot create a sibling).
    - unveil grants a path.
    - So on Linux a compromised VM that bypassed the capability layer could write any name in a granted directory. For each grant the review checks whether that wider kernel grant is acceptable, or the file belongs in a directory of its own.

#### 4.5 Out of scope

- recursive delete, `rename`, `mkdir` alone, owner changes;
- append (the usage ledger moves to SQLite under `@state/`).

### D5. Small items

- **Upstream head timeout.**
  - The configurable maximum for the async calls (`http.fetch`, `http.async.*`, `http.async.stream`) goes from 10 min to 1 h.
  - The default is unchanged: manifest `http.timeoutMs`, else 30 s.
  - The synchronous calls keep 60 s, since they block the loop.
- **Host name.** `app.process()` gains `hostname`, read with `uname(2)` at each call. It needs no grant.
- **`hull/compress`.** A base cap module: miniz is already vendored, and it adds no authority.
  - `gzip(bytes, { level })`, level 1-9, default 6.
  - `gunzip(bytes, { maxBytes })`.
  - Decompressed output is bounded by `maxBytes`, by default the smaller of 64 MiB and the VM heap limit, and never above the heap limit. Past it the call fails with `too_large` before allocating more.
  - Input and output are charged per byte before the work.
  - Lua, JS and TypeScript declarations.

### D6. Settings, and measuring before `limits.http_inflight`

**Per-client limits.** Behind cloudflared every request comes from 127.0.0.1, so the gateway turns
the per-client transport limits off with `limits = { per_ip_concurrency = 0, per_ip_connections = 0 }`.
Alternatively it lists cloudflared in `trusted_proxies` and keys on X-Forwarded-For.

The global bounds stay:
- `--max-connections`;
- the header and keep-alive deadlines;
- `route_concurrency`;
- the VM heap limit;
- the 64 in-flight fetches.

**Three capacities are kept separate:**
- **Transport:** connections open, queued requests included. Bounded by `--max-connections`. Each queued or streaming request holds one connection and no fetch while it waits on its waiter.
- **Gateway queue:** tickets per principal and in total. This is the gateway's own policy, and its `429 too_many_pending`.
- **Inference:** slots per backend alias, from the capacity files. This is the gateway's own policy.

**Measuring before `limits.http_inflight`.** An active relay holds one upstream stream, plus a short `/tokenize` and occasional `/health` probes. The decision on the knob waits on a measurement against the shipped capacity files:
- the peak concurrent Hull fetches, equal to active streams plus tokenize plus health;
- with queued and active requests at the configured maxima, on one node.

The 64 cap stays unless that peak comes within a margin of it.

## 5. The gateway on top (application code)

The gateway keeps an **authoritative reservation ledger** in its own memory. Hull holds no
inference resource:
- Each slot of an alias is either free or held by one entry `{ id, owner: req, state: "offered" | "held" }`.
- **`release(id)` is idempotent.** It frees the entry if it still exists, then hands the slot to the first live ticket by `wake(id)` (state `offered`), or marks it free. A second release of the same id does nothing.
- **Fast paths, best effort:**
  - `onUndelivered(id)`: a woken request died before it resumed;
  - `onabort`: a running request's client hung up;
  - the handler's own end.

  Each calls `release(id)`, and any of them may fail or never run (§3.3, D3).
- **Recovery:** a periodic sweep (`app.every`, e.g. each second) calls `release(id)` for every entry whose owner's `req.state` is not `"active"`. This covers a failed notification, a failed run (which gets no notification) and an application bug that forgot a release. A live owner's entry is never touched.
- **Claiming:** a woken request resumes and moves its entry from `offered` to `held`. A sweep runs only between entries on the one loop thread, so it never interleaves with the claim.

The request handler then runs these steps:
1. Authenticate.
2. Apply the per-principal caps.
3. Call `res.stream()` early if it will queue.
4. Queue on a `hull.waiter`, sending `: queued` on each timeout.
5. Claim the slot.
6. Run `/tokenize`.
7. Open `http.async.stream` to the backend. It is request-owned, so it is aborted at commit on a hangup.
8. Relay events through `hull/sse-client`, with `: keepalive` when a read idles 15 s.
9. Record usage and the audit line, and release, at the end. On a hangup, the `499` record and the release run in `onabort`, and the sweep backs that up.

**Liveness assumptions** (the WF conditions of GatewayQueue.tla), stated so a deployment knows what
it relies on:
- every request arrives, and a running one finishes unless it hangs up or fails (the relay's own deadlines guarantee that);
- Hull delivers a wake and calls a queued notification (its success is **not** assumed);
- the sweep timer keeps running and a sweep pass completes.

Teardown is outside the model: the ledger is process memory and ends with the process.

Everything else uses what v0.30.2 added. The admin verbs are `app.main` in the same binary (D4).

## 6. Qualification

### 6.1 The models

`make check-tla` (`scripts/check_tla.sh`) checks both models and every fault variant. The setup is
documented in [tla/README.md](tla/README.md).

**Toolchain**
- TLC is pinned to **tla2tools.jar v1.7.4 (TLC 2.19, 2024-08-08)**, a fixed release, by SHA-256 (`936a2620...0e88`, in the script).
- The script fetches it once into `build/tla/`. `TLA_JAR=` uses a local copy, which is still checked.
- It needs Java 11 or later: `brew install openjdk`, `apt install default-jre-headless`, or `JAVA=` pointing at a JDK.
- The tlaplus `v1.8.0` download is a rolling pre-release, so it is not pinned.
- CI runs the same script with the same pin (PR 3).

**Results (2026-12-01, TLC 2.19)**

| Model | Distinct states | Result |
|---|---|---|
| `HullWaiter` (3 waits, 2 refused wakes) | 200 | clean |
| `GatewayQueue` (4 requests, 2 slots) | 9,448 | clean |

**Fault variants** (`tla/mutants/`, one directory each, with the violation it must produce in
`EXPECT`): all nine are caught.

| Variant | Fault | Caught by |
|---|---|---|
| `W1_duplicate_wake` | a second wake is accepted | `Conservation` |
| `W2_cancel_drops_value` | cancellation loses a held value | `Conservation` |
| `W3_deliver_to_dead` | a value is delivered to a dead waiter | `Conservation` |
| `W4_stale_deadline_across_waits` | a deadline both ends its wait at expiry and runs again later, ending the next wait | `FiredIsCurrent` |
| `W5_deadline_beats_wake` | a deadline in the firing batch ends a wait an accepted wake made pending | `HeldMatchesState` |
| `G1_no_sweep` | the ledger has no recovery sweep (notifications can fail) | `Terminates` (liveness) |
| `G2_release_not_idempotent` | a second release frees a slot again | `SlotConservation` |
| `G3_sweep_live_owner` | the sweep releases a live request's entry | `LiveHasEntry` |
| `G4_wake_dead_ticket` | the releaser hands a slot to a dead ticket | `NoResurrect` |

**Fairness assumptions**
- **HullWaiter:** only the runtime's own deferred steps are fair. These are the 0 ms delivery (`Resume`), the deferred `onUndelivered` call, and an armed deadline timer expiring and running. The application's steps (`Wait`, `Wake`), the world's (`Cancel`) and `Teardown` are not fair.
- **GatewayQueue:** as listed in §5. `NotifyOK` and `NotifyFail` are fair only as a pair: the call happens, and its success is not assumed.

**Exceptions to the liveness properties**
- **Teardown.** In HullWaiter, `EventuallyResolved`, `QueuedNotified` and `WaitEnds` each hold "unless torn down". Values held at teardown are counted in `torn` (`TornOnlyAtTeardown`).
- **GatewayQueue** does not model teardown: its ledger ends with the process.

### 6.2 Qualifying both runtimes

**Both runtimes run one test per model transition and race**, in Lua and JS:

| Model step / race | Test |
|---|---|
| wait, timeout, wait again | `waiter.timeout_then_wait` |
| wake before wait (latched) | `waiter.wake_before_wait` |
| wake while waiting, delivery by timer | `waiter.wake_delivers_deferred` (checks no inline resume: the waker's code after `wake` runs first) |
| deadline fires after an accepted wake | `waiter.wake_beats_deadline` (and with the deadline already in the firing batch: both timers due in one loop tick) |
| an earlier wait's deadline after a later wait started | `waiter.stale_deadline_ignored` |
| duplicate wake | `waiter.duplicate_wake_refused` (caller keeps the value) |
| wake to dead | `waiter.wake_dead_refused` |
| wake, then abort before delivery | `waiter.undelivered_on_abort` (`onUndelivered` once; `wait` never returns) |
| latched, then collected / closed | `waiter.undelivered_on_close` |
| second parked wait | `waiter.second_wait_busy` |
| wait in a transaction / middleware | `waiter.wait_refused_*` |
| `onUndelivered` throws / trips its budget | `waiter.undelivered_callback_fails` (logged once, not retried, value released) |
| teardown with a pending delivery | `waiter.teardown_no_notify` (`e2e_teardown.sh` leg) |
| `onabort` assigned before / after commit / after done, replaced, removed | `signal.registration_table` (one test per row of D2's table; at most one entry) |
| `onabort` throws; promise still resolved | `signal.callback_fails` |
| `req.state` for each terminal | `request.state_terminal` |
| commit retires without waiting | `signal.commit_nonblocking` (a stalled peer: the loop serves another request at once) |

**End to end**, `e2e_gateway_primitives.sh` exercises the primitives with a fake backend that
counts disconnects. Both runtimes and `--vm-thread`:
- C = 1 with three clients;
- a hangup while queued, while pending after a wake, and while relaying;
- assertions:
  - the slot always returns, with `onUndelivered` and `onabort` made to throw (the sweep recovers it);
  - the backend sees the disconnect within 100 ms;
  - `onabort` runs once;
  - no byte is written after a hangup;
  - a failed run truncates.

## 7. Plan

The five PRs are kept. Each covers both runtimes and includes TypeScript declarations,
`docs/app_api_reference.md`, a CHANGELOG entry and invariant lint rules for the new entry kinds.

| PR | Content | Depends on |
|---|---|---|
| 1 | D1 `res.stream()` | - |
| 2 | D2 `req.signal`, `req.state`; §3 commit / notify; logical cancellation of request-owned resources (upstream abort) | 1 (the stream is a holder) |
| 3 | D3 `hull.waiter()`, `onUndelivered`; `make check-tla` in CI (pinned TLC); the qualification matrix | 2 (§3 phase 1c) |
| 4 | D4, after its security review | - |
| 5 | D5 | - |

PRs 1-3 are built in that order after this design is reviewed. 4 and 5 are independent.

**New invariants** go in `scripts/check_invariants.py` with fixtures:
- **INV-18:** a notification entry (abort, undelivered) is scheduled through the shared deferred-entry helper, never called inline.
- **INV-19:** a resource created under a request's life registers with that life's retirement list.

## 8. Decisions (2026-12-01)

1. **D1:** one `res.stream()` object with raw writes and SSE helpers, bounded backpressure, exactly-once terminal handling, observable truncation and safe downstream cancellation. The public API is transport-neutral (§2: HTTP/2 streaming is in Keel main, not in 3.6.0).
2. **D2:** deferred `onabort` notification without handler cancellation unwinding. Runtime-owned resources are retired automatically and independently of app callbacks, cancellation is committed before notification, and `finally` is not guaranteed after a disconnect. Unwinding is a separate design.
3. **D3:** a runtime-managed waiter, single consumer and single resolution, with defined races. A successful wake does not guarantee delivery, and `onUndelivered` returns the value. It is modelled in TLA+ and qualified in both runtimes.
4. **D4:** absolute writes, remove and non-blocking `flock`-compatible locking in Hull, with manifest-enforced permissions, safe resolution, and lock release at the owning scope's termination. It gets a separate security review.
5. **D5:** a configurable 1 h head-timeout maximum, `hostname`, and `hull/compress` with bounded decompression.
6. **D6:** the per-client limits are off behind cloudflared, and the global bounds are kept. Measure before deciding `limits.http_inflight`. Transport, gateway queue and inference capacity are kept separate.
7. Hull and Keel get no inference-specific behaviour.

**Second review (2026-12-01), narrow revision:**
1. Application cleanup is separate from value delivery. Notifications are best effort. The gateway's correctness rests on an idempotent, recoverable reservation ledger of its own (§5). Hull holds no inference resource. `req.state` (D2) is the generic fact recovery needs. GatewayQueue.tla models failing notifications and failed runs, and states its liveness assumptions.
2. D2's registration has a cutoff and allows at most one notification entry per request, with the promise settling independently of the callback (the D2 table).
3. D1 has a complete memory bound on existing budgets (Keel `stream_capacity`, the VM off-heap total). Writes copy at the call. Partial-write failure, SSE validation as Keel's, and the release of retained references are defined.
4. §3 separates synchronous logical cancellation (and initiating a transport abort) from physical retirement, which is never awaited and is owned by Keel, `HlAsyncCtx`, the kernel and the collector.
5. The models cover notification failure, teardown (qualified), and a deadline already in the loop's firing batch; fairness is documented; nine fault variants are kept and reproducible (`make check-tla`).
6. The D4 checklist adds lock-file identity, crash durability, and capability versus kernel granularity. D4 stays blocked on its review.
7. The five-PR plan is unchanged. There is no cancellation unwinding, no HTTP/2 serving, and no generic resource framework.
8. TLC is pinned (v1.7.4 / TLC 2.19, SHA-256) and the toolchain is documented.

## 9. Deferred

- **Cancellation unwinding.** On abort, pending waits would reject with code `aborted` and the handler would continue detached, so `finally` runs. This changes every cancel path in both runtimes: Lua marks an abandoned coroutine and frees its op, and JS fails the run's tag. It needs its own design and audit.
- **HTTP/2 serving in Hull, and the Keel bump past 3.6.0.** The API above needs no change for it.
- **Streams kept past their run** (fan-out over `res.stream`).
