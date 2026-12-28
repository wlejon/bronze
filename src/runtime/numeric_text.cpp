#include "runtime/numeric_text.h"

#include <clocale>
#include <cstdlib>
#include <limits>
#include <locale.h>
#include <string>
#if defined(__APPLE__)
#include <xlocale.h>
#endif

#include "runtime/bignum.h"
#include "support/power_radix.h"

namespace bronze::runtime {
namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kInfinity = std::numeric_limits<double>::infinity();

// The digit a unit is in some radix, or 36 for none.
constexpr uint32_t digitOf(uint32_t u) noexcept {
    if (u >= '0' && u <= '9') return u - '0';
    if (u >= 'a' && u <= 'z') return u - 'a' + 10;
    if (u >= 'A' && u <= 'Z') return u - 'A' + 10;
    return 36;
}

template <class Unit>
std::string narrow(const Unit* text, size_t begin, size_t end) {
    std::string s;
    s.reserve(end - begin);
    for (size_t i = begin; i < end; ++i) s.push_back(static_cast<char>(text[i]));
    return s;
}

// A StrDecimalLiteral of digits, whatever the program's locale is.
double decimalValue(const std::string& s) {
#if defined(_WIN32)
    static const _locale_t c = _create_locale(LC_ALL, "C");
    return _strtod_l(s.c_str(), nullptr, c);
#elif defined(__APPLE__)
    return strtod_l(s.c_str(), nullptr, nullptr);
#else
    static const locale_t c = newlocale(LC_ALL_MASK, "C", nullptr);
    return strtod_l(s.c_str(), nullptr, c);
#endif
}

// The StrDecimalLiteral [r.begin, end).
template <class Unit>
double decimalValue(const Unit* text, const NumericScan& r, size_t end) {
    const bool negative = text[r.begin] == '-';
    const size_t first = r.begin + (negative || text[r.begin] == '+' ? 1 : 0);
    if (text[first] == 'I') return negative ? -kInfinity : kInfinity;
    const double v = decimalValue(narrow(text, first, end));
    return negative ? -v : v;
}

template <class Unit>
double powerRadixValue(const Unit* text, size_t begin, size_t end, uint32_t bitsPerDigit) {
    PowerRadixValue v(bitsPerDigit);
    for (size_t i = begin; i < end; ++i) v.digit(digitOf(text[i]));
    return v.value();
}

uint32_t bitsOfRadix(uint32_t radix) noexcept {
    uint32_t bits = 0;
    while ((1u << bits) < radix) ++bits;
    return bits;
}

uint32_t radixOf(NumericState s) noexcept {
    return s == NumericState::Hex ? 16 : s == NumericState::Octal ? 8 : 2;
}

}  // namespace

template <class Unit>
double numericTextValue(const Unit* text, size_t length) {
    const NumericScan r = scanNumericText(text, length);
    if (!r.whole || !isNumberText(r.state)) return kNaN;
    if (r.state == NumericState::Start) return 0.0;
    if (isRadixText(r.state)) return powerRadixValue(text, r.begin + 2, r.end, bitsOfRadix(radixOf(r.state)));
    if (double v; simpleNumericValue(r, text[r.begin] == '-', v)) return v;
    return decimalValue(text, r, r.end);
}

template <class Unit>
double floatPrefixValue(const Unit* text, size_t length) {
    const NumericScan r = scanNumericText(text, length);
    if (r.decimalEnd == r.begin) return kNaN;
    if (double v; simpleNumericValue(r, text[r.begin] == '-', v)) return v;
    return decimalValue(text, r, r.decimalEnd);
}

template <class Unit>
double integerPrefixValue(const Unit* text, size_t length, int32_t radix) {
    size_t i = 0;
    while (i < length && isNumericSpace(static_cast<uint16_t>(text[i]))) ++i;
    const bool negative = i < length && text[i] == '-';
    if (i < length && (text[i] == '+' || text[i] == '-')) ++i;
    if ((radix == 0 || radix == 16) && i + 1 < length && text[i] == '0' &&
        (text[i + 1] == 'x' || text[i + 1] == 'X')) {
        i += 2;
        radix = 16;
    }
    if (radix == 0) radix = 10;
    if (radix < 2 || radix > 36) return kNaN;

    const uint32_t base = static_cast<uint32_t>(radix);
    const size_t begin = i;
    uint64_t small = 0;  // exact while `exact`: 2^53 is not reached
    bool exact = true;
    for (; i < length && digitOf(text[i]) < base; ++i) {
        if (!exact) continue;
        small = small * base + digitOf(text[i]);
        exact = small < (uint64_t{1} << 53);
    }
    if (i == begin) return kNaN;
    double value = static_cast<double>(small);
    if (!exact) {
        if ((base & (base - 1)) == 0) {
            value = powerRadixValue(text, begin, i, bitsOfRadix(base));
        } else if (base == 10) {
            value = decimalValue(narrow(text, begin, i));
        } else {
            BigNum n;
            BigNum::parse(narrow(text, begin, i), radix, /*allowSign=*/false, n);
            value = n.toDouble();
        }
    }
    return negative ? -value : value;
}

template <class Unit>
bool integerTextValue(const Unit* text, size_t length, BigNum& out) {
    const NumericScan r = scanNumericText(text, length);
    if (!r.whole || !isIntegerText(r.state)) return false;
    if (r.state == NumericState::Start) {
        out = BigNum();
        return true;
    }
    if (isRadixText(r.state)) {
        return BigNum::parse(narrow(text, r.begin + 2, r.end), static_cast<int>(radixOf(r.state)),
                             /*allowSign=*/false, out);
    }
    return BigNum::parse(narrow(text, r.begin, r.end), 10, /*allowSign=*/true, out);
}

template double numericTextValue(const unsigned char*, size_t);
template double numericTextValue(const uint16_t*, size_t);
template double floatPrefixValue(const unsigned char*, size_t);
template double floatPrefixValue(const uint16_t*, size_t);
template double integerPrefixValue(const unsigned char*, size_t, int32_t);
template double integerPrefixValue(const uint16_t*, size_t, int32_t);
template bool integerTextValue(const unsigned char*, size_t, BigNum&);
template bool integerTextValue(const uint16_t*, size_t, BigNum&);

}  // namespace bronze::runtime
