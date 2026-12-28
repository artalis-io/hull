# Experimental ReadableStream.tee

`HL_ENABLE_READABLE_TEE=1` exposes `ReadableStream.prototype.tee` for default
streams. It requires `HL_ENABLE_READABLE_STREAM=1` and remains opt-in.
Enabling `HL_ENABLE_READABLE_BYTE_STREAM=1` as well allows teeing byte streams.

Default stream branches share chunks by JavaScript value. Each branch has its
own bounded queue. If an application lets one branch accumulate
more than Hull's fixed queue capacity, that branch errors,
the other branch errors, and the source is canceled while its owner is live.
This capacity limit is a deliberate resource-safety deviation from unbounded
Web Streams queue growth.

Canceling one branch preserves the other. The source receives the two cancel
reasons as an ordered array only after both branches cancel. Request-owner
abandonment errors the branches without invoking the source's JavaScript
algorithms under expired authority.

Both branches of a byte stream accept default and BYOB readers. They share
one source read at a time. When a branch supplies a writable view, the tee
forwards it to the source and copies only the returned bytes to its peer.
The peer never receives the caller's backing buffer, even if the initiating
branch cancels during the read. A slower branch retains independent queued
bytes subject to the same queue limit.
