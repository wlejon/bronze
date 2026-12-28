#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace bronze::runtime {

// Text read as a number: the one recognizer behind ToNumber of a String
// (ECMA-262 StringNumericLiteral), StringToBigInt (StringIntegerLiteral) and
// parseFloat (the longest prefix that is a StrDecimalLiteral).
//
// It is a finite state machine, and that is what makes it provable: which texts
// it accepts depends only on `nextNumericState` and the state sets below, and
// numeric_text_tests.cpp walks every state, over every code unit, beside the
// standard's productions. The three languages are therefore the standard's for
// text of every length.

enum class NumericState : uint8_t {
    Start,    // nothing yet: the empty text is 0
    Sign,     // + or -
    Zero,     // one unsigned 0, which may turn out to begin a radix prefix
    Integer,  // decimal digits
    Point,    // a point with no digit before it
    Fraction, // a point and at least one digit, on either side
    ExponentMark,
    ExponentSign,
    Exponent,
    HexMark, OctalMark, BinaryMark,  // 0x, 0o, 0b
    Hex, Octal, Binary,
    Infinity1, Infinity2, Infinity3, Infinity4, Infinity5, Infinity6, Infinity7,
    Infinity,
    Fail,
};
inline constexpr size_t kNumericStates = static_cast<size_t>(NumericState::Fail) + 1;

// WhiteSpace or LineTerminator (ECMA-262 12.2, 12.3).
constexpr bool isNumericSpace(uint16_t u) noexcept {
    if (u < 0x80) return u == ' ' || (u >= 0x09 && u <= 0x0D);
    return u == 0xA0 || u == 0x1680 || (u >= 0x2000 && u <= 0x200A) || u == 0x2028 || u == 0x2029 ||
           u == 0x202F || u == 0x205F || u == 0x3000 || u == 0xFEFF;
}

constexpr NumericState nextNumericState(NumericState s, uint16_t u) noexcept {
    using S = NumericState;
    const bool digit = u >= '0' && u <= '9';
    const bool exponent = u == 'e' || u == 'E';
    const char* const word = "Infinity";
    switch (s) {
        case S::Start:
            if (u == '+' || u == '-') return S::Sign;
            if (u == '0') return S::Zero;
            [[fallthrough]];
        case S::Sign:
            if (digit) return S::Integer;
            if (u == '.') return S::Point;
            return u == 'I' ? S::Infinity1 : S::Fail;
        case S::Zero:
            if (u == 'x' || u == 'X') return S::HexMark;
            if (u == 'o' || u == 'O') return S::OctalMark;
            if (u == 'b' || u == 'B') return S::BinaryMark;
            [[fallthrough]];
        case S::Integer:
            if (digit) return S::Integer;
            if (u == '.') return S::Fraction;
            return exponent ? S::ExponentMark : S::Fail;
        case S::Point: return digit ? S::Fraction : S::Fail;
        case S::Fraction:
            if (digit) return S::Fraction;
            return exponent ? S::ExponentMark : S::Fail;
        case S::ExponentMark:
            if (u == '+' || u == '-') return S::ExponentSign;
            [[fallthrough]];
        case S::ExponentSign:
        case S::Exponent: return digit ? S::Exponent : S::Fail;
        case S::HexMark:
        case S::Hex: return digit || (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F') ? S::Hex : S::Fail;
        case S::OctalMark:
        case S::Octal: return u >= '0' && u <= '7' ? S::Octal : S::Fail;
        case S::BinaryMark:
        case S::Binary: return u == '0' || u == '1' ? S::Binary : S::Fail;
        case S::Infinity1: case S::Infinity2: case S::Infinity3: case S::Infinity4:
        case S::Infinity5: case S::Infinity6: case S::Infinity7: {
            const size_t at = static_cast<size_t>(s) - static_cast<size_t>(S::Infinity1) + 1;
            return u == static_cast<uint16_t>(word[at]) ? static_cast<S>(static_cast<size_t>(s) + 1) : S::Fail;
        }
        case S::Infinity:
        case S::Fail: return S::Fail;
    }
    return S::Fail;
}

// A StrDecimalLiteral ends here.
constexpr bool isDecimalText(NumericState s) noexcept {
    using S = NumericState;
    return s == S::Zero || s == S::Integer || s == S::Fraction || s == S::Exponent || s == S::Infinity;
}
constexpr bool isRadixText(NumericState s) noexcept {
    return s == NumericState::Hex || s == NumericState::Octal || s == NumericState::Binary;
}
// What a StringNumericLiteral and a StringIntegerLiteral may hold between
// their white space, nothing at all included.
constexpr bool isNumberText(NumericState s) noexcept {
    return s == NumericState::Start || isDecimalText(s) || isRadixText(s);
}
constexpr bool isIntegerText(NumericState s) noexcept {
    return s == NumericState::Start || s == NumericState::Zero || s == NumericState::Integer || isRadixText(s);
}

// `nextNumericState` over ASCII, as a table: past it every unit fails.
inline constexpr auto kNumericNext = [] {
    std::array<std::array<NumericState, 128>, kNumericStates> t{};
    for (size_t s = 0; s < kNumericStates; ++s) {
        for (uint16_t u = 0; u < 128; ++u) t[s][u] = nextNumericState(static_cast<NumericState>(s), u);
    }
    return t;
}();

struct NumericScan {
    NumericState state = NumericState::Start;  // where the text between the spaces ends
    bool whole = false;                        // nothing but white space follows it
    size_t begin = 0, end = 0;                 // that text
    // The longest prefix of it that is a StrDecimalLiteral; empty for none.
    size_t decimalEnd = 0;
    // Of a decimal text with no exponent: its digits as an integer (exact up to
    // 19 of them), how many there are, and how many follow the point.
    uint64_t mantissa = 0;
    size_t digits = 0, scale = 0;
};

template <class Unit>
NumericScan scanNumericText(const Unit* text, size_t length) noexcept {
    NumericScan r;
    size_t i = 0;
    while (i < length && isNumericSpace(static_cast<uint16_t>(text[i]))) ++i;
    r.begin = r.decimalEnd = i;
    NumericState state = NumericState::Start;
    while (i < length) {
        const uint16_t u = static_cast<uint16_t>(text[i]);
        const NumericState to = u < 128 ? kNumericNext[static_cast<size_t>(state)][u] : NumericState::Fail;
        if (to == NumericState::Fail) break;
        state = to;
        ++i;
        if (!isDecimalText(to)) continue;
        if (to <= NumericState::Fraction) {
            // The digits from here on, this one included if it is one. A run
            // of them stays in Integer or Fraction; a Zero is a run of one,
            // since what follows it may be a radix prefix.
            size_t at = u == '.' ? i : i - 1;
            const size_t from = at;
            uint64_t mantissa = r.mantissa;
            const size_t stop = to == NumericState::Zero ? i : length;
            for (; at < stop; ++at) {
                const uint32_t d = static_cast<uint32_t>(text[at]) - '0';
                if (d > 9) break;
                mantissa = mantissa * 10 + d;
            }
            r.mantissa = mantissa;
            r.digits += at - from;
            if (to == NumericState::Fraction) r.scale += at - from;
            i = at;
        }
        r.decimalEnd = i;
    }
    r.state = state;
    r.end = i;
    while (i < length && isNumericSpace(static_cast<uint16_t>(text[i]))) ++i;
    r.whole = i == length;
    return r;
}

// The Number of a decimal text of at most 15 digits and no exponent. The digits
// are an integer m < 10^15 < 2^53 and the point divides by 10^k with k <= 15,
// both exact doubles, so m / 10^k is one correctly rounded division: the
// Number nearest the text's mathematical value.
inline bool simpleNumericValue(const NumericScan& r, bool negative, double& out) noexcept {
    if (r.digits == 0 || r.digits > 15 || r.state > NumericState::Fraction) return false;
    constexpr double kPow10[] = {1e0, 1e1, 1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
                                 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
    double v = static_cast<double>(r.mantissa);
    if (r.scale > 0) v /= kPow10[r.scale];
    out = negative ? -v : v;
    return true;
}

class BigNum;

// ECMA-262 7.1.4.1.1 StringToNumber, 19.2.4 parseFloat and 19.2.5 parseInt past
// their ToString, and 7.1.14 StringToBigInt (false for undefined), over text of
// Latin-1 or UTF-16 units. Each value is the Number nearest the mathematical
// one, ties to even.
template <class Unit> double numericTextValue(const Unit* text, size_t length);
template <class Unit> double floatPrefixValue(const Unit* text, size_t length);
template <class Unit> double integerPrefixValue(const Unit* text, size_t length, int32_t radix);
template <class Unit> bool integerTextValue(const Unit* text, size_t length, BigNum& out);

}  // namespace bronze::runtime
