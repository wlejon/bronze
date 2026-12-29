// What support/decimal.h rests on, worked out in whole numbers: every power of
// ten it holds, every unit it prints in, and that its two ways agree.

#include <doctest/doctest.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "runtime/bignum.h"
#include "support/decimal.h"
#include "support/number_bits.h"

using namespace bronze;
using runtime::BigNum;
using runtime::BigNumError;

namespace {

BigNum up(const BigNum& a, int64_t k) {
    BigNumError err;
    return BigNum::shiftLeft(a, BigNum::fromInt64(k), err);
}
BigNum ten(int64_t power) {
    BigNumError err;
    return BigNum::pow(BigNum::fromInt64(10), BigNum::fromInt64(power), err);
}
// a * 2^twos * 10^tens to b.
int order(BigNum a, int64_t twos, int64_t tens, BigNum b) {
    if (twos >= 0) a = up(a, twos);
    else b = up(b, -twos);
    if (tens >= 0) a = BigNum::mul(a, ten(tens));
    else b = BigNum::mul(b, ten(-tens));
    return BigNum::compare(a, b);
}

struct Random {
    uint64_t x = 0x9E3779B97F4A7C15;
    uint64_t next() {
        x ^= x << 13;
        x ^= x >> 7;
        return x ^= x << 17;
    }
};

std::string digitsOf(double x, bool exactly) {
    char digits[20];
    int count = 0, exp10 = 0;
    shortestDigits(x, digits, count, exp10, exactly);
    return std::string(digits, static_cast<size_t>(count)) + "e" + std::to_string(exp10 - count + 1);
}

}  // namespace

TEST_CASE("decimal: every power of ten is held to its last bit") {
    int wrong = 0;
    for (int q = kLowestPower; q <= kHighestPower; ++q) {
        const PowerOfTen p = powerOfTen(q);
        const uint64_t limbs[2] = {p.low, p.high};
        const BigNum least = BigNum::fromLimbs(limbs, 2, false), next = BigNum::add(least, BigNum::fromInt64(1));
        const BigNum one = BigNum::fromInt64(1);
        // least * 2^e <= 10^q < (least + 1) * 2^e
        const int low = order(least, p.exponent, -q, one);
        wrong += low > 0 || order(next, p.exponent, -q, one) <= 0;
        wrong += p.exact && low != 0;
        // Of the high limb alone, too, where it is taken for exact.
        wrong += q >= 0 && q <= 27 && p.low != 0;
        wrong += (p.high >> 63) != 1;
    }
    CHECK(wrong == 0);
}

TEST_CASE("decimal: a Number is printed in the highest power of ten that its neighbours are as far apart as") {
    int wrong = 0;
    for (int e = -1074; e <= 971; ++e) {
        for (const bool powerOfTwo : {false, true}) {
            const int unit = decimalUnit(e, powerOfTwo);
            // 10^unit <= 2^e (or 3/4 of it) < 10^(unit + 1)
            const BigNum apart = BigNum::fromInt64(powerOfTwo ? 3 : 4), four = BigNum::fromInt64(4);
            const int least = order(apart, e, -unit, four);
            wrong += least < 0 || (least == 0 && (e != 0 || powerOfTwo));
            wrong += order(apart, e, -unit - 1, four) >= 0;
            // Four times a mantissa moved up by this fits a word, and the unit has its power.
            const int moved = e + powerOfTen(-unit).exponent + 127;
            wrong += moved < 0 || moved > 3;
        }
    }
    CHECK(wrong == 0);
}

TEST_CASE("decimal: what bounds settle is what whole numbers do") {
    Random r;
    int wrong = 0;
    const auto one = [&](double x) {
        const std::string digits = digitsOf(x, false);
        wrong += digits != digitsOf(x, true);
        wrong += decimalToNumber(digits.data(), digits.size()) != x;
        wrong += decimalToNumber(digits.data(), digits.size(), true) != x;
    };
    for (int i = 0; i < 20000; ++i) one(std::bit_cast<double>(r.next() % kNumberInfinity | 1));
    for (uint64_t field = 0; field < 2047; ++field) {
        for (const uint64_t m : {uint64_t{1}, uint64_t{2}, kNumberUnit - 1}) one(std::bit_cast<double>(field << 52 | m));
        if (field) one(std::bit_cast<double>(field << 52));
    }
    for (int i = 1; i < 3000; ++i) {
        one(i / 100.0);
        one(i * 1e21);
    }
    // Digits that are no Number's, and more than a word holds.
    for (int i = 0; i < 20000; ++i) {
        std::string text;
        const size_t n = 1 + r.next() % (i % 4 ? 20 : 60);
        for (size_t k = 0; k < n; ++k) text.push_back(static_cast<char>('0' + r.next() % 10));
        if (i % 3 == 0) text.insert(r.next() % (n + 1), ".");
        text += "e" + std::to_string(static_cast<int>(r.next() % 660) - 340);
        wrong += decimalToNumber(text.data(), text.size()) != decimalToNumber(text.data(), text.size(), true);
    }
    // The middle between two Numbers, and a little to each side of it.
    for (int i = 0; i < 300; ++i) {
        const uint64_t m = kNumberUnit | r.next() % kNumberUnit;
        const int e = static_cast<int>(r.next() % 400) - 200;
        // (2m + 1) * 2^(e - 1), times 10^-e where that is a fraction.
        BigNum middle = BigNum::fromUint64(2 * m + 1);
        const int places = e < 1 ? 1 - e : 0;
        BigNumError err;
        if (places) middle = BigNum::mul(middle, BigNum::pow(BigNum::fromInt64(5), BigNum::fromInt64(places), err));
        else middle = up(middle, e - 1);
        const double below = std::ldexp(static_cast<double>(m), e), above = std::ldexp(static_cast<double>(m + 1), e);
        const std::string end = "e-" + std::to_string(places), far = "e-" + std::to_string(places + 900);
        for (const bool exactly : {false, true}) {
            const auto read = [&](const std::string& text) { return decimalToNumber(text.data(), text.size(), exactly); };
            wrong += read(middle.toString() + end) != (m & 1 ? above : below);
            wrong += read(middle.toString() + std::string(899, '0') + "1" + far) != above;
            wrong += read(BigNum::sub(middle, BigNum::fromInt64(1)).toString() + end) != below;
        }
    }
    CHECK(wrong == 0);
}
