#pragma once

#include <cstdint>

#include "support/always_inline.h"

namespace bronze::runtime {

// How two texts compare, and the hash of one, over the units each holds in
// bytes or in 16 bits, as templates over the world they run in: the runtime's
// strings (string.cpp), and texts whose units may be any (check/prove_text.h).
//
// A World has Text, Unit, Word and
//     sameObject(a, b), length(t), narrow(t)   whether t holds its units in bytes
//     unit(t, i), sameUnit(u, v), unitBefore(u, v)
//     unitOr(u, v), noUnit(), fitsByte(u)
//     sameStorage(a, b)      of one width and length: their bytes are the same
//     hashKnown(t), knownHash(t), sameHash(g, h)
//     seed(units a word holds, length), step(h, word), top(h)
//     noWord(), withUnit(word, u, bits up)
//     bytesWord(t, i, n)     n bytes of a narrow text from i on, the first lowest

template <class World>
BRONZE_ALWAYS_INLINE bool sameText(World& w, const typename World::Text& a, const typename World::Text& b) {
    if (w.sameObject(a, b)) return true;
    if (w.length(a) != w.length(b)) return false;
    // One text has one hash (textHash).
    if (w.hashKnown(a) && w.hashKnown(b) && !w.sameHash(w.knownHash(a), w.knownHash(b))) return false;
    if (w.narrow(a) == w.narrow(b)) return w.sameStorage(a, b);
    const uint32_t length = w.length(a);
    for (uint32_t i = 0; i < length; ++i) {
        if (!w.sameUnit(w.unit(a, i), w.unit(b, i))) return false;
    }
    return true;
}

// ECMA-262 7.2.12 IsLessThan, step 3.
template <class World>
bool textBefore(World& w, const typename World::Text& a, const typename World::Text& b) {
    const uint32_t shared = w.length(a) < w.length(b) ? w.length(a) : w.length(b);
    for (uint32_t i = 0; i < shared; ++i) {
        const typename World::Unit u = w.unit(a, i), v = w.unit(b, i);
        if (!w.sameUnit(u, v)) return w.unitBefore(u, v);
    }
    return w.length(a) < w.length(b);
}

// A text of units that all fit a byte has the hash of its bytes, eight to a
// word, whichever way it holds them, so the two spellings of a key are one key.
// Another, which no text held in bytes equals, has that of its units, four to a
// word.
template <class World>
BRONZE_ALWAYS_INLINE auto textHash(World& w, const typename World::Text& t) {
    const uint32_t length = w.length(t);
    uint32_t i = 0;
    if (w.narrow(t)) {
        typename World::Word h = w.seed(8, length);
        for (; length - i >= 8; i += 8) h = w.step(h, w.bytesWord(t, i, 8));
        if (i < length) h = w.step(h, w.bytesWord(t, i, length - i));
        return w.top(h);
    }
    typename World::Unit any = w.noUnit();
    for (uint32_t k = 0; k < length; ++k) any = w.unitOr(any, w.unit(t, k));
    const uint32_t perWord = w.fitsByte(any) ? 8 : 4, bits = 64 / perWord;
    typename World::Word h = w.seed(perWord, length);
    for (; i < length; i += perWord) {
        typename World::Word word = w.noWord();
        for (uint32_t k = 0; k < perWord && i + k < length; ++k) word = w.withUnit(word, w.unit(t, i + k), bits * k);
        h = w.step(h, word);
    }
    return w.top(h);
}

}  // namespace bronze::runtime
