// UAX #29's default rules (text_segments.h), version 16.0.0. Each function goes
// from one boundary to the next, which no rule looks back past: the rules' state
// is that of the segment alone. The names in comments are the rules'.

#include "runtime/text_segments.h"

#include <algorithm>

#include "runtime/unicode_break_data.h"

namespace bronze::runtime {

namespace {

uint8_t classOf(const BreakRange* table, size_t count, uint32_t cp) {
    const BreakRange* const end = table + count;
    const BreakRange* const it =
        std::upper_bound(table, end, cp, [](uint32_t c, const BreakRange& r) { return c <= r.last; });
    return it != end && cp >= it->first ? it->cls : 0;
}

// ---- grapheme clusters

uint8_t graphemeClass(uint32_t cp) {
    // ASCII, which most text is.
    if (cp >= 0x20 && cp < 0x7F) return 0;
    return classOf(kGraphemeBreak, kGraphemeBreakCount, cp);
}

uint32_t nextGrapheme(const TextUnits& text, uint32_t from) {
    using G = GraphemeBreak;
    uint32_t pos = 0;
    uint8_t cls = graphemeClass(text.at(from, pos));
    G prev = static_cast<G>(cls & kBreakClassMask);
    bool pictographic = (cls & kBreakPictographic) != 0;  // \p{Extended_Pictographic} Extend*, then ZWJ
    uint8_t conjunct = cls >> kBreakConjunctShift == 1 ? 1 : 0;  // 1: a consonant, 2: and a linker after it
    uint32_t indicators = prev == G::Regional_Indicator ? 1 : 0;
    while (pos < text.length) {
        uint32_t next = 0;
        cls = graphemeClass(text.at(pos, next));
        const G cur = static_cast<G>(cls & kBreakClassMask);
        const uint8_t incb = cls >> kBreakConjunctShift;
        const bool pict = (cls & kBreakPictographic) != 0;
        bool joined = false;
        if (prev == G::CR || prev == G::LF || prev == G::Control) {
            joined = prev == G::CR && cur == G::LF;  // GB3, GB4
        } else if (cur == G::CR || cur == G::LF || cur == G::Control) {
            joined = false;  // GB5
        } else if (prev == G::L) {
            joined = cur == G::L || cur == G::V || cur == G::LV || cur == G::LVT;  // GB6
        } else if (prev == G::LV || prev == G::V) {
            joined = cur == G::V || cur == G::T;  // GB7
        } else if (prev == G::LVT || prev == G::T) {
            joined = cur == G::T;  // GB8
        } else if (prev == G::Regional_Indicator && cur == G::Regional_Indicator) {
            joined = indicators % 2 == 1;  // GB12, GB13
        }
        if (prev != G::CR && prev != G::LF && prev != G::Control && !joined) {
            joined = cur == G::Extend || cur == G::ZWJ || cur == G::SpacingMark ||  // GB9, GB9a
                     (prev == G::Prepend && cur != G::CR && cur != G::LF && cur != G::Control) ||  // GB9b
                     (conjunct == 2 && incb == 1) ||                                               // GB9c
                     (prev == G::ZWJ && pictographic && pict);                                     // GB11
        }
        if (!joined) return pos;
        if (pict) pictographic = true;
        else if (cur != G::Extend && cur != G::ZWJ) pictographic = false;
        else if (prev == G::ZWJ) pictographic = false;
        if (incb == 1) conjunct = 1;
        else if (incb == 3 && conjunct != 0) conjunct = 2;
        else if (incb == 0) conjunct = 0;
        indicators = cur == G::Regional_Indicator ? indicators + 1 : 0;
        prev = cur;
        pos = next;
    }
    return text.length;
}

// ---- words

uint8_t wordClass(uint32_t cp) { return classOf(kWordBreak, kWordBreakCount, cp); }

bool skippedInWord(WordBreak c) { return c == WordBreak::Extend || c == WordBreak::Format || c == WordBreak::ZWJ; }
bool isLetter(WordBreak c) { return c == WordBreak::ALetter || c == WordBreak::Hebrew_Letter; }

// The class of the first code point from `pos` on that WB4 does not skip.
WordBreak wordAfter(const TextUnits& text, uint32_t pos) {
    while (pos < text.length) {
        const auto c = static_cast<WordBreak>(wordClass(text.at(pos, pos)) & kBreakClassMask);
        if (!skippedInWord(c)) return c;
    }
    return WordBreak::Other;
}

uint32_t nextWord(const TextUnits& text, uint32_t from) {
    using W = WordBreak;
    uint32_t pos = 0;
    W prev = static_cast<W>(wordClass(text.at(from, pos)) & kBreakClassMask);  // as it stands
    W last = prev;           // the last one WB4 does not skip
    W beforeLast = W::Other;  // and the one before that
    uint32_t indicators = last == W::Regional_Indicator ? 1 : 0;
    while (pos < text.length) {
        uint32_t next = 0;
        const uint8_t cls = wordClass(text.at(pos, next));
        const W cur = static_cast<W>(cls & kBreakClassMask);
        const auto hard = [](W c) { return c == W::CR || c == W::LF || c == W::Newline; };
        if (hard(prev)) {
            if (prev == W::CR && cur == W::LF) return next;  // WB3 (and WB3a after it)
            return pos;                                      // WB3a
        }
        if (hard(cur)) return pos;  // WB3b
        bool joined = false;
        if (skippedInWord(cur)) {
            prev = cur;  // WB4
            pos = next;
            continue;
        }
        if (prev == W::ZWJ && (cls & kBreakPictographic) != 0) joined = true;  // WB3c
        else if (prev == W::WSegSpace && cur == W::WSegSpace) joined = true;   // WB3d
        else if (isLetter(last) && isLetter(cur)) joined = true;               // WB5
        else if (isLetter(last) && (cur == W::MidLetter || cur == W::MidNumLet || cur == W::Single_Quote)) {
            joined = isLetter(wordAfter(text, next)) ||                        // WB6
                     (last == W::Hebrew_Letter && cur == W::Single_Quote);     // WB7a
        } else if (isLetter(beforeLast) && isLetter(cur) &&
                   (last == W::MidLetter || last == W::MidNumLet || last == W::Single_Quote)) {
            joined = true;  // WB7
        } else if (last == W::Hebrew_Letter && cur == W::Double_Quote) {
            joined = wordAfter(text, next) == W::Hebrew_Letter;  // WB7b
        } else if (beforeLast == W::Hebrew_Letter && last == W::Double_Quote && cur == W::Hebrew_Letter) {
            joined = true;  // WB7c
        } else if ((last == W::Numeric || isLetter(last)) && cur == W::Numeric) {
            joined = true;  // WB8, WB9
        } else if (last == W::Numeric && isLetter(cur)) {
            joined = true;  // WB10
        } else if (beforeLast == W::Numeric && cur == W::Numeric &&
                   (last == W::MidNum || last == W::MidNumLet || last == W::Single_Quote)) {
            joined = true;  // WB11
        } else if (last == W::Numeric && (cur == W::MidNum || cur == W::MidNumLet || cur == W::Single_Quote)) {
            joined = wordAfter(text, next) == W::Numeric;  // WB12
        } else if (last == W::Katakana && cur == W::Katakana) {
            joined = true;  // WB13
        } else if (cur == W::ExtendNumLet) {
            joined = isLetter(last) || last == W::Numeric || last == W::Katakana || last == W::ExtendNumLet;  // WB13a
        } else if (last == W::ExtendNumLet) {
            joined = isLetter(cur) || cur == W::Numeric || cur == W::Katakana;  // WB13b
        } else if (last == W::Regional_Indicator && cur == W::Regional_Indicator) {
            joined = indicators % 2 == 1;  // WB15, WB16
        }
        if (!joined) return pos;
        indicators = cur == W::Regional_Indicator ? indicators + 1 : 0;
        beforeLast = last;
        last = cur;
        prev = cur;
        pos = next;
    }
    return text.length;
}

// ---- sentences

SentenceBreak sentenceClass(uint32_t cp) {
    return static_cast<SentenceBreak>(classOf(kSentenceBreak, kSentenceBreakCount, cp));
}

// SB8's look ahead: whether a lowercase letter comes before any other letter,
// the paragraph's end and another terminator.
bool lowerFollows(const TextUnits& text, uint32_t pos) {
    using S = SentenceBreak;
    while (pos < text.length) {
        switch (sentenceClass(text.at(pos, pos))) {
            case S::Lower:
                return true;
            case S::OLetter:
            case S::Upper:
            case S::Sep:
            case S::CR:
            case S::LF:
            case S::STerm:
            case S::ATerm:
                return false;
            default:
                break;
        }
    }
    return false;
}

uint32_t nextSentence(const TextUnits& text, uint32_t from) {
    using S = SentenceBreak;
    const auto paragraph = [](S c) { return c == S::Sep || c == S::CR || c == S::LF; };
    // How far into `SATerm Close* Sp*` the text before `pos` is.
    enum class Ending : uint8_t { None, Term, Close, Space };
    uint32_t pos = 0;
    S prev = sentenceClass(text.at(from, pos));
    if (paragraph(prev)) {
        uint32_t next = 0;
        if (prev == S::CR && pos < text.length && sentenceClass(text.at(pos, next)) == S::LF) return next;  // SB3
        return pos;                                                                                         // SB4
    }
    S beforeTerm = S::Other;  // what the terminator came after (SB7)
    S last = prev;
    bool full = last == S::STerm;  // the terminator is an STerm, not a full stop
    Ending ending = last == S::STerm || last == S::ATerm ? Ending::Term : Ending::None;
    while (pos < text.length) {
        uint32_t next = 0;
        const S cur = sentenceClass(text.at(pos, next));
        if (paragraph(cur)) {
            // What precedes it takes the separator with it (SB9, SB10, SB998), and it ends the sentence (SB4).
            uint32_t after = 0;
            if (cur == S::CR && next < text.length && sentenceClass(text.at(next, after)) == S::LF) return after;
            return next;
        }
        if (cur == S::Extend || cur == S::Format) {  // SB5
            pos = next;
            continue;
        }
        const bool terminator = cur == S::STerm || cur == S::ATerm;
        bool joined = true;  // SB998
        if (ending != Ending::None) {
            joined = (!full && ending == Ending::Term && last == S::ATerm &&
                      (cur == S::Numeric ||                                                             // SB6
                       ((beforeTerm == S::Upper || beforeTerm == S::Lower) && cur == S::Upper))) ||     // SB7
                     cur == S::SContinue || terminator ||                                               // SB8a
                     (ending != Ending::Space && cur == S::Close) || cur == S::Sp ||                    // SB9, SB10
                     (!full && lowerFollows(text, pos));                                                // SB8
        }
        if (!joined) return pos;  // SB11
        if (terminator) {
            beforeTerm = last;
            full = cur == S::STerm;
            ending = Ending::Term;
        } else if (ending != Ending::None && cur == S::Sp) {
            ending = Ending::Space;
        } else if (ending != Ending::None && ending != Ending::Space && cur == S::Close) {
            ending = Ending::Close;
        } else {
            ending = Ending::None;
        }
        last = cur;
        pos = next;
    }
    return text.length;
}

}  // namespace

uint32_t TextUnits::at(uint32_t i, uint32_t& next) const {
    const uint32_t c = unit(i);
    next = i + 1;
    if (latin1 || c < 0xD800 || c > 0xDBFF || next >= length) return c;
    const uint32_t low = utf16[next];
    if (low < 0xDC00 || low > 0xDFFF) return c;
    ++next;
    return 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
}

uint32_t nextTextBreak(const TextUnits& text, uint32_t from, SegmentKind kind) {
    if (from >= text.length) return text.length;
    switch (kind) {
        case SegmentKind::Grapheme:
            return nextGrapheme(text, from);
        case SegmentKind::Word:
            return nextWord(text, from);
        case SegmentKind::Sentence:
            return nextSentence(text, from);
    }
    return text.length;
}

uint32_t lineStartBefore(const TextUnits& text, uint32_t at) {
    while (at > 0 && text.unit(at - 1) != '\n') --at;
    return at;
}

bool isWordLike(const TextUnits& text) {
    for (uint32_t i = 0; i < text.length;) {
        const uint8_t cls = wordClass(text.at(i, i));
        if ((cls & kBreakAlphabetic) != 0 || static_cast<WordBreak>(cls & kBreakClassMask) == WordBreak::Numeric) return true;
    }
    return false;
}

}  // namespace bronze::runtime
