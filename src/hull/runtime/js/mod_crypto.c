/*
 * mod_crypto.c - hull:crypto module (SHA, HMAC, PBKDF2, Ed25519, box, etc.)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "mod_buffer.h"
#include "internal.h"            /* hl_js_budget_charge */
#include "hull/cap/crypto.h"
#include "hull/utils/secure_zero.h"
#include "hull/cap/crypto_key.h"
#include "hull/cap/env.h"
#include "hull/limits/core.h"
#include "hull/shared/work_charge.h"   /* hl_work_x509_units (audit 39) */
#include "../../utils/base64.h"
#include "../../utils/hex.h"

#include <stdio.h>

/* Charge work over @p bytes to the instruction budget before doing it
 * (audit 9, parity with Lua's crypto_charge): one call hashes, MACs or
 * encrypts up to the whole heap, and the interrupt handler counted it as one
 * step, so a loop of them was not bounded in time. One unit per 8 bytes, as
 * in Lua. -1 with the uncatchable interrupt pending: the caller frees its
 * arguments and returns JS_EXCEPTION. */
static int js_crypto_charge(JSContext *ctx, size_t bytes)
{
    /* Plus a per-call floor (audit 41): an empty digest, a MAC or a random
     * draw is ~0.5-6 us of argument conversion, setup and result whatever
     * its size, and charged 0 units a loop of them ran 4-18 s per budget. */
    return hl_js_budget_charge(ctx, hl_work_js_crypto_units(bytes));
}

/* Public-key operations cost far more than their bytes (audit 10, the twin
 * of the Lua side's charge): an ed25519 sign / verify / keypair, an x25519
 * or box (each a scalar multiplication), an ECDSA sign / verify ran in one
 * call the interrupt handler counted as one step, and a loop of them held
 * the event loop. Each costs HL_ASYM_OP_UNITS (2^14), charged before the
 * work. RSA grows with the cube of the modulus: (bits/1024)^3 * 2^14,
 * bits rounded up to a multiple of 1024 and capped at 16384 - 8 * 2^14 for
 * a 2048-bit key. */
#define HL_ASYM_OP_UNITS ((uint64_t)1 << 14)

static uint64_t js_rsa_units(size_t bits)
{
    if (bits > 16384) bits = 16384;
    uint64_t k = bits ? ((uint64_t)bits + 1023) / 1024 : 1;
    return k * k * k * HL_ASYM_OP_UNITS;
}

/* The cost of a crypto.sign / crypto.verify under @p alg. The modulus is
 * not known before mbedTLS parses the key, so it is estimated: for sign
 * from the private key PEM, whose DER holds about 4.5 modulus-sized numbers
 * (n, d, p, q and the CRT values) - so bits ~= PEM length * 4/3, an upper
 * estimate. For verify from the signature, which an RSA verify only accepts
 * at the modulus's length, bounded by the public key (audit 11: the
 * signature is the attacker's, so a long one made every verify cost an
 * RSA-16384's): the PEM's base64 holds at most 3/4 of its length in DER
 * bytes, the modulus among them, so the key has at most PEM length * 6
 * bits. A signature longer than HL_CRYPTO_SIGN_MAX (an RSA-8192's, mbedTLS's
 * ceiling) never verifies and is refused before the charge
 * (the sig_too_long test in crypto.verify). */
static int js_asym_is_rsa(HlCryptoAsymAlg alg)
{
    return alg == HL_CRYPTO_ASYM_RS256 || alg == HL_CRYPTO_ASYM_RS384 ||
           alg == HL_CRYPTO_ASYM_RS512 || alg == HL_CRYPTO_ASYM_PS256;
}

static uint64_t js_asym_units(HlCryptoAsymAlg alg, size_t sig_len,
                              size_t pem_len, int signing)
{
    switch (alg) {
    case HL_CRYPTO_ASYM_RS256:
    case HL_CRYPTO_ASYM_RS384:
    case HL_CRYPTO_ASYM_RS512:
    case HL_CRYPTO_ASYM_PS256:
        if (signing)
            return js_rsa_units(pem_len / 3 * 4);
        return js_rsa_units(sig_len * 8 < pem_len * 6 ? sig_len * 8
                                                       : pem_len * 6);
    default:
        return HL_ASYM_OP_UNITS;
    }
}

/* PBKDF2-HMAC-SHA256: each iteration is two SHA-256 compressions (128 bytes
 * of hashing) per 32-byte output block. Charged BEFORE the derivation:
 * verifyPassword takes the count from the stored string (up to
 * HL_PBKDF2_MAX_ITERATIONS, seconds of work), so a run over its budget must
 * not start it. */
static int js_pbkdf2_charge(JSContext *ctx, long iterations, size_t out_len)
{
    size_t blocks = (out_len + 31) / 32;
    return js_crypto_charge(ctx, (size_t)iterations * blocks * 128);
}

/* A message argument: the bytes of any buffer (ArrayBuffer, typed array,
 * MappedBuffer, WasmBuffer), or a string's UTF-8 bytes - a string is text.
 * JS_ToCStringLen alone would turn an ArrayBuffer into the text
 * "[object ArrayBuffer]", and give a byte string's high bytes a different
 * encoding from the same bytes in Lua; bytes go in as a buffer
 * (hull:encoding's bytes.toU8). Released with js_msg_free on every path. */
typedef struct {
    HlBufferView view;
    const char  *str;
    int          needs_free;
} JsMsg;

static int js_msg_get(JSContext *ctx, JSValueConst val, JsMsg *m)
{
    memset(m, 0, sizeof(*m));
    if (!js_get_buffer(ctx, val, &m->view, &m->str, &m->needs_free))
        return 0;
    if (!m->view.data) m->view.data = "";       /* an empty buffer */
    return 1;
}

static void js_msg_free(JSContext *ctx, JsMsg *m)
{
    if (m->needs_free) JS_FreeCString(ctx, m->str);
    m->needs_free = 0;
}

/* Ed25519 sign / verify copy the whole message off the VM heap (TweetNaCl's
 * crypto_sign / crypto_sign_open take sig || msg in one buffer, verify twice
 * over), and a MappedBuffer / WasmBuffer message is not on the heap at all: a
 * 600 MB mapping under a 64 MB heap held 1.27 GB (audit 34). Refused past the
 * heap limit before the copy, as fs.read / res.bytes refuse. Returns 1 with a
 * pending RangeError, 0 when the message fits. */
static int js_msg_over_heap(JSContext *ctx, const JsMsg *m, const char *fn)
{
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (js && js->max_heap_bytes &&
        (uint64_t)m->view.len > (uint64_t)js->max_heap_bytes) {
        JS_ThrowRangeError(ctx, "crypto.%s: a message of %zu bytes is larger "
                           "than the VM heap limit", fn, m->view.len);
        return 1;
    }
    return 0;
}

/* An argument that must be exactly `want` bytes (a key, nonce, signature or
 * tag). Returns 1, or 0 with a pending exception and nothing to free. */
static int js_fixed_arg(JSContext *ctx, JSValueConst v, JsMsg *m, size_t want,
                        const char *fn, const char *what)
{
    if (!js_msg_get(ctx, v, m)) {
        JS_ThrowTypeError(ctx, "crypto.%s: %s must be a buffer", fn, what);
        return 0;
    }
    if (m->view.len != want) {
        js_msg_free(ctx, m);
        JS_ThrowRangeError(ctx, "crypto.%s: %s must be %zu bytes", fn, what, want);
        return 0;
    }
    return 1;
}

/* { publicKey, secretKey } as ArrayBuffers; the stack copy of the secret key
 * is scrubbed whichever way it goes. A buffer that cannot be made fails the
 * call (audit 26: it was stored unchecked, an object missing a key). */
static JSValue js_keypair_object(JSContext *ctx, const uint8_t *pk, size_t pklen,
                                 uint8_t *sk, size_t sklen)
{
    JSValue obj = JS_NewObject(ctx);
    JSValue pkv = JS_IsException(obj) ? JS_EXCEPTION
                                      : JS_NewArrayBufferCopy(ctx, pk, pklen);
    JSValue skv = JS_IsException(pkv) ? JS_EXCEPTION
                                      : JS_NewArrayBufferCopy(ctx, sk, sklen);
    hl_secure_zero(sk, sklen);
    if (JS_IsException(skv)) {
        JS_FreeValue(ctx, pkv);
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    if (JS_DefinePropertyValueStr(ctx, obj, "publicKey", pkv, JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, skv);
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    if (JS_DefinePropertyValueStr(ctx, obj, "secretKey", skv, JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    return obj;
}

typedef int (*JsHmacFn)(const uint8_t *key, size_t key_len,
                        const uint8_t *msg, size_t msg_len, uint8_t *out);

/* An HMAC of argv[0] under key argv[1], as an ArrayBuffer of `outlen` bytes. */
static JSValue js_hmac(JSContext *ctx, int argc, JSValueConst *argv,
                       const char *fn, uint8_t *out, size_t outlen, JsHmacFn mac)
{
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "crypto.%s requires (data, key)", fn);
    JsMsg data, key;
    if (!js_msg_get(ctx, argv[0], &data))
        return JS_ThrowTypeError(ctx, "crypto.%s: data must be a buffer or a string", fn);
    if (!js_msg_get(ctx, argv[1], &key) || key.view.len == 0) {
        js_msg_free(ctx, &data);
        js_msg_free(ctx, &key);
        return JS_ThrowTypeError(ctx, "crypto.%s: key must be a non-empty buffer or string", fn);
    }
    if (js_crypto_charge(ctx, data.view.len + key.view.len)) {
        js_msg_free(ctx, &data);
        js_msg_free(ctx, &key);
        return JS_EXCEPTION;
    }
    int rc = mac(key.view.data, key.view.len, data.view.data, data.view.len, out);
    js_msg_free(ctx, &data);
    js_msg_free(ctx, &key);
    if (rc != 0) {
        hl_secure_zero(out, outlen);
        return JS_ThrowInternalError(ctx, "%s failed", fn);
    }
    JSValue ab = JS_NewArrayBufferCopy(ctx, out, outlen);
    hl_secure_zero(out, outlen);   /* the caller's stack buffer */
    return ab;
}

/* crypto.sha256(data) -> ArrayBuffer (32 bytes). `data` is any buffer, or a
 * string taken as its UTF-8 text. */
static JSValue js_crypto_sha256(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    (void)this_val;
    JsMsg m;
    if (argc < 1 || !js_msg_get(ctx, argv[0], &m))
        return JS_ThrowTypeError(ctx, "crypto.sha256 requires (data)");
    if (js_crypto_charge(ctx, m.view.len)) { js_msg_free(ctx, &m); return JS_EXCEPTION; }
    uint8_t hash[32];
    int rc = hl_cap_crypto_sha256((const char *)m.view.data, m.view.len, hash);
    js_msg_free(ctx, &m);
    if (rc != 0)
        return JS_ThrowInternalError(ctx, "sha256 failed");
    return JS_NewArrayBufferCopy(ctx, hash, sizeof hash);
}

/* crypto.sha1(data) -> ArrayBuffer (20 bytes).
 *
 * LEGACY INTEROP ONLY. SHA-1 is collision-broken; this exists for
 * third-party protocols that hardcode it (HIBP range API, etc.).
 * DO NOT use for new password hashing / MAC / digest needs - use
 * crypto.sha256 / crypto.hmacSha256 / crypto.hashPassword instead. */
static JSValue js_crypto_sha1(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    (void)this_val;
    JsMsg m;
    if (argc < 1 || !js_msg_get(ctx, argv[0], &m))
        return JS_ThrowTypeError(ctx, "crypto.sha1 requires (data)");
    if (js_crypto_charge(ctx, m.view.len)) { js_msg_free(ctx, &m); return JS_EXCEPTION; }
    uint8_t hash[20];
    int rc = hl_cap_crypto_sha1((const char *)m.view.data, m.view.len, hash);
    js_msg_free(ctx, &m);
    if (rc != 0)
        return JS_ThrowInternalError(ctx, "sha1 failed");
    return JS_NewArrayBufferCopy(ctx, hash, sizeof hash);
}

static JSValue js_crypto_random(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "crypto.random requires (n)");

    int32_t n;
    if (JS_ToInt32(ctx, &n, argv[0]))
        return JS_EXCEPTION;

    if (n <= 0 || n > HL_RANDOM_MAX_BYTES)
        return JS_ThrowRangeError(ctx, "random bytes must be 1-%d",
                                  HL_RANDOM_MAX_BYTES);
    if (js_crypto_charge(ctx, (size_t)n)) return JS_EXCEPTION;   /* audit 41 */

    uint8_t *buf = js_malloc(ctx, (size_t)n);
    if (!buf)
        return JS_EXCEPTION;

    if (hl_cap_crypto_random(buf, (size_t)n) != 0) {
        js_free(ctx, buf);
        return JS_ThrowInternalError(ctx, "random failed");
    }

    /* Copy into ArrayBuffer and free temp */
    JSValue ab = JS_NewArrayBufferCopy(ctx, buf, (size_t)n);
    js_free(ctx, buf);
    return ab;
}

/* crypto.randomToken(n [, "hex"]) -> an unguessable token: n random bytes
 * as unpadded base64url (the default; safe in URLs, cookies and file names)
 * or lowercase hex. The one way the stdlib makes ids, nonces, CSRF secrets
 * and session tokens, so none of them hand-roll the encoding. n is 1-1024. */
static JSValue js_crypto_random_token(JSContext *ctx, JSValueConst this_val,
                                       int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "crypto.randomToken requires (n)");
    int32_t n;
    if (JS_ToInt32(ctx, &n, argv[0]))
        return JS_EXCEPTION;
    int hex = 0;
    if (argc > 1 && !JS_IsUndefined(argv[1])) {
        const char *fmt = JS_ToCString(ctx, argv[1]);
        if (!fmt) return JS_EXCEPTION;
        hex = strcmp(fmt, "hex") == 0;
        int ok = hex || strcmp(fmt, "base64url") == 0;
        JS_FreeCString(ctx, fmt);
        if (!ok)
            return JS_ThrowTypeError(ctx,
                "crypto.randomToken: format must be \"base64url\" or \"hex\"");
    }
    if (n <= 0 || n > HL_RANDOM_TOKEN_MAX)
        return JS_ThrowRangeError(ctx, "crypto.randomToken: bytes must be 1-%d",
                                  HL_RANDOM_TOKEN_MAX);
    if (js_crypto_charge(ctx, (size_t)n)) return JS_EXCEPTION;   /* audit 41 */

    uint8_t raw[HL_RANDOM_TOKEN_MAX];
    char out[HL_RANDOM_TOKEN_MAX * 2 + 1];
    if (hl_cap_crypto_random(raw, (size_t)n) != 0)
        return JS_ThrowInternalError(ctx, "random failed");
    int len = hex
        ? (hl_hex_encode(raw, (size_t)n, out, sizeof out) == 0 ? (int)n * 2 : -1)
        : hl_base64_encode(raw, (size_t)n, out, sizeof out, HL_BASE64_URL | HL_BASE64_NOPAD);
    if (len < 0)
        return JS_ThrowInternalError(ctx, "crypto.randomToken: encode failed");
    return JS_NewStringLen(ctx, out, (size_t)len);
}

/* Local 0/-1 wrapper over utils/hex's hl_hex_decode, kept for the
 * many existing callsites in this file. The actual decode lives
 * in utils/hex.c so all of Hull shares one implementation. */
static int hex_decode_compat(const char *hex, size_t hex_len, uint8_t *out, size_t out_len)
{
    if (hex_len != out_len * 2) return -1;
    return hl_hex_decode(hex, hex_len, out, out_len) >= 0 ? 0 : -1;
}


/* crypto.hashPassword(password) -> "pbkdf2:iterations:salt_hex:hash_hex" */
static JSValue js_crypto_hash_password(JSContext *ctx, JSValueConst this_val,
                                        int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "crypto.hashPassword requires (password)");

    size_t pw_len;
    const char *pw = JS_ToCStringLen(ctx, &pw_len, argv[0]);
    if (!pw)
        return JS_EXCEPTION;

    /* Generate 16-byte salt */
    uint8_t salt[16];
    if (hl_cap_crypto_random(salt, sizeof(salt)) != 0) {
        JS_FreeCString(ctx, pw);
        return JS_ThrowInternalError(ctx, "random failed");
    }

    /* PBKDF2-HMAC-SHA256, 32-byte output */
    uint8_t hash[32];
    int iterations = HL_PBKDF2_ITERATIONS;
    /* The password's own pre-hash too, as Lua's hash_password (audit 27). */
    if (js_crypto_charge(ctx, pw_len) ||
        js_pbkdf2_charge(ctx, iterations, sizeof hash)) {
        JS_FreeCString(ctx, pw);
        return JS_EXCEPTION;
    }
    if (hl_cap_crypto_pbkdf2(pw, pw_len, salt, sizeof(salt),
                               iterations, hash, sizeof(hash)) != 0) {
        JS_FreeCString(ctx, pw);
        return JS_ThrowInternalError(ctx, "pbkdf2 failed");
    }
    JS_FreeCString(ctx, pw);

    /* Format: "pbkdf2:100000:salt_hex:hash_hex" */
    char salt_hex[33], hash_hex[65];
    hl_hex_encode(salt, sizeof salt, salt_hex, sizeof salt_hex);
    hl_hex_encode(hash, sizeof hash, hash_hex, sizeof hash_hex);

    char result[128];
    snprintf(result, sizeof(result), "pbkdf2:%d:%s:%s",
             iterations, salt_hex, hash_hex);

    hl_secure_zero(hash, sizeof(hash));
    hl_secure_zero(salt, sizeof(salt));

    return JS_NewString(ctx, result);
}

/* crypto.verifyPassword(password, hash_string) -> boolean */
static JSValue js_crypto_verify_password(JSContext *ctx, JSValueConst this_val,
                                          int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "crypto.verifyPassword requires (password, hash)");

    size_t pw_len;
    const char *pw = JS_ToCStringLen(ctx, &pw_len, argv[0]);
    const char *stored = JS_ToCString(ctx, argv[1]);
    if (!pw || !stored) {
        if (pw) JS_FreeCString(ctx, pw);
        if (stored) JS_FreeCString(ctx, stored);
        return JS_EXCEPTION;
    }

    /* Parse "pbkdf2:iterations:salt_hex:hash_hex" manually (no scansets
     * - Cosmopolitan libc doesn't support sscanf %[...] scansets). */
    if (strncmp(stored, "pbkdf2:", 7) != 0) {
        JS_FreeCString(ctx, pw);
        JS_FreeCString(ctx, stored);
        return JS_FALSE;
    }
    const char *p = stored + 7;

    char *end = NULL;
    long iterations = strtol(p, &end, 10);
    if (!end || *end != ':' || iterations < 100000 ||
        iterations > HL_PBKDF2_MAX_ITERATIONS) {
        JS_FreeCString(ctx, pw);
        JS_FreeCString(ctx, stored);
        return JS_FALSE;
    }
    p = end + 1;

    if (strlen(p) < 32 + 1 + 64 || p[32] != ':') {
        JS_FreeCString(ctx, pw);
        JS_FreeCString(ctx, stored);
        return JS_FALSE;
    }
    char salt_hex[33];
    memcpy(salt_hex, p, 32);
    salt_hex[32] = '\0';
    p += 33;

    if (strlen(p) < 64) {
        JS_FreeCString(ctx, pw);
        JS_FreeCString(ctx, stored);
        return JS_FALSE;
    }
    char hash_hex[65];
    memcpy(hash_hex, p, 64);
    hash_hex[64] = '\0';

    JS_FreeCString(ctx, stored);

    uint8_t salt[16];
    if (hex_decode_compat(salt_hex, 32, salt, sizeof(salt)) != 0) {
        hl_secure_zero(salt, sizeof(salt));
        JS_FreeCString(ctx, pw); return JS_FALSE;
    }

    /* Recompute hash: charged first - the count came from the stored string */
    uint8_t computed[32];
    if (js_crypto_charge(ctx, pw_len) ||   /* the pre-hash (audit 27) */
        js_pbkdf2_charge(ctx, iterations, sizeof computed)) {
        hl_secure_zero(salt, sizeof(salt));
        JS_FreeCString(ctx, pw);
        return JS_EXCEPTION;
    }
    if (hl_cap_crypto_pbkdf2(pw, pw_len, salt, sizeof(salt),
                               (int)iterations, computed, sizeof(computed)) != 0) {
        hl_secure_zero(computed, sizeof(computed));
        hl_secure_zero(salt, sizeof(salt));
        JS_FreeCString(ctx, pw);
        return JS_FALSE;
    }
    JS_FreeCString(ctx, pw);

    uint8_t stored_hash[32];
    if (hex_decode_compat(hash_hex, 64, stored_hash, sizeof(stored_hash)) != 0) {
        hl_secure_zero(computed, sizeof(computed));
        hl_secure_zero(stored_hash, sizeof(stored_hash));
        hl_secure_zero(salt, sizeof(salt));
        return JS_FALSE;
    }

    /* Constant-time comparison */
    volatile uint8_t diff = 0;
    for (int i = 0; i < 32; i++)
        diff |= computed[i] ^ stored_hash[i];

    hl_secure_zero(computed, sizeof(computed));
    hl_secure_zero(stored_hash, sizeof(stored_hash));
    hl_secure_zero(salt, sizeof(salt));

    return diff == 0 ? JS_TRUE : JS_FALSE;
}


/* ── Ed25519 bindings ──────────────────────────────────────────────── */

/* crypto.ed25519Keypair() -> { publicKey: ArrayBuffer(32), secretKey: ArrayBuffer(64) } */
static JSValue js_crypto_ed25519_keypair(JSContext *ctx, JSValueConst this_val,
                                          int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    uint8_t pk[32], sk[64];
    if (hl_js_budget_charge(ctx, HL_ASYM_OP_UNITS))   /* audit 10 */
        return JS_EXCEPTION;
    if (hl_cap_crypto_ed25519_keypair(pk, sk) != 0)
        return JS_ThrowInternalError(ctx, "ed25519 keypair generation failed");
    return js_keypair_object(ctx, pk, sizeof pk, sk, sizeof sk);
}

/* crypto.ed25519Sign(data, secretKey) -> ArrayBuffer (64-byte signature) */
static JSValue js_crypto_ed25519_sign(JSContext *ctx, JSValueConst this_val,
                                       int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "crypto.ed25519Sign requires (data, secretKey)");
    JsMsg data, sk;
    if (!js_msg_get(ctx, argv[0], &data))
        return JS_ThrowTypeError(ctx, "crypto.ed25519Sign: data must be a buffer or a string");
    if (!js_fixed_arg(ctx, argv[1], &sk, 64, "ed25519Sign", "secret key")) {
        js_msg_free(ctx, &data);
        return JS_EXCEPTION;
    }
    if (js_msg_over_heap(ctx, &data, "ed25519Sign") ||   /* audit 34 */
        js_crypto_charge(ctx, data.view.len) ||
        hl_js_budget_charge(ctx, HL_ASYM_OP_UNITS)) {   /* audit 10 */
        js_msg_free(ctx, &data);
        js_msg_free(ctx, &sk);
        return JS_EXCEPTION;
    }
    uint8_t sig[64];
    int rc = hl_cap_crypto_ed25519_sign(data.view.data, data.view.len,
                                        sk.view.data, sig);
    js_msg_free(ctx, &data);
    js_msg_free(ctx, &sk);
    if (rc != 0)
        return JS_ThrowInternalError(ctx, "ed25519 sign failed");
    return JS_NewArrayBufferCopy(ctx, sig, sizeof sig);
}

/* crypto.ed25519Verify(data, signature, publicKey) -> boolean */
static JSValue js_crypto_ed25519_verify(JSContext *ctx, JSValueConst this_val,
                                         int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 3)
        return JS_ThrowTypeError(ctx, "crypto.ed25519Verify requires (data, signature, publicKey)");
    JsMsg data, sig, pk;
    if (!js_msg_get(ctx, argv[0], &data))
        return JS_ThrowTypeError(ctx, "crypto.ed25519Verify: data must be a buffer or a string");
    if (!js_fixed_arg(ctx, argv[1], &sig, 64, "ed25519Verify", "signature")) {
        js_msg_free(ctx, &data);
        return JS_EXCEPTION;
    }
    if (!js_fixed_arg(ctx, argv[2], &pk, 32, "ed25519Verify", "public key")) {
        js_msg_free(ctx, &data);
        js_msg_free(ctx, &sig);
        return JS_EXCEPTION;
    }
    if (js_msg_over_heap(ctx, &data, "ed25519Verify") ||   /* audit 34 */
        js_crypto_charge(ctx, data.view.len) ||
        hl_js_budget_charge(ctx, HL_ASYM_OP_UNITS)) {   /* audit 10 */
        js_msg_free(ctx, &data);
        js_msg_free(ctx, &sig);
        js_msg_free(ctx, &pk);
        return JS_EXCEPTION;
    }
    int rc = hl_cap_crypto_ed25519_verify(data.view.data, data.view.len,
                                          sig.view.data, pk.view.data);
    js_msg_free(ctx, &data);
    js_msg_free(ctx, &sig);
    js_msg_free(ctx, &pk);
    return JS_NewBool(ctx, rc == 0);
}

/* crypto.verify(alg, pubkeyPem, data, sig) -> boolean
 *
 *  alg        - "RS256" / "RS384" / "RS512" / "PS256" / "ES256" / "ES384"
 *  pubkeyPem  - PEM-encoded SubjectPublicKeyInfo (string).
 *  data       - message bytes (string).
 *  sig        - raw signature bytes (string). ECDSA must be JOSE
 *               r||s, NOT DER.
 *
 *  Returns true on a valid signature, false otherwise. Throws on
 *  programming errors (unknown alg) so callers can't silently get
 *  false on misuse. Mirrors Lua's crypto.verify exactly.
 */

/* crypto.sign(alg, privatePem, data) -> ArrayBuffer
 *
 *  The inverse of crypto.verify: same algorithms, same signature encodings
 *  (RSA modulus-length, ECDSA raw r||s). privatePem is an unencrypted PEM
 *  private key of the family and curve `alg` names; anything else throws. */
static JSValue js_crypto_sign(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 3)
        return JS_ThrowTypeError(ctx, "crypto.sign requires (alg, privatePem, data)");
    size_t alg_len = 0, pk_len = 0;
    const char *alg_str = JS_ToCStringLen(ctx, &alg_len, argv[0]);
    if (!alg_str) return JS_EXCEPTION;
    HlCryptoAsymAlg alg = hl_crypto_asym_alg_from_string(alg_str, alg_len);
    JS_FreeCString(ctx, alg_str);
    if (alg == HL_CRYPTO_ASYM_NONE)
        return JS_ThrowTypeError(ctx, "crypto.sign: unsupported alg (use one of "
                                 "RS256/RS384/RS512/PS256/ES256/ES384)");
    const char *pk = JS_ToCStringLen(ctx, &pk_len, argv[1]);
    if (!pk) return JS_EXCEPTION;
    JsMsg data;
    if (!js_msg_get(ctx, argv[2], &data)) {
        JS_FreeCString(ctx, pk);
        return JS_ThrowTypeError(ctx, "crypto.sign: data must be a buffer or a string");
    }

    if (js_crypto_charge(ctx, data.view.len) ||
        hl_js_budget_charge(ctx, js_asym_units(alg, 0, pk_len, 1))) {
        JS_FreeCString(ctx, pk);
        js_msg_free(ctx, &data);
        return JS_EXCEPTION;
    }
    uint8_t sig[HL_CRYPTO_SIGN_MAX];
    size_t sig_len = 0;
    int rc = hl_cap_crypto_asym_sign_default(pk, pk_len, alg,
                                             data.view.data, data.view.len,
                                             sig, sizeof sig, &sig_len);
    JS_FreeCString(ctx, pk);
    js_msg_free(ctx, &data);
    if (rc == -2)
        return JS_ThrowInternalError(ctx, "crypto.sign: signing is not available in this build");
    if (rc != 0)
        return JS_ThrowTypeError(ctx, "crypto.sign: the key cannot sign under %s (malformed, "
                                 "encrypted, a public key, or the wrong key type)",
                                 hl_crypto_asym_alg_to_string(alg));
    return JS_NewArrayBufferCopy(ctx, sig, sig_len);
}

/* crypto.rsaPrivatePem(n, e, d, p, q) -> string
 *
 *  An RSA private key PEM from its components (big-endian bytes, as buffers).
 *  The CRT values are derived and the key checked; inconsistent components
 *  throw. The result is secret. */
static JSValue js_crypto_rsa_private_pem(JSContext *ctx, JSValueConst this_val,
                                         int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 5)
        return JS_ThrowTypeError(ctx, "crypto.rsaPrivatePem requires (n, e, d, p, q)");
    JsMsg m[5];
    int got = 0;
    for (; got < 5; got++) {
        if (!js_msg_get(ctx, argv[got], &m[got])) break;
    }
    if (got < 5) {
        for (int i = 0; i < got; i++) js_msg_free(ctx, &m[i]);
        return JS_ThrowTypeError(ctx, "crypto.rsaPrivatePem: components must be buffers");
    }
    HlCryptoRsaParts parts = {
        (const uint8_t *)m[0].view.data, m[0].view.len,
        (const uint8_t *)m[1].view.data, m[1].view.len,
        (const uint8_t *)m[2].view.data, m[2].view.len,
        (const uint8_t *)m[3].view.data, m[3].view.len,
        (const uint8_t *)m[4].view.data, m[4].view.len,
    };
    /* The key is completed and checked (a private-key operation): charged
     * by its modulus (audit 10). */
    if (hl_js_budget_charge(ctx, js_rsa_units(m[0].view.len * 8))) {
        for (int i = 0; i < 5; i++) js_msg_free(ctx, &m[i]);
        return JS_EXCEPTION;
    }
    char pem[HL_CRYPTO_RSA_PEM_MAX];
    size_t pem_len = 0;
    int rc = hl_cap_crypto_rsa_private_pem(&parts, pem, sizeof pem, &pem_len);
    for (int i = 0; i < 5; i++) js_msg_free(ctx, &m[i]);
    if (rc == -2)
        return JS_ThrowInternalError(ctx, "crypto.rsaPrivatePem: not available in this build "
                                     "(or an empty component)");
    if (rc != 0)
        return JS_ThrowTypeError(ctx, "crypto.rsaPrivatePem: the components do not form "
                                 "a valid RSA key");
    JSValue out = JS_NewStringLen(ctx, pem, pem_len);
    hl_secure_zero(pem, pem_len);
    return out;
}

static JSValue js_crypto_verify(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 4)
        return JS_ThrowTypeError(ctx,
            "crypto.verify requires (alg, pubkeyPem, data, sig)");

    /* alg + pubkey are always ASCII (alg short, PEM base64 body) so
     * the string path is fine. data + sig are arbitrary bytes and
     * must go through js_get_buffer to stay binary-safe: a JS string
     * with high bytes round-trips through JS_ToCStringLen as UTF-8
     * and ends up longer than its source, which corrupts RSA / ECDSA
     * signatures. ArrayBuffer / WasmBuffer / MappedBuffer all reach
     * verify() with the original bytes intact. */
    size_t alg_len = 0, pk_len = 0;
    const char *alg_str = JS_ToCStringLen(ctx, &alg_len, argv[0]);
    if (!alg_str) return JS_EXCEPTION;
    const char *pk = JS_ToCStringLen(ctx, &pk_len, argv[1]);
    if (!pk) { JS_FreeCString(ctx, alg_str); return JS_EXCEPTION; }

    HlBufferView data_view = {0}, sig_view = {0};
    const char *data_str = NULL, *sig_str = NULL;
    int data_needs_free = 0, sig_needs_free = 0;

    if (!js_get_buffer(ctx, argv[2], &data_view, &data_str, &data_needs_free)) {
        JS_FreeCString(ctx, alg_str);
        JS_FreeCString(ctx, pk);
        return JS_ThrowTypeError(ctx,
            "crypto.verify: data must be ArrayBuffer or string");
    }
    if (!js_get_buffer(ctx, argv[3], &sig_view, &sig_str, &sig_needs_free)) {
        JS_FreeCString(ctx, alg_str);
        JS_FreeCString(ctx, pk);
        if (data_needs_free) JS_FreeCString(ctx, data_str);
        return JS_ThrowTypeError(ctx,
            "crypto.verify: sig must be ArrayBuffer or string");
    }

    HlCryptoAsymAlg alg = hl_crypto_asym_alg_from_string(alg_str, alg_len);
    JSValue out;
    /* audit 11: an RSA signature longer than any key mbedTLS takes cannot
     * verify; false without the charge it would size */
    int sig_too_long = js_asym_is_rsa(alg) && sig_view.len > HL_CRYPTO_SIGN_MAX;
    if (js_crypto_charge(ctx, data_view.len) ||
        (alg != HL_CRYPTO_ASYM_NONE && !sig_too_long &&
         hl_js_budget_charge(ctx, js_asym_units(alg, sig_view.len, pk_len, 0)))) {
        out = JS_EXCEPTION;
    } else if (sig_too_long) {
        out = JS_FALSE;
    } else if (alg == HL_CRYPTO_ASYM_NONE) {
        out = JS_ThrowTypeError(ctx,
            "crypto.verify: unsupported alg '%.*s' (use one of "
            "RS256/RS384/RS512/PS256/ES256/ES384; HS256 is "
            "crypto.hmacSha256Verify; 'none' is rejected)",
            (int)alg_len, alg_str);
    } else {
        int rc = hl_cap_crypto_asym_verify_default(pk, pk_len, alg,
                                             data_view.data, data_view.len,
                                             sig_view.data,  sig_view.len);
        /* Collapse all failure modes to `false`. The cap layer's
         * -1 vs -2 distinction is for audit-mode logging, not for
         * callers (avoids leaking an oracle). */
        out = rc == 0 ? JS_TRUE : JS_FALSE;
    }
    JS_FreeCString(ctx, alg_str);
    JS_FreeCString(ctx, pk);
    if (data_needs_free) JS_FreeCString(ctx, data_str);
    if (sig_needs_free)  JS_FreeCString(ctx, sig_str);
    return out;
}

/* crypto.x509PubkeyPem(der) -> pemString or null
 *
 *  Bridge from a base64-decoded X.509 certificate (DER) to the PEM-
 *  encoded SubjectPublicKeyInfo that crypto.verify consumes. Lets
 *  OIDC apps consume JWKS `x5c` entries directly. der must be an
 *  ArrayBuffer / Uint8Array (binary-safe); a JS string would
 *  UTF-8-inflate the cert bytes through JS_ToCStringLen.
 */
static JSValue js_crypto_x509_pubkey_pem(JSContext *ctx,
                                          JSValueConst this_val,
                                          int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(ctx,
            "crypto.x509PubkeyPem requires (der)");

    HlBufferView view = {0};
    const char *str = NULL;
    int needs_free = 0;
    if (!js_get_buffer(ctx, argv[0], &view, &str, &needs_free))
        return JS_ThrowTypeError(ctx,
            "crypto.x509PubkeyPem: der must be ArrayBuffer or string");
    /* Charged before the parse (audit 39; see the Lua twin). */
    if (hl_js_budget_charge(ctx, hl_work_x509_units(view.len))) {
        if (needs_free) JS_FreeCString(ctx, str);
        return JS_EXCEPTION;
    }

    char pem[4096];
    size_t pem_len = 0;
    int rc = hl_cap_crypto_x509_pubkey_pem(view.data, view.len,
                                            pem, sizeof(pem), &pem_len);
    if (needs_free) JS_FreeCString(ctx, str);

    if (rc != 0) return JS_NULL;
    return JS_NewStringLen(ctx, pem, pem_len);
}

/* ── SHA-512 ──────────────────────────────────────────────────────── */

/* crypto.sha512(data) -> ArrayBuffer (64 bytes) */
static JSValue js_crypto_sha512(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    (void)this_val;
    JsMsg m;
    if (argc < 1 || !js_msg_get(ctx, argv[0], &m))
        return JS_ThrowTypeError(ctx, "crypto.sha512 requires (data)");
    if (js_crypto_charge(ctx, m.view.len)) { js_msg_free(ctx, &m); return JS_EXCEPTION; }
    uint8_t hash[64];
    int rc = hl_cap_crypto_sha512((const char *)m.view.data, m.view.len, hash);
    js_msg_free(ctx, &m);
    if (rc != 0)
        return JS_ThrowInternalError(ctx, "sha512 failed");
    return JS_NewArrayBufferCopy(ctx, hash, sizeof hash);
}

/* ── HMAC-SHA512/256 auth ─────────────────────────────────────────── */

/* crypto.auth(msg, key) -> ArrayBuffer (32-byte tag; HMAC-SHA512/256, 32-byte key) */
static JSValue js_crypto_auth(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "crypto.auth requires (msg, key)");
    JsMsg msg, key;
    if (!js_msg_get(ctx, argv[0], &msg))
        return JS_ThrowTypeError(ctx, "crypto.auth: msg must be a buffer or a string");
    if (!js_fixed_arg(ctx, argv[1], &key, 32, "auth", "key")) {
        js_msg_free(ctx, &msg);
        return JS_EXCEPTION;
    }
    if (js_crypto_charge(ctx, msg.view.len)) {
        js_msg_free(ctx, &msg);
        js_msg_free(ctx, &key);
        return JS_EXCEPTION;
    }
    uint8_t tag[32];
    int rc = hl_cap_crypto_auth((const char *)msg.view.data, msg.view.len,
                                key.view.data, tag);
    js_msg_free(ctx, &msg);
    js_msg_free(ctx, &key);
    if (rc != 0)
        return JS_ThrowInternalError(ctx, "auth failed");
    return JS_NewArrayBufferCopy(ctx, tag, sizeof tag);
}

/* crypto.authVerify(tag, msg, key) -> boolean */
static JSValue js_crypto_auth_verify(JSContext *ctx, JSValueConst this_val,
                                      int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 3)
        return JS_ThrowTypeError(ctx, "crypto.authVerify requires (tag, msg, key)");
    JsMsg tag, msg, key;
    if (!js_fixed_arg(ctx, argv[0], &tag, 32, "authVerify", "tag"))
        return JS_EXCEPTION;
    if (!js_msg_get(ctx, argv[1], &msg)) {
        js_msg_free(ctx, &tag);
        return JS_ThrowTypeError(ctx, "crypto.authVerify: msg must be a buffer or a string");
    }
    if (!js_fixed_arg(ctx, argv[2], &key, 32, "authVerify", "key")) {
        js_msg_free(ctx, &tag);
        js_msg_free(ctx, &msg);
        return JS_EXCEPTION;
    }
    if (js_crypto_charge(ctx, msg.view.len)) {
        js_msg_free(ctx, &tag);
        js_msg_free(ctx, &msg);
        js_msg_free(ctx, &key);
        return JS_EXCEPTION;
    }
    int rc = hl_cap_crypto_auth_verify(tag.view.data, (const char *)msg.view.data,
                                       msg.view.len, key.view.data);
    js_msg_free(ctx, &tag);
    js_msg_free(ctx, &msg);
    js_msg_free(ctx, &key);
    return JS_NewBool(ctx, rc == 0);
}

/* ── Secretbox ────────────────────────────────────────────────────── */

/* crypto.secretbox(msg, nonce, key) -> ArrayBuffer (msg + 16-byte tag);
 * nonce 24 bytes, key 32 bytes */
static JSValue js_crypto_secretbox(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 3)
        return JS_ThrowTypeError(ctx, "crypto.secretbox requires (msg, nonce, key)");
    JsMsg msg, nonce, key;
    if (!js_msg_get(ctx, argv[0], &msg))
        return JS_ThrowTypeError(ctx, "crypto.secretbox: msg must be a buffer or a string");
    if (!js_fixed_arg(ctx, argv[1], &nonce, 24, "secretbox", "nonce")) {
        js_msg_free(ctx, &msg);
        return JS_EXCEPTION;
    }
    if (!js_fixed_arg(ctx, argv[2], &key, 32, "secretbox", "key")) {
        js_msg_free(ctx, &msg);
        js_msg_free(ctx, &nonce);
        return JS_EXCEPTION;
    }
    JSValue ret;
    if (js_crypto_charge(ctx, msg.view.len)) {
        ret = JS_EXCEPTION;
    } else if (msg.view.len > SIZE_MAX - HL_SECRETBOX_MACBYTES) {
        ret = JS_ThrowRangeError(ctx, "crypto.secretbox: message too large");
    } else {
        size_t ct_len = msg.view.len + HL_SECRETBOX_MACBYTES;
        uint8_t *ct = js_malloc(ctx, ct_len);
        if (!ct) {
            ret = JS_EXCEPTION;
        } else if (hl_cap_crypto_secretbox(ct, (const char *)msg.view.data, msg.view.len,
                                           nonce.view.data, key.view.data) != 0) {
            js_free(ctx, ct);
            ret = JS_ThrowInternalError(ctx, "secretbox failed");
        } else {
            ret = JS_NewArrayBufferCopy(ctx, ct, ct_len);
            js_free(ctx, ct);
        }
    }
    js_msg_free(ctx, &msg);
    js_msg_free(ctx, &nonce);
    js_msg_free(ctx, &key);
    return ret;
}

/* crypto.secretboxOpen(ciphertext, nonce, key) -> ArrayBuffer | null */
static JSValue js_crypto_secretbox_open(JSContext *ctx, JSValueConst this_val,
                                         int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 3)
        return JS_ThrowTypeError(ctx, "crypto.secretboxOpen requires (ciphertext, nonce, key)");
    JsMsg ct, nonce, key;
    if (!js_msg_get(ctx, argv[0], &ct))
        return JS_ThrowTypeError(ctx, "crypto.secretboxOpen: ciphertext must be a buffer");
    if (!js_fixed_arg(ctx, argv[1], &nonce, 24, "secretboxOpen", "nonce")) {
        js_msg_free(ctx, &ct);
        return JS_EXCEPTION;
    }
    if (!js_fixed_arg(ctx, argv[2], &key, 32, "secretboxOpen", "key")) {
        js_msg_free(ctx, &ct);
        js_msg_free(ctx, &nonce);
        return JS_EXCEPTION;
    }
    JSValue ret = JS_NULL;
    if (js_crypto_charge(ctx, ct.view.len)) {
        ret = JS_EXCEPTION;
    } else if (ct.view.len >= HL_SECRETBOX_MACBYTES) {
        size_t msg_len = ct.view.len - HL_SECRETBOX_MACBYTES;
        uint8_t *msg = js_malloc(ctx, msg_len + 1);
        if (!msg) {
            ret = JS_EXCEPTION;
        } else {
            if (hl_cap_crypto_secretbox_open(msg, ct.view.data, ct.view.len,
                                             nonce.view.data, key.view.data) == 0)
                ret = JS_NewArrayBufferCopy(ctx, msg, msg_len);
            hl_secure_zero(msg, msg_len);   /* decrypted plaintext */
            js_free(ctx, msg);
        }
    }
    js_msg_free(ctx, &ct);
    js_msg_free(ctx, &nonce);
    js_msg_free(ctx, &key);
    return ret;
}

/* ── Box (public-key encryption) ──────────────────────────────────── */

/* crypto.box(msg, nonce, publicKey, secretKey) -> ArrayBuffer;
 * nonce 24 bytes, keys 32 bytes */
static JSValue js_crypto_box(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 4)
        return JS_ThrowTypeError(ctx, "crypto.box requires (msg, nonce, publicKey, secretKey)");
    JsMsg msg, nonce, pk, sk;
    if (!js_msg_get(ctx, argv[0], &msg))
        return JS_ThrowTypeError(ctx, "crypto.box: msg must be a buffer or a string");
    if (!js_fixed_arg(ctx, argv[1], &nonce, 24, "box", "nonce")) {
        js_msg_free(ctx, &msg);
        return JS_EXCEPTION;
    }
    if (!js_fixed_arg(ctx, argv[2], &pk, 32, "box", "public key")) {
        js_msg_free(ctx, &msg); js_msg_free(ctx, &nonce);
        return JS_EXCEPTION;
    }
    if (!js_fixed_arg(ctx, argv[3], &sk, 32, "box", "secret key")) {
        js_msg_free(ctx, &msg); js_msg_free(ctx, &nonce); js_msg_free(ctx, &pk);
        return JS_EXCEPTION;
    }
    JSValue ret;
    if (js_crypto_charge(ctx, msg.view.len) ||
        hl_js_budget_charge(ctx, HL_ASYM_OP_UNITS)) {   /* audit 10 */
        ret = JS_EXCEPTION;
    } else if (msg.view.len > SIZE_MAX - HL_BOX_MACBYTES) {
        ret = JS_ThrowRangeError(ctx, "crypto.box: message too large");
    } else {
        size_t ct_len = msg.view.len + HL_BOX_MACBYTES;
        uint8_t *ct = js_malloc(ctx, ct_len);
        if (!ct) {
            ret = JS_EXCEPTION;
        } else if (hl_cap_crypto_box(ct, (const char *)msg.view.data, msg.view.len,
                                     nonce.view.data, pk.view.data, sk.view.data) != 0) {
            js_free(ctx, ct);
            ret = JS_ThrowInternalError(ctx, "box failed");
        } else {
            ret = JS_NewArrayBufferCopy(ctx, ct, ct_len);
            js_free(ctx, ct);
        }
    }
    js_msg_free(ctx, &msg); js_msg_free(ctx, &nonce);
    js_msg_free(ctx, &pk); js_msg_free(ctx, &sk);
    return ret;
}

/* crypto.boxOpen(ciphertext, nonce, publicKey, secretKey) -> ArrayBuffer | null */
static JSValue js_crypto_box_open(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 4)
        return JS_ThrowTypeError(ctx, "crypto.boxOpen requires (ciphertext, nonce, publicKey, secretKey)");
    JsMsg ct, nonce, pk, sk;
    if (!js_msg_get(ctx, argv[0], &ct))
        return JS_ThrowTypeError(ctx, "crypto.boxOpen: ciphertext must be a buffer");
    if (!js_fixed_arg(ctx, argv[1], &nonce, 24, "boxOpen", "nonce")) {
        js_msg_free(ctx, &ct);
        return JS_EXCEPTION;
    }
    if (!js_fixed_arg(ctx, argv[2], &pk, 32, "boxOpen", "public key")) {
        js_msg_free(ctx, &ct); js_msg_free(ctx, &nonce);
        return JS_EXCEPTION;
    }
    if (!js_fixed_arg(ctx, argv[3], &sk, 32, "boxOpen", "secret key")) {
        js_msg_free(ctx, &ct); js_msg_free(ctx, &nonce); js_msg_free(ctx, &pk);
        return JS_EXCEPTION;
    }
    JSValue ret = JS_NULL;
    if (js_crypto_charge(ctx, ct.view.len) ||
        hl_js_budget_charge(ctx, HL_ASYM_OP_UNITS)) {   /* audit 10 */
        ret = JS_EXCEPTION;
    } else if (ct.view.len >= HL_BOX_MACBYTES) {
        size_t msg_len = ct.view.len - HL_BOX_MACBYTES;
        uint8_t *msg = js_malloc(ctx, msg_len + 1);
        if (!msg) {
            ret = JS_EXCEPTION;
        } else {
            if (hl_cap_crypto_box_open(msg, ct.view.data, ct.view.len, nonce.view.data,
                                       pk.view.data, sk.view.data) == 0)
                ret = JS_NewArrayBufferCopy(ctx, msg, msg_len);
            hl_secure_zero(msg, msg_len);   /* decrypted plaintext */
            js_free(ctx, msg);
        }
    }
    js_msg_free(ctx, &ct); js_msg_free(ctx, &nonce);
    js_msg_free(ctx, &pk); js_msg_free(ctx, &sk);
    return ret;
}

/* crypto.boxKeypair() -> { publicKey: ArrayBuffer(32), secretKey: ArrayBuffer(32) } */
static JSValue js_crypto_box_keypair(JSContext *ctx, JSValueConst this_val,
                                      int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    uint8_t pk[32], sk[32];
    if (hl_js_budget_charge(ctx, HL_ASYM_OP_UNITS))   /* audit 10 */
        return JS_EXCEPTION;
    if (hl_cap_crypto_box_keypair(pk, sk) != 0)
        return JS_ThrowInternalError(ctx, "box keypair generation failed");
    return js_keypair_object(ctx, pk, sizeof pk, sk, sizeof sk);
}

/* crypto.x25519Keypair() -> { publicKey: ArrayBuffer(32), secretKey: ArrayBuffer(32) } */
static JSValue js_crypto_x25519_keypair(JSContext *ctx, JSValueConst this_val,
                                         int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    uint8_t pk[32], sk[32];
    if (hl_js_budget_charge(ctx, HL_ASYM_OP_UNITS))   /* audit 10 */
        return JS_EXCEPTION;
    if (hl_cap_crypto_x25519_keypair(pk, sk) != 0)
        return JS_ThrowInternalError(ctx, "x25519 keypair generation failed");
    return js_keypair_object(ctx, pk, sizeof pk, sk, sizeof sk);
}

/* crypto.x25519(secretKey, publicKey) -> ArrayBuffer (32-byte shared secret),
 * or null when the peer sent a low-order point (a protocol event to handle,
 * not a programming error). */
static JSValue js_crypto_x25519(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "crypto.x25519 requires (secretKey, publicKey)");
    JsMsg sk, pk;
    if (!js_fixed_arg(ctx, argv[0], &sk, 32, "x25519", "secret key"))
        return JS_EXCEPTION;
    if (!js_fixed_arg(ctx, argv[1], &pk, 32, "x25519", "public key")) {
        js_msg_free(ctx, &sk);
        return JS_EXCEPTION;
    }
    if (hl_js_budget_charge(ctx, HL_ASYM_OP_UNITS)) {   /* audit 10 */
        js_msg_free(ctx, &sk);
        js_msg_free(ctx, &pk);
        return JS_EXCEPTION;
    }
    uint8_t shared[32];
    int rc = hl_cap_crypto_x25519(shared, sk.view.data, pk.view.data);
    js_msg_free(ctx, &sk);
    js_msg_free(ctx, &pk);
    if (rc == -2)
        return JS_NULL;
    if (rc != 0)
        return JS_ThrowInternalError(ctx, "x25519 failed");
    JSValue ret = JS_NewArrayBufferCopy(ctx, shared, sizeof shared);
    hl_secure_zero(shared, sizeof shared);
    return ret;
}

/* crypto.hmacSha256(data, key) -> ArrayBuffer (32 bytes); the key is any
 * non-empty buffer or string */
static JSValue js_crypto_hmac_sha256(JSContext *ctx, JSValueConst this_val,
                                      int argc, JSValueConst *argv)
{
    (void)this_val;
    uint8_t out[32];
    return js_hmac(ctx, argc, argv, "hmacSha256", out, sizeof out,
                   hl_cap_crypto_hmac_sha256);
}

/* crypto.hmacSha1(data, key) -> ArrayBuffer (20 bytes). HOTP/TOTP only. */
static JSValue js_crypto_hmac_sha1(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv)
{
    (void)this_val;
    uint8_t out[20];
    return js_hmac(ctx, argc, argv, "hmacSha1", out, sizeof out,
                   hl_cap_crypto_hmac_sha1);
}

/* crypto.hmacSha256Verify(data, key, expected) -> boolean; `expected` is the
 * 32-byte MAC, compared in constant time */
static JSValue js_crypto_hmac_sha256_verify(JSContext *ctx, JSValueConst this_val,
                                             int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 3)
        return JS_ThrowTypeError(ctx, "crypto.hmacSha256Verify requires (data, key, expected)");
    JsMsg data, key, exp;
    if (!js_msg_get(ctx, argv[0], &data))
        return JS_ThrowTypeError(ctx, "crypto.hmacSha256Verify: data must be a buffer or a string");
    if (!js_msg_get(ctx, argv[1], &key) || key.view.len == 0) {
        js_msg_free(ctx, &data);
        js_msg_free(ctx, &key);
        return JS_ThrowTypeError(ctx, "crypto.hmacSha256Verify: key must be a non-empty buffer or string");
    }
    if (!js_msg_get(ctx, argv[2], &exp)) {
        js_msg_free(ctx, &data);
        js_msg_free(ctx, &key);
        return JS_ThrowTypeError(ctx, "crypto.hmacSha256Verify: expected must be a buffer");
    }
    if (js_crypto_charge(ctx, data.view.len + key.view.len)) {
        js_msg_free(ctx, &data);
        js_msg_free(ctx, &key);
        js_msg_free(ctx, &exp);
        return JS_EXCEPTION;
    }
    int ok = exp.view.len == 32
        && hl_cap_crypto_hmac_sha256_verify(key.view.data, key.view.len,
                                            data.view.data, data.view.len,
                                            exp.view.data) == 0;
    js_msg_free(ctx, &data);
    js_msg_free(ctx, &key);
    js_msg_free(ctx, &exp);
    return JS_NewBool(ctx, ok);
}

/* crypto.constantTimeEq(a, b) -> boolean
 *
 * Constant-time equality of two strings, compared in C so the timing is not
 * subject to interpreter variance. Length is NOT secret (callers compare
 * fixed-size digests/MACs), so a length mismatch returns false immediately;
 * equal-length inputs compare with no early exit. Used by jwt/csrf. */
static JSValue js_crypto_constant_time_eq(JSContext *ctx, JSValueConst this_val,
                                          int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "crypto.constantTimeEq requires (a, b)");
    JsMsg m_a, m_b;
    if (!js_msg_get(ctx, argv[0], &m_a))
        return JS_ThrowTypeError(ctx, "crypto.constantTimeEq: argument 1 must be a buffer or a string");
    if (!js_msg_get(ctx, argv[1], &m_b)) {
        js_msg_free(ctx, &m_a);
        return JS_ThrowTypeError(ctx, "crypto.constantTimeEq: argument 2 must be a buffer or a string");
    }
    if (js_crypto_charge(ctx, m_a.view.len)) {
        js_msg_free(ctx, &m_a);
        js_msg_free(ctx, &m_b);
        return JS_EXCEPTION;
    }
    const char *a = (const char *)m_a.view.data;
    size_t alen = m_a.view.len;
    const char *b = (const char *)m_b.view.data;
    size_t blen = m_b.view.len;
    int eq;
    if (alen != blen) {
        eq = 0;
    } else {
        unsigned diff = 0;
        for (size_t i = 0; i < alen; i++)
            diff |= (unsigned)((unsigned char)a[i] ^ (unsigned char)b[i]);
        eq = (diff == 0);
    }
    js_msg_free(ctx, &m_a);
    js_msg_free(ctx, &m_b);
    return JS_NewBool(ctx, eq);
}

/* ── Incremental SHA-256 hasher class ───────────────────────────────
 *
 *   const h = crypto.createSha256();
 *   h.update(chunk);     // accepts ArrayBuffer or string; chainable
 *   const d = h.digest();     // 32-byte ArrayBuffer; further calls throw
 */

static JSClassID hl_js_sha256_hasher_class_id;

typedef struct {
    HlSha256Ctx ctx;
    int         done;
} HlJsSha256Hasher;

static void js_sha256_hasher_finalizer(JSRuntime *rt, JSValue val)
{
    HlJsSha256Hasher *h = JS_GetOpaque(val, hl_js_sha256_hasher_class_id);
    if (!h) return;
    /* Scrub any in-flight state from abandoned hashers - _final does the
     * same on the normal path. */
    if (!h->done) memset(&h->ctx, 0, sizeof(h->ctx));
    js_free_rt(rt, h);
}

static const JSClassDef js_sha256_hasher_class = {
    "Sha256Hasher",
    .finalizer = js_sha256_hasher_finalizer,
};

static JSValue js_sha256_hasher_update(JSContext *ctx, JSValueConst this_val,
                                        int argc, JSValueConst *argv)
{
    HlJsSha256Hasher *h = JS_GetOpaque2(ctx, this_val, hl_js_sha256_hasher_class_id);
    if (!h) return JS_EXCEPTION;
    if (h->done)
        return JS_ThrowInternalError(ctx, "sha256.update() after digest()");
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "sha256.update requires (data)");

    /* Any buffer, or a string taken as its UTF-8 text. */
    JsMsg m;
    if (!js_msg_get(ctx, argv[0], &m))
        return JS_ThrowTypeError(ctx, "sha256.update: data must be a buffer or a string");
    if (js_crypto_charge(ctx, m.view.len)) { js_msg_free(ctx, &m); return JS_EXCEPTION; }
    int rc =hl_cap_crypto_sha256_update(&h->ctx, m.view.data, m.view.len);
    js_msg_free(ctx, &m);
    if (rc != 0)
        return JS_ThrowInternalError(ctx, "sha256.update() failed");
    return JS_DupValue(ctx, this_val);  /* chainable */
}

static JSValue js_sha256_hasher_digest(JSContext *ctx, JSValueConst this_val,
                                        int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    /* audit 41: the floor, before any refusal, so a failing call pays it */
    if (js_crypto_charge(ctx, 0)) return JS_EXCEPTION;
    HlJsSha256Hasher *h = JS_GetOpaque2(ctx, this_val, hl_js_sha256_hasher_class_id);
    if (!h) return JS_EXCEPTION;
    if (h->done)
        return JS_ThrowInternalError(ctx, "sha256.digest() already called");
    uint8_t out[32];
    if (hl_cap_crypto_sha256_final(&h->ctx, out) != 0)
        return JS_ThrowInternalError(ctx, "sha256.digest() failed");
    h->done = 1;
    return JS_NewArrayBufferCopy(ctx, out, sizeof out);
}

static JSValue js_crypto_create_sha256(JSContext *ctx, JSValueConst this_val,
                                     int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (js_crypto_charge(ctx, 0)) return JS_EXCEPTION;   /* audit 41: the floor */
    /* js_malloc routes through QuickJS's allocator, so the runtime's
     * configured memory cap covers Hasher instances - raw malloc would
     * silently bypass JS_SetMemoryLimit. js_free_rt in the finalizer
     * matches the same allocator. */
    HlJsSha256Hasher *h = js_malloc(ctx, sizeof(*h));
    if (!h) return JS_ThrowOutOfMemory(ctx);
    hl_cap_crypto_sha256_init(&h->ctx);
    h->done = 0;

    JSValue obj = JS_NewObjectClass(ctx, (int)hl_js_sha256_hasher_class_id);
    if (JS_IsException(obj)) { js_free(ctx, h); return obj; }
    JS_SetOpaque(obj, h);
    return obj;
}

static void js_register_sha256_hasher_class(JSContext *ctx)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JS_NewClassID(&hl_js_sha256_hasher_class_id);
    JS_NewClass(rt, hl_js_sha256_hasher_class_id, &js_sha256_hasher_class);

    JSValue proto = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, proto, "update",
        JS_NewCFunction(ctx, js_sha256_hasher_update, "update", 1));
    JS_SetPropertyStr(ctx, proto, "digest",
        JS_NewCFunction(ctx, js_sha256_hasher_digest, "digest", 0));
    hl_js_set_class_proto_frozen(ctx, hl_js_sha256_hasher_class_id, proto);
}

/* ── Keys held in C ─────────────────────────────────────────────────── *
 *
 * crypto.keyFromEnv(name) -> CryptoKey. A 32-byte secretbox key read from an
 * environment variable (64 hex digits or base64, under manifest.env) into
 * memory the C layer owns. The script gets a handle and never the bytes:
 * key.secretbox / key.secretboxOpen seal with it; key.destroy() or the
 * collector zeroes it. hull:crypto:sealbox keyrings take one in place of a
 * byte string. Same contract as the Lua crypto.key_from_env. */

static JSClassID hl_js_crypto_key_class_id;

typedef struct {
    HlCryptoKey *k;
    char name[64];              /* the variable's name, for toString; not secret */
} HlJsCryptoKey;

static void js_crypto_key_finalizer(JSRuntime *rt, JSValue val)
{
    HlJsCryptoKey *h = JS_GetOpaque(val, hl_js_crypto_key_class_id);
    if (!h) return;
    hl_cap_crypto_key_free(h->k);
    js_free_rt(rt, h);
}

static const JSClassDef js_crypto_key_class = {
    "CryptoKey",
    .finalizer = js_crypto_key_finalizer,
};

static const HlCryptoKey *js_live_key(JSContext *ctx, JSValueConst this_val)
{
    HlJsCryptoKey *h = JS_GetOpaque2(ctx, this_val, hl_js_crypto_key_class_id);
    if (!h) return NULL;
    if (!h->k) {
        JS_ThrowTypeError(ctx, "crypto key: the key has been destroyed");
        return NULL;
    }
    return h->k;
}

static JSValue js_crypto_key_secretbox(JSContext *ctx, JSValueConst this_val,
                                       int argc, JSValueConst *argv)
{
    if (argc < 2) return JS_ThrowTypeError(ctx, "key.secretbox requires (message, nonce)");
    JsMsg msg, nonce;
    if (!js_msg_get(ctx, argv[0], &msg))
        return JS_ThrowTypeError(ctx, "key.secretbox: message must be a buffer or a string");
    if (!js_fixed_arg(ctx, argv[1], &nonce, 24, "key.secretbox", "nonce")) {
        js_msg_free(ctx, &msg);
        return JS_EXCEPTION;
    }
    /* The key last: converting the arguments can run app code, which can
     * key.destroy() - the key resolved first was then freed under us. */
    const HlCryptoKey *k = js_live_key(ctx, this_val);
    if (!k || js_crypto_charge(ctx, msg.view.len)) {
        js_msg_free(ctx, &msg); js_msg_free(ctx, &nonce); return JS_EXCEPTION;
    }
    JSValue ret = JS_EXCEPTION;
    size_t ct_len = msg.view.len + HL_SECRETBOX_MACBYTES;
    uint8_t *ct = js_malloc(ctx, ct_len);
    if (ct) {
        if (hl_cap_crypto_key_secretbox(k, ct, msg.view.data, msg.view.len,
                                        nonce.view.data) == 0)
            ret = JS_NewArrayBufferCopy(ctx, ct, ct_len);
        else
            ret = JS_ThrowInternalError(ctx, "key.secretbox failed");
        js_free(ctx, ct);
    }
    js_msg_free(ctx, &msg);
    js_msg_free(ctx, &nonce);
    return ret;
}

/* key.secretboxOpen(ciphertext, nonce) -> ArrayBuffer | null */
static JSValue js_crypto_key_secretbox_open(JSContext *ctx, JSValueConst this_val,
                                            int argc, JSValueConst *argv)
{
    if (argc < 2) return JS_ThrowTypeError(ctx, "key.secretboxOpen requires (ciphertext, nonce)");
    JsMsg ct, nonce;
    if (!js_msg_get(ctx, argv[0], &ct))
        return JS_ThrowTypeError(ctx, "key.secretboxOpen: ciphertext must be a buffer");
    if (!js_fixed_arg(ctx, argv[1], &nonce, 24, "key.secretboxOpen", "nonce")) {
        js_msg_free(ctx, &ct);
        return JS_EXCEPTION;
    }
    /* The key last: see key.secretbox. */
    const HlCryptoKey *k = js_live_key(ctx, this_val);
    if (!k || js_crypto_charge(ctx, ct.view.len)) {
        js_msg_free(ctx, &ct); js_msg_free(ctx, &nonce); return JS_EXCEPTION;
    }
    JSValue ret = JS_NULL;
    if (ct.view.len >= HL_SECRETBOX_MACBYTES) {
        size_t msg_len = ct.view.len - HL_SECRETBOX_MACBYTES;
        uint8_t *out = js_malloc(ctx, msg_len + 1);
        if (!out) {
            ret = JS_EXCEPTION;
        } else {
            if (hl_cap_crypto_key_secretbox_open(k, out, ct.view.data, ct.view.len,
                                                 nonce.view.data) == 0)
                ret = JS_NewArrayBufferCopy(ctx, out, msg_len);
            hl_secure_zero(out, msg_len + 1);   /* the plaintext (audit 29) */
            js_free(ctx, out);
        }
    }
    js_msg_free(ctx, &ct);
    js_msg_free(ctx, &nonce);
    return ret;
}

/* Zero it now rather than whenever the collector runs. Idempotent. */
static JSValue js_crypto_key_destroy(JSContext *ctx, JSValueConst this_val,
                                     int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJsCryptoKey *h = JS_GetOpaque2(ctx, this_val, hl_js_crypto_key_class_id);
    if (!h) return JS_EXCEPTION;
    hl_cap_crypto_key_free(h->k);
    h->k = NULL;
    return JS_UNDEFINED;
}

static JSValue js_crypto_key_to_string(JSContext *ctx, JSValueConst this_val,
                                       int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlJsCryptoKey *h = JS_GetOpaque2(ctx, this_val, hl_js_crypto_key_class_id);
    if (!h) return JS_EXCEPTION;
    char buf[96];
    snprintf(buf, sizeof buf, "crypto.key(%s%s)", h->name, h->k ? "" : ", destroyed");
    return JS_NewString(ctx, buf);
}

static JSValue js_crypto_key_from_env(JSContext *ctx, JSValueConst this_val,
                                      int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1) return JS_ThrowTypeError(ctx, "crypto.keyFromEnv requires (name)");
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.env_cfg)
        return JS_ThrowInternalError(ctx, "crypto.keyFromEnv: no env capability");
    const char *var = JS_ToCString(ctx, argv[0]);
    if (!var) return JS_EXCEPTION;
    if (hl_js_budget_charge(ctx, HL_WORK_KEY_FROM_ENV_UNITS)) {   /* audit 40 */
        JS_FreeCString(ctx, var);
        return JS_EXCEPTION;
    }

    HlJsCryptoKey *h = js_malloc(ctx, sizeof *h);
    if (!h) { JS_FreeCString(ctx, var); return JS_ThrowOutOfMemory(ctx); }
    h->k = NULL;
    snprintf(h->name, sizeof h->name, "%s", var);

    const char *val = hl_cap_env_get(js->base.env_cfg, var);
    if (!val || !*val) {
        /* One message for "not declared" and "unset", as the Lua twin. */
        JSValue e = JS_ThrowTypeError(ctx, "crypto.keyFromEnv: '%s' is not available "
                                      "(declare it in manifest.env and set it)", var);
        JS_FreeCString(ctx, var);
        js_free(ctx, h);
        return e;
    }
    if (hl_cap_crypto_key_from_text(val, strlen(val), &h->k) != 0) {
        JSValue e = JS_ThrowTypeError(ctx, "crypto.keyFromEnv: '%s' is not a 32-byte "
                                      "key (64 hex digits or base64)", var);
        JS_FreeCString(ctx, var);
        js_free(ctx, h);
        return e;
    }
    JS_FreeCString(ctx, var);

    JSValue obj = JS_NewObjectClass(ctx, (int)hl_js_crypto_key_class_id);
    if (JS_IsException(obj)) {
        hl_cap_crypto_key_free(h->k);
        js_free(ctx, h);
        return obj;
    }
    JS_SetOpaque(obj, h);
    return obj;
}

static void js_register_crypto_key_class(JSContext *ctx)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JS_NewClassID(&hl_js_crypto_key_class_id);
    JS_NewClass(rt, hl_js_crypto_key_class_id, &js_crypto_key_class);

    JSValue proto = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, proto, "secretbox",
        JS_NewCFunction(ctx, js_crypto_key_secretbox, "secretbox", 2));
    JS_SetPropertyStr(ctx, proto, "secretboxOpen",
        JS_NewCFunction(ctx, js_crypto_key_secretbox_open, "secretboxOpen", 2));
    JS_SetPropertyStr(ctx, proto, "destroy",
        JS_NewCFunction(ctx, js_crypto_key_destroy, "destroy", 0));
    JS_SetPropertyStr(ctx, proto, "toString",
        JS_NewCFunction(ctx, js_crypto_key_to_string, "toString", 0));
    hl_js_set_class_proto_frozen(ctx, hl_js_crypto_key_class_id, proto);
}

/* ── Byte-level primitives (Lua parity) ────────────────────────────── */

/* The primitives hull/ssh's protocol layer composes itself: OpenSSH key
 * passphrases (bcrypt_pbkdf + AES-256-CTR), AES-256-GCM packets, and the two
 * halves of chacha20-poly1305@openssh.com. Lua has had them since the SSH
 * work (crypto.gcm_seal & co, runtime/lua/mod_crypto.c); these are the JS
 * twins over the same cap entry points, with the same length checks and the
 * same charges (1 unit per 8 bytes, bcrypt per round per block before the
 * derivation). Buffers in, ArrayBuffers out: a string argument is taken as its
 * UTF-8 text, as everywhere in hull:crypto, so bytes go in as a buffer. */

#define HL_JS_BCRYPT_UNITS_PER_HASH ((uint64_t)1 << 17)   /* = Lua's */

/* bcrypt_pbkdf: one bcrypt_hash per round per 32-byte block, charged BEFORE
 * it runs (the round count comes from a key file). */
static int js_bcrypt_charge(JSContext *ctx, int64_t rounds, int64_t outlen)
{
    uint64_t blocks = ((uint64_t)outlen + 31u) / 32u;
    uint64_t u = (uint64_t)rounds * blocks;
    u = (u > UINT64_MAX / HL_JS_BCRYPT_UNITS_PER_HASH)
            ? UINT64_MAX : u * HL_JS_BCRYPT_UNITS_PER_HASH;
    return hl_js_budget_charge(ctx, u);
}

/* The shared numeric checks of both bcrypt entry points, before anything
 * secret is in hand. 0, or -1 with a pending exception. */
static int js_bcrypt_args(JSContext *ctx, JSValueConst r, JSValueConst l,
                          const char *fn, int64_t *rounds, int64_t *outlen)
{
    if (!JS_IsNumber(r) || !JS_IsNumber(l)) {
        JS_ThrowTypeError(ctx, "crypto.%s: rounds and length must be integers", fn);
        return -1;
    }
    double dr = 0, dl = 0;
    if (JS_ToFloat64(ctx, &dr, r) || JS_ToFloat64(ctx, &dl, l)) return -1;
    if (!(dr > 0 && dr <= (double)HL_BCRYPT_MAX_ROUNDS) ||
        dr != (double)(int64_t)dr) {
        JS_ThrowRangeError(ctx, "crypto.%s: rounds is out of range", fn);
        return -1;
    }
    if (!(dl > 0 && dl <= (double)HL_BCRYPT_MAX_OUT) ||
        dl != (double)(int64_t)dl) {
        JS_ThrowRangeError(ctx, "crypto.%s: length is out of range", fn);
        return -1;
    }
    *rounds = (int64_t)dr;
    *outlen = (int64_t)dl;
    return 0;
}

/* crypto.bcryptPbkdf(passphrase, salt, rounds, length) -> ArrayBuffer
 *
 * As Lua's crypto.bcrypt_pbkdf: the passphrase is held by the caller (a JS
 * string or buffer Hull cannot scrub). bcryptPbkdfEnv keeps it out of the
 * heap altogether. */
static JSValue js_crypto_bcrypt_pbkdf(JSContext *ctx, JSValueConst this_val,
                                       int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 4)
        return JS_ThrowTypeError(ctx, "crypto.bcryptPbkdf requires (passphrase, salt, rounds, length)");
    int64_t rounds = 0, outlen = 0;
    if (js_bcrypt_args(ctx, argv[2], argv[3], "bcryptPbkdf", &rounds, &outlen))
        return JS_EXCEPTION;
    JsMsg pass, salt;
    if (!js_msg_get(ctx, argv[0], &pass))
        return JS_ThrowTypeError(ctx, "crypto.bcryptPbkdf: passphrase must be a string or a buffer");
    if (!js_msg_get(ctx, argv[1], &salt)) {
        js_msg_free(ctx, &pass);
        return JS_ThrowTypeError(ctx, "crypto.bcryptPbkdf: salt must be a buffer");
    }
    JSValue ret = JS_EXCEPTION;
    if (!pass.view.len) {
        JS_ThrowTypeError(ctx, "crypto.bcryptPbkdf: empty passphrase");
    } else if (!salt.view.len) {
        JS_ThrowTypeError(ctx, "crypto.bcryptPbkdf: empty salt");
    } else if (!js_crypto_charge(ctx, pass.view.len + salt.view.len) &&
               !js_bcrypt_charge(ctx, rounds, outlen)) {
        uint8_t out[HL_BCRYPT_MAX_OUT];
        if (hl_cap_crypto_bcrypt_pbkdf(pass.view.data, pass.view.len,
                                       salt.view.data, salt.view.len,
                                       (unsigned int)rounds, out,
                                       (size_t)outlen) != 0)
            /* Never echo the passphrase, its length, or a derived byte. */
            JS_ThrowInternalError(ctx, "crypto.bcryptPbkdf: derivation failed");
        else
            ret = JS_NewArrayBufferCopy(ctx, out, (size_t)outlen);
        hl_secure_zero(out, sizeof out);
    }
    js_msg_free(ctx, &pass);
    js_msg_free(ctx, &salt);
    return ret;
}

/* crypto.bcryptPbkdfEnv(varName, salt, rounds, length) -> ArrayBuffer
 *
 * As Lua's crypto.bcrypt_pbkdf_env: JS passes only the NAME of a variable in
 * manifest.env; the C layer reads the value, derives from a copy it scrubs,
 * and the passphrase never becomes a JS value. One message for "not
 * declared" and "declared but unset", as in Lua. */
static JSValue js_crypto_bcrypt_pbkdf_env(JSContext *ctx, JSValueConst this_val,
                                           int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 4)
        return JS_ThrowTypeError(ctx, "crypto.bcryptPbkdfEnv requires (name, salt, rounds, length)");
    if (!JS_IsString(argv[0]))
        return JS_ThrowTypeError(ctx, "crypto.bcryptPbkdfEnv: name must be a string");
    int64_t rounds = 0, outlen = 0;
    if (js_bcrypt_args(ctx, argv[2], argv[3], "bcryptPbkdfEnv", &rounds, &outlen))
        return JS_EXCEPTION;
    JsMsg salt;
    if (!js_msg_get(ctx, argv[1], &salt))
        return JS_ThrowTypeError(ctx, "crypto.bcryptPbkdfEnv: salt must be a buffer");
    if (!salt.view.len) {
        js_msg_free(ctx, &salt);
        return JS_ThrowTypeError(ctx, "crypto.bcryptPbkdfEnv: empty salt");
    }
    /* Charged before the passphrase is read (audit 9 H3). */
    if (js_crypto_charge(ctx, salt.view.len) ||
        js_bcrypt_charge(ctx, rounds, outlen)) {
        js_msg_free(ctx, &salt);
        return JS_EXCEPTION;
    }
    const char *var = JS_ToCString(ctx, argv[0]);
    if (!var) { js_msg_free(ctx, &salt); return JS_EXCEPTION; }
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.env_cfg) {
        JS_FreeCString(ctx, var);
        js_msg_free(ctx, &salt);
        return JS_ThrowInternalError(ctx, "crypto.bcryptPbkdfEnv: no env capability");
    }
    const char *val = hl_cap_env_get(js->base.env_cfg, var);
    if (!val || !*val) {
        JSValue e = JS_ThrowInternalError(ctx, "crypto.bcryptPbkdfEnv: '%s' is not "
                                          "available (declare it in manifest.env "
                                          "and set it)", var);
        JS_FreeCString(ctx, var);
        js_msg_free(ctx, &salt);
        return e;
    }
    JS_FreeCString(ctx, var);

    /* A copy WE can wipe; the environment's own is the OS's. */
    size_t n = strlen(val);
    char *copy = malloc(n);
    if (!copy) {
        js_msg_free(ctx, &salt);
        return JS_ThrowOutOfMemory(ctx);
    }
    memcpy(copy, val, n);
    uint8_t out[HL_BCRYPT_MAX_OUT];
    int rc = hl_cap_crypto_bcrypt_pbkdf(copy, n, salt.view.data, salt.view.len,
                                        (unsigned int)rounds, out, (size_t)outlen);
    hl_secure_zero(copy, n);
    free(copy);
    js_msg_free(ctx, &salt);
    JSValue ret = rc != 0
        ? JS_ThrowInternalError(ctx, "crypto.bcryptPbkdfEnv: derivation failed")
        : JS_NewArrayBufferCopy(ctx, out, (size_t)outlen);
    /* Unconditional, whether or not the buffer could be made. */
    hl_secure_zero(out, sizeof out);
    return ret;
}

/* An optional byte argument (data, aad, plaintext, ciphertext): absent,
 * undefined or null is empty. 1, or 0 with a pending exception. */
static int js_opt_bytes(JSContext *ctx, int argc, JSValueConst *argv, int i,
                        JsMsg *m, const char *fn, const char *what)
{
    if (i >= argc || JS_IsUndefined(argv[i]) || JS_IsNull(argv[i])) {
        memset(m, 0, sizeof *m);
        m->view.data = "";
        return 1;
    }
    if (!js_msg_get(ctx, argv[i], m)) {
        JS_ThrowTypeError(ctx, "crypto.%s: %s must be a buffer", fn, what);
        return 0;
    }
    return 1;
}

/* crypto.aes256ctr(key, iv, data) -> ArrayBuffer. One function for both
 * directions; unauthenticated (the caller brings its own integrity check). */
static JSValue js_crypto_aes256ctr(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "crypto.aes256ctr requires (key, iv, data)");
    JsMsg key, iv, in;
    if (!js_fixed_arg(ctx, argv[0], &key, HL_AEAD_KEY_LEN, "aes256ctr", "key"))
        return JS_EXCEPTION;
    if (!js_fixed_arg(ctx, argv[1], &iv, HL_AES_CTR_IV_LEN, "aes256ctr", "iv")) {
        js_msg_free(ctx, &key);
        return JS_EXCEPTION;
    }
    if (!js_opt_bytes(ctx, argc, argv, 2, &in, "aes256ctr", "data")) {
        js_msg_free(ctx, &key);
        js_msg_free(ctx, &iv);
        return JS_EXCEPTION;
    }
    JSValue ret = JS_EXCEPTION;
    size_t len = in.view.len;
    if (!len) {
        ret = JS_NewArrayBufferCopy(ctx, (const uint8_t *)"", 0);
    } else if (!js_msg_over_heap(ctx, &in, "aes256ctr") &&
               !js_crypto_charge(ctx, len)) {
        uint8_t *out = js_malloc(ctx, len);
        if (out) {
            int rc = hl_cap_crypto_aes256ctr(out, key.view.data, iv.view.data,
                                             in.view.data, len);
            if (rc != 0)
                JS_ThrowInternalError(ctx, rc == -3
                    ? "crypto.aes256ctr: no AES backend in this build (TLS is not composed)"
                    : "crypto.aes256ctr: bad argument");
            else
                ret = JS_NewArrayBufferCopy(ctx, out, len);
            hl_secure_zero(out, len);
            js_free(ctx, out);
        }
    }
    js_msg_free(ctx, &key);
    js_msg_free(ctx, &iv);
    js_msg_free(ctx, &in);
    return ret;
}

/* crypto.chacha20(key, nonce, counter, data) -> ArrayBuffer (RFC 8439
 * layout: 32-byte key, 12-byte nonce, 32-bit block counter). */
static JSValue js_crypto_chacha20(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 3)
        return JS_ThrowTypeError(ctx, "crypto.chacha20 requires (key, nonce, counter, data)");
    if (!JS_IsNumber(argv[2]))
        return JS_ThrowTypeError(ctx, "crypto.chacha20: counter must be 0..2^32-1");
    double dc = 0;
    if (JS_ToFloat64(ctx, &dc, argv[2])) return JS_EXCEPTION;
    if (!(dc >= 0 && dc <= 4294967295.0) || dc != (double)(int64_t)dc)
        return JS_ThrowRangeError(ctx, "crypto.chacha20: counter must be 0..2^32-1");
    JsMsg key, nonce, in;
    if (!js_fixed_arg(ctx, argv[0], &key, HL_CHACHA20_KEY_LEN, "chacha20", "key"))
        return JS_EXCEPTION;
    if (!js_fixed_arg(ctx, argv[1], &nonce, HL_CHACHA20_NONCE_LEN, "chacha20", "nonce")) {
        js_msg_free(ctx, &key);
        return JS_EXCEPTION;
    }
    if (!js_opt_bytes(ctx, argc, argv, 3, &in, "chacha20", "data")) {
        js_msg_free(ctx, &key);
        js_msg_free(ctx, &nonce);
        return JS_EXCEPTION;
    }
    JSValue ret = JS_EXCEPTION;
    size_t len = in.view.len;
    if (!len) {
        ret = JS_NewArrayBufferCopy(ctx, (const uint8_t *)"", 0);
    } else if (!js_msg_over_heap(ctx, &in, "chacha20") &&
               !js_crypto_charge(ctx, len)) {
        uint8_t *out = js_malloc(ctx, len);
        if (out) {
            int rc = hl_cap_crypto_chacha20(out, key.view.data, nonce.view.data,
                                            (uint32_t)dc, in.view.data, len);
            if (rc != 0)
                JS_ThrowInternalError(ctx, rc == -3
                    ? "crypto.chacha20: no ChaCha20 backend in this build (TLS is not composed)"
                    : "crypto.chacha20: bad argument (or the block counter would wrap)");
            else
                ret = JS_NewArrayBufferCopy(ctx, out, len);
            hl_secure_zero(out, len);
            js_free(ctx, out);
        }
    }
    js_msg_free(ctx, &key);
    js_msg_free(ctx, &nonce);
    js_msg_free(ctx, &in);
    return ret;
}

/* crypto.poly1305(key, msg) -> ArrayBuffer (16-byte tag). The key is
 * ONE-TIME. */
static JSValue js_crypto_poly1305(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "crypto.poly1305 requires (key, msg)");
    JsMsg key, msg;
    if (!js_fixed_arg(ctx, argv[0], &key, HL_POLY1305_KEY_LEN, "poly1305", "key"))
        return JS_EXCEPTION;
    if (!js_opt_bytes(ctx, argc, argv, 1, &msg, "poly1305", "msg")) {
        js_msg_free(ctx, &key);
        return JS_EXCEPTION;
    }
    JSValue ret = JS_EXCEPTION;
    if (!js_crypto_charge(ctx, msg.view.len)) {
        uint8_t tag[HL_POLY1305_TAG_LEN];
        int rc = hl_cap_crypto_poly1305(tag, key.view.data, msg.view.data,
                                        msg.view.len);
        if (rc != 0)
            JS_ThrowInternalError(ctx, rc == -3
                ? "crypto.poly1305: no Poly1305 backend in this build (TLS is not composed)"
                : "crypto.poly1305: bad argument");
        else
            ret = JS_NewArrayBufferCopy(ctx, tag, sizeof tag);
    }
    js_msg_free(ctx, &key);
    js_msg_free(ctx, &msg);
    return ret;
}

/* crypto.gcmSeal(key, iv, aad, plaintext) -> { ciphertext, tag }
 *
 * AES-256-GCM with the fixed 32/12/16 lengths, checked rather than clamped:
 * GCM with a wrong-length IV is a different construction. */
static JSValue js_crypto_gcm_seal(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "crypto.gcmSeal requires (key, iv, aad, plaintext)");
    JsMsg key, iv, aad, pt;
    if (!js_fixed_arg(ctx, argv[0], &key, HL_AEAD_KEY_LEN, "gcmSeal", "key"))
        return JS_EXCEPTION;
    if (!js_fixed_arg(ctx, argv[1], &iv, HL_AEAD_IV_LEN, "gcmSeal", "iv")) {
        js_msg_free(ctx, &key);
        return JS_EXCEPTION;
    }
    if (!js_opt_bytes(ctx, argc, argv, 2, &aad, "gcmSeal", "aad")) {
        js_msg_free(ctx, &key);
        js_msg_free(ctx, &iv);
        return JS_EXCEPTION;
    }
    if (!js_opt_bytes(ctx, argc, argv, 3, &pt, "gcmSeal", "plaintext")) {
        js_msg_free(ctx, &key);
        js_msg_free(ctx, &iv);
        js_msg_free(ctx, &aad);
        return JS_EXCEPTION;
    }
    JSValue ret = JS_EXCEPTION;
    size_t ptlen = pt.view.len;
    if (!js_msg_over_heap(ctx, &pt, "gcmSeal") &&
        !js_crypto_charge(ctx, aad.view.len) &&
        !js_crypto_charge(ctx, ptlen)) {
        uint8_t *out = js_malloc(ctx, ptlen ? ptlen : 1);
        if (out) {
            uint8_t tag[HL_AEAD_TAG_LEN];
            int rc = hl_cap_crypto_aes256gcm_seal(out, tag, key.view.data,
                                                  iv.view.data,
                                                  aad.view.len ? aad.view.data : NULL,
                                                  aad.view.len,
                                                  ptlen ? pt.view.data : NULL, ptlen);
            if (rc != 0) {
                JS_ThrowInternalError(ctx, rc == -3
                    ? "crypto.gcmSeal: no AEAD backend in this build (TLS is not composed)"
                    : "crypto.gcmSeal: bad argument");
            } else {
                JSValue obj = JS_NewObject(ctx);
                JSValue ct = JS_IsException(obj) ? JS_EXCEPTION
                           : JS_NewArrayBufferCopy(ctx, out, ptlen);
                JSValue tg = JS_IsException(ct) ? JS_EXCEPTION
                           : JS_NewArrayBufferCopy(ctx, tag, sizeof tag);
                if (JS_IsException(tg)) {
                    JS_FreeValue(ctx, ct);
                    JS_FreeValue(ctx, obj);
                } else if (JS_DefinePropertyValueStr(ctx, obj, "ciphertext", ct,
                                                     JS_PROP_C_W_E) < 0) {
                    JS_FreeValue(ctx, tg);
                    JS_FreeValue(ctx, obj);
                } else if (JS_DefinePropertyValueStr(ctx, obj, "tag", tg,
                                                     JS_PROP_C_W_E) < 0) {
                    JS_FreeValue(ctx, obj);
                } else {
                    ret = obj;
                }
            }
            hl_secure_zero(out, ptlen ? ptlen : 1);
            js_free(ctx, out);
        }
    }
    js_msg_free(ctx, &key);
    js_msg_free(ctx, &iv);
    js_msg_free(ctx, &aad);
    js_msg_free(ctx, &pt);
    return ret;
}

/* crypto.gcmOpen(key, iv, aad, ciphertext, tag) -> ArrayBuffer | null
 *
 * null for a tag that does not verify, or one of the wrong length: forged or
 * corrupted input is data, not an error. A build with no AEAD backend
 * throws, since no packet could ever open. */
static JSValue js_crypto_gcm_open(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 5)
        return JS_ThrowTypeError(ctx, "crypto.gcmOpen requires (key, iv, aad, ciphertext, tag)");
    JsMsg key, iv, aad, ct, tag;
    if (!js_fixed_arg(ctx, argv[0], &key, HL_AEAD_KEY_LEN, "gcmOpen", "key"))
        return JS_EXCEPTION;
    if (!js_fixed_arg(ctx, argv[1], &iv, HL_AEAD_IV_LEN, "gcmOpen", "iv")) {
        js_msg_free(ctx, &key);
        return JS_EXCEPTION;
    }
    if (!js_opt_bytes(ctx, argc, argv, 2, &aad, "gcmOpen", "aad")) {
        js_msg_free(ctx, &key);
        js_msg_free(ctx, &iv);
        return JS_EXCEPTION;
    }
    if (!js_opt_bytes(ctx, argc, argv, 3, &ct, "gcmOpen", "ciphertext")) {
        js_msg_free(ctx, &key);
        js_msg_free(ctx, &iv);
        js_msg_free(ctx, &aad);
        return JS_EXCEPTION;
    }
    if (!js_msg_get(ctx, argv[4], &tag)) {
        js_msg_free(ctx, &key);
        js_msg_free(ctx, &iv);
        js_msg_free(ctx, &aad);
        js_msg_free(ctx, &ct);
        return JS_ThrowTypeError(ctx, "crypto.gcmOpen: tag must be a buffer");
    }
    JSValue ret = JS_EXCEPTION;
    size_t ctlen = ct.view.len;
    if (tag.view.len != HL_AEAD_TAG_LEN) {
        ret = JS_NULL;
    } else if (!js_msg_over_heap(ctx, &ct, "gcmOpen") &&
               !js_crypto_charge(ctx, aad.view.len) &&
               !js_crypto_charge(ctx, ctlen)) {
        uint8_t *out = js_malloc(ctx, ctlen ? ctlen : 1);
        if (out) {
            int rc = hl_cap_crypto_aes256gcm_open(out, key.view.data, iv.view.data,
                                                  aad.view.len ? aad.view.data : NULL,
                                                  aad.view.len,
                                                  ctlen ? ct.view.data : NULL, ctlen,
                                                  tag.view.data);
            if (rc == -3)
                JS_ThrowInternalError(ctx, "crypto.gcmOpen: no AEAD backend in "
                                      "this build (TLS is not composed)");
            else if (rc != 0)
                ret = JS_NULL;
            else
                ret = JS_NewArrayBufferCopy(ctx, out, ctlen);
            hl_secure_zero(out, ctlen ? ctlen : 1);
            js_free(ctx, out);
        }
    }
    js_msg_free(ctx, &key);
    js_msg_free(ctx, &iv);
    js_msg_free(ctx, &aad);
    js_msg_free(ctx, &ct);
    js_msg_free(ctx, &tag);
    return ret;
}

static int js_crypto_module_init(JSContext *ctx, JSModuleDef *m)
{
    if (hl_js_check_module_declared(ctx, "hull/crypto", "hull:crypto") != 0)
        return -1;

    js_register_sha256_hasher_class(ctx);
    js_register_crypto_key_class(ctx);

    JSValue crypto = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, crypto, "sha256",
                      JS_NewCFunction(ctx, js_crypto_sha256, "sha256", 1));
    JS_SetPropertyStr(ctx, crypto, "keyFromEnv",
                      JS_NewCFunction(ctx, js_crypto_key_from_env, "keyFromEnv", 1));
    JS_SetPropertyStr(ctx, crypto, "createSha256",
                      JS_NewCFunction(ctx, js_crypto_create_sha256, "createSha256", 0));
    JS_SetPropertyStr(ctx, crypto, "sha512",
                      JS_NewCFunction(ctx, js_crypto_sha512, "sha512", 1));
    JS_SetPropertyStr(ctx, crypto, "sha1",
                      JS_NewCFunction(ctx, js_crypto_sha1, "sha1", 1));
    JS_SetPropertyStr(ctx, crypto, "random",
                      JS_NewCFunction(ctx, js_crypto_random, "random", 1));
    JS_SetPropertyStr(ctx, crypto, "randomToken",
                      JS_NewCFunction(ctx, js_crypto_random_token, "randomToken", 2));
    JS_SetPropertyStr(ctx, crypto, "hashPassword",
                      JS_NewCFunction(ctx, js_crypto_hash_password, "hashPassword", 1));
    JS_SetPropertyStr(ctx, crypto, "verifyPassword",
                      JS_NewCFunction(ctx, js_crypto_verify_password, "verifyPassword", 2));
    JS_SetPropertyStr(ctx, crypto, "ed25519Keypair",
                      JS_NewCFunction(ctx, js_crypto_ed25519_keypair, "ed25519Keypair", 0));
    JS_SetPropertyStr(ctx, crypto, "ed25519Sign",
                      JS_NewCFunction(ctx, js_crypto_ed25519_sign, "ed25519Sign", 2));
    JS_SetPropertyStr(ctx, crypto, "ed25519Verify",
                      JS_NewCFunction(ctx, js_crypto_ed25519_verify, "ed25519Verify", 3));
    JS_SetPropertyStr(ctx, crypto, "verify",
                      JS_NewCFunction(ctx, js_crypto_verify, "verify", 4));
    JS_SetPropertyStr(ctx, crypto, "sign",
                      JS_NewCFunction(ctx, js_crypto_sign, "sign", 3));
    JS_SetPropertyStr(ctx, crypto, "rsaPrivatePem",
                      JS_NewCFunction(ctx, js_crypto_rsa_private_pem, "rsaPrivatePem", 5));
    JS_SetPropertyStr(ctx, crypto, "x509PubkeyPem",
                      JS_NewCFunction(ctx, js_crypto_x509_pubkey_pem,
                                       "x509PubkeyPem", 1));
    JS_SetPropertyStr(ctx, crypto, "auth",
                      JS_NewCFunction(ctx, js_crypto_auth, "auth", 2));
    JS_SetPropertyStr(ctx, crypto, "authVerify",
                      JS_NewCFunction(ctx, js_crypto_auth_verify, "authVerify", 3));
    JS_SetPropertyStr(ctx, crypto, "secretbox",
                      JS_NewCFunction(ctx, js_crypto_secretbox, "secretbox", 3));
    JS_SetPropertyStr(ctx, crypto, "secretboxOpen",
                      JS_NewCFunction(ctx, js_crypto_secretbox_open, "secretboxOpen", 3));
    JS_SetPropertyStr(ctx, crypto, "box",
                      JS_NewCFunction(ctx, js_crypto_box, "box", 4));
    JS_SetPropertyStr(ctx, crypto, "boxOpen",
                      JS_NewCFunction(ctx, js_crypto_box_open, "boxOpen", 4));
    JS_SetPropertyStr(ctx, crypto, "boxKeypair",
                      JS_NewCFunction(ctx, js_crypto_box_keypair, "boxKeypair", 0));
    JS_SetPropertyStr(ctx, crypto, "x25519",
                      JS_NewCFunction(ctx, js_crypto_x25519, "x25519", 2));
    JS_SetPropertyStr(ctx, crypto, "x25519Keypair",
                      JS_NewCFunction(ctx, js_crypto_x25519_keypair, "x25519Keypair", 0));
    JS_SetPropertyStr(ctx, crypto, "hmacSha256",
                      JS_NewCFunction(ctx, js_crypto_hmac_sha256, "hmacSha256", 2));
    JS_SetPropertyStr(ctx, crypto, "hmacSha1",
                      JS_NewCFunction(ctx, js_crypto_hmac_sha1, "hmacSha1", 2));
    JS_SetPropertyStr(ctx, crypto, "hmacSha256Verify",
                      JS_NewCFunction(ctx, js_crypto_hmac_sha256_verify, "hmacSha256Verify", 3));
    JS_SetPropertyStr(ctx, crypto, "constantTimeEq",
                      JS_NewCFunction(ctx, js_crypto_constant_time_eq, "constantTimeEq", 2));
    JS_SetPropertyStr(ctx, crypto, "bcryptPbkdf",
                      JS_NewCFunction(ctx, js_crypto_bcrypt_pbkdf, "bcryptPbkdf", 4));
    JS_SetPropertyStr(ctx, crypto, "bcryptPbkdfEnv",
                      JS_NewCFunction(ctx, js_crypto_bcrypt_pbkdf_env, "bcryptPbkdfEnv", 4));
    JS_SetPropertyStr(ctx, crypto, "aes256ctr",
                      JS_NewCFunction(ctx, js_crypto_aes256ctr, "aes256ctr", 3));
    JS_SetPropertyStr(ctx, crypto, "chacha20",
                      JS_NewCFunction(ctx, js_crypto_chacha20, "chacha20", 4));
    JS_SetPropertyStr(ctx, crypto, "poly1305",
                      JS_NewCFunction(ctx, js_crypto_poly1305, "poly1305", 2));
    JS_SetPropertyStr(ctx, crypto, "gcmSeal",
                      JS_NewCFunction(ctx, js_crypto_gcm_seal, "gcmSeal", 4));
    JS_SetPropertyStr(ctx, crypto, "gcmOpen",
                      JS_NewCFunction(ctx, js_crypto_gcm_open, "gcmOpen", 5));
    /* As Lua's crypto.BCRYPT_MAX_ROUNDS: a caller reading a work factor from
     * a file refuses it naming that file. */
    JS_SetPropertyStr(ctx, crypto, "BCRYPT_MAX_ROUNDS",
                      JS_NewInt32(ctx, (int32_t)HL_BCRYPT_MAX_ROUNDS));
    hl_js_export_frozen(ctx, m, "crypto", crypto);
    return 0;
}

int hl_js_init_crypto_module(JSContext *ctx, HlJS *js)
{
    (void)js;
    JSModuleDef *m = JS_NewCModule(ctx, "hull:crypto", js_crypto_module_init);
    if (!m)
        return -1;
    JS_AddModuleExport(ctx, m, "crypto");
    return 0;
}

#ifdef HL_ENABLE_WEB_CRYPTO
#include "web_crypto_boot.h"
#ifdef HL_ENABLE_WEB_SUBTLE_CRYPTO
extern JSValue hl_js_web_crypto_submit(JSContext *, JSValueConst,
                                       int, JSValueConst *);
typedef struct {
    size_t *total;
    size_t len;
    uint8_t bytes[];
} HlWebSecret;

static void web_secret_free(JSRuntime *rt, void *opaque, void *ptr)
{
    (void)ptr;
    HlWebSecret *secret = opaque;
    if (secret->total) {
        *secret->total = *secret->total >= secret->len
            ? *secret->total - secret->len : 0;
    }
    hl_secure_zero(secret, sizeof *secret + (secret->len ? secret->len : 1));
    js_free_rt(rt, secret);
}

static JSValue web_secret_copy(JSContext *ctx, JSValueConst self,
                               int argc, JSValueConst *argv)
{
    (void)self;
    if (argc != 1) return JS_ThrowTypeError(ctx, "Expected raw key bytes");
    size_t len = 0;
    uint8_t *raw = JS_GetArrayBuffer(ctx, &len, argv[0]);
    if (!raw) return JS_EXCEPTION;
    if (len > 65536) return JS_ThrowRangeError(ctx, "Key material exceeds 65536 bytes");
    HlJS *js = JS_GetContextOpaque(ctx);
    if (!js || len > 1024 * 1024 - js->web_crypto_key_bytes)
        return JS_ThrowRangeError(ctx, "Retained Web Crypto key budget exhausted");
    if (js_crypto_charge(ctx, len)) return JS_EXCEPTION;
    int fault = js->web_crypto_secret_fault_stage_for_test;
    js->web_crypto_secret_fault_stage_for_test = 0;
    if (fault == 1) {
        js->web_crypto_secret_fault_observed_for_test = 1;
        return JS_ThrowOutOfMemory(ctx);
    }
    HlWebSecret *secret = js_malloc(ctx, sizeof *secret + (len ? len : 1));
    if (!secret) return JS_EXCEPTION;
    secret->total = &js->web_crypto_key_bytes;
    secret->len = len;
    if (len) memcpy(secret->bytes, raw, len);
    js->web_crypto_key_bytes += len;
    if (fault == 2) {
        js->web_crypto_secret_fault_observed_for_test = 2;
        web_secret_free(JS_GetRuntime(ctx), secret, NULL);
        return JS_ThrowOutOfMemory(ctx);
    }
    JSValue buffer = JS_NewArrayBuffer(ctx, secret->bytes, len,
                                      web_secret_free, secret, false);
    if (JS_IsException(buffer)) web_secret_free(JS_GetRuntime(ctx), secret, NULL);
    return buffer;
}

#endif
static JSValue web_crypto_check(JSContext *ctx, JSValueConst self,
                           int argc, JSValueConst *argv)
{
    (void)self; (void)argc; (void)argv;
    HlJS *js = JS_GetContextOpaque(ctx);
    if (!js || !js->web_crypto_allowed)
        return JS_ThrowTypeError(ctx, "Requires hull/crypto@1");
    return JS_UNDEFINED;
}

int hl_js_install_web_crypto(JSContext *ctx)
{
    JSValue init = JS_Eval(ctx, (const char *)web_crypto_boot,
                           sizeof web_crypto_boot - 1, "<web_crypto>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init)) return -1;
    JSValue args[] = {
        JS_NewCFunction(ctx, web_crypto_check, "admit", 0),
        JS_NewCFunction(ctx, js_crypto_random, "js_crypto_random", 1),
#ifdef HL_ENABLE_WEB_RANDOM_UUID
        JS_TRUE,
#else
        JS_FALSE,
#endif
#ifdef HL_ENABLE_WEB_SUBTLE_CRYPTO
        JS_NewCFunction(ctx, hl_js_web_crypto_submit, "web_crypto_submit", 7),
        JS_NewCFunction(ctx, web_secret_copy, "web_secret_copy", 1),
#else
        JS_UNDEFINED,
        JS_UNDEFINED,
#endif
    };
    int count = (int)(sizeof args / sizeof args[0]);
    int bad = 0;
    for (int i = 0; i < count; ++i) bad |= JS_IsException(args[i]);
    JSValue result = bad ? JS_EXCEPTION : JS_Call(ctx, init, JS_UNDEFINED, count, args);
    for (int i = 0; i < count; ++i) JS_FreeValue(ctx, args[i]);
    JS_FreeValue(ctx, init);
    if (JS_IsException(result)) return -1;
    JS_FreeValue(ctx, result);
    return 0;
}
#endif
