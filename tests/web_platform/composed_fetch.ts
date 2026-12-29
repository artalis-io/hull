// SPDX-License-Identifier: AGPL-3.0-or-later
// Type-check with the complete types/hwpp profile and --lib es2022.
const source: ReadableStream<Uint8Array> = new ReadableStream({
    type: "bytes",
    autoAllocateChunkSize: 64,
    pull(controller) {
        const pending = controller.byobRequest;
        if (pending?.view) {
            pending.view[0] = 9;
            pending.respond(1);
        }
    }
});
const body = new FormData();
body.append("name", new File(["sample"], "sample.txt"));
const request = new Request("https://example.test", {method:"POST", body});
const copy: Request = request.clone();
const result: Promise<Uint8Array> = new Response(source).bytes();
const custom: number = new CustomEvent("n", {detail: 2}).detail;
// @ts-expect-error Only the byte controller can create a BYOB request.
new ReadableStreamBYOBRequest();
