// SPDX-License-Identifier: AGPL-3.0-or-later
declare const inbound: Hull.Request;
declare const route: Parameters<Hull.Handler>[0];
const requestState: "active" | "completed" | "aborted" | "failed" = route.state;
const requestSignal: Hull.RequestSignal = route.signal;
const reason: string | undefined = requestSignal.reason;
const settlement: Promise<string> = requestSignal.promise;
requestSignal.onabort = (message) => message.toUpperCase();
requestSignal.onabort = null;
requestSignal.onabort = undefined;
// @ts-expect-error W0-TYPES-STATE is an accessor without a setter
route.state = "completed";
// @ts-expect-error W0-TYPES-SIGNAL cannot be replaced
route.signal = requestSignal;
// @ts-expect-error middleware and SSE requests can lack a signal
inbound.signal.promise;
// @ts-expect-error this is not DOM AbortSignal
requestSignal.addEventListener("abort", () => {});
// @ts-expect-error no application authority to abort
requestSignal.aborted = true;
