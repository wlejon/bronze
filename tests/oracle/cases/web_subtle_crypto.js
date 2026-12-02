// WinterCG Web Crypto: Crypto, CryptoKey, SubtleCrypto (SHA, HMAC, AES-CBC, AES-GCM, raw/JWK)

function toHex(buf) {
  const bytes = new Uint8Array(buf);
  let s = "";
  for (let i = 0; i < bytes.length; i++) {
    s += bytes[i].toString(16).padStart(2, "0");
  }
  return s;
}

async function main() {
  const te = new TextEncoder();
  const td = new TextDecoder();

  // 1. Class & illegal constructor checks
  console.log(
    "crypto_types",
    crypto instanceof Crypto,
    crypto.subtle instanceof SubtleCrypto
  );
  let illegalCount = 0;
  for (const C of [Crypto, SubtleCrypto, CryptoKey]) {
    try {
      new C();
    } catch (e) {
      if (e instanceof TypeError) illegalCount++;
    }
  }
  console.log("illegal_ctors", illegalCount);

  // 2. SHA-1, SHA-256, SHA-384, SHA-512 known test vectors ("abc")
  const abc = te.encode("abc");
  for (const alg of ["SHA-1", "SHA-256", "SHA-384", "SHA-512"]) {
    const d = await crypto.subtle.digest(alg, abc);
    console.log("digest", alg, toHex(d));
  }
  // Case-insensitive & object-form algorithm
  const dObj = await crypto.subtle.digest({ name: "sha-256" }, te.encode(""));
  console.log("digest_empty", toHex(dObj));

  // 3. HMAC importKey (raw), sign, verify (valid + tampered), exportKey (raw + jwk)
  const hmacRawKey = te.encode("secret-hmac-key-0123456789abcdef");
  const hmacKey = await crypto.subtle.importKey(
    "raw",
    hmacRawKey,
    { name: "HMAC", hash: "SHA-256" },
    true,
    ["sign", "verify"]
  );
  console.log(
    "hmac_key",
    hmacKey instanceof CryptoKey,
    hmacKey.type,
    hmacKey.extractable,
    hmacKey.algorithm.name,
    hmacKey.algorithm.hash.name,
    hmacKey.usages.join(",")
  );
  const msg = te.encode("hello subtle crypto");
  const sig = await crypto.subtle.sign("HMAC", hmacKey, msg);
  const okSig = await crypto.subtle.verify("HMAC", hmacKey, sig, msg);
  const tamperedSig = new Uint8Array(sig.slice(0));
  tamperedSig[0] ^= 0xff;
  const badSig = await crypto.subtle.verify("HMAC", hmacKey, tamperedSig, msg);
  console.log("hmac_sv", toHex(sig), okSig, badSig);

  const exportedRaw = await crypto.subtle.exportKey("raw", hmacKey);
  const exportedJwk = await crypto.subtle.exportKey("jwk", hmacKey);
  console.log(
    "hmac_export",
    toHex(exportedRaw) === toHex(hmacRawKey),
    exportedJwk.kty,
    exportedJwk.alg,
    exportedJwk.ext
  );
  const reimportedJwk = await crypto.subtle.importKey(
    "jwk",
    exportedJwk,
    { name: "HMAC", hash: "SHA-256" },
    false,
    ["verify"]
  );
  console.log("hmac_jwk_verify", await crypto.subtle.verify("HMAC", reimportedJwk, sig, msg));

  // Non-extractable key must reject exportKey with InvalidAccessError
  let nonExtName = "";
  try {
    await crypto.subtle.exportKey("raw", reimportedJwk);
  } catch (e) {
    nonExtName = e.name;
  }
  console.log("non_extractable", nonExtName);

  // 4. AES-CBC (128-bit & 256-bit) encrypt/decrypt + bad-padding rejection
  const aesKeyBytes = new Uint8Array(32);
  for (let i = 0; i < 32; i++) aesKeyBytes[i] = i;
  const cbcIv = new Uint8Array(16);
  for (let i = 0; i < 16; i++) cbcIv[i] = 0xa0 + i;
  const cbcKey = await crypto.subtle.importKey(
    "raw",
    aesKeyBytes,
    { name: "AES-CBC" },
    true,
    ["encrypt", "decrypt"]
  );
  const plain = te.encode("AES-CBC deterministic plaintext check 1234567890!");
  const cbcCt = await crypto.subtle.encrypt({ name: "AES-CBC", iv: cbcIv }, cbcKey, plain);
  const cbcPt = await crypto.subtle.decrypt({ name: "AES-CBC", iv: cbcIv }, cbcKey, cbcCt);
  console.log("aes_cbc", toHex(cbcCt), td.decode(cbcPt) === td.decode(plain));

  const badCbc = new Uint8Array(cbcCt.slice(0));
  badCbc[badCbc.length - 1] ^= 1;
  let cbcTamperName = "";
  try {
    await crypto.subtle.decrypt({ name: "AES-CBC", iv: cbcIv }, cbcKey, badCbc);
  } catch (e) {
    cbcTamperName = e.name;
  }
  console.log("aes_cbc_tamper", cbcTamperName);

  // 5. AES-GCM (128-bit) encrypt/decrypt with AAD + tag tamper rejection
  const gcmKeyBytes = aesKeyBytes.subarray(0, 16);
  const gcmIv = new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12]);
  const aad = te.encode("associated-header");
  const gcmKey = await crypto.subtle.importKey(
    "raw",
    gcmKeyBytes,
    { name: "AES-GCM" },
    true,
    ["encrypt", "decrypt"]
  );
  const gcmCt = await crypto.subtle.encrypt(
    { name: "AES-GCM", iv: gcmIv, additionalData: aad, tagLength: 128 },
    gcmKey,
    plain
  );
  const gcmPt = await crypto.subtle.decrypt(
    { name: "AES-GCM", iv: gcmIv, additionalData: aad, tagLength: 128 },
    gcmKey,
    gcmCt
  );
  console.log("aes_gcm", toHex(gcmCt), td.decode(gcmPt) === td.decode(plain));

  const badGcm = new Uint8Array(gcmCt.slice(0));
  badGcm[badGcm.length - 1] ^= 1;
  let gcmTamperName = "";
  try {
    await crypto.subtle.decrypt(
      { name: "AES-GCM", iv: gcmIv, additionalData: aad, tagLength: 128 },
      gcmKey,
      badGcm
    );
  } catch (e) {
    gcmTamperName = e.name;
  }
  console.log("aes_gcm_tamper", gcmTamperName);

  // 6. generateKey (HMAC + AES-GCM) round-trip
  const genAes = await crypto.subtle.generateKey(
    { name: "AES-GCM", length: 256 },
    true,
    ["encrypt", "decrypt"]
  );
  const genCt = await crypto.subtle.encrypt({ name: "AES-GCM", iv: gcmIv }, genAes, abc);
  const genPt = await crypto.subtle.decrypt({ name: "AES-GCM", iv: gcmIv }, genAes, genCt);
  console.log("gen_aes", genAes.algorithm.length, td.decode(genPt));

  // 7. Errors must reject asynchronously (NEVER throw synchronously)
  let syncThrew = false;
  let asyncRejName = "";
  try {
    const p = crypto.subtle.digest("MD5-UNSUPPORTED", abc);
    try {
      await p;
    } catch (e) {
      asyncRejName = e.name;
    }
  } catch (e) {
    syncThrew = true;
  }
  console.log("async_err_only", syncThrew, asyncRejName);
}

main();
