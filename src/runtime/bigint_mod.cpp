// Small multi-limb BigInt division and modular reduction (Knuth Algorithm D,
// cached shiftless Barrett, and zero-cache pseudo-Mersenne fast paths for
// 2^256 - c and 2^255 - c).

#include "runtime/bigint_internal.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <utility>

namespace bronze::runtime::bigint_detail {

namespace {

constexpr size_t kBarrettMaxLimbs = 4;

struct BarrettEntry {
    uint32_t bn = 0;
    uint64_t mod[kBarrettMaxLimbs]{};
    uint64_t mu[kBarrettMaxLimbs + 1]{};
};

thread_local BarrettEntry t_barrett[4];
thread_local uint32_t t_barrettNext = 0;

BRONZE_BIGINT_NOINLINE void knuthDivMod(const uint64_t* a, size_t an, const uint64_t* b, size_t bn,
                                        uint64_t* qOut, size_t& qLen, uint64_t* rOut, size_t& rLen) noexcept {
    const uint32_t shift = static_cast<uint32_t>(std::countl_zero(b[bn - 1]));
    uint64_t vBuf[kFastLimbs];
    const uint64_t* vp = b;
    if (shift != 0) {
        shiftLeftSmall(b, bn, shift, vBuf);
        vp = vBuf;
    }
    uint64_t u[kFastLimbs + 2];
    const size_t uLen = shift != 0 ? shiftLeftSmall(a, an, shift, u)
                                   : (std::memcpy(u, a, an * sizeof(uint64_t)), an);
    u[uLen] = 0;
    u[uLen + 1] = 0;
    const size_t n = bn;
    const size_t m = uLen >= n ? uLen - n : 0;
    const uint64_t vHigh = vp[n - 1];
    const uint64_t vNext = vp[n - 2];

    for (size_t j = m + 1; j-- > 0;) {
        uint64_t qhat = 0;
        uint64_t rhat = 0;
        const uint64_t ujn = u[j + n];
        const uint64_t ujn1 = u[j + n - 1];
        if (ujn >= vHigh) {
            qhat = UINT64_MAX;
            uint64_t hi = 0, lo = 0;
            mul64(qhat, vHigh, hi, lo);
            const uint64_t rLo = ujn1 - lo;
            const uint64_t borrow = ujn1 < lo ? 1ULL : 0ULL;
            if (ujn - hi - borrow == 0) {
                rhat = rLo;
                goto check_qhat;
            }
            goto mul_sub;
        }
        divmod128(ujn, ujn1, vHigh, qhat, rhat);
    check_qhat:
        {
            const uint64_t ujn2 = u[j + n - 2];
            for (;;) {
                uint64_t pHi = 0, pLo = 0;
                mul64(qhat, vNext, pHi, pLo);
                if (pHi < rhat || (pHi == rhat && pLo <= ujn2)) break;
                --qhat;
                const uint64_t nextR = rhat + vHigh;
                const bool overflow = nextR < rhat;
                rhat = nextR;
                if (overflow) break;
            }
        }
    mul_sub:
        uint64_t borrow = 0;
        for (size_t i = 0; i < n; ++i) {
            uint64_t hi = 0, lo = 0;
            mul64(qhat, vp[i], hi, lo);
            const uint64_t sub = lo + borrow;
            if (sub < lo) ++hi;
            const uint64_t ui = u[i + j];
            u[i + j] = ui - sub;
            borrow = hi + (ui < sub ? 1ULL : 0ULL);
        }
        const uint64_t uTop = u[j + n];
        if (uTop < borrow) {
            --qhat;
            uint64_t addCarry = 0;
            for (size_t i = 0; i < n; ++i) {
                const uint64_t s1 = u[i + j] + vp[i];
                const uint64_t c1 = s1 < u[i + j] ? 1ULL : 0ULL;
                const uint64_t s2 = s1 + addCarry;
                const uint64_t c2 = s2 < s1 ? 1ULL : 0ULL;
                u[i + j] = s2;
                addCarry = c1 | c2;
            }
            u[j + n] = uTop - borrow + addCarry;
        } else {
            u[j + n] = uTop - borrow;
        }
        if (qOut) qOut[j] = qhat;
    }

    if (qOut) qLen = m + 1;
    if (rOut) {
        if (shift != 0) {
            rLen = shiftRightSmall(u, n, shift, rOut);
        } else {
            std::memcpy(rOut, u, n * sizeof(uint64_t));
            rLen = n;
        }
    }
}

bool isPowerOfWord(const uint64_t* b, size_t bn) noexcept {
    if (b[bn - 1] != 1) return false;
    for (size_t i = 0; i + 1 < bn; ++i) {
        if (b[i] != 0) return false;
    }
    return true;
}

BRONZE_BIGINT_NOINLINE void computeBarrettMu(const uint64_t* b, size_t bn, uint64_t* muOut) noexcept {
    uint64_t num[kBarrettMaxLimbs * 2 + 1]{};
    num[2 * bn] = 1;
    uint64_t qTmp[kBarrettMaxLimbs + 2]{};
    size_t qLen = 0, rLen = 0;
    knuthDivMod(num, 2 * bn + 1, b, bn, qTmp, qLen, nullptr, rLen);
    std::memcpy(muOut, qTmp, (bn + 1) * sizeof(uint64_t));
}

BRONZE_BIGINT_NOINLINE const BarrettEntry& fillBarrettEntry(const uint64_t* b, size_t bn) noexcept {
    const uint32_t slot = 1 + (t_barrettNext++ % 3);
    BarrettEntry& e = t_barrett[slot];
    e.bn = static_cast<uint32_t>(bn);
    std::memcpy(e.mod, b, bn * sizeof(uint64_t));
    computeBarrettMu(b, bn, e.mu);
    std::swap(t_barrett[0], e);
    return t_barrett[0];
}

inline const BarrettEntry& getBarrettEntry(const uint64_t* b, size_t bn) noexcept {
    if (t_barrett[0].bn == bn && std::memcmp(t_barrett[0].mod, b, bn * sizeof(uint64_t)) == 0) {
        return t_barrett[0];
    }
    for (size_t i = 1; i < 4; ++i) {
        if (t_barrett[i].bn == bn && std::memcmp(t_barrett[i].mod, b, bn * sizeof(uint64_t)) == 0) {
            std::swap(t_barrett[0], t_barrett[i]);
            return t_barrett[0];
        }
    }
    return fillBarrettEntry(b, bn);
}

#if defined(__SIZEOF_INT128__)
// Folds a[0..3] + a[4..an-1] * factor (4 < an <= 8) into scalar r0..r3 + high carry.
inline uint64_t foldHigh4Limbs(const uint64_t* a, size_t an, uint64_t factor,
                               uint64_t& r0, uint64_t& r1, uint64_t& r2, uint64_t& r3) noexcept {
    const unsigned __int128 f = factor;
    unsigned __int128 acc = static_cast<unsigned __int128>(a[4]) * f + a[0];
    r0 = static_cast<uint64_t>(acc);
    acc = (an > 5 ? static_cast<unsigned __int128>(a[5]) * f : 0) + a[1] + (acc >> 64);
    r1 = static_cast<uint64_t>(acc);
    acc = (an > 6 ? static_cast<unsigned __int128>(a[6]) * f : 0) + a[2] + (acc >> 64);
    r2 = static_cast<uint64_t>(acc);
    acc = (an > 7 ? static_cast<unsigned __int128>(a[7]) * f : 0) + a[3] + (acc >> 64);
    r3 = static_cast<uint64_t>(acc);
    return static_cast<uint64_t>(acc >> 64);
}

// Adds top * c to scalar r0..r3 and returns any carry out of limb 3.
inline uint64_t addMulCarry4(uint64_t top, uint64_t c,
                             uint64_t& r0, uint64_t& r1, uint64_t& r2, uint64_t& r3) noexcept {
    unsigned __int128 acc = static_cast<unsigned __int128>(top) * c + r0;
    r0 = static_cast<uint64_t>(acc);
    acc = static_cast<unsigned __int128>(r1) + (acc >> 64);
    r1 = static_cast<uint64_t>(acc);
    acc = static_cast<unsigned __int128>(r2) + (acc >> 64);
    r2 = static_cast<uint64_t>(acc);
    acc = static_cast<unsigned __int128>(r3) + (acc >> 64);
    r3 = static_cast<uint64_t>(acc);
    return static_cast<uint64_t>(acc >> 64);
}

// Fast pseudo-Mersenne reduction for 4 <= an <= 8 and |a| >= b on:
//   - b = 2^256 - c (1 <= c < 2^64, e.g., secp256k1 p)
//   - b = 2^255 - c (1 <= c < 2^62, e.g., Curve25519 / Ed25519 p)
inline Value fastPseudoMersenneMod4(const uint64_t* a, size_t an, bool aneg, const uint64_t* b) {
    assert(an >= 4 && an <= 8);
    if (b[2] != UINT64_MAX || b[1] != UINT64_MAX) return Value::fromUndefined();
    if (b[3] == UINT64_MAX && b[0] != 0) {
        if (an == 4) {
            return makeBigInt1(a[0] - b[0], aneg);
        }
        const uint64_t c = ~b[0] + 1ULL;
        uint64_t r0 = 0, r1 = 0, r2 = 0, r3 = 0;
        const uint64_t hi = foldHigh4Limbs(a, an, c, r0, r1, r2, r3);
        const uint64_t hi2 = addMulCarry4(hi, c, r0, r1, r2, r3);
        if (hi2 != 0) addMulCarry4(hi2, c, r0, r1, r2, r3);
        if (r3 == UINT64_MAX && r2 == UINT64_MAX && r1 == UINT64_MAX && r0 >= b[0]) {
            return makeBigInt1(r0 - b[0], aneg);
        }
        return makeBigInt4(r0, r1, r2, r3, aneg);
    }
    if (b[3] == 0x7FFFFFFFFFFFFFFFULL && b[0] > 0xC000000000000000ULL) {
        const uint64_t c = ~b[0] + 1ULL;
        uint64_t r0 = 0, r1 = 0, r2 = 0, r3 = 0;
        uint64_t hi = 0;
        if (an == 4) {
            r0 = a[0];
            r1 = a[1];
            r2 = a[2];
            r3 = a[3];
        } else {
            hi = foldHigh4Limbs(a, an, c << 1, r0, r1, r2, r3);
        }
        const uint64_t top = (hi << 1) | (r3 >> 63);
        r3 &= 0x7FFFFFFFFFFFFFFFULL;
        if (top != 0) addMulCarry4(top, c, r0, r1, r2, r3);
        if (r3 >> 63) {
            r3 &= 0x7FFFFFFFFFFFFFFFULL;
            addMulCarry4(1, c, r0, r1, r2, r3);
        }
        if (r3 == 0x7FFFFFFFFFFFFFFFULL && r2 == UINT64_MAX && r1 == UINT64_MAX && r0 >= b[0]) {
            return makeBigInt1(r0 - b[0], aneg);
        }
        return makeBigInt4(r0, r1, r2, r3, aneg);
    }
    return Value::fromUndefined();
}

Value fastBarrettMod4(const uint64_t* a, size_t an, bool aneg, const uint64_t* b) {
    if (b[3] == 1 && (b[0] | b[1] | b[2]) == 0) {
        return rtMakeBigIntFromLimbs(a, 3, aneg);
    }
    // Since fastDivModSmall is only entered for |a| >= b, when b >= 2^255 and
    // |a| < 2^256 (an == 4), |a| < 2*b so |a| % b is a single 4-limb subtract.
    if (an == 4 && (b[3] >> 63) != 0) {
        uint64_t r0 = 0, r1 = 0, r2 = 0, r3 = 0;
        uint64_t borrow = 0;
        for (size_t i = 0; i < 4; ++i) {
            const uint64_t av = a[i];
            const uint64_t sub = b[i] + borrow;
            const uint64_t c1 = sub < b[i] ? 1ULL : 0ULL;
            const uint64_t diff = av - sub;
            borrow = c1 | (av < sub ? 1ULL : 0ULL);
            if (i == 0) r0 = diff;
            else if (i == 1) r1 = diff;
            else if (i == 2) r2 = diff;
            else r3 = diff;
        }
        if (borrow == 0) return makeBigInt4(r0, r1, r2, r3, aneg);
    }
    const BarrettEntry& e = getBarrettEntry(b, 4);
    const uint64_t* q1 = a + 3;
    const size_t q1Len = an - 3;
    uint64_t q2[10];
    {
        const unsigned __int128 q0 = q1[0];
        unsigned __int128 c = q0 * e.mu[0];
        q2[0] = static_cast<uint64_t>(c);
        c = q0 * e.mu[1] + (c >> 64);
        q2[1] = static_cast<uint64_t>(c);
        c = q0 * e.mu[2] + (c >> 64);
        q2[2] = static_cast<uint64_t>(c);
        c = q0 * e.mu[3] + (c >> 64);
        q2[3] = static_cast<uint64_t>(c);
        c = q0 * e.mu[4] + (c >> 64);
        q2[4] = static_cast<uint64_t>(c);
        q2[5] = static_cast<uint64_t>(c >> 64);
    }
    for (size_t i = 1; i < q1Len; ++i) {
        const unsigned __int128 qi = q1[i];
        unsigned __int128 c = qi * e.mu[0] + q2[i];
        q2[i] = static_cast<uint64_t>(c);
        c = qi * e.mu[1] + q2[i + 1] + (c >> 64);
        q2[i + 1] = static_cast<uint64_t>(c);
        c = qi * e.mu[2] + q2[i + 2] + (c >> 64);
        q2[i + 2] = static_cast<uint64_t>(c);
        c = qi * e.mu[3] + q2[i + 3] + (c >> 64);
        q2[i + 3] = static_cast<uint64_t>(c);
        c = qi * e.mu[4] + q2[i + 4] + (c >> 64);
        q2[i + 4] = static_cast<uint64_t>(c);
        q2[i + 5] = static_cast<uint64_t>(c >> 64);
    }
    const uint64_t* q3 = q2 + 5;
    uint64_t r2[5];
    {
        const unsigned __int128 qi = q3[0];
        unsigned __int128 c = qi * b[0];
        r2[0] = static_cast<uint64_t>(c);
        c = qi * b[1] + (c >> 64);
        r2[1] = static_cast<uint64_t>(c);
        c = qi * b[2] + (c >> 64);
        r2[2] = static_cast<uint64_t>(c);
        c = qi * b[3] + (c >> 64);
        r2[3] = static_cast<uint64_t>(c);
        r2[4] = static_cast<uint64_t>(c >> 64);
    }
    if (q1Len > 1) {
        const unsigned __int128 qi = q3[1];
        unsigned __int128 c = qi * b[0] + r2[1];
        r2[1] = static_cast<uint64_t>(c);
        c = qi * b[1] + r2[2] + (c >> 64);
        r2[2] = static_cast<uint64_t>(c);
        c = qi * b[2] + r2[3] + (c >> 64);
        r2[3] = static_cast<uint64_t>(c);
        r2[4] += static_cast<uint64_t>(qi * b[3] + (c >> 64));
    }
    if (q1Len > 2) {
        const unsigned __int128 qi = q3[2];
        unsigned __int128 c = qi * b[0] + r2[2];
        r2[2] = static_cast<uint64_t>(c);
        c = qi * b[1] + r2[3] + (c >> 64);
        r2[3] = static_cast<uint64_t>(c);
        r2[4] += static_cast<uint64_t>(qi * b[2] + (c >> 64));
    }
    if (q1Len > 3) {
        const unsigned __int128 qi = q3[3];
        const unsigned __int128 c = qi * b[0] + r2[3];
        r2[3] = static_cast<uint64_t>(c);
        r2[4] += static_cast<uint64_t>(qi * b[1] + (c >> 64));
    }
    if (q1Len > 4) r2[4] += q3[4] * b[0];

    uint64_t r[5];
    uint64_t borrow = 0;
    for (size_t i = 0; i < 5; ++i) {
        const uint64_t av = i < an ? a[i] : 0ULL;
        const uint64_t sub = r2[i] + borrow;
        const uint64_t c1 = sub < r2[i] ? 1ULL : 0ULL;
        r[i] = av - sub;
        borrow = c1 | (av < sub ? 1ULL : 0ULL);
    }
    size_t rn = 5;
    while (rn > 0 && r[rn - 1] == 0) --rn;
    while (cmpMag(r, rn, b, 4) >= 0) rn = subMag(r, rn, b, 4, r);
    return makeBigInt4(rn > 0 ? r[0] : 0ULL, rn > 1 ? r[1] : 0ULL, rn > 2 ? r[2] : 0ULL, rn > 3 ? r[3] : 0ULL, aneg);
}
#endif

BRONZE_BIGINT_NOINLINE Value fastBarrettMod(const uint64_t* a, size_t an, bool aneg,
                                            const uint64_t* b, size_t bn) {
#if defined(__SIZEOF_INT128__)
    if (bn == 4) return fastBarrettMod4(a, an, aneg, b);
#endif
    if (isPowerOfWord(b, bn)) {
        return rtMakeBigIntFromLimbs(a, bn - 1, aneg);
    }
    const BarrettEntry& e = getBarrettEntry(b, bn);
    const size_t k = bn;
    const uint64_t* q1 = a + (k - 1);
    const size_t q1Len = an - (k - 1);

    uint64_t q2[kBarrettMaxLimbs * 2 + 2]{};
    for (size_t i = 0; i < q1Len; ++i) {
        const uint64_t qi = q1[i];
        if (qi == 0) continue;
        uint64_t carry = 0;
        for (size_t j = 0; j <= k; ++j) {
#if defined(__SIZEOF_INT128__)
            const unsigned __int128 prod = static_cast<unsigned __int128>(qi) * e.mu[j] + q2[i + j] + carry;
            q2[i + j] = static_cast<uint64_t>(prod);
            carry = static_cast<uint64_t>(prod >> 64);
#else
            uint64_t hi = 0, lo = 0;
            mul64(qi, e.mu[j], hi, lo);
            const uint64_t s1 = q2[i + j] + lo;
            const uint64_t c1 = s1 < lo ? 1ULL : 0ULL;
            const uint64_t s2 = s1 + carry;
            const uint64_t c2 = s2 < s1 ? 1ULL : 0ULL;
            q2[i + j] = s2;
            carry = hi + c1 + c2;
#endif
        }
        q2[i + k + 1] += carry;
    }

    const uint64_t* q3 = q2 + (k + 1);
    uint64_t r2[kBarrettMaxLimbs + 1]{};
    for (size_t i = 0; i < q1Len && i <= k; ++i) {
        const uint64_t qi = q3[i];
        if (qi == 0) continue;
        uint64_t carry = 0;
        const size_t endJ = std::min(k, k + 1 - i);
        for (size_t j = 0; j < endJ; ++j) {
#if defined(__SIZEOF_INT128__)
            const unsigned __int128 prod = static_cast<unsigned __int128>(qi) * b[j] + r2[i + j] + carry;
            r2[i + j] = static_cast<uint64_t>(prod);
            carry = static_cast<uint64_t>(prod >> 64);
#else
            uint64_t hi = 0, lo = 0;
            mul64(qi, b[j], hi, lo);
            const uint64_t s1 = r2[i + j] + lo;
            const uint64_t c1 = s1 < lo ? 1ULL : 0ULL;
            const uint64_t s2 = s1 + carry;
            const uint64_t c2 = s2 < s1 ? 1ULL : 0ULL;
            r2[i + j] = s2;
            carry = hi + c1 + c2;
#endif
        }
        if (i + endJ <= k) r2[i + endJ] += carry;
    }

    uint64_t r[kBarrettMaxLimbs + 1];
    uint64_t borrow = 0;
    for (size_t i = 0; i <= k; ++i) {
        const uint64_t av = i < an ? a[i] : 0ULL;
        const uint64_t sub = r2[i] + borrow;
        const uint64_t c1 = sub < r2[i] ? 1ULL : 0ULL;
        r[i] = av - sub;
        const uint64_t c2 = av < sub ? 1ULL : 0ULL;
        borrow = c1 | c2;
    }
    size_t rn = k + 1;
    while (rn > 0 && r[rn - 1] == 0) --rn;
    while (cmpMag(r, rn, b, k) >= 0) rn = subMag(r, rn, b, k, r);
    return rtMakeBigIntFromLimbs(r, rn, aneg);
}

BRONZE_BIGINT_NOINLINE Value fastDivMod1(bool wantDiv, const uint64_t* a, size_t an, bool aneg,
                                         uint64_t d, bool bneg) {
    if (!wantDiv) {
        uint64_t rem = 0;
        for (size_t i = an; i-- > 0;) {
            uint64_t q = 0;
            divmod128(rem, a[i], d, q, rem);
        }
        return makeBigInt1(rem, aneg);
    }
    uint64_t qBuf[kFastLimbs];
    uint64_t rem = 0;
    for (size_t i = an; i-- > 0;) {
        divmod128(rem, a[i], d, qBuf[i], rem);
    }
    return rtMakeBigIntFromLimbs(qBuf, an, aneg != bneg);
}

BRONZE_BIGINT_NOINLINE Value knuthDivModSmall(bool wantDiv, const uint64_t* a, size_t an, bool aneg,
                                              const uint64_t* b, size_t bn, bool bneg) {
    uint64_t qBuf[kFastLimbs + 1];
    uint64_t rBuf[kFastLimbs];
    size_t qLen = 0, rLen = 0;
    knuthDivMod(a, an, b, bn, wantDiv ? qBuf : nullptr, qLen, wantDiv ? nullptr : rBuf, rLen);
    if (wantDiv) return rtMakeBigIntFromLimbs(qBuf, qLen, aneg != bneg);
    return rtMakeBigIntFromLimbs(rBuf, rLen, aneg);
}

}  // namespace

Value fastDivModSmall(bool wantDiv, const uint64_t* a, size_t an, bool aneg,
                      const uint64_t* b, size_t bn, bool bneg) {
#if defined(__SIZEOF_INT128__)
    if (!wantDiv && bn == 4 && an >= 4 && an <= 8) {
        if (const Value res = fastPseudoMersenneMod4(a, an, aneg, b); !res.isUndefined()) return res;
    }
#endif
    if (bn == 1) return fastDivMod1(wantDiv, a, an, aneg, b[0], bneg);
    if (!wantDiv && bn >= 2 && bn <= kBarrettMaxLimbs && an <= 2 * bn) {
        return fastBarrettMod(a, an, aneg, b, bn);
    }
    return knuthDivModSmall(wantDiv, a, an, aneg, b, bn, bneg);
}

}  // namespace bronze::runtime::bigint_detail
