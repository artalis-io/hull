# Experimental server SubtleCrypto subset

`HL_ENABLE_WEB_SUBTLE_CRYPTO=1` adds `crypto.subtle` and `CryptoKey` to a JavaScript build that also enables `HL_ENABLE_WEB_CRYPTO=1` and `HL_ENABLE_DOM_EXCEPTION=1`. The switch is default-off and separate from Web Server Profile v1. Every operation requires the app's `hull/crypto@1` capability at call time.

This increment uses Hull's existing native SHA, HMAC and AES-GCM backends. It supports:

| Operation | Supported parameters |
|---|---|
| `digest` | SHA-256, SHA-512 |
| `sign`, `verify` | HMAC with SHA-256 |
| `encrypt`, `decrypt` | AES-GCM with a 256-bit key, 96-bit IV and 128-bit tag |
| `deriveBits`, `deriveKey` | PBKDF2 or HKDF with SHA-256; derived AES-GCM or HMAC keys are 256 bits |
| `importKey`, `exportKey` | Raw keys; symmetric HMAC and AES-GCM JWK keys |

`CryptoKey` holds a private native-backed copy of imported key bytes. Export requires `extractable: true`; PBKDF2 and HKDF base keys must be nonextractable. Key usages are checked for each operation. Crypto work runs in Hull's existing worker pool and returns through the owning VM's completion path; workers receive only copied input and key bytes. Cancellation drops the Promise continuation while retaining memory and slot accounting until the worker terminates. Each native primitive is charged to Hull's execution budget before submission; PBKDF2 charges its complete derivation before the first iteration. PBKDF2 accepts positive iterations with at most 1,000,000 total HMAC iterations across all output blocks, and at most 8,192 output bytes. HKDF output is limited to 8,160 bytes. Raw key material, salt, AAD, HKDF info and HMAC verification signatures are capped at 65,536 bytes. A signature of any length other than the SHA-256 MAC's 32 bytes resolves verification to `false` within that cap. Data input and output are capped at 4 MiB, at most two crypto operations may be queued or running per VM, and native-backed keys retain at most 1 MiB per VM. These limits reject requests; they never reduce cryptographic parameters.

The AES-GCM backend used here supports only the listed key, IV and tag sizes. Other Web Crypto algorithms and parameter sizes, `generateKey`, `wrapKey`, `unwrapKey`, RSA, elliptic curves and browser secure-context policy are outside this server subset. This is not a claim of full Web Crypto conformance. Native `hull:crypto` interfaces retain their existing contracts, including the 100,000-iteration floor of its password hashing PBKDF2 function.

`importKey` and `exportKey` perform bounded format checks and copies on the VM thread. All other supported methods dispatch their cryptographic work to the worker pool. Scheduling, cancellation, queue saturation and shutdown behavior require qualification before this separate increment is submitted or enabled in a release.
