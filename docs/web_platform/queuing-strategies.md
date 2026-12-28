# Experimental queueing strategies

`HL_ENABLE_QUEUING_STRATEGIES=1` is default off. It exposes the standard
`CountQueuingStrategy` and `ByteLengthQueuingStrategy` JavaScript globals.
Each constructor converts and stores the required unrestricted-double
`highWaterMark` without validating its range. A stream constructor validates
the value when the strategy is used. Each strategy exposes one shared,
nonconstructible `size` function per JavaScript realm.

The strategies use the existing ReadableStream and WritableStream queueing
algorithms. They neither grant a capability nor create a native resource.
Standalone stream queue bounds and Hull hardening remain in force.

Normative target: [WHATWG Streams](https://streams.spec.whatwg.org/).
The profile is partial, opt-in and release pending.
