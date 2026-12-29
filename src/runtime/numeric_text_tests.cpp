// Text read as a number, against ECMA-262.
//
// Which text is a number is proven, for text of every length: the machine of
// numeric_text.h and the standard's productions, written out below, are walked
// together over every state either can be in and every UTF-16 unit.
//
// What number it is, is checked: each answer against exact integer arithmetic,
// for the nearest Number and ties to even, over hard cases and random ones.

#include "runtime/numeric_text.h"

#include <doctest/doctest.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "runtime/bignum.h"
#include "runtime/number_format.h"
#include "support/decimal.h"
#include "support/power_radix.h"

using namespace bronze::runtime;

namespace {

// A nondeterministic automaton made of the standard's productions: `seq`,
// `any` and `many` are how a production is put together, `set` is a terminal.
struct Grammar {
    using Set = std::function<bool(uint32_t)>;
    struct Edge {
        int to;
        Set on;  // empty: taken for nothing
    };
    struct Part {
        int from, to;
    };
    std::vector<std::vector<Edge>> at;

    int node() {
        at.emplace_back();
        return static_cast<int>(at.size()) - 1;
    }
    Part set(Set s) {
        const Part p{node(), node()};
        at[p.from].push_back({p.to, std::move(s)});
        return p;
    }
    Part one(char32_t c) {
        return set([c](uint32_t u) { return u == c; });
    }
    Part empty() {
        const Part p{node(), node()};
        at[p.from].push_back({p.to, {}});
        return p;
    }
    Part seq(const std::vector<Part>& parts) {
        for (size_t i = 0; i + 1 < parts.size(); ++i) at[parts[i].to].push_back({parts[i + 1].from, {}});
        return {parts.front().from, parts.back().to};
    }
    Part any(const std::vector<Part>& parts) {
        const Part p{node(), node()};
        for (const Part& x : parts) {
            at[p.from].push_back({x.from, {}});
            at[x.to].push_back({p.to, {}});
        }
        return p;
    }
    Part optional(Part x) { return any({x, empty()}); }
    // One or more.
    Part many(Part x) {
        at[x.to].push_back({x.from, {}});
        return seq({x, empty()});
    }
    Part word(const char* s) {
        std::vector<Part> parts;
        for (; *s; ++s) parts.push_back(one(static_cast<unsigned char>(*s)));
        return seq(parts);
    }

    using States = std::set<int>;
    States closed(States s) const {
        std::vector<int> todo(s.begin(), s.end());
        while (!todo.empty()) {
            const int n = todo.back();
            todo.pop_back();
            for (const Edge& e : at[n]) {
                if (!e.on && s.insert(e.to).second) todo.push_back(e.to);
            }
        }
        return s;
    }
    States step(const States& s, uint32_t unit) const {
        States out;
        for (const int n : s) {
            for (const Edge& e : at[n]) {
                if (e.on && e.on(unit)) out.insert(e.to);
            }
        }
        return closed(std::move(out));
    }

    // -- 7.1.4.1 StringNumericLiteral, production by production ------------------

    // StrWhiteSpaceChar ::: WhiteSpace | LineTerminator, from tables 33 and 34:
    // TAB, VT, FF, ZWNBSP, any code point of category Zs; LF, CR, LS, PS.
    Part strWhiteSpace() {
        return many(set([](uint32_t u) {
            for (const uint32_t w : {0x0009u, 0x000Bu, 0x000Cu, 0xFEFFu,                       // named
                                     0x0020u, 0x00A0u, 0x1680u, 0x2000u, 0x2001u, 0x2002u,     // Zs
                                     0x2003u, 0x2004u, 0x2005u, 0x2006u, 0x2007u, 0x2008u,
                                     0x2009u, 0x200Au, 0x202Fu, 0x205Fu, 0x3000u,
                                     0x000Au, 0x000Du, 0x2028u, 0x2029u}) {                    // terminators
                if (u == w) return true;
            }
            return false;
        }));
    }
    Part digitsOf(const std::string& digits) {
        return many(set([digits](uint32_t u) { return u < 128 && digits.find(static_cast<char>(u)) != std::string::npos; }));
    }
    Part decimalDigits() { return digitsOf("0123456789"); }
    // SignedInteger ::: DecimalDigits | + DecimalDigits | - DecimalDigits
    Part signedInteger() {
        return any({decimalDigits(), seq({one('+'), decimalDigits()}), seq({one('-'), decimalDigits()})});
    }
    // ExponentPart ::: ExponentIndicator SignedInteger
    Part exponentPart() { return seq({any({one('e'), one('E')}), signedInteger()}); }
    // StrUnsignedDecimalLiteral ::: Infinity
    //   | DecimalDigits . DecimalDigits? ExponentPart?
    //   | . DecimalDigits ExponentPart?  | DecimalDigits ExponentPart?
    Part strUnsignedDecimalLiteral() {
        return any({word("Infinity"),
                    seq({decimalDigits(), one('.'), optional(decimalDigits()), optional(exponentPart())}),
                    seq({one('.'), decimalDigits(), optional(exponentPart())}),
                    seq({decimalDigits(), optional(exponentPart())})});
    }
    // StrDecimalLiteral ::: each of nothing, + and - before one.
    Part strDecimalLiteral() {
        return any({strUnsignedDecimalLiteral(), seq({one('+'), strUnsignedDecimalLiteral()}),
                    seq({one('-'), strUnsignedDecimalLiteral()})});
    }
    // NonDecimalIntegerLiteral ::: Binary | Octal | HexIntegerLiteral
    Part nonDecimalIntegerLiteral() {
        return any({seq({any({word("0b"), word("0B")}), digitsOf("01")}),
                    seq({any({word("0o"), word("0O")}), digitsOf("01234567")}),
                    seq({any({word("0x"), word("0X")}), digitsOf("0123456789abcdefABCDEF")})});
    }
    // ... ::: StrWhiteSpace? | StrWhiteSpace? literal StrWhiteSpace?
    Part padded(Part literal) {
        return any({optional(strWhiteSpace()),
                    seq({optional(strWhiteSpace()), literal, optional(strWhiteSpace())})});
    }
    Part stringNumericLiteral() { return padded(any({strDecimalLiteral(), nonDecimalIntegerLiteral()})); }
    Part stringIntegerLiteral() { return padded(any({signedInteger(), nonDecimalIntegerLiteral()})); }
    // What parseFloat reads of its trimmed string.
    Part leadingDecimal() { return seq({optional(strWhiteSpace()), strDecimalLiteral()}); }
};

// Where scanNumericText is: in the leading space, in the text, or past it.
struct Place {
    enum Part { Leading, Text, Trailing, Broken } part = Leading;
    NumericState state = NumericState::Start;
    auto operator<=>(const Place&) const = default;
};

// One unit of scanNumericText.
Place advance(Place p, uint16_t u) {
    if (p.part == Place::Broken) return p;
    if (p.part == Place::Trailing) return isNumericSpace(u) ? p : Place{Place::Broken, p.state};
    if (p.part == Place::Leading && isNumericSpace(u)) return p;
    const NumericState to = u < 128 ? kNumericNext[static_cast<size_t>(p.state)][u] : NumericState::Fail;
    if (to != NumericState::Fail) return {Place::Text, to};
    return {isNumericSpace(u) ? Place::Trailing : Place::Broken, p.state};
}

// Walks the machine and a grammar together over every unit, from every pair of
// states they reach; the text of the first disagreement, or "".
std::string disagreement(Grammar& g, Grammar::Part whole, const std::function<bool(Place)>& accepts, size_t& pairs) {
    using Pair = std::pair<Place, Grammar::States>;
    std::set<Pair> seen;
    std::vector<std::pair<Pair, std::string>> todo;
    const auto visit = [&](Pair p, const std::string& text) {
        if (seen.insert(p).second) todo.emplace_back(std::move(p), text);
    };
    visit({Place{}, g.closed({whole.from})}, "<empty>");
    while (!todo.empty()) {
        const auto [at, text] = std::move(todo.back());
        todo.pop_back();
        if (accepts(at.first) != (at.second.count(whole.to) > 0)) return text;
        for (uint32_t u = 0; u <= 0xFFFF; ++u) {
            Pair next{advance(at.first, static_cast<uint16_t>(u)), g.step(at.second, u)};
            // Both have given up: nothing longer is a number to either.
            if (next.first.part == Place::Broken && next.second.empty()) continue;
            if (seen.count(next)) continue;
            visit(std::move(next), text + " " + std::to_string(u));
        }
    }
    pairs = seen.size();
    return "";
}

// -- exact values ---------------------------------------------------------------

BigNum power(uint64_t base, uint64_t exponent) {
    BigNumError err = BigNumError::None;
    return BigNum::pow(BigNum::fromUint64(base), BigNum::fromUint64(exponent), err);
}

// Whether `v` is the Number nearest n / d (both positive), ties to even: n / d
// lies between the midpoints of v and its neighbours.
bool isNearest(const BigNum& n, const BigNum& d, double v) {
    if (!(v >= 0)) return false;
    // sign of n / d - (a + b) / 2, a and b integers times 2^-1074.
    const auto againstMidpoint = [&](double a, double b) {
        const auto units = [](double x) {
            // x in units of 2^-1074; Infinity stands for 2^1024.
            const uint64_t bits = std::bit_cast<uint64_t>(x);
            const uint64_t e = bits >> 52;
            const uint64_t m = bits & ((uint64_t{1} << 52) - 1);
            return e == 0 ? BigNum::fromUint64(m) : BigNum::mul(BigNum::fromUint64(m | uint64_t{1} << 52), power(2, e - 1));
        };
        const BigNum left = BigNum::mul(n, power(2, 1075));
        return BigNum::compare(left, BigNum::mul(BigNum::add(units(a), units(b)), d));
    };
    const bool even = (std::bit_cast<uint64_t>(v) & 1) == 0;
    if (!std::isinf(v)) {
        const int above = againstMidpoint(v, std::nextafter(v, std::numeric_limits<double>::infinity()));
        if (above > 0 || (above == 0 && !even)) return false;
    }
    if (v > 0) {
        const int below = againstMidpoint(std::nextafter(v, 0.0), v);
        if (below < 0 || (below == 0 && !even)) return false;
    }
    return true;
}

// The value of a decimal literal by its digits: digits * 10^exponent.
bool decimalIsNearest(const std::string& digits, int64_t exponent, double v) {
    BigNum n;
    BigNum::parse(digits, 10, false, n);
    BigNum d = BigNum::fromUint64(1);
    if (exponent >= 0) n = BigNum::mul(n, power(10, static_cast<uint64_t>(exponent)));
    else d = power(10, static_cast<uint64_t>(-exponent));
    return isNearest(n, d, v);
}

const unsigned char* bytes(const std::string& s) { return reinterpret_cast<const unsigned char*>(s.data()); }

struct Random {
    uint64_t s = 0x9E3779B97F4A7C15ull;
    uint64_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    uint64_t below(uint64_t n) { return (next() >> 16) % n; }
    std::string digits(size_t n, uint32_t radix) {
        std::string out;
        while (n--) out += "0123456789abcdefghijklmnopqrstuvwxyz"[below(radix)];
        return out;
    }
};

}  // namespace

TEST_CASE("numeric text: ToNumber, StringToBigInt and parseFloat read the standard's grammars, at any length") {
    size_t pairs = 0;
    {
        Grammar g;
        const auto whole = g.stringNumericLiteral();
        CHECK(disagreement(g, whole, [](Place p) { return p.part != Place::Broken && isNumberText(p.state); }, pairs) == "");
        MESSAGE("StringNumericLiteral: " << pairs << " pairs of states");
    }
    {
        Grammar g;
        const auto whole = g.stringIntegerLiteral();
        CHECK(disagreement(g, whole, [](Place p) { return p.part != Place::Broken && isIntegerText(p.state); }, pairs) == "");
        MESSAGE("StringIntegerLiteral: " << pairs << " pairs of states");
    }
    {
        // A prefix is a StrDecimalLiteral exactly where `decimalEnd` is moved,
        // so the last such place is the longest one.
        Grammar g;
        const auto whole = g.leadingDecimal();
        CHECK(disagreement(g, whole, [](Place p) { return p.part == Place::Text && isDecimalText(p.state); }, pairs) == "");
        MESSAGE("StrDecimalLiteral prefixes: " << pairs << " pairs of states");
    }
}

TEST_CASE("numeric text: the proof and the exact check refuse what is wrong") {
    size_t pairs = 0;
    const auto refused = [&](const std::function<bool(Place)>& accepts) {
        Grammar g;
        const auto whole = g.stringNumericLiteral();
        return disagreement(g, whole, accepts, pairs) != "";
    };
    // One state too many, and each state missing.
    CHECK(refused([](Place p) {
        return p.part != Place::Broken && (isNumberText(p.state) || p.state == NumericState::ExponentMark);
    }));
    for (size_t s = 0; s < kNumericStates; ++s) {
        const auto left = static_cast<NumericState>(s);
        if (!isNumberText(left)) continue;
        CHECK(refused([left](Place p) { return p.part != Place::Broken && isNumberText(p.state) && p.state != left; }));
    }
    CHECK(refused([](Place p) { return p.part == Place::Text && isNumberText(p.state); }));

    const BigNum one = BigNum::fromUint64(1);
    const BigNum ten = BigNum::fromUint64(10);
    CHECK(isNearest(one, ten, 0.1));
    CHECK_FALSE(isNearest(one, ten, std::nextafter(0.1, 1.0)));
    CHECK_FALSE(isNearest(one, ten, std::nextafter(0.1, 0.0)));
    // 2^53 + 1 is between two Numbers; the even one is nearest.
    const BigNum tie = BigNum::fromUint64((uint64_t{1} << 53) + 1);
    CHECK(isNearest(tie, one, 9007199254740992.0));
    CHECK_FALSE(isNearest(tie, one, 9007199254740994.0));
}

TEST_CASE("numeric text: the scan is the machine the proof walks") {
    // Every text of up to four units, one for each way a unit can matter.
    const std::u16string units = u" \u00A0+-0179aAfbBoOxX.eEIn\u0000\u0661";
    std::vector<size_t> at;
    size_t wrong = 0;
    for (size_t length = 0; length <= 4; ++length) {
        at.assign(length, 0);
        for (bool more = true; more;) {
            std::u16string text;
            for (const size_t i : at) text += units[i];
            const NumericScan r = scanNumericText(reinterpret_cast<const uint16_t*>(text.data()), text.size());
            Place p;
            size_t decimalEnd = 0;
            for (size_t i = 0; i < length; ++i) {
                p = advance(p, text[i]);
                if (p.part == Place::Text && isDecimalText(p.state)) decimalEnd = i + 1;
            }
            if (r.whole != (p.part != Place::Broken) || (r.whole && r.state != p.state)) ++wrong;
            if ((r.decimalEnd > r.begin ? r.decimalEnd : 0) != decimalEnd) ++wrong;
            more = false;
            for (size_t& i : at) {
                if (++i < units.size()) {
                    more = true;
                    break;
                }
                i = 0;
            }
        }
    }
    CHECK(wrong == 0);
}

TEST_CASE("numeric text: a decimal is the nearest Number") {
    Random random;
    size_t wrong = 0;
    std::string first;
    const auto check = [&](const std::string& whole, const std::string& fraction, int64_t exponent, bool spelled) {
        const std::string text = whole + (fraction.empty() ? "" : "." + fraction) + (spelled ? "e" + std::to_string(exponent) : "");
        const int64_t scale = (spelled ? exponent : 0) - static_cast<int64_t>(fraction.size());
        const double v = numericTextValue(bytes(text), text.size());
        const double negative = numericTextValue(bytes("-" + text), text.size() + 1);
        const std::string junk = text + "px";
        if (!decimalIsNearest(whole + fraction, scale, v) || std::bit_cast<uint64_t>(negative) != std::bit_cast<uint64_t>(-v) ||
            floatPrefixValue(bytes(junk), junk.size()) != v) {
            if (wrong++ == 0) first = text;
        }
    };
    // No exponent: the division, and past 15 digits the general conversion.
    for (int i = 0; i < 4000; ++i) check(random.digits(1 + random.below(20), 10), random.digits(random.below(20), 10), 0, false);
    for (int i = 0; i < 1500; ++i) {
        check(random.digits(1 + random.below(20), 10), random.digits(random.below(8), 10),
              static_cast<int64_t>(random.below(680)) - 345, true);
    }
    // The hardest: exactly between two Numbers, and one unit to each side.
    for (int i = 0; i < 1500; ++i) {
        const uint64_t e = random.below(120);
        const uint64_t m = (uint64_t{1} << 53) | (random.next() >> 11) | 1;
        const BigNum middle = BigNum::mul(BigNum::fromUint64(m), power(2, e));
        for (const int64_t off : {-1, 0, 1}) {
            check(BigNum::add(middle, BigNum::fromInt64(off)).toString(), "", 0, false);
        }
    }
    for (const char* edge : {"17976931348623157", "17976931348623158", "17976931348623159"}) check(edge, "", 292, true);
    for (const char* edge : {"24703282292062327", "24703282292062328", "49406564584124654"}) check(edge, "", -340, true);
    INFO("first: " << first);
    CHECK(wrong == 0);
}

TEST_CASE("numeric text: a Number's digits are the fewest that read back as it, and the closest of those") {
    // Number::toString (ECMA-262 6.1.6.1.20) step 5: k is as small as it can
    // be, and of several s the one closest to the value.
    Random random;
    size_t wrong = 0;
    double first = 0;
    const auto readsBack = [](const BigNum& s, int64_t exponent, double x) {
        return s.sign() > 0 && decimalIsNearest(s.toString(), exponent, x);
    };
    // |s * 10^e - x| as an integer: both sides times 2^1074 * 10^400.
    const BigNum scale = BigNum::mul(power(2, 1074), power(10, 400));
    const auto distance = [&](const BigNum& s, int64_t e, double x) {
        BigNum exact;
        const uint64_t bits = std::bit_cast<uint64_t>(x);
        const uint64_t field = bits >> 52;
        const uint64_t m = bits & ((uint64_t{1} << 52) - 1);
        exact = field == 0 ? BigNum::fromUint64(m)
                           : BigNum::mul(BigNum::fromUint64(m | uint64_t{1} << 52), power(2, field - 1));
        exact = BigNum::mul(exact, power(10, 400));
        BigNum shown = BigNum::mul(s, scale);
        BigNum rest;
        if (e >= 0) shown = BigNum::mul(shown, power(10, static_cast<uint64_t>(e)));
        else BigNum::divmod(shown, power(10, static_cast<uint64_t>(-e)), shown, rest);
        const BigNum off = BigNum::sub(shown, exact);
        return off.isNegative() ? BigNum::negate(off) : off;
    };
    const auto check = [&](double x) {
        char digits[32];
        int count = 0;
        int exp10 = 0;
        bronze::shortestDigits(x, digits, count, exp10);
        BigNum s;
        BigNum::parse(std::string(digits, static_cast<size_t>(count)), 10, false, s);
        const int64_t e = int64_t{exp10} - count + 1;
        bool ok = readsBack(s, e, x);
        const BigNum one = BigNum::fromUint64(1);
        // The two shorter ones beside it: any other is further from x.
        BigNum shorter;
        BigNum rest;
        BigNum::divmod(s, BigNum::fromUint64(10), shorter, rest);
        ok = ok && !readsBack(shorter, e + 1, x) && !readsBack(BigNum::add(shorter, one), e + 1, x);
        const BigNum own = distance(s, e, x);
        for (const BigNum& other : {BigNum::sub(s, one), BigNum::add(s, one)}) {
            if (readsBack(other, e, x) && BigNum::compare(distance(other, e, x), own) < 0) ok = false;
        }
        if (!ok && wrong++ == 0) first = x;
    };
    for (int i = 0; i < 1500; ++i) {
        const double any = std::bit_cast<double>(random.next() >> 1);
        if (std::isfinite(any) && any > 0) check(any);
        check(static_cast<double>(1 + random.below(uint64_t{1} << 40)) / 1000.0);
    }
    // Powers of two, where the Numbers below are twice as close as those above.
    for (int e = -1074; e < 1024; ++e) check(std::ldexp(1.0, e));
    for (const double x : {5e-324, 1.7976931348623157e308, 2.2250738585072014e-308, 1e23, 9007199254740992.0, 0.1}) check(x);
    INFO("first: " << first);
    CHECK(wrong == 0);
}

TEST_CASE("numeric text: a radix integer is the nearest Number, in every radix") {
    Random random;
    size_t wrong = 0;
    std::string first;
    const BigNum one = BigNum::fromUint64(1);
    const auto check = [&](const std::string& digits, uint32_t radix) {
        BigNum exact;
        BigNum::parse(digits, static_cast<int>(radix), false, exact);
        if (!isNearest(exact, one, integerPrefixValue(bytes(digits), digits.size(), static_cast<int32_t>(radix)))) {
            if (wrong++ == 0) first = digits + " in " + std::to_string(radix);
        }
        const char* prefix = radix == 16 ? "0x" : radix == 8 ? "0o" : radix == 2 ? "0b" : nullptr;
        if (!prefix) return;
        const std::string literal = prefix + digits;
        if (!isNearest(exact, one, numericTextValue(bytes(literal), literal.size()))) {
            if (wrong++ == 0) first = literal;
        }
    };
    for (uint32_t radix = 2; radix <= 36; ++radix) {
        for (int i = 0; i < 250; ++i) check(random.digits(1 + random.below(radix < 6 ? 130 : 45), radix), radix);
        // Between two Numbers, and beside there.
        for (int i = 0; i < 100; ++i) {
            const uint64_t m = (uint64_t{1} << 53) | (random.next() >> 11) | 1;
            const BigNum middle = BigNum::mul(BigNum::fromUint64(m), power(2, random.below(90)));
            for (const int64_t off : {-1, 0, 1}) {
                check(BigNum::add(middle, BigNum::fromInt64(off)).toString(static_cast<int>(radix)), radix);
            }
        }
    }
    check(std::string(256, 'f'), 16);
    check("1" + std::string(256, '0'), 16);
    check(std::string(1100, '1'), 2);
    INFO("first: " << first);
    CHECK(wrong == 0);
}
