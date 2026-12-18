// SPDX-License-Identifier: AGPL-3.0-or-later
test(() => {
    class Reader extends TextDecoder {}
    const d = new Reader();
    assert_equals(d.encoding, "utf-8");
    assert_equals(Object.prototype.toString.call(d), "[object TextDecoder]");
    assert_equals(TextDecoder.length, 0);
    assert_equals(d.decode.length, 0);
    for (const k of ["fatal","ignoreBOM","encoding"]) {
        const desc = Object.getOwnPropertyDescriptor(TextDecoder.prototype,k);
        assert_true(desc.enumerable);
        assert_throws_js(TypeError, () => desc.get.call({}));
    }
    assert_throws_js(TypeError, () => d.decode.call({},new Uint8Array()));
    assert_throws_js(TypeError, () => new TextDecoder(Symbol()));
    assert_throws_js(TypeError, () => new TextDecoder(undefined,0));
    assert_throws_js(RangeError, () => new TextDecoder("\vutf-8"));
    let order = "";
    assert_throws_js(RangeError, () => new TextDecoder({toString(){order+="L";return "bad";}},
        {get fatal(){order+="F";},get ignoreBOM(){order+="I";}}));
    assert_equals(order,"LFI");
    const sentinel = {};
    assert_throws_exactly(sentinel, () => d.decode(undefined,{get stream(){throw sentinel;}}));
    assert_throws_js(TypeError, () => d.decode(null,{get stream(){throw sentinel;}}));
}, "decoder brand and conversion order");

test(() => {
    for (const [bytes,want] of [
        [[0xc0,0xaf],"��"],[[0xe2,40,0xa1],"�(�"],[[0xed,0xa0,0x80],"���"],
        [[0xf4,0x90,0x80,0x80],"����"],[[0xf0,0x9f,0x92],"�"],
        [[0,0xf4,0x8f,0xbf,0xbf],"\0\u{10ffff}"],[[0xe0,0x9f,0xbf],"���"],
        [[0xef,0xbb,0xbf,0xef,0xbb,0xbf],"\ufeff"],[[255,0xef,0xbb,0xbf],"�\ufeff"]
    ]) {
        for(let i=0;i<=bytes.length;i++) for(let j=i;j<=bytes.length;j++) {
            const d = new TextDecoder(), v = new Uint8Array(bytes);
            const first = d.decode(v.subarray(0,i),{stream:true});
            const mid = d.decode(v.subarray(i,j),{stream:true});
            assert_equals(first+mid+d.decode(v.subarray(j)),want);
        }
    }
    const f = new TextDecoder("utf8",{fatal:true});
    f.decode(Uint8Array.of(0xe2),{stream:true});
    assert_throws_js(TypeError,()=>f.decode());
    assert_equals(f.decode(Uint8Array.of(65)),"A");
}, "decoder splits and recovery");

test(() => {
    const d = new TextDecoder(), v = Uint8Array.of(1,65,66,2);
    const dv = new DataView(v.buffer,1,2);
    Object.defineProperty(dv,"buffer",{get(){throw Error();}});
    assert_equals(d.decode(dv),"AB");
    assert_equals(d.decode(new Uint16Array(v.buffer,0,1)),"\x01A");
    assert_equals(d.decode(v,{get stream(){v[1]=67;return false;}}),"\x01CB\x02");
    assert_equals(d.decode(dv,{get stream(){v.buffer.transfer();}}),"");
    assert_equals(d.decode(dv),"");
    assert_equals(d.decode(v),"");
    for (const b of [new SharedArrayBuffer(2),new ArrayBuffer(2,{maxByteLength:4})])
        for (const input of [b,new DataView(b),new Uint8Array(b)])
            assert_throws_js(TypeError,()=>d.decode(input));
    assert_equals(d.decode(Uint8Array.of(0xac),{get stream(){
        d.decode(Uint8Array.of(0xe2,0x82),{stream:true});
        return false;
    }}),"€");
}, "decoder private views and detachment");
