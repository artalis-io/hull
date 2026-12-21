// SPDX-License-Identifier: AGPL-3.0-or-later
'use strict';

promise_test(async () => {
    let ready;
    const pulled = new Promise(resolve => { ready = resolve; });
    const stream = new ReadableStream({
        type: 'bytes',
        pull(controller) { ready(controller); }
    });
    const [left, right] = stream.tee();
    const reader = left.getReader({mode: 'byob'});
    const storage = new Uint8Array([9, 0, 0, 8]);
    const pending = reader.read(storage.subarray(1, 3));
    const controller = await pulled;
    const request = controller.byobRequest;
    const canceled = reader.cancel();
    assert_true((await pending).done);
    const next = right.getReader().read();
    request.view[0] = 17;
    request.respond(1);
    controller.close();
    const {value} = await next;
    assert_array_equals(value, [17]);
    assert_equals(value.byteOffset, 0);
    assert_equals(value.buffer.byteLength, 1);
    await canceled;
}, 'Canceling the BYOB branch during a pull gives its peer only the written bytes');

promise_test(async () => {
    let n = 0;
    const stream = new ReadableStream({
        type: 'bytes',
        pull(controller) {
            controller.enqueue(new Uint8Array([++n]));
            if (n === 2) controller.close();
        }
    });
    const [left, right] = stream.tee();
    const first = left.getReader({mode: 'byob'});
    const second = right.getReader();
    const result = await first.read(new Uint8Array(2), {min: 2});
    assert_array_equals(result.value, [1, 2]);
    result.value.fill(0);
    assert_array_equals((await second.read()).value, [1]);
    assert_array_equals((await second.read()).value, [2]);
    assert_true((await second.read()).done);
}, 'A minimum-size BYOB read leaves independent chunks queued on its peer');
