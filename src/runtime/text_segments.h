#pragma once

// Where text divides into user-perceived characters, words and sentences:
// UAX #29's default rules, over the UCD's classes (unicode_break_data.h). No
// locale changes them, and no dictionary divides the words of a script written
// without spaces: each Han character is a word, and so is each of Thai.

#include <cstdint>

namespace bronze::runtime {

enum class SegmentKind : uint8_t { Grapheme, Word, Sentence };

// The units of a string, one-byte or UTF-16. A lone surrogate is a code point.
struct TextUnits {
    const uint8_t* latin1 = nullptr;
    const uint16_t* utf16 = nullptr;
    uint32_t length = 0;

    uint32_t unit(uint32_t i) const { return latin1 ? latin1[i] : utf16[i]; }
    // The code point at `i`, and where the next one is.
    uint32_t at(uint32_t i, uint32_t& next) const;
};

// The first boundary after `from`, which is one itself or the start. Below
// `length` for anything but the last segment.
uint32_t nextTextBreak(const TextUnits& text, uint32_t from, SegmentKind kind);

// A boundary of every kind at or before `at`, to look for the segment that
// holds `at` from: the start of its line.
uint32_t lineStartBefore(const TextUnits& text, uint32_t at);

// Whether a word segment has a letter, an ideograph or a number in it, and is
// not only space or punctuation.
bool isWordLike(const TextUnits& text);

}  // namespace bronze::runtime
