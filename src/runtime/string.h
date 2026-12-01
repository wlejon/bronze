#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>

#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/value.h"

namespace bronze {

struct StringHeader {
    HeapObjectHeader header;
    uint32_t length;
    mutable uint32_t flags;

    static constexpr uint32_t kUTF16Flag = 1U << 0;
    static constexpr uint32_t kHasHashFlag = 1U << 1;

    // The `flags` word above has no spare bit: everything from bit 2 up is the
    // cached hash (`hash()` stores it there). The builder mark therefore lives
    // in the HEAP header's own flags word, which for a `Tag::String` is the one
    // field nothing else writes — `Heap::allocate` zeroes it and only a
    // `Tag::Object` ever spends it, on a HeapKind.
    static constexpr uint16_t kBuilderFlag = 1U << 0;
    // An ARENA string (the *InArena constructors and the interning pair below):
    // immortal and never moved, so its address is its identity for as long as
    // the thread's arena lives — which is what lets a cache key on it
    // (Shape::lookupProperty's memo). In the same word as kBuilderFlag for the
    // same reason; a heap string never carries it, since only the arena's
    // constructors set it and nothing copies an arena string's header onto
    // the heap.
    static constexpr uint16_t kArenaFlag = 1U << 1;
    bool isArena() const noexcept { return (header.flags & kArenaFlag) != 0; }
    // A VIEW: a string whose text is the first `length` units of another
    // string, its buffer, held as the one Value after `flags` (and traced:
    // a view is the only string allocated as a Cell). It is what `s + x`
    // answers once the text is long (`concat`), so that a loop which keeps
    // appending to one string extends the buffer in place instead of copying
    // everything it has built so far. A buffer is reachable only through its
    // views and is written only past its own `length`, so a view's text never
    // changes. A view carries its own length, encoding bit and cached hash;
    // only the units are elsewhere, and both data accessors below follow the
    // reference. There is no terminator at a view's `length`.
    static constexpr uint16_t kViewFlag = 1U << 2;
    bool isView() const noexcept { return (header.flags & kViewFlag) != 0; }
    // Set exclusively on strings canonicalized into NonMovingArena's
    // string_table (internToArena / adoptIntoArena). Two strings on the same
    // thread both carrying kInternedFlag are content-equal iff their pointers
    // are equal.
    static constexpr uint16_t kInternedFlag = 1U << 3;
    bool isInterned() const noexcept { return (header.flags & kInternedFlag) != 0; }
    // The string that holds the units: the buffer of a view, else this one.
    const StringHeader* storage() const noexcept {
        if (!isView()) return this;
        return reinterpret_cast<const Value*>(this + 1)->asString<StringHeader>();
    }

    static StringHeader* createLatin1(Heap& heap, const char* str, uint32_t len);
    static StringHeader* createUTF16(Heap& heap, const uint16_t* str, uint32_t len);
    // The runtime's own UTF-8 (WTF-8: a lone surrogate, encoded, round-trips);
    // any other ill-formed sequence decodes to U+FFFD by maximal subparts.
    static StringHeader* createFromUTF8(Heap& heap, const char* str, uint32_t utf8_len);
    static StringHeader* createFromUTF8(Heap& heap, std::string_view sv);
    // A host's UTF-8 (embed::fromUtf8, TextDecoder), as the WHATWG decoder
    // reads it: an encoded surrogate is ill-formed too.
    static StringHeader* createFromHostUTF8(Heap& heap, std::string_view sv);
    // Immortal, non-moving copy for consumers that must never point into
    // the movable heap (shape keys, the compiled key-constant table).
    // Deduplicated: the same content answers the same copy.
    static StringHeader* internToArena(NonMovingArena& arena, const StringHeader* src);
    // Read-only intern lookup: returns the arena's canonical copy when content
    // matches (without allocating), or nullptr if no matching string is interned.
    static StringHeader* findInternedInArena(NonMovingArena& arena, const StringHeader* src);
    // internToArena for a string already in `arena`: the table's copy when it
    // has one, else `owned` itself, now the copy every later intern answers.
    static StringHeader* adoptIntoArena(NonMovingArena& arena, StringHeader* owned);
    // An exact-fit copy of the string `src` holds in the heap's OLD generation,
    // which never moves it (a dictionary's key, dictionary.h). The cached hash
    // comes with it; a builder's slack and mark do not. `src` is a root
    // because the allocation can collect.
    static StringHeader* copyToOld(Heap& heap, Rooted<Value>& src);
    static StringHeader* createLatin1InArena(NonMovingArena& arena, const char* str, uint32_t len);
    static StringHeader* createUTF16InArena(NonMovingArena& arena, const uint16_t* str, uint32_t len);
    static StringHeader* createFromUTF8InArena(NonMovingArena& arena, const char* str, uint32_t utf8_len);
    static StringHeader* createFromUTF8InArena(NonMovingArena& arena, std::string_view sv);

    // Immortal empty and single-unit Latin-1 strings owned by `arena`, shared
    // with its intern table and pre-hashed so charAt, string indexing, regex
    // captures and `[...s]` allocate nothing and hit property caches by
    // identity.
    static StringHeader* emptyInArena(NonMovingArena& arena);
    static StringHeader* latin1CharInArena(NonMovingArena& arena, uint8_t ch);
    static StringHeader* const* latin1CharTableInArena(NonMovingArena& arena);

    // Substring `[start, end)` of `strRoot`, narrowing an all-Latin-1 slice of
    // a UTF-16 string and returning `arena`'s shared empty / 1-unit Latin-1
    // string when applicable. Re-reads `strRoot` across any `heap` allocation.
    static StringHeader* slice(Heap& heap, NonMovingArena& arena, const Rooted<Value>& strRoot,
                               uint32_t start, uint32_t end);

    bool isLatin1() const noexcept { return (flags & kUTF16Flag) == 0; }
    bool isUTF16() const noexcept { return (flags & kUTF16Flag) != 0; }

    const char* latin1Data() const noexcept {
        return reinterpret_cast<const char*>(storage() + 1);
    }
    char* latin1Data() noexcept {
        return const_cast<char*>(std::as_const(*this).latin1Data());
    }

    const uint16_t* utf16Data() const noexcept {
        return reinterpret_cast<const uint16_t*>(storage() + 1);
    }
    uint16_t* utf16Data() noexcept {
        return const_cast<uint16_t*>(std::as_const(*this).utf16Data());
    }

    uint32_t getLength() const noexcept { return length; }

    uint16_t charAt(uint32_t index) const noexcept { return charCodeAt(index); }
    uint16_t charCodeAt(uint32_t index) const noexcept;

    bool equals(const StringHeader& other) const noexcept;
    bool equalsASCII(std::string_view ascii) const noexcept {
        if (length != ascii.size()) return false;
        if (isLatin1()) return std::memcmp(latin1Data(), ascii.data(), length) == 0;
        const uint16_t* u = utf16Data();
        for (size_t i = 0; i < ascii.size(); ++i) {
            if (u[i] != static_cast<unsigned char>(ascii[i])) return false;
        }
        return true;
    }
    // ECMA-262 7.2.13 IsStringLessThan: the two strings are compared UTF-16
    // CODE UNIT by code unit, and a prefix is less than what extends it. Not a
    // collation and never to become one — `"Z" < "a"` is true because 0x5A
    // precedes 0x61, and a locale would answer otherwise; deterministic output
    // is a house rule; localeCompare provides deterministic root-locale code unit comparison.
    bool lessThan(const StringHeader& other) const noexcept;
    uint32_t hash() const noexcept {
        const uint32_t f = flags;
        if ((f & kHasHashFlag) != 0) return f & 0xFFFFFFFCU;
        return computeHash();
    }
    uint32_t computeHash() const noexcept;
    // hash() of the one-byte string whose units are `bytes`, without one:
    // what a key spelled in a buffer (a Number's digits) is looked up under.
    static uint32_t hashLatin1(const char* bytes, uint32_t length) noexcept;
    // A one-byte string of the OLD generation (copyToOld's kind) holding
    // `bytes`, its hash already cached.
    static StringHeader* createLatin1Old(Heap& heap, const char* bytes, uint32_t length);

    // `a + b` of two strings. A result of kViewMinLength units or more is a
    // view: appended in place when `a` is a view that ends where its buffer's
    // text does and the buffer has the room, else copied into a new buffer
    // with room to grow.
    static Value concat(Heap& heap, Rooted<Value>& a, Rooted<Value>& b);
    static constexpr uint32_t kViewMinLength = 256;

    // ---- the `+`-chain accumulator (bronze_concat_* in the ABI registry) ----
    //
    // A builder is an ordinary string that was allocated with room past its
    // `length` and carries `kBuilderFlag`. Nothing else in the runtime knows
    // that it exists: every reader goes through `length`, which is always the
    // text actually written, so a builder answers `.length`, compares, hashes
    // and prints exactly as the string it currently is. That is what makes it
    // safe for one to escape a chain that threw — it is a finished string with
    // slack, not a half-built object.
    bool isBuilder() const noexcept { return (header.flags & kBuilderFlag) != 0; }
    void sealBuilder() noexcept {
        header.flags = static_cast<uint16_t>(header.flags & ~kBuilderFlag);
    }

    // How many code units this allocation can hold, NOT counting the
    // terminator every reader of `latin1Data()` may rely on. Derived from the
    // heap header's size rather than stored, so a builder needs no field a
    // plain string does not have — and so the collector, which copies by that
    // same size, cannot disagree with the appender about where the room ends.
    uint32_t capacity() const noexcept {
        // The heap header's `size` is what the collector copies and what the
        // heap walk steps by, so it is the only honest answer to "where does
        // this allocation end".
        const size_t avail = header.size - sizeof(HeapObjectHeader) - 2 * sizeof(uint32_t);
        const size_t units = isUTF16() ? avail / sizeof(uint16_t) : avail;
        // One unit is the terminator, which is not capacity.
        return static_cast<uint32_t>(units - 1);
    }

    // A string of `len` units with room for `cap` (cap >= len), marked. The
    // units past `len` are uninitialized; the terminator at `len` is written.
    static StringHeader* createBuilder(Heap& heap, bool utf16, uint32_t len, uint32_t cap);

    // Replace the string `s` holds with a marked builder carrying the same
    // text and room for `cap` units. `s` is a root because minting collects.
    static void startBuilder(Heap& heap, Rooted<Value>& s, uint32_t cap);

    // Append `src` to the builder `dst` holds, in place when it fits and by
    // reallocating when it does not, and store the result back into `dst`.
    // Both are roots because either path can collect. `dst` must hold a marked
    // builder; `src` must hold a string.
    static void appendToBuilder(Heap& heap, Rooted<Value>& dst, Rooted<Value>& src);
};

}  // namespace bronze
