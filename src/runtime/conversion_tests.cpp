// What the operator proofs take each as one function of its operands, against
// its definition: a BigInt as a Number and back, a BigInt beside a Number, a
// BigInt's text, its quotient and remainder with their signs, asIntN and
// asUintN, `**` of BigInts, `%` and the exact cases of `**` of Numbers, and two
// strings compared.
//
// The definitions are worked out in integers, by sums, products, shifts and
// comparisons, which are proven (check/prove_limbs.h), over every exponent and
// the patterns of bits where rounding, carrying and signs change.

#include <doctest/doctest.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "runtime/bigint.h"
#include "runtime/bignum.h"
#include "runtime/heap.h"
#include "runtime/numeric_text.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"

using namespace bronze::runtime;
using bronze::NonMovingArena;
using bronze::StringHeader;
using bronze::Value;

namespace bronze::runtime {
double rtExponentiate(double base, double exponent);
}

namespace {

constexpr double kInfinity = std::numeric_limits<double>::infinity();

BigNum big(int64_t v) { return BigNum::fromInt64(v); }
BigNum up(const BigNum& a, uint64_t k) {
    BigNumError err;
    return BigNum::shiftLeft(a, BigNum::fromUint64(k), err);
}
BigNum abs(const BigNum& a) { return a.isNegative() ? BigNum::negate(a) : a; }
bool same(const BigNum& a, const BigNum& b) { return BigNum::compare(a, b) == 0; }

struct Random {
    uint64_t x = 0x9E3779B97F4A7C15;
    uint64_t next() {
        x ^= x << 13;
        x ^= x >> 7;
        return x ^= x << 17;
    }
};

// |d| = m * 2^e by its bits.
void parts(double d, uint64_t& m, int& e) {
    const uint64_t bits = std::bit_cast<uint64_t>(d);
    m = bits & ((uint64_t{1} << 52) - 1);
    e = static_cast<int>(bits >> 52 & 0x7FF);
    if (e) m |= uint64_t{1} << 52;
    else e = 1;
    e -= 1075;
}

// d * 2^1074, which is an integer for every finite d.
BigNum scaled(double d) {
    uint64_t m;
    int e;
    parts(d, m, e);
    const BigNum v = up(BigNum::fromUint64(m), static_cast<uint64_t>(e + 1074));
    return std::signbit(d) ? BigNum::negate(v) : v;
}

std::vector<BigNum> integers() {
    std::vector<BigNum> out;
    // The bits about the 53rd, and about the ends of a limb.
    for (const uint64_t k : {0, 1, 2, 31, 52, 53, 54, 55, 62, 63, 64, 65, 116, 117, 118, 127, 128, 129, 191, 192, 500,
                             1022, 1023, 1024, 1025, 1100}) {
        for (int64_t by : {-3, -2, -1, 0, 1, 2, 3}) out.push_back(BigNum::add(up(big(1), k), big(by)));
    }
    Random r;
    for (int i = 0; i < 60; ++i) {
        const uint64_t limbs[3] = {r.next(), r.next(), r.next()};
        out.push_back(BigNum::fromLimbs(limbs, 1 + i % 3, false));
    }
    for (size_t i = 0, n = out.size(); i < n; ++i) out.push_back(BigNum::negate(out[i]));
    return out;
}

// Whether `d` is the Number nearest `a`, the even one of two as near.
bool isNearest(const BigNum& a, double d) {
    if (a.isZero()) return std::bit_cast<uint64_t>(d) == 0;
    if (a.isNegative() != std::signbit(d)) return false;
    const BigNum v = abs(a);
    const double m = std::fabs(d);
    // Infinity stands for 2^1024 here, as the next Number would be.
    const auto exact = [](double x) { return std::isinf(x) ? up(big(1), 1024 + 1074) : scaled(x); };
    const BigNum at = up(v, 1074), here = exact(m), off = abs(BigNum::sub(at, here));
    const bool even = (std::bit_cast<uint64_t>(m) & 1) == 0;
    const auto nearer = [&](double other) {
        const int order = BigNum::compare(off, abs(BigNum::sub(at, exact(other))));
        return order < 0 || (order == 0 && even);
    };
    if (std::isinf(m)) return BigNum::compare(at, here) >= 0 || nearer(std::numeric_limits<double>::max());
    return nearer(std::nextafter(m, kInfinity)) && nearer(std::nextafter(m, 0.0));
}

}  // namespace

TEST_CASE("conversions: a BigInt's Number is the nearest, ties to even") {
    size_t wrong = 0, asked = 0;
    const auto ask = [&](const BigNum& a) {
        ++asked;
        wrong += !isNearest(a, a.toDouble());
        wrong += std::bit_cast<uint64_t>(rtBigIntToNumber(rtMakeBigInt(a))) != std::bit_cast<uint64_t>(a.toDouble());
    };
    for (const BigNum& a : integers()) ask(a);
    // 53 bits, the one that decides, and what is below it, at every size.
    Random r;
    for (const uint64_t top : {uint64_t{1} << 52, (uint64_t{1} << 53) - 1, (uint64_t{1} << 53) - 2,
                               (r.next() >> 12) | uint64_t{1} << 52}) {
        for (uint64_t k = 1; k <= 975; k += k < 140 ? 1 : 7) {
            const BigNum low = up(BigNum::fromUint64(top), k), half = up(big(1), k - 1);
            for (const BigNum& more : {BigNum(), half, BigNum::sub(half, big(1)), BigNum::add(half, big(1))}) {
                ask(BigNum::add(low, more));
            }
        }
    }
    CHECK(wrong == 0);
    MESSAGE(asked << " BigInts");
    CHECK_FALSE(isNearest(BigNum::add(up(big(1), 53), big(1)), 9007199254740994.0));
}

TEST_CASE("conversions: a Number's BigInt is the integer it is, and there is none for another") {
    size_t wrong = 0;
    Random r;
    for (int e = -1074; e <= 971; ++e) {
        for (const uint64_t m : {uint64_t{1}, uint64_t{1} << 52, (uint64_t{1} << 53) - 1, uint64_t{3} << 51,
                                 (r.next() >> 11), (r.next() >> 40) << 29}) {
            for (const bool negative : {false, true}) {
                const double d = std::ldexp(static_cast<double>(m), e) * (negative ? -1 : 1);
                if (std::isinf(d)) continue;
                const BigNum exact = scaled(d);
                BigNum out;
                const bool is = BigNum::fromDoubleExact(d, out);
                BigNumError err;
                const BigNum whole = BigNum::shiftRight(exact, big(1074), err);
                wrong += is != same(up(whole, 1074), exact) || (is && !same(out, whole));
            }
        }
    }
    BigNum out;
    for (const double d : {kInfinity, -kInfinity, std::nan("")}) wrong += BigNum::fromDoubleExact(d, out);
    wrong += !BigNum::fromDoubleExact(-0.0, out) || !out.isZero() || out.isNegative();
    CHECK(wrong == 0);
}

TEST_CASE("conversions: a BigInt stands to a Number as the two integers do") {
    std::vector<double> numbers = {0.0, -0.0, 0.5, 1.5, 5e-324, 1e300, std::numeric_limits<double>::max()};
    size_t wrong = 0;
    const std::vector<BigNum> all = integers();
    for (const BigNum& a : all) {
        std::vector<double> beside = numbers;
        const double d = a.toDouble();
        if (std::isfinite(d)) {
            for (const double x : {d, d + 0.5, d - 0.5, std::nextafter(d, kInfinity), std::nextafter(d, -kInfinity)}) beside.push_back(x);
        }
        for (size_t i = 0, n = beside.size(); i < n; ++i) beside.push_back(-beside[i]);
        for (const double x : beside) {
            if (std::isinf(x)) continue;
            const int order = BigNum::compare(up(a, 1074), scaled(x));
            wrong += BigNum::compareWithDouble(a, x) != order;
            wrong += rtCompareBigIntWithNumber(rtMakeBigInt(a), x) != order;
        }
        const Value v = rtMakeBigInt(a);
        wrong += rtCompareBigIntWithNumber(v, kInfinity) != -1 || rtCompareBigIntWithNumber(v, -kInfinity) != 1;
        wrong += rtCompareBigIntWithNumber(v, std::nan("")) != BigNum::kUnordered;
    }
    CHECK(wrong == 0);
}

TEST_CASE("conversions: a BigInt's text is its digits, and reads back as it") {
    size_t wrong = 0;
    for (const BigNum& a : integers()) {
        for (int radix = 2; radix <= 36; ++radix) {
            const std::string text = a.toString(radix);
            // One digit after the other; no zero in front.
            BigNum value;
            size_t at = a.isNegative() ? 1 : 0;
            wrong += a.isNegative() != (text[0] == '-') || text.size() == at || (text[at] == '0' && text.size() > at + 1);
            for (; at < text.size(); ++at) {
                const char c = text[at];
                const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'z' ? c - 'a' + 10 : 99;
                wrong += digit >= radix;
                value = BigNum::add(BigNum::mul(value, big(radix)), big(digit));
            }
            wrong += !same(value, abs(a));
            BigNum back;
            wrong += !BigNum::parse(text, radix, true, back) || !same(back, a);
        }
    }
    CHECK(wrong == 0);
}

TEST_CASE("conversions: a BigInt's quotient goes to 0, and its remainder has the dividend's sign") {
    size_t wrong = 0;
    const std::vector<BigNum> all = integers();
    for (const BigNum& a : all) {
        for (size_t i = 0; i < all.size(); i += 3) {
            const BigNum& b = all[i];
            BigNum q, r;
            if (!BigNum::divmod(a, b, q, r)) {
                wrong += !b.isZero();
                continue;
            }
            const auto is = [&](const BigNum& quotient, const BigNum& rest) {
                return same(BigNum::add(BigNum::mul(quotient, b), rest), a) && BigNum::compare(abs(rest), abs(b)) < 0 &&
                       (rest.isZero() || rest.isNegative() == a.isNegative());
            };
            wrong += !is(q, r);
            // What the program's operators answer, which take other ways for few limbs.
            Value quotient, rest;
            rtBigIntBinary(BigIntOp::Div, rtMakeBigInt(a), rtMakeBigInt(b), quotient);
            const BigNum q2 = rtBigIntValue(quotient);
            rtBigIntBinary(BigIntOp::Mod, rtMakeBigInt(a), rtMakeBigInt(b), rest);
            wrong += !is(q2, rtBigIntValue(rest));
            Value product;
            rtBigIntBinary(BigIntOp::Mul, rtMakeBigInt(a), rtMakeBigInt(b), product);
            wrong += !same(rtBigIntValue(product), BigNum::mul(a, b)) ||
                     (!a.isZero() && !b.isZero() && BigNum::mul(a, b).isNegative() != (a.isNegative() != b.isNegative()));
        }
    }
    CHECK(wrong == 0);
}

TEST_CASE("conversions: asUintN and asIntN are the one number of so many bits that differs by a multiple of 2^bits") {
    size_t wrong = 0;
    for (const BigNum& a : integers()) {
        for (const uint64_t bits : {0, 1, 2, 7, 8, 31, 32, 53, 63, 64, 65, 127, 128, 129, 192, 1023, 1024, 1025, 1101, 2000}) {
            BigNumError err;
            const BigNum whole = up(big(1), bits), u = BigNum::asUintN(bits, a, err), s = BigNum::asIntN(bits, a);
            wrong += err != BigNumError::None;
            const auto differs = [&](const BigNum& x) {
                BigNum q, r;
                BigNum::divmod(BigNum::sub(a, x), whole, q, r);
                return !r.isZero();
            };
            wrong += differs(u) || differs(s) || u.isNegative() || BigNum::compare(u, whole) >= 0;
            // -2^(bits - 1) <= s < 2^(bits - 1), twice each.
            const BigNum twice = up(s, 1);
            if (bits) wrong += BigNum::compare(twice, whole) >= 0 || BigNum::compare(twice, BigNum::negate(whole)) < 0;
            else wrong += !s.isZero();
        }
    }
    BigNumError err;
    CHECK(same(BigNum::asUintN(uint64_t{1} << 53, big(5), err), big(5)));
    CHECK(same(BigNum::asIntN(uint64_t{1} << 53, big(-5)), big(-5)));
    BigNum::asUintN(uint64_t{1} << 53, big(-5), err);
    CHECK(err == BigNumError::TooLarge);
    CHECK(wrong == 0);
}

TEST_CASE("conversions: ** of BigInts is the product of so many") {
    size_t wrong = 0;
    BigNumError err;
    for (const int64_t base : {0LL, 1LL, -1LL, 2LL, -2LL, 3LL, -7LL, 10LL, 4294967296LL, -9007199254740993LL}) {
        BigNum product = big(1);
        for (int64_t n = 0; n <= 70; ++n) {
            wrong += !same(BigNum::pow(big(base), big(n), err), product) || err != BigNumError::None;
            product = BigNum::mul(product, big(base));
        }
    }
    // 1 and -1 to any power, one past what a machine word times the bits holds.
    const BigNum odd = BigNum::fromUint64((uint64_t{1} << 63) + 1);
    CHECK(same(BigNum::pow(big(-1), odd, err), big(-1)));
    CHECK(same(BigNum::pow(big(1), odd, err), big(1)));
    CHECK(same(BigNum::pow(big(0), odd, err), big(0)));
    BigNum::pow(big(2), odd, err);
    CHECK(err == BigNumError::TooLarge);
    BigNum::pow(big(3), up(big(1), 63), err);
    CHECK(err == BigNumError::TooLarge);
    BigNum::pow(big(2), big(-1), err);
    CHECK(err == BigNumError::NegativeExponent);
    CHECK(wrong == 0);
}

// Number::remainder: r = n - d * q, for the integer q that n / d is without its
// fraction; exact, with the dividend's sign.
TEST_CASE("conversions: % of Numbers is exact") {
    std::vector<double> numbers = {5e-324, 1e-310, 2.2250738585072014e-308, 0.1, 0.5, 1, 1.5, 3, 10, 9007199254740991.0,
                                   9007199254740992.0, 1e21, 1e300, std::numeric_limits<double>::max()};
    Random r;
    while (numbers.size() < 60) {
        const double d = std::fabs(std::bit_cast<double>(r.next()));
        if (std::isfinite(d)) numbers.push_back(d);
    }
    size_t wrong = 0;
    for (const double n : numbers) {
        for (const double d : numbers) {
            for (int sign = 0; sign < 4; ++sign) {
                const double x = sign & 1 ? -n : n, y = sign & 2 ? -d : d, rest = std::fmod(x, y);
                BigNum q, exact;
                BigNum::divmod(scaled(x), scaled(y), q, exact);
                wrong += !same(scaled(rest), exact) || std::signbit(rest) != std::signbit(x);
            }
        }
        for (const double x : {n, -n}) {
            wrong += std::fmod(x, kInfinity) != x || std::fmod(x, -kInfinity) != x;
            wrong += !std::isnan(std::fmod(x, 0.0)) || !std::isnan(std::fmod(kInfinity, x));
            wrong += std::fmod(0.0, x) != 0 || std::signbit(std::fmod(0.0, x)) || !std::signbit(std::fmod(-0.0, x));
        }
    }
    CHECK(wrong == 0);
}

// Number::exponentiate: every case the standard names, and powers that are Numbers.
TEST_CASE("conversions: ** of Numbers in every case with an exact answer") {
    const double nan = std::nan(""), inf = kInfinity;
    size_t wrong = 0;
    const auto is = [&](double base, double exponent, double wanted) {
        const double got = rtExponentiate(base, exponent);
        const bool right = std::isnan(wanted) ? std::isnan(got) : std::bit_cast<uint64_t>(got) == std::bit_cast<uint64_t>(wanted);
        CHECK_MESSAGE(right, base << " ** " << exponent << " is " << got);
        wrong += !right;
    };
    const std::vector<double> any = {nan, inf, -inf, 0.0, -0.0, 1, -1, 0.5, -0.5, 2, -2, 3, 2.5, 5e-324, 1e300, -1e300};
    const auto odd = [](double x) { return std::isfinite(x) && std::fmod(x, 2) != 0 && std::trunc(x) == x; };
    for (const double x : any) {
        is(x, nan, nan);
        is(x, 0.0, 1);
        is(x, -0.0, 1);
        for (const double y : any) {
            if (std::isnan(y) || y == 0) continue;
            const double m = std::fabs(x);
            if (std::isnan(x)) is(x, y, nan);
            else if (std::isinf(y)) is(x, y, m == 1 ? nan : (m > 1) == (y > 0) ? inf : 0.0);
            else if (std::isinf(x)) is(x, y, y > 0 ? (x < 0 && odd(y) ? -inf : inf) : (x < 0 && odd(y) ? -0.0 : 0.0));
            else if (x == 0) is(x, y, y > 0 ? (std::signbit(x) && odd(y) ? -0.0 : 0.0) : (std::signbit(x) && odd(y) ? -inf : inf));
            else if (x < 0 && std::trunc(y) != y) is(x, y, nan);
        }
    }
    for (int e = -1074; e <= 1023; ++e) {
        is(2, e, std::ldexp(1.0, e));
        is(-2, e, std::ldexp(e % 2 ? -1.0 : 1.0, e));
    }
    for (const int base : {3, 5, 7, 10, 15}) {
        uint64_t product = 1;
        for (int e = 1; product <= (uint64_t{1} << 53) / static_cast<uint64_t>(base); ++e) {
            product *= static_cast<uint64_t>(base);
            is(base, e, static_cast<double>(product));
            is(-base, e, static_cast<double>(product) * (e % 2 ? -1 : 1));
        }
    }
    CHECK(wrong == 0);
}

// IsLessThan and the equality of two texts go unit by unit, whichever way each
// string holds its units; equal ones have one hash.
TEST_CASE("conversions: strings are compared by their units, however they are held") {
    std::vector<std::vector<uint16_t>> texts = {{}};
    const std::vector<uint16_t> units = {0, 'a', 0x7F, 0x80, 0xFF, 0x100, 0xD83D, 0xDE00, 0xFFFF};
    for (const uint16_t a : units) {
        texts.push_back({a});
        for (const uint16_t b : units) texts.push_back({a, b});
    }
    // One that differs from the others at each place, at lengths about the words the hash and memcmp take.
    for (const size_t n : {3, 4, 7, 8, 9, 15, 16, 17, 33}) {
        for (const uint16_t base : {uint16_t{'x'}, uint16_t{0x3042}}) {
            const std::vector<uint16_t> whole(n, base);
            texts.push_back(whole);
            for (size_t i = 0; i < n; i += n > 9 ? 4 : 1) {
                for (const int by : {-1, 1, 0x80}) {
                    auto other = whole;
                    other[i] = static_cast<uint16_t>(other[i] + by);
                    texts.push_back(other);
                }
            }
        }
    }
    NonMovingArena arena;
    struct Held {
        const std::vector<uint16_t>* text;
        const StringHeader* string;
    };
    std::vector<Held> held;
    for (const auto& t : texts) {
        const auto n = static_cast<uint32_t>(t.size());
        held.push_back({&t, StringHeader::createUTF16InArena(arena, t.data(), n)});
        std::string narrow;
        for (const uint16_t u : t) {
            if (u < 0x100) narrow.push_back(static_cast<char>(u));
        }
        if (narrow.size() == t.size()) held.push_back({&t, StringHeader::createLatin1InArena(arena, narrow.data(), n)});
    }
    size_t wrong = 0;
    const auto compareAll = [&] {
        for (const Held& a : held) {
            for (const Held& b : held) {
                const bool same = *a.text == *b.text;
                wrong += a.string->equals(*b.string) != same;
                wrong += a.string->lessThan(*b.string) != (*a.text < *b.text);
            }
        }
    };
    compareAll();
    for (const Held& a : held) {
        for (const Held& b : held) wrong += *a.text == *b.text && a.string->hash() != b.string->hash();
    }
    // With their hashes known, too.
    compareAll();
    CHECK(wrong == 0);
    MESSAGE(held.size() << " strings");
}
