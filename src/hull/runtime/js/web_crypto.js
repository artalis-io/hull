// SPDX-License-Identifier: AGPL-3.0-or-later
((admit, random, uuidEnabled, run, secureCopy) => {
    "use strict";
    const proto = Object.getPrototypeOf(Uint8Array.prototype);
    const get = key => Object.getOwnPropertyDescriptor(proto, key).get;
    const tag = get(Symbol.toStringTag);
    const length = get("byteLength"), offset = get("byteOffset"), buffer = get("buffer");
    const abLength = Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, "byteLength").get;
    const dvGet = key => Object.getOwnPropertyDescriptor(DataView.prototype, key).get;
    const dvLength = dvGet("byteLength"), dvOffset = dvGet("byteOffset"), dvBuffer = dvGet("buffer");
    const integers = new Set(["Int8Array","Uint8Array","Uint8ClampedArray","Int16Array",
        "Uint16Array","Int32Array","Uint32Array","BigInt64Array","BigUint64Array"]);
    const hex = "0123456789abcdef";
    const methods = {
        getRandomValues(view) {
            if (this !== crypto || !ArrayBuffer.isView(view))
                throw new TypeError("Expected an ArrayBufferView");
            admit();
            if (!integers.has(tag.call(view)))
                throw new DOMException("Expected integer array", "TypeMismatchError");
            const n = length.call(view);
            if (n > 65536) throw new DOMException("Too many bytes", "QuotaExceededError");
            const bytes = new Uint8Array(buffer.call(view), offset.call(view), n);
            if (n) bytes.set(new Uint8Array(random(n)));
            return view;
        }
    };
    if (uuidEnabled) methods.randomUUID = function randomUUID() {
        if (this !== crypto) throw new TypeError("Invalid Crypto receiver");
        admit();
        const bytes = new Uint8Array(random(16));
        bytes[6] = (bytes[6] & 15) | 64;
        bytes[8] = (bytes[8] & 63) | 128;
        let text = "";
        for (let i = 0; i < bytes.length; i++) {
            if (i === 4 || i === 6 || i === 8 || i === 10) text += "-";
            text += hex[bytes[i] >> 4] + hex[bytes[i] & 15];
        }
        return text;
    };
    if (run !== undefined) {
        const keys = new WeakMap();
        class CryptoKey {
            constructor() { throw new TypeError("Illegal constructor"); }
            get type() { return keyRecord(this).type; }
            get extractable() { return keyRecord(this).extractable; }
            get algorithm() { return keyRecord(this).algorithm; }
            get usages() { return keyRecord(this).usages; }
        }
        function keyRecord(key) {
            const record = keys.get(key);
            if (!record) throw new TypeError("Invalid CryptoKey");
            return record;
        }
        Object.defineProperty(CryptoKey.prototype, Symbol.toStringTag,
            {value:"CryptoKey"});
        Object.freeze(CryptoKey.prototype);
        Object.defineProperty(globalThis, "CryptoKey", {value:CryptoKey});
        function keyBytes(value, limit = Infinity, errorName = "OperationError") {
            if (value instanceof ArrayBuffer) {
                const n = abLength.call(value);
                if (n > limit) throw new DOMException("Input exceeds resource limit", errorName);
                return n ? new Uint8Array(value).slice() : new Uint8Array(0);
            }
            if (ArrayBuffer.isView(value)) {
                const dataView = value instanceof DataView;
                const source = (dataView ? dvBuffer : buffer).call(value);
                /* The algorithm's property getters can transfer the input
                 * during normalization. A detached BufferSource then has
                 * zero bytes; avoid constructing a view over its buffer. */
                if (!abLength.call(source)) return new Uint8Array(0);
                const n = (dataView ? dvLength : length).call(value);
                if (n > limit) throw new DOMException("Input exceeds resource limit", errorName);
                const start = (dataView ? dvOffset : offset).call(value);
                return new Uint8Array(source, start, n).slice();
            }
            throw new TypeError("Expected BufferSource");
        }
        function withBytes(value, action, limit = Infinity, errorName = "OperationError") {
            const bytes = keyBytes(value, limit, errorName);
            try { return action(bytes); }
            finally { bytes.fill(0); }
        }
        function algorithmName(value) {
            const name = typeof value === "string" ? value : value?.name;
            if (name === undefined) throw new TypeError("Expected algorithm name");
            return String(name).replace(/[a-z]/g, char => char.toUpperCase());
        }
        const base64url = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
        function encodeKey(bytes) {
            const parts = [];
            for (let i = 0; i < bytes.length; i += 3) {
                const block = (bytes[i] << 16) | ((bytes[i + 1] ?? 0) << 8) | (bytes[i + 2] ?? 0);
                parts.push(base64url[(block >>> 18) & 63], base64url[(block >>> 12) & 63]);
                if (i + 1 < bytes.length) parts.push(base64url[(block >>> 6) & 63]);
                if (i + 2 < bytes.length) parts.push(base64url[block & 63]);
            }
            return parts.join("");
        }
        function decodeKey(text) {
            if (typeof text !== "string" || text.length > 87382 || text.length % 4 === 1)
                throw new DOMException("Invalid JWK key", "DataError");
            const out = new Uint8Array(Math.floor(text.length * 3 / 4));
            try {
                let value = 0, bits = 0, index = 0;
                for (const char of text) {
                    const digit = base64url.indexOf(char);
                    if (digit < 0) throw new DOMException("Invalid JWK key", "DataError");
                    value = (value << 6) | digit;
                    bits += 6;
                    if (bits >= 8) { bits -= 8; out[index++] = (value >>> bits) & 255; }
                }
                if ((value & ((1 << bits) - 1)) !== 0)
                    throw new DOMException("Noncanonical JWK key", "DataError");
                return out;
            } catch (error) {
                out.fill(0);
                throw error;
            }
        }
        function jwkBytes(jwk, name, usages, extractable, allowed) {
            if (!jwk || typeof jwk !== "object" || jwk.kty !== "oct")
                throw new DOMException("Expected octet JWK", "DataError");
            if (name !== "HMAC" && name !== "AES-GCM")
                throw new DOMException("JWK unsupported for this key", "NotSupportedError");
            const expected = name === "HMAC" ? "HS256" : "A256GCM";
            if ((jwk.alg !== undefined && jwk.alg !== expected) ||
                (jwk.use !== undefined && jwk.use !== (name === "HMAC" ? "sig" : "enc")) ||
                (jwk.ext === false && extractable) ||
                (jwk.key_ops !== undefined && (!Array.isArray(jwk.key_ops) ||
                    new Set(jwk.key_ops).size !== jwk.key_ops.length ||
                    jwk.key_ops.some(x => !allowed.includes(x)) ||
                    usages.some(x => !jwk.key_ops.includes(x)))))
                throw new DOMException("JWK metadata mismatch", "DataError");
            return decodeKey(jwk.k);
        }
        function operationKey(algorithm, key, usage, name) {
            const requested = algorithmName(algorithm);
            const record = keyRecord(key);
            if (requested !== name) throw new DOMException("Algorithm mismatch", "InvalidAccessError");
            if (record.algorithm.name !== name || !record.usages.includes(usage))
                throw new DOMException("Key usage denied", "InvalidAccessError");
            return record;
        }
        function gcmParameters(algorithm) {
            /* operationKey has already normalized and checked the name.
             * Reading it again could rerun an app getter after it detached
             * a BufferSource, unlike one WebIDL normalization pass. */
            if (!algorithm || typeof algorithm !== "object")
                throw new DOMException("Unsupported encryption algorithm", "NotSupportedError");
            const iv = keyBytes(algorithm.iv, 12);
            try {
                if (iv.length !== 12 || (algorithm.tagLength !== undefined && algorithm.tagLength !== 128))
                    throw new DOMException("Unsupported AES-GCM parameters", "OperationError");
                const aad = algorithm.additionalData === undefined
                    ? new Uint8Array(0) : keyBytes(algorithm.additionalData, 65536);
                return {iv, aad};
            } catch (error) { iv.fill(0); throw error; }
        }
        function derive(algorithm, record, length, name) {
            if (!algorithm || typeof algorithm !== "object" ||
                (name !== "PBKDF2" && name !== "HKDF"))
                throw new DOMException("Unsupported derivation", "NotSupportedError");
            const hash = algorithmName(algorithm.hash);
            if (hash !== "SHA-256")
                throw new DOMException("Unsupported derivation hash", "NotSupportedError");
            if (!Number.isInteger(length) || length < 8 || length % 8 || length > 65536)
                throw new DOMException("Invalid derived length", "OperationError");
            const bytes = length / 8;
            if (name === "PBKDF2") {
                if (!Number.isInteger(algorithm.iterations) || algorithm.iterations < 1 ||
                    algorithm.iterations > 1000000 || bytes > 8192)
                    throw new DOMException("PBKDF2 resource limit", "OperationError");
                return withBytes(algorithm.salt, salt =>
                    run(7, salt.buffer, record.bytes, undefined, undefined,
                        algorithm.iterations, bytes), 65536);
            }
            if (bytes > 8160) throw new DOMException("HKDF output limit", "OperationError");
            return withBytes(algorithm.salt, salt =>
                withBytes(algorithm.info, info =>
                    run(8, salt.buffer, record.bytes, info.buffer, undefined,
                        0, bytes), 65536), 65536);
        }
        class SubtleCrypto {
            constructor() { throw new TypeError("Illegal constructor"); }
            async digest(algorithm, data) {
                if (this !== subtle) throw new TypeError("Invalid SubtleCrypto receiver");
                admit();
                const name = algorithmName(algorithm);
                const kind = name === "SHA-256" ? 1 : name === "SHA-512" ? 2 : 0;
                if (!kind) throw new DOMException("Unsupported digest", "NotSupportedError");
                return withBytes(data, bytes => run(kind, bytes.buffer,
                    undefined, undefined, undefined, 0, 0), 4194304);
            }
            async sign(algorithm, key, data) {
                if (this !== subtle) throw new TypeError("Invalid SubtleCrypto receiver");
                admit();
                const record = operationKey(algorithm, key, "sign", "HMAC");
                return withBytes(data, bytes => run(3, bytes.buffer,
                    record.bytes, undefined, undefined, 0, 0), 4194304);
            }
            async verify(algorithm, key, signature, data) {
                if (this !== subtle) throw new TypeError("Invalid SubtleCrypto receiver");
                admit();
                const record = operationKey(algorithm, key, "verify", "HMAC");
                return withBytes(data, bytes => withBytes(signature,
                    sig => run(4, bytes.buffer, record.bytes,
                        sig.buffer, undefined, 0, 0), 65536), 4194304);
            }
            async encrypt(algorithm, key, data) {
                if (this !== subtle) throw new TypeError("Invalid SubtleCrypto receiver");
                admit();
                const record = operationKey(algorithm, key, "encrypt", "AES-GCM");
                const {iv, aad} = gcmParameters(algorithm);
                try {
                    return withBytes(data, plaintext => run(5, plaintext.buffer,
                        record.bytes, iv.buffer, aad.buffer, 0, 0), 4194288);
                } finally { iv.fill(0); aad.fill(0); }
            }
            async decrypt(algorithm, key, data) {
                if (this !== subtle) throw new TypeError("Invalid SubtleCrypto receiver");
                admit();
                const record = operationKey(algorithm, key, "decrypt", "AES-GCM");
                const {iv, aad} = gcmParameters(algorithm);
                try {
                    return withBytes(data, combined => {
                        if (combined.length < 16)
                            throw new DOMException("Ciphertext is too short", "OperationError");
                        return run(6, combined.buffer, record.bytes,
                            iv.buffer, aad.buffer, 0, 0);
                    }, 4194304);
                } finally { iv.fill(0); aad.fill(0); }
            }
            async deriveBits(algorithm, baseKey, length) {
                if (this !== subtle) throw new TypeError("Invalid SubtleCrypto receiver");
                admit();
                const name = algorithmName(algorithm);
                return derive(algorithm, operationKey(name, baseKey, "deriveBits", name), length, name);
            }
            async deriveKey(algorithm, baseKey, derivedKeyType, extractable, usages) {
                if (this !== subtle) throw new TypeError("Invalid SubtleCrypto receiver");
                admit();
                const name = algorithmName(algorithm);
                const record = operationKey(name, baseKey, "deriveKey", name);
                const target = algorithmName(derivedKeyType);
                if (target !== "AES-GCM" && target !== "HMAC")
                    throw new DOMException("Unsupported derived key", "NotSupportedError");
                if (target === "HMAC") {
                    const hash = algorithmName(derivedKeyType.hash);
                    if (hash !== "SHA-256")
                        throw new DOMException("Unsupported HMAC hash", "NotSupportedError");
                }
                if (derivedKeyType?.length !== 256)
                    throw new DOMException("Only 256-bit derived keys are supported", "OperationError");
                const bits = await derive(algorithm, record, 256, name);
                try { return await subtle.importKey("raw", bits, derivedKeyType, extractable, usages); }
                finally { new Uint8Array(bits).fill(0); }
            }
            async importKey(format, keyData, algorithm, extractable, usages) {
                if (this !== subtle) throw new TypeError("Invalid SubtleCrypto receiver");
                admit();
                if (format !== "raw" && format !== "jwk")
                    throw new DOMException("Unsupported key format", "NotSupportedError");
                const name = algorithmName(algorithm);
                const allowed = name === "HMAC" ? ["sign", "verify"]
                    : name === "AES-GCM" ? ["encrypt", "decrypt"]
                    : name === "PBKDF2" || name === "HKDF" ? ["deriveBits", "deriveKey"] : null;
                if (!allowed) throw new DOMException("Unsupported key algorithm", "NotSupportedError");
                if (!Array.isArray(usages) || !usages.length ||
                    usages.some(x => !allowed.includes(x)))
                    throw new DOMException("Invalid key usages", "SyntaxError");
                const uniqueUsages = [...new Set(usages)];
                if ((name === "PBKDF2" || name === "HKDF") && extractable)
                    throw new DOMException("Derived key material is not extractable", "SyntaxError");
                if (name === "HMAC") {
                    const hash = algorithmName(algorithm.hash);
                    if (hash !== "SHA-256")
                        throw new DOMException("Unsupported HMAC hash", "NotSupportedError");
                }
                const raw = format === "raw" ? keyBytes(keyData, 65536, "DataError")
                    : jwkBytes(keyData, name, uniqueUsages, extractable, allowed);
                try {
                    if (raw.length > 65536 || (name === "AES-GCM" && raw.length !== 32) ||
                        (name === "HMAC" && !raw.length))
                        throw new DOMException("Invalid key length", "DataError");
                    const bytes = secureCopy(raw.buffer);
                    const key = Object.freeze(Object.create(CryptoKey.prototype));
                    keys.set(key, {bytes, type:"secret", extractable:!!extractable,
                        algorithm:Object.freeze(name === "HMAC"
                            ? {name, hash:Object.freeze({name:"SHA-256"}), length:raw.length * 8}
                            : name === "AES-GCM" ? {name, length:256} : {name}),
                        usages:Object.freeze(uniqueUsages)});
                    return key;
                } finally { raw.fill(0); }
            }
            async exportKey(format, key) {
                if (this !== subtle) throw new TypeError("Invalid SubtleCrypto receiver");
                admit();
                const record = keyRecord(key);
                if (!record.extractable)
                    throw new DOMException("Key is not extractable", "InvalidAccessError");
                if (format === "raw") return record.bytes.slice(0);
                if (format === "jwk") {
                    const name = record.algorithm.name;
                    if (name !== "HMAC" && name !== "AES-GCM")
                        throw new DOMException("JWK unsupported for this key", "NotSupportedError");
                    return {kty:"oct", k:encodeKey(new Uint8Array(record.bytes)),
                        alg:name === "HMAC" ? "HS256" : "A256GCM",
                        key_ops:[...record.usages], ext:record.extractable};
                }
                throw new DOMException("Unsupported key format", "NotSupportedError");
            }
        }
        Object.defineProperty(SubtleCrypto.prototype, Symbol.toStringTag,
            {value:"SubtleCrypto"});
        const subtle = Object.freeze(Object.create(SubtleCrypto.prototype));
        Object.freeze(SubtleCrypto.prototype);
        Object.defineProperty(globalThis, "SubtleCrypto", {value:SubtleCrypto});
        Object.defineProperty(methods, "subtle", {value:subtle, enumerable:true});
    }
    const crypto = Object.freeze(methods);
    Object.defineProperty(globalThis, "crypto", {value:crypto});
})
