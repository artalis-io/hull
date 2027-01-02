// SPDX-License-Identifier: AGPL-3.0-or-later
const digest: Promise<ArrayBuffer> = crypto.subtle.digest("SHA-256", new Uint8Array(3));
const imported: Promise<CryptoKey> = crypto.subtle.importKey("raw", new Uint8Array(32), "AES-GCM", true, ["encrypt"]);
const signed: Promise<ArrayBuffer> = crypto.subtle.sign("HMAC", {} as CryptoKey, new Uint8Array(3));
const encrypted: Promise<ArrayBuffer> = crypto.subtle.encrypt({name:"AES-GCM", iv:new Uint8Array(12)}, {} as CryptoKey, new Uint8Array(3));
const derivedBits: Promise<ArrayBuffer> = crypto.subtle.deriveBits({name:"PBKDF2", hash:"SHA-256", salt:new Uint8Array(4), iterations:2}, {} as CryptoKey, 256);
const jwk: Promise<JsonWebKey> = crypto.subtle.exportKey("jwk", {} as CryptoKey);
