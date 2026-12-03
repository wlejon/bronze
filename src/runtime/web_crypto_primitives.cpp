#include "runtime/web_crypto_primitives.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace bronze::runtime::web_detail {

namespace {

inline uint32_t rotr32(uint32_t x, int n) noexcept { return (x >> n) | (x << (32 - n)); }
inline uint32_t rotl32(uint32_t x, int n) noexcept { return (x << n) | (x >> (32 - n)); }
inline uint64_t rotr64(uint64_t x, int n) noexcept { return (x >> n) | (x << (64 - n)); }

inline uint32_t loadBE32(const uint8_t* p) noexcept {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
inline void storeBE32(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}
inline uint64_t loadBE64(const uint8_t* p) noexcept {
    return (uint64_t(loadBE32(p)) << 32) | uint64_t(loadBE32(p + 4));
}
inline void storeBE64(uint8_t* p, uint64_t v) noexcept {
    storeBE32(p, static_cast<uint32_t>(v >> 32));
    storeBE32(p + 4, static_cast<uint32_t>(v));
}

// ---- SHA-1 -----------------------------------------------------------------

std::vector<uint8_t> sha1(const uint8_t* data, size_t len) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    const uint64_t bitLen = static_cast<uint64_t>(len) * 8u;
    const size_t padLen = ((len + 9 + 63) / 64) * 64;
    std::vector<uint8_t> buf(padLen, 0);
    if (len > 0) std::memcpy(buf.data(), data, len);
    buf[len] = 0x80u;
    storeBE64(buf.data() + padLen - 8, bitLen);

    uint32_t w[80];
    for (size_t off = 0; off < padLen; off += 64) {
        for (int i = 0; i < 16; ++i) w[i] = loadBE32(buf.data() + off + i * 4);
        for (int i = 16; i < 80; ++i) w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            const uint32_t temp = rotl32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rotl32(b, 30); b = a; a = temp;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    std::vector<uint8_t> out(20);
    for (int i = 0; i < 5; ++i) storeBE32(out.data() + i * 4, h[i]);
    return out;
}

// ---- SHA-256 ---------------------------------------------------------------

constexpr uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

std::vector<uint8_t> sha256(const uint8_t* data, size_t len) {
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    const uint64_t bitLen = static_cast<uint64_t>(len) * 8u;
    const size_t padLen = ((len + 9 + 63) / 64) * 64;
    std::vector<uint8_t> buf(padLen, 0);
    if (len > 0) std::memcpy(buf.data(), data, len);
    buf[len] = 0x80u;
    storeBE64(buf.data() + padLen - 8, bitLen);

    uint32_t w[64];
    for (size_t off = 0; off < padLen; off += 64) {
        for (int i = 0; i < 16; ++i) w[i] = loadBE32(buf.data() + off + i * 4);
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = hh + S1 + ch + kSha256K[i] + w[i];
            const uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    std::vector<uint8_t> out(32);
    for (int i = 0; i < 8; ++i) storeBE32(out.data() + i * 4, h[i]);
    return out;
}

// ---- SHA-384 / SHA-512 -----------------------------------------------------

constexpr uint64_t kSha512K[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

std::vector<uint8_t> sha512Family(const uint8_t* data, size_t len, bool is384) {
    uint64_t h[8];
    if (is384) {
        h[0] = 0xcbbb9d5dc1059ed8ULL; h[1] = 0x629a292a367cd507ULL;
        h[2] = 0x9159015a3070dd17ULL; h[3] = 0x152fecd8f70e5939ULL;
        h[4] = 0x67332667ffc00b31ULL; h[5] = 0x8eb44a8768581511ULL;
        h[6] = 0xdb0c2e0d64f98fa7ULL; h[7] = 0x47b5481dbefa4fa4ULL;
    } else {
        h[0] = 0x6a09e667f3bcc908ULL; h[1] = 0xbb67ae8584caa73bULL;
        h[2] = 0x3c6ef372fe94f82bULL; h[3] = 0xa54ff53a5f1d36f1ULL;
        h[4] = 0x510e527fade682d1ULL; h[5] = 0x9b05688c2b3e6c1fULL;
        h[6] = 0x1f83d9abfb41bd6bULL; h[7] = 0x5be0cd19137e2179ULL;
    }
    const uint64_t bitLenLo = static_cast<uint64_t>(len) * 8u;
    const uint64_t bitLenHi = static_cast<uint64_t>(len) >> 61;
    const size_t padLen = ((len + 17 + 127) / 128) * 128;
    std::vector<uint8_t> buf(padLen, 0);
    if (len > 0) std::memcpy(buf.data(), data, len);
    buf[len] = 0x80u;
    storeBE64(buf.data() + padLen - 16, bitLenHi);
    storeBE64(buf.data() + padLen - 8, bitLenLo);

    uint64_t w[80];
    for (size_t off = 0; off < padLen; off += 128) {
        for (int i = 0; i < 16; ++i) w[i] = loadBE64(buf.data() + off + i * 8);
        for (int i = 16; i < 80; ++i) {
            const uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
            const uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint64_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 80; ++i) {
            const uint64_t S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
            const uint64_t ch = (e & f) ^ ((~e) & g);
            const uint64_t t1 = hh + S1 + ch + kSha512K[i] + w[i];
            const uint64_t S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
            const uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint64_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    const int words = is384 ? 6 : 8;
    std::vector<uint8_t> out(static_cast<size_t>(words * 8));
    for (int i = 0; i < words; ++i) storeBE64(out.data() + i * 8, h[i]);
    return out;
}

// ---- AES-128 / 192 / 256 (FIPS 197) ----------------------------------------

constexpr uint8_t kSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};

constexpr uint8_t kInvSbox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d,
};

constexpr uint8_t kRcon[11] = {0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36};

inline uint8_t xtime(uint8_t x) noexcept { return static_cast<uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0u)); }
inline uint8_t gmul(uint8_t a, uint8_t b) noexcept {
    uint8_t p = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1u) p ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return p;
}

struct AesKey {
    int nr = 0;
    uint8_t rk[240]{};

    bool init(const uint8_t* key, size_t keyLen) noexcept {
        if (keyLen != 16 && keyLen != 24 && keyLen != 32) return false;
        const int nk = static_cast<int>(keyLen / 4);
        nr = nk + 6;
        std::memcpy(rk, key, keyLen);
        int i = nk;
        uint8_t temp[4];
        while (i < 4 * (nr + 1)) {
            std::memcpy(temp, rk + (i - 1) * 4, 4);
            if (i % nk == 0) {
                const uint8_t t = temp[0];
                temp[0] = static_cast<uint8_t>(kSbox[temp[1]] ^ kRcon[i / nk]);
                temp[1] = kSbox[temp[2]];
                temp[2] = kSbox[temp[3]];
                temp[3] = kSbox[t];
            } else if (nk > 6 && i % nk == 4) {
                for (int k = 0; k < 4; ++k) temp[k] = kSbox[temp[k]];
            }
            for (int k = 0; k < 4; ++k) rk[i * 4 + k] = rk[(i - nk) * 4 + k] ^ temp[k];
            ++i;
        }
        return true;
    }

    void encryptBlock(const uint8_t in[16], uint8_t out[16]) const noexcept {
        uint8_t s[16];
        for (int i = 0; i < 16; ++i) s[i] = in[i] ^ rk[i];
        for (int r = 1; r <= nr; ++r) {
            uint8_t t[16];
            // SubBytes + ShiftRows
            t[0]  = kSbox[s[0]];  t[1]  = kSbox[s[5]];  t[2]  = kSbox[s[10]]; t[3]  = kSbox[s[15]];
            t[4]  = kSbox[s[4]];  t[5]  = kSbox[s[9]];  t[6]  = kSbox[s[14]]; t[7]  = kSbox[s[3]];
            t[8]  = kSbox[s[8]];  t[9]  = kSbox[s[13]]; t[10] = kSbox[s[2]];  t[11] = kSbox[s[7]];
            t[12] = kSbox[s[12]]; t[13] = kSbox[s[1]];  t[14] = kSbox[s[6]];  t[15] = kSbox[s[11]];
            if (r < nr) {
                for (int c = 0; c < 4; ++c) {
                    const uint8_t a0 = t[c * 4 + 0], a1 = t[c * 4 + 1], a2 = t[c * 4 + 2], a3 = t[c * 4 + 3];
                    const uint8_t xr = a0 ^ a1 ^ a2 ^ a3;
                    s[c * 4 + 0] = a0 ^ xr ^ xtime(a0 ^ a1);
                    s[c * 4 + 1] = a1 ^ xr ^ xtime(a1 ^ a2);
                    s[c * 4 + 2] = a2 ^ xr ^ xtime(a2 ^ a3);
                    s[c * 4 + 3] = a3 ^ xr ^ xtime(a3 ^ a0);
                }
            } else {
                std::memcpy(s, t, 16);
            }
            const uint8_t* kr = rk + r * 16;
            for (int i = 0; i < 16; ++i) s[i] ^= kr[i];
        }
        std::memcpy(out, s, 16);
    }

    void decryptBlock(const uint8_t in[16], uint8_t out[16]) const noexcept {
        uint8_t s[16];
        const uint8_t* kr = rk + nr * 16;
        for (int i = 0; i < 16; ++i) s[i] = in[i] ^ kr[i];
        for (int r = nr - 1; r >= 0; --r) {
            uint8_t t[16];
            // InvShiftRows + InvSubBytes
            t[0]  = kInvSbox[s[0]];  t[1]  = kInvSbox[s[13]]; t[2]  = kInvSbox[s[10]]; t[3]  = kInvSbox[s[7]];
            t[4]  = kInvSbox[s[4]];  t[5]  = kInvSbox[s[1]];  t[6]  = kInvSbox[s[14]]; t[7]  = kInvSbox[s[11]];
            t[8]  = kInvSbox[s[8]];  t[9]  = kInvSbox[s[5]];  t[10] = kInvSbox[s[2]];  t[11] = kInvSbox[s[15]];
            t[12] = kInvSbox[s[12]]; t[13] = kInvSbox[s[9]];  t[14] = kInvSbox[s[6]];  t[15] = kInvSbox[s[3]];
            const uint8_t* k = rk + r * 16;
            for (int i = 0; i < 16; ++i) t[i] ^= k[i];
            if (r > 0) {
                for (int c = 0; c < 4; ++c) {
                    const uint8_t a0 = t[c * 4 + 0], a1 = t[c * 4 + 1], a2 = t[c * 4 + 2], a3 = t[c * 4 + 3];
                    s[c * 4 + 0] = gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9);
                    s[c * 4 + 1] = gmul(a0, 9)  ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13);
                    s[c * 4 + 2] = gmul(a0, 13) ^ gmul(a1, 9)  ^ gmul(a2, 14) ^ gmul(a3, 11);
                    s[c * 4 + 3] = gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9)  ^ gmul(a3, 14);
                }
            } else {
                std::memcpy(s, t, 16);
            }
        }
        std::memcpy(out, s, 16);
    }
};

// ---- GCM GF(2^128) helpers -------------------------------------------------

void gcmMul(const uint8_t x[16], const uint8_t y[16], uint8_t out[16]) noexcept {
    uint64_t vh = loadBE64(y);
    uint64_t vl = loadBE64(y + 8);
    uint64_t zh = 0, zl = 0;
    for (int i = 0; i < 16; ++i) {
        for (int b = 7; b >= 0; --b) {
            if ((x[i] >> b) & 1u) {
                zh ^= vh;
                zl ^= vl;
            }
            const bool lsb = (vl & 1u) != 0;
            vl = (vl >> 1) | (vh << 63);
            vh >>= 1;
            if (lsb) vh ^= 0xE100000000000000ULL;
        }
    }
    storeBE64(out, zh);
    storeBE64(out + 8, zl);
}

void ghashUpdate(const uint8_t h[16], uint8_t y[16], const uint8_t* data, size_t len) noexcept {
    uint8_t blk[16];
    size_t off = 0;
    while (off < len) {
        const size_t n = std::min<size_t>(16, len - off);
        std::memset(blk, 0, 16);
        std::memcpy(blk, data + off, n);
        for (int i = 0; i < 16; ++i) y[i] ^= blk[i];
        gcmMul(y, h, y);
        off += n;
    }
}

void inc32(uint8_t cb[16]) noexcept {
    const uint32_t c = loadBE32(cb + 12) + 1u;
    storeBE32(cb + 12, c);
}

void gctr(const AesKey& aes, const uint8_t icb[16], const uint8_t* in, size_t len,
          uint8_t* out) noexcept {
    uint8_t cb[16];
    std::memcpy(cb, icb, 16);
    uint8_t ks[16];
    size_t off = 0;
    while (off < len) {
        aes.encryptBlock(cb, ks);
        inc32(cb);
        const size_t n = std::min<size_t>(16, len - off);
        for (size_t i = 0; i < n; ++i) out[off + i] = in[off + i] ^ ks[i];
        off += n;
    }
}

void computeJ0(const uint8_t h[16], const uint8_t* iv, size_t ivLen, uint8_t j0[16]) noexcept {
    if (ivLen == 12) {
        std::memcpy(j0, iv, 12);
        j0[12] = 0; j0[13] = 0; j0[14] = 0; j0[15] = 1;
        return;
    }
    std::memset(j0, 0, 16);
    ghashUpdate(h, j0, iv, ivLen);
    uint8_t lenBlk[16]{};
    storeBE64(lenBlk + 8, static_cast<uint64_t>(ivLen) * 8u);
    ghashUpdate(h, j0, lenBlk, 16);
}

bool validGcmTagBytes(size_t tagBytes) noexcept {
    return tagBytes == 4 || tagBytes == 8 || (tagBytes >= 12 && tagBytes <= 16);
}

}  // namespace

size_t hashDigestSize(CryptoHashAlg alg) noexcept {
    switch (alg) {
        case CryptoHashAlg::Sha1: return 20;
        case CryptoHashAlg::Sha256: return 32;
        case CryptoHashAlg::Sha384: return 48;
        case CryptoHashAlg::Sha512: return 64;
    }
    return 32;
}

size_t hashBlockSize(CryptoHashAlg alg) noexcept {
    return (alg == CryptoHashAlg::Sha384 || alg == CryptoHashAlg::Sha512) ? 128 : 64;
}

std::vector<uint8_t> computeHash(CryptoHashAlg alg, const uint8_t* data, size_t len) {
    switch (alg) {
        case CryptoHashAlg::Sha1: return sha1(data, len);
        case CryptoHashAlg::Sha256: return sha256(data, len);
        case CryptoHashAlg::Sha384: return sha512Family(data, len, /*is384=*/true);
        case CryptoHashAlg::Sha512: return sha512Family(data, len, /*is384=*/false);
    }
    return {};
}

std::vector<uint8_t> computeHmac(CryptoHashAlg alg, const uint8_t* key, size_t keyLen,
                                 const uint8_t* msg, size_t msgLen) {
    const size_t bs = hashBlockSize(alg);
    std::vector<uint8_t> k0(bs, 0);
    if (keyLen > bs) {
        const auto hk = computeHash(alg, key, keyLen);
        std::memcpy(k0.data(), hk.data(), hk.size());
    } else if (keyLen > 0) {
        std::memcpy(k0.data(), key, keyLen);
    }
    std::vector<uint8_t> inner(bs + msgLen);
    for (size_t i = 0; i < bs; ++i) inner[i] = k0[i] ^ 0x36u;
    if (msgLen > 0) std::memcpy(inner.data() + bs, msg, msgLen);
    const auto innerHash = computeHash(alg, inner.data(), inner.size());

    std::vector<uint8_t> outer(bs + innerHash.size());
    for (size_t i = 0; i < bs; ++i) outer[i] = k0[i] ^ 0x5Cu;
    std::memcpy(outer.data() + bs, innerHash.data(), innerHash.size());
    return computeHash(alg, outer.data(), outer.size());
}

bool constantTimeEqual(const uint8_t* a, const uint8_t* b, size_t len) noexcept {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

bool aesCbcEncrypt(const uint8_t* key, size_t keyLen, const uint8_t iv[16],
                   const uint8_t* plain, size_t plainLen, std::vector<uint8_t>& out) {
    AesKey aes;
    if (!aes.init(key, keyLen)) return false;
    const size_t pad = 16 - (plainLen % 16);
    const size_t total = plainLen + pad;
    out.resize(total);
    uint8_t prev[16];
    std::memcpy(prev, iv, 16);
    uint8_t blk[16];
    for (size_t off = 0; off < total; off += 16) {
        for (size_t i = 0; i < 16; ++i) {
            const uint8_t p = (off + i < plainLen) ? plain[off + i] : static_cast<uint8_t>(pad);
            blk[i] = p ^ prev[i];
        }
        aes.encryptBlock(blk, out.data() + off);
        std::memcpy(prev, out.data() + off, 16);
    }
    return true;
}

bool aesCbcDecrypt(const uint8_t* key, size_t keyLen, const uint8_t iv[16],
                   const uint8_t* cipher, size_t cipherLen, std::vector<uint8_t>& out) {
    AesKey aes;
    if (!aes.init(key, keyLen) || cipherLen == 0 || (cipherLen % 16) != 0) return false;
    std::vector<uint8_t> tmp(cipherLen);
    uint8_t prev[16];
    std::memcpy(prev, iv, 16);
    uint8_t blk[16];
    for (size_t off = 0; off < cipherLen; off += 16) {
        aes.decryptBlock(cipher + off, blk);
        for (size_t i = 0; i < 16; ++i) tmp[off + i] = blk[i] ^ prev[i];
        std::memcpy(prev, cipher + off, 16);
    }
    const uint8_t pad = tmp.back();
    uint8_t bad = (pad == 0 || pad > 16) ? 1u : 0u;
    const size_t check = bad ? 0 : pad;
    for (size_t i = 0; i < 16; ++i) {
        const size_t idx = cipherLen - 1 - i;
        if (i < check) bad |= static_cast<uint8_t>(tmp[idx] ^ pad);
    }
    if (bad != 0) return false;
    tmp.resize(cipherLen - pad);
    out = std::move(tmp);
    return true;
}

bool aesGcmEncrypt(const uint8_t* key, size_t keyLen, const uint8_t* iv, size_t ivLen,
                   const uint8_t* aad, size_t aadLen, const uint8_t* plain, size_t plainLen,
                   size_t tagBytes, std::vector<uint8_t>& out) {
    AesKey aes;
    if (!aes.init(key, keyLen) || ivLen == 0 || !validGcmTagBytes(tagBytes)) return false;
    uint8_t zero[16]{};
    uint8_t h[16];
    aes.encryptBlock(zero, h);
    uint8_t j0[16];
    computeJ0(h, iv, ivLen, j0);

    out.resize(plainLen + tagBytes);
    uint8_t icb[16];
    std::memcpy(icb, j0, 16);
    inc32(icb);
    if (plainLen > 0) gctr(aes, icb, plain, plainLen, out.data());

    uint8_t s[16]{};
    if (aadLen > 0) ghashUpdate(h, s, aad, aadLen);
    if (plainLen > 0) ghashUpdate(h, s, out.data(), plainLen);
    uint8_t lenBlk[16];
    storeBE64(lenBlk, static_cast<uint64_t>(aadLen) * 8u);
    storeBE64(lenBlk + 8, static_cast<uint64_t>(plainLen) * 8u);
    ghashUpdate(h, s, lenBlk, 16);

    uint8_t fullTag[16];
    gctr(aes, j0, s, 16, fullTag);
    std::memcpy(out.data() + plainLen, fullTag, tagBytes);
    return true;
}

bool aesGcmDecrypt(const uint8_t* key, size_t keyLen, const uint8_t* iv, size_t ivLen,
                   const uint8_t* aad, size_t aadLen, const uint8_t* cipherWithTag,
                   size_t cipherWithTagLen, size_t tagBytes, std::vector<uint8_t>& out) {
    AesKey aes;
    if (!aes.init(key, keyLen) || ivLen == 0 || !validGcmTagBytes(tagBytes) ||
        cipherWithTagLen < tagBytes) {
        return false;
    }
    const size_t ctLen = cipherWithTagLen - tagBytes;
    const uint8_t* tag = cipherWithTag + ctLen;

    uint8_t zero[16]{};
    uint8_t h[16];
    aes.encryptBlock(zero, h);
    uint8_t j0[16];
    computeJ0(h, iv, ivLen, j0);

    uint8_t s[16]{};
    if (aadLen > 0) ghashUpdate(h, s, aad, aadLen);
    if (ctLen > 0) ghashUpdate(h, s, cipherWithTag, ctLen);
    uint8_t lenBlk[16];
    storeBE64(lenBlk, static_cast<uint64_t>(aadLen) * 8u);
    storeBE64(lenBlk + 8, static_cast<uint64_t>(ctLen) * 8u);
    ghashUpdate(h, s, lenBlk, 16);

    uint8_t expectedTag[16];
    gctr(aes, j0, s, 16, expectedTag);
    if (!constantTimeEqual(expectedTag, tag, tagBytes)) return false;

    out.resize(ctLen);
    uint8_t icb[16];
    std::memcpy(icb, j0, 16);
    inc32(icb);
    if (ctLen > 0) gctr(aes, icb, cipherWithTag, ctLen, out.data());
    return true;
}

bool pbkdf2Hmac(CryptoHashAlg alg, const uint8_t* password, size_t passwordLen, const uint8_t* salt,
                size_t saltLen, uint32_t iterations, size_t dkLen, std::vector<uint8_t>& out) {
    if (iterations == 0) return false;
    out.clear();
    if (dkLen == 0) return true;
    const size_t hLen = hashDigestSize(alg);
    if (hLen == 0) return false;
    const size_t blocks = (dkLen + hLen - 1) / hLen;
    if (blocks > 0xFFFFFFFFull) return false;

    out.reserve(dkLen);
    std::vector<uint8_t> saltBlock(saltLen + 4);
    if (saltLen > 0) std::memcpy(saltBlock.data(), salt, saltLen);

    for (uint32_t blockIdx = 1; blockIdx <= static_cast<uint32_t>(blocks); ++blockIdx) {
        saltBlock[saltLen + 0] = static_cast<uint8_t>((blockIdx >> 24) & 0xFFu);
        saltBlock[saltLen + 1] = static_cast<uint8_t>((blockIdx >> 16) & 0xFFu);
        saltBlock[saltLen + 2] = static_cast<uint8_t>((blockIdx >> 8) & 0xFFu);
        saltBlock[saltLen + 3] = static_cast<uint8_t>(blockIdx & 0xFFu);

        std::vector<uint8_t> u =
            computeHmac(alg, password, passwordLen, saltBlock.data(), saltBlock.size());
        std::vector<uint8_t> t = u;
        for (uint32_t it = 1; it < iterations; ++it) {
            u = computeHmac(alg, password, passwordLen, u.data(), u.size());
            for (size_t j = 0; j < hLen; ++j) t[j] ^= u[j];
        }
        const size_t take = std::min(hLen, dkLen - out.size());
        out.insert(out.end(), t.begin(), t.begin() + static_cast<std::ptrdiff_t>(take));
    }
    return true;
}

bool hkdfDerive(CryptoHashAlg alg, const uint8_t* ikm, size_t ikmLen, const uint8_t* salt,
                size_t saltLen, const uint8_t* info, size_t infoLen, size_t okmLen,
                std::vector<uint8_t>& out) {
    const size_t hLen = hashDigestSize(alg);
    if (hLen == 0) return false;
    const size_t maxOkm = 255u * hLen;
    if (okmLen > maxOkm) return false;
    out.clear();
    if (okmLen == 0) return true;

    std::vector<uint8_t> zeroSalt;
    const uint8_t* extractKey = salt;
    size_t extractKeyLen = saltLen;
    if (extractKeyLen == 0) {
        zeroSalt.assign(hLen, 0u);
        extractKey = zeroSalt.data();
        extractKeyLen = hLen;
    }
    const std::vector<uint8_t> prk = computeHmac(alg, extractKey, extractKeyLen, ikm, ikmLen);

    out.reserve(okmLen);
    std::vector<uint8_t> tPrev;
    std::vector<uint8_t> buf;
    const size_t n = (okmLen + hLen - 1) / hLen;
    for (size_t i = 1; i <= n; ++i) {
        buf.clear();
        buf.reserve(tPrev.size() + infoLen + 1);
        buf.insert(buf.end(), tPrev.begin(), tPrev.end());
        if (infoLen > 0) buf.insert(buf.end(), info, info + infoLen);
        buf.push_back(static_cast<uint8_t>(i));
        tPrev = computeHmac(alg, prk.data(), prk.size(), buf.data(), buf.size());
        const size_t take = std::min(hLen, okmLen - out.size());
        out.insert(out.end(), tPrev.begin(), tPrev.begin() + static_cast<std::ptrdiff_t>(take));
    }
    return true;
}

}  // namespace bronze::runtime::web_detail
