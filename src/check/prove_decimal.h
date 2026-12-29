#pragma once

#include <functional>

#include "check/prove_bigint_steps.h"
#include "check/prove_limbs.h"
#include "support/decimal_steps.h"

// That decimal digits read as a Number, and a Number's digits, are the
// standard's (support/decimal_steps.h), for every power of ten there is an
// approximation of.
namespace bronze::check {

// A power of 10 in which a Number and the middles to the ones beside it are
// measured, where they fall in any way.
class DigitLine {
public:
    // 10h + past, of the h there is.
    struct Integer {
        int past;
        friend bool operator==(const Integer&, const Integer&) = default;
    };
    // The integer v is or is above ends in `last`.
    enum class Apart { More, OneUnit, PowerOfTwo };
    DigitLine(WholeWorld& w, int last, Apart apart);

    Integer floorOfNumber() { return {last_}; }
    Integer tensOf(const Integer& s) { return {s.past / 10 * 10}; }
    bool isZero(const Integer& n);
    Integer next(const Integer& n, int by) { return {n.past + by}; }
    bool isOdd(const Integer& n) { return n.past % 2 != 0; }
    int order(const Integer& n, bool half, DecimalBound bound);

    // What is known, asking nothing.
    bool isInside(const Integer& n, bool even) const;
    bool isOutside(const Integer& n, bool even) const;
    // That n is farther from the Number than m, or as far and m is even.
    bool isFarther(const Integer& n, const Integer& m) const;

private:
    Poly at(const Integer& n) const;
    WholeWorld& w_;
    int last_;
    Poly unit_, tens_, bounds_[3];
};

struct DecimalAlgorithms {
    using L = Integers;
    std::function<ScaledNumber<L>(L&, const L::Limb&, const L::Limb&, const L::Limb&, bool)> timesPower;
    std::function<int(L&, const L::Limb&, const ScaledNumber<L>&)> orderToScaled;
    std::function<bool(L&, const L::Limb&, const L::Limb&, bool, const L::Limb&, bool, ScaledRange<L>&)> rangeOfScaled;
    std::function<DigitLine::Integer(DigitLine&, bool)> shortestInteger;
    static DecimalAlgorithms runtime();
};

LimbProof proveOrderToScaled(const DecimalAlgorithms& run);
LimbProof proveRangeOfScaled(const DecimalAlgorithms& run);
LimbProof proveShortestInteger(const DecimalAlgorithms& run);

}  // namespace bronze::check
