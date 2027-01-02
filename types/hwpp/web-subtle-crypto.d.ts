// SPDX-License-Identifier: AGPL-3.0-or-later
/** Optional server-focused SubtleCrypto profile. */
interface Crypto {
    readonly subtle: SubtleCrypto;
}
interface SubtleCrypto {
    digest(algorithm: "SHA-256" | "SHA-512" | {name: "SHA-256" | "SHA-512"}, data: ArrayBuffer | ArrayBufferView): Promise<ArrayBuffer>;
    sign(algorithm: "HMAC" | {name: "HMAC"}, key: CryptoKey, data: ArrayBuffer | ArrayBufferView): Promise<ArrayBuffer>;
    verify(algorithm: "HMAC" | {name: "HMAC"}, key: CryptoKey, signature: ArrayBuffer | ArrayBufferView, data: ArrayBuffer | ArrayBufferView): Promise<boolean>;
    encrypt(algorithm: {name: "AES-GCM"; iv: ArrayBuffer | ArrayBufferView; additionalData?: ArrayBuffer | ArrayBufferView; tagLength?: 128}, key: CryptoKey, data: ArrayBuffer | ArrayBufferView): Promise<ArrayBuffer>;
    decrypt(algorithm: {name: "AES-GCM"; iv: ArrayBuffer | ArrayBufferView; additionalData?: ArrayBuffer | ArrayBufferView; tagLength?: 128}, key: CryptoKey, data: ArrayBuffer | ArrayBufferView): Promise<ArrayBuffer>;
    deriveBits(algorithm: {name: "PBKDF2" | "HKDF"; hash: "SHA-256" | {name: "SHA-256"}; salt: ArrayBuffer | ArrayBufferView; info?: ArrayBuffer | ArrayBufferView; iterations?: number}, baseKey: CryptoKey, length: number): Promise<ArrayBuffer>;
    deriveKey(algorithm: {name: "PBKDF2" | "HKDF"; hash: "SHA-256" | {name: "SHA-256"}; salt: ArrayBuffer | ArrayBufferView; info?: ArrayBuffer | ArrayBufferView; iterations?: number}, baseKey: CryptoKey, derivedKeyType: {name: "AES-GCM" | "HMAC"; length: 256; hash?: "SHA-256" | {name: "SHA-256"}}, extractable: boolean, keyUsages: KeyUsage[]): Promise<CryptoKey>;
    importKey(format: "raw" | "jwk", keyData: ArrayBuffer | ArrayBufferView | JsonWebKey, algorithm: "HMAC" | "AES-GCM" | "PBKDF2" | "HKDF" | {name: string; hash?: string | {name: string}}, extractable: boolean, keyUsages: KeyUsage[]): Promise<CryptoKey>;
    exportKey(format: "raw", key: CryptoKey): Promise<ArrayBuffer>;
    exportKey(format: "jwk", key: CryptoKey): Promise<JsonWebKey>;
}
type KeyUsage = "sign" | "verify" | "encrypt" | "decrypt" | "deriveBits" | "deriveKey";
interface JsonWebKey {
    kty?: string;
    k?: string;
    alg?: string;
    use?: string;
    key_ops?: string[];
    ext?: boolean;
}
interface CryptoKey {
    readonly type: "secret";
    readonly extractable: boolean;
    readonly algorithm: {readonly name: string; readonly length?: number; readonly hash?: {readonly name: string}};
    readonly usages: readonly KeyUsage[];
}
declare var CryptoKey: { readonly prototype: CryptoKey; };
