#include "check/prove_decimal.h"

#include "check/limb_cases.h"

namespace bronze::check {

using L = Integers;
using Limb = L::Limb;
using Integer = DigitLine::Integer;

namespace {
void claim(bool holds, const char* what) {
    if (!holds) throw Integers::Refuted{std::string("not shown: ") + what};
}
}  // namespace

DecimalAlgorithms DecimalAlgorithms::runtime() {
    return {[](L& w, const Limb& c, const Limb& high, const Limb& low, bool exact) {
                return bronze::timesPower(w, c, high, low, exact);
            },
            [](L& w, const Limb& n, const ScaledNumber<L>& s) { return bronze::orderToScaled(w, n, s); },
            [](L& w, const Limb& v, const Limb& unit, bool more, const Limb& high, bool exact, ScaledRange<L>& r) {
                return bronze::rangeOfScaled(w, v, unit, more, high, exact, r);
            },
            [](DigitLine& w, bool even) { return bronze::shortestInteger(w, even); }};
}

// The value is c * (power + t): c * power where the power is exact, and else
// more, by less than c.
LimbProof proveOrderToScaled(const DecimalAlgorithms& run) {
    return prove([&](LimbProof& proof) {
        for (const bool exact : {false, true}) {
            theCase(proof, exact ? "a power that is exact" : "a power cut off", [&](L& w) {
                const Limbs c = w.number(1), power = w.number(2), n = w.number(1);
                w.given(c[0].p - Poly(1));
                const Poly least = c[0].p * w.value(power, 0, 2), at = n[0].p * w.power(2);
                const ScaledNumber<L> s = run.timesPower(w, c[0], power[1], power[0], exact);
                w.claimEqual(s.top.p * w.power(2) + s.mid.p * w.base() + s.low.p, least, "the product with the power");
                w.lookUpTo(2);
                switch (run.orderToScaled(w, n[0], s)) {
                    case kUndecided: return;
                    case 0:
                        claim(exact, "only what is known is the same");
                        w.claim(least - at, "the integer is the value");
                        w.claim(at - least, "the integer is the value");
                        return;
                    case 1: return w.claim(at - least - (exact ? Poly(1) : c[0].p), "the integer is more");
                    default: return w.claim(least - at - Poly(exact ? 1 : 0), "the integer is less");
                }
            });
        }
    });
}

// The value is (v + d * unit) * (power + t), 0 <= d, t < 1.
LimbProof proveRangeOfScaled(const DecimalAlgorithms& run) {
    return prove([&](LimbProof& proof) {
        for (const bool exact : {false, true}) {
            for (const bool more : {false, true}) {
                theCase(proof, std::string(exact ? "exact" : "cut off") + (more ? ", with more digits" : ""), [&](L& w) {
                    const Limbs v = w.number(1), unit = w.number(1), power = w.number(1);
                    ScaledRange<L> r;
                    if (!run.rangeOfScaled(w, v[0], unit[0], more, power[0], exact, r)) return;
                    const Poly B = w.base();
                    w.claimEqual(r.lowerTop.p * B + r.lowerRest.p, v[0].p * power[0].p, "the least it can be");
                    const Poly most = v[0].p + (more ? unit[0].p : Poly()), times = power[0].p + Poly(exact ? 0 : 1);
                    // Of an exact power the bound may be a whole one too high.
                    const Poly upper = w.settled(r.upperTop.p * B + r.upperRest.p - most * times);
                    claim(upper.isZero() || (exact && more && upper == w.settled(most)), "the most it can be");
                });
            }
        }
    });
}

DigitLine::DigitLine(WholeWorld& w, int last, Apart apart) : w_(w), last_(last) {
    const bool powerOfTwo = apart == Apart::PowerOfTwo;
    unit_ = w.unknown();
    tens_ = w.unknown();  // h of the units
    const Poly number = w.unknown(), off = w.unknown();
    w.given(unit_ - Poly(1));
    // What lies between is more than a unit and less than ten. (It is one unit
    // only where 2^0 is 10^0, and the Number then an integer: the test of
    // decimalUnit goes through every exponent.)
    const Poly between = powerOfTwo ? off + off + off : off + off;
    if (apart == Apart::OneUnit) {
        w.given(between - unit_);
        w.given(unit_ - between);
    } else {
        w.given(between - unit_ - Poly(1));
    }
    w.given(unit_ * Poly(10) - Poly(1) - between);
    bounds_[0] = number - off;
    bounds_[1] = number;
    bounds_[2] = powerOfTwo ? number + off + off : number + off;
    w.given(bounds_[0] - Poly(1));
    const Poly floor = at({last});
    w.given(number - floor);
    w.given(apart == Apart::OneUnit ? floor - number : floor + unit_ - Poly(1) - number);
}

Poly DigitLine::at(const Integer& n) const { return tens_ * Poly(10) + unit_ * Poly(n.past); }

bool DigitLine::isZero(const Integer& n) {
    if (n.past != 0) return false;
    if (w_.isLess(Poly(), tens_)) {
        w_.given(tens_ - unit_);
        return false;
    }
    return true;
}

int DigitLine::order(const Integer& n, bool half, DecimalBound bound) {
    const Poly integer = at(n) + at(n) + (half ? unit_ : Poly()), other = bounds_[static_cast<int>(bound)] * Poly(2);
    if (w_.isLess(integer, other)) return -1;
    return w_.isLess(other, integer) ? 1 : 0;
}

bool DigitLine::isInside(const Integer& n, bool even) const {
    const Poly strictly(even ? 0 : 1);
    return w_.shown(at(n) - bounds_[0] - strictly) && w_.shown(bounds_[2] - at(n) - strictly);
}

bool DigitLine::isOutside(const Integer& n, bool even) const {
    const Poly strictly(even ? 1 : 0);
    return w_.shown(bounds_[0] - at(n) - strictly) || w_.shown(at(n) - bounds_[2] - strictly);
}

bool DigitLine::isFarther(const Integer& n, const Integer& m) const {
    const Poly number = bounds_[1], a = at(n), b = at(m), strictly(m.past % 2 ? 1 : 0);
    // Of n below the Number and above it, each to m on either side.
    const auto away = [&](const Poly& p, bool under) { return under ? number - p : p - number; };
    for (const bool nUnder : {true, false}) {
        if (!w_.shown(away(a, nUnder))) continue;
        for (const bool mUnder : {true, false}) {
            if (w_.shown(away(b, mUnder)) && w_.shown(away(a, nUnder) - away(b, mUnder) - strictly)) return true;
        }
    }
    return false;
}

// 6.1.6.1.20 Number::toString, step 5: let n, k, and s be integers such that
// k >= 1, 10^(k-1) <= s < 10^k, F(s * 10^(n - k)) is x, and k is as small as
// possible; and of several s, the closest to x, and the even one of two as close.
// (What is between the middles is what is read as x, and a middle where x's
// mantissa is even. Fewer digits are a multiple of a higher power of 10.)
LimbProof proveShortestInteger(const DecimalAlgorithms& run) {
    return prove([&](LimbProof& proof) {
        for (int last = 0; last < 10; ++last) {
            for (const DigitLine::Apart apart : {DigitLine::Apart::More, DigitLine::Apart::OneUnit, DigitLine::Apart::PowerOfTwo}) {
                for (const bool even : {false, true}) {
                    // A power of two has an even mantissa.
                    if (!even && apart == DigitLine::Apart::PowerOfTwo) continue;
                    try {
                        proof.ways += WholeWorld::everyWay([&](WholeWorld& w) {
                            DigitLine line(w, last, apart);
                            const Integer n = run.shortestInteger(line, even);
                            if (w.shown(Poly(-1))) return;  // no Number falls so
                            claim(line.isInside(n, even), "the digits are read as the Number");
                            // No other multiple of 10 is: the next ones are past the bounds.
                            for (int tens = -10; tens <= 20; tens += 10) {
                                const Integer other{tens};
                                if (!(other == n)) claim(line.isOutside(other, even), "there are no fewer digits");
                            }
                            if (n.past % 10 == 0) return;
                            for (int by = -1; by <= 2; ++by) {
                                const Integer other{last + by};
                                if (other == n) continue;
                                claim(line.isOutside(other, even) || line.isFarther(other, n), "no others are closer");
                            }
                        });
                    } catch (const Integers::Refuted& r) {
                        throw Integers::Refuted{r.why + " (a last digit " + std::to_string(last) +
                                                (apart == DigitLine::Apart::PowerOfTwo ? ", a power of two" : "") + (even ? ", even)" : ", odd)")};
                    }
                }
            }
        }
    });
}

}  // namespace bronze::check
