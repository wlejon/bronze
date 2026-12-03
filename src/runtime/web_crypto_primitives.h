#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace bronze::runtime::web_detail {

enum class CryptoHashAlg : uint8_t {
    Sha1 = 0,
    Sha256 = 1,
    Sha384 = 2,
    Sha512 = 3,
};

size_t hashDigestSize(CryptoHashAlg alg) noexcept;
size_t hashBlockSize(CryptoHashAlg alg) noexcept;
std::vector<uint8_t> computeHash(CryptoHashAlg alg, const uint8_t* data, size_t len);
std::vector<uint8_t> computeHmac(CryptoHashAlg alg, const uint8_t* key, size_t keyLen,
                                 const uint8_t* msg, size_t msgLen);
bool constantTimeEqual(const uint8_t* a, const uint8_t* b, size_t len) noexcept;

// AES-128 / AES-192 / AES-256 (keyLen must be 16, 24, or 32).
bool aesCbcEncrypt(const uint8_t* key, size_t keyLen, const uint8_t iv[16],
                   const uint8_t* plain, size_t plainLen, std::vector<uint8_t>& out);
bool aesCbcDecrypt(const uint8_t* key, size_t keyLen, const uint8_t iv[16],
                   const uint8_t* cipher, size_t cipherLen, std::vector<uint8_t>& out);

// AES-GCM (tagBytes in {4, 8, 12, 13, 14, 15, 16}; ivLen >= 1).
bool aesGcmEncrypt(const uint8_t* key, size_t keyLen, const uint8_t* iv, size_t ivLen,
                   const uint8_t* aad, size_t aadLen, const uint8_t* plain, size_t plainLen,
                   size_t tagBytes, std::vector<uint8_t>& out);
bool aesGcmDecrypt(const uint8_t* key, size_t keyLen, const uint8_t* iv, size_t ivLen,
                   const uint8_t* aad, size_t aadLen, const uint8_t* cipherWithTag,
                   size_t cipherWithTagLen, size_t tagBytes, std::vector<uint8_t>& out);

// PBKDF2-HMAC (RFC 8018) and HKDF (RFC 5869).
bool pbkdf2Hmac(CryptoHashAlg alg, const uint8_t* password, size_t passwordLen, const uint8_t* salt,
                size_t saltLen, uint32_t iterations, size_t dkLen, std::vector<uint8_t>& out);
bool hkdfDerive(CryptoHashAlg alg, const uint8_t* ikm, size_t ikmLen, const uint8_t* salt,
                size_t saltLen, const uint8_t* info, size_t infoLen, size_t okmLen,
                std::vector<uint8_t>& out);

}  // namespace bronze::runtime::web_detail
