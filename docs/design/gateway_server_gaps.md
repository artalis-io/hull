# Design: What the herding-sparks gateway needs from Hull's server side

- **Status:** Decisions taken (2026-12-01, §8). D1-D3 and D5 are ready for implementation review.
  D4 waits on its own security review (§4.4). Nothing here is built.
- **Owner:** TBD
- **Related:**
  - herding-sparks `scripts/gateway.py` (hs-gateway, 4476 lines) and its `docs/stack-review.md` §6.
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
commit, so it is not an abort either.

**Abort is processed in two phases. Cancellation is committed before any notification.**

1. **Commit**, inside the holder's `on_cancel`. No app code runs here.
   - (a) Mark the life aborted, with its reason.
   - (b) Retire every runtime-owned resource of the request, synchronously (§3.1).
   - (c) Queue the notifications, in this order: each waiter's `onUndelivered` for a value it held (D3), then the request's `onabort` (D2).
2. **Notify.** A 0 ms backend timer runs each queued notification as an entry of its own (§3.2).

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

| Resource | Retired by |
|---|---|
| response stream | stream state becomes `cancelled`; Keel already closed the connection |
| parked Hull op | its continuation is cancelled (existing path: `hl_async_ctx_cancel`, Lua abandoned-coroutine mark) |
| outbound HTTP | the Keel client connection is aborted (transport abort, no graceful close); a parked read on it is cancelled with the run |
| waiter wait | waiter becomes `dead`; a value it held is queued for `onUndelivered` (D3) |
| multipart read | existing path |
| lock | released (D4) |

Each retirement runs once. A resource retired earlier (closed by the app, completed) is skipped.

### 3.2 Notification entries

`onabort` and `onUndelivered` each run as a new entry kind. They follow the entry contract:

- They are never run inline from a Keel callback.
- Each one arms the budget, with the callback limit `HL_RUN_CALLBACK`, so 5 s by default.
- The stale-transaction guard runs at both ends.
- JS ends them through `hl_js_entry_end_txn_check`.
- Under `--vm-thread` they run through `hl_vmt_run`.
- Teardown cancels a notification not yet run, and it never runs after that.
- They have no request and no response. `res` and stream writes raise `closed`.

A notification that throws, trips its budget or holds a transaction is logged once and is not
retried. What it was told about is gone anyway: the resources were retired in phase 1.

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
- What Keel holds for a response is bounded by its `stream_capacity`.
- Hull buffers nothing beyond that:
  - On `WOULD_BLOCK` the write parks on the writable edge (`kl_http_response_stream_on_writable`) and retries.
  - **At most one write may be parked per stream.** A write made while another is parked is refused with code `busy` instead of being queued. JS code must `await` each write, and Lua writes yield.
- So per stream, memory is at most the capacity plus one write's bytes, the latter held by the caller.
- A write larger than the capacity is split by Hull into capacity-sized pieces, each admitted in turn. An `event` or `comment` stays one piece unless it alone exceeds the capacity.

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
- Each write is charged before admission: `hl_work_send_units`, or `hl_work_sse_units` for an event or comment.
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

**Registration**
- One callback per request. A later assignment replaces it, and setting `null` removes it.
- **Already aborted:** registering after the commit schedules the callback for the next notification run. It is never called inline from the registering code, and it still runs once.
- A request that completed or failed never aborts: its callback is dropped with the request.

**Ordering and races**
- `aborted` flips at commit (phase 1).
- `onabort` and the promise run at notification (phase 2). The promise is resolved at the start of `onabort`'s entry, so its reactions run in that entry's drain.
- A request completed before its hangup is never aborted (§3).
- **Callback failure** is logged once and not retried (§3.2). It cannot leak a runtime resource: those were retired at commit.

**Retirement of the signal**
- The notification state is freed once `onabort` ran, or at commit when none is set.
- The `req` object and its `signal` may outlive the request in app closures. `aborted` and `reason` keep answering, and assigning `onabort` then schedules nothing.

**Explicit links to other resources.** For an operation that is not request-owned (§3, started outside the request) but should stop with it, pass `{ signal: req.signal }`. This works for `http.fetch`, `http.async.*`, `hull.sleep` and `waiter.wait`. An operation given an already-aborted signal is refused before it starts, with code `aborted`.

### D3. `hull.waiter()`: single consumer, single resolution

```javascript
const w = hull.waiter({ onUndelivered: (slot) => capacity.release(slot) });
queue.push({ principal, w });
for (;;) {
    const r = await w.wait(15000);           // { woken: true, value } | { woken: false }
    if (r.woken) break;
    await s.comment("queued");
}
// in the request that finishes:
for (let next; (next = queue.shift()); )
    if (next.w.wake(slot)) break;            // false: that waiter is dead or already resolved
```

```lua
local w = hull.waiter({ on_undelivered = function(slot) capacity.release(slot) end })
local woken, value = w:wait(15000)
if next_ticket.w:wake(slot) then ... end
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
| pending | the deadline fires | pending | **timeout vs wake:** the wake was accepted first and wins; the deadline timer is cancelled at accept |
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

**Guarantee: a successful `wake` does not guarantee eventual delivery.** It guarantees that the value reaches exactly one of `wait` or `onUndelivered`, once. The model checks this as `Conservation`, `AtMostOnce` and `EventuallyResolved`. Teardown is the only exception, and capacity held in process memory ends with the process.

**The capacity-leak case**
- A finishing request hands its slot to the next ticket with `wake(slot)`.
- The woken request hangs up before its continuation runs.
- The slot then comes back through `onUndelivered`, and the gateway releases it, which wakes the next ticket.
- A dead ticket's `wake` returns `false`, so the releaser tries the next one.

[tla/GatewayQueue.tla](tla/GatewayQueue.tla) models this application pattern with N requests and C
slots and checks four things:
- `SlotConservation`: no slot is lost or invented;
- `NoOverAdmit`;
- `HeldOnlyLive`;
- `Terminates` / `AllFreeAtEnd`: every request ends, and all slots are then free.

That holds under hangups at every phase. It is the gateway's pattern, not Hull code.

**Implementation.** One heap slot is shared by the waiter object, the parked op's ctx, the delivery
timer and the deadline timer, and is freed by whichever releases it last. This is how Lua's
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

The gateway's request handler then runs these steps:

1. Authenticate.
2. Apply the per-principal caps.
3. Call `res.stream()` early if it will queue.
4. Queue on a `hull.waiter`, with `onUndelivered` releasing a slot, sending `: queued` on each timeout.
5. Run `/tokenize` and admission.
6. Open `http.async.stream` to the backend. It is request-owned, so it is aborted on hangup.
7. Relay events through `hull/sse-client`, with `: keepalive` when a read idles 15 s.
8. Record usage and the audit line, and release the slot, at the end. On a hangup the same release and the `499` record run in `onabort` instead of after the relay.

Everything else uses what v0.30.2 added. The admin verbs are `app.main` in the same binary (D4).

## 6. Qualification

The TLA+ models are checked with TLC ([tla/README.md](tla/README.md): both clean, and each
caught five injected faults). `make check-tla` is a new target; a CI job runs it when
`docs/design/tla/` changes.

**Both runtimes run one test per model transition and race**, in Lua and JS:

| Model step / race | Test |
|---|---|
| wait, timeout, wait again | `waiter.timeout_then_wait` |
| wake before wait (latched) | `waiter.wake_before_wait` |
| wake while waiting, delivery by timer | `waiter.wake_delivers_deferred` (checks no inline resume: the waker's code after `wake` runs first) |
| deadline fires after an accepted wake | `waiter.wake_beats_deadline` |
| duplicate wake | `waiter.duplicate_wake_refused` (caller keeps the value) |
| wake to dead | `waiter.wake_dead_refused` |
| wake, then abort before delivery | `waiter.undelivered_on_abort` (`onUndelivered` once; `wait` never returns) |
| latched, then collected / closed | `waiter.undelivered_on_close` |
| second parked wait | `waiter.second_wait_busy` |
| wait in a transaction / middleware | `waiter.wait_refused_*` |
| teardown with a pending delivery | `waiter.teardown_no_notify` (`e2e_teardown.sh` leg) |

**End to end**, `e2e_gateway_primitives.sh` exercises the primitives with a fake backend that
counts disconnects. Both runtimes and `--vm-thread`:
- C = 1 with three clients;
- a hangup while queued, while pending after a wake, and while relaying;
- assertions:
  - the slot always returns;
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
| 2 | D2 `req.signal`; §3 commit / notify; request-owned resource retirement (upstream abort) | 1 (the stream is a holder) |
| 3 | D3 `hull.waiter()`, `onUndelivered`; TLA+ in CI; the qualification matrix | 2 (§3 phase 1c) |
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

## 9. Deferred

- **Cancellation unwinding.** On abort, pending waits would reject with code `aborted` and the handler would continue detached, so `finally` runs. This changes every cancel path in both runtimes: Lua marks an abandoned coroutine and frees its op, and JS fails the run's tag. It needs its own design and audit.
- **HTTP/2 serving in Hull, and the Keel bump past 3.6.0.** The API above needs no change for it.
- **Streams kept past their run** (fan-out over `res.stream`).
