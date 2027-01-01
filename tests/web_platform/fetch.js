// SPDX-License-Identifier: AGPL-3.0-or-later
promise_test(async t => {
    const response = Response.json({message:"雪"}, {status:201});
    assert_true(response.ok);
    assert_equals(response.headers.get("content-type"), "application/json");
    const copy = response.clone();
    assert_false(response.bodyUsed);
    const parsed = response.json();
    assert_true(response.bodyUsed);
    assert_equals((await parsed).message, "雪");
    assert_equals(await copy.text(), '{"message":"雪"}');
    await promise_rejects_js(t, TypeError, response.bytes());
    assert_throws_js(TypeError, () => response.clone());
}, "Response cloning and single consumption");

promise_test(async () => {
    const bytes = new Uint8Array([0,255,1,2]);
    const request = new Request("https://example.org", {
        method:"post", body:bytes.subarray(1,3), headers:{Host:"other"}
    });
    bytes.fill(0);
    assert_false(request.headers.has("host"));
    assert_equals(request.method, "POST");
    const copy = new Request(request);
    assert_true(request.bodyUsed);
    assert_array_equals(await copy.bytes(), [255,1]);
}, "Request snapshots the byte range and transfers a prior body");

promise_test(async t => {
    const c = new AbortController();
    const req = new Request("https://example.org", {signal:c.signal});
    c.abort("stopped");
    await promise_rejects_exactly(t, "stopped", fetch(req));
}, "Pre-aborted fetch rejects before transport");

test(() => {
    assert_throws_js(TypeError, () => new Request("https://example.org", {method:"TRACE"}));
    assert_throws_js(TypeError, () => new Request("https://example.org", {body:"x"}));
    assert_throws_js(TypeError, () => new Response("x", {status:204}));
    assert_throws_js(RangeError, () => new Response(null, {status:199}));
    const headers = new Response(null,{headers:{"set-cookie":"x"}}).headers;
    assert_false(headers.has("set-cookie"));
}, "Fetch validates methods, status and protected headers");

promise_test(async () => {
    const bytes = new Uint8Array([1,2]);
    const blob = new Blob([bytes]);
    const reader = blob.stream().getReader({mode:"byob"});
    const chunk = await reader.read(new Uint8Array(8));
    assert_array_equals(chunk.value, [1,2]);
    chunk.value.fill(0);
    assert_array_equals(await blob.bytes(), [1,2]);
    assert_true((await reader.read(new Uint8Array(8))).done);
    const split = new Blob([new Uint8Array([226]), new Uint8Array([130,172])]);
    assert_equals(await new Response(split).text(), "€");
    const strings = split.textStream().getReader();
    assert_equals((await strings.read()).value, "€");
}, "Blob reads isolate storage and preserve split UTF-8");

promise_test(async () => {
    const form = new FormData();
    form.append("a", "line\nb");
    form.append("f", new Blob([new Uint8Array([0,255])]), 'q".bin');
    const req = new Request("https://example.org", {method:"POST", body:form});
    const type = req.headers.get("content-type");
    assert_true(type.startsWith("multipart/form-data; boundary="));
    const delimiter = type.split("=")[1];
    const bytes = await req.bytes();
    const text = new TextDecoder().decode(bytes);
    assert_true(text.startsWith("--" + delimiter + "\r\n"));
    assert_true(text.includes('name="a"\r\n\r\nline\r\nb\r\n'));
    assert_true(text.includes('filename="q%22.bin"'));
    assert_true(text.endsWith("--" + delimiter + "--\r\n"));
    assert_equals(bytes[bytes.indexOf(0)+1], 255);
}, "Multipart encoding normalizes text, escapes names and preserves file bytes");

promise_test(async t => {
    const request = new Request("https://example.org", {method:"POST",
        headers:{"content-type":"application/x-www-form-urlencoded; charset=UTF-8"},
        body:"name=first&name=second&currency=%E2%82%AC&space=a+b"});
    const form = await request.formData();
    assert_array_equals(form.getAll("name"), ["first", "second"]);
    assert_equals(form.get("currency"), "€");
    assert_equals(form.get("space"), "a b");
    assert_true(request.bodyUsed);
    await promise_rejects_js(t, TypeError, request.formData());
}, "Request.formData parses URL-encoded entries once");

promise_test(async t => {
    const source = new FormData();
    source.append("name", "line\nb");
    source.append("name", "second");
    source.append("file", new File([new Uint8Array([0,255,13,10])], 'q".bin',
        {type:"application/octet-stream"}));
    const request = new Request("https://example.org", {method:"POST", body:source});
    const copy = request.clone();
    const form = await request.formData();
    assert_array_equals(form.getAll("name"), ["line\r\nb", "second"]);
    const file = form.get("file");
    assert_equals(file.name, 'q".bin');
    assert_equals(file.type, "application/octet-stream");
    assert_array_equals(await file.bytes(), [0,255,13,10]);
    assert_equals((await copy.formData()).get("name"), "line\r\nb");
    await promise_rejects_js(t, TypeError, request.text());
}, "Request.formData preserves duplicate fields and binary files");

promise_test(async t => {
    const make = (type, body) => new Request("https://example.org", {method:"POST",
        headers:{"content-type":type}, body});
    await promise_rejects_js(t, TypeError,
        make("text/plain", "a=b").formData());
    await promise_rejects_js(t, TypeError,
        make("multipart/form-data; boundary=x", "--x\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nvalue")
            .formData());
    await promise_rejects_js(t, TypeError,
        make("multipart/form-data; boundary=x", "--x\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nvalue\r\n--x--junk")
            .formData());
    const locked = make("application/x-www-form-urlencoded", "a=b");
    const reader = locked.body.getReader();
    await promise_rejects_js(t, TypeError, locked.formData());
    reader.releaseLock();
}, "Request.formData rejects unsupported, malformed and locked bodies");
