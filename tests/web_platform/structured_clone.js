// SPDX-License-Identifier: AGPL-3.0-or-later
'use strict';

function cloneRefused(fn) {
    let error;
    try { fn(); } catch (e) { error = e; }
    assert_true(error instanceof DOMException);
    assert_equals(error.name, 'DataCloneError');
    assert_equals(error.code, 25);
}

test(() => {
    assert_equals(structuredClone.length, 1);
    assert_throws_js(TypeError, () => structuredClone());
    assert_throws_js(TypeError, () => new structuredClone(1));
    assert_throws_js(TypeError, () => structuredClone(0, {transfer: [1]}));
    assert_equals(structuredClone(undefined), undefined);
    assert_equals(structuredClone(123n), 123n);
    assert_true(Object.is(structuredClone(-0), -0));
}, 'Global signature, required argument and primitive values');

test(() => {
    const obj = {items: new Array(4), set: new Set(), map: new Map()};
    obj.items[2] = obj;
    obj.map.set(obj, obj.set);
    obj.set.add(obj.map);
    const copy = structuredClone(obj);
    assert_not_equals(copy, obj);
    assert_equals(copy.items.length, 4);
    assert_false(0 in copy.items);
    assert_equals(copy.items[2], copy);
    assert_equals(copy.map.get(copy), copy.set);
    assert_true(copy.set.has(copy.map));
}, 'Cycles, repeated references, sparse arrays, Map and Set');

test(() => {
    const obj = Object.create(null);
    obj.__proto__ = {value: 1};
    obj[Symbol()] = 42;
    Object.defineProperty(obj, 'hidden', {value: 1});
    const result = structuredClone(obj);
    assert_equals(Object.getPrototypeOf(result), Object.prototype);
    assert_array_equals(Reflect.ownKeys(result), ['__proto__']);
    assert_equals(result.__proto__.value, 1);
}, 'Own enumerable string keys become plain data properties');

test(() => {
    const re = /hi/gim;
    re.lastIndex = 5;
    const value = structuredClone([new Date(5), re, Object(4n), Object('x'), Object(false)]);
    assert_equals(value[0].getTime(), 5);
    assert_equals(value[1].flags, 'gim');
    assert_equals(value[1].lastIndex, 0);
    assert_equals(value[2].valueOf(), 4n);
    assert_equals(value[3].valueOf(), 'x');
    assert_false(value[4].valueOf());
}, 'Date, RegExp and boxed primitives retain their internal values');

test(() => {
    const err = new RangeError('range');
    err.cause = err;
    const cloned = structuredClone(err);
    assert_true(cloned instanceof RangeError);
    assert_equals(cloned.cause, cloned);
    assert_equals(cloned.message, 'range');
    const dom = structuredClone(new DOMException('stop', 'AbortError'));
    assert_equals(dom.name, 'AbortError');
    assert_equals(dom.message, 'stop');
}, 'Error causes and DOMException names and messages');

test(() => {
    const b = new ArrayBuffer(16);
    const u = new Uint16Array(b, 4, 3);
    const v = new DataView(b, 2, 8);
    u[0] = 123;
    const copy = structuredClone([v, u, b, u]);
    assert_equals(copy[0].buffer, copy[2]);
    assert_equals(copy[1].buffer, copy[2]);
    assert_equals(copy[0].byteOffset, 2);
    assert_equals(copy[0].byteLength, 8);
    assert_equals(copy[1], copy[3]);
    assert_equals(copy[1].length, 3);
    u[0] = 42;
    assert_equals(copy[1][0], 123);
}, 'Views share a cloned backing store with original offsets and lengths');

test(() => {
    const a = new Uint8Array([0, 1, 2, 3]);
    const b = new ArrayBuffer(0);
    const value = {view: a.subarray(1, 3), get changed() { a[1] = 9; return true; }};
    const copy = structuredClone(value, {transfer: new Set([a.buffer, b])});
    assert_true(a.buffer.detached);
    assert_true(b.detached);
    assert_equals(copy.view.byteOffset, 1);
    assert_array_equals(copy.view, [9, 2]);
}, 'Transfer snapshots after getters and detaches even unreachable buffers');

test(() => {
    const a = new ArrayBuffer(8);
    const b = new ArrayBuffer(4);
    cloneRefused(() => structuredClone(a, {transfer: [a, a]}));
    cloneRefused(() => structuredClone(a, {transfer: [a, new Uint8Array(b)]}));
    cloneRefused(() => structuredClone([a, () => {}], {transfer: [a]}));
    const err = new Error();
    assert_throws_exactly(err, () => structuredClone({get x() { throw err; }}, {transfer: [a]}));
    cloneRefused(() => structuredClone({get x() { b.transfer(); }}, {transfer: [a, b]}));
    assert_false(a.detached);
    cloneRefused(() => structuredClone(b));
}, 'Failed validation and throwing getters preserve other transfer entries');

test(() => {
    const proxy = new Proxy({}, {ownKeys() { throw new Error('unexpected trap'); }});
    for (const value of [proxy, Symbol(), Object(Symbol()), Promise.resolve(),
        new WeakMap(), new WeakSet(), new SharedArrayBuffer(1),
        new ArrayBuffer(1, {maxByteLength: 2})])
        cloneRefused(() => structuredClone(value));
}, 'Unsupported classes and shared or resizable storage are refused');
