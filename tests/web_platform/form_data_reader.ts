// SPDX-License-Identifier: AGPL-3.0-or-later
const parsedRequest: Promise<FormData> = new Request("https://example.test/", {
    method: "POST", body: "a=1",
    headers: {"content-type": "application/x-www-form-urlencoded"}
}).formData();
const parsedResponse: Promise<FormData> = new Response("a=1", {
    headers: {"content-type": "application/x-www-form-urlencoded"}
}).formData();
void parsedRequest;
void parsedResponse;
