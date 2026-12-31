# Experimental AbortController and AbortSignal profile

`HL_ENABLE_ABORT_SIGNAL=1` is default off and requires
`HL_ENABLE_EVENT_TARGET=1` and `HL_ENABLE_DOM_EXCEPTION=1`. JavaScript exposes
the standard `globalThis.AbortController` and `globalThis.AbortSignal` names.
The accepted Event and DOMException sources are composed separately; the
native request `req.signal` contract remains distinct.

The JavaScript candidate covers synchronous controller abort, reason and
`throwIfAborted`, trusted abort event dispatch, `onabort`, dependent signal
propagation, `AbortSignal.abort`, `AbortSignal.any`, and `AbortSignal.timeout`.
`addEventListener` accepts an AbortSignal and removes its listener on abort.
The timeout uses Keel's existing timer backend and Hull's detached task entry,
with no request or response authority active when it fires. The pending task
list owns the callback until delivery or shutdown; its cancellation is part
of existing runtime teardown. A dedicated cap permits at most 1024 pending
Abort timeouts per runtime. Delays over 24 hours are refused in this
experimental profile. These are explicit resource deviations from the Web
IDL range. Timeout creation requires an active event loop and follows Hull's
existing async admission gate, including refusal during module loading and
after a request run has expired.

EventTarget records a native run tag for application listeners. A callback
whose registration run was abandoned is suppressed when an event is later
dispatched. Internal signal-linked listener removal is exempt so mandatory
cleanup still runs. This preserves expired request authority boundaries and
does not make a standalone AbortSignal equivalent to native request
abandonment. A retained signal, its asynchronous operation, and its original
request can have different lifetimes.

Lua exposes synchronous semantic counterparts through `hull/abort@1`,
`hull/event@1`, and `hull/dom_exception@1`. Lua uses methods and tables, not
JavaScript constructors or Web IDL coercions. Lua timeout and signal-linked
event-listener options remain unsupported; they require separate native
timer and ownership qualification.

The pinned WPT revision is `a1bce5bcc65f101c9ce2b6de202bbcd347974286`.
The initial five executed Abort/EventTarget files are a selected inventory,
not complete Abort or DOM conformance. The unexecuted HTML, crash and GC
cases remain in the pinned 147-file preparatory inventory. Hull keeps a
private weak reference from each live source to a dependent signal, without
exposing WeakRef or FinalizationRegistry to applications. An incremental
sweep removes dead reference wrappers as new dependents are created. A live
dependent still retains its source until it aborts. The focused ownership
control covers collection with a long-lived source and abort delivery to
live dependents; broader upstream GC behavior remains unqualified.

Normative targets: [WHATWG DOM AbortController and AbortSignal](https://dom.spec.whatwg.org/#aborting-ongoing-activities),
[EventTarget](https://dom.spec.whatwg.org/#interface-eventtarget), and
[Web IDL numeric conversion](https://webidl.spec.whatwg.org/#es-integer-types).
This experiment is partial, opt-in and release pending. It requires exact
revision native, sanitizer, ownership, hosted and post-lifecycle-merge
composition qualification before integration.
