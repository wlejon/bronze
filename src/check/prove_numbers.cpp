#include "check/prove_numbers.h"

#include <algorithm>

namespace bronze::check {

using namespace brass::verify;
using Word = BitWord;
using W = NumberWorld;

namespace {

Word bin(BVOp op, Word a, Word b) { return {a.explorer, a.explorer->context().make_binary(op, a.node, b.node, 64)}; }
SymBool test(BVOp op, Word a, Word b) { return {a.explorer, a.explorer->context().make_binary(op, a.node, b.node, 1)}; }
SymBool both(SymBool a, SymBool b) { return {a.explorer, a.explorer->context().make_binary(BVOp::And, a.node, b.node, 1)}; }
SymBool isnt(SymBool a) { return {a.explorer, a.explorer->context().make_unary(BVOp::Not, a.node, 1)}; }

struct NotShown {
    const char* what;
};
void claim(bool holds, const char* what) {
    if (!holds) throw NotShown{what};
}

constexpr uint64_t kMantissa = kNumberUnit - 1;

// The magnitude of the Numbers of one exponent field.
Word ofField(W& w, uint64_t field, const std::string& name) { return w.any(name, 52) | (field << 52); }
uint64_t hidden(uint64_t field) { return field ? kNumberUnit : 0; }
int64_t exponentOf(uint64_t field) { return field ? static_cast<int64_t>(field) : 1; }

// One case of a proof: `body` along every way through it.
void theCase(OperatorProof& proof, const std::string& name, const std::function<void(W&)>& body) {
    if (!proof.failure.empty()) return;
    BVContext ctx;
    PathExplorer explorer(ctx, ctx.make_const(1, 1));
    std::string failure;
    uint32_t ends = 0;
    const bool all = explorer.explore([&] {
        if (!failure.empty()) return;
        const auto fails = [&](const char* what) {
            // Facts may have ruled the way out.
            if (!explorer.impossible(explorer.pathCondition())) failure = what;
        };
        try {
            W w(explorer);
            body(w);
            ++ends;
        } catch (const NotShown& e) {
            fails(e.what);
        } catch (const PathExplorer::PathFailure& e) {
            fails(e.what());
        }
    });
    if (failure.empty() && !all) failure = "too many paths";
    if (failure.empty() && ends == 0) failure = "cannot happen";
    proof.add(explorer.stats());
    if (!failure.empty()) proof.failure = name + ": " + failure;
}

OperatorProof done(OperatorProof proof) {
    proof.proven = proof.failure.empty();
    return proof;
}

}  // namespace

Word constantLike(Word a, uint64_t c) { return {a.explorer, a.explorer->context().make_const(c, 64)}; }
Word operator&(Word a, Word b) { return bin(BVOp::And, a, b); }
Word operator|(Word a, Word b) { return bin(BVOp::Or, a, b); }
Word operator+(Word a, Word b) { return bin(BVOp::Add, a, b); }
Word operator-(Word a, Word b) { return bin(BVOp::Sub, a, b); }
Word operator<<(Word a, Word by) {
    if (by >= 64) throw PathExplorer::PathFailure("shifts by a word or more");
    return bin(BVOp::Shl, a, by);
}
Word operator>>(Word a, Word by) {
    if (by >= 64) throw PathExplorer::PathFailure("shifts by a word or more");
    return bin(BVOp::LShr, a, by);
}
Word operator<<(Word a, int by) { return a << constantLike(a, static_cast<uint64_t>(static_cast<int64_t>(by))); }
Word operator>>(Word a, int by) { return a >> constantLike(a, static_cast<uint64_t>(static_cast<int64_t>(by))); }
SymBool operator==(Word a, Word b) { return test(BVOp::Eq, a, b); }
SymBool operator!=(Word a, Word b) { return test(BVOp::Ne, a, b); }
SymBool operator<(Word a, Word b) { return test(BVOp::Ult, a, b); }
SymBool operator>(Word a, Word b) { return test(BVOp::Ugt, a, b); }
SymBool operator<=(Word a, Word b) { return test(BVOp::Ule, a, b); }
SymBool operator>=(Word a, Word b) { return test(BVOp::Uge, a, b); }

int W::leadingZeros(Word a) {
    // A rest is less than its divisor: said where it is first of use, since
    // each fact is part of every question that follows.
    if (!rests_.empty() && rests_.back().rest.node == a.node) {
        if (stop_) throw AtRest{};
        given(a < rests_.back().divisor);
    }
    // Half of what is left at a time.
    int low = 0, high = 63;
    if (a == uint64_t{0}) throw PathExplorer::PathFailure("counts the leading zeros of 0");
    while (low < high) {
        const int middle = (low + high) / 2;
        if (a >= (uint64_t{1} << (63 - middle))) high = middle;
        else low = middle + 1;
    }
    return low;
}

int64_t W::count(Word a) {
    for (const int64_t c : counts_) {
        if (a == static_cast<uint64_t>(c)) return c;
    }
    throw PathExplorer::PathFailure("a count is not what the case says");
}

Word W::shiftedRest(Word r, int by, Word m) {
    // What the machine does in one word.
    if (by < 0 || by > 11) throw PathExplorer::PathFailure("moves bits out of a word");
    // A rest by the same divisor, one of 53 bits, needs no asking.
    const bool again = !rests_.empty() && rests_.back().rest.node == r.node && rests_.back().divisor.node == m.node;
    if (!again) {
        if (m == uint64_t{0}) throw PathExplorer::PathFailure("divides by 0");
        if (m >= (uint64_t{1} << 53)) throw PathExplorer::PathFailure("divides by more than a mantissa");
        if (by > 0 && r >= (uint64_t{1} << (64 - by))) throw PathExplorer::PathFailure("moves bits out of a word");
    }
    const Word rest = any("rest" + std::to_string(rests_.size()));
    rests_.push_back({r, m, rest, by});
    return rest;
}

Word W::any(const std::string& name, uint32_t bits) {
    const auto v = ctx_.make_var(name, bits);
    return {&explorer_, bits == 64 ? v : ctx_.make_zext(v, 64 - bits)};
}

NumberAlgorithms NumberAlgorithms::runtime() {
    return {[](W& w, Word b) { return bronze::toInt32Far(w, b); },
            [](W& w, Word v, SymBool more, int64_t s) { return bronze::nearestNumber(w, v, more, s); },
            [](W& w, Leading& n, Word d, int bits) { bronze::takeDigit(w, n, d, bits); },
            [](W& w, Word m) { return bronze::wholeOf(w, m); },
            [](W& w, uint32_t limbs, Word limb, SymBool negative, Word bits, const std::function<int()>& far) {
                return bronze::orderWithNumber(w, limbs, limb, negative, bits, far);
            },
            [](W& w, Word n, Word d) { return bronze::remainderOf(w, n, d); },
            [](W& w, Word b, Word e) -> Power {
                if (bronze::powerIsNaN(w, b, e)) return {true, w.word(kNumberNaN), false};
                if (!brass::math::pow_may_be_a_case(b, e)) return {false, w.word(0), false};
                return brass::math::pow_case(w, b, e);
            }};
}

// 7.1.6: 2. If number is not finite or number is either +0 or -0, return +0.
//        3. Let int be truncate(R(number)). 4. Let int32bit be int modulo 2^32.
// (Which, 2^31 or more, is the int32 of the same 32 bits.)
OperatorProof proveToInt32Far(const NumberAlgorithms& run) {
    OperatorProof proof;
    for (uint64_t field = kNumberScale; field <= 2047; ++field) {
        theCase(proof, "exponent " + std::to_string(field), [&](W& w) {
            const Word magnitude = ofField(w, field, "mantissa");
            const bool negative = w.truth("negative");
            const Word answer = run.toInt32Far(w, negative ? magnitude | kNumberSign : magnitude);
            const int64_t shift = static_cast<int64_t>(field) - kNumberScale;
            Word modulo = w.word(0);  // of a NaN, an Infinity and a multiple of 2^32
            if (shift < 32) {
                // m * 2^shift, each doubling modulo 2^32.
                modulo = ((magnitude & kMantissa) | kNumberUnit) & uint64_t{0xFFFFFFFF};
                for (int64_t k = 0; k < shift; ++k) modulo = (modulo + modulo) & uint64_t{0xFFFFFFFF};
            }
            // -n modulo 2^32 is what added to n modulo 2^32 is a multiple of it.
            claim(answer < (uint64_t{1} << 32), "the answer is less than 2^32");
            claim(negative ? ((answer + modulo) & uint64_t{0xFFFFFFFF}) == uint64_t{0} : answer == modulo,
                  "the answer is the integer modulo 2^32");
        });
    }
    return done(proof);
}

// The Number value for x (6.1.6.1): the nearest there is, of 2^1024 too, and of
// two as near the one whose mantissa is even; 2^1024 stands for Infinity.
OperatorProof proveNearest(const NumberAlgorithms& run, uint32_t part, uint32_t parts) {
    OperatorProof proof;
    uint32_t at = 0;
    // x = (value + d) * 2^scale, 0 < d < 1 with `more` and else 0, and
    // 2^high <= x < 2^(high + 1).
    const auto one = [&](int zeros, int64_t high) {
        if (at++ % parts != part) return;
        theCase(proof, std::to_string(zeros) + " zeros, 2^" + std::to_string(high), [&](W& w) {
            const Word value = w.any("value");
            const SymBool more = w.truth("more");
            w.given(value >= (uint64_t{1} << (63 - zeros)));
            if (zeros) w.given(value < (uint64_t{1} << (64 - zeros)));
            if (zeros > 10) w.given(isnt(more));
            const int64_t scale = high - 63 + zeros;
            const Word answer = run.nearest(w, value, more, scale);
            if (high >= 1024) return claim(answer == kNumberInfinity, "2^1024 and more is Infinity");
            // The Numbers about x are the multiples of 2^place: n of them and
            // n + 1 are the ones beside it.
            const int64_t place = std::max<int64_t>(high - 52, -1074), below = place - scale;
            Word n = w.word(0);
            if (below <= 0) {
                n = value << static_cast<int>(-below);  // x itself
            } else if (below <= 64) {
                const Word rest = below == 64 ? value : value & ((uint64_t{1} << below) - 1);
                const uint64_t half = uint64_t{1} << (below - 1);
                if (below < 64) n = value >> static_cast<int>(below);
                const bool odd = (n & uint64_t{1}) != uint64_t{0};
                if (rest > half || (rest == half && (odd || more))) n = n + uint64_t{1};
            }  // or x is less than half of the first
            if (high == 1023 && n == (uint64_t{1} << 53)) return claim(answer == kNumberInfinity, "2^1024 is Infinity");
            const Word field = answer >> 52, fraction = answer & kMantissa;
            claim(field < uint64_t{0x7FF}, "the answer is finite, and not negative");
            if (field == uint64_t{0}) return claim(place == -1074 && fraction == n, "the answer is the nearest");
            const Word mantissa = fraction | kNumberUnit;
            if (field == static_cast<uint64_t>(place + kNumberScale)) return claim(mantissa == n, "the answer is the nearest");
            claim(field == static_cast<uint64_t>(place + kNumberScale + 1), "the answer has its exponent");
            claim(mantissa + mantissa == n, "the answer is the nearest");
        });
    };
    for (int64_t high = -1140; high <= 1030; ++high) one(0, high);
    // Of a value with zeros above it, where the ways part.
    for (int zeros = 1; zeros < 64; ++zeros) {
        for (const int64_t high : {-1077, -1075, -1074, -1073, -1050, -1023, -1022, -1021, 0, 1023, 1024}) one(zeros, high);
    }
    return done(proof);
}

// The digits so far are V = kept * 2^dropped + F, 0 <= F < 2^dropped, and F is 0
// where `more` does not hold; the next make V * 2^bits + digit. Where no more
// are kept that is kept * 2^(dropped + bits) + (F * 2^bits + digit), and the
// last part is less than 2^(dropped + bits), and 0 only where both are.
OperatorProof proveTakeDigit(const NumberAlgorithms& run) {
    OperatorProof proof;
    for (int bits = 1; bits <= 5; ++bits) {
        for (const int64_t dropped : {0, 3, 900}) {
            theCase(proof, std::to_string(bits) + " bits, " + std::to_string(dropped) + " dropped", [&](W& w) {
                const Word kept = w.any("kept"), digit = w.any("digit");
                const SymBool more = w.truth("more");
                w.given(digit < (uint64_t{1} << bits));
                if (dropped == 0) w.given(isnt(more));
                else w.given(kept >= (uint64_t{1} << 59));
                NumberAlgorithms::Leading n{kept, dropped, more};
                run.takeDigit(w, n, digit, bits);
                if (n.dropped == 0) {
                    claim(dropped == 0 && !n.more, "nothing is dropped");
                    claim((n.kept >> bits) == kept && (n.kept & ((uint64_t{1} << bits) - 1)) == digit, "the digit is kept");
                    return;
                }
                claim(n.dropped == dropped + bits, "the digit's bits are counted");
                claim(n.kept == kept, "what is kept stays");
                claim(n.kept >= (uint64_t{1} << 59), "more bits are kept than a Number has");
                const bool some = n.more, any = more || digit != uint64_t{0};
                claim(some == any, "whether anything was dropped is known");
            });
        }
    }
    return done(proof);
}

OperatorProof proveWholeOf(const NumberAlgorithms& run) {
    OperatorProof proof;
    for (uint64_t field = 0; field < 2047; ++field) {
        theCase(proof, "exponent " + std::to_string(field), [&](W& w) {
            const Word magnitude = ofField(w, field, "mantissa");
            w.given(magnitude != uint64_t{0});
            w.expect(exponentOf(field));
            const Word mantissa = (magnitude & kMantissa) | hidden(field);
            const int64_t shift = exponentOf(field) - kNumberScale;
            const WholeNumber<W> n = run.wholeOf(w, magnitude);
            // R(d) = mantissa * 2^shift.
            if (shift >= 0) {
                return claim(n.whole && n.shift == shift && n.mantissa == mantissa, "the integer is the Number");
            }
            const bool integer = shift > -53 && (mantissa & ((uint64_t{1} << -shift) - 1)) == uint64_t{0};
            claim(n.whole == integer, "it is known whether the Number is an integer");
            if (!integer) return;
            claim(n.shift == 0, "the integer is the Number");
            claim((n.mantissa << static_cast<int>(-shift)) == mantissa && n.mantissa < (uint64_t{1} << 53), "the integer is the Number");
        });
    }
    return done(proof);
}

OperatorProof proveOrderWithNumber(const NumberAlgorithms& run) {
    OperatorProof proof;
    for (uint32_t limbs = 0; limbs <= 3; ++limbs) {
        for (uint64_t field = 0; field <= 2047; ++field) {
            // From 2^64 on, and below 2^-1, nothing more is told apart.
            if ((field > 1090 && field < 2046) || (field > 3 && field < 1020)) continue;
            theCase(proof, std::to_string(limbs) + " limbs, exponent " + std::to_string(field), [&](W& w) {
                const Word limb = w.any("limb"), magnitude = ofField(w, field, "mantissa");
                if (limbs == 1) w.given(limb != uint64_t{0});
                const SymBool minus = w.truth("minus"), under = w.truth("under");
                if (limbs == 0) w.given(isnt(minus));
                w.expect(exponentOf(field));
                const int far = w.truth("far less") ? -1 : w.truth("far same") ? 0 : 1;
                const bool negative = under;
                const int answer = run.orderWithNumber(w, limbs, limb, minus, negative ? magnitude | kNumberSign : magnitude, [&] {
                    claim(limbs > 1 && field >= 1023 + 64 && field < 2047, "only two that may be long are compared as such");
                    return far;
                });
                const Word fraction = magnitude & kMantissa, mantissa = fraction | hidden(field);
                if (field == 2047 && fraction != uint64_t{0}) return claim(answer == 2, "nothing stands to a NaN");
                // The order of the magnitudes, and then of the two.
                int order = 0;
                const bool nothing = field == 0 && mantissa == uint64_t{0};
                if (nothing) order = limbs == 0 ? 0 : 1;
                else if (limbs == 0 || field == 2047) order = -1;
                else if (field >= 1023 + 64) order = limbs == 1 ? -1 : far;
                else if (limbs > 1) order = 1;
                else {
                    const int64_t shift = exponentOf(field) - kNumberScale;
                    if (shift >= 0) {
                        const Word integer = mantissa << static_cast<int>(shift);
                        order = limb < integer ? -1 : limb > integer ? 1 : 0;
                    } else if (shift <= -53) {
                        order = 1;  // a limb is 1 at least
                    } else {
                        // limb * 2^-shift to the mantissa, where the first is
                        // no more than a word.
                        const int up = static_cast<int>(-shift);
                        if (limb >= (uint64_t{1} << (64 - up))) order = 1;
                        else {
                            const Word scaled = limb << up;
                            order = scaled < mantissa ? -1 : scaled > mantissa ? 1 : 0;
                        }
                    }
                }
                const bool below = minus;
                const int a = limbs == 0 ? 0 : below ? -1 : 1, b = nothing ? 0 : negative ? -1 : 1;
                const int right = a != b ? (a < b ? -1 : 1) : below ? -order : order;
                claim(answer == right, "the order is that of the two mathematical values");
            });
        }
    }
    return done(proof);
}

// 6.1.6.1.6 Number::remainder ( n, d ):
//   1. If n is NaN or d is NaN, return NaN. 2. If n is +inf or -inf, return NaN.
//   3. If d is +inf or -inf, return n. 4. If d is +0 or -0, return NaN.
//   5. If n is +0 or -0, return n. 7. Let quotient be R(n) / R(d).
//   8. Let q be truncate(quotient). 9. Let r be R(n) - (R(d) * q).
//   10. If r = 0 and n < -0, return -0. 11. Return F(r).
OperatorProof proveRemainder(const NumberAlgorithms& run, uint32_t part, uint32_t parts) {
    OperatorProof proof;
    uint32_t at = 0;
    const auto one = [&](uint64_t nf, uint64_t df, bool steps) {
        if (at++ % parts != part) return;
        theCase(proof, "exponents " + std::to_string(nf) + " and " + std::to_string(df), [&](W& w) {
            const Word an = ofField(w, nf, "n"), ad = ofField(w, df, "d");
            const Word sign = w.any("negative", 1) << 63, n = an | sign;
            const Word mn = (an & kMantissa) | hidden(nf), md = (ad & kMantissa) | hidden(df);
            const int64_t en = exponentOf(nf), ed = exponentOf(df);
            for (const int64_t c : {en - ed, ed, en}) w.expect(c);
            if (steps) w.stopAtRest();
            Word answer = n;
            bool stopped = false;
            try {
                answer = run.remainder(w, n, ad | (w.any("under", 1) << 63));
            } catch (const W::AtRest&) {
                stopped = true;
            }
            const bool noNumber = (nf == 2047) || (df == 2047 && md != kNumberUnit) || (df == 0 && md == uint64_t{0});
            if (noNumber) return claim((answer & ~kNumberSign) > kNumberInfinity, "there is no remainder");
            // The dividend is less than the divisor, so q is 0. (Of two mantissas
            // that are not the last exponent's, the higher exponent has the more.)
            if (df == 2047 || en < ed || (en == ed && mn < md)) return claim(answer == n, "the dividend is what is left");
            // r is |n| less q * |d|, less than |d|: by the rests taken one after
            // another, (mn * 2^(en - ed)) modulo md, times 2^(ed - 1075).
            const auto& rests = w.rests();
            claim(!rests.empty() && rests[0].by == 0 && rests[0].of == mn, "the rest is of the dividend");
            int64_t moved = 0;
            for (size_t i = 0; i < rests.size(); ++i) {
                claim(rests[i].divisor == md, "the rest is by the divisor");
                if (i) claim(rests[i].of == rests[i - 1].rest, "each rest is of the last");
                moved += rests[i].by;
            }
            claim(moved == en - ed, "the dividend is moved to the divisor's place");
            if (stopped) return;
            const Word r = rests.back().rest;
            claim((answer & kNumberSign) == sign, "the remainder has the dividend's sign");
            const Word magnitude = answer & ~kNumberSign;
            if (r == uint64_t{0}) return claim(magnitude == uint64_t{0}, "nothing is left");
            // Its highest bit is a normal Number's, 2^52, with an exponent less by
            // as many places as it is moved up, or the exponent is the least.
            const int64_t up = std::min<int64_t>(w.leadingZeros(r) - 11, ed - 1);
            const Word placed = r << static_cast<int>(up);
            claim(up >= 0 && (placed >> static_cast<int>(up)) == r, "the remainder is less than the divisor");
            const Word fraction = magnitude & kMantissa, field = magnitude >> 52;
            if (placed < kNumberUnit) {
                return claim(up == ed - 1 && field == uint64_t{0} && fraction == placed, "the remainder is what is left");
            }
            claim(field == static_cast<uint64_t>(ed - up) && (fraction | kNumberUnit) == placed, "the remainder is what is left");
        });
    };
    // The exponents' difference counts the steps, and no more than the divisor's
    // says how far what is left can move up, 52 places at most.
    for (uint64_t df = 0; df <= 56; ++df) one(df, df, false);
    for (const uint64_t df : {1023, 2045, 2046, 2047}) one(df, df, false);
    for (uint64_t nf = 0; nf <= 2047; ++nf) one(nf, 1, true);
    for (const uint64_t df : {0, 30, 60, 1023, 2046, 2047}) {
        for (const uint64_t nf : {0, 1, 29, 31, 61, 1022, 1024, 1035, 2045, 2046, 2047}) one(nf, df, true);
    }
    return done(proof);
}

// 6.1.6.1.3 Number::exponentiate ( base, exponent ). Step 13, "an
// implementation-approximated Number value representing R(base) raised to
// R(exponent)", is worked out of |base|, and has the sign that power has.
OperatorProof provePowerCases(const NumberAlgorithms& run) {
    OperatorProof proof;
    // Exponents under 1 are no integers and those of 2^53 and more even ones,
    // whichever they are: one case is any of them.
    for (uint64_t field = 0; field <= 2047; field = field == 1 ? 1023 : field == 1076 ? 2047 : field + 1) {
        theCase(proof, "an exponent of field " + std::to_string(field), [&](W& w) {
            constexpr uint64_t kOne = uint64_t{1023} << 52;
            Word ae = ofField(w, field, "exponent");
            if (field == 1 || field == 1076) {
                const Word any = w.any("field", 11);
                w.given(any >= field);
                w.given(any < uint64_t{field == 1 ? 1023u : 2047u});
                ae = w.any("exponent", 52) | (any << 52);
            }
            const Word base = w.any("base"), ab = base & ~kNumberSign;
            const bool under = w.truth("under");
            const NumberAlgorithms::Power power = run.power(w, base, under ? ae | kNumberSign : ae);
            const auto is = [&](uint64_t bits) { claim(power.answered && power.answer == bits, "the answer is the standard's"); };
            const auto isNaN = [&] { claim(power.answered && (power.answer & ~kNumberSign) > kNumberInfinity, "the answer is NaN"); };
            // 1. If exponent is NaN, return NaN. 2. If exponent is either +0 or -0, return 1.
            if (field == 2047 && ae != kNumberInfinity) return isNaN();
            if (field == 0 && ae == uint64_t{0}) return is(kOne);
            // 3. If base is NaN, return NaN.
            if (ab > kNumberInfinity) return isNaN();
            // An odd integral Number is an odd mantissa times 2^0, or one whose
            // bits below 2^0 are 0 and whose bit there is not.
            const Word mantissa = (ae & kMantissa) | hidden(field);
            const int64_t shift = exponentOf(field) - kNumberScale;
            bool integral = shift >= 0, odd = false;
            if (shift == 0) odd = (mantissa & uint64_t{1}) != uint64_t{0};
            if (shift < 0 && shift > -53) {
                integral = (mantissa & ((uint64_t{1} << -shift) - 1)) == uint64_t{0};
                odd = integral && ((mantissa >> static_cast<int>(-shift)) & uint64_t{1}) != uint64_t{0};
            }
            if (field == 2047) integral = false;
            const bool negative = (base & kNumberSign) != uint64_t{0};
            // 4. and 5.: a base of +inf or -inf. 6. and 7.: of +0 or -0.
            const uint64_t sign = negative && odd ? kNumberSign : 0;
            if (ab == kNumberInfinity) return is((under ? 0 : kNumberInfinity) | sign);
            if (ab == uint64_t{0}) return is((under ? kNumberInfinity : 0) | sign);
            // 9. and 10.: an exponent of +inf or -inf.
            if (field == 2047) {
                if (ab > kOne) return is(under ? 0 : kNumberInfinity);
                if (ab == kOne) return isNaN();
                return is(under ? kNumberInfinity : 0);
            }
            // 12. If base < -0 and exponent is not an integral Number, return NaN.
            if (negative && !integral) return isNaN();
            if (power.answered) {
                claim(!negative && ab == kOne, "only of 1 is the power known here");
                return is(kOne);
            }
            claim(power.negative == (sign != 0), "the power has its sign");
        });
    }
    return done(proof);
}

}  // namespace bronze::check
