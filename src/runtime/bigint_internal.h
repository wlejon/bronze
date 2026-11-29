#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "runtime/value.h"

namespace bronze::runtime::bigint_detail {

constexpr size_t kFastLimbs = 16;

#if defined(__GNUC__) || defined(__clang__)
#define BRONZE_BIGINT_NOINLINE [[gnu::noinline]]
#else
#define BRONZE_BIGINT_NOINLINE
#endif

Value rtMakeBigIntFromLimbs(const uint64_t* limbs, size_t n, bool negative);

bool fastDivModSmall(bool wantDiv, const uint64_t* a, size_t an, bool aneg,
                     const uint64_t* b, size_t bn, bool bneg, Value& out);

inline int cmpMag(const uint64_t* a, size_t an, const uint64_t* b, size_t bn) noexcept {
    if (an != bn) return an < bn ? -1 : 1;
    for (size_t i = an; i-- > 0;) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    }
    return 0;
}

// Requires |a| >= |b|.
inline size_t subMag(const uint64_t* a, size_t an, const uint64_t* b, size_t bn, uint64_t* out) noexcept {
    uint64_t borrow = 0;
    for (size_t i = 0; i < an; ++i) {
        const uint64_t av = a[i];
        const uint64_t bv = i < bn ? b[i] : 0;
        const uint64_t sub = bv + borrow;
        const uint64_t c1 = sub < bv ? 1ULL : 0ULL;
        const uint64_t diff = av - sub;
        const uint64_t c2 = av < sub ? 1ULL : 0ULL;
        out[i] = diff;
        borrow = c1 | c2;
    }
    size_t n = an;
    while (n > 0 && out[n - 1] == 0) --n;
    return n;
}

inline void mul64(uint64_t a, uint64_t b, uint64_t& hi, uint64_t& lo) noexcept {
#if defined(__SIZEOF_INT128__)
    const unsigned __int128 p = static_cast<unsigned __int128>(a) * b;
    lo = static_cast<uint64_t>(p);
    hi = static_cast<uint64_t>(p >> 64);
#else
    const uint64_t aLo = a & 0xFFFFFFFFULL, aHi = a >> 32;
    const uint64_t bLo = b & 0xFFFFFFFFULL, bHi = b >> 32;
    const uint64_t p00 = aLo * bLo, p01 = aLo * bHi, p10 = aHi * bLo, p11 = aHi * bHi;
    const uint64_t mid = (p00 >> 32) + (p01 & 0xFFFFFFFFULL) + (p10 & 0xFFFFFFFFULL);
    lo = (p00 & 0xFFFFFFFFULL) | (mid << 32);
    hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
#endif
}

inline void divmod128(uint64_t hi, uint64_t lo, uint64_t d, uint64_t& q, uint64_t& r) noexcept {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    __asm__("divq %4" : "=a"(q), "=d"(r) : "a"(lo), "d"(hi), "rm"(d));
#elif defined(__SIZEOF_INT128__)
    const unsigned __int128 n = (static_cast<unsigned __int128>(hi) << 64) | lo;
    q = static_cast<uint64_t>(n / d);
    r = static_cast<uint64_t>(n % d);
#else
    uint64_t rem = hi % d, quot = 0;
    for (int bit = 63; bit >= 0; --bit) {
        const uint64_t topBit = rem >> 63;
        rem = (rem << 1) | ((lo >> bit) & 1ULL);
        if (topBit || rem >= d) {
            rem -= d;
            quot |= (1ULL << bit);
        }
    }
    q = quot;
    r = rem;
#endif
}

inline size_t shiftLeftSmall(const uint64_t* a, size_t an, uint32_t bits, uint64_t* out) noexcept {
    if (an == 0) return 0;
    const size_t limbShift = bits / 64;
    const uint32_t bitShift = bits % 64;
    for (size_t i = 0; i < limbShift; ++i) out[i] = 0;
    size_t total = limbShift + an;
    if (bitShift == 0) {
        std::memcpy(out + limbShift, a, an * sizeof(uint64_t));
        return total;
    }
    uint64_t carry = 0;
    for (size_t i = 0; i < an; ++i) {
        out[limbShift + i] = (a[i] << bitShift) | carry;
        carry = a[i] >> (64 - bitShift);
    }
    if (carry) {
        out[total++] = carry;
    }
    return total;
}

inline size_t shiftRightSmall(const uint64_t* a, size_t an, uint32_t bits, uint64_t* out) noexcept {
    const size_t limbShift = bits / 64;
    if (limbShift >= an) return 0;
    const uint32_t bitShift = bits % 64;
    const size_t remLen = an - limbShift;
    if (bitShift == 0) {
        std::memcpy(out, a + limbShift, remLen * sizeof(uint64_t));
        return remLen;
    }
    const uint32_t invShift = 64 - bitShift;
    for (size_t i = 0; i + 1 < remLen; ++i) {
        out[i] = (a[limbShift + i] >> bitShift) | (a[limbShift + i + 1] << invShift);
    }
    out[remLen - 1] = a[an - 1] >> bitShift;
    size_t n = remLen;
    while (n > 0 && out[n - 1] == 0) --n;
    return n;
}

}  // namespace bronze::runtime::bigint_detail
