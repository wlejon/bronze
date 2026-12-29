// The conversions: what they answer is what the standard defines.

#include "check/prove_bigint_steps.h"
#include "check/prove_decimal.h"
#include "check/prove_numbers.h"
#include "check/prove_text.h"
#include "codegen-brass/proof_tests.h"
#include "runtime/bigint_steps.h"

#include <doctest/doctest.h>

#include <functional>
#include <vector>

using namespace bronze;
using namespace bronze::proof_tests;
using check::OperatorProof;
using check::TextParts;
using check::TextWorld;

namespace {
void report(const char* what, const OperatorProof& p) {
    MESSAGE(std::string(what) << ": " << p.stats.paths << " paths, " << p.stats.queries << " queries");
    CHECK_MESSAGE(p.proven, p.failure);
    CHECK(p.stats.undecided == 0);
}
}  // namespace

TEST_CASE("operator proof: texts are equal, ordered and hashed by their units") {
    OperatorProof proofs[3];
    sideBySide(3, [&](size_t i) {
        const TextParts parts = TextParts::runtime();
        proofs[i] = i == 0 ? check::proveTextSame(parts, 5) : i == 1 ? check::proveTextBefore(parts, 5) : check::proveTextHash(parts, 17);
    });
    report("same", proofs[0]);
    report("before", proofs[1]);
    report("hash", proofs[2]);
}

TEST_CASE("operator proof: a wrong comparison or hash of texts is refuted") {
    using W = TextWorld;
    using Text = W::Text;
    std::vector<OperatorProof> proofs(6);
    sideBySide(proofs.size(), [&](size_t i) {
        TextParts parts = TextParts::runtime();
        switch (i) {
            case 0:  // the last unit is not looked at
                parts.same = [](W& w, const Text& a, const Text& b) {
                    if (w.length(a) != w.length(b)) return false;
                    for (uint32_t k = 0; k + 1 < w.length(a); ++k) if (!w.sameUnit(w.unit(a, k), w.unit(b, k))) return false;
                    return true;
                };
                proofs[i] = check::proveTextSame(parts, 3);
                break;
            case 1:  // the hash of the bytes and that of the units tell two spellings of one text apart
                parts.hash = [](W& w, const Text& t) {
                    W::Word h = w.seed(t.narrow ? 8 : 4, w.length(t));
                    for (const W::Unit u : t.units) h = w.step(h, w.withUnit(w.noWord(), u, 0));
                    return h;
                };
                proofs[i] = check::proveTextSame(parts, 3);
                break;
            case 2:  // units that fit a byte are not hashed as bytes
                parts.hash = [](W& w, const Text& t) {
                    if (t.narrow) return runtime::textHash(w, t);
                    W::Word h = w.seed(4, w.length(t));
                    for (uint32_t k = 0; k < w.length(t); ++k) h = w.step(h, w.withUnit(w.noWord(), w.unit(t, k), 0));
                    return h;
                };
                proofs[i] = check::proveTextHash(parts, 3);
                break;
            case 3:  // the longer of two that begin alike comes first
                parts.before = [](W& w, const Text& a, const Text& b) { return w.length(a) != w.length(b) && !runtime::textBefore(w, a, b); };
                proofs[i] = check::proveTextBefore(parts, 3);
                break;
            case 4:  // only the first units are looked at
                parts.before = [](W& w, const Text& a, const Text& b) -> bool {
                    if (a.units.empty() || b.units.empty()) return w.length(a) < w.length(b);
                    return w.unitBefore(w.unit(a, 0), w.unit(b, 0));
                };
                proofs[i] = check::proveTextBefore(parts, 3);
                break;
            default:  // equal texts are before one another
                parts.before = [](W& w, const Text& a, const Text& b) { return !runtime::textBefore(w, b, a); };
                proofs[i] = check::proveTextBefore(parts, 3);
        }
    });
    for (const OperatorProof& p : proofs) {
        MESSAGE(p.failure);
        CHECK_FALSE(p.proven);
    }
}

TEST_CASE("operator proof: a Number is read, rounded to, compared and divided as the integers it is made of") {
    const auto run = check::NumberAlgorithms::runtime();
    using Prove = std::function<OperatorProof(const check::NumberAlgorithms&)>;
    std::vector<std::pair<const char*, Prove>> proofs = {
        {"ToInt32 of 2^52 and more", check::proveToInt32Far},    {"the digits of a power of two", check::proveTakeDigit},
        {"a Number's integer", check::proveWholeOf},             {"a BigInt and a Number", check::proveOrderWithNumber},
        {"Number::exponentiate", check::provePowerCases}};
    constexpr uint32_t kParts = 8;
    for (uint32_t part = 0; part < kParts; ++part) {
        proofs.push_back({"Number::remainder", [part](const check::NumberAlgorithms& r) { return check::proveRemainder(r, part, kParts); }});
        proofs.push_back({"the nearest Number", [part](const check::NumberAlgorithms& r) { return check::proveNearest(r, part, kParts); }});
    }
    std::vector<OperatorProof> out(proofs.size());
    sideBySide(out.size(), [&](size_t i) {
        out[i] = proofs[i].second(run);
    });
    for (size_t i = 0; i < out.size(); ++i) report(proofs[i].first, out[i]);
}

TEST_CASE("operator proof: a wrong rounding, order or remainder of Numbers is refuted") {
    using A = check::NumberAlgorithms;
    using W = check::NumberWorld;
    using Word = check::BitWord;
    using check::SymBool;
    std::vector<OperatorProof> out(12);
    sideBySide(out.size(), [&](size_t i) {
        A run = A::runtime();
        switch (i) {
            case 0:  // the sign is dropped
                run.toInt32Far = [](W& w, Word b) { return toInt32Far(w, b & ~kNumberSign); };
                out[i] = check::proveToInt32Far(run);
                break;
            case 1:  // an Infinity is read as 2^1024 would be, and one exponent too few
                run.toInt32Far = [](W& w, Word b) -> Word {
                    if (((b >> 52) & uint64_t{0x7FF}) == uint64_t{kNumberScale + 31}) return w.word(0);
                    return toInt32Far(w, b);
                };
                out[i] = check::proveToInt32Far(run);
                break;
            case 2:  // what is below the word is forgotten
                run.nearest = [](W& w, Word v, SymBool, int64_t s) { return nearestNumber(w, v, false, s); };
                out[i] = check::proveNearest(run);
                break;
            case 3:  // ties go up
                run.nearest = [](W& w, Word v, SymBool, int64_t s) { return nearestNumber(w, v, true, s); };
                out[i] = check::proveNearest(run);
                break;
            case 4:  // the small ones are rounded twice
                run.nearest = [](W& w, Word v, SymBool more, int64_t s) -> Word {
                    const Word once = nearestNumber(w, v, more, s);
                    if (once != uint64_t{0} || s + 63 >= -1075) return once;
                    return w.word(1);
                };
                out[i] = check::proveNearest(run);
                break;
            case 5:  // the digits dropped are not told
                run.takeDigit = [](W& w, A::Leading& n, Word d, int bits) {
                    const SymBool more = n.more;
                    takeDigit(w, n, d, bits);
                    n.more = more;
                };
                out[i] = check::proveTakeDigit(run);
                break;
            case 6:  // a fraction is cut off
                run.wholeOf = [](W& w, Word m) {
                    auto n = wholeOf(w, m);
                    n.whole = true;
                    return n;
                };
                out[i] = check::proveWholeOf(run);
                break;
            case 7:  // the fraction does not tell
                run.orderWithNumber = [](W& w, uint32_t limbs, Word limb, SymBool minus, Word b, const std::function<int()>& far) {
                    return orderWithNumber(w, limbs, limb, minus, b & ~uint64_t{1}, far);
                };
                out[i] = check::proveOrderWithNumber(run);
                break;
            case 8:  // the sign of a rest of 0
                run.remainder = [](W& w, Word n, Word d) -> Word {
                    const Word r = remainderOf(w, n, d);
                    return r == kNumberSign ? w.word(0) : r;
                };
                out[i] = check::proveRemainder(run);
                break;
            case 9:  // C's pow
                run.power = [](W& w, Word b, Word e) { return brass::math::pow_case(w, b, e); };
                out[i] = check::provePowerCases(run);
                break;
            case 10:  // the sign of an odd power is dropped
                run.power = [](W& w, Word b, Word e) {
                    auto p = A::runtime().power(w, b, e);
                    p.negative = false;
                    return p;
                };
                out[i] = check::provePowerCases(run);
                break;
            default:  // of the divisor's sign
                run.remainder = [](W& w, Word n, Word d) { return (remainderOf(w, n, d) & ~kNumberSign) | (d & kNumberSign); };
                out[i] = check::proveRemainder(run);
        }
    });
    for (const OperatorProof& p : out) {
        MESSAGE(p.failure);
        CHECK_FALSE(p.proven);
    }
}

TEST_CASE("operator proof: powers, digits and the wrapping of BigInts are theirs") {
    const auto run = check::BigIntSteps::runtime();
    const std::pair<const char*, check::LimbProof> proofs[] = {{"power", check::provePower(run, 40)},
                                                               {"digits read", check::proveReadDigits(run, 14)},
                                                               {"digits written", check::proveWriteDigits(run, 3)},
                                                               {"asIntN, asUintN", check::proveWrap(run)}};
    for (const auto& [name, p] : proofs) {
        MESSAGE(std::string(name) << ": " << p.ways << " ways");
        CHECK_MESSAGE(p.proven, p.failure);
    }
}

TEST_CASE("operator proof: a wrong power, digit or wrapping of BigInts is refuted") {
    using S = check::BigIntSteps;
    using W = check::WholeWorld;
    using P = check::Poly;
    std::vector<check::LimbProof> out;
    S run = S::runtime();
    run.power = [](W& w, const P& b, uint64_t e) { return runtime::wholePower(w, b, e == 6 ? 5 : e); };
    out.push_back(check::provePower(run, 8));
    run.readDigits = [](W& w, const std::function<P(size_t)>& digit, size_t n, const P& radix, uint32_t per) {
        // The last limb is not full, and is moved up as if it were.
        P number;
        for (size_t at = 0; at < n; at += per) {
            P gathered, scale(1);
            for (size_t i = 0; i < per; ++i) scale = scale * radix;
            for (size_t i = at; i < n && i < at + per; ++i) gathered = gathered * radix + digit(i);
            w.timesPlus(number, scale, gathered);
        }
        return number;
    };
    out.push_back(check::proveReadDigits(run, 5));
    run.writeDigits = [](W& w, const P& n, const P& radix, const P& power, uint32_t per, const W::Emit& emit) {
        // Zeros on top of a limb are left out in every one.
        P number = n;
        while (!w.isZero(number)) {
            P rest = w.quotient(number, power);
            for (uint32_t i = 0; i < per && !w.isNothing(rest); ++i) emit(w.smallRest(rest, radix));
        }
    };
    out.push_back(check::proveWriteDigits(run, 3));
    run.writeDigits = [](W& w, const P& n, const P& radix, const P& power, uint32_t per, const W::Emit& emit) {
        // Zeros on top of the number are written.
        P number = n;
        do {
            P rest = w.quotient(number, power);
            for (uint32_t i = 0; i < per; ++i) emit(w.smallRest(rest, radix));
        } while (!w.isZero(number));
    };
    out.push_back(check::proveWriteDigits(run, 3));
    run.wrapUnsigned = [](W&, bool negative, const P& low, const P& whole) { return negative ? whole - low : low; };
    out.push_back(check::proveWrap(run));
    run = S::runtime();
    run.wrapSigned = [](W& w, bool negative, const P& low, const P& half, const P& whole, bool& below) {
        // The half itself is taken for a number of so many bits.
        const P wrapped = runtime::wrapUnsigned(w, negative, low, whole);
        below = w.isLess(half, wrapped);
        return below ? whole - wrapped : wrapped;
    };
    out.push_back(check::proveWrap(run));
    for (const check::LimbProof& p : out) {
        MESSAGE(p.failure);
        CHECK_FALSE(p.proven);
    }
}

TEST_CASE("operator proof: decimal digits are read as the nearest Number, and a Number's are the fewest") {
    const auto run = check::DecimalAlgorithms::runtime();
    const std::pair<const char*, check::LimbProof> proofs[] = {{"an integer and a scaled Number", check::proveOrderToScaled(run)},
                                                               {"the range of scaled digits", check::proveRangeOfScaled(run)},
                                                               {"the digits to print", check::proveShortestInteger(run)}};
    for (const auto& [name, p] : proofs) {
        MESSAGE(std::string(name) << ": " << p.ways << " ways");
        CHECK_MESSAGE(p.proven, p.failure);
    }
}

TEST_CASE("operator proof: a wrong reading or printing of decimal digits is refuted") {
    using A = check::DecimalAlgorithms;
    using L = check::Integers;
    using Line = check::DigitLine;
    std::vector<check::LimbProof> out;
    A run = A::runtime();
    // A power cut off is taken for the whole of it.
    run.orderToScaled = [](L& w, const L::Limb& n, const ScaledNumber<L>& s) {
        return orderToScaled(w, n, ScaledNumber<L>{s.top, s.mid, s.low, true});
    };
    out.push_back(check::proveOrderToScaled(run));
    // What is not known is not told.
    run.orderToScaled = [](L& w, const L::Limb& n, const ScaledNumber<L>& s) {
        return w.less(n, s.top) || w.equal(n, s.top) ? -1 : 1;
    };
    out.push_back(check::proveOrderToScaled(run));
    // The power's rest is not counted, and then the digits'.
    run.rangeOfScaled = [](L& w, const L::Limb& v, const L::Limb& unit, bool more, const L::Limb& high, bool, ScaledRange<L>& r) {
        return rangeOfScaled(w, v, unit, more, high, !more, r);
    };
    out.push_back(check::proveRangeOfScaled(run));
    run.rangeOfScaled = [](L& w, const L::Limb& v, const L::Limb& unit, bool, const L::Limb& high, bool exact, ScaledRange<L>& r) {
        return rangeOfScaled(w, v, unit, false, high, exact, r);
    };
    out.push_back(check::proveRangeOfScaled(run));
    // The middle is read as an odd Number, the first digits inside are taken,
    // and fewer digits are not looked for.
    run.shortestInteger = [](Line& w, bool) { return shortestInteger(w, true); };
    out.push_back(check::proveShortestInteger(run));
    run.shortestInteger = [](Line& w, bool even) {
        const Line::Integer n = shortestInteger(w, even), s = w.floorOfNumber();
        return n == w.next(s, 1) && w.order(s, false, DecimalBound::Low) > 0 ? s : n;
    };
    out.push_back(check::proveShortestInteger(run));
    run.shortestInteger = [](Line& w, bool) {
        const Line::Integer s = w.floorOfNumber();
        return w.order(s, true, DecimalBound::Number) < 0 ? w.next(s, 1) : s;
    };
    out.push_back(check::proveShortestInteger(run));
    for (const check::LimbProof& p : out) {
        MESSAGE(p.failure);
        CHECK_FALSE(p.proven);
    }
}
