// SPDX-License-Identifier: AGPL-3.0-or-later
'use strict';

promise_test(async t => {
    let controller;
    const stream = new ReadableStream({
        type: 'bytes',
        start(c) { controller = c; }
    });
    const first = stream.getReader({mode: 'byob'});
    const pending = first.read(new Uint8Array(4));
    const request = controller.byobRequest;
    first.releaseLock();
    await promise_rejects_js(t, TypeError, pending);
    const next = stream.getReader().read();
    request.view[0] = 17;
    request.respond(1);
    controller.close();
    assert_array_equals((await next).value, [17]);
}, 'Released BYOB bytes satisfy a waiting default reader without auto allocation');

promise_test(async () => {
    let controller;
    const stream = new ReadableStream({
        type: 'bytes', autoAllocateChunkSize: 4,
        start(c) { controller = c; }
    });
    const reader = stream.getReader();
    const first = reader.read();
    const second = reader.read();
    const old = controller.byobRequest;
    controller.enqueue(new Uint8Array([5]));
    assert_equals(old.view, null);
    const current = controller.byobRequest;
    assert_equals(current.view.byteLength, 4);
    current.view[0] = 7;
    current.respond(1);
    assert_equals(controller.byobRequest, null);
    assert_array_equals((await first).value, [5]);
    assert_array_equals((await second).value, [7]);
}, 'Enqueue discards only the matching default read reservation');

promise_test(async () => {
    let controller;
    const stream = new ReadableStream({
        type: 'bytes', autoAllocateChunkSize: 8,
        start(c) { controller = c; }
    });
    const reader = stream.getReader();
    const pending = reader.read();
    const request = controller.byobRequest;
    await reader.cancel();
    assert_true((await pending).done);
    assert_equals(request.view, null);
    assert_equals(controller.byobRequest, null);
}, 'Cancellation invalidates the auto-allocated request');
