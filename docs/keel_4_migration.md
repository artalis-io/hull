# Hull on Keel 4.0 (migration notes)

Hull's vendored Keel moves from 3.6.0 to Keel's 4.0 development line (Keel main). The migration is
compatibility only: Hull adapts to Keel's changed contracts and adds no application feature.

## What changed in Keel that Hull adapts to

- **Every async suspension has its own identity.** `kl_async_suspend` issues a `KlAsyncToken`;
  `kl_async_complete` / `kl_async_cancel` take the token and refuse a stale one. Every suspension
  Hull makes is the `op` of an `HlAsyncCtx`, which keeps the pending suspension's token beside it
  (`op_tok`); the net backend (`src/hull/net/keel.c`) writes it at suspend and passes it back. An op
  that is not an `HlAsyncCtx`'s (checked by a marker set at creation and cleared at free) is refused.
- **One execution owner.** Keel's loop-owned state has one execution owner at a time. Under
  `--vm-thread` the VM thread runs a frame's Hull code while the loop thread waits in it, so each
  hand-off is annotated with `kl_http_server_exec_transfer_in` / `_out` (the VM thread's
  `exec_enter` / `exec_leave` hooks, installed by `serve.c`).
- **The request writers' frame rule.** `kl_http_request_send_response` / `kl_http_request_await_body`
  return `int` and refuse a caller outside a frame that drives the connection. Every Hull call site is
  inside such a frame (a handler, an op's `on_resume`, a body reader's `on_data`).
- **Deadlines.** An expired deadline that is neither resolved nor re-armed now cancels its
  suspension. Every Hull `on_deadline` resolves its suspension.
- **Suspended query.** The "is this connection suspended" check uses Keel's public
  `kl_async_suspended` instead of walking Keel's internal list.

## Behaviour that changes for applications (accepted)

Both follow from Keel 4.0's stronger transport contract:

- **A request answered before its whole body was read closes its connection** after the answer,
  through Keel's bounded drain, instead of being kept alive (a multipart handler answering 4xx
  mid-upload, say). Closing is preferred to reusing a connection whose input is ambiguous.
- **A committed response is not overwritten.** When an SSE handler fails after its stream began, the
  error response no longer replaces the stream's committed body; the connection ends after what was
  sent.

## Qualification notes

- **Keel's execution-context checks run only in a Keel built with `KEEL_DEBUG`.** `make debug` builds
  Keel with it (it starts from clean and cleans Keel too). A plain `make DEBUG=1` over an existing
  release build reuses the release `libkeel.a` - Keel's archive is not part of Hull's build
  fingerprint - so the checks are then not compiled in. Use `make debug` for that qualification.
- The checks were shown to catch a missing hand-off: with the VM thread's annotation removed,
  `make e2e-vm-thread` stops on Keel's "kl_async_* called by a thread that does not hold the server
  loop's execution context" assertion.

## Reaching a request from outside its frames

This is Keel main's existing authority contract (`keel/async.h`, "Three authorities"), not a Hull
restriction. A request's storage - its response included - may be used inside a frame that drives its
connection (its handler, an op's `on_resume`, a body reader's callback). Outside one it may be used only
through the connection `kl_async_conn(token)` names for the request's pending suspension, fetched again
for every use and never kept. Keel's streaming contract ("Lifetime") bounds when a response
pointer can be valid at all; it grants no access of its own. A request parked waiting for its body
(`kl_http_request_await_body`) has no suspension and so no token: nothing outside its frames may build
or advance its response.

App code can keep a `res` or an SSE stream past the call that made it (a closure a timer runs, a
fan-out list, another request's handler). Hull's script objects therefore keep the pointer they were
made with only to compare, and every method resolves it first, and again after its argument
conversions (app code) before it writes (`hl_life_response`,
`include/hull/net_life.h`):

- inside a Keel frame of the request - its handler, the on_resume of the op that has its connection,
  its body reader's callback - or a run nested in one (a task's first, inline stretch), the pointer is
  used as it is (the runtime's `frame_conn`; a detached op's resume is not a frame);
- outside one, through the token of the request's pending suspension, which the net backend records on
  the request each time it suspends (`hl_req_life_note_suspend`): the method proceeds only when
  `kl_async_conn(token)` still names the connection and its response is the object's own;
- otherwise - the request waits for its body, or its suspension ended - the call is refused.

A response object also reads its request's `Accept-Encoding` when it is made, in the request's frame,
and keeps the answer instead of the request.

What this changes for applications: writing a kept `res` (or SSE stream) from outside its request
while that request waits for its body now raises ("this response can be written only from its
request's own code or while that request waits on an operation, not while it waits for its body").
Writing it while the request waits on an operation (`hull.sleep`, `http.fetch`, `db.async`, ...)
works as before. In Lua, a `res` written from another request's handler is now compressed for its
own client's `Accept-Encoding`, not for the request that happens to be running (JS already did this).
Covered by `tests/e2e_res_authority.sh` (`make e2e-res-authority`, both runtimes).
