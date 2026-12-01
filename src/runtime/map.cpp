#include "runtime/map.h"
#include "runtime/map_probe.h"

#include <cmath>
#include <cstring>
#include <new>

#include "abi/bronze_abi.h"
#include "runtime/bigint.h"
#include "runtime/fatal.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/string.h"

namespace bronze {

using map_probe::kIndexEpochMask;
using map_probe::kInvalidIndexBits;
using map_probe::kStableIndexBits;
using map_probe::mix64;

namespace {

constexpr uint32_t kInitialCapacity = 8;

// Buckets per entry slot. Two keeps the load factor at or below 0.5, which is
// what makes linear probing's clustering bounded rather than quadratic.
constexpr uint32_t kBucketsPerSlot = 2;

uint32_t bucketCountFor(uint32_t capacity) noexcept {
    uint32_t n = 8;
    while (n < capacity * kBucketsPerSlot) n *= 2;
    return n;
}


// The hash SameValueZero implies. Two keys that compare equal must hash equal,
// so `-0` is normalized to `+0` and every NaN to the canonical one before the
// bits are read, and a string hashes by its CHARACTERS rather than by its
// address — two string objects with the same characters are one key.
}  // namespace

uint32_t mapHashKey(Value v) noexcept {
    if (v.isNumber()) {
        double d = v.asNumber();
        if (d == 0.0) d = 0.0;                       // -0 and +0 are one key
        if (std::isnan(d)) return mix64(kCanonicalNaNBits);
        return mix64(std::bit_cast<uint64_t>(d));
    }
    if (v.isString()) return mix64(v.asString<StringHeader>()->hash());
    // A BigInt hashes by its LIMBS, for exactly the reason a string hashes by
    // its characters: SameValueZero on two BigInts is a value compare, so two
    // separately allocated 1n are one key and must land in one bucket.
    if (v.isBigInt()) {
        const auto* big = v.asBigInt<runtime::BigIntHeader>();
        uint64_t acc = big->negative;
        for (uint32_t i = 0; i < big->limbCount; ++i) {
            acc = mix64(acc ^ big->limbs()[i]);
        }
        return mix64(acc);
    }
    // An object, a symbol, a boolean or a singleton: identity, which for a
    // heap pointer means its CURRENT address. That is what makes the epoch
    // check in reindex() load-bearing rather than defensive.
    return mix64(v.rawBits());
}

namespace {


// Whether `key` is hashed by an address a collection may change.
bool keyMayMove(const Heap& heap, Value key) noexcept {
    return (key.isObject() || key.isSymbol()) && heap.is_movable(key.asObject());
}

// The map's current address, as a raw tag-0 Value (virtual addresses are
// strictly below 2^47, so top 16 bits are zero and ignored by GC).
Value selfAnchor(const MapHeader* map) noexcept {
    return Value(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(map)));
}

uint32_t* bucketsOf(MapHeader* map) noexcept {
    if (!map->index.isPointer()) return nullptr;
    return map->index.asObject<HeapObjectHeader>()->payload<uint32_t>();
}

uint32_t bucketCountOf(const MapHeader* map) noexcept {
    if (!map->index.isPointer()) return 0;
    const auto* hdr = map->index.asObject<HeapObjectHeader>();
    return static_cast<uint32_t>((hdr->size - sizeof(HeapObjectHeader)) / sizeof(uint32_t));
}

// Rebuilds the bucket table from the entry table. Allocates the block when
// there is none, so the map is reached through the root afterwards.
void reindex(Heap& heap, Rooted<Value>& self) {
    auto* map = self.get().asObject<MapHeader>();
    const uint32_t wanted = bucketCountFor(map->capacity());
    bool allocated = false;
    if (bucketCountOf(map) != wanted) {
        HeapObjectHeader* block = heap.allocate(wanted * sizeof(uint32_t), Tag::RawBytes);
        map = self.get().asObject<MapHeader>();  // the allocation may have moved it
        map->index = Value::fromObject(block);
        allocated = true;
    }
    uint32_t* buckets = bucketsOf(map);
    const uint32_t mask = wanted - 1;
    if (!allocated) std::memset(buckets, 0, wanted * sizeof(uint32_t));

    const uint32_t used = map->used();
    if (used == 0) {
        map->liveCount = Value::fromDouble(0.0);
        map->indexEpoch = Value(kStableIndexBits);
        map->indexAnchor = selfAnchor(map);
        return;
    }
    const Value* entries = static_cast<const MapHeader*>(map)->entryData();
    bool movable = false;
    uint32_t live = 0;
    for (uint32_t slot = 0; slot < used; ++slot) {
        const Value key = entries[slot * 2];
        if (key.isHole()) continue;
        ++live;
        movable = movable || keyMayMove(heap, key);
        uint32_t b = mapHashKey(key) & mask;
        while (buckets[b] != 0) b = (b + 1) & mask;
        buckets[b] = slot + 1;
    }
    // A weak table's collector turns the pair of a dead key into a tombstone
    // without touching the count, so the count is re-derived whenever the
    // entries are walked anyway.
    map->liveCount = Value::fromDouble(static_cast<double>(live));
    map->indexEpoch = Value(movable ? (heap.relocation_epoch() & kIndexEpochMask) : kStableIndexBits);
    map->indexAnchor = selfAnchor(map);
}

// The epoch half of the index's validity test (the anchor is the other).
bool epochCurrent(const Heap& heap, const MapHeader* map) noexcept {
    const uint64_t epoch = map->indexEpoch.rawBits();
    return epoch == kStableIndexBits || epoch == (heap.relocation_epoch() & kIndexEpochMask);
}

// The index is valid only while no hashed key has moved, for the reason
// hashKey's last branch gives. Two independent tests: the epoch is advanced by
// every collection that moves an object (or is the stable marker while every
// address-hashed key is old, and so never moves), and the anchor is this map's
// own address, which catches a map copied or moved with its index.
// Returns true if the index was rebuilt, false if it was already current.
bool ensureIndex(Heap& heap, Rooted<Value>& self) {
    auto* map = self.get().asObject<MapHeader>();
    if (map->index.isPointer() && epochCurrent(heap, map) &&
        map->indexAnchor.rawBits() == reinterpret_cast<uintptr_t>(map)) {
        return false;
    }
    reindex(heap, self);
    return true;
}

// Grow (or, when tombstones are what filled the table, compact in place). The
// entry block is rebuilt live-entries-first, so a delete-heavy map does not
// grow without bound — and the surviving entries keep their relative order,
// which is the whole contract of the table.
void growEntries(Heap& heap, Rooted<Value>& self) {
    auto* map = self.get().asObject<MapHeader>();
    // Counted rather than read from `liveCount`: a weak table's collector
    // tombstones the pairs of dead keys without decrementing it, and sizing
    // from that count would double the table at every growth however few of
    // its keys are still alive.
    uint32_t live = 0;
    const uint32_t oldUsed = map->used();
    if (const Value* countSrc = static_cast<const MapHeader*>(map)->entryData()) {
        for (uint32_t slot = 0; slot < oldUsed; ++slot) {
            if (!countSrc[slot * 2].isHole()) ++live;
        }
    }
    // Sized from the LIVE count, not the old capacity, so a table whose used
    // slots are mostly tombstones compacts instead of growing — which is what
    // makes `m.set(k, v); m.delete(k);` in a loop bounded. The factor of two
    // leaves room for at least `live` more inserts before the next rebuild,
    // which is what keeps the amortized cost of an insert constant.
    uint32_t newCap = kInitialCapacity;
    while (newCap < (live + 1) * 2) newCap *= 2;

    // A WeakMap's or WeakSet's table holds its pairs as ephemerons: a value
    // lives only as long as its key does otherwise, and a pair whose key dies
    // becomes a tombstone (GcLayout::Ephemerons).
    const bool weak = runtime::rtIsWeakMapObject(self.get()) || runtime::rtIsWeakSetObject(self.get());
    HeapObjectHeader* block = heap.allocate(newCap * 2 * sizeof(Value), Tag::Object,
                                            weak ? GcLayout::Ephemerons : GcLayout::Cell);
    // See setCapacity in array.cpp: a Value run must not read as a plain
    // object, out of which the collector reads a shape.
    block->flags = HeapKind::ValueBlock;
    Value* rawDst = block->payload<Value>();
    const Value undef = Value::fromUndefined();
    for (uint32_t i = 0; i < newCap * 2; ++i) rawDst[i] = undef;

    map = self.get().asObject<MapHeader>();  // the allocation may have moved it
    const Value* src = static_cast<const MapHeader*>(map)->entryData();
    uint32_t at = 0;
    if (heap.is_movable(block)) {
        for (uint32_t slot = 0, used = map->used(); slot < used; ++slot) {
            const Value k = src[slot * 2];
            if (k.isHole()) continue;
            rawDst[at * 2] = k;
            rawDst[at * 2 + 1] = src[slot * 2 + 1];
            ++at;
        }
    } else {
        HeapValue* dst = block->payload<HeapValue>();
        for (uint32_t slot = 0, used = map->used(); slot < used; ++slot) {
            const Value k = src[slot * 2];
            if (k.isHole()) continue;
            dst[at * 2] = k;
            dst[at * 2 + 1] = src[slot * 2 + 1];
            ++at;
        }
    }
    map->entries = Value::fromObject(block);
    map->usedCount = Value::fromDouble(static_cast<double>(at));
    map->liveCount = Value::fromDouble(static_cast<double>(at));
    reindex(heap, self);
}

}  // namespace

bool sameValueZero(Value a, Value b) noexcept {
    if (a.isNumber() && b.isNumber()) {
        const double x = a.asNumber();
        const double y = b.asNumber();
        if (std::isnan(x) && std::isnan(y)) return true;
        return x == y;  // +0 == -0, which SameValueZero wants and SameValue does not
    }
    if (a.isString() && b.isString()) {
        return a.asString<StringHeader>()->equals(*b.asString<StringHeader>());
    }
    // 7.2.10 delegates to 7.2.15 for two BigInts, which is BigInt::equal — a
    // value compare. A BigInt against a NUMBER stays unequal (they are
    // different types), which is what makes `new Set([1n, 1]).size` be 2.
    if (a.isBigInt() && b.isBigInt()) {
        return runtime::rtCompareBigInts(a, b) == 0;
    }
    return a.rawBits() == b.rawBits();
}

bool sameValue(Value a, Value b) noexcept {
    if (a.isNumber() && b.isNumber()) {
        const double x = a.asNumber();
        const double y = b.asNumber();
        if (std::isnan(x) && std::isnan(y)) return true;
        // The one line that is not SameValueZero's: 7.2.11 step 1.b.i tells the
        // zeroes apart, and they compare equal as doubles, so the SIGN is what
        // has to be asked. Not a raw-bit compare of the pair — a NaN has many
        // encodings and the clause above has already said they are one value.
        if (x == 0.0 && y == 0.0) return std::signbit(x) == std::signbit(y);
        return x == y;
    }
    // 7.2.11 step 2 hands every other pair to SameValueNonNumber, which is
    // SameValueZero's non-numeric half exactly: a string by contents, a BigInt
    // by value, everything else by identity.
    return sameValueZero(a, b);
}

uint32_t MapHeader::capacity() const noexcept {
    if (!entries.isPointer()) return 0;
    const auto* hdr = entries.asObject<HeapObjectHeader>();
    return static_cast<uint32_t>((hdr->size - sizeof(HeapObjectHeader)) / (sizeof(Value) * 2));
}

static_assert(sizeof(MapHeader) == BRONZE_ABI_PLAIN_OBJECT_BYTES + CollectionSlot::kCount * sizeof(Value),
              "MapHeader layout mismatch");

MapHeader* MapHeader::create(Heap& heap, NonMovingArena& arena, Shape* shape, Value brand) {
    if (shape != nullptr && shape->inline_slots == ObjectHeader::kInlineSlots) {
        if (HeapObjectHeader* raw = heap.tryAllocate(
                sizeof(MapHeader) - sizeof(HeapObjectHeader), Tag::Object, GcLayout::Cell)) {
            raw->flags = HeapKind::Plain;
            auto* map = reinterpret_cast<MapHeader*>(raw);
            map->object.shape = shape;
            new (&map->object.overflow) HeapValue(Value::fromUndefined());
            for (uint32_t i = 0; i < ObjectHeader::kInlineSlots; ++i) {
                new (&map->inlineSlots[i]) HeapValue(Value::fromUndefined());
            }
            new (&map->brand) HeapValue(brand);
            new (&map->entries) HeapValue(Value::fromUndefined());
            new (&map->index) HeapValue(Value::fromUndefined());
            new (&map->liveCount) HeapValue(Value::fromDouble(0.0));
            new (&map->usedCount) HeapValue(Value::fromDouble(0.0));
            new (&map->indexEpoch) HeapValue(Value(kInvalidIndexBits));
            new (&map->indexAnchor) HeapValue(Value(kInvalidIndexBits));
            return map;
        }
    }
    // An ordinary object with the table's fields as internal slots — the one
    // allocation that gives the object a shape (so a [[Prototype]]) AND the
    // slots the property path can never address (object.h says why they sit
    // past the inline ones). `createWithInternalSlots` leaves every slot
    // `undefined`, so what follows is the table's own initial state.
    ObjectHeader* obj =
        ObjectHeader::createWithInternalSlots(heap, arena, shape, CollectionSlot::kCount);
    obj->header.flags = HeapKind::Plain;
    auto* map = reinterpret_cast<MapHeader*>(obj);
    map->brand = brand;
    map->entries = Value::fromUndefined();
    map->index = Value::fromUndefined();
    map->liveCount = Value::fromDouble(0.0);
    map->usedCount = Value::fromDouble(0.0);
    map->indexEpoch = Value(kInvalidIndexBits);
    map->indexAnchor = Value(kInvalidIndexBits);
    return map;
}

bool MapHeader::findFast(const Heap& heap, MapHeader* map, Value key, uint32_t& slot) noexcept {
    return map_probe::probe<false>(heap, map, key, slot);
}

bool MapHeader::findFastIdentity(const Heap& heap, MapHeader* map, Value key, uint32_t& slot) noexcept {
    return map_probe::probe<true>(heap, map, key, slot);
}

uint32_t MapHeader::find(Heap& heap, Rooted<Value>& self, Rooted<Value>& key) {
    if (self.get().asObject<MapHeader>()->liveSize() == 0) return UINT32_MAX;
    ensureIndex(heap, self);
    auto* map = self.get().asObject<MapHeader>();
    const uint32_t count = bucketCountOf(map);
    if (count == 0) return UINT32_MAX;
    const uint32_t mask = count - 1;
    const uint32_t* buckets = bucketsOf(map);
    uint32_t b = mapHashKey(key.get()) & mask;
    // Terminates because the table is never more than half full — tombstoned
    // buckets included, since a slot is handed out once — and every probe
    // either finds an empty bucket or moves on.
    while (buckets[b] != 0) {
        const uint32_t slot = buckets[b] - 1;
        if (map->liveAt(slot) && sameValueZero(map->keyAt(slot), key.get())) return slot;
        b = (b + 1) & mask;
    }
    return UINT32_MAX;
}

void MapHeader::setAfterFastMiss(Heap& heap, Rooted<Value>& self, Rooted<Value>& key, Rooted<Value>& val) {
    auto* map = self.get().asObject<MapHeader>();
    if (!map->entries.isPointer()) {
        const bool weak = runtime::rtIsWeakMapObject(self.get()) || runtime::rtIsWeakSetObject(self.get());
        HeapObjectHeader* entriesBlk = heap.allocate(kInitialCapacity * 2 * sizeof(Value), Tag::Object,
                                                     weak ? GcLayout::Ephemerons : GcLayout::Cell);
        entriesBlk->flags = HeapKind::ValueBlock;
        Value* rawDst = entriesBlk->payload<Value>();
        const Value undef = Value::fromUndefined();
        for (uint32_t i = 2; i < kInitialCapacity * 2; ++i) rawDst[i] = undef;
        Value normKey = key.get().rawBits() == 0x8000000000000000ULL ? Value::fromDouble(0.0) : key.get();
        if (heap.is_movable(entriesBlk)) {
            rawDst[0] = normKey;
            rawDst[1] = val.get();
        } else {
            rawDst[0] = undef;
            rawDst[1] = undef;
            HeapValue* hv = entriesBlk->payload<HeapValue>();
            hv[0] = normKey;
            hv[1] = val.get();
        }
        self.get().asObject<MapHeader>()->entries = Value::fromObject(entriesBlk);
        const uint32_t capBuckets = bucketCountFor(kInitialCapacity);
        HeapObjectHeader* idxBlk = heap.allocate(capBuckets * sizeof(uint32_t), Tag::RawBytes);
        map = self.get().asObject<MapHeader>();
        map->index = Value::fromObject(idxBlk);
        map->usedCount = Value::fromDouble(1.0);
        map->liveCount = Value::fromDouble(1.0);
        normKey = key.get().rawBits() == 0x8000000000000000ULL ? Value::fromDouble(0.0) : key.get();
        map->indexEpoch = Value(
            keyMayMove(heap, normKey) ? (heap.relocation_epoch() & kIndexEpochMask) : kStableIndexBits);
        map->indexAnchor = selfAnchor(map);
        idxBlk->payload<uint32_t>()[mapHashKey(normKey) & (capBuckets - 1)] = 1;
        return;
    }
    if (ensureIndex(heap, self)) {
        map = self.get().asObject<MapHeader>();
        // Retry via setFast now that a previously stale/missing index was
        // rebuilt; covers both existing keys and free capacity without a
        // duplicate probe when the index was already current.
        const Value k2 = key.get().rawBits() == 0x8000000000000000ULL ? Value::fromDouble(0.0) : key.get();
        if (map_probe::setFast<false>(heap, map, k2, val.get())) return;
    }
    growEntries(heap, self);
    map = self.get().asObject<MapHeader>();

    const Value normKey = key.get().rawBits() == 0x8000000000000000ULL ? Value::fromDouble(0.0) : key.get();
    const uint32_t slot = map->used();
    map->entryData()[slot * 2] = normKey;
    map->entryData()[slot * 2 + 1] = val.get();
    map->usedCount = Value::fromDouble(static_cast<double>(slot + 1));
    map->liveCount = Value::fromDouble(static_cast<double>(map->liveSize() + 1));
    if (map->indexEpoch.rawBits() == kStableIndexBits && keyMayMove(heap, normKey)) {
        map->indexEpoch = Value(heap.relocation_epoch() & kIndexEpochMask);
    }

    uint32_t* buckets = bucketsOf(map);
    const uint32_t mask = bucketCountOf(map) - 1;
    uint32_t b = mapHashKey(normKey) & mask;
    while (buckets[b] != 0) b = (b + 1) & mask;
    buckets[b] = slot + 1;
}

void MapHeader::set(Heap& heap, Rooted<Value>& self, Rooted<Value>& key, Rooted<Value>& val) {
    const Value k = key.get().rawBits() == 0x8000000000000000ULL ? Value::fromDouble(0.0) : key.get();
    if (map_probe::setFast<false>(heap, self.get().asObject<MapHeader>(), k, val.get())) {
        return;
    }
    setAfterFastMiss(heap, self, key, val);
}

bool MapHeader::remove(Heap& heap, Rooted<Value>& self, Rooted<Value>& key) {
    const uint32_t slot = find(heap, self, key);
    if (slot == UINT32_MAX) return false;
    auto* map = self.get().asObject<MapHeader>();
    // The Hole marks the tombstone AND drops both references, so a deleted
    // key stops being kept alive by a map that no longer contains it.
    map->entryData()[slot * 2] = Value::fromHole();
    map->entryData()[slot * 2 + 1] = Value::fromUndefined();
    map->liveCount = Value::fromDouble(static_cast<double>(map->liveSize() - 1));
    // The bucket is LEFT pointing at the tombstone, which `find` probes past.
    // Repairing a linear-probe chain in place is the part of open addressing
    // that is easy to get subtly wrong, and the alternative — invalidating the
    // index — would make a delete-then-lookup loop rebuild the whole table
    // every iteration. The slots are reclaimed by the next compaction.
    return true;
}

void MapHeader::clear(Rooted<Value>& self) {
    auto* map = self.get().asObject<MapHeader>();
    HeapValue* data = map->entryData();
    for (uint32_t i = 0, used = map->used(); i < used; ++i) {
        data[i * 2] = Value::fromHole();
        data[i * 2 + 1] = Value::fromUndefined();
    }
    map->liveCount = Value::fromDouble(0.0);
    map->usedCount = Value::fromDouble(0.0);
    map->indexEpoch = Value(kInvalidIndexBits);
    map->indexAnchor = Value(kInvalidIndexBits);
}

}  // namespace bronze
