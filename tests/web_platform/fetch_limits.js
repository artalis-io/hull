// SPDX-License-Identifier: AGPL-3.0-or-later
(async () => {
    const base = "http://example.test";
    const stall = base + "/stall";
    async function refuse(promise, text) {
        try { await promise; }
        catch (error) {
            if (error instanceof RangeError && text.test(error.message)) return;
            throw error;
        }
        throw new Error("Missing resource refusal " + text);
    }
    if (limit === 64) {
        const size = 4 * 1024 * 1024;
        await refuse(fetch(base + "/echo", {
            method:"POST", body:new Uint8Array(size + 1)
        }), /Blob exceeds byte limit/);
        let canceled;
        const oversized = new ReadableStream({
            start(c) {
                c.enqueue(new Uint8Array(size));
                c.enqueue(new Uint8Array(1));
            },
            cancel(reason) { canceled = reason; }
        });
        await refuse(fetch(base + "/echo", {method:"POST", body:oversized}), /4 MiB/);
        if (!(canceled instanceof RangeError)) throw new Error("upload not canceled");
        const exact = await fetch(base + "/echo", {
            method:"POST", body:new Uint8Array(size)
        });
        if ((await exact.bytes()).length !== size) throw new Error("boundary echo");
    }
    // Discard a full batch. Let the final native completion return and
    // release its handle before demanding every slot again.
    await Promise.all(Array.from({length:limit}, () => fetch(stall)));
    await new Promise(resolve => AbortSignal.timeout(1).addEventListener("abort", resolve));
    const held = await Promise.all(Array.from({length:limit}, () => fetch(stall)));
    await refuse(fetch(stall), limit === 64 ? /too many requests/ : /heap limit/);
    await held.pop().body.cancel();
    held.push(await fetch(stall));
    await Promise.all(held.map(r => r.body.cancel()));
    // Leave three distinct owners for stop_async. Keep JS references alive
    // so collection cannot stand in for the shutdown hook.
    const unread = await fetch(stall);
    const reading = await fetch(stall);
    globalThis.retained = [unread, reading.text(), fetch(base + "/late/stall")];
})()
