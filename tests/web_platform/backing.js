// SPDX-License-Identifier: AGPL-3.0-or-later
// QuickJS input and backing-store prerequisites only. No Web API oracle.
test(() => {
    assert_equals("\ud800A\udc00\ud83d\ude00".toWellFormed(), "\ufffdA\ufffd\ud83d\ude00");
    assert_equals("\0\ufeffe\u0301".toWellFormed(), "\0\ufeffe\u0301");
}, "replacement without normalization");

test(() => {
    const proto = Object.getPrototypeOf(Uint8Array.prototype);
    const get = name => Object.getOwnPropertyDescriptor(proto, name).get;
    class Child extends Uint8Array {
        get buffer() { throw new Error("shadow getter"); }
    }
    const b = new ArrayBuffer(8);
    const v = new Child(b, 2, 4);
    assert_equals(get("buffer").call(v), b);
    assert_equals(get("byteOffset").call(v), 2);
    assert_equals(get("byteLength").call(v), 4);
    assert_throws_js(TypeError, () => get("buffer").call(new Proxy(v, {})));
    const moved = b.transfer();
    assert_true(b.detached);
    assert_equals(get("buffer").call(v), b);
    assert_equals(get("byteLength").call(v), 0);
    assert_equals(moved.byteLength, 8);
}, "intrinsic view getters survive detachment");

test(() => {
    const fixed = new ArrayBuffer(4);
    const variable = new ArrayBuffer(4, {maxByteLength: 8});
    const shared = new SharedArrayBuffer(4);
    const get = Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, "resizable").get;
    assert_false(get.call(fixed));
    assert_true(get.call(variable));
    assert_throws_js(TypeError, () => get.call(shared));
    assert_equals(new Uint8Array(shared).byteLength, 4);
}, "distinguish backing stores");
