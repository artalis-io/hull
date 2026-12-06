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

## Open: response-pointer lifetime

Keel 4.0's contract (`async.h`, "Three authorities") lets a request's storage - its response included
- be used inside a frame that drives its connection, and outside one only through
`kl_async_conn(token)` of the pending suspension, fetched again after anything that could end it,
never kept. Hull keeps response and connection pointers across loop turns and uses some of them
outside a frame. Their disposition - compliance established, or a move to the supported mechanism -
is in progress and is a condition of accepting this migration.
