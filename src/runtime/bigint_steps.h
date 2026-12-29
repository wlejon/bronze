#pragma once

#include <cstddef>
#include <cstdint>

namespace bronze::runtime {

// What BigInts do in whole steps, over the arithmetic of support/limbs.h, as
// templates over the world they run in: numbers in memory (bignum.cpp), and
// integers that may be any (check/prove_bigint_steps.h).
//
// A World has Integer, 0 or more, Small, one that fits a limb, and
//     nothing(), product(a, b), isZero(a), isLess(a, b), difference(a, b)
//     quotient(a, d, rest)   of a by a Small, which leaves the quotient in `a`
//     timesPlus(a, m, s)     a = a * m + s, of two Smalls
//     noSmall(), isNothing(s), smallTimes(s, r, d)   s * r + d
//     smallRest(s, r)        s = s / r, and its rest

// base^e, for an e of 1 or more: result * square^e stays what is asked for.
template <class World>
typename World::Integer wholePower(World& w, const typename World::Integer& base, uint64_t e) {
    typename World::Integer square = base;
    while ((e & 1) == 0) {
        square = w.product(square, square);
        e >>= 1;
    }
    typename World::Integer result = square;
    while ((e >>= 1) != 0) {
        square = w.product(square, square);
        if (e & 1) result = w.product(result, square);
    }
    return result;
}

// The integer that is `count` digits, the first the highest: `perLimb` of them
// are gathered in a limb, and radix^perLimb is one too.
template <class World, class Digits>
typename World::Integer readDigits(World& w, const Digits& digit, size_t count, const typename World::Small& radix,
                                   uint32_t perLimb) {
    typename World::Integer number = w.nothing();
    for (size_t at = 0; at < count;) {
        typename World::Small gathered = digit(at), scale = radix;
        uint32_t held = 1;
        for (++at; held < perLimb && at < count; ++held, ++at) {
            gathered = w.smallTimes(gathered, radix, digit(at));
            scale = w.smallTimes(scale, radix, w.noSmall());
        }
        w.timesPlus(number, scale, gathered);
    }
    return number;
}

// The digits of a `number` that is not 0, the lowest first and the last not 0.
// `power` is radix^perLimb.
template <class World, class Emit>
void writeDigits(World& w, typename World::Integer number, const typename World::Small& radix,
                 const typename World::Small& power, uint32_t perLimb, const Emit& emit) {
    for (;;) {
        typename World::Small rest = w.quotient(number, power);
        const bool last = w.isZero(number);
        // The last limb ends where nothing is left of it; in any other a 0 on
        // top is a digit like the rest.
        for (uint32_t i = 0; i < perLimb; ++i) {
            emit(w.smallRest(rest, radix));
            if (last && w.isNothing(rest)) return;
        }
    }
}

// The one number from 0 up to below `whole` that differs from the number of
// this sign by a multiple of `whole`; `low` is what its magnitude has over a
// multiple.
template <class World>
typename World::Integer wrapUnsigned(World& w, bool negative, const typename World::Integer& low,
                                     const typename World::Integer& whole) {
    if (!negative || w.isZero(low)) return low;
    return w.difference(whole, low);
}

// And the one from -half up to below `half`, of which `whole` is twice: as a
// magnitude and a sign.
template <class World>
typename World::Integer wrapSigned(World& w, bool negative, const typename World::Integer& low,
                                   const typename World::Integer& half, const typename World::Integer& whole, bool& below) {
    typename World::Integer wrapped = wrapUnsigned(w, negative, low, whole);
    below = !w.isLess(wrapped, half);
    return below ? w.difference(whole, wrapped) : wrapped;
}

}  // namespace bronze::runtime
