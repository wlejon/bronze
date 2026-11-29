// The BigInt value and ECMA-262 6.1.6.2's operators over it.
//
// The rule that shapes this file is 13.15.3's, and it is a rule about what
// bronze must NOT do: a BigInt and a Number are two numeric types that do not
// convert into one another. `1n + 1` is a TypeError, not 2 and not "11" — so
// every arithmetic operator asks "is exactly one operand a BigInt?" BEFORE it
// asks anything else, and answers with the mixing error when it is. Only the
// comparisons cross the line, because 7.2.13 and 7.2.14 compare MATHEMATICAL
// values rather than converting either side (bignum.h's compareWithDouble is
// what makes that exact rather than approximate).

#include "runtime/bigint.h"

#include <bit>
#include <cctype>
#include <cmath>
#include <cstring>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"

namespace bronze::runtime {

static_assert(offsetof(BigIntHeader, limbCount) == BRONZE_ABI_BIGINT_LIMB_COUNT_OFFSET);
static_assert(offsetof(BigIntHeader, negative) == BRONZE_ABI_BIGINT_NEGATIVE_OFFSET);
static_assert(sizeof(BigIntHeader) == BRONZE_ABI_BIGINT_LIMBS_OFFSET);

namespace {

// The message every mixing failure shares. One string, because a program that
// catches one of these catches all of them and the text is what it reads.
constexpr const char* kMixed = "Cannot mix BigInt and other types, use explicit conversions";
constexpr size_t kFastLimbs = 16;

#if defined(__GNUC__) || defined(__clang__)
#define BRONZE_NOINLINE [[gnu::noinline]]
#else
#define BRONZE_NOINLINE
#endif

Value rtMakeBigIntFromLimbs(const uint64_t* limbs, size_t n, bool negative) {
    while (n > 0 && limbs[n - 1] == 0) --n;
    if (n == 0) negative = false;
    const size_t payload = sizeof(uint32_t) * 2 + n * sizeof(uint64_t);
    HeapObjectHeader* raw = rtHeap().tryAllocate(payload, Tag::BigInt);
    if (!raw) raw = rtHeap().allocate(payload, Tag::BigInt);
    auto* big = reinterpret_cast<BigIntHeader*>(raw);
    big->limbCount = static_cast<uint32_t>(n);
    big->negative = negative ? 1u : 0u;
    uint64_t* dst = big->limbs();
    for (size_t i = 0; i < n; ++i) dst[i] = limbs[i];
    return Value::fromBigInt(big);
}

inline int cmpMag(const uint64_t* a, size_t an, const uint64_t* b, size_t bn) noexcept {
    if (an != bn) return an < bn ? -1 : 1;
    for (size_t i = an; i-- > 0;) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    }
    return 0;
}

inline size_t addMag(const uint64_t* a, size_t an, const uint64_t* b, size_t bn, uint64_t* out) noexcept {
    const size_t maxLen = std::max(an, bn);
    uint64_t carry = 0;
    for (size_t i = 0; i < maxLen; ++i) {
        const uint64_t av = i < an ? a[i] : 0;
        const uint64_t bv = i < bn ? b[i] : 0;
#if defined(__SIZEOF_INT128__)
        const unsigned __int128 sum = static_cast<unsigned __int128>(av) + bv + carry;
        out[i] = static_cast<uint64_t>(sum);
        carry = static_cast<uint64_t>(sum >> 64);
#else
        const uint64_t s1 = av + bv;
        const uint64_t c1 = s1 < av ? 1ULL : 0ULL;
        const uint64_t s2 = s1 + carry;
        const uint64_t c2 = s2 < s1 ? 1ULL : 0ULL;
        out[i] = s2;
        carry = c1 | c2;
#endif
    }
    if (carry) {
        out[maxLen] = carry;
        return maxLen + 1;
    }
    return maxLen;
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

constexpr size_t kBarrettMaxLimbs = 4;

struct BarrettEntry {
    uint32_t bn = 0;
    uint64_t mod[kBarrettMaxLimbs]{};
    uint64_t mu[kBarrettMaxLimbs + 1]{};
};

thread_local BarrettEntry t_barrett[4];
thread_local uint32_t t_barrettNext = 0;

BRONZE_NOINLINE void knuthDivMod(const uint64_t* a, size_t an, const uint64_t* b, size_t bn,
                                 uint64_t* qOut, size_t& qLen, uint64_t* rOut, size_t& rLen) noexcept {
    const uint32_t shift = static_cast<uint32_t>(std::countl_zero(b[bn - 1]));
    uint64_t vBuf[kFastLimbs]{};
    const uint64_t* vp = b;
    if (shift != 0) {
        shiftLeftSmall(b, bn, shift, vBuf);
        vp = vBuf;
    }
    uint64_t u[kFastLimbs + 2]{};
    const size_t uLen = shift != 0 ? shiftLeftSmall(a, an, shift, u)
                                   : (std::memcpy(u, a, an * sizeof(uint64_t)), an);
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

BRONZE_NOINLINE void computeBarrettMu(const uint64_t* b, size_t bn, uint64_t* muOut) noexcept {
    uint64_t num[kBarrettMaxLimbs * 2 + 1]{};
    num[2 * bn] = 1;
    uint64_t qTmp[kBarrettMaxLimbs + 2]{};
    size_t qLen = 0, rLen = 0;
    knuthDivMod(num, 2 * bn + 1, b, bn, qTmp, qLen, nullptr, rLen);
    std::memcpy(muOut, qTmp, (bn + 1) * sizeof(uint64_t));
}

BRONZE_NOINLINE const BarrettEntry& fillBarrettEntry(const uint64_t* b, size_t bn) noexcept {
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
bool fastBarrettMod4(const uint64_t* a, size_t an, bool aneg, const uint64_t* b, Value& out) {
    if (b[3] == 1 && (b[0] | b[1] | b[2]) == 0) {
        out = rtMakeBigIntFromLimbs(a, 3, aneg);
        return true;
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
    out = rtMakeBigIntFromLimbs(r, rn, aneg);
    return true;
}
#endif

// Shiftless Barrett reduction for 2..4 limb moduli and an <= 2 * bn dividends.
bool fastBarrettMod(const uint64_t* a, size_t an, bool aneg,
                    const uint64_t* b, size_t bn, Value& out) {
#if defined(__SIZEOF_INT128__)
    if (bn == 4) return fastBarrettMod4(a, an, aneg, b, out);
#endif
    if (isPowerOfWord(b, bn)) {
        out = rtMakeBigIntFromLimbs(a, bn - 1, aneg);
        return true;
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
    while (cmpMag(r, rn, b, k) >= 0) {
        rn = subMag(r, rn, b, k, r);
    }
    out = rtMakeBigIntFromLimbs(r, rn, aneg);
    return true;
}

BRONZE_NOINLINE bool knuthDivModSmall(bool wantDiv, const uint64_t* a, size_t an, bool aneg,
                                      const uint64_t* b, size_t bn, bool bneg, Value& out) {
    uint64_t qBuf[kFastLimbs + 1]{};
    uint64_t rBuf[kFastLimbs]{};
    size_t qLen = 0, rLen = 0;
    knuthDivMod(a, an, b, bn, wantDiv ? qBuf : nullptr, qLen, wantDiv ? nullptr : rBuf, rLen);
    if (wantDiv) out = rtMakeBigIntFromLimbs(qBuf, qLen, aneg != bneg);
    else out = rtMakeBigIntFromLimbs(rBuf, rLen, aneg);
    return true;
}

bool fastDivModSmall(bool wantDiv, const uint64_t* a, size_t an, bool aneg,
                     const uint64_t* b, size_t bn, bool bneg, Value& out) {
    if (bn == 1) {
        uint64_t qBuf[kFastLimbs];
        uint64_t rem = 0;
        for (size_t i = an; i-- > 0;) {
            divmod128(rem, a[i], b[0], qBuf[i], rem);
        }
        if (wantDiv) out = rtMakeBigIntFromLimbs(qBuf, an, aneg != bneg);
        else out = rtMakeBigIntFromLimbs(rem ? &rem : nullptr, rem ? 1 : 0, aneg);
        return true;
    }
    if (!wantDiv && bn >= 2 && bn <= kBarrettMaxLimbs && an <= 2 * bn) {
        return fastBarrettMod(a, an, aneg, b, bn, out);
    }
    return knuthDivModSmall(wantDiv, a, an, aneg, b, bn, bneg, out);
}

bool tryFastBigIntBinary(BigIntOp op, Value left, Value right, Value& out) {
    const auto* ab = left.asBigInt<BigIntHeader>();
    const auto* bb = right.asBigInt<BigIntHeader>();
    const uint64_t* a = ab->limbs();
    const uint64_t* b = bb->limbs();
    const size_t an = ab->limbCount;
    const size_t bn = bb->limbCount;
    const bool aneg = ab->negative != 0;
    const bool bneg = bb->negative != 0;

    switch (op) {
        case BigIntOp::Add:
        case BigIntOp::Sub: {
            const bool effBneg = (op == BigIntOp::Sub) ? !bneg : bneg;
            if (bn == 0) {
                out = left;
                return true;
            }
            if (an == 0 && op == BigIntOp::Add) {
                out = right;
                return true;
            }
            if (an > kFastLimbs || bn > kFastLimbs) return false;
            uint64_t buf[kFastLimbs + 1];
            if (aneg == effBneg) {
                const size_t n = addMag(a, an, b, bn, buf);
                out = rtMakeBigIntFromLimbs(buf, n, aneg);
            } else {
                const int c = cmpMag(a, an, b, bn);
                if (c == 0) {
                    out = rtMakeBigIntFromLimbs(nullptr, 0, false);
                } else if (c > 0) {
                    const size_t n = subMag(a, an, b, bn, buf);
                    out = rtMakeBigIntFromLimbs(buf, n, aneg);
                } else {
                    const size_t n = subMag(b, bn, a, an, buf);
                    out = rtMakeBigIntFromLimbs(buf, n, effBneg);
                }
            }
            return true;
        }
        case BigIntOp::Mul: {
            if (an == 0 || bn == 0) {
                out = rtMakeBigIntFromLimbs(nullptr, 0, false);
                return true;
            }
            if (an == 4 && bn == 4) {
#if defined(__SIZEOF_INT128__)
                uint64_t prod[8];
                {
                    const unsigned __int128 a0 = a[0];
                    unsigned __int128 carry = a0 * b[0];
                    prod[0] = static_cast<uint64_t>(carry);
                    carry = a0 * b[1] + (carry >> 64);
                    prod[1] = static_cast<uint64_t>(carry);
                    carry = a0 * b[2] + (carry >> 64);
                    prod[2] = static_cast<uint64_t>(carry);
                    carry = a0 * b[3] + (carry >> 64);
                    prod[3] = static_cast<uint64_t>(carry);
                    prod[4] = static_cast<uint64_t>(carry >> 64);
                }
                for (size_t i = 1; i < 4; ++i) {
                    const unsigned __int128 ai = a[i];
                    unsigned __int128 carry = ai * b[0] + prod[i];
                    prod[i] = static_cast<uint64_t>(carry);
                    carry = ai * b[1] + prod[i + 1] + (carry >> 64);
                    prod[i + 1] = static_cast<uint64_t>(carry);
                    carry = ai * b[2] + prod[i + 2] + (carry >> 64);
                    prod[i + 2] = static_cast<uint64_t>(carry);
                    carry = ai * b[3] + prod[i + 3] + (carry >> 64);
                    prod[i + 3] = static_cast<uint64_t>(carry);
                    prod[i + 4] = static_cast<uint64_t>(carry >> 64);
                }
                out = rtMakeBigIntFromLimbs(prod, 8, aneg != bneg);
                return true;
#endif
            }
            if (an + bn > kFastLimbs) return false;
            uint64_t prod[kFastLimbs];
            {
                uint64_t carry = 0;
                const uint64_t a0 = a[0];
                for (size_t j = 0; j < bn; ++j) {
                    uint64_t hi = 0, lo = 0;
                    mul64(a0, b[j], hi, lo);
#if defined(__SIZEOF_INT128__)
                    const unsigned __int128 sum = static_cast<unsigned __int128>(lo) + carry;
                    prod[j] = static_cast<uint64_t>(sum);
                    carry = hi + static_cast<uint64_t>(sum >> 64);
#else
                    const uint64_t s = lo + carry;
                    prod[j] = s;
                    carry = hi + (s < lo ? 1ULL : 0ULL);
#endif
                }
                prod[bn] = carry;
            }
            for (size_t i = 1; i < an; ++i) {
                uint64_t carry = 0;
                const uint64_t ai = a[i];
                for (size_t j = 0; j < bn; ++j) {
                    uint64_t hi = 0, lo = 0;
                    mul64(ai, b[j], hi, lo);
#if defined(__SIZEOF_INT128__)
                    const unsigned __int128 sum = static_cast<unsigned __int128>(prod[i + j]) + lo + carry;
                    prod[i + j] = static_cast<uint64_t>(sum);
                    carry = hi + static_cast<uint64_t>(sum >> 64);
#else
                    const uint64_t s1 = prod[i + j] + lo;
                    const uint64_t c1 = s1 < prod[i + j] ? 1ULL : 0ULL;
                    const uint64_t s2 = s1 + carry;
                    const uint64_t c2 = s2 < s1 ? 1ULL : 0ULL;
                    prod[i + j] = s2;
                    carry = hi + c1 + c2;
#endif
                }
                prod[i + bn] = carry;
            }
            out = rtMakeBigIntFromLimbs(prod, an + bn, aneg != bneg);
            return true;
        }
        case BigIntOp::Div:
        case BigIntOp::Mod: {
            if (bn == 0) {
                rtThrowRangeError("Division by zero");
                return true;
            }
            if (an > kFastLimbs || bn > kFastLimbs) return false;
            if (cmpMag(a, an, b, bn) < 0) {
                out = (op == BigIntOp::Div) ? rtMakeBigIntFromLimbs(nullptr, 0, false) : left;
                return true;
            }
            return fastDivModSmall(op == BigIntOp::Div, a, an, aneg, b, bn, bneg, out);
        }
        case BigIntOp::BitAnd: {
            if (an == 0 || bn == 0) {
                out = rtMakeBigIntFromLimbs(nullptr, 0, false);
                return true;
            }
            if (aneg || bneg || an > kFastLimbs || bn > kFastLimbs) return false;
            const size_t minLen = std::min(an, bn);
            uint64_t buf[kFastLimbs];
            for (size_t i = 0; i < minLen; ++i) buf[i] = a[i] & b[i];
            out = rtMakeBigIntFromLimbs(buf, minLen, false);
            return true;
        }
        case BigIntOp::BitOr: {
            if (bn == 0) {
                out = left;
                return true;
            }
            if (an == 0) {
                out = right;
                return true;
            }
            if (aneg || bneg || an > kFastLimbs || bn > kFastLimbs) return false;
            const size_t maxLen = std::max(an, bn);
            uint64_t buf[kFastLimbs];
            for (size_t i = 0; i < maxLen; ++i) {
                buf[i] = (i < an ? a[i] : 0ULL) | (i < bn ? b[i] : 0ULL);
            }
            out = rtMakeBigIntFromLimbs(buf, maxLen, false);
            return true;
        }
        case BigIntOp::BitXor: {
            if (bn == 0) {
                out = left;
                return true;
            }
            if (an == 0) {
                out = right;
                return true;
            }
            if (aneg || bneg || an > kFastLimbs || bn > kFastLimbs) return false;
            const size_t maxLen = std::max(an, bn);
            uint64_t buf[kFastLimbs];
            for (size_t i = 0; i < maxLen; ++i) {
                buf[i] = (i < an ? a[i] : 0ULL) ^ (i < bn ? b[i] : 0ULL);
            }
            out = rtMakeBigIntFromLimbs(buf, maxLen, false);
            return true;
        }
        case BigIntOp::Shr:
        case BigIntOp::Shl: {
            if (an == 0 || bn == 0) {
                out = left;
                return true;
            }
            if (aneg || bneg || an > kFastLimbs || bn != 1) return false;
            const uint64_t s = b[0];
            if (op == BigIntOp::Shr) {
                if (s >= an * 64ULL) {
                    out = rtMakeBigIntFromLimbs(nullptr, 0, false);
                    return true;
                }
                uint64_t buf[kFastLimbs];
                const size_t n = shiftRightSmall(a, an, static_cast<uint32_t>(s), buf);
                out = rtMakeBigIntFromLimbs(buf, n, false);
                return true;
            }
            const size_t outLimbs = an + static_cast<size_t>((s + 63) / 64);
            if (s > 1024 || outLimbs > kFastLimbs + 1) return false;
            uint64_t buf[kFastLimbs + 2];
            const size_t n = shiftLeftSmall(a, an, static_cast<uint32_t>(s), buf);
            out = rtMakeBigIntFromLimbs(buf, n, false);
            return true;
        }
        default:
            return false;
    }
}

}  // namespace

Value rtMakeBigInt(const BigNum& value) {
    const BigLimbs& limbs = value.limbs();
    const size_t payload = sizeof(uint32_t) * 2 + limbs.size() * sizeof(uint64_t);
    HeapObjectHeader* raw = rtHeap().allocate(payload, Tag::BigInt);
    auto* big = reinterpret_cast<BigIntHeader*>(raw);
    big->limbCount = static_cast<uint32_t>(limbs.size());
    big->negative = value.isNegative() ? 1u : 0u;
    if (!limbs.empty()) {
        std::memcpy(big->limbs(), limbs.data(), limbs.size() * sizeof(uint64_t));
    }
    return Value::fromBigInt(big);
}

Value rtMakeBigIntFromInt64(int64_t value) { return rtMakeBigInt(BigNum::fromInt64(value)); }

bool rtIsBigInt(Value v) noexcept { return v.isBigInt(); }

BigNum rtBigIntValue(Value v) {
    if (!v.isBigInt()) fatal("internal: rtBigIntValue on a value that is not a BigInt");
    const auto* big = v.asBigInt<BigIntHeader>();
    return BigNum::fromLimbs(big->limbs(), big->limbCount, big->negative != 0);
}

double rtBigIntToNumber(Value v) noexcept {
    if (!v.isBigInt()) fatal("internal: rtBigIntToNumber on a value that is not a BigInt");
    const auto* big = v.asBigInt<BigIntHeader>();
    if (big->limbCount == 0) return 0.0;
    if (big->limbCount == 1) {
        const double mag = static_cast<double>(big->limbs()[0]);
        return big->negative ? -mag : mag;
    }
    return rtBigIntValue(v).toDouble();
}

std::string rtBigIntToString(Value v, int radix) { return rtBigIntValue(v).toString(radix); }

// 7.1.14 StringToBigInt. The grammar is StringIntegerLiteral: optional
// whitespace, an optional sign on a DECIMAL form only, digits, optional
// whitespace. `0x`/`0o`/`0b` are accepted WITHOUT a sign (a NonDecimalIntegerLiteral
// has none), a legacy octal is not a form at all, and — the case programs
// actually notice — the EMPTY string is 0n, which is what makes `0n == ""` true.
bool rtStringToBigInt(std::string_view text, BigNum& out) {
    static constexpr std::string_view kSpace = " \t\n\r\f\v";
    const size_t begin = text.find_first_not_of(kSpace);
    if (begin == std::string_view::npos) {
        out = BigNum();
        return true;
    }
    const size_t end = text.find_last_not_of(kSpace) + 1;
    std::string_view body = text.substr(begin, end - begin);
    if (body.size() >= 2 && body[0] == '0') {
        int radix = 0;
        switch (body[1]) {
            case 'x': case 'X': radix = 16; break;
            case 'o': case 'O': radix = 8; break;
            case 'b': case 'B': radix = 2; break;
            default: break;
        }
        if (radix != 0) {
            return BigNum::parse(body.substr(2), radix, /*allowSign=*/false, out);
        }
    }
    return BigNum::parse(body, 10, /*allowSign=*/true, out);
}

int rtCompareBigIntWithNumber(Value bigintVal, double number) noexcept {
    if (std::isnan(number)) return BigNum::kUnordered;
    if (std::isinf(number)) return number > 0.0 ? -1 : 1;
    const auto* big = bigintVal.asBigInt<BigIntHeader>();
    const uint32_t n = big->limbCount;
    if (n == 0) return number == 0.0 ? 0 : (number > 0.0 ? -1 : 1);
    if (number == 0.0) return big->negative ? -1 : 1;
    const bool neg = big->negative != 0;
    if (neg != (number < 0.0)) return neg ? -1 : 1;
    const double absNum = std::abs(number);
    constexpr double kTwoPow64 = 18446744073709551616.0;
    if (absNum < kTwoPow64) {
        if (n >= 2) return neg ? -1 : 1;
        const uint64_t limb = big->limbs()[0];
        const uint64_t trunc = static_cast<uint64_t>(absNum);
        int order = 0;
        if (limb != trunc) order = limb < trunc ? -1 : 1;
        else if (absNum > static_cast<double>(trunc)) order = -1;
        return neg ? -order : order;
    }
    return BigNum::compareWithDouble(rtBigIntValue(bigintVal), number);
}

namespace {

// The operator's own name, for the mixing diagnostic. It says WHICH operator
// refused, because `a + b * c` with one stray Number in it otherwise reports a
// failure the reader has to bisect for.
const char* opSpelling(BigIntOp op) noexcept {
    switch (op) {
        case BigIntOp::Add: return "+";
        case BigIntOp::Sub: return "-";
        case BigIntOp::Mul: return "*";
        case BigIntOp::Div: return "/";
        case BigIntOp::Mod: return "%";
        case BigIntOp::Pow: return "**";
        case BigIntOp::BitAnd: return "&";
        case BigIntOp::BitOr: return "|";
        case BigIntOp::BitXor: return "^";
        case BigIntOp::Shl: return "<<";
        case BigIntOp::Shr: return ">>";
        case BigIntOp::UShr: return ">>>";
    }
    return "?";
}

// The RangeError text for the two sizes this core refuses. Not a language
// limit — 6.1.6.2 has none — so it says what it is rather than pretending to
// quote a clause.
Value throwTooLarge() {
    return rtThrowRangeError("Maximum BigInt size exceeded");
}

bool applyError(BigNumError err) {
    switch (err) {
        case BigNumError::None: return false;
        case BigNumError::NegativeExponent:
            rtThrowRangeError("Exponent must be non-negative");
            return true;
        case BigNumError::TooLarge:
            throwTooLarge();
            return true;
        case BigNumError::DivideByZero:
            rtThrowRangeError("Division by zero");
            return true;
        case BigNumError::BadDigits:
            rtThrowError(ErrorKind::SyntaxError, "Cannot convert this string to a BigInt");
            return true;
    }
    return false;
}

BRONZE_NOINLINE bool rtBigIntBinarySlow(BigIntOp op, Value left, Value right, Value& out) {
    const BigNum a = rtBigIntValue(left);
    const BigNum b = rtBigIntValue(right);
    BigNumError err = BigNumError::None;
    BigNum result;
    switch (op) {
        case BigIntOp::Add: result = BigNum::add(a, b); break;
        case BigIntOp::Sub: result = BigNum::sub(a, b); break;
        case BigIntOp::Mul: result = BigNum::mul(a, b); break;
        case BigIntOp::Div:
            if (!BigNum::divmod(a, b, &result, nullptr)) {
                rtThrowRangeError("Division by zero");
                return true;
            }
            break;
        case BigIntOp::Mod:
            if (!BigNum::divmod(a, b, nullptr, &result)) {
                rtThrowRangeError("Division by zero");
                return true;
            }
            break;
        case BigIntOp::Pow: result = BigNum::pow(a, b, err); break;
        case BigIntOp::BitAnd: result = BigNum::bitAnd(a, b); break;
        case BigIntOp::BitOr: result = BigNum::bitOr(a, b); break;
        case BigIntOp::BitXor: result = BigNum::bitXor(a, b); break;
        case BigIntOp::Shl: result = BigNum::shiftLeft(a, b, err); break;
        case BigIntOp::Shr: result = BigNum::shiftRight(a, b, err); break;
        case BigIntOp::UShr: break;
    }
    if (applyError(err)) return true;
    out = rtMakeBigInt(result);
    return true;
}

}  // namespace

bool rtBigIntBinary(BigIntOp op, Value left, Value right, Value& out) {
    const bool leftBig = left.isBigInt();
    const bool rightBig = right.isBigInt();
    if (!leftBig && !rightBig) return false;
    out = Value::fromUndefined();
    if (leftBig != rightBig) {
        rtThrowTypeError(std::string(kMixed) + " (the '" + opSpelling(op) +
                         "' operator needs two BigInts or two Numbers)");
        return true;
    }
    if (op == BigIntOp::UShr) {
        rtThrowTypeError("BigInts have no unsigned right shift, use >> instead");
        return true;
    }
    if (tryFastBigIntBinary(op, left, right, out)) return true;
    return rtBigIntBinarySlow(op, left, right, out);
}

bool rtBigIntNegate(Value operand, Value& out) {
    if (!operand.isBigInt()) return false;
    out = rtMakeBigInt(BigNum::negate(rtBigIntValue(operand)));
    return true;
}

bool rtBigIntBitNot(Value operand, Value& out) {
    if (!operand.isBigInt()) return false;
    out = rtMakeBigInt(BigNum::bitNot(rtBigIntValue(operand)));
    return true;
}

std::string rtBigIntDecimalOfRawBits64(uint64_t bits, bool isSigned) {
    // Sixty-four bits fit a machine integer, so no BigNum is needed and none is
    // built: the two-s complement reinterpretation is well defined in C++20 and
    // is exactly what 25.3.1.6 says the bytes mean.
    if (!isSigned) return std::to_string(bits);
    return std::to_string(static_cast<int64_t>(bits));
}

Value rtBigIntFromRawBits64(uint64_t bits, bool isSigned) {
    if (!isSigned) return rtMakeBigInt(BigNum::fromUint64(bits));
    // Through the unsigned MAGNITUDE, because negating INT64_MIN is undefined
    // behaviour and it is exactly the value the sign edge tests.
    if ((bits >> 63) == 0) return rtMakeBigInt(BigNum::fromUint64(bits));
    const uint64_t magnitude = ~bits + 1ULL;
    return rtMakeBigInt(BigNum::negate(BigNum::fromUint64(magnitude)));
}

bool rtBigIntToRawBits64(Value v, uint64_t& out) {
    BigNum converted;
    // 7.1.13, whose table has no Number row: `a[0] = 1` on a BigInt64Array is a
    // TypeError, and that is the whole reason these two views are a separate
    // element KIND rather than two more widths.
    if (!rtToBigInt(v, converted)) return false;
    BigNumError err = BigNumError::None;
    const BigNum wrapped = BigNum::asUintN(64, converted, err);
    if (err != BigNumError::None) {
        rtThrowRangeError("Maximum BigInt size exceeded");
        return false;
    }
    out = 0;
    wrapped.magnitudeToUint64(out);
    // Signed and unsigned store the SAME eight bytes; only the read direction
    // has to know which it is.
    return true;
}

}  // namespace bronze::runtime
