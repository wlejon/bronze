#pragma once

#include <cstddef>

namespace bronze {

// The Number nearest a StrUnsignedDecimalLiteral of digits (ECMA-262 7.1.4.1),
// ties to even: [text, text + length) is digits with a point or none, at least
// one digit, and an exponent or none. No locale changes it.
// `exactly`: by whole numbers alone, and not first by what 64 or 128 bits settle.
double decimalToNumber(const char* text, size_t length, bool exactly = false);

// The SHORTEST decimal digits that round-trip to `x`, of those the closest to
// it, and the exponent that places them: x == 0.d1d2...dk * 10^(exp10 + 1),
// i.e. the `s * 10^(n - k)` of ECMA-262 Number::toString with n = exp10 + 1. `x`
// is finite, positive and not 0; `digits` holds at least 17 bytes and is not
// null-terminated.
void shortestDigits(double x, char* digits, int& count, int& exp10, bool exactly = false);

// What the two rest on, for the test that works all of it out.
struct PowerOfTen {
    unsigned long long high, low;
    int exponent;
    bool exact;
};
inline constexpr int kLowestPower = -342, kHighestPower = 324;
PowerOfTen powerOfTen(int q);
// The power of 10 a Number of mantissa * 2^e is measured in to print it: the
// highest that is no more than 2^e, or than 3/4 of it at a power of two.
int decimalUnit(int e, bool powerOfTwo);

}  // namespace bronze
