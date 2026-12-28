# Synchronous Event and EventTarget candidate

`HL_ENABLE_EVENT_TARGET=1` is default off. JavaScript exposes
`Event`, `CustomEvent` and `EventTarget`; Lua uses the pure
`hull/event@1` module. This profile covers standalone targets only: listener
identity, capture-keyed registration, ordering, removal, once, passive
preventDefault, reentrant dispatch rejection and exception-isolated dispatch.
The JavaScript implementation reports listener errors to Hull's console and
continues dispatch; Lua returns an error list alongside the cancellation
result. Both are bounded by their VM heap and instruction budgets.

CustomEvent retains the detail value by reference. Reinitialization during
dispatch leaves the event unchanged. When the DOMException profile is active,
invalid redispatch raises InvalidStateError. Standalone targets do not add an
event tree or a shared global listener registry across application requests.

The separate experimental Abort composition adds signal-linked listener
removal, trusted native abort events, and run-tag suppression for listeners
registered by abandoned requests. See `abort-signal.md`; this does not change
the independent Event candidate's qualification identity.

The normative references are the WHATWG DOM
[Event](https://dom.spec.whatwg.org/#interface-event) and
[EventTarget](https://dom.spec.whatwg.org/#interface-eventtarget) interfaces.
Pinned applicable WPT accounting, hosted and sanitizer qualification remain
pending. This is an independently reviewable partial, opt-in,
release-pending candidate.

## Listener lifetime in a reused VM

Keep the three listener methods on explicit EventTarget instances. The server
reuses a VM across requests. A VM-wide registry would let unrelated requests
invoke each other's callbacks and retain request data. The current run tag
identifies a job's owner, but a successful request can finish without ever
being marked abandoned. Filtering failed tags alone cannot give a global
registry a request lifetime. Applications should create a target per request
unless they explicitly intend to share it. A future global target would need
a request scope that survives async resumes and releases its listeners on
success, failure and disconnect.

A listener installed by an abandoned run must stay suppressed across failed
tag sweeps, even when it has no pending jobs. Each tagged registration holds
a private owner token. The runtime indexes those tokens without rooting
callbacks. Dispatch removes a stale registration, and adding the same
callback again can replace it. A retained target can still hold an unused
listener until removal, dispatch, replacement or collection. Listener lists
live in a private field so QuickJS can collect a target whose listener closes
over that target.

Run the native regression with the feature flags in [composed Fetch](composed-fetch.md)
and replace the build target with
`-f Makefile -f tests/web_platform/event_lifetime.mk test-event-lifetime`.
It exercises 256 subsequent abandoned runs and 512 cyclic targets.
