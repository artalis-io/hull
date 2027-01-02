#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Focused capability and digest controls for the opt-in SubtleCrypto bridge."""
import hashlib
import hmac
from pathlib import Path
import sys

from scheduling import run


if __name__ == "__main__":
    hull = Path(sys.argv[1]).resolve()
    if len(sys.argv) > 2 and sys.argv[2] == "--disabled":
        run(hull, "[]", 'check(typeof crypto === "object" && crypto.subtle === undefined);')
        print("WEB_SUBTLE_DISABLED_PASS")
        raise SystemExit(0)
    run(hull, "[]", '''
    let denied = false;
    try { await crypto.subtle.digest("SHA-256", new Uint8Array()); }
    catch (e) { denied = e instanceof TypeError; }
    check(denied);
    ''')
    sha256 = hashlib.sha256(b"abc").hexdigest()
    sha512 = hashlib.sha512(b"abc").hexdigest()
    hmac_sha256 = hmac.new(b"key", b"abc", hashlib.sha256).hexdigest()
    pbkdf2_sha256 = hashlib.pbkdf2_hmac("sha256", b"password", b"salt", 2, 32).hex()
    ikm = bytes([11] * 22)
    salt = bytes(range(13))
    info = bytes(range(240, 250))
    prk = hmac.new(salt, ikm, hashlib.sha256).digest()
    t = b""
    okm = b""
    for counter in range(1, 3):
        t = hmac.new(prk, t + info + bytes([counter]), hashlib.sha256).digest()
        okm += t
    hkdf_sha256 = okm[:42].hex()
    run(hull, '["hull/crypto@1"]', f'''
    const bytes = new Uint8Array([97, 98, 99]);
    const hex = input => Array.from(new Uint8Array(input), x => x.toString(16).padStart(2, "0")).join("");
    check(crypto.subtle instanceof SubtleCrypto &&
        Object.prototype.toString.call(crypto.subtle) === "[object SubtleCrypto]");
    check(hex(await crypto.subtle.digest("SHA-256", bytes)) === "{sha256}");
    check(hex(await crypto.subtle.digest("sha-256", bytes)) === "{sha256}");
    check(hex(await crypto.subtle.digest({{name:"SHA-512"}}, bytes.buffer)) === "{sha512}");
    let rejected = 0;
    for (const [fn, name] of [
        [() => crypto.subtle.digest("SHA-384", bytes), "NotSupportedError"],
        [() => crypto.subtle.digest("SHA-256", "abc"), "TypeError"],
        [() => crypto.subtle.digest.call(null, "SHA-256", bytes), "TypeError"]]) {{
        try {{ await fn(); }} catch (e) {{ if (e.name === name) rejected++; }}
    }}
    check(rejected === 3);
    const source = new Uint8Array(32).fill(7);
    const key = await crypto.subtle.importKey("raw", source, {{name:"AES-GCM"}}, true, ["encrypt"]);
    check(key instanceof CryptoKey && key.type === "secret" && key.extractable);
    check(Object.prototype.toString.call(key) === "[object CryptoKey]");
    check(key.algorithm.name === "AES-GCM" && key.algorithm.length === 256);
    source.fill(0);
    const exported = new Uint8Array(await crypto.subtle.exportKey("raw", key));
    check(exported.length === 32 && exported.every(x => x === 7));
    exported.fill(0);
    check(new Uint8Array(await crypto.subtle.exportKey("raw", key))[0] === 7);
    const jwk = await crypto.subtle.exportKey("jwk", key);
    check(jwk.kty === "oct" && jwk.alg === "A256GCM" && jwk.ext === true);
    const fromJwk = await crypto.subtle.importKey("jwk", jwk, "AES-GCM", true, ["encrypt"]);
    check(new Uint8Array(await crypto.subtle.exportKey("raw", fromJwk))[0] === 7);
    const locked = await crypto.subtle.importKey("raw", new Uint8Array(32), "AES-GCM", false, ["decrypt"]);
    try {{ await crypto.subtle.exportKey("raw", locked); }}
    catch (e) {{ check(e.name === "InvalidAccessError"); rejected++; }}
    try {{ await crypto.subtle.importKey("raw", new Uint8Array(16), "AES-GCM", true, ["encrypt"]); }}
    catch (e) {{ check(e.name === "DataError"); rejected++; }}
    const repeated = await crypto.subtle.importKey("raw", new Uint8Array(32),
        "AES-GCM", true, ["encrypt", "decrypt", "encrypt"]);
    check(repeated.usages.join() === "encrypt,decrypt");
    check(rejected === 5);
    try {{ await crypto.subtle.importKey("jwk", {{...jwk, k:"!"}}, "AES-GCM", true, ["encrypt"]); }}
    catch (e) {{ check(e.name === "DataError"); rejected++; }}
    try {{ await crypto.subtle.importKey("jwk", {{...jwk, key_ops:["decrypt"]}},
        "AES-GCM", true, ["encrypt"]); }}
    catch (e) {{ check(e.name === "DataError"); rejected++; }}
    check(rejected === 7);
    const macKey = await crypto.subtle.importKey("raw", new Uint8Array([107,101,121]),
        {{name:"HMAC",hash:"SHA-256"}}, false, ["sign","verify"]);
    const signature = new Uint8Array(await crypto.subtle.sign("HMAC", macKey, bytes));
    check(hex(signature) === "{hmac_sha256}");
    check(hex(await crypto.subtle.sign("hmac", macKey, bytes)) === "{hmac_sha256}");
    check(await crypto.subtle.verify({{name:"HMAC"}}, macKey, signature, bytes));
    signature[0] ^= 1;
    check(!(await crypto.subtle.verify("HMAC", macKey, signature, bytes)));
    check((await crypto.subtle.verify("HMAC", macKey, new Uint8Array(31), bytes)) === false);
    check((await crypto.subtle.verify("HMAC", macKey, new Uint8Array(33), bytes)) === false);
    check((await crypto.subtle.verify("HMAC", macKey, new Uint8Array(65536), bytes)) === false);
    try {{ await crypto.subtle.verify("HMAC", macKey, new Uint8Array(65537), bytes); }}
    catch (e) {{ check(e.name === "OperationError"); rejected++; }}
    try {{ await crypto.subtle.sign("AES-GCM", macKey, bytes); }}
    catch (e) {{ check(e.name === "InvalidAccessError"); rejected++; }}
    check(rejected === 9);
    const aes = await crypto.subtle.importKey("raw", new Uint8Array(32), "AES-GCM", false,
        ["encrypt", "decrypt"]);
    const params = {{name:"AES-GCM", iv:new Uint8Array(12), additionalData:new Uint8Array([9])}};
    const sealed = new Uint8Array(await crypto.subtle.encrypt(params, aes, bytes));
    check(sealed.length === bytes.length + 16);
    const opened = new Uint8Array(await crypto.subtle.decrypt(params, aes, sealed));
    check(opened.length === bytes.length && opened.every((x, i) => x === bytes[i]));
    sealed[0] ^= 1;
    try {{ await crypto.subtle.decrypt(params, aes, sealed); }}
    catch (e) {{ check(e.name === "OperationError"); rejected++; }}
    try {{ await crypto.subtle.encrypt({{name:"AES-GCM", iv:new Uint8Array(8)}}, aes, bytes); }}
    catch (e) {{ check(e.name === "OperationError"); rejected++; }}
    try {{ await crypto.subtle.encrypt({{name:"AES-GCM", iv:new Uint8Array(12), tagLength:96}}, aes, bytes); }}
    catch (e) {{ check(e.name === "OperationError"); rejected++; }}
    check(rejected === 12);
    const password = await crypto.subtle.importKey("raw", new Uint8Array([112,97,115,115,119,111,114,100]),
        "PBKDF2", false, ["deriveBits", "deriveKey"]);
    const pbkdf = {{name:"PBKDF2", hash:"SHA-256", salt:new Uint8Array([115,97,108,116]), iterations:2}};
    check(hex(await crypto.subtle.deriveBits(pbkdf, password, 256)) === "{pbkdf2_sha256}");
    const derived = await crypto.subtle.deriveKey(pbkdf, password,
        {{name:"AES-GCM", length:256}}, true, ["encrypt"]);
    check(hex(await crypto.subtle.exportKey("raw", derived)) === "{pbkdf2_sha256}");
    try {{ await crypto.subtle.deriveBits({{...pbkdf, iterations:0}}, password, 256); }}
    catch (e) {{ check(e.name === "OperationError"); rejected++; }}
    const ikm = await crypto.subtle.importKey("raw", new Uint8Array(22).fill(11), "HKDF", false,
        ["deriveBits"]);
    const hkdf = {{name:"HKDF", hash:"SHA-256", salt:Uint8Array.from({list(salt)}),
        info:Uint8Array.from({list(info)})}};
    check(hex(await crypto.subtle.deriveBits(hkdf, ikm, 336)) === "{hkdf_sha256}");
    try {{ await crypto.subtle.deriveBits(hkdf, ikm, 7); }}
    catch (e) {{ check(e.name === "OperationError"); rejected++; }}
    try {{ await crypto.subtle.importKey("raw", new Uint8Array(65537),
        {{name:"HMAC",hash:"SHA-256"}}, false, ["sign"]); }}
    catch (e) {{ check(e.name === "DataError"); rejected++; }}
    try {{ await crypto.subtle.deriveBits({{...hkdf, info:new Uint8Array(65537)}}, ikm, 256); }}
    catch (e) {{ check(e.name === "OperationError"); rejected++; }}
    try {{ await crypto.subtle.sign("HMAC", Object.create(CryptoKey.prototype), bytes); }}
    catch (e) {{ check(e.name === "TypeError"); rejected++; }}
    check(rejected === 17);
    ''')
    empty_digest = hashlib.sha256(b"").hexdigest()
    run(hull, '["hull/crypto@1"]', f'''
    const hex = input => Array.from(new Uint8Array(input), x => x.toString(16).padStart(2, "0")).join("");
    const moved = new Uint8Array([9]);
    const digestAlgorithm = {{get name() {{ moved.buffer.transfer(); return "SHA-256"; }}}};
    check(hex(await crypto.subtle.digest(digestAlgorithm, moved)) === "{empty_digest}");
    const key = await crypto.subtle.importKey("raw", new Uint8Array(32),
        "AES-GCM", false, ["encrypt", "decrypt"]);
    const plaintext = new Uint8Array([1, 2, 3]);
    const iv = new Uint8Array(12);
    const encryptAlgorithm = {{get name() {{ plaintext.buffer.transfer(); return "AES-GCM"; }}, iv}};
    const sealed = await crypto.subtle.encrypt(encryptAlgorithm, key, plaintext);
    check(new Uint8Array(sealed).length === 16);
    check(new Uint8Array(await crypto.subtle.decrypt({{name:"AES-GCM", iv}}, key, sealed)).length === 0);
    const ciphertext = new Uint8Array(sealed);
    const decryptAlgorithm = {{get name() {{ ciphertext.buffer.transfer(); return "AES-GCM"; }}, iv}};
    let refused = false;
    try {{ await crypto.subtle.decrypt(decryptAlgorithm, key, ciphertext); }}
    catch (e) {{ refused = e.name === "OperationError"; }}
    check(refused);
    ''')
    snapshot_digest = hashlib.sha256(b"x" * (1024 * 1024)).hexdigest()
    run(hull, '["hull/crypto@1"]', f'''
    const hex = input => Array.from(new Uint8Array(input), x => x.toString(16).padStart(2, "0")).join("");
    const input = new Uint8Array(1024 * 1024).fill(120);
    let settled = false;
    const pending = crypto.subtle.digest("SHA-256", input);
    pending.then(() => {{ settled = true; }});
    check(!settled);
    input.fill(0);
    await Promise.resolve();
    check(!settled);
    check(hex(await pending) === "{snapshot_digest}");
    const base = await crypto.subtle.importKey("raw", new Uint8Array([112,97,115,115]),
        "PBKDF2", false, ["deriveBits"]);
    const alg = {{name:"PBKDF2", hash:"SHA-256", salt:new Uint8Array([1]), iterations:100000}};
    const first = crypto.subtle.deriveBits(alg, base, 256);
    const second = crypto.subtle.deriveBits(alg, base, 256);
    let overCapacity = false;
    try {{ await crypto.subtle.deriveBits(alg, base, 256); }}
    catch (e) {{ overCapacity = e.name === "OperationError"; }}
    check(overCapacity);
    const [a, b] = await Promise.all([first, second]);
    check(hex(a) === hex(b));
    check(hex(await crypto.subtle.deriveBits(alg, base, 256)) === hex(a));
    let workRefused = false;
    try {{ await crypto.subtle.deriveBits({{...alg, iterations:1000000}}, base, 8192 * 8); }}
    catch (e) {{ workRefused = e.name === "OperationError"; }}
    check(workRefused);
    ''')
    run(hull, '["hull/crypto@1"]', '''
    const retained = [];
    for (let i = 0; i < 16; i++)
        retained.push(await crypto.subtle.importKey("raw", new Uint8Array(65536),
            {name:"HMAC",hash:"SHA-256"}, false, ["sign"]));
    let refused = false;
    try { await crypto.subtle.importKey("raw", new Uint8Array([1]),
        {name:"HMAC",hash:"SHA-256"}, false, ["sign"]); }
    catch (e) { refused = e instanceof RangeError; }
    check(refused && retained.length === 16);
    ''')
    # app.main deliberately does not retain or await the Promise. The CLI
    # drains its pool before VM teardown; the worker must not settle into a
    # destroyed JS runtime or release its accounting while still running.
    run(hull, '["hull/crypto@1"]', '''
    const base = await crypto.subtle.importKey("raw", new Uint8Array([1]),
        "PBKDF2", false, ["deriveBits"]);
    crypto.subtle.deriveBits({name:"PBKDF2", hash:"SHA-256",
        salt:new Uint8Array([2]), iterations:100000}, base, 256);
    ''')
    print("WEB_SUBTLE_FOCUSED_PASS")
