// SPDX-License-Identifier: AGPL-3.0-or-later
promise_test(async () => {
    class Derived extends File {
        get name() { throw new Error("shadowed name"); }
        get type() { throw new Error("shadowed type"); }
        get lastModified() { throw new Error("shadowed timestamp"); }
    }
    const original = new Derived([Uint8Array.of(0, 255, 7)], "data.bin",
        {type:"APPLICATION/OCTET-STREAM", lastModified:17});
    const slice = original.slice(1, 3, "text/plain");
    const result = structuredClone([original, original, slice]);
    assert_equals(result[0], result[1]);
    assert_not_equals(result[0], original);
    assert_equals(Object.getPrototypeOf(result[0]), File.prototype);
    assert_equals(result[0].name, "data.bin");
    assert_equals(result[0].type, "application/octet-stream");
    assert_equals(result[0].lastModified, 17);
    assert_equals(Object.getPrototypeOf(result[2]), Blob.prototype);
    assert_equals(result[2].type, "text/plain");
    assert_array_equals(await result[2].bytes(), [255, 7]);
    const bytes = await result[0].bytes();
    bytes[0] = 4;
    assert_array_equals(await original.bytes(), [0, 255, 7]);
    assert_array_equals(await result[0].bytes(), [0, 255, 7]);
    assert_throws_dom("DataCloneError", () => structuredClone(Object.create(Blob.prototype)));
    assert_throws_dom("DataCloneError", () => structuredClone(slice, {transfer:[slice]}));
    assert_false("__hullBlobInternal" in globalThis);
}, "Clone Blob and File using private bytes, metadata and identity");
