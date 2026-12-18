// SPDX-License-Identifier: AGPL-3.0-or-later
test(() => {
    assert_throws_js(TypeError, () => TextEncoder());
    class Child extends TextEncoder {}
    const e = new Child({toString() { throw Error("ignored"); }});
    assert_equals(e.encoding, "utf-8");
    assert_equals(Object.prototype.toString.call(e), "[object TextEncoder]");
    assert_equals(TextEncoder.length, 0);
    assert_equals(e.encode.length, 0);
    assert_equals(e.encodeInto.length, 2);
    assert_true(Object.isFrozen(TextEncoder.prototype));
    for (const k of ["encode", "encodeInto", "encoding"]) {
        const d = Object.getOwnPropertyDescriptor(TextEncoder.prototype, k);
        assert_true(d.enumerable);
        for (const fake of [{}, Object.create(e), new Proxy(e,{})])
            assert_throws_js(TypeError, () => (d.get || d.value).call(fake, "", new Uint8Array(0)));
    }
    assert_not_equals(e.encode().buffer, e.encode(undefined).buffer);
}, "construction and brand");

test(() => {
    const e = new TextEncoder();
    const u = new Uint8Array(9);
    assert_array_equals(e.encode(null), [110,117,108,108]);
    assert_equals(e.encodeInto(undefined, u).read, 9);
    assert_throws_js(TypeError, () => e.encode(Symbol()));
    assert_throws_js(TypeError, () => e.encodeInto("x"));
    let n = 0;
    const err = new Error();
    const value = { [Symbol.toPrimitive](hint) {
        assert_equals(hint, "string");
        n++;
        throw err;
    }};
    assert_throws_js(TypeError, () => e.encodeInto(value));
    assert_throws_exactly(err, () => e.encodeInto(value, null));
    assert_throws_exactly(err, () => e.encode(value));
    assert_equals(n, 2);
}, "conversion and exception order");

test(() => {
    const e = new TextEncoder();
    const text = "\0\ufeff\ud800a\udfff\ud83d\ude00e\u0301";
    assert_array_equals(e.encode(text), [0,239,187,191,239,191,189,97,239,191,189,240,159,152,128,101,204,129]);
    for (const s of [text, "a😀", "😀a", "¥€😀a", "\ud800\ud800\udfff", "a".repeat(69)+"€"+"b".repeat(40)]) {
        const all = e.encode(s);
        for (let n=0; n<=all.length+2; ++n) {
            const dest = new Uint8Array(n+4).fill(113);
            let read=0, written=0;
            for (const c of s) {
                const width=e.encode(c).length;
                if (written+width>n) break;
                written+=width;
                read+=c.length;
            }
            const result=e.encodeInto(s,dest.subarray(2,2+n));
            assert_array_equals(Object.keys(result), ["read","written"]);
            assert_equals(result.read,read);
            assert_equals(result.written,written);
            const expected = new Uint8Array(n+4).fill(113);
            expected.set(all.subarray(0,written),2);
            assert_array_equals(dest,expected);
        }
    }
}, "all scalar boundaries and untouched guards");

test(() => {
    const e = new TextEncoder();
    class Child extends Uint8Array {
        get buffer() {throw Error("shadow");}
        get byteLength() {throw Error("shadow");}
        get [Symbol.toStringTag]() {return "Int8Array";}
    }
    const b = new ArrayBuffer(8), d = new Child(b,2,4);
    assert_equals(e.encodeInto("😀", d).written,4);
    const v = new Int8Array(2);
    Object.defineProperty(v,Symbol.toStringTag,{value:"Uint8Array"});
    for (const bad of [v, new Proxy(d,{}), new Uint8Array(new ArrayBuffer(4,{maxByteLength:8}))])
        assert_throws_js(TypeError, () => e.encodeInto("",bad));
    const shared = new Uint8Array(new SharedArrayBuffer(4)).fill(11);
    assert_throws_js(TypeError, () => e.encodeInto("test",shared));
    assert_array_equals(shared,[11,11,11,11]);
    const r = e.encodeInto({toString(){b.transfer();return "test";}},d);
    assert_equals(r.read,0);
    assert_equals(r.written,0);
    assert_equals(e.encodeInto("",d).written,0);
}, "fixed private stores and detachment");
