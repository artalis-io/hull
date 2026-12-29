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
