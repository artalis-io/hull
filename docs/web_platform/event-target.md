# Synchronous Event and EventTarget candidate

`HL_ENABLE_EVENT_TARGET=1` is default off. JavaScript exposes
`globalThis.Event` and `globalThis.EventTarget`; Lua uses the pure
`hull/event@1` module. This profile covers standalone targets only: listener
identity, capture-keyed registration, ordering, removal, once, passive
preventDefault, reentrant dispatch rejection and exception-isolated dispatch.
The JavaScript implementation reports listener errors to Hull's console and
continues dispatch; Lua returns an error list alongside the cancellation
result. Both are bounded by their VM heap and instruction budgets.

There is no event tree, DOM node propagation, AbortSignal registration,
request cancellation or notification ownership in this increment. A supplied
`signal` option is rejected so it cannot appear to provide cancellation while
silently doing nothing. The standalone JavaScript profile currently raises a
plain Error for invalid redispatch because DOMException is an independent
candidate; the normative `InvalidStateError` mapping is a known conformance
gap to close in composition. These limitations preclude full DOM Events
conformance credit.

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
