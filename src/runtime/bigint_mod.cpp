// Division and remainder of BigInts of a few limbs: which of the algorithms of
// limbs.h fits the divisor, and the inverses Barrett's needs, kept for the
// divisors used last.

#include "runtime/bigint_internal.h"

#include <algorithm>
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

using limbs::Machine;

bool isPowerOfWord(const uint64_t* b, size_t bn) noexcept {
    if (b[bn - 1] != 1) return false;
    for (size_t i = 0; i + 1 < bn; ++i) {
        if (b[i] != 0) return false;
    }
    return true;
}

BRONZE_BIGINT_NOINLINE void computeBarrettMu(const uint64_t* b, size_t bn, uint64_t* muOut) noexcept {
    // B^(2 * bn) / b, whose highest limb is 0: b is not B^(bn - 1).
    uint64_t num[kBarrettMaxLimbs * 2 + 1]{};
    num[2 * bn] = 1;
    uint64_t u[kBarrettMaxLimbs * 2 + 2], v[kBarrettMaxLimbs + 1], q[kBarrettMaxLimbs + 2];
    Machine w;
    limbs::longDivide(w, num, 2 * bn + 1, b, bn, u, v, q);
    std::memcpy(muOut, q, (bn + 1) * sizeof(uint64_t));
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

// The remainder by 2^256 - c, 0 < c < 2^64 (secp256k1's field), or by
// 2^255 - c, 0 < c < 2^62 (Curve25519's), for 4 <= an <= 8; `undefined` where b
// is neither.
inline Value fastNearPowerMod4(const uint64_t* a, size_t an, bool aneg, const uint64_t* b) {
    if (b[2] != UINT64_MAX || b[1] != UINT64_MAX) return Value::fromUndefined();
    Machine w;
    uint64_t r[4];
    if (b[3] == UINT64_MAX && b[0] != 0) limbs::modulo256(w, a, an, uint64_t{0} - b[0], r);
    else if (b[3] == UINT64_MAX >> 1 && b[0] > 0xC000000000000000ULL) limbs::modulo255(w, a, an, uint64_t{0} - b[0], r);
    else return Value::fromUndefined();
    return makeBigInt4(r[0], r[1], r[2], r[3], aneg);
}

template <size_t K>
Value barrettMod(const uint64_t* a, size_t an, bool aneg, const uint64_t* b, const uint64_t* mu) {
    Machine w;
    uint64_t product[2 * K + 2], r[K + 1];
    limbs::barrettGuess(w, a, an, b, K, mu, product, r);
    limbs::takeWhole(w, r, b, K);
    return makeBigInt4(r[0], r[1], K > 2 ? r[2] : 0, K > 3 ? r[K - 1] : 0, aneg);
}

// For 2 <= bn <= 4 and |b| <= |a|, an <= 2 * bn.
BRONZE_BIGINT_NOINLINE Value fastBarrettMod(const uint64_t* a, size_t an, bool aneg,
                                            const uint64_t* b, size_t bn) {
    if (isPowerOfWord(b, bn)) return rtMakeBigIntFromLimbs(a, bn - 1, aneg);
    if (an == bn && (b[bn - 1] >> 63) != 0) {
        // |a| is less than twice |b|.
        uint64_t r[kBarrettMaxLimbs]{};
        Machine w;
        limbs::subtract(w, a, bn, b, bn, r);
        return makeBigInt4(r[0], r[1], r[2], r[3], aneg);
    }
    const BarrettEntry& e = getBarrettEntry(b, bn);
    if (bn == 4) return barrettMod<4>(a, an, aneg, b, e.mu);
    return bn == 3 ? barrettMod<3>(a, an, aneg, b, e.mu) : barrettMod<2>(a, an, aneg, b, e.mu);
}

BRONZE_BIGINT_NOINLINE Value fastDivMod1(bool wantDiv, const uint64_t* a, size_t an, bool aneg,
                                         uint64_t d, bool bneg) {
    Machine w;
    if (!wantDiv) return makeBigInt1(limbs::divideByLimb(w, a, an, d, nullptr), aneg);
    uint64_t q[kFastLimbs];
    limbs::divideByLimb(w, a, an, d, q);
    return rtMakeBigIntFromLimbs(q, an, aneg != bneg);
}

BRONZE_BIGINT_NOINLINE Value knuthDivModSmall(bool wantDiv, const uint64_t* a, size_t an, bool aneg,
                                              const uint64_t* b, size_t bn, bool bneg) {
    uint64_t u[kFastLimbs + 1], v[kFastLimbs + 1], q[kFastLimbs];
    Machine w;
    limbs::longDivide(w, a, an, b, bn, u, v, wantDiv ? q : nullptr);
    if (wantDiv) return rtMakeBigIntFromLimbs(q, an + 1 - bn, aneg != bneg);
    return rtMakeBigIntFromLimbs(u, bn, aneg);
}

}  // namespace

Value fastDivModSmall(bool wantDiv, const uint64_t* a, size_t an, bool aneg,
                      const uint64_t* b, size_t bn, bool bneg) {
    if (!wantDiv && bn == 4 && an <= 8) {
        if (const Value res = fastNearPowerMod4(a, an, aneg, b); !res.isUndefined()) return res;
    }
    if (bn == 1) return fastDivMod1(wantDiv, a, an, aneg, b[0], bneg);
    if (!wantDiv && bn >= 2 && bn <= kBarrettMaxLimbs && an <= 2 * bn) {
        return fastBarrettMod(a, an, aneg, b, bn);
    }
    return knuthDivModSmall(wantDiv, a, an, aneg, b, bn, bneg);
}

}  // namespace bronze::runtime::bigint_detail
