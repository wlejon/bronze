#include "wasm/text/sexpr.h"

#include <bit>
#include <cmath>
#include <cstdlib>

// Number literals. An underscore stands between two digits and nowhere else.

namespace bronze::wasm::wat {

namespace {

bool isDigit(char c, bool hex) {
    return (c >= '0' && c <= '9') || (hex && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')));
}

uint32_t digitValue(char c) {
    if (c <= '9') return static_cast<uint32_t>(c - '0');
    return static_cast<uint32_t>((c | 0x20) - 'a') + 10;
}

[[noreturn]] void bad(const Node& atom) {
    fail(atom, atom.isList() ? "unexpected token (: expected a number" : "unknown operator " + atom.text);
}

// A run of digits from `at`, copied without its underscores. False for none, or
// an underscore out of place.
bool takeDigits(std::string_view text, size_t& at, bool hex, std::string& out) {
    const size_t start = at;
    while (at < text.size() && (isDigit(text[at], hex) || text[at] == '_')) {
        if (text[at] == '_') {
            if (at == start || at + 1 >= text.size() || !isDigit(text[at + 1], hex) || text[at - 1] == '_') return false;
        } else {
            out += text[at];
        }
        ++at;
    }
    return at != start;
}

struct Magnitude {
    uint64_t value = 0;
    bool negative = false;
    bool isSigned = false;
};

Magnitude parseMagnitude(const Node& atom) {
    if (!atom.isAtom()) bad(atom);
    std::string_view text = atom.text;
    Magnitude out;
    if (!text.empty() && (text[0] == '+' || text[0] == '-')) {
        out.isSigned = true;
        out.negative = text[0] == '-';
        text.remove_prefix(1);
    }
    const bool hex = text.substr(0, 2) == "0x";
    if (hex) text.remove_prefix(2);
    std::string digits;
    size_t at = 0;
    if (!takeDigits(text, at, hex, digits) || at != text.size()) bad(atom);
    const uint64_t base = hex ? 16 : 10;
    for (const char c : digits) {
        const uint64_t digit = digitValue(c);
        if (out.value > (~uint64_t{0} - digit) / base) fail(atom, "constant out of range");
        out.value = out.value * base + digit;
    }
    return out;
}

constexpr uint64_t lowBits(uint32_t bits) { return bits >= 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1; }

// A float literal but for `nan`: the text strtod takes, its sign left out.
std::string floatText(const Node& atom, std::string_view text) {
    if (text == "inf") return "inf";
    const bool hex = text.substr(0, 2) == "0x";
    std::string out = hex ? "0x" : "";
    size_t at = hex ? 2 : 0;
    if (!takeDigits(text, at, hex, out)) bad(atom);
    if (at < text.size() && text[at] == '.') {
        out += '.';
        ++at;
        if (at < text.size() && (isDigit(text[at], hex) || text[at] == '_') && !takeDigits(text, at, hex, out)) {
            bad(atom);
        }
    }
    const char mark = hex ? 'p' : 'e';
    if (at < text.size() && (text[at] | 0x20) == mark) {
        out += mark;
        ++at;
        if (at < text.size() && (text[at] == '+' || text[at] == '-')) out += text[at++];
        if (!takeDigits(text, at, false, out)) bad(atom);
    } else if (hex) {
        out += "p0";
    }
    if (at != text.size()) bad(atom);
    return out;
}

template <typename Bits, uint32_t kMantissa, Bits kInfinity, typename Convert>
Bits parseFloat(const Node& atom, Convert convert) {
    if (!atom.isAtom()) bad(atom);
    std::string_view text = atom.text;
    const bool negative = !text.empty() && text[0] == '-';
    if (negative || (!text.empty() && text[0] == '+')) text.remove_prefix(1);
    const Bits sign = negative ? Bits{1} << (sizeof(Bits) * 8 - 1) : Bits{0};
    if (text == "nan") return sign | kInfinity | Bits{1} << (kMantissa - 1);
    if (text.substr(0, 6) == "nan:0x") {
        std::string digits;
        size_t at = 6;
        if (!takeDigits(text, at, true, digits) || at != text.size()) bad(atom);
        uint64_t payload = 0;
        for (const char c : digits) {
            if (payload >> 60 != 0) fail(atom, "constant out of range");
            payload = payload * 16 + digitValue(c);
        }
        if (payload == 0 || payload > lowBits(kMantissa)) fail(atom, "constant out of range");
        return sign | kInfinity | static_cast<Bits>(payload);
    }
    const std::string digits = floatText(atom, text);
    const auto value = convert(digits.c_str());
    if (std::isinf(value) && digits != "inf") fail(atom, "constant out of range");
    return sign | std::bit_cast<Bits>(value);
}

}  // namespace

bool isNumeric(const Node& atom) { return atom.isAtom() && !atom.text.empty() && isDigit(atom.text[0], false); }

uint64_t parseUnsigned(const Node& atom, uint32_t bits) {
    const Magnitude m = parseMagnitude(atom);
    if (m.isSigned) bad(atom);
    if (m.value > lowBits(bits)) fail(atom, "constant out of range");
    return m.value;
}

uint64_t parseInteger(const Node& atom, uint32_t bits) {
    const Magnitude m = parseMagnitude(atom);
    const uint64_t most = m.negative ? uint64_t{1} << (bits - 1) : lowBits(bits);
    if (m.value > most) fail(atom, "constant out of range");
    return (m.negative ? ~m.value + 1 : m.value) & lowBits(bits);
}

uint32_t parseF32(const Node& atom) {
    return parseFloat<uint32_t, 23, 0x7F800000u>(atom, [](const char* text) { return std::strtof(text, nullptr); });
}

uint64_t parseF64(const Node& atom) {
    return parseFloat<uint64_t, 52, 0x7FF0000000000000ull>(atom,
                                                           [](const char* text) { return std::strtod(text, nullptr); });
}

}  // namespace bronze::wasm::wat
