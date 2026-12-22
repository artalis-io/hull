# Experimental structuredClone

Enable `HL_ENABLE_STRUCTURED_CLONE=1` with `HL_ENABLE_DOM_EXCEPTION=1`.
The default build omits the JavaScript global and TypeScript declaration.
The API operates synchronously inside one QuickJS realm. No network, worker
or native request capability is involved.

The profile supports primitive values other than symbols, plain objects
(including null prototypes), arrays, maps, sets, dates, regular expressions,
boxed primitive values other than symbols, common Error types, DOMException,
fixed-length ArrayBuffers, typed arrays and DataView. Graph references and
cycles survive cloning. Only own enumerable string keys of ordinary objects
and arrays are copied. The result uses ordinary data properties.

When enabled, Blob and File clone into new base-class instances with the
original bytes, MIME type and File metadata. The clone reads private records
and shares immutable segments. Repeated references preserve identity.
Blob and File cannot appear in the transfer list.

Only fixed-length ArrayBuffers may transfer. The implementation allocates
destination storage under the VM memory limit, visits the graph, checks
every listed buffer again after getters have run, copies the final bytes
and detaches the originals in a single native call. This is a copy followed
by detachment and can require space for both buffers. User getters can have
their own side effects, which are never rolled back.

Unsupported values include proxies, functions, shared or resizable buffers,
custom object prototypes, streams and other platform transferables. Unsupported
clones and duplicate transfers raise DataCloneError. The runtime's recursion,
heap and argument-count limits apply. Error stacks and aggregate error lists
are outside this profile. There is no cross-realm or worker serialization.

The local testharness cases are in `tests/web_platform/structured_clone.js`.
With Blob and File enabled, also run `tests/web_platform/clone_blob.js`.
It compares binary contents, metadata, repeated references and subclass
behavior. The pinned upstream battery is `html/webappapis/structured-clone/structured-clone.any.js`.
Its Blob comparisons require the composed Response implementation.

[HTML structured data algorithms](https://html.spec.whatwg.org/multipage/structured-data.html)
