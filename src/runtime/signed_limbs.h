#pragma once

#include <algorithm>

#include "runtime/limbs.h"

// The operators of BigInts that a sign takes part in, on a sign and a magnitude
// as limbs.h has them: templates over the same worlds, proven by the same means
// (check/prove_signed_limbs.cpp). Each answers how many limbs it wrote, of which
// the top ones may be 0; a magnitude of 0 may come out with either sign.
//
// Two more operations of a world, where B is 2^64:
//   invert(a)          B - 1 - a
//   bits(op, a, b)     `op` of each bit
namespace bronze::runtime::limbs {

// out = a + b, with room for one limb more than the longer has. The magnitudes
// have no zeros at the top, or are of one length.
template <class W>
size_t addSigned(W& w, const typename W::Limb* a, size_t an, bool aneg, const typename W::Limb* b, size_t bn,
                 bool bneg, typename W::Limb* out, bool& neg) {
    if (aneg == bneg) {
        neg = aneg;
        if (an >= bn) add(w, a, an, b, bn, out);
        else add(w, b, bn, a, an, out);
        return std::max(an, bn) + 1;
    }
    if (compare(w, a, an, b, bn) >= 0) {
        neg = aneg;
        subtract(w, a, an, b, bn, out);
        return an;
    }
    neg = bneg;
    subtract(w, b, bn, a, an, out);
    return bn;
}

// Limb i of the two's complement of a number, which goes on for ever: for a
// negative one that of B^n - |a|, every bit turned and 1 added. `carry` begins
// as 1.
template <class W>
typename W::Limb twosComplementLimb(W& w, const typename W::Limb* a, size_t an, bool aneg, size_t i,
                                    typename W::Limb& carry) {
    const auto limb = i < an ? a[i] : w.of(0);
    return aneg ? w.addCarry(w.invert(limb), w.of(0), carry) : limb;
}

// BigIntBitwiseOp: `op` of the two's complements. `out` has room for one limb
// more than the longer has, and is neither. Neither magnitude has a zero at the
// top, and a negative one is not 0.
template <class W>
size_t bitwise(W& w, BitOp op, const typename W::Limb* a, size_t an, bool aneg, const typename W::Limb* b, size_t bn,
               bool bneg, typename W::Limb* out, bool& neg) {
    neg = op == BitOp::And ? aneg && bneg : op == BitOp::Or ? aneg || bneg : aneg != bneg;
    // One limb past both is all sign, and so is every one after it.
    const size_t n = std::max(an, bn) + (aneg || bneg ? 1 : 0);
    auto carryA = w.of(1), carryB = w.of(1), carry = w.of(1);
    for (size_t i = 0; i < n; ++i) {
        const auto x = twosComplementLimb(w, a, an, aneg, i, carryA);
        const auto y = twosComplementLimb(w, b, bn, bneg, i, carryB);
        const auto r = w.bits(op, x, y);
        out[i] = neg ? w.addCarry(w.invert(r), w.of(0), carry) : r;
    }
    return n;
}

// out = a * B^whole * 2^k, where `k` is null for no places. `out` has room for
// whole + an + 1 limbs.
template <class W>
size_t shiftLeft(W& w, const typename W::Limb* a, size_t an, size_t whole, const typename W::Places* k,
                 typename W::Limb* out) {
    for (size_t i = 0; i < whole; ++i) out[i] = w.of(0);
    if (k) {
        shiftUp(w, a, an, *k, out + whole);
        return whole + an + 1;
    }
    for (size_t i = 0; i < an; ++i) out[whole + i] = a[i];
    return whole + an;
}

// out = floor(a / (B^whole * 2^k)), which has a's sign: a negative number goes
// away from 0 where anything is lost. whole < an, and `out` has room for
// an - whole + 1 limbs.
template <class W>
size_t shiftRight(W& w, const typename W::Limb* a, size_t an, bool aneg, size_t whole, const typename W::Places* k,
                  typename W::Limb* out) {
    const size_t n = an - whole;
    bool lost = false;
    if (aneg) {
        for (size_t i = 0; i < whole && !lost; ++i) lost = !w.isZero(a[i]);
        if (k && !lost) lost = !w.isZero(w.shiftDown(a[whole], w.of(0), *k));
    }
    if (k) {
        shiftDown(w, a + whole, n, *k, out);
    } else {
        for (size_t i = 0; i < n; ++i) out[i] = a[whole + i];
    }
    if (!lost) return n;
    auto carry = w.of(1);
    for (size_t i = 0; i < n; ++i) out[i] = w.addCarry(out[i], w.of(0), carry);
    out[n] = carry;
    return n + 1;
}

}  // namespace bronze::runtime::limbs
