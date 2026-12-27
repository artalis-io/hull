# Experimental ReadableStream.tee

`HL_ENABLE_READABLE_TEE=1` exposes `ReadableStream.prototype.tee` for default
streams. It requires `HL_ENABLE_READABLE_STREAM=1` and remains opt-in.

The two branches share chunks by JavaScript value, as required for default
streams. Each branch has its own bounded queue. If an application lets one
branch accumulate more than Hull's fixed queue capacity, that branch errors,
the other branch errors, and the source is canceled while its owner is live.
This capacity limit is a deliberate resource-safety deviation from unbounded
Web Streams queue growth.

Canceling one branch preserves the other. The source receives the two cancel
reasons as an ordered array only after both branches cancel. Request-owner
abandonment errors the branches without invoking the source's JavaScript
algorithms under expired authority. Byte streams and BYOB remain separate.
