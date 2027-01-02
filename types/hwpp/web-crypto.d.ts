// SPDX-License-Identifier: AGPL-3.0-or-later
interface Crypto {
    getRandomValues<T extends ArrayBufferView>(array: T): T;
}
declare const crypto: Crypto;
