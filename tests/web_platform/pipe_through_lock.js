// SPDX-License-Identifier: AGPL-3.0-or-later
test(() => {
    const source = new ReadableStream();
    const pair = {readable:new ReadableStream(), writable:new WritableStream()};
    let reader;
    assert_throws_js(TypeError, () => source.pipeThrough(pair, {
        get preventCancel() { reader = source.getReader(); return false; }
    }));
    assert_false(pair.writable.locked);
    reader.releaseLock();
    let writer;
    assert_throws_js(TypeError, () => source.pipeThrough(pair, {
        get signal() { writer = pair.writable.getWriter(); return undefined; }
    }));
    assert_false(source.locked);
    writer.releaseLock();
}, "pipeThrough checks both locks after converting all options");
