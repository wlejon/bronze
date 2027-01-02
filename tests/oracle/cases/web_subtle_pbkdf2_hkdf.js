// Oracle test: SubtleCrypto PBKDF2 and HKDF (importKey, deriveBits, deriveKey)

(async () => {
    const te = new TextEncoder();

    // 1. PBKDF2 deriveBits (SHA-256)
    const pwKey = await crypto.subtle.importKey(
        "raw",
        te.encode("password"),
        "PBKDF2",
        false,
        ["deriveBits", "deriveKey"]
    );
    const pbkdfBits = await crypto.subtle.deriveBits(
        { name: "PBKDF2", salt: te.encode("salt"), iterations: 1000, hash: "SHA-256" },
        pwKey,
        256
    );
    console.log("pbkdf2-bits:", new Uint8Array(pbkdfBits).toHex());

    // 2. PBKDF2 deriveKey -> AES-GCM round-trip
    const aesKey = await crypto.subtle.deriveKey(
        { name: "PBKDF2", salt: te.encode("aes-salt"), iterations: 100, hash: "SHA-256" },
        pwKey,
        { name: "AES-GCM", length: 256 },
        true,
        ["encrypt", "decrypt"]
    );
    const iv = new Uint8Array(12);
    for (let i = 0; i < 12; i++) iv[i] = i + 1;
    const ct = await crypto.subtle.encrypt({ name: "AES-GCM", iv }, aesKey, te.encode("secret-msg"));
    const pt = await crypto.subtle.decrypt({ name: "AES-GCM", iv }, aesKey, ct);
    console.log("pbkdf2-aes:", aesKey.algorithm.name, aesKey.algorithm.length, new TextDecoder().decode(pt));

    // 3. HKDF deriveBits (RFC 5869 Test Case 1)
    const ikm = Uint8Array.fromHex("0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b");
    const salt = Uint8Array.fromHex("000102030405060708090a0b0c");
    const info = Uint8Array.fromHex("f0f1f2f3f4f5f6f7f8f9");
    const hkdfKey = await crypto.subtle.importKey(
        "raw",
        ikm,
        "HKDF",
        false,
        ["deriveBits", "deriveKey"]
    );
    const okm = await crypto.subtle.deriveBits(
        { name: "HKDF", hash: "SHA-256", salt, info },
        hkdfKey,
        42 * 8
    );
    console.log("hkdf-rfc5869:", new Uint8Array(okm).toHex());

    // 4. HKDF deriveKey -> HMAC sign & verify
    const hmacKey = await crypto.subtle.deriveKey(
        { name: "HKDF", hash: "SHA-256", salt, info },
        hkdfKey,
        { name: "HMAC", hash: "SHA-256", length: 256 },
        false,
        ["sign", "verify"]
    );
    const msg = te.encode("authenticate me");
    const sig = await crypto.subtle.sign("HMAC", hmacKey, msg);
    const verified = await crypto.subtle.verify("HMAC", hmacKey, sig, msg);
    console.log("hkdf-hmac:", hmacKey.algorithm.name, verified, new Uint8Array(sig).toHex());

    // 5. Error checks
    let extErr = "";
    try {
        await crypto.subtle.importKey("raw", ikm, "PBKDF2", true, ["deriveBits"]);
    } catch (e) {
        extErr = e.name;
    }
    let iterErr = "";
    try {
        await crypto.subtle.deriveBits(
            { name: "PBKDF2", salt, iterations: 0, hash: "SHA-256" },
            pwKey,
            128
        );
    } catch (e) {
        iterErr = e.name;
    }
    console.log("kdf-errs:", extErr, iterErr);
    // 6. Upper-bound checks on bit lengths (must reject cleanly, never UB/abort)
    const catchName = async (fn) => { try { await fn(); return "ok"; } catch (e) { return e.name; } };
    const genBig = await catchName(() => crypto.subtle.generateKey({ name: "HMAC", hash: "SHA-256", length: 1e30 }, true, ["sign"]));
    const bitsBig = await catchName(() => crypto.subtle.deriveBits({ name: "HKDF", hash: "SHA-256", salt, info }, hkdfKey, 8e12));
    const keyBig = await catchName(() => crypto.subtle.deriveKey({ name: "HKDF", hash: "SHA-256", salt, info }, hkdfKey, { name: "HMAC", hash: "SHA-256", length: 1e30 }, false, ["sign"]));
    console.log("len-errs:", genBig, bitsBig, keyBig);
})();
