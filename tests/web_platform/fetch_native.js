// SPDX-License-Identifier: AGPL-3.0-or-later
(async () => {
    const base = "http://example.test";
    function check(ok, label) {
        if (!ok) throw new Error(label);
    }
    async function rejects(promise, match, label) {
        try { await promise; }
        catch (error) {
            check(match(error), label + " got " + String(error));
            return;
        }
        throw new Error(label + " unexpectedly fulfilled");
    }

    await rejects(fetch("http://denied.test/"), e => e.code === "denied" && e.host === "denied.test", "host denial");
    const request = new Request(base + "/echo#fragment", {
        method:"POST", body:new Uint8Array([0, 255, 1])
    });
    const response = await fetch(request);
    check(response.status === 201 && response.url === base + "/echo", "status or URL");
    check(response.headers.get("x-test") === "fixture" &&
          !response.headers.has("set-cookie"), "headers");
    let immutable = false;
    try { response.headers.set("x-test", "edited"); }
    catch (error) { immutable = error instanceof TypeError; }
    check(immutable, "immutable headers");
    check((await response.bytes()).join() === "0,255,1", "binary echo");
    await rejects(fetch(request), e => e instanceof TypeError, "request reuse");

    const form = new FormData();
    form.append("field", "payload");
    const multipart = await fetch(base + "/form", {method:"POST", body:form});
    check((await multipart.text()).includes('name="field"\r\n\r\npayload\r\n'), "form echo");

    check((typeof Request.prototype.formData === "function") === formDataReaderExpected &&
          (typeof Response.prototype.formData === "function") === formDataReaderExpected,
          "formData feature gate");
    if (formDataReaderExpected) {
    const urlForm = new Request(base + "/form", {method:"POST",
        headers:{"content-type":"application/x-www-form-urlencoded; charset=UTF-8"},
        body:"a=first&a=second&currency=%E2%82%AC"});
    const decodedUrl = await urlForm.formData();
    check(decodedUrl.getAll("a").join() === "first,second" &&
          decodedUrl.get("currency") === "€", "URL-encoded form parse");
    await rejects(urlForm.formData(), e => e instanceof TypeError, "form reuse");

    const sourceForm = new FormData();
    sourceForm.append("a", "line\nb");
    sourceForm.append("a", "second");
    sourceForm.append("file", new File([new Uint8Array([0,255,13,10])], 'q".bin',
        {type:"application/octet-stream"}));
    const encoded = new Request(base + "/form", {method:"POST", body:sourceForm});
    const parsed = await encoded.formData();
    check(parsed.getAll("a").join("|") === "line\r\nb|second", "multipart text");
    const file = parsed.get("file");
    check(file.name === 'q".bin' && file.type === "application/octet-stream" &&
          (await file.bytes()).join() === "0,255,13,10", "multipart file");

    const malformed = new Request(base + "/form", {method:"POST",
        headers:{"content-type":"multipart/form-data; boundary=x"},
        body:'--x\r\nContent-Disposition: form-data; name="a"\r\n\r\ntruncated'});
    await rejects(malformed.formData(), e => e instanceof TypeError, "truncated form");
    const ambiguous = new Request(base + "/form", {method:"POST",
        headers:{"content-type":"multipart/form-data; boundary=x; boundary=y"},
        body:"--x--\r\n"});
    await rejects(ambiguous.formData(), e => e instanceof TypeError,
                  "duplicate boundary");
    const defaultFile = new Request(base + "/form", {method:"POST",
        headers:{"content-type":"multipart/form-data; boundary=x"},
        body:'--x\r\nContent-Disposition: form-data; name="f"; filename="a.txt"\r\n\r\nhello\r\n--x--\r\n'});
    check((await defaultFile.formData()).get("f").type === "text/plain",
          "default file type");
    const preamble = new Request(base + "/form", {method:"POST",
        headers:{"content-type":"multipart/form-data; boundary=x"},
        body:'ignored preamble\r\n--x\r\nContent-Disposition: form-data; name="a"\r\n\r\nok\r\n--x--\r\n'});
    check((await preamble.formData()).get("a") === "ok", "multipart preamble");
    const longHeader = new Request(base + "/form", {method:"POST",
        headers:{"content-type":"multipart/form-data; boundary=x"},
        body:'--x\r\nX-Test: ' + "a".repeat(8193) +
            '\r\nContent-Disposition: form-data; name="a"\r\n\r\nok\r\n--x--\r\n'});
    await rejects(longHeader.formData(), e => e instanceof TypeError,
                  "multipart header budget");
    const decoy = new Request(base + "/form", {method:"POST",
        headers:{"content-type":"multipart/form-data; boundary=x"},
        body:'--x\r\nContent-Disposition: form-data; name="a"\r\n\r\none\r\n--xjunk\r\ntwo\r\n--x--\r\n'});
    check((await decoy.formData()).get("a") === "one\r\n--xjunk\r\ntwo",
          "boundary-like bytes remain data");
    const encodedResponse = new Response("a=1&a=2", {
        headers:{"content-type":"application/x-www-form-urlencoded"}});
    check((await encodedResponse.formData()).getAll("a").join() === "1,2",
          "Response.formData");
    const oversize = new Request(base + "/form", {method:"POST",
        headers:{"content-type":"application/x-www-form-urlencoded"},
        body:new ReadableStream({start(c) { c.enqueue(new Uint8Array(4 * 1024 * 1024 + 1)); c.close(); }})});
    await rejects(oversize.formData(), e => e instanceof RangeError,
                  "form aggregate budget");
    const unsupported = new Response("a=b", {headers:{"content-type":"text/plain"}});
    await rejects(unsupported.formData(), e => e instanceof TypeError,
                  "unsupported form media type");
    const locked = new Response("a=b", {
        headers:{"content-type":"application/x-www-form-urlencoded"}});
    const reader = locked.body.getReader();
    await rejects(locked.formData(), e => e instanceof TypeError, "locked form body");
    reader.releaseLock();
    await rejects(Request.prototype.formData.call({}), e => e instanceof TypeError,
                  "borrowed form reader");
    }

    const bytes = new Uint8Array(1024 * 1024 + 17);
    for (let i = 0; i < bytes.length; i++) bytes[i] = i % 251;
    const large = await fetch(base + "/large", {method:"POST", body:bytes});
    const result = await large.bytes();
    check(result.length === bytes.length, "stream length");
    for (let i = 0; i < result.length; i++)
        if (result[i] !== bytes[i]) throw new Error("stream mismatch at " + i);

    const stalled = await fetch(base + "/stall");
    await stalled.body.cancel();
    const ac = new AbortController();
    const reading = await fetch(base + "/stall", {signal:ac.signal});
    const pending = reading.text();
    await Promise.resolve();
    ac.abort("stop");
    await rejects(pending, e => e === "stop", "pending read abort");
    let canceled;
    const uploadTimeout = AbortSignal.timeout(50);
    const upload = new ReadableStream({
        pull() { return new Promise(() => {}); },
        cancel(reason) { canceled = reason; }
    }, {highWaterMark:0});
    await rejects(fetch(base + "/echo", {method:"POST", body:upload, signal:uploadTimeout}),
                  e => e === uploadTimeout.reason, "timed upload abort");
    check(canceled === uploadTimeout.reason && canceled.name === "TimeoutError", "upload cancel");

    const timeout = AbortSignal.timeout(50);
    const timed = await fetch(base + "/stall", {signal:timeout});
    await rejects(timed.text(), e => e === timeout.reason, "timed read abort");
    await rejects(fetch(base + "/late/stall", {signal:AbortSignal.timeout(10)}),
                  e => e.name === "TimeoutError", "late headers");
})()
