// W0-TYPES-STATE and W0-TYPES-SIGNAL. Compile only, outside the app fixture glob.
// SPDX-License-Identifier: AGPL-3.0-or-later
declare const inbound: Hull.Request;
const pathControl: string = inbound.path;
// @ts-expect-error W0-TYPES-STATE, remove once the declaration lands
const requestState = inbound.state;
// @ts-expect-error W0-TYPES-SIGNAL, remove once the declaration lands
const requestSignal = inbound.signal;
