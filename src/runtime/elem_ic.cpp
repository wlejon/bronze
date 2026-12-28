#include "runtime/elem_ic.h"

#include <bit>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <utility>
#include <vector>

#include "runtime/elem_table.h"
#include "runtime/ic_log.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/tls_block.h"

namespace bronze::runtime {

namespace {

// Direct-mapped and per thread. Per thread because a Shape is process-wide but
// an entry's validity is asked against `bronze_proto_epoch`, which lives in the
// per-thread ABI block — one shared table would have two threads answering each
// other's epoch questions. Zero-initialized, which is the empty state: an empty
// entry has a null shape, and `InlineCache::isRealShape` refuses it.
alignas(64) thread_local ElemCacheEntry g_elemCache[kElemCacheEntries];
alignas(64) thread_local ElemSetCacheEntry g_elemSetCache[kElemSetCacheEntries];

static_assert(kElemCacheEntries % 64 == 0 && kElemSetCacheEntries % 64 == 0,
              "elem ident bitmaps require multiples of 64");
constinit thread_local uint64_t g_elemReadIdentBits[kElemCacheEntries / 64]{};
constinit thread_local uint64_t g_elemSetIdentBits[kElemSetCacheEntries / 64]{};

inline void markReadIdent(const ElemCacheEntry* entry) noexcept {
    if (entry->key_ident == 0) return;
    const size_t idx = static_cast<size_t>(entry - g_elemCache);
    g_elemReadIdentBits[idx >> 6] |= (uint64_t{1} << (idx & 63));
}

inline void markSetIdent(const ElemSetCacheEntry* entry) noexcept {
    if (entry->key_ident == 0) return;
    const size_t idx = static_cast<size_t>(entry - g_elemSetCache);
    g_elemSetIdentBits[idx >> 6] |= (uint64_t{1} << (idx & 63));
}

// Everything generated code assumes about the table's shape, asserted beside
// the table rather than beside the constants: a layout fact is only true where
// the type is, and a probe that reads the wrong offset does not fail loudly —
// it simply never hits.
static_assert(sizeof(ElemCacheEntry) == BRONZE_ABI_ELEM_ENTRY_SIZE);
static_assert(offsetof(ElemCacheEntry, ic) == BRONZE_ABI_ELEM_IC_OFFSET);
static_assert(offsetof(ElemCacheEntry, witness) == BRONZE_ABI_ELEM_WITNESS_OFFSET);
static_assert(offsetof(ElemCacheEntry, key) == BRONZE_ABI_ELEM_KEY_OFFSET);
static_assert(offsetof(ElemCacheEntry, kind) == BRONZE_ABI_ELEM_KIND_OFFSET);
static_assert(offsetof(ElemCacheEntry, beside_hits) == BRONZE_ABI_ELEM_BESIDE_HITS_OFFSET);
static_assert(offsetof(ElemCacheEntry, key_ident) == BRONZE_ABI_ELEM_IDENT_OFFSET);
static_assert(kElemCacheEntries == BRONZE_ABI_ELEM_ENTRIES);
static_assert(sizeof(ElemSetCacheEntry) == BRONZE_ABI_ELEM_ENTRY_SIZE);
static_assert(offsetof(ElemSetCacheEntry, ic) == BRONZE_ABI_ELEM_IC_OFFSET);
static_assert(offsetof(ElemSetCacheEntry, witness) == BRONZE_ABI_ELEM_WITNESS_OFFSET);
static_assert(offsetof(ElemSetCacheEntry, key) == BRONZE_ABI_ELEM_KEY_OFFSET);
static_assert(offsetof(ElemSetCacheEntry, kind) == BRONZE_ABI_ELEM_KIND_OFFSET);
static_assert(offsetof(ElemSetCacheEntry, key_ident) == BRONZE_ABI_ELEM_IDENT_OFFSET);
static_assert(kElemSetCacheEntries == BRONZE_ABI_ELEM_SET_ENTRIES);
// The string-key arm reads the key's memoized hash straight off the flags
// word, so the layout and the two masks are ABI now.
static_assert(offsetof(StringHeader, flags) == BRONZE_ABI_STRING_FLAGS_OFFSET);
static_assert(StringHeader::kHasHashFlag == BRONZE_ABI_STRING_HASHED_BIT);
static_assert((0xFFFFFFFFu & ~(StringHeader::kHasHashFlag | StringHeader::kUTF16Flag)) ==
              BRONZE_ABI_STRING_HASH_MASK);
static_assert((kElemCacheEntries & (kElemCacheEntries - 1)) == 0, "bucket masking needs a power of two");
static_assert(64 - std::countr_zero(kElemCacheEntries) == BRONZE_ABI_ELEM_BUCKET_SHIFT);
static_assert(64 - std::countr_zero(kElemSetCacheEntries) == BRONZE_ABI_ELEM_SET_BUCKET_SHIFT);
static_assert(static_cast<uint8_t>(ElemKeyKind::Number) == BRONZE_ABI_ELEM_KIND_NUMBER);
static_assert(static_cast<uint8_t>(ElemKeyKind::String) == BRONZE_ABI_ELEM_KIND_STRING);
static_assert(static_cast<uint8_t>(ElemKeyKind::Boolean) == BRONZE_ABI_ELEM_KIND_BOOL);

// Multiplicative (Fibonacci) hashing of both inputs, the bucket taken from
// the product's HIGH bits. Both inputs need the high bits rather than the low:
// a NUMBER witness is a DOUBLE's bit pattern, and a small integer's double has
// about forty ZERO low bits, so `factorToGL[2884]`, `[2929]` and `[2960]`
// differ only near the top of the word (a low-bits mask put all three in one
// bucket, evicting one another 15,000 times a frame on `many_meshes`); a
// shape pointer has the milder version of the same problem at the other end
// (arena alignment zeros at the bottom). A product's high bits depend on every
// bit at or below them, which covers both. The two products are independent,
// so generated code (il2mir/il_prop_stubs.cpp build_elem_get_stub) computes the bucket in one multiply's
// latency rather than the two dependent finalizer rounds this used to be.
uint32_t bucketOf(const Shape* shape, uint64_t witness, uint32_t entries) noexcept {
    const uint64_t h = reinterpret_cast<uintptr_t>(shape) * BRONZE_ABI_ELEM_HASH_MUL_SHAPE +
                       witness * BRONZE_ABI_ELEM_HASH_MUL_WITNESS;
    return static_cast<uint32_t>(h >> (64 - std::countr_zero(entries)));
}

// The key's witness, or Empty for a kind this table does not speak for.
//
// A SYMBOL is refused because it has no string form and the name path this
// cache short-circuits never sees one; an OBJECT because 7.1.19 ToPropertyKey
// runs its `toString`, which is user code and must happen before anything is
// read; `null` and `undefined` because they are rare enough that an entry
// spent on them is an entry taken from a hot pair.
ElemKeyKind witnessFor(Value key, uint64_t& out) noexcept {
    if (key.isNumber()) {
        out = key.rawBits();
        return ElemKeyKind::Number;
    }
    if (key.isString()) {
        const StringHeader* s = key.asString<StringHeader>();
        if (!s) return ElemKeyKind::Empty;
        // Memoized in the flags word after the first call, so this is a load
        // on every read but the first for a given string object.
        out = s->hash();
        return ElemKeyKind::String;
    }
    if (key.isBool()) {
        out = key.asBool() ? 1u : 0u;
        return ElemKeyKind::Boolean;
    }
    return ElemKeyKind::Empty;
}

// The world elem_table.h's templates run in here: one of the thread's tables.
template <typename E, E* (*Rows)(), uint32_t Entries, void (*Note)(const E*)>
struct TableWorld {
    using Entry = E;
    using Index = uint32_t;
    using Shape = const bronze::Shape*;
    using Value = bronze::Value;
    using Witness = uint64_t;
    using Text = StringHeader*;

    Entry& row(Index i) const noexcept { return Rows()[i]; }
    Index homeOf(Shape shape, uint64_t witness) const noexcept { return bucketOf(shape, witness, Entries); }
    Index beside(Index i) const noexcept { return i ^ 1; }
    bool empty(const Entry& e) const noexcept { return e.kind == ElemKeyKind::Empty; }
    Text noText() const noexcept { return nullptr; }
    bool isText(Text t) const noexcept { return t != nullptr; }
    // No allocation between the reads of the two: neither can have moved.
    bool sameText(Value key, Text t) const noexcept {
        const StringHeader* s = key.asString<StringHeader>();
        return s != nullptr && (s == t || s->equals(*t));
    }
    Text textOf(Value key) const noexcept { return key.asString<StringHeader>(); }
    uint64_t identOf(Value key) const noexcept { return key.rawBits(); }
    uint64_t identOf(Text t) const noexcept { return Value::fromString(t).rawBits(); }
    uint64_t noIdent() const noexcept { return 0; }
    void noteIdent(Index i) const noexcept { Note(&Rows()[i]); }
    // An arena string is immortal already: an entry may name it as it is.
    bool keep(Text live, Text& kept) const {
        if (live == nullptr) return false;
        kept = live->isArena() ? live : elemCacheInternKey(live);
        return kept != nullptr;
    }
    bool dictionaryForm(const Entry& e) const noexcept { return e.ic.cached_depth == BRONZE_ABI_ELEM_CELL_DICT; }
    bool readOften(const Entry& e) const noexcept { return e.beside_hits >= BRONZE_ABI_ELEM_BESIDE_PROMOTE; }
    void forgetReads(Entry& e) const noexcept { e.beside_hits = 0; }
    void clear(Entry& e) const noexcept { e.ic = InlineCache{}; }
};
inline ElemCacheEntry* readRows() noexcept { return g_elemCache; }
inline ElemSetCacheEntry* writeRows() noexcept { return g_elemSetCache; }
using ReadTable = TableWorld<ElemCacheEntry, readRows, kElemCacheEntries, markReadIdent>;
using WriteTable = TableWorld<ElemSetCacheEntry, writeRows, kElemSetCacheEntries, markSetIdent>;

template <typename World>
TableKey<World, ElemKeyKind> tableKey(ElemKeyKind kind, uint64_t witness, Value key) noexcept {
    return {kind, witness, key, kind == ElemKeyKind::String};
}

// What the collector's pass over a table's idents asks: whether one is of a
// string in the range it collects.
template <typename World>
struct SweepWorld : World {
    uintptr_t lo;
    uintptr_t hi;
    bool moves(uint64_t ident) const noexcept {
        const auto target = static_cast<uintptr_t>(ident & BRONZE_ABI_VALUE_PAYLOAD_MASK);
        return target >= lo && target < hi;
    }
};


}  // namespace

namespace {

// hash -> the arena copies made under it. A vector rather than one entry
// because the hash is a filter, not an identity, and two distinct keys sharing
// one must both be reachable. Keys here are ARENA copies: immortal, never
// moved, never scanned — so this map is a plain C++ container and no root
// source knows about it.
thread_local std::unordered_map<uint64_t, std::vector<StringHeader*>> g_elemKeyArena;
thread_local uint32_t g_elemKeyCount = 0;

}  // namespace

StringHeader* elemCacheInternKey(StringHeader* live) {
    if (!live) return nullptr;
    const uint64_t h = live->hash();
    auto found = g_elemKeyArena.find(h);
    if (found != g_elemKeyArena.end()) {
        for (StringHeader* candidate : found->second) {
            if (candidate == live || candidate->equals(*live)) return candidate;
        }
    }
    // The budget, and the one place it is spent. A program that computes a
    // fresh key per iteration reaches it, stops growing the arena, and keeps
    // the uncached read it always had — a slow answer, never a wrong one.
    // Checked before the table is touched: a bucket is made only for a key
    // that is kept, or every fresh key past the budget would still leave an
    // empty bucket behind for the life of the thread.
    if (g_elemKeyCount >= kElemKeyBudget) return nullptr;
    StringHeader* copy = StringHeader::internToArena(rtArena(), live);
    ++g_elemKeyCount;
    g_elemKeyArena[h].push_back(copy);
    return copy;
}

void elemCachePublish() noexcept {
    // Where generated code finds the table, published once per thread from
    // Heap's constructor, the thread's first touch of the runtime. A thread
    // that has not reached that point sees a null base, which is the inline
    // path's first refusal and costs it the helper it already had.
    rtTls()->elem_cache_tbl = reinterpret_cast<uint64_t*>(g_elemCache);
    rtTls()->elem_set_cache_tbl = reinterpret_cast<uint64_t*>(g_elemSetCache);
}

void elemCacheSweepIdent(uintptr_t lo, uintptr_t hi) noexcept {
    // Inside the collection pause, before the mutator resumes: clear every
    // ident naming a MOVABLE string. What survives is 0 or an arena string,
    // and neither can alias an address the next allocation cycle hands out —
    // which is invariant (2) of the inline guard. The payload mask, not a
    // tag check, because the word is either 0 (payload 0, outside any live
    // range) or a string Value this thread latched.
    if (lo == 0 && hi == UINTPTR_MAX) {
        for (ElemCacheEntry& e : g_elemCache) e.key_ident = 0;
        for (ElemSetCacheEntry& e : g_elemSetCache) e.key_ident = 0;
        std::memset(g_elemReadIdentBits, 0, sizeof(g_elemReadIdentBits));
        std::memset(g_elemSetIdentBits, 0, sizeof(g_elemSetIdentBits));
        return;
    }
    // Every row noted, and none after it: an ident that is left names a string
    // that never moves.
    const auto sweepTable = [](auto world, uint64_t* bitmap, size_t words) noexcept {
        for (size_t w = 0; w < words; ++w) {
            for (uint64_t bits = bitmap[w]; bits != 0; bits &= bits - 1) {
                sweepIdent(world, static_cast<uint32_t>(w << 6 | static_cast<unsigned>(std::countr_zero(bits))));
            }
            bitmap[w] = 0;
        }
    };
    sweepTable(SweepWorld<ReadTable>{{}, lo, hi}, g_elemReadIdentBits, kElemCacheEntries / 64);
    sweepTable(SweepWorld<WriteTable>{{}, lo, hi}, g_elemSetIdentBits, kElemSetCacheEntries / 64);
}

ElemProbe elemCacheProbe(Value objVal, Value key) {
    ElemProbe probe;
    // PLAIN receivers only, and that is a scope decision rather than a
    // limitation discovered late: an array, a typed array, a string exotic and
    // a function each answer a computed read from somewhere that is not the
    // ordinary shape walk — an element block, a synthesized index property, a
    // method table, a header field — and every one of those answers would have
    // to be re-derived here to be cached. The whole of the three.js bill this
    // was built for is a plain receiver, so the other kinds keep the path they
    // had and cost nothing to leave alone.
    if (!objVal.isObject()) {
        recordElemIcMiss("receiver_not_object", objVal.rawBits(), key.rawBits());
        return probe;
    }
    HeapObjectHeader* hdr = objVal.asObject<HeapObjectHeader>();
    if (hdr->flags != BRONZE_ABI_OBJ_FLAGS_PLAIN) {
        recordElemIcMiss("receiver_kind_not_plain", objVal.rawBits(), key.rawBits());
        return probe;
    }
    Shape* shape = objVal.asObject<ObjectHeader>()->shape;
    if (!shape) {
        recordElemIcMiss("receiver_no_shape", objVal.rawBits(), key.rawBits());
        return probe;
    }
    // A dictionary object's properties are not in the shape at all, so a slot
    // number cached against one names nothing — unless it is frozen
    // (Shape::readCacheable). The property path refuses the same receivers
    // for the same reason.
    if (!shape->readCacheable()) {
        recordElemIcMiss("receiver_dictionary", objVal.rawBits(), key.rawBits());
        return probe;
    }

    uint64_t witness = 0;
    const ElemKeyKind kind = witnessFor(key, witness);
    if (kind == ElemKeyKind::Empty) {
        recordElemIcMiss("key_kind_uncacheable", objVal.rawBits(), key.rawBits());
        return probe;
    }

    // Two ways: the pair's bucket and the entry beside it (`bucket ^ 1`). Two
    // pairs of one bucket otherwise evict one another on every read, and which
    // pairs share a bucket is decided by where the shapes were allocated:
    // three.js's `geometryAttributes[name]` and `programAttributes[name]`
    // (needsUpdate, two reads a mesh a frame) did in most runs of one binary
    // and in none of the next one's, 0.8M instructions a frame apart.
    probe.witness = witness;
    probe.kind = kind;
    ReadTable table;
    uint32_t at = 0;
    if (!findPair(table, shape, tableKey<ReadTable>(kind, witness, key), at)) {
        // A fill goes to the bucket, the way generated code tests at the site
        // (elemCacheFill keeps what it displaces, where it can).
        ElemCacheEntry& first = g_elemCache[at];
        probe.entry = &first;
        recordElemIcMiss(first.kind == ElemKeyKind::Empty    ? "entry_empty"
                         : first.ic.cached_shape == shape ? "entry_same_shape_other_key"
                                                          : "entry_other_pair_collision",
                         objVal.rawBits(), key.rawBits());
        return probe;
    }
    ElemCacheEntry& e = g_elemCache[at];
    probe.entry = &e;

    // From here the questions are exactly the property path's, asked of its
    // own code so the two cannot answer differently. `describes` refuses an
    // absent entry outright — that is a separate question with a separate
    // answer, so it is asked separately, first.
    if (e.ic.isAbsent()) {
        if (!e.ic.describesAbsent(shape)) {
            recordElemIcMiss(e.ic.cached_shape == shape ? "entry_absent_epoch_stale"
                                                        : "entry_absent_other_shape",
                             objVal.rawBits(), key.rawBits());
            return probe;
        }
        // `undefined`, with no own-slot lookup and no chain walk. The entry's
        // validity is the receiver's shape (every own add transitions it) and
        // `bronze_proto_epoch` (every way a key can appear above it) — the
        // pair chunk 1 proved for the named negative IC, asked here of the
        // same words by the same code.
        probe.hit = true;
        probe.value = Value::fromUndefined();
        return probe;
    }
    if (!e.ic.describes(shape)) {
        recordElemIcMiss(e.ic.cached_shape == shape ? "entry_epoch_stale" : "entry_other_shape",
                         objVal.rawBits(), key.rawBits());
        return probe;
    }
    if (e.ic.isAccessor()) {
        // A getter is a CALL: it can allocate, it can throw, and it needs the
        // receiver rooted. Nothing about that belongs on a path whose contract
        // is "no allocation, no user code", so an accessor site keeps the
        // uncached read and the entry stays as a record that it did.
        recordElemIcMiss("entry_accessor", objVal.rawBits(), key.rawBits());
        return probe;
    }
    if (e.ic.cached_depth == 0) {
        probe.hit = true;
        probe.value = objVal.asObject<ObjectHeader>()->getSlot(e.ic.cached_slot);
        return probe;
    }
    bool crossedDictionary = false;
    ObjectHeader* holder =
        objVal.asObject<ObjectHeader>()->cachedProtoHolder(e.ic.cached_depth, crossedDictionary);
    if (!holder) {
        recordElemIcMiss("proto_walk_refused", objVal.rawBits(), key.rawBits());
        return probe;
    }
    probe.hit = true;
    probe.value = holder->getSlot(e.ic.cached_slot);
    return probe;
}

namespace {

void install(const ElemProbe& probe, StringHeader* liveKey, const InlineCache& filled) {
    ReadTable table;
    const auto key = tableKey<ReadTable>(probe.kind, probe.witness, Value::fromUndefined());
    if (!installPair(table, static_cast<uint32_t>(probe.entry - g_elemCache), key, liveKey, filled)) {
        recordElemIcMiss("key_budget_spent", 0, 0);
    }
}

}  // namespace

void elemCacheFill(const ElemProbe& probe, StringHeader* liveKey, const InlineCacheSite& site) {
    if (!probe.entry || !liveKey) return;
    // Way 0 or nothing. The walk installs move-to-front, so way 0 is what it
    // just decided about THIS receiver — and a stack site handed to one read
    // has no older ways for the scan to have found. Nothing here re-decides
    // cacheability: an entry the walk declined to fill leaves a null shape,
    // and that is the answer copied across.
    const InlineCache& filled = site.ways[0];
    if (!filled.isRealShape()) return;
    // An array-method sentinel cannot appear — the probe admits only plain
    // receivers — but the entry is copied verbatim, so the assertion is worth
    // the branch rather than the trust.
    if (filled.isArrayMethod()) return;
    // A sentinel shape (a proxy's, a namespace's) answers from no slot.
    if (filled.cached_shape->uncacheable) return;
    // The key has to become immortal before an entry can name it, and for an
    // ABSENT key that is the whole risk: a present key is already a shape key
    // somewhere, an absent one need exist nowhere. `elemCacheInternKey`
    // deduplicates and spends a fixed budget, so a stable absent pair costs one
    // copy and a rotating one costs nothing after the budget.
    install(probe, liveKey, filled);
}

void elemCacheFillDict(Value objVal, Value key, uint32_t slot) {
    Shape* shape = objVal.asObject<ObjectHeader>()->shape;
    if (shape->dict == nullptr || shape->readCacheable()) return;
    // A heap string's entry would answer only that string object (the stub's
    // latch), and a key built for the read (`text + ':' + style`) is a fresh
    // one every time: the fill would intern a copy that never hits.
    if (key.isString() && !key.asString<StringHeader>()->isArena()) return;
    ElemProbe probe;
    probe.kind = witnessFor(key, probe.witness);
    if (probe.kind != ElemKeyKind::Number && probe.kind != ElemKeyKind::String) return;
    probe.entry = &g_elemCache[bucketOf(shape, probe.witness, kElemCacheEntries)];
    InlineCache filled;
    filled.cached_shape = shape;
    filled.cached_slot = slot;
    filled.cached_depth = BRONZE_ABI_ELEM_CELL_DICT;
    filled.cached_epoch = shape->dict->generation;
    install(probe, probe.kind == ElemKeyKind::String ? key.asString<StringHeader>() : nullptr, filled);
}


ElemSetCacheEntry* elemSetCacheEntryFor(Value objVal, Value key) {
    // PLAIN receivers only, and for the read table's reason rather than a
    // narrower one: every other kind answers a computed store from somewhere
    // that is not the shape walk — an element block, a typed view's window, a
    // function's statics side object, a Map's property table, a proxy trap —
    // and a slot number cached against one of those names nothing. The
    // three.js and pixi computed stores this was built for are all plain.
    if (!objVal.isObject()) {
        recordElemIcMiss("set_receiver_not_object", objVal.rawBits(), key.rawBits());
        return nullptr;
    }
    HeapObjectHeader* hdr = objVal.asObject<HeapObjectHeader>();
    if (hdr->flags != BRONZE_ABI_OBJ_FLAGS_PLAIN) {
        recordElemIcMiss("set_receiver_kind_not_plain", objVal.rawBits(), key.rawBits());
        return nullptr;
    }
    Shape* shape = objVal.asObject<ObjectHeader>()->shape;
    if (!shape) {
        recordElemIcMiss("set_receiver_no_shape", objVal.rawBits(), key.rawBits());
        return nullptr;
    }
    // A dictionary's properties are not in the shape, so a slot number cached
    // against one names nothing — and it is also where `Object.freeze`,
    // `Object.preventExtensions` and a non-writable `defineProperty` put an
    // object, which is what keeps every refusal `setProp` owes off this path
    // without this table having to know any of them by name.
    if (shape->dict) {
        recordElemIcMiss("set_receiver_dictionary", objVal.rawBits(), key.rawBits());
        return nullptr;
    }

    uint64_t witness = 0;
    const ElemKeyKind kind = witnessFor(key, witness);
    if (kind == ElemKeyKind::Empty) {
        recordElemIcMiss("set_key_kind_uncacheable", objVal.rawBits(), key.rawBits());
        return nullptr;
    }

    WriteTable table;
    uint32_t at = 0;
    if (!pointAtKey(table, shape, tableKey<WriteTable>(kind, witness, key), at)) {
        // A program that computes a fresh key per store spends the shared
        // budget of immortal copies and then stops being cached.
        recordElemIcMiss("set_key_budget_spent", objVal.rawBits(), key.rawBits());
        return nullptr;
    }
    return &g_elemSetCache[at];
}

}  // namespace bronze::runtime
