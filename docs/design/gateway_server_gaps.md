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
| **completed** | The handler's run ended normally, its response committed. | when the run ends |
| **aborted** (`client_gone`) | Keel cancelled the request's holder op because the client hung up **before the response was committed**. | in the holder's `on_cancel` |
| **failed** | The run failed: an uncaught error, a tripped budget, a transaction held across a wait, or teardown. | where the run is failed |

**The request's terminal is the end of its lifecycle, not of its response.** It is the authoritative
request state, not the lifetime of every continuation that came from it (fourth review):
- **Request-owned execution** is the handler's run while the request is active. Only it may use the response, the request body, the request's waits and resources.
- **Detached execution** is code that came from the handler and runs after the terminal: an un-awaited chain of a completed handler, or a handler waiting on a promise Hull does not drive, whose request ends with its frame. Hull lets it run, as today. It has no request authority: `res`, the body and `res.stream()` refuse it, its ops are detached and owned by no request, and no terminal ever changes back.
- A continuation that another request's drain runs is detached execution too. It must not take that request's authority or be cancelled with it (`hl_js_run_foreign`). It does still borrow that request's budget and middleware restriction, which is a separate, existing defect (#1268).
- **The gateway uses only Hull-driven waits for work that owns a reservation**, so such work is always request-owned. Before it starts inference it checks that its reservation is still the one it was given (identity, not only the slot) and that its own `req.state` is `active`, and it releases by identity. A stale continuation then neither uses a reclaimed reservation nor releases a successor's. This is gateway policy; Hull does not enforce it.

Two events are kept apart:
- **Response committed:** the client has everything it will get. For a buffered response this is when the run ends: Hull sends `res` as the handler left it. For a stream it is a successful `close()`.
- **Request terminal:** the handler's run is over as request-owned execution.

`req.state` reports the terminal, so it stays `"active"` while the handler's run goes on, even
after its response was committed (qualification: early stream close, below). An undriven wait ends
it as `"failed"`. Whatever the
application owns for that request, a reservation say, therefore cannot be reclaimed by a sweep
over `req.state` while the handler may still use it.

**Early stream close followed by more handler code:**
- `s.close()` commits the response: the clean end is sent, and Keel's op is completed, which releases the connection for the client's next request.
- The run goes on. Its later ops run detached and belong to the request's life, which stays live.
- A hangup after the close is not an abort: the response is complete, so nothing is retired and no `onabort` runs.
- `req.state` turns `"completed"` (or `"failed"`) when the run ends.
- Today a resume that finds the connection no longer held kills the life and ends the run (`runtime/js/async.c`, resume wiring). PR 1 changes this for a request whose response is committed: its run continues detached.

Whichever commits first wins, and the others are no-ops. A hangup after the response was
committed is not an abort. A hangup between the handler's return and Keel's flush happens after
commit, so it is not an abort either. The terminal is readable at any time as `req.state` (D2):
`"active"` until one of the three commits.

**A terminal `req.state` says nothing about remote work.** It reports the handler's execution in
this process. An upstream request aborted at commit (§3.1) has been closed by Hull, but whether
the backend has stopped generating is the backend's business. Hull never waits for remote
retirement. Logical admission capacity (the gateway's ledger) and physical inference execution
(the backend's own concurrency limit, e.g. a server's parallel slots) are separate. The backend's
limits stay independently enforced and are the bound on physical execution.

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
open ──close() / run ends──▶ ended      (kl_http_response_end_stream; released as D1a says)
  │ ──run fails / error────▶ failed     (stream_error; released as D1a says → truncated)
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
- While the stream is open the request's single holder op has the connection suspended (D1a).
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
- It is refused where D1a says: on a multipart route, while an op holds the connection, in middleware, on another request's `res`.
- A parked write runs the wait gates first, so it is refused inside a transaction or in middleware, and its parked time is excluded from the meter.
- The run deadline (`request_ms`) bounds each uninterrupted stretch.
- `hull test`'s in-process dispatch has no connection, so there `res.stream()` collects the bytes into the test response, and a write never parks.

`app.sse` is unchanged. A stream kept past its run (fan-out) is not supported; use `app.sse` / `ws`.

### D1a. One owner of the response (fourth review)

**Why.** The first implementation inferred who has the connection from `held`, `stream`,
`responded`, `run->hold`, `attached` and a pending timer, at about ten sites in two runtimes. A
second review found, and native probes reproduced, sites that disagree: the next keep-alive
request answered in place of its own answer, runs never finished, connections never released, a
server crash and a use-after-free. This section replaces the inference with one recorded state.

**The state** (`HlReqLife.owner`, both runtimes), changed only by the functions below:

| State | Meaning | Keel |
|---|---|---|
| `FREE` | a Keel frame of this request is on the stack | nothing suspended |
| `OP` | one Hull op of the run has the connection | suspended by that op |
| `HOLDER` | the request's single holder op has it | suspended by the holder |
| `RELEASING` | the response is final; the holder is due ("Release" below) | suspended by the holder |
| `DONE` | given back to Keel | - |
| `GONE` | Keel cancelled the suspended op | - |

**One holder per request.** JS's run-hold op and the stream's holder become the same op. Keel
cannot transfer a suspension from one op to another, but nothing needs transferring when both
roles are one op: opening a stream in `HOLDER` adopts it, with no Keel call.

**Functions** (`shared/req_owner.h`, used by both runtimes; nothing else writes the state):

| Function | From | To | Called by |
|---|---|---|---|
| `take_op` | `FREE` | `OP` (else the op runs detached) | an op that parks |
| `op_resumed` | `OP` | `FREE` | the op's resume, inside Keel's completion |
| `stream_open` | `FREE`, `HOLDER` | `HOLDER` (else refused) | `res.stream()` |
| `commit` | `HOLDER` | `RELEASING` | `close()` |
| `frame_end` | see below | | the end of **every** frame: handler, op resume, detached resume |
| `released` | `RELEASING` | `DONE` | the exit of the outermost entry, the holder's `on_deadline`, or teardown: the only completion of the holder |
| `hangup` | `OP`, `HOLDER`, `RELEASING` | `GONE` | the suspended op's `on_cancel`, from the loop or from inside a frame |

**`frame_end` is one rule.** The run is *over* when it ended or failed, or when it waits only on a
promise Hull does not drive and none of its ops is left.

| Owner | Run over | Run still waiting |
|---|---|---|
| `FREE` | send, `DONE` | `HOLDER` (its ops are detached) |
| `OP`, a suspended op | nothing: that op's resume ends the request | nothing |
| `OP`, a body read the run left parked | the read is dropped (`read_left`), then as `FREE` | nothing |
| `HOLDER` | `RELEASING` | nothing |
| `RELEASING`, `DONE`, `GONE` | finish the run only | nothing |

A send happens in exactly two places: `frame_end` in `FREE`, and `released`. Finishing the run
(ending or cutting the stream, logging its error, its terminal) does not depend on the owner, so a
run that ends after `close()` is finished like any other.

**Release: at the end of the outermost entry, with the deadline as fallback.** `commit` and
`frame_end` take the holder from `HOLDER` to `RELEASING`, put it in the runtime's due slot if that is free, and
set its op's `deadline_ms` to a past time. A due holder is then completed (`RELEASING` to `DONE`) by whichever
comes first, through the one function that makes that transition. One slot
is enough: see "Several holders in one entry".
1. **The exit of the outermost Hull entry**, on the loop thread, once the VM has returned, the op's own cleanup is over, and under `--vm-thread` the baton is back. In Commit A a holder becomes due only at the end of a detached JS resume, and every detached resume ends in `hl_async_ctx_resume_detached`, so the exit is that function's last statement (its ctx and continuation already freed). On the VM thread - JS's `hull.sleep` timer runs `hl_async_ctx_resume_detached` there, where completing would run Keel and a TLS redispatch would run the next handler with nothing able to abandon it - the exit does nothing, and the loop-side caller (`js_sleep_timer_fire`) exits once the baton is back.
2. **The holder's deadline**, swept once per tick, for what no exit completed. Every completion by the deadline is logged (WARN), and so is every exit that leaves a due holder to it (below): in Commit A none is reachable.

**Completion is not delivery.** The exit *completes* the holder: the request's life ends and Keel is handed the response, before the next entry runs. Delivering it is Keel's: Keel makes one immediate write at completion, and owns what is left - partial writes, TLS segments (one per write call: over TLS only the status line goes out immediately), socket backpressure - on later loop ticks. Hull does not wait for delivery: that would couple VM scheduling to the network. The contract:
- **Hull** ends the request's lifecycle and initiates the response at the first eligible exit, never waiting for the deadline.
- **Keel** owns subsequent transport progress.
- **Shutdown** follows the configured drain policy: with `--drain-timeout 0`, output still pending is not waited for.
- **Non-reentrancy** is mandatory (below).
F1 (the deadline-only release) is closed under this contract; full delivery is not an implicit responsibility of the exit.

**While stopping** there is no flush, but there are exits: the pool's teardown runs the `done_fn` of
each op that had finished, and such a resume can end a run, whose response `main` delivers. Its exit
therefore completes as any other. Nothing is dispatched, for the reason above. **Commit B** must
first end the connection's keep-alive (`req.keep_alive`, and `res.keep_alive` while no header byte is
out), since its completion could dispatch, and Keel's own drain ends keep-alive only when the drain
timeout is not 0. What is still due after the pool is cancelled. *On `main` and here, a TLS response
finished in the pool's teardown is cut short after its status line:* the loop that would write the
other segments has stopped. Not changed by this design.

*The deadline alone was rejected.* Keel's tick waits, dispatches, then sweeps. A run that ends in the
timer phase is answered only after every event of the next tick was dispatched. Measured against
`main`: the finished response was lost when the next entry never returned (the `--vm-thread` hard
ceiling) and at `SIGTERM` with `--drain-timeout 0`, and was late by the whole of the next blocking
entry. An earlier version of this section said the window was one tick at loop stop. It was not.

*Why the exit is safe.* A resume already runs arbitrary app code, so whatever called the entry
tolerates anything a handler can do. Completing adds one thing: Keel drives
that connection - and that can include dispatching the connection's next request inside the
completion. *For a buffered response it cannot:* over TLS Keel writes one segment per call and the
status line is a segment of its own, so a buffered response never finishes inside the completion;
plaintext never redrives (a pipelined request ends keep-alive); on a completion loop the send is
posted. *For an SSE run completed through its hold it can, in Commit A:* the stream's bytes were
written inline before the run ended, so the completion finishes the response, keeps the connection
alive, and over TLS `kl_http_conn_redrive_tls` dispatches a request already held in the TLS engine
(Keel's code; a probe of that path did not show it). That is not new with this design - the deadline
sweep's completion redrove the same way - and it is safe: the nested dispatch is an ordinary entry,
on the loop thread (the exit never runs on the VM thread, so it takes the usual hand-off), and it
cannot make a holder due except through a synchronous resume, which only a failure to arm a 0 ms
timer produces. (Earlier versions said no dispatch could happen there in Commit A; that holds for
buffered responses only.) Commit B's streams make it the common case, so the rules and the model
allow for it. So the exit
- runs only at the outermost level, on the loop thread, with no VM code and no op cleanup on the stack. Checked in every build: not on the VM thread, and not while a Hull binding call is in progress (the runtime's binding depth; C reached from QuickJS otherwise - a finalizer, the module loader, the interrupt handler - is not counted, and reaches no detached resume). "No op cleanup on the stack" holds by placement: the exit is the last statement of `hl_async_ctx_resume_detached`, after the ctx and continuation were freed. An exit skipped under a binding call (reachable only if Keel cannot arm the 0 ms timer of a synchronous resume) is logged and leaves the holder to its deadline;
- touches nothing of the entry that exited after the first completion;
- is not re-entered: an entry nested in a completion leaves its holder to the deadline (logged). In Commit A no holder can become due inside a completion - Keel dispatches from one only for an SSE holder over TLS (above), and that entry can make a holder due only through a synchronous resume (a timer-arm failure); HTTP/2 has no held connection - so the guard is defensive; see "Commit B prerequisites" for when it is not;
- completes at most one holder, so a chain of redispatches cannot hold the loop;
- empties the slot before completing, and a hang-up empties it too, so neither path can use a freed holder.

**Several holders in one entry.**
- *Directly, in Commit A: no.* A holder becomes due in one place, the end of a detached JS resume, for the run that resume belongs to. Each such resume is an entry of its own with its own exit, also when Keel's pool or the exec broker delivers several in one loop callback.
- *By a microtask: no.* Another run's job runs in the drain, but a run's end is processed only by a resume of its own continuation.
- *So there is one slot, not a list.* The exit completes the one holder in it. If it is taken, or no exit completed the holder, the holder's own deadline completes it. A count, an order and a bound would add nothing.
- *In the stream (Commit B): a stream belongs to the run that opened it.* Holding a reference grants nothing: `write`, `event`, `comment` and `close` are refused, coded `not_owner`, to code of any other run or request, as `res.stream()` already is. Otherwise one request could end, and so make due, another's response.

*What can still be lost.* A response whose own entry never returns after ending its run, as on
`main`; and one left to its deadline (a second in one entry, or ended in an entry nested in a
completion - neither reachable in Commit A), if that entry or the next never returns, or the server
stops first. And, by the transport contract above, the part of a completed response Keel had not
written yet: over TLS everything after the status line, and over plaintext what did not fit the socket
buffer, when the next entry blocks (it then waits behind it), the `--vm-thread` hard ceiling ends the
process, or a `--drain-timeout 0` shutdown stops the loop.

*Tracked separately: output starvation in `--vm-thread` standby.* While the loop thread is in standby
(an abandoned run's native call), Keel moves no output for connections it holds, a completed response's
remaining segments included. This is not accepted as a permanent property of Hull, and is tracked as
its own item; it is outside F1.

*Commit B prerequisites.* In Commit B a stream's bytes may all be out inside a completion, so Keel may
dispatch the connection's next request there, and a holder can become due inside a completion. The
non-reentrancy guard then leaves that holder to its deadline, which is F1's behaviour again. Before
Commit B lands, a nested holder must be completed promptly without re-entering the exit - for instance
by the enclosing exit, after its completion returns, under a bound - and `EntryExit.tla` must model it.
Non-reentrancy and timely completion are separate requirements; Commit B must meet both. The
deadline fallback (`hl_js_hold_due`) completes a holder without going through the exit, so it does
not set the slot's `completing`: an exit nested in a deadline-driven completion would not be refused.
Unreachable in Commit A (no dispatch from a completion); Commit B's guard must cover both paths.

*Tests.* `tests/hull/cap/test_due.c` (the slot: once, cleared by a hang-up, not under a binding call,
not re-entered, a second holder refused - a death test in strict builds - and the detached resume's exit
after cleanup); `tests/e2e_entry_exit.sh` (a run ended right before a blocking entry: plaintext whole,
TLS and an 8 MB body started, then whole; the `--vm-thread` ceiling exit and a SIGTERM with drain 0 after
a completed response; every leg without a deadline fallback and with every request object reclaimed).
On the deadline-only baseline the same e2e fails its six timeliness checks.

**The two models.** `ResponseOwner.tla` assumes what `EntryExit.tla` establishes, and the reverse:

| | Assumes | Guarantees |
|---|---|---|
| `ResponseOwner` | its `Release` happens only with no frame on the stack; it happens eventually, or the process ends; it happens once | `RELEASING` is entered once per request, only with the holder linked; nothing of the request touches the connection afterwards; a hang-up takes `RELEASING` to `GONE` |
| `EntryExit` | a holder becomes due at most once, inside an entry, by `HOLDER` to `RELEASING`; only a hang-up or a completion ends it | completions run outside VM code and cleanup; at most one per holder; none after a hang-up; no later outermost entry starts over a due holder an exit could have completed |

That each module's guarantees discharge the other's assumptions is a **reviewed argument, not a
checked refinement**: TLC checks each module alone, and no refinement mapping is checked.

`tla/EntryExit.tla` models the boundary, the slot, arbitration with the deadline, nested dispatch,
nested entries, entries that never return, hang-ups and teardown: 10,009 states, 20 states reached,
and 17 variants caught.

**Failures**
- *The holder cannot be armed by `res.stream()`*: the call raises, nothing changed. The holder is armed **before** the head is sent.
- *The head fails after the holder was armed* (part of it may be out): the stream is cut and released, and the call raises `closed`. It is never reported as `unsupported`, after which a second head could be sent.
- *`frame_end` cannot arm the holder for a run waiting on detached ops*: the run is failed and settled, its other ops no longer continue it, and the frame answers 500.
- *An op cannot be started*: the call raises, the owner is unchanged.
- *A hang-up inside a frame* (Keel cancels on a failed write): `GONE` at once; the code runs on to the frame's end, which settles the run.

**Exactly once.** A run is settled once, however many of its ops resume later; a refused call changes
nothing; `DONE` and `GONE` are final, so a released response never regains the connection or touches
the next request. Owner, terminal (`req.state`), run lifetime and execution context are four separate
things: the owner says nothing about which context a continuation runs in (#1268).

**A parked body read** (`req.multipart()`) takes the connection as an op does, but nothing is
suspended and nothing owes it a resume: the client may never send the rest. A run that ends with
only such a read left does not wait for it (O20): the read is dropped (`read_left`) and the frame
answers - at the end of a resume, of a multipart pump, and of the dispatch frame, which then tells
Keel the response is ready (`kl_http_request_send_response`, the partner of `await_body`). Before
this work a handler that settled in its dispatch frame with a read parked was never answered, and
the read ran app code after it (review R1, present on `main`).

*A run still pending on a promise Hull does not drive* is over too when its only continuation is a
parked read **no code reacts to** (review L1): that read is not something it waits on. Hull asks the
engine (`JS_PromiseIsHandled`, QuickJS patch 0013, read-only), and trusts only the negative: a
promise never handled has nothing attached *now*. It says nothing about code that keeps the promise
and attaches later (`const p = it.next(); await gate; await p;`): by this rule that run is over -
answered, its read dropped - and the later `await p` never settles. A run that holds a database
transaction across such a wait is failed as any other (500, audits 32 / 33), from a pump as from
the dispatch frame. A handled promise
(awaited, or with a `.then`) may or may not still have a waiter, and keeps the wait: an awaited read
waits for the body, and a read with a `.then` behaves as before (it waits, and a run still pending
when it resumes is answered 500, audit 20). A read dropped this way leaves the run waiting only on a
promise Hull does not drive, so the request is answered as the handler left it (frame_end, `FREE`:
send) - from the dispatch frame, and from a pump, where the 500 is kept for every other undriven
wait.

**API changes this requires**
- **`res.stream()` is refused with code `busy` while an op of the request holds the connection** (`OP`). Such an op was started before the stream and not yet awaited. Open the stream first, or await the op. This replaces "the hold is handed over when that op resumes", and is what makes `close()` always release the connection. After `Promise.all` or any wait, opening works (`FREE` or `HOLDER`).
- **`res.stream()` is refused with code `unsupported` on a streaming-multipart route.** A parked body read and a suspended connection are different Keel states that overwrite each other. Combining them is a separate design.
- **`res.stream()` is refused in middleware, on another request's `res`, and to another run's code** (a continuation of an ended request, run in this request's drain).

**Rules the owner does not cover**
- **Request body access.** `req.multipart()` and its iterators check that the life is live, its owner is `FREE`, `OP` or `HOLDER`, and the response is not committed. The former check (live life, same connection) admitted a request kept past an early `close()`, whose body reader Keel had freed.
- **One writer.** The stream's writer slot is taken at the call and freed when the write's **wake ran**, not when its last byte was accepted. A write or `close()` in between is refused `busy`.
- **`--vm-thread`.** Standby's early 503 and the stream's head are exclusive: each claims one atomic flag of the entry before its first byte. A stream that loses raises `closed`; a standby that loses writes nothing and closes the connection when the run returns.
- **A failed write** (Keel `ERROR`) commits the failure at once (`HOLDER` to `RELEASING`), so the client sees the truncation without waiting for the run.

**Model.** `tla/ResponseOwner.tla` covers the state machine: two requests on one connection, the
first request's run possibly going on while the second is served. Clean at 161,727 states.
`ResponseOwner.reach` lists 19 states it must reach, checked by `make check-tla`. Each defect is a
variant that TLC catches:

| Variant | Defect |
|---|---|
| `O1_send_over_holder` | F1: a resume sends while the holder is suspended |
| `O2_end_deferred_after_close` | F3: a run that ends after `close()` is left to the holder |
| `O3_release_only_in_keel_frame` | F2, F5: a run that ends in a detached resume does not release |
| `O4_undriven_not_checked_when_held` | F6: an undriven wait under the holder |
| `O5_open_under_an_op` | F10: a stream opened while an op holds |
| `O6_release_inline` | the holder completed from inside a frame |
| `O7_hangup_keeps_timer` | a hang-up leaves the release due |
| `O8_hangup_ends_committed_run` | a hang-up after `close()` ends the run |
| `O9_two_releases` | a run's end answers again after `close()` released |
| `O10_op_takes_released_connection` | the old run's op suspends the next request's connection |
| `O11_no_hold_for_detached_wait` | nothing keeps the connection for detached ops |
| `O12_settled_twice` | a late resume settles the run again |
| `O13_refused_open_arms_the_holder` | a refused `res.stream()` changes the owner |
| `O14_failed_hold_leaves_the_run` | the hold cannot be armed and the answered run stays active |
| `O15_failed_head_not_released` | the head fails after arming and the holder stays |
| `O16_hangup_in_frame_not_settled` | a hang-up inside a frame never settles the run |
| `O17_release_falls_back_inline` | a release that completes from inside the frame |
| `O18_deadline_not_set` | `close()` without the deadline |
| `O19_gone_request_takes_the_connection` | a request whose client left opens a stream |
| `O20_left_read_holds_the_end` | a run that ended waits for a body nobody reads |
| `O21_left_read_still_linked` | the dropped read keeps the connection |

**What the model does not cover**, and native tests must: request bodies and multipart (F2 and F8
become refusals, F4 is the access rule), concurrent writers (F7), `--vm-thread` (F9), TLS, memory
lifetimes, allocation failure, and teardown. It assumes a frame ends, and that Keel's suspend,
complete and cancel behave as documented.

**Regression risk.** The state replaces the ownership checks on the async resume path of every
request, streaming or not. It is built in two commits: first the owner with no stream, behaviour
unchanged, qualified by the existing suites on its own; then the stream on top.

**Native tests, each seen failing on tree `1e220444` first:** F1 to F6, F8 to F10 and F12 (probes
exist), on keep-alive and pipelined connections and over TLS; F7; hang-up at each owner state;
teardown with an open stream, a parked write and a pending release; each allocation in the path
failing in turn; and off-heap bytes back to zero. Source mutants of each `frame_end` cell run in both runtimes.

### D2. `req.signal`: deferred notification, no unwinding

The shape mirrors `app.main`'s `ctx.signal`:

```javascript
req.signal.aborted       // false, then true once §3's commit ran
req.signal.reason        // undefined, then "client_gone"
req.signal.onabort = (reason) => { queue.drop(ticket); log.record({ status: 499 }); };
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
(the entry ran, or will never run). Commit moves *armed* to *scheduled* or *done* in the same C
step (the holder's `on_cancel`), with no app code in between. So no code can observe a request
that is aborted but not yet scheduled, and the table has no such row.

| When | Assign `onabort` (or Lua `on_abort`) |
|---|---|
| active | stored; a later assignment replaces it, `null` removes it; nothing is scheduled |
| aborted, scheduled | replaces / removes the stored callback; **no second entry**. The scheduled entry calls whatever is stored when it runs, possibly nothing |
| aborted, done (**the cutoff**) | ignored: nothing is stored or scheduled |
| completed or failed | ignored; never called |

- **At commit**, the notification entry is scheduled only if a callback or JavaScript `signal.promise` is stored. Otherwise the stage goes straight to *done*, and nothing is allocated for a request nobody watches. A callback assigned after that is ignored (the cutoff row): register `onabort` before the request can be aborted, that is, before its first wait.
- **The entry** resolves the JavaScript promise, then calls the stored callback, if any, with the reason, drops both observer references, and sets the stage to *done*.
- **Bounded:** a request schedules at most one notification entry over its whole life, whatever the app assigns, how often, or when. Repeated late registration after *done* is ignored, and so is any registration on a request that did not abort.
- **Admission capacity:** each runtime permits at most 1024 requests with a stored abort callback or, in JavaScript, a pending `signal.promise`, including requests whose notification is already queued. The first observer reserves one slot; replacement or a second observer on the same request consumes no additional slot. Removing the last observer releases the slot while the request is active. Once a notification is queued, its slot stays reserved even if the callback is removed, until the entry runs or is canceled. Completion, failure, and shutdown also release slots. At capacity, a new observer registration fails before changing the request (`RangeError` in JavaScript; Lua error from `on_abort`). A saturated observer table does not prevent native cancellation, request terminal transition, or cleanup. It does not discard an already accepted observer; notification remains best effort if timer scheduling itself fails or the runtime shuts down.
- **Callback failure** (it throws, trips its budget, holds a transaction) is logged once. Nothing is retried (§3.3). It cannot leak a runtime resource: those were retired at commit.
- In Lua, `req:aborted()` is the flag, and `req:on_abort(fn)` follows the same table.
- **JavaScript `signal.promise`** resolves with the reason in the notification entry. Ordinary promise reactions registered by the abandoned request retain that request's run tag and stay suppressed. Explicit `onabort` and live requests' independently owned reactions remain eligible.

**Ordering**
- `aborted` and `req.state` flip at commit (phase 1).
- The callback runs at notification (phase 2), never inline from the code that triggered or registered them.
- A request completed before its hangup is never aborted (§3).

**Retirement of the signal.** The callback reference is released when the stage reaches *done*, or when the request completes or fails. The `req` object may outlive the request in closures. `aborted`, `reason` and `state` keep answering from the life's record, which the `req` object holds (above).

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

[tla/GatewayQueue.tla](tla/GatewayQueue.tla) models that application pattern (the slot-keyed ledger
of §5) with N requests and a set of slots, with these adversities:
- hangups and failed runs at every phase;
- releases interrupted before their one assignment;
- wake hints lost after it;
- no fast path assumed to succeed.

It checks `OneSlotEach`, `RunOwns`, `NoReclaimLive` and `NoResurrect`, plus the liveness
properties `Terminates` and `AllFreeAtEnd` under the fairness assumptions stated in §5 and §6. It
is the gateway's pattern, not Hull code.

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

The gateway keeps an **authoritative admission ledger** in its own memory. Hull holds no
inference resource, and the ledger counts logical admission capacity only. Physical execution is
bounded by the backend's own limits (§3).

**Keyed by slot.** Each slot of an alias is a preallocated record `{ owner }`, the request it is
reserved for or `null`.

**Every transfer is one assignment**, `slot.owner = next`, made after `next` was chosen and before
anything else changes. That assignment is the only step that has to be atomic. A budget trip or an
exception cannot split a single property store on an existing record, since nothing is allocated
there. Everything around it is recoverable if it is interrupted:
- Interrupted **before** the assignment (while choosing `next`), nothing has changed, and a later attempt or the sweep repeats it.
- Interrupted **after** it, the wake that should follow (`next.w.wake()`) may never be sent. The wake is only a hint. A queued request polls the ledger whenever its wait times out (`: queued` heartbeat), finds a slot whose `owner` is itself, and claims it.
- A **ticket** leaves the queue only when its owner claims; it is never popped before the assignment. Dead tickets (`req.state` not `"active"`) are skipped when choosing `next`.
- **`release` is idempotent and guarded.** It hands on only a slot whose owner has ended, so calling it again, from any path, is harmless.
- **Fast paths, best effort:** the handler's own end, `onabort` and `onUndelivered` each call `release`. Any of them may fail or never run (§3.3).
- **Recovery:** a periodic sweep (`app.every`, e.g. each second) calls `release` on every slot whose owner's `req.state` is not `"active"`. This covers a failed fast path, a failed run (no notification), an interrupted release and an application bug.
- **Never early:** `req.state` stays `"active"` while the owner may still execute, including after an early stream close (§3). So a slot is never reclaimed under a live handler.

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
- a request with a slot offered to it eventually claims it: its wait times out and it polls, so no wake is required;
- the sweep timer keeps running and a sweep pass completes. No fast path, notification or wake is assumed to succeed.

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
| `GatewayQueue` (4 requests, 2 slots) | 51,289 | clean |

**Fault variants** (`tla/mutants/`, one directory each, with the violation it must produce in
`EXPECT`): all eleven are caught.

| Variant | Fault | Caught by |
|---|---|---|
| `W1_duplicate_wake` | a second wake is accepted | `Conservation` |
| `W2_cancel_drops_value` | cancellation loses a held value | `Conservation` |
| `W3_deliver_to_dead` | a value is delivered to a dead waiter | `Conservation` |
| `W4_stale_deadline_across_waits` | a deadline both ends its wait at expiry and runs again later, ending the next wait | `FiredIsCurrent` |
| `W5_deadline_beats_wake` | a deadline in the firing batch ends a wait an accepted wake made pending | `HeldMatchesState` |
| `G1_no_sweep` | no recovery sweep; fast paths can fail | `Terminates` (liveness) |
| `G2_pop_before_assign` | the releaser pops the ticket, then is interrupted before assigning the slot | `Terminates` |
| `G3_sweep_live_owner` | the sweep takes a slot from a request that may still execute | `RunOwns` |
| `G4_claim_dead` | an ended request claims a slot | `NoResurrect` |
| `G5_wake_only` | a waiter claims only on a wake, which an interruption can lose | `Terminates` |
| `G6_free_then_assign` | the transfer frees the slot first and assigns it in a later, interruptible step | `Terminates` |

**Fairness assumptions**
- **HullWaiter:** only the runtime's own deferred steps are fair. These are the 0 ms delivery (`Resume`), the deferred `onUndelivered` call, and an armed deadline timer expiring and running. The application's steps (`Wait`, `Wake`), the world's (`Cancel`) and `Teardown` are not fair.
- **GatewayQueue:** as listed in §5. Sending or losing a wake hint is fair as a pair: the releaser's continuation does one or the other, and success is not assumed. Fast paths are not modelled separately: each is a `Release` attempt, and only the sweep's is assumed to happen.

**Exceptions to the liveness properties**
- **Teardown.** In HullWaiter, `EventuallyResolved`, `QueuedNotified` and `WaitEnds` each hold "unless torn down". Values held at teardown are counted in `torn` (`TornOnlyAtTeardown`).
- **GatewayQueue** does not model teardown: its ledger ends with the process.

### 6.2 Source-to-model correspondence

Every action of HullWaiter.tla has one place in each runtime that performs it. The PR that
implements an action fills in its row, in this table and as a comment at that source location
naming the action. A change to either side keeps the two in step: review checks it, and a
mutation of the source (§6.3) must make the matching qualification test fail.

| Model action | Lua | JS | Shared C | Filled by |
|---|---|---|---|---|
| `Wait` (park, deadline armed with the wait's id) | | | | PR 3 |
| `Wait` from `latched` (immediate delivery) | | | | PR 3 |
| `Expire` / `Deliver` (deadline due, then run; id checked) | | | | PR 3 |
| `Wake` (accept or refuse; deadline cancelled) | | | | PR 3 |
| `Resume` (0 ms delivery timer) | | | | PR 3 |
| `Cancel` (request abort or failure, `close`, collection) | | | | PR 2 / PR 3 |
| `NotifyUndelivered` (deferred entry) | | | | PR 3 |
| `Teardown` (timers and notifications dropped) | | | | PR 3 |

GatewayQueue.tla is application code. Its counterpart is the `e2e_gateway_primitives.sh` fixture
app (§6.3), which keeps the same slot-keyed ledger, and whose `release` is the model's `Release`.

### 6.3 Qualifying both runtimes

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
| `onabort` throws or trips its budget | `signal.callback_fails` |
| `req.state` for each terminal | `request.state_terminal` |
| commit retires without waiting | `signal.commit_nonblocking` (a stalled peer: the loop serves another request at once) |

**End to end**, `e2e_gateway_primitives.sh` exercises the primitives with a fake backend that
counts disconnects. Both runtimes and `--vm-thread`:
- C = 1 with three clients;
- a hangup while queued, while pending after a wake, and while relaying;
- assertions:
  - the slot always returns, with `onUndelivered` and `onabort` made to throw (the sweep recovers it);
  - **interrupted release** (regression for G2 / G5 / G6): `release` made to throw, and made to trip its budget, right after the `owner` assignment and before the wake; the offered request claims by polling on its next timeout, and no slot is lost or doubled;
  - the backend sees the disconnect within 100 ms;
  - `onabort` runs once;
  - no byte is written after a hangup;
  - a failed run truncates.

### 6.4 Source mutants that survived (Commit A)

Each surviving source mutant is recorded as **killed** (a correctness test detects it), **proven
unreachable** (an explicit invariant shows the mutated behaviour cannot occur within the supported
contract), or **unresolved**. Not observing a path dynamically is not evidence of the second.
Commit A: six survived the suites, in strict and in release builds, with forced rebuilds. All six
were then run through twenty adversarial cases (races, early rejections, budget trips and throws in
a detached op while another holds the connection, un-awaited ops, deadlines, keep-alive, hang-ups)
with no difference from Commit A. An independent review then tried to refute each argument below.

| Mutant | Outcome |
|---|---|
| `hl_js_hold_release` ignores a refused release | Proven unreachable (I1) |
| `hl_js_frame_may_send` always allows | Proven unreachable (I2) |
| A resume whose run was claimed does not record its send | Proven unreachable (I3) |
| A resumed read keeps `read_holds` | Proven unreachable (I4) |
| A left read is dropped though an op is attached | **Killed**, by `tests/e2e_multipart.sh` "op made while a read is parked", after the fix below |
| The multipart undo is dropped | Proven unreachable (I5) |

**The killed one exposed a regression in Commit A.** The argument assumed no op of a request can start
while one of its reads is parked. `hl_js_async_gate` refuses that, but `db.async`, `compute.async`,
`gpu.async.*` and `worker.dispatch` run app code after the gate (an argument's `toString` or
`valueOf`, an option getter), and that code can park a read. The op then ran detached beside it, and
no frame was left to answer the request: it was never answered. On `main` the same sequence fails
with a 500, because Keel refuses to suspend a connection twice; Commit A had removed that backstop.
`hl_js_async_cont_create` now refuses, coded `wait_refused`, and every binding keeps that error. Lua
cannot reach it: a read made inside a metamethod is refused as a wait in a C callback.

The invariants, each argued over every site that changes the state involved:
- **I1.** A live hold means the owner is `HOLDER` or `RELEASING`: the hold sets `HOLDER`, only a release makes `RELEASING`, and `DONE` / `GONE` come from the hold's own completion or cancel, which free it and clear `run->hold`. `release` is set at three sites, each with a live life, and each kills it; two are behind `hl_js_run_claim`, which a run passes once. So a hold is released once, from `HOLDER`.
- **I2.** At every call the owner is `FREE`. In `hl_js_async_resume` the callers require that this resume's own op had the connection, moved to `FREE` at entry. An op that takes the connection before the call turns the settled state back into a wait (`hl_js_run_defer_to_holder`); a hold is armed only on the waiting branch; nothing is released or sent before the call; and Keel cancels nothing during a resume. The multipart pump's callers rely on the read having held the connection: a read parks only when no op is attached and the connection is free (I5's gates). The undriven branch requires `FREE` explicitly.
- **I3.** While an op holds the connection, nothing can end its run first. Every site that marks a run done or claims it was checked: another settled continuation defers to the holder instead of claiming; the no-connection and cancel claims need a continuation with no request or a teardown that cancels the holder too (the pool's finished items are delivered before any cancel); the waiting branches need the connection unsuspended or no op attached. Every place a request's life ends was checked, including dispatch's end of a synchronous handler, middleware and SSE: none ends the handler's life while an op holds its connection. An un-awaited op of a synchronous handler belongs to no run.
- **I4.** `read_holds` is read only when the owner is `OP` and no op is attached, and that state is reached only through a read's park, which writes `read_holds` again. An op's `OP` always comes with its `attached` count, which lasts until after its resume gives the connection back. `read_left` also clears `read_holds`.
- **I5.** At both undo sites `holds` is already 0, or the site cannot be reached with it set: a park fails only for a wrapper Hull did not make, or with a read already parked (refused first; the resume clears the previous registration before a re-park); a destroy comes after the resume or the hang-up that cleared `holds`, and a continuation that never parked has none. The direct park path has the same reasoning, and `read_left` can set a parked read's `holds` to 0 (the life is then always ended).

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
2. D2's registration has a cutoff and allows at most one notification entry per request. (Its promise was dropped in the fourth review.)
3. D1 has a complete memory bound on existing budgets (Keel `stream_capacity`, the VM off-heap total). Writes copy at the call. Partial-write failure, SSE validation as Keel's, and the release of retained references are defined.
4. §3 separates synchronous logical cancellation (and initiating a transport abort) from physical retirement, which is never awaited and is owned by Keel, `HlAsyncCtx`, the kernel and the collector.
5. The models cover notification failure, teardown (qualified), and a deadline already in the loop's firing batch; fairness is documented; nine fault variants are kept and reproducible (`make check-tla`).
6. The D4 checklist adds lock-file identity, crash durability, and capability versus kernel granularity. D4 stays blocked on its review.
7. The five-PR plan is unchanged. There is no cancellation unwinding, no HTTP/2 serving, and no generic resource framework.
8. TLC is pinned (v1.7.4 / TLC 2.19, SHA-256) and the toolchain is documented.

**Third review (2026-12-01): the architecture is approved and PR 1 starts. Qualifications:**
1. The gateway ledger stays recoverable if a release or a capacity transfer is interrupted halfway by an exception or a budget trip. The ledger is keyed by slot, and a transfer is one assignment. The wake is a hint that a poll on timeout backs up, and tickets are never popped early (§5). Variants G2, G5 and G6 cover it, with an e2e regression (§6.3).
2. Logical admission capacity is not physical inference execution. A terminal `req.state` does not mean the backend stopped. Backend limits stay independently enforced, and Hull adds no remote retirement wait (§3).
3. The "aborted, not yet scheduled" signal state is not reachable from outside. Commit decides in one C step. The row was removed (D2).
4. `req.state` reports the end of the handler's execution, not of its response. After an early stream close the run continues detached, and the request stays `"active"` until the run ends (§3).
5. Memory bounds, copied writes, terminal guarantees, timer races and the reproducible variants are kept. Source-to-model correspondence is filled in as implementation proceeds (§6.2).
6. Out of scope: HTTP/2 serving, cancellation unwinding, inference-specific runtime policy. D4 stays blocked on its security review. D5 may proceed independently.
7. Each implementation PR gets an independent review, both runtimes, native regression tests, mutation coverage where it applies, and full CI on its exact signed head.

**Fourth review (2026-12-01):**
1. One recorded owner of the response, modelled before it is implemented (D1a).
2. `res.stream()` is refused on streaming-multipart routes, and while an op of the request holds the connection.
3. `req.state` is the request's lifecycle, not the lifetime of every continuation. A terminal never changes back, and detached execution has no request authority (§3). Existing continuation behaviour is kept.
4. `req.signal.promise` is dropped; `aborted`, `reason`, `onabort`, `req.state` and explicit links stay.
5. A continuation borrowing another request's budget and middleware restriction is an existing defect, tracked separately (#1268).

## 9. Deferred

- **Cancellation unwinding.** On abort, pending waits would reject with code `aborted` and the handler would continue detached, so `finally` runs. This changes every cancel path in both runtimes: Lua marks an abandoned coroutine and frees its op, and JS fails the run's tag. It needs its own design and audit.
- **HTTP/2 serving in Hull, and the Keel bump past 3.6.0.** The API above needs no change for it.
- **Streams kept past their run** (fan-out over `res.stream`).
