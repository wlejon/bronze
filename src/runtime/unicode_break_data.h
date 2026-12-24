// GENERATED FILE -- DO NOT EDIT BY HAND.
//
// Written by tools/gen_unicode_tables from the Unicode Character Database
// version 16.0.0 vendored under tools/ucd/. To change anything here, change the
// generator and rerun it:
//
//     tools/gen_unicode_tables
//
// The generator asserts the UCD version it reads, so a rerun either reproduces
// these bytes or stops.

#pragma once

#include <cstddef>
#include <cstdint>

namespace bronze::runtime {

// The code points `first` to `last` are of `cls`: the class of the enumeration
// below in the low five bits, and the bits after it. One in no range is Other.
struct BreakRange {
    uint32_t first;
    uint32_t last;
    uint8_t cls;
};

inline constexpr uint8_t kBreakClassMask = 0x1F;
inline constexpr uint8_t kBreakPictographic = 0x20;
// Alphabetic, of words: ideographs, Hiragana and Thai are, which no rule joins.
inline constexpr uint8_t kBreakAlphabetic = 0x40;
// Indic_Conjunct_Break, of graphemes: Consonant 1, Extend 2, Linker 3.
inline constexpr uint8_t kBreakConjunctShift = 6;

enum class GraphemeBreak : uint8_t {
    Other = 0,
    CR,
    LF,
    Control,
    Extend,
    ZWJ,
    Regional_Indicator,
    Prepend,
    SpacingMark,
    L,
    V,
    T,
    LV,
    LVT,
};

enum class WordBreak : uint8_t {
    Other = 0,
    CR,
    LF,
    Newline,
    Extend,
    ZWJ,
    Regional_Indicator,
    Format,
    Katakana,
    Hebrew_Letter,
    ALetter,
    Single_Quote,
    Double_Quote,
    MidNumLet,
    MidLetter,
    MidNum,
    Numeric,
    ExtendNumLet,
    WSegSpace,
};

enum class SentenceBreak : uint8_t {
    Other = 0,
    CR,
    LF,
    Extend,
    Sep,
    Format,
    Sp,
    Lower,
    Upper,
    OLetter,
    Numeric,
    ATerm,
    SContinue,
    STerm,
    Close,
};

extern const BreakRange kGraphemeBreak[];
extern const size_t kGraphemeBreakCount;
extern const BreakRange kWordBreak[];
extern const size_t kWordBreakCount;
extern const BreakRange kSentenceBreak[];
extern const size_t kSentenceBreakCount;

}  // namespace bronze::runtime
