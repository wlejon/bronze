#include "runtime/string.h"

#include <bit>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <utility>
#include <vector>

namespace bronze {

namespace {

// A string's units, as bytes, for the arena's intern table. Two strings with
// the same text in different encodings hash apart and simply are not shared.
size_t unitBytes(const StringHeader* s) {
    return s->isUTF16() ? static_cast<size_t>(s->length) * sizeof(uint16_t) : s->length;
}

inline uint32_t arenaStringHash(const StringHeader* s) noexcept {
    const uint32_t f = s->flags;
    const uint32_t h = ((f & StringHeader::kHasHashFlag) != 0 ? (f & 0xFFFFFFFCU) : s->hash()) >> 2;
    return h ^ (s->isUTF16() ? 0x9E3779B9U : 0U);
}

inline bool arenaStringEq(const StringHeader* a, const StringHeader* b) noexcept {
    if (a == b) return true;
    return a->isUTF16() == b->isUTF16() && a->length == b->length &&
           (a->flags & 0xFFFFFFFCU) == (b->flags & 0xFFFFFFFCU) &&
           std::memcmp(a->storage() + 1, b->storage() + 1, unitBytes(a)) == 0;
}

struct ArenaStringSet {
    std::vector<const StringHeader*> buckets;
    size_t count = 0;

    const StringHeader* find(const StringHeader* s) const noexcept {
        if (buckets.empty()) return nullptr;
        const uint32_t mask = static_cast<uint32_t>(buckets.size()) - 1;
        for (uint32_t i = arenaStringHash(s) & mask;; i = (i + 1) & mask) {
            const StringHeader* slot = buckets[i];
            if (slot == nullptr || arenaStringEq(slot, s)) return slot;
        }
    }

    const StringHeader* findLatin1(const char* bytes, uint32_t len, uint32_t hash) const noexcept {
        if (buckets.empty()) return nullptr;
        const uint32_t mask = static_cast<uint32_t>(buckets.size()) - 1;
        for (uint32_t i = (hash >> 2) & mask;; i = (i + 1) & mask) {
            const StringHeader* slot = buckets[i];
            if (slot == nullptr) return nullptr;
            if (!slot->isUTF16() && slot->length == len && (slot->flags & 0xFFFFFFFCU) == hash &&
                std::memcmp(slot->latin1Data(), bytes, len) == 0) {
                return slot;
            }
        }
    }

    void grow() {
        const size_t nextCap = buckets.empty() ? 64 : buckets.size() * 2;
        std::vector<const StringHeader*> next(nextCap, nullptr);
        const uint32_t mask = static_cast<uint32_t>(nextCap) - 1;
        for (const StringHeader* e : buckets) {
            if (e == nullptr) continue;
            uint32_t i = arenaStringHash(e) & mask;
            while (next[i] != nullptr) i = (i + 1) & mask;
            next[i] = e;
        }
        buckets = std::move(next);
    }

    std::pair<const StringHeader*, bool> insert(const StringHeader* s) {
        if ((count + 1) * 2 > buckets.size()) grow();
        const uint32_t mask = static_cast<uint32_t>(buckets.size()) - 1;
        for (uint32_t i = arenaStringHash(s) & mask;; i = (i + 1) & mask) {
            const StringHeader* slot = buckets[i];
            if (slot == nullptr) {
                buckets[i] = s;
                ++count;
                return {s, true};
            }
            if (arenaStringEq(slot, s)) return {slot, false};
        }
    }
};

struct ArenaStringTable {
    ArenaStringSet strings;
    StringHeader* empty = nullptr;
    StringHeader* latin1Chars[256] = {};
    bool allLatin1Ready = false;
};

ArenaStringTable* ensureArenaStringTable(NonMovingArena& arena) {
    auto* table = static_cast<ArenaStringTable*>(arena.string_table());
    if (table == nullptr) {
        table = arena.create<ArenaStringTable>();
        arena.set_string_table(table);
    }
    return table;
}

// One step of the WHATWG UTF-8 decoder (Encoding Standard 4.3, Unicode's
// maximal subparts): the code point at s[i] and the bytes it takes. A lead
// byte that cannot start a sequence (a continuation byte, C0/C1, F5..FF) is
// U+FFFD; so is a sequence cut short or broken by a byte out of range, for
// the lead and the continuation bytes valid so far, and the byte that broke
// it starts the next step (D7 34 is U+FFFD then '4'). The first
// continuation's range after E0, ED, F0 and F4 refuses overlongs, surrogates
// and anything past U+10FFFF. With `surrogates` (WTF-8, the runtime's own
// UTF-8 for a string, which a lone surrogate round-trips through), ED takes
// A0..BF as well: U+D800..U+DFFF decode.
uint32_t utf8Step(const unsigned char* s, uint32_t n, uint32_t i, uint32_t& cp, bool surrogates) {
    const uint32_t b0 = s[i];
    if (b0 < 0x80) {
        cp = b0;
        return 1;
    }
    uint32_t need = 0, lower = 0x80, upper = 0xBF;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        need = 1;
        cp = b0 & 0x1F;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        need = 2;
        cp = b0 & 0x0F;
        if (b0 == 0xE0) lower = 0xA0;
        else if (b0 == 0xED && !surrogates) upper = 0x9F;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        need = 3;
        cp = b0 & 0x07;
        if (b0 == 0xF0) lower = 0x90;
        else if (b0 == 0xF4) upper = 0x8F;
    } else {
        cp = 0xFFFD;
        return 1;
    }
    for (uint32_t k = 1; k <= need; ++k) {
        if (i + k >= n || s[i + k] < lower || s[i + k] > upper) {
            cp = 0xFFFD;
            return k;
        }
        cp = (cp << 6) | (s[i + k] & 0x3F);
        lower = 0x80;
        upper = 0xBF;
    }
    return need + 1;
}

// 8-byte SWAR ASCII prefix scan (proven 4.48x–6.93x faster in brass SMT + silicon bench).
inline uint32_t asciiPrefixLenSWAR(const unsigned char* s, uint32_t n) noexcept {
    uint32_t i = 0;
    while (i + 8 <= n) {
        uint64_t word = 0;
        std::memcpy(&word, s + i, sizeof(word));
        if ((word & 0x8080808080808080ULL) != 0) break;
        i += 8;
    }
    while (i < n && s[i] < 0x80u) ++i;
    return i;
}

// UTF-8 into a string: Latin-1 when every code point fits, else UTF-16
// (surrogate pairs past U+FFFF). `latin1(n)` / `utf16(n)` allocate n units.
template <class MakeLatin1, class MakeUTF16>
StringHeader* decodeUTF8(const char* str, uint32_t n, bool surrogates, MakeLatin1 latin1, MakeUTF16 utf16) {
    const auto* s = reinterpret_cast<const unsigned char*>(str);
    const uint32_t asciiPrefix = asciiPrefixLenSWAR(s, n);
    if (asciiPrefix == n) {
        StringHeader* h = latin1(n);
        char* dst = h->latin1Data();
        if (n > 0) std::memcpy(dst, str, n);
        dst[n] = '\0';
        return h;
    }
    bool isLatin1 = true;
    uint32_t units = asciiPrefix;
    for (uint32_t i = asciiPrefix, cp = 0; i < n;) {
        i += utf8Step(s, n, i, cp, surrogates);
        units += cp >= 0x10000 ? 2 : 1;
        if (cp > 0xFF) isLatin1 = false;
    }
    if (isLatin1) {
        StringHeader* h = latin1(units);
        char* dst = h->latin1Data();
        if (asciiPrefix > 0) std::memcpy(dst, str, asciiPrefix);
        uint32_t o = asciiPrefix;
        for (uint32_t i = asciiPrefix, cp = 0; i < n;) {
            i += utf8Step(s, n, i, cp, surrogates);
            dst[o++] = static_cast<char>(cp);
        }
        dst[units] = '\0';
        return h;
    }
    StringHeader* h = utf16(units);
    uint16_t* dst = h->utf16Data();
    for (uint32_t k = 0; k < asciiPrefix; ++k) dst[k] = static_cast<uint16_t>(s[k]);
    uint32_t o = asciiPrefix;
    for (uint32_t i = asciiPrefix, cp = 0; i < n;) {
        i += utf8Step(s, n, i, cp, surrogates);
        if (cp >= 0x10000) {
            const uint32_t v = cp - 0x10000;
            dst[o++] = static_cast<uint16_t>(0xD800 + (v >> 10));
            dst[o++] = static_cast<uint16_t>(0xDC00 + (v & 0x3FF));
        } else {
            dst[o++] = static_cast<uint16_t>(cp);
        }
    }
    dst[units] = 0;
    return h;
}

}  // namespace

StringHeader* StringHeader::createLatin1(Heap& heap, const char* str, uint32_t len) {
    size_t payload_size = sizeof(uint32_t) + sizeof(uint32_t) + len + 1;
    HeapObjectHeader* h = str ? heap.allocateLeafUninitialized(payload_size, Tag::String)
                              : heap.allocate(payload_size, Tag::String);
    auto* s = reinterpret_cast<StringHeader*>(h);
    s->length = len;
    s->flags = 0;
    if (str && len > 0) {
        std::memcpy(s->latin1Data(), str, len);
    }
    s->latin1Data()[len] = '\0';
    return s;
}

StringHeader* StringHeader::createUTF16(Heap& heap, const uint16_t* str, uint32_t len) {
    size_t payload_size = sizeof(uint32_t) + sizeof(uint32_t) + (static_cast<size_t>(len) * sizeof(uint16_t)) + sizeof(uint16_t);
    HeapObjectHeader* h = str ? heap.allocateLeafUninitialized(payload_size, Tag::String)
                              : heap.allocate(payload_size, Tag::String);
    auto* s = reinterpret_cast<StringHeader*>(h);
    s->length = len;
    s->flags = kUTF16Flag;
    if (str && len > 0) {
        // From bytes: a structured clone's are not always at an even address.
        std::memcpy(s->utf16Data(), reinterpret_cast<const unsigned char*>(str), len * sizeof(uint16_t));
    }
    s->utf16Data()[len] = 0;
    return s;
}

StringHeader* StringHeader::createFromUTF8(Heap& heap, const char* str, uint32_t utf8_len) {
    if (!str || utf8_len == 0) {
        return createLatin1(heap, "", 0);
    }
    // ASCII is its own Latin-1: one 8-byte SWAR scan and a copy, not two decoding
    // passes (an Error's stack text is a few hundred ASCII bytes).
    const bool ascii =
        asciiPrefixLenSWAR(reinterpret_cast<const unsigned char*>(str), utf8_len) == utf8_len;
    if (ascii) return createLatin1(heap, str, utf8_len);
    return decodeUTF8(
        str, utf8_len, /*surrogates=*/true, [&](uint32_t n) { return createLatin1(heap, nullptr, n); },
        [&](uint32_t n) { return createUTF16(heap, nullptr, n); });
}

StringHeader* StringHeader::createFromUTF8(Heap& heap, std::string_view sv) {
    return createFromUTF8(heap, sv.data(), static_cast<uint32_t>(sv.size()));
}

StringHeader* StringHeader::createFromHostUTF8(Heap& heap, std::string_view sv) {
    if (sv.empty()) return createLatin1(heap, "", 0);
    return decodeUTF8(
        sv.data(), static_cast<uint32_t>(sv.size()), /*surrogates=*/false,
        [&](uint32_t n) { return createLatin1(heap, nullptr, n); },
        [&](uint32_t n) { return createUTF16(heap, nullptr, n); });
}

uint16_t StringHeader::charCodeAt(uint32_t index) const noexcept {
    if (index >= length) {
        return 0;
    }
    if (isLatin1()) {
        return static_cast<uint8_t>(latin1Data()[index]);
    } else {
        return utf16Data()[index];
    }
}

bool StringHeader::equals(const StringHeader& other) const noexcept {
    if (this == &other) {
        return true;
    }
    if (length != other.length) {
        return false;
    }
    if ((flags & kHasHashFlag) != 0 && (other.flags & kHasHashFlag) != 0 &&
        (flags & 0xFFFFFFFCU) != (other.flags & 0xFFFFFFFCU)) {
        return false;
    }
    if (isLatin1() && other.isLatin1()) {
        return std::memcmp(latin1Data(), other.latin1Data(), length) == 0;
    }
    if (isUTF16() && other.isUTF16()) {
        return std::memcmp(utf16Data(), other.utf16Data(), length * sizeof(uint16_t)) == 0;
    }
    for (uint32_t i = 0; i < length; ++i) {
        if (charCodeAt(i) != other.charCodeAt(i)) {
            return false;
        }
    }
    return true;
}

bool StringHeader::lessThan(const StringHeader& other) const noexcept {
    // charCodeAt on both sides rather than a memcmp on the latin1 pair: a
    // latin1 byte at or above 0x80 is a code unit above 0x7F, and `char` is
    // signed on this target, so memcmp would order "é" below "a".
    const uint32_t shared = length < other.length ? length : other.length;
    for (uint32_t i = 0; i < shared; ++i) {
        const uint16_t a = charCodeAt(i);
        const uint16_t b = other.charCodeAt(i);
        if (a != b) return a < b;
    }
    // 7.2.13 step 3: a prefix is less than what extends it, and equal strings
    // are not less than each other — which is what makes `<=` differ from `<`.
    return length < other.length;
}

namespace {

// One step of the content hash: a word of the string folded into the state.
inline uint64_t hashStep(uint64_t h, uint64_t word) noexcept {
    h = (h ^ word) * 0x9E3779B97F4A7C15ULL;
    return h ^ (h >> 29);
}

// The hash of a string whose every unit fits a byte, eight units a step. A
// key built by concatenation is hashed once per string object, so a long
// cache key pays this every time it is rebuilt; a unit at a time was most of
// such a lookup.
uint64_t hashNarrow(const uint8_t* bytes, uint32_t length) noexcept {
    uint64_t h = 0x243F6A8885A308D3ULL ^ length;
    while (length >= 8) {
        uint64_t word;
        std::memcpy(&word, bytes, 8);
        h = hashStep(h, word);
        bytes += 8;
        length -= 8;
    }
    if (length != 0) {
        uint64_t word = 0;
        if constexpr (std::endian::native == std::endian::little) {
            if (length >= 4) {
                uint32_t lo = 0;
                std::memcpy(&lo, bytes, 4);
                word = lo;
                bytes += 4;
                length -= 4;
                uint32_t hi = 0;
                if (length >= 2) {
                    uint16_t h16 = 0;
                    std::memcpy(&h16, bytes, 2);
                    hi = h16;
                    if (length == 3) hi |= static_cast<uint32_t>(bytes[2]) << 16;
                } else if (length == 1) {
                    hi = bytes[0];
                }
                word |= static_cast<uint64_t>(hi) << 32;
            } else if (length >= 2) {
                uint16_t lo16 = 0;
                std::memcpy(&lo16, bytes, 2);
                word = lo16;
                if (length == 3) word |= static_cast<uint64_t>(bytes[2]) << 16;
            } else {
                word = bytes[0];
            }
        } else {
            std::memcpy(&word, bytes, length);
        }
        h = hashStep(h, word);
    }
    return h;
}

// A two-byte string hashes as the one-byte string of the same content would
// when it could have been one, so the two spellings of one key are one key;
// a string with a wider unit equals no one-byte string and hashes its units
// as they lie.
uint64_t hashWide(const uint16_t* units, uint32_t length) noexcept {
    uint16_t any = 0;
    for (uint32_t i = 0; i < length; ++i) any |= units[i];
    if (any < 0x100) {
        uint64_t h = 0x243F6A8885A308D3ULL ^ length;
        uint32_t i = 0;
        while (i < length) {
            uint64_t word = 0;
            const uint32_t take = length - i < 8 ? length - i : 8;
            for (uint32_t k = 0; k < take; ++k) word |= static_cast<uint64_t>(units[i + k]) << (8 * k);
            h = hashStep(h, word);
            i += take;
        }
        return h;
    }
    uint64_t h = 0x13198A2E03707344ULL ^ length;
    uint32_t i = 0;
    while (i < length) {
        uint64_t word = 0;
        const uint32_t take = length - i < 4 ? length - i : 4;
        for (uint32_t k = 0; k < take; ++k) word |= static_cast<uint64_t>(units[i + k]) << (16 * k);
        h = hashStep(h, word);
        i += take;
    }
    return h;
}

}  // namespace

uint32_t StringHeader::computeHash() const noexcept {
    if ((flags & kHasHashFlag) != 0) {
        return flags & 0xFFFFFFFCU;
    }

    const uint64_t wide = isLatin1()
                              ? hashNarrow(reinterpret_cast<const uint8_t*>(latin1Data()), length)
                              : hashWide(utf16Data(), length);
    // The low two bits of the cached word are the flags, so the hash a table
    // masks comes from the well-mixed top half.
    const auto h = static_cast<uint32_t>(wide >> 32);

    uint32_t cached_hash = h & 0xFFFFFFFCU;
    flags = cached_hash | kHasHashFlag | (flags & kUTF16Flag);
    return cached_hash;
}

uint32_t StringHeader::hashLatin1(const char* bytes, uint32_t length) noexcept {
    const uint64_t wide = hashNarrow(reinterpret_cast<const uint8_t*>(bytes), length);
    return static_cast<uint32_t>(wide >> 32) & 0xFFFFFFFCU;
}

static void copyUnitsInto(StringHeader* dst, uint32_t at, const StringHeader* src);

namespace {

// A view of the first `length` units of the buffer `buf` holds.
Value makeView(Heap& heap, Rooted<Value>& buf, uint32_t length) {
    HeapObjectHeader* h =
        heap.allocate(2 * sizeof(uint32_t) + sizeof(Value), Tag::String, GcLayout::Cell);
    auto* v = reinterpret_cast<StringHeader*>(h);
    v->header.flags = StringHeader::kViewFlag;
    v->length = length;
    v->flags = buf.get().asString<StringHeader>()->flags & StringHeader::kUTF16Flag;
    auto* slot = reinterpret_cast<Value*>(v + 1);
    *slot = buf.get();
    gcWriteBarrier(slot, buf.get());
    return Value::fromString(v);
}

// `a + b` as a view (StringHeader::concat's long case).
Value concatView(Heap& heap, Rooted<Value>& a, Rooted<Value>& b) {
    const StringHeader* sA = a.get().asString<StringHeader>();
    const StringHeader* sB = b.get().asString<StringHeader>();
    const uint32_t lenA = sA->length;
    const uint32_t lenB = sB->length;
    const uint32_t total = lenA + lenB;
    const bool utf16 = sA->isUTF16() || sB->isUTF16();

    // `a` ends where its buffer's text ends, so the units after it are free:
    // nothing else reads them, since every other view of this buffer is no
    // longer than `a`.
    if (sA->isView()) {
        auto* buf = const_cast<StringHeader*>(sA->storage());
        if (buf->length == lenA && buf->isUTF16() == utf16 && buf->capacity() >= total) {
            copyUnitsInto(buf, lenA, sB);
            buf->length = total;
            Rooted<Value> bufRoot{Value::fromString(buf)};
            return makeView(heap, bufRoot, total);
        }
    }

    // A new buffer. Its room doubles each time one fills, so a string built
    // by n appends is copied O(log n) times; the first buffer of a string
    // (`a` was no view) gets room for a few more pieces like `b`, at most
    // what it already holds, so one `long + long` does not reserve twice its
    // size on the chance that it is the start of a loop.
    uint64_t cap = static_cast<uint64_t>(total) * 2;
    if (!sA->isView()) {
        uint64_t room = static_cast<uint64_t>(lenB) * 8;
        if (room < 64) room = 64;
        if (room > total) room = total;
        cap = total + room;
    }
    if (cap > UINT32_MAX - 1) cap = UINT32_MAX - 1;
    StringHeader* buf = StringHeader::createBuilder(heap, utf16, total, static_cast<uint32_t>(cap));
    buf->sealBuilder();
    copyUnitsInto(buf, 0, a.get().asString<StringHeader>());
    copyUnitsInto(buf, lenA, b.get().asString<StringHeader>());
    Rooted<Value> bufRoot{Value::fromString(buf)};
    return makeView(heap, bufRoot, total);
}

}  // namespace

Value StringHeader::concat(Heap& heap, Rooted<Value>& a, Rooted<Value>& b) {
    if (!a.get().isString() || !b.get().isString()) {
        std::cerr << "Hard runtime error: Invalid string concat arguments" << std::endl;
        std::abort();
    }

    const StringHeader* sA = a.get().asString<StringHeader>();
    const StringHeader* sB = b.get().asString<StringHeader>();

    uint32_t lenA = sA->length;
    uint32_t lenB = sB->length;
    if (lenA == 0 && !sB->isBuilder()) return b.get();
    if (lenB == 0 && !sA->isBuilder()) return a.get();
    if (lenB > UINT32_MAX - lenA) {
        std::cerr << "Hard runtime error: string concatenation length overflows 2^32"
                  << std::endl;
        std::abort();
    }
    uint32_t totalLen = lenA + lenB;
    if (totalLen >= kViewMinLength) return concatView(heap, a, b);

    bool bothLatin1 = sA->isLatin1() && sB->isLatin1();

    if (bothLatin1) {
        StringHeader* res = createLatin1(heap, nullptr, totalLen);
        sA = a.get().asString<StringHeader>();
        sB = b.get().asString<StringHeader>();

        char* dst = res->latin1Data();
        if (lenA > 0) std::memcpy(dst, sA->latin1Data(), lenA);
        if (lenB > 0) std::memcpy(dst + lenA, sB->latin1Data(), lenB);
        dst[totalLen] = '\0';
        return Value::fromString(res);
    } else {
        StringHeader* res = createUTF16(heap, nullptr, totalLen);
        sA = a.get().asString<StringHeader>();
        sB = b.get().asString<StringHeader>();

        uint16_t* dst = res->utf16Data();
        for (uint32_t i = 0; i < lenA; ++i) {
            dst[i] = sA->charCodeAt(i);
        }
        for (uint32_t i = 0; i < lenB; ++i) {
            dst[lenA + i] = sB->charCodeAt(i);
        }
        dst[totalLen] = 0;
        return Value::fromString(res);
    }
}

StringHeader* StringHeader::createBuilder(Heap& heap, bool utf16, uint32_t len, uint32_t cap) {
    if (cap < len) cap = len;
    const size_t unit = utf16 ? sizeof(uint16_t) : 1;
    const size_t payload_size =
        sizeof(uint32_t) + sizeof(uint32_t) + (static_cast<size_t>(cap) + 1) * unit;
    HeapObjectHeader* h = heap.allocate(payload_size, Tag::String);
    auto* s = reinterpret_cast<StringHeader*>(h);
    s->header.flags = kBuilderFlag;
    s->length = len;
    s->flags = utf16 ? kUTF16Flag : 0;
    if (utf16) {
        s->utf16Data()[len] = 0;
    } else {
        s->latin1Data()[len] = '\0';
    }
    return s;
}

// Copy `src`'s units into `dst` starting at `at`, widening when the
// destination is UTF-16 and the source is not. Neither allocates, so neither
// operand can move underneath it.
static void copyUnitsInto(StringHeader* dst, uint32_t at, const StringHeader* src) {
    const uint32_t n = src->length;
    if (n == 0) return;
    if (!dst->isUTF16()) {
        std::memcpy(dst->latin1Data() + at, src->latin1Data(), n);
        return;
    }
    uint16_t* out = dst->utf16Data() + at;
    if (src->isUTF16()) {
        std::memcpy(out, src->utf16Data(), static_cast<size_t>(n) * sizeof(uint16_t));
        return;
    }
    const unsigned char* in = reinterpret_cast<const unsigned char*>(src->latin1Data());
    for (uint32_t i = 0; i < n; ++i) out[i] = in[i];
}

void StringHeader::startBuilder(Heap& heap, Rooted<Value>& s, uint32_t cap) {
    const StringHeader* src = s.get().asString<StringHeader>();
    const uint32_t len = src->length;
    const bool utf16 = src->isUTF16();
    if (cap < len) cap = len;
    StringHeader* b = createBuilder(heap, utf16, len, cap);
    // The mint allocated, so the source may have moved; the root is the only
    // pointer to it that survived.
    src = s.get().asString<StringHeader>();
    copyUnitsInto(b, 0, src);
    s.set(Value::fromString(b));
}

void StringHeader::appendToBuilder(Heap& heap, Rooted<Value>& dst, Rooted<Value>& src) {
    StringHeader* b = dst.get().asString<StringHeader>();
    const StringHeader* s = src.get().asString<StringHeader>();
    const uint32_t addLen = s->length;
    if (addLen == 0) return;

    const uint32_t oldLen = b->length;
    if (addLen > UINT32_MAX - oldLen) {
        std::cerr << "Hard runtime error: string concatenation length overflows 2^32"
                  << std::endl;
        std::abort();
    }
    const uint32_t newLen = oldLen + addLen;
    const bool needUTF16 = b->isUTF16() || s->isUTF16();

    if (needUTF16 == b->isUTF16() && b->capacity() >= newLen) {
        copyUnitsInto(b, oldLen, s);
        b->length = newLen;
        if (needUTF16) {
            b->utf16Data()[newLen] = 0;
        } else {
            b->latin1Data()[newLen] = '\0';
        }
        // The text changed, so any hash cached over the old text is a lie.
        // `flags` holds the hash from bit 2 up, so clearing it back to the
        // encoding bit is what un-caches it.
        b->flags &= kUTF16Flag;
        return;
    }

    // No room, or a Latin-1 builder that has just met a UTF-16 piece. Either
    // way the text moves, and the new allocation grows by half again on top of
    // what this append needs, so a chain that keeps outrunning its hint still
    // reallocates a logarithmic number of times rather than once per operand.
    uint32_t want = newLen;
    const uint32_t grown = b->capacity() + b->capacity() / 2;
    if (grown > want) want = grown;
    StringHeader* nb = createBuilder(heap, needUTF16, newLen, want);
    // `createBuilder` allocated, so both operands may have moved. Nothing
    // below allocates, so `nb` needs no root of its own.
    b = dst.get().asString<StringHeader>();
    s = src.get().asString<StringHeader>();
    copyUnitsInto(nb, 0, b);
    copyUnitsInto(nb, oldLen, s);
    if (needUTF16) {
        nb->utf16Data()[newLen] = 0;
    } else {
        nb->latin1Data()[newLen] = '\0';
    }
    dst.set(Value::fromString(nb));
}

// One copy per distinct content for the life of the arena. It used to be a
// copy per call, and its callers call it on hot paths — every shape transition
// taken (Shape::addProperty copies the key before it looks for the edge), every
// named host function made — so a program that kept building objects kept
// growing the immortal arena: a UI re-rendering its views gained tens of
// megabytes a minute of property names it already had. A shared copy is sound
// because an arena string is immutable (sealed, never a builder) and every
// consumer matches string keys by content.
StringHeader* StringHeader::findInternedInArena(NonMovingArena& arena, const StringHeader* src) {
    ArenaStringTable* table = static_cast<ArenaStringTable*>(arena.string_table());
    if (table == nullptr || src == nullptr) return nullptr;
    if (src->isLatin1()) {
        if (src->length == 0 && table->empty != nullptr) return table->empty;
        if (src->length == 1) {
            if (StringHeader* ch = table->latin1Chars[static_cast<uint8_t>(src->latin1Data()[0])]) {
                return ch;
            }
        }
    }
    if (const StringHeader* hit = table->strings.find(src)) return const_cast<StringHeader*>(hit);
    // A UTF-16 string whose code units all fit Latin-1 must match an interned
    // Latin-1 string of the same characters (`===` is encoding-independent).
    if (src->isUTF16()) {
        const uint16_t* units = src->utf16Data();
        const uint32_t len = src->length;
        for (uint32_t i = 0; i < len; ++i) {
            if (units[i] > 0xFF) return nullptr;
        }
        if (len == 0 && table->empty != nullptr) return table->empty;
        if (len == 1) {
            if (StringHeader* ch = table->latin1Chars[static_cast<uint8_t>(units[0])]) return ch;
        }
        if (len <= 256) {
            char buf[256];
            for (uint32_t i = 0; i < len; ++i) buf[i] = static_cast<char>(units[i]);
            return const_cast<StringHeader*>(
                table->strings.findLatin1(buf, len, StringHeader::hashLatin1(buf, len)));
        }
        std::vector<char> buf(len);
        for (uint32_t i = 0; i < len; ++i) buf[i] = static_cast<char>(units[i]);
        return const_cast<StringHeader*>(
            table->strings.findLatin1(buf.data(), len, StringHeader::hashLatin1(buf.data(), len)));
    }
    return nullptr;
}

StringHeader* StringHeader::internToArena(NonMovingArena& arena, const StringHeader* src) {
    if (src->isLatin1()) {
        if (src->length == 0) return emptyInArena(arena);
        if (src->length == 1) {
            return latin1CharInArena(arena, static_cast<uint8_t>(src->latin1Data()[0]));
        }
    }
    ArenaStringTable* table = ensureArenaStringTable(arena);
    if (const StringHeader* hit = table->strings.find(src)) return const_cast<StringHeader*>(hit);
    const size_t units = unitBytes(src);
    const size_t term = src->isUTF16() ? sizeof(uint16_t) : 1;
    const size_t total = sizeof(StringHeader) + units + term;
    void* mem = arena.allocate(total, alignof(StringHeader));
    std::memcpy(mem, src, sizeof(StringHeader));
    std::memcpy(static_cast<StringHeader*>(mem) + 1, src->storage() + 1, units);
    auto* out = static_cast<StringHeader*>(mem);
    out->header.flags = 0;
    if (out->isUTF16()) {
        out->utf16Data()[out->length] = 0;
    } else {
        out->latin1Data()[out->length] = '\0';
    }
    // The copy is exact-fit and immortal, so whatever slack the source had is
    // gone and the builder mark must not survive into it: an arena string that
    // still claimed to be an appendable builder would offer room that this
    // allocation does not have.
    out->header.flags = kArenaFlag | kInternedFlag;
    out->header.size = static_cast<uint32_t>(total);
    out->hash();
    table->strings.insert(out);
    return out;
}

StringHeader* StringHeader::copyToOld(Heap& heap, Rooted<Value>& src) {
    const size_t units = unitBytes(src.get().asString<StringHeader>());
    const bool utf16 = src.get().asString<StringHeader>()->isUTF16();
    // The units and the terminator every reader of the data may rely on.
    const size_t payload = sizeof(uint32_t) * 2 + units + (utf16 ? sizeof(uint16_t) : 1);
    auto* out = reinterpret_cast<StringHeader*>(heap.allocateOld(payload, Tag::String));
    const StringHeader* from = src.get().asString<StringHeader>();
    out->length = from->length;
    out->flags = from->flags;
    std::memcpy(out + 1, from->storage() + 1, units);
    if (utf16) {
        out->utf16Data()[out->length] = 0;
    } else {
        out->latin1Data()[out->length] = '\0';
    }
    return out;
}

StringHeader* StringHeader::createLatin1Old(Heap& heap, const char* bytes, uint32_t length) {
    auto* out = reinterpret_cast<StringHeader*>(
        heap.allocateOld(sizeof(uint32_t) * 2 + static_cast<size_t>(length) + 1, Tag::String));
    out->length = length;
    out->flags = hashLatin1(bytes, length) | kHasHashFlag;
    std::memcpy(out + 1, bytes, length);
    out->latin1Data()[length] = '\0';
    return out;
}

StringHeader* StringHeader::adoptIntoArena(NonMovingArena& arena, StringHeader* owned) {
    ArenaStringTable* table = ensureArenaStringTable(arena);
    owned->sealBuilder();
    static_assert(StringHeader::kInternedFlag == BRONZE_ABI_STRING_INTERNED_BIT);
    auto [hit, inserted] = table->strings.insert(owned);
    StringHeader* canon = const_cast<StringHeader*>(hit);
    canon->header.flags |= kInternedFlag;
    canon->hash();
    if (canon->isLatin1()) {
        if (canon->length == 0 && table->empty == nullptr) {
            table->empty = canon;
        } else if (canon->length == 1) {
            const auto ch = static_cast<uint8_t>(canon->latin1Data()[0]);
            if (table->latin1Chars[ch] == nullptr) table->latin1Chars[ch] = canon;
        }
    }
    return canon;
}

StringHeader* StringHeader::emptyInArena(NonMovingArena& arena) {
    ArenaStringTable* table = ensureArenaStringTable(arena);
    if (table->empty != nullptr) return table->empty;
    return adoptIntoArena(arena, createLatin1InArena(arena, "", 0));
}

StringHeader* StringHeader::latin1CharInArena(NonMovingArena& arena, uint8_t ch) {
    ArenaStringTable* table = ensureArenaStringTable(arena);
    if (StringHeader* cached = table->latin1Chars[ch]) return cached;
    const char c = static_cast<char>(ch);
    return adoptIntoArena(arena, createLatin1InArena(arena, &c, 1));
}

StringHeader* const* StringHeader::latin1CharTableInArena(NonMovingArena& arena) {
    ArenaStringTable* table = ensureArenaStringTable(arena);
    if (!table->allLatin1Ready) {
        for (uint32_t i = 0; i < 256; ++i) {
            if (table->latin1Chars[i] == nullptr) {
                latin1CharInArena(arena, static_cast<uint8_t>(i));
            }
        }
        table->allLatin1Ready = true;
    }
    return table->latin1Chars;
}

StringHeader* StringHeader::slice(Heap& heap, NonMovingArena& arena, const Rooted<Value>& strRoot,
                                  uint32_t start, uint32_t end) {
    if (end <= start) return emptyInArena(arena);
    const uint32_t sliceLen = end - start;
    const StringHeader* s = strRoot.get().asString<StringHeader>();
    // The whole string is the string: a String has no identity a program can
    // tell from an equal one's. Not a builder, whose slack a `+` chain may
    // still write into.
    if (start == 0 && sliceLen == s->getLength() && !s->isBuilder()) return const_cast<StringHeader*>(s);
    if (sliceLen == 1) {
        const uint16_t u = s->charCodeAt(start);
        if (u <= 0xFF) return latin1CharInArena(arena, static_cast<uint8_t>(u));
        return createUTF16(heap, &u, 1);
    }
    if (s->isLatin1()) {
        StringHeader* res = createLatin1(heap, nullptr, sliceLen);
        const StringHeader* src = strRoot.get().asString<StringHeader>();
        std::memcpy(res->latin1Data(), src->latin1Data() + start, sliceLen);
        return res;
    }
    const uint16_t* u16 = s->utf16Data() + start;
    bool allLatin1 = true;
    for (uint32_t i = 0; i < sliceLen; ++i) {
        if (u16[i] > 0xFF) {
            allLatin1 = false;
            break;
        }
    }
    if (allLatin1) {
        StringHeader* res = createLatin1(heap, nullptr, sliceLen);
        const StringHeader* src = strRoot.get().asString<StringHeader>();
        const uint16_t* srcU16 = src->utf16Data() + start;
        char* dst = res->latin1Data();
        for (uint32_t i = 0; i < sliceLen; ++i) {
            dst[i] = static_cast<char>(srcU16[i]);
        }
        return res;
    }
    StringHeader* res = createUTF16(heap, nullptr, sliceLen);
    const StringHeader* src = strRoot.get().asString<StringHeader>();
    std::memcpy(res->utf16Data(), src->utf16Data() + start, sliceLen * sizeof(uint16_t));
    return res;
}

StringHeader* StringHeader::createLatin1InArena(NonMovingArena& arena, const char* str, uint32_t len) {
    size_t total = sizeof(StringHeader) + len + 1;
    void* mem = arena.allocate(total, alignof(StringHeader));
    auto* hdr = static_cast<StringHeader*>(mem);
    hdr->header.tag = static_cast<uint16_t>(Tag::String);
    hdr->header.flags = kArenaFlag;
    hdr->header.size = static_cast<uint32_t>(total);
    hdr->length = len;
    hdr->flags = 0;
    if (str && len > 0) {
        std::memcpy(hdr + 1, str, len);
    }
    hdr->latin1Data()[len] = '\0';
    return hdr;
}

StringHeader* StringHeader::createUTF16InArena(NonMovingArena& arena, const uint16_t* str, uint32_t len) {
    size_t payload_size = sizeof(uint32_t) + sizeof(uint32_t) + (static_cast<size_t>(len) * sizeof(uint16_t)) + sizeof(uint16_t);
    size_t total = sizeof(HeapObjectHeader) + payload_size;
    void* mem = arena.allocate(total, alignof(StringHeader));
    auto* hdr = static_cast<StringHeader*>(mem);
    hdr->header.tag = static_cast<uint16_t>(Tag::String);
    hdr->header.flags = kArenaFlag;
    hdr->header.size = static_cast<uint32_t>(total);
    hdr->length = len;
    hdr->flags = kUTF16Flag;
    if (str && len > 0) {
        std::memcpy(hdr->utf16Data(), str, len * sizeof(uint16_t));
    }
    hdr->utf16Data()[len] = 0;
    return hdr;
}

StringHeader* StringHeader::createFromUTF8InArena(NonMovingArena& arena, const char* str, uint32_t utf8_len) {
    if (!str || utf8_len == 0) {
        return createLatin1InArena(arena, "", 0);
    }
    return decodeUTF8(
        str, utf8_len, /*surrogates=*/true, [&](uint32_t n) { return createLatin1InArena(arena, nullptr, n); },
        [&](uint32_t n) { return createUTF16InArena(arena, nullptr, n); });
}

StringHeader* StringHeader::createFromUTF8InArena(NonMovingArena& arena, std::string_view sv) {
    return createFromUTF8InArena(arena, sv.data(), static_cast<uint32_t>(sv.size()));
}

}  // namespace bronze
