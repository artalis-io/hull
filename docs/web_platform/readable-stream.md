# Experimental default ReadableStream profile

`HL_ENABLE_READABLE_STREAM=1` is default off. It exposes the standard
`ReadableStream`, `ReadableStreamDefaultReader`, and
`ReadableStreamDefaultController` global names in JavaScript. The source branch
is based on signed Abort candidate `41c9d10ab1a1eb38a61c4b72c155d63c1adae8f4`,
itself composed from frozen lifecycle `f174689a8454493c07c9302dc676d61fe4cf99f4`,
notification cap `4e49ea82216dae6dd0391f14174ecd06b9c3b0fc`, and Event
candidate `8610d91e903a85613823b170fe0ff1b61256aa1d`.

This first increment implements default readable sources, synchronous `start`,
serialized `pull`, `cancel`, queueing and desired size, locking, default reader
reads and release, close and error, and promise settlement. Standalone stream
objects have no native transport, response commitment, or HTTP authority.
QuickJS promises and Hull's existing VM budgets govern the asynchronous work.

This is not a complete Web Streams implementation. Byte streams, BYOB,
`tee`, `pipeTo`, `pipeThrough`, async iteration, writable and transform streams,
and built-in queueing strategy constructors remain unsupported. The
experimental profile caps queued chunks and outstanding reads at 1024 per
stream; exceeding either bound is a documented Hull resource deviation. The
underlying source is application code and retains its registration run tag.
Subsequent `pull` and `cancel` calls skip that application algorithm after its
run was abandoned; cancellation still clears the internal queue. This prevents
an unrelated request from executing an expired source callback. Pending reads
whose `start` or `pull` promise settles after abandonment are rejected by a
private cleanup reaction. A pending `cancel` result also settles when its
underlying cancellation promise settles, so a later live observer receives
fulfillment or rejection while the abandoned run's observer stays suppressed.
These private reactions have no application callback or request authority;
ordinary source reactions keep their original run ownership. A source promise
that never settles may leave its standalone read or cancellation result pending,
while native request cleanup remains independent. Wider cross-request ownership and
integration with native HTTP transport remain open qualification obligations.
After the final queued chunk is read, or after error or cancellation, a retained
stream releases references to source callbacks and the source object. While a
requested close still has queued chunks, those references remain until the
stream actually closes. A retained stream also keeps an error reason when
errored, as required for later reads.

A source registered under a nonzero request run tag refuses reader acquisition,
reads and cancellation from another live run tag. This prevents a caller in a
different request from invoking the source's JavaScript algorithm under its
own request authority. A stream registered outside a request (tag zero)
remains shareable. Cross-request transfer of a live request-owned source is
an intentional Hull security deviation; transfer buffered data or create an
application-owned source when sharing is required. Native request cleanup
remains independent of this JavaScript refusal. After the owner run is
abandoned, another run may still cancel to clear internal state; Hull skips
the abandoned source's cancellation callback.

Normative target: [WHATWG Streams](https://streams.spec.whatwg.org/). Pinned WPT
accounting, exact-source native and sanitizer controls, ownership tests, and
post-lifecycle-merge integration are required before compatibility claims or
release. This profile is partial, opt-in and release pending.
