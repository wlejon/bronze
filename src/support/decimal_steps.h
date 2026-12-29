#pragma once

#include <cstdint>

namespace bronze {

// Decimal digits to a Number and back, as templates over the worlds they run
// in: machine words and limbs (decimal.cpp), and integers that may be any
// (check/prove_decimal.h).
//
// 10^q is (high * B + low + t) * 2^e with B = 2^64, 0 <= t < 1, and t = 0 where
// the power is `exact`. A World of the first three has the Limb operations of
// support/limbs.h.

// c times the power's two limbs: top * B^2 + mid * B + low.
template <class World>
struct ScaledNumber {
    typename World::Limb top, mid, low;
    bool exact;
};

template <class World>
ScaledNumber<World> timesPower(World& w, const typename World::Limb& c, const typename World::Limb& high,
                               const typename World::Limb& low, bool exact) {
    typename World::Limb carry, top;
    const typename World::Limb last = w.mulAdd(c, low, w.of(0), w.of(0), carry);
    const typename World::Limb mid = w.mulAdd(c, high, carry, w.of(0), top);
    return {top, mid, last, exact};
}

inline constexpr int kUndecided = 2;

// How an integer stands to c * 10^q in units of B^2 (and the 2^e), for a c of
// less than 2^63: -1, 0 or 1, or kUndecided where what is not known of the power
// could tell.
template <class World>
int orderToScaled(World& w, const typename World::Limb& n, const ScaledNumber<World>& s) {
    // It is at least top, and unless it is all known, more; and less than top +
    // (mid + 2) / B.
    const bool known = s.exact && w.isZero(s.low);
    if (!known && w.equal(s.mid, w.of(UINT64_MAX))) return kUndecided;
    if (w.less(n, s.top)) return -1;
    if (!w.equal(n, s.top)) return 1;
    return known && w.isZero(s.mid) ? 0 : -1;
}

// Two values about (v + d) * 10^q in units of B (and the 2^e), of a v of so many
// `unit`s and a d less than one, and 0 without `more`: `lower` is no more than
// it, and `upper` no less. False where the second would not fit.
template <class World>
struct ScaledRange {
    typename World::Limb lowerTop, lowerRest, upperTop, upperRest;
};

template <class World>
bool rangeOfScaled(World& w, const typename World::Limb& v, const typename World::Limb& unit, bool more,
                   const typename World::Limb& high, bool exact, ScaledRange<World>& r) {
    r.lowerRest = w.mulAdd(v, high, w.of(0), w.of(0), r.lowerTop);
    if (exact && !more) {
        r.upperTop = r.lowerTop;
        r.upperRest = r.lowerRest;
        return true;
    }
    typename World::Limb over = v;
    if (more) {
        typename World::Limb carry = w.of(0);
        over = w.addCarry(v, unit, carry);
        if (!w.isZero(carry)) return false;
    }
    // over * (high + 1)
    r.upperRest = w.mulAdd(over, high, over, w.of(0), r.upperTop);
    return true;
}

// The integer to print for a Number v, with its last digits' 0s: of those
// between `Low` and `High`, which are halfway to the Numbers beside v and which
// v's even mantissa takes in, a multiple of 10 if there is one, or else the one
// closest to v, the even one of two as close. They are measured in a power of 10
// of which there is one at least between the two, and of the next at most one.
//
// A World has Integer, and
//     floorOfNumber()          the integer v is, or is above
//     tensOf(s)                s / 10 * 10
//     isZero(n), next(n, by), isOdd(n)
//     order(n, half, bound)    how n, or n + 1/2, stands to a bound
enum class DecimalBound : uint8_t { Low, Number, High };

template <class World>
typename World::Integer shortestInteger(World& w, bool even) {
    using Integer = typename World::Integer;
    const auto inside = [&](const Integer& n) {
        const int low = w.order(n, false, DecimalBound::Low);
        if (low < 0 || (low == 0 && !even)) return false;
        const int high = w.order(n, false, DecimalBound::High);
        return high < 0 || (high == 0 && even);
    };
    const Integer s = w.floorOfNumber(), tens = w.tensOf(s), moreTens = w.next(tens, 10);
    if (!w.isZero(tens) && inside(tens)) return tens;
    if (inside(moreTens)) return moreTens;
    const Integer above = w.next(s, 1);
    if (!inside(s)) return above;
    if (!inside(above)) return s;
    const int half = w.order(s, true, DecimalBound::Number);
    if (half == 0) return w.isOdd(s) ? above : s;
    return half < 0 ? above : s;
}

}  // namespace bronze
