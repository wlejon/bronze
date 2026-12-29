// Capture group names (22.2.1's GroupName) and the escapes Annex B B.1.2 adds
// for a pattern with neither `u` nor `v`: the octal ones, `\c` with no control
// letter after it, and `\` before a letter that means nothing.

#include <string>

#include "regex/parser_internal.h"
#include "regex/unicode.h"

namespace bronze::regex {

namespace {

// 12.7's identifier characters, by the property the grammar names.
RangeList propertyRanges(const char* property) {
    RangeList set;
    std::string why;
    unicodePropertySet("", property, set, why);
    return set;
}

bool startsName(uint32_t c) {
    if (c < 0x80) return isIdentifierStart(static_cast<uint16_t>(c));
    static const RangeList set = propertyRanges("ID_Start");
    return rangesContain(set, c);
}

bool continuesName(uint32_t c) {
    if (c < 0x80) return isIdentifierPart(static_cast<uint16_t>(c));
    if (c == 0x200C || c == 0x200D) return true;
    static const RangeList set = propertyRanges("ID_Continue");
    return rangesContain(set, c);
}

void appendUtf8(std::string& out, uint32_t c) {
    const auto tail = [&](int shift) { out.push_back(static_cast<char>(0x80 | ((c >> shift) & 0x3F))); };
    if (c < 0x80) {
        out.push_back(static_cast<char>(c));
    } else if (c < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (c >> 6)));
        tail(0);
    } else if (c < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (c >> 12)));
        tail(6);
        tail(0);
    } else {
        out.push_back(static_cast<char>(0xF0 | (c >> 18)));
        tail(12);
        tail(6);
        tail(0);
    }
}

bool readFourHex(UnitsView src, size_t at, uint32_t& out) {
    if (at + 4 > src.size()) return false;
    out = 0;
    for (size_t i = 0; i < 4; ++i) {
        uint32_t digit = 0;
        if (!hexDigitValue(src[at + i], digit)) return false;
        out = out * 16 + digit;
    }
    return true;
}

// The code point of a name at `at`, written as itself or as any of the three
// `\u` forms: a name reads them all whatever the pattern's flags are.
bool readNameCharacter(UnitsView src, size_t& at, uint32_t& out) {
    const auto pair = [&](uint32_t lead, uint32_t trail) { out = 0x10000 + ((lead - 0xD800) << 10) + (trail - 0xDC00); };
    out = src[at];
    if (out != '\\') {
        ++at;
        if (isLeadSurrogate(out) && at < src.size() && isTrailSurrogate(src[at])) pair(out, src[at++]);
        return true;
    }
    if (at + 1 >= src.size() || src[at + 1] != 'u') return false;
    at += 2;
    if (at < src.size() && src[at] == '{') {
        uint32_t digit = 0;
        size_t digits = 0;
        out = 0;
        for (++at; at < src.size() && hexDigitValue(src[at], digit); ++at, ++digits) {
            out = out * 16 + digit;
            if (out > kMaxCodePoint) return false;
        }
        return digits > 0 && at < src.size() && src[at++] == '}';
    }
    if (!readFourHex(src, at, out)) return false;
    at += 4;
    uint32_t trail = 0;
    if (isLeadSurrogate(out) && at + 1 < src.size() && src[at] == '\\' && src[at + 1] == 'u' &&
        readFourHex(src, at + 2, trail) && isTrailSurrogate(trail)) {
        pair(out, trail);
        at += 6;
    }
    return true;
}

}  // namespace

bool readGroupName(UnitsView src, size_t& at, std::string& name) {
    name.clear();
    while (at < src.size() && src[at] != '>') {
        uint32_t c = 0;
        if (!readNameCharacter(src, at, c)) return false;
        if (name.empty() ? !startsName(c) : !continuesName(c)) return false;
        appendUtf8(name, c);
    }
    return !name.empty() && at < src.size() && src[at++] == '>';
}

// B.1.2's LegacyOctalEscapeSequence, whose value is one byte: three digits only
// when the first is at most 3. `8` and `9` are themselves.
uint32_t PatternParser::readLegacyOctal() {
    const uint16_t first = peek();
    ++pos_;
    if (first >= '8') return first;
    uint32_t value = first - '0';
    const int most = first <= '3' ? 3 : 2;
    for (int n = 1; n < most && !atEnd() && peek() >= '0' && peek() <= '7'; ++n) {
        value = value * 8 + (peek() - '0');
        ++pos_;
    }
    return value;
}

// `\c` in a pattern with neither flag. Inside a class a digit or `_` is a
// control letter too; before anything else the `\` is the character, and the
// `c` is read after it.
void PatternParser::readLegacyControl(EscapeValue& out, bool inClass) {
    const uint16_t next = pos_ + 1 < src_.size() ? src_[pos_ + 1] : uint16_t{0};
    if (inClass && (isDecimalDigit(next) || next == '_')) {
        pos_ += 2;
        out.code = static_cast<uint32_t>(next % 32);
        return;
    }
    out.code = '\\';
}

}  // namespace bronze::regex
