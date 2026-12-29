#pragma once

#include <cstdint>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/property_key.h"
#include "runtime/string.h"

namespace bronze {

namespace runtime {
void rtBumpGlobalReadEpoch() noexcept;
}

class NonMovingArena;
class Shape;

// One own property of a dictionary-mode object: the three facts a shape node
// carries, in a container something can be removed from the MIDDLE of.
//
// That is the whole reason dictionary mode exists. A shape node's `slot_index`
// is implied by its position in the transition chain, and shapes are immortal
// and shared, so unlinking one would renumber every shape below it for every
// object that ever took that path. An entry vector owned by ONE object
// renumbers nobody.
struct DictEntry {
    // A symbol, an arena string, or a string of the heap's OLD generation
    // (ObjectHeader::dictKeyToStore): never one a collection moves, but not
    // necessarily immortal — an old string lives because this entry names it,
    // through the owning object's full trace (heap_trace.cpp), and dies at the
    // next full collection after the entry is removed. So nothing may keep a
    // dictionary key past the entry without a root of its own: an own-key
    // snapshot is a KeyList (key_list.h), and a frozen dictionary — whose
    // shape caches may hold — moves its keys to the arena when it freezes
    // (integrity.cpp). INVALID on a removed entry: a delete leaves
    // the entry in place as a tombstone so that nothing after it renumbers
    // (the hash index below names entries by position), and a walk over the
    // vector skips it by asking `live()`.
    PropertyKey key;
    uint32_t slot{0};
    bool enumerable{true};
    // The slot holds the getter and `slot + 1` the setter, either of which may
    // be `undefined`.
    bool accessor{false};
    // The other two attributes of 6.2.6.1. A Shape carries them too, and a
    // transition matches on the full attribute tuple — but REDESCRIBING one
    // on a live property is a change a shared shape cannot express for one
    // object of many, so that object diverges into dictionary mode, where the
    // entry is private and can simply be edited. The same escape `delete`
    // takes, and the reason the inline caches need no change: a dictionary's
    // private shape is one no IC entry has ever seen.
    bool writable{true};
    bool configurable{true};
    // Read-only since a freeze and no longer: a hardened object's stands in
    // nobody's way (Dictionary::hardened), one read-only before does.
    bool frozen{false};

    bool live() const noexcept { return key.valid(); }
};

// What SetIntegrityLevel (ECMA-262 7.3.14) last stamped on the own properties a
// Dictionary does NOT list — an array's ELEMENTS, which live in the element
// block, and a function's `prototype`, which lives in a slot of its own.
//
// One level rather than a bit per property, because the block's elements all
// share their attributes: an element given attributes of its own by
// `Object.defineProperty` leaves the block for an entry of this table (an
// array's EXOTIC element, rt_array_exotic.cpp), so `freeze`, `seal` and
// `preventExtensions` are the only operations that reach what the block holds,
// they apply to all of it at once, and they only ever move one way. The three
// states below are therefore the only three such storage ever reaches.
enum class IntegrityLevel : uint8_t {
    Open,    // writable and configurable: an ordinary array's elements
    Sealed,  // non-configurable — `delete a[i]` refuses, a write still lands
    Frozen,  // and non-writable, which also takes `length` / `prototype` writes
};

// The own-property table of one object, hung off that object's own private
// Shape. Both are C++ allocations that live exactly as long as the object (a
// finalizer frees them, dictionary.cpp releaseDictionaryShape). Nothing here is
// a GC root: the keys are reached through the object's full trace, and the
// VALUES stay in the object's ordinary slot storage, where the collector
// already scans them.
//
// Two structures, one table. `entries` is the insertion order, which is what
// enumeration reads; `index_` is an open-addressed hash over it, which is what
// a lookup reads. An object arrives here for one of two reasons — a delete or
// a redefinition the transition tree cannot express, where it is a record with
// a few dozen names, or `Shape::kDictionaryThreshold` own properties, where it
// is a MAP the program keys by id — and the second is the one a linear scan
// cannot serve: a cache of ten thousand entries read once per key would cost
// a hundred million compares to fill.
class Dictionary {
public:
    Dictionary() noexcept : generation(nextGeneration()) {}

    // Names what `find` answers for each key this table holds: a new value,
    // unique on the thread, whenever an entry's key stops naming the slot it
    // named (a removal, a redefinition that moves a property to other
    // storage) and for every new table. An add changes no answer and keeps
    // it. A computed read's cell remembers (shape, key, slot, generation)
    // and reads the slot while the generation it saw is the table's
    // (codegen-brass/elem_cells.h, BRONZE_ABI_DICT_GENERATION_OFFSET). The
    // first member, at offset 0.
    uint64_t generation;

    // Insertion order, which is enumeration order for the string half of
    // own-enumerable order — with the difference only a delete can make
    // visible: a key re-added after a delete is a NEW insertion and goes to the
    // end, because the delete took its old position with it. Removed entries
    // stay as tombstones (`DictEntry::live`) until `compact` drops them; every
    // walk over this vector must skip them.
    std::vector<DictEntry> entries;

    // Slots a delete released. Reused by a later single-slot property so
    // that `o.k = v; delete o.k;` in a loop does not grow the object's slot
    // storage without bound.
    std::vector<uint32_t> freeSlots;

    // One past the highest slot ever handed out — the object's slot storage
    // must cover it.
    uint32_t nextSlot{0};

    // The object's inline slot count (Shape::inline_slots), which decides
    // where a fresh slot goes (allocateSlots).
    uint32_t inlineSlots{BRONZE_ABI_OBJ_INLINE_SLOTS};

    // [[Extensible]] (6.1.7.2). False after `Object.freeze` /
    // `Object.preventExtensions`, and the reason those move an object here:
    // an object with a shape has nowhere to record it, and a bit in the
    // header would have to be somewhere the generated fast path's flags word
    // already is.
    bool extensible{true};

    // The level for the storage `entries` cannot describe. `Open` on a plain
    // object's table always — a plain object has no such storage — and the
    // whole of an array's or a function's answer for the parts of it that are
    // not named properties (integrity.h says why the level is kept HERE).
    IntegrityLevel level{IntegrityLevel::Open};
    // An array's `length` defined non-writable while the array itself stays
    // open (10.4.2.4): what rtArrayLengthWritable asks beside the level.
    // (Also a RegExp's `lastIndex`, held in its header the same way.)
    bool array_length_fixed{false};

    // Frozen by lockdown (runtime/lockdown.h) rather than by a program: one of
    // the intrinsics every realm on the thread shares. Always with `level`
    // Frozen. What it changes is the override mistake and nothing else: an
    // assignment to an object that INHERITS a data property the freeze made read-only (DictEntry::frozen) from
    // a hardened object defines an own property on the receiver, where
    // 10.1.9.2 step 2.a would refuse it — so `C.prototype.toString = f` and
    // `MyError.prototype.name = 'MyError'` keep working once
    // `Object.prototype` and `Error.prototype` are frozen.
    bool hardened{false};
    // The table that was hardened: itself, or the one this is a copy of
    // (ObjectHeader::reshapeDictionary). What realms add to it goes by this.
    const Dictionary* hardened_as{nullptr};
    // [[IsRawJSON]]: this is the layout of what JSON.rawJSON makes
    // (json_revive.cpp), which no other object comes to have.
    bool raw_json{false};

    // A global object's table generated code reads slots of by address
    // (runtime/rt_global_cache.cpp, the inline global-read cells): every add,
    // removal, retirement or integrity change moves the thread's global-read
    // epoch, which those cells hold while it stands.
    bool notifiesGlobalReads{false};
    // Shared immutable-layout frozen or sealed dictionary shape cached on its
    // source transition shape; must reshape before any per-object mutation.
    bool shared{false};
    // Set once any read IC (way or mega_prop, own/chain/absent) names this
    // dictionary shape; mutable dictionaries detach to a fresh shape shell on
    // structural change so stale ICs miss cleanly.
    bool was_read_cached{false};
    uint8_t read_cache_reshapes{0};
    static constexpr uint8_t kMaxReadCacheReshapes = 32;

    const DictEntry* find(PropertyKey name) const noexcept;
    DictEntry* find(PropertyKey name) noexcept;
    // The entry of the string key whose one-byte units are `bytes` (a
    // Number's digits, dict_keyed.cpp), found without a string: `hash` is
    // StringHeader::hashLatin1 of them.
    DictEntry* findLatin1(const char* bytes, uint32_t length, uint32_t hash) noexcept;

    // Appends a property the caller has already found absent, and indexes it.
    // The key must already be in a form an entry may keep
    // (ObjectHeader::dictKeyToStore).
    DictEntry& add(PropertyKey stored, uint32_t slot, bool enumerable, bool accessor,
                   bool writable = true, bool configurable = true);

    // True when an entry was there to remove. The slot goes on the free list
    // only for a data property: an accessor's two slots are adjacent and the
    // free list cannot promise adjacency to the next accessor that asks.
    bool remove(PropertyKey name) noexcept;
    // The same for an entry `find` answered, so a caller that has read its
    // attributes probes the table once.
    void removeEntry(DictEntry* e) noexcept;

    // `width` is 1 for a data property and 2 for an accessor pair. A pair
    // always takes fresh slots, for the adjacency reason above.
    uint32_t allocateSlots(uint32_t width);

    // How many entries are live — `entries.size()` counts tombstones too.
    uint32_t liveCount() const noexcept { return live_; }

    // Rebuilds the index over `entries`, sized for `liveCount()`. `toDictionary`
    // calls it once after filling the vector directly; `add` and `remove` keep
    // the index current themselves.
    void reindex();

    // Releases all vector memory when the owning object is collected by GC.
    void releaseMemory() noexcept;

    // A fresh generation (above), for a key that stops naming its slot.
    void retireAnswers() noexcept {
        generation = nextGeneration();
        if (notifiesGlobalReads) runtime::rtBumpGlobalReadEpoch();
    }

private:
    static uint64_t nextGeneration() noexcept;

public:

private:
    // Drops the tombstones and reindexes. Called from `remove` once the dead
    // outnumber the living, so a delete-heavy map stays bounded at twice its
    // live size and the amortized cost of a delete stays constant.
    void compact();
    void insertIndex(uint32_t entryPos, uint32_t hash) noexcept;

    // Open addressing with Knuth Algorithm R backward-shift deletion (no
    // tombstones in index_), capacity a power of two, each cell the key's hash
    // in the high word and its entry position plus one in the low (0 = empty),
    // so a probe passes a different key without reading its entry. Load is kept
    // under 3/4.
    std::vector<uint64_t> index_;
    uint64_t hashBloom_{0};
    uint32_t maxStringLen_{0};
    uint32_t used_{0};
    uint32_t live_{0};
};

// Shared read-cacheable frozen dictionary shape cached on `old->frozen_shape`.
Shape* rtSharedFrozenShape(NonMovingArena& arena, Shape* old);
// Shared read/write-cacheable sealed dictionary shape cached on `old->sealed_shape`.
Shape* rtSharedSealedShape(NonMovingArena& arena, Shape* old);

}  // namespace bronze
