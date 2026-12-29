#pragma once

#include <cstdint>

namespace bronze {

// Numbers as the integers they are made of, as templates over the world they
// run in: machine words (number_world.h), and words that may be any
// (check/prove_numbers.h).
//
// A World has Word, 64 bits with the operators of C++ (a comparison is what the
// World branches on), and
//     word(c)                a constant
//     leadingZeros(a)        of a word that is not 0, as an int
//     shiftedRest(r, k, m)   r * 2^k modulo m, of r < m < 2^53 and k <= 11
//     rest(a, m)             a modulo m

inline constexpr uint64_t kNumberSign = uint64_t{1} << 63;
inline constexpr uint64_t kNumberInfinity = uint64_t{0x7FF} << 52;
inline constexpr uint64_t kNumberNaN = uint64_t{0x7FF8} << 48;
inline constexpr uint64_t kNumberUnit = uint64_t{1} << 52;  // the lowest mantissa of a normal Number
inline constexpr int kNumberScale = 1075;

// A finite Number is mantissa * 2^(exponent - 1075), the sign apart.
template <class World>
struct NumberParts {
    typename World::Word mantissa, exponent;
};

template <class World>
NumberParts<World> partsOf(World& w, typename World::Word bits) {
    const typename World::Word field = (bits >> 52) & uint64_t{0x7FF}, fraction = bits & (kNumberUnit - 1);
    if (field == uint64_t{0}) return {fraction, w.word(1)};
    return {fraction | kNumberUnit, field};
}

// The integer a finite Number that is not 0 is: mantissa * 2^shift, the shift
// 0 or more, or none.
template <class World>
struct WholeNumber {
    bool whole;
    typename World::Word mantissa;
    int64_t shift;
};

template <class World>
WholeNumber<World> wholeOf(World& w, const typename World::Word& magnitude) {
    const NumberParts<World> parts = partsOf(w, magnitude);
    const int64_t shift = w.count(parts.exponent) - kNumberScale;
    if (shift >= 0) return {true, parts.mantissa, shift};
    // An integer has no bit below its point.
    if (shift <= -53) return {false, parts.mantissa, 0};
    const int below = static_cast<int>(-shift);
    if ((parts.mantissa & ((uint64_t{1} << below) - 1)) != uint64_t{0}) return {false, parts.mantissa, 0};
    return {true, parts.mantissa >> below, 0};
}

// How a BigInt of `limbs` limbs, the lowest `limb`, stands to a Number: -1, 0,
// 1, or 2 for a NaN. `far()` is the order of its magnitude to that of a Number
// of 2^64 or more, which only more than one limb can reach.
template <class World, class Truth, class Far>
int orderWithNumber(World& w, uint32_t limbs, const typename World::Word& limb, const Truth& negative,
                    const typename World::Word& bits, const Far& far) {
    using Word = typename World::Word;
    const Word magnitude = bits & ~kNumberSign;
    if (magnitude > kNumberInfinity) return 2;
    const bool under = (bits & kNumberSign) != uint64_t{0};
    if (magnitude == uint64_t{0}) return limbs == 0 ? 0 : negative ? -1 : 1;
    if (limbs == 0) return under ? 1 : -1;
    const bool minus = negative;
    if (minus != under) return minus ? -1 : 1;
    const int more = minus ? -1 : 1;  // where its magnitude is
    if (magnitude == kNumberInfinity) return -more;
    constexpr uint64_t kLimb = uint64_t{1023 + 64} << 52;  // 2^64
    if (magnitude >= kLimb) return limbs == 1 ? -more : far() * more;
    if (limbs > 1) return more;
    const NumberParts<World> parts = partsOf(w, magnitude);
    const int64_t shift = w.count(parts.exponent) - kNumberScale;
    if (shift <= -53) return more;  // less than 1
    const Word whole = shift < 0 ? parts.mantissa >> static_cast<int>(-shift) : parts.mantissa << static_cast<int>(shift);
    if (limb < whole) return -more;
    if (limb > whole) return more;
    if (shift >= 0) return 0;
    const uint64_t below = (uint64_t{1} << static_cast<int>(-shift)) - 1;
    return (parts.mantissa & below) == uint64_t{0} ? 0 : -more;
}

// ECMA-262 7.1.6 ToInt32 (its low 32 bits) of a Number of 2^52 or more, a NaN
// or an Infinity. Below, the processor's truncation is it.
template <class World>
typename World::Word toInt32Far(World& w, typename World::Word bits) {
    const typename World::Word field = (bits >> 52) & uint64_t{0x7FF};
    // A multiple of 2^32, or no integer at all.
    if (field >= uint64_t{kNumberScale + 32}) return w.word(0);
    const typename World::Word low = ((bits & (kNumberUnit - 1)) | kNumberUnit) << (field - uint64_t{kNumberScale});
    if ((bits & kNumberSign) != uint64_t{0}) return (w.word(0) - low) & uint64_t{0xFFFFFFFF};
    return low & uint64_t{0xFFFFFFFF};
}

// The Number nearest (top + d) * 2^scale, ties to the even one, for a `top`
// whose bit 63 is set and a d that is 0, or, with `more`, between 0 and 1: one
// that would be 2^1024 or more is Infinity.
template <class World, class Truth>
typename World::Word nearestOfTop(World& w, typename World::Word top, const Truth& more, int64_t scale) {
    // The value is at least 2^high and less than twice that.
    const int64_t high = scale + 63;
    if (high >= 1024) return w.word(kNumberInfinity);
    // The bits below the last a Number of that size has.
    const int64_t drop = high >= -1022 ? 11 : 11 + (-1022 - high);
    if (drop > 64) return w.word(0);
    const typename World::Word kept = drop == 64 ? w.word(0) : top >> static_cast<int>(drop);
    const uint64_t half = uint64_t{1} << (drop - 1);
    const typename World::Word rest = top & (half | (half - 1));
    // A mantissa that rounds up to 2^53 carries into the exponent, which is
    // what it should do, up to Infinity.
    const uint64_t below = drop == 11 ? static_cast<uint64_t>(high + 1022) << 52 : 0;
    const typename World::Word down = kept + below;
    if (rest < half) return down;
    if (rest == half && !more && (kept & uint64_t{1}) == uint64_t{0}) return down;
    return down + uint64_t{1};
}

// The same of any `value` but 0, which with `more` is at least 2^53: the last
// place a Number has is then not below it.
template <class World, class Truth>
typename World::Word nearestNumber(World& w, typename World::Word value, const Truth& more, int64_t scale) {
    const int zeros = w.leadingZeros(value);
    return nearestOfTop(w, value << zeros, more, scale - zeros);
}

// An integer read digit by digit: kept * 2^dropped, and with `more` some more,
// less than 2^dropped of it.
template <class World, class Truth>
struct LeadingBits {
    typename World::Word kept;
    int64_t dropped;
    Truth more;
};

// Takes the next digit, of `bits` bits, up to 5. Once a digit would not fit
// they are only counted, with whether any was not 0: 59 bits at least are kept
// by then.
template <class World, class Truth>
void takeDigit(World& w, LeadingBits<World, Truth>& n, const typename World::Word& digit, int bits) {
    if (n.dropped == 0 && (n.kept >> (64 - bits)) == uint64_t{0}) {
        n.kept = (n.kept << bits) | digit;
        return;
    }
    n.dropped += bits;
    n.more = w.either(n.more, digit != uint64_t{0});
}

// ECMA-262 6.1.6.1.6 Number::remainder. The rest is exact: it is the dividend
// less a whole number of divisors, less than the divisor, and of the dividend's
// sign.
template <class World>
typename World::Word remainderOf(World& w, typename World::Word n, typename World::Word d) {
    using Word = typename World::Word;
    const Word sign = n & kNumberSign, an = n & ~kNumberSign, ad = d & ~kNumberSign;
    if (an >= kNumberInfinity || ad > kNumberInfinity || ad == uint64_t{0}) return w.word(kNumberNaN);
    if (an < ad) return n;
    const NumberParts<World> x = partsOf(w, an), y = partsOf(w, ad);
    // Of the mantissas, the dividend's moved up to the divisor's place.
    Word rest = w.rest(x.mantissa, y.mantissa);
    for (int64_t left = w.count(x.exponent - y.exponent); left > 0; left -= 11) {
        rest = w.shiftedRest(rest, left < 11 ? static_cast<int>(left) : 11, y.mantissa);
    }
    if (rest == uint64_t{0}) return sign;
    // Up to where a normal Number's highest bit is, or as far as the exponent goes.
    const int64_t up = w.leadingZeros(rest) - 11, room = w.count(y.exponent) - 1;
    if (up > room) return sign | (rest << static_cast<int>(room));
    return sign | ((rest << static_cast<int>(up)) + (static_cast<uint64_t>(room - up) << 52));
}

// The cases of 6.1.6.1.3 Number::exponentiate where C's pow, which has the
// others (brass/runtime/pow_cases.hpp), answers 1.
template <class World>
bool powerIsNaN(World&, const typename World::Word& base, const typename World::Word& exponent) {
    constexpr uint64_t kOne = uint64_t{1023} << 52;
    const typename World::Word e = exponent & ~kNumberSign;
    if (e < kNumberInfinity) return false;
    if (e != kNumberInfinity) return true;
    return (base & ~kNumberSign) == kOne;
}

}  // namespace bronze
