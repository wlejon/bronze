#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>

#include "abi/bronze_abi.h"
#include "runtime/tls_block.h"
#include "runtime/fatal.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/profile.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze {

// Why an ordinary [[Set]] answered false (ECMA-262 10.1.9.2). Every one of
// them is a silent no-op in sloppy code and a TypeError in strict code, and
// they are the ONLY three ways an assignment can fail without throwing on its
// own — so this enum is also the list of what `strict` changes about a write.
enum class SetRefusal {
    None,
    NoSetter,       // an accessor property with no `set` half (step 5.c)
    NotWritable,    // a non-writable data property (step 3 -> 10.1.6.3)
    NotExtensible,  // a new property on a non-extensible receiver (10.1.6.3 2.b)
    TrapRefused,    // a proxy on the chain answered false from its [[Set]] (10.5.9)
};

// The number of property ADDS that have happened anywhere in the program. A
// depth > 0 inline-cache entry records it and re-checks it, because the
// receiver's shape — the only thing the entry compares — cannot see a property
// appear on an object BETWEEN the receiver and the holder, and such a property
// shadows what the entry points at.
//
// Counting every add rather than only the ones that land on a prototype is
// deliberate and measured: identifying a prototype needs a per-object bit, and
// the imprecise counter costs nothing on the workloads bronze has. It only ever
// causes a MISS, never a wrong answer.
uint64_t protoMutationEpoch() noexcept;
void bumpProtoMutationEpoch() noexcept;

// A key may have left an object a running `for-in` snapshotted: moves the
// thread's for_in_epoch (bronze_abi_tls.h), so every loop already running asks
// for each key it has yet to visit (rt_enumerate.cpp). Called where a
// dictionary entry is removed, which every named delete comes to, and by
// bumpProtoMutationEpoch, which every prototype swap and every delete from a
// prototype moves.
void noteForInKeyRemoved() noexcept;

// THE ARRAY INDEX HAZARD (bronze_abi_tls.h, array_index_hazard): set, for good,
// the first time any object that is or becomes a prototype could answer an
// array index — an index-like key added to a marked prototype, an object
// holding one marked, or a link that is no ordinary object (a proxy, an array,
// a typed array, a function, a String wrapper) put on a chain. Until then no
// chain anywhere holds an index, so generated code may read a hole as
// `undefined` and write a hole or an append without asking the chain; after,
// those (and only those) go to the runtime, which asks precisely
// (rt_array_holes.cpp). Sticky because it is eager: clearing it would need the
// whole-program scan the epoch latch does lazily, and a program that put an
// index on a prototype pays only on its holes and appends.
void tripArrayIndexHazard(const char* why) noexcept;
void tripBareArrayIndexHazard(const char* why) noexcept;
// Whether `key` is a string a holder could answer an array index for: one
// that reads as a non-negative integer (the test is broader than an array
// index, which only makes the hazard trip more often, never less).
bool keyCouldBeArrayIndex(PropertyKey key) noexcept;
// The trip for an add of `key` to an object whose shape is `shape`: owed only
// when that object is a prototype.
// The trip for an object about to be marked as a prototype: a typed array or
// a String wrapper (which answer indices from their data), or one already
// holding an index-like own key. Allocates nothing on the GC heap.
namespace runtime {
void rtNoteSymbolKeyAdded(PropertyKey key) noexcept;
}  // namespace runtime

void noteObjectBecomingPrototype(const struct ObjectHeader* obj) noexcept;
inline void noteKeyAddedToPrototype(bool usedAsPrototype, PropertyKey key) noexcept {
    if (key.isSymbol()) runtime::rtNoteSymbolKeyAdded(key);
    if (usedAsPrototype && keyCouldBeArrayIndex(key)) tripArrayIndexHazard("index key added to a prototype");
}

struct InlineCache;
// Every write to an entry that is a site's way 0 tells that module's packed
// copy (bronze_abi_layout.h, "the HOT array", ic_hot.cpp): the entry's shape
// and slot words, which is what generated code's way-0 guards read. Any other
// entry (a later way, an element cache's, one in a table no module
// registered) is left alone after one range lookup.
void rtIcHotNoteWrite(const InlineCache* entry) noexcept;

// A monomorphic property cache: four plain words, none of which the collector
// has to touch. `cached_depth` is how many prototype links to follow from the
// receiver before reading `cached_slot` — 0 for an own property, so this one
// form covers own hits and proto hits alike. The holder is derived from the
// (non-moving) shape chain rather than cached, which is what keeps the entry
// GC-free.
//
// An entry ALWAYS describes a data property in a shape-indexed slot, because
// that is the only thing its consumers can do with one — generated code inlines
// a load and cannot call a getter, and a dictionary's slots are not
// shape-indexed. Accessors and dictionary receivers are therefore never written
// here. A cached proto hit must re-check the holder, because a delete reuses
// freed slots for unrelated names.
struct InlineCache {
    Shape* cached_shape{nullptr};
    uint32_t cached_slot{0};
    uint32_t cached_depth{0};
    // The epoch this entry was filled at. Consulted only when
    // `cached_depth > 0`; at depth 0 the receiver's own shape already
    // changes whenever an own property is added to it, and an
    // array-method sentinel entry leaves it 0 and never reads it (the
    // method table is immutable: `Array.prototype` is frozen,
    // lockdown.h).
    uint64_t cached_epoch{0};

    bool isArrayMethod() const noexcept {
        return reinterpret_cast<uintptr_t>(cached_shape) == BRONZE_ABI_IC_SHAPE_ARRAY_METHOD;
    }

    bool isRealShape() const noexcept {
        return cached_shape != nullptr && !isArrayMethod();
    }

    bool isAccessor() const noexcept {
        return (cached_depth & BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG) != 0;
    }

    // The NEGATIVE answer: the key is on neither the receiver nor any link of
    // its prototype chain. `cached_slot` names nothing, and every consumer has
    // to ask this BEFORE it reads the slot or walks to a depth, which is why
    // `describes` below refuses an absent entry outright rather than letting
    // one reach a walk with 0x40000000 links to take.
    bool isAbsent() const noexcept {
        return (cached_depth & BRONZE_ABI_IC_DEPTH_ABSENT_FLAG) != 0;
    }

    uint32_t realDepth() const noexcept {
        return cached_depth & ~(BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG |
                                BRONZE_ABI_IC_DEPTH_ABSENT_FLAG |
                                BRONZE_ABI_IC_DEPTH_DOUBLE_FLAG |
                                BRONZE_ABI_IC_DEPTH_OBJECT_FLAG);
    }

    // Does this entry name a slot the shape calls an f64 (slot_repr.h)? Only a
    // SET-site entry ever says yes, and what it means to the two consumers is
    // the same sentence read twice: generated code's store arm must test the
    // value for Number before it takes the entry, and the runtime's store path
    // routes through `ObjectHeader::setSlot` in every case anyway, so it may
    // ignore the flag entirely.
    bool isDoubleSlot() const noexcept {
        return (cached_depth & BRONZE_ABI_IC_DEPTH_DOUBLE_FLAG) != 0;
    }
    // The same for a slot the shape says holds a plain object (slot_repr.h,
    // the OBJECT representation): a store arm tests the value for a plain
    // object before it takes the entry.
    bool isObjectSlot() const noexcept {
        return (cached_depth & BRONZE_ABI_IC_DEPTH_OBJECT_FLAG) != 0;
    }

    // Is this entry still about the chain it was filled against? Both runtime
    // hit paths — `bronze_prop_get`'s and `ObjectHeader::getProp`'s — ask here
    // rather than restating the condition, because the last time this question
    // had two copies they answered differently. It deliberately does NOT cover
    // whether the walk to the holder is safe to take; `cachedProtoHolder` owns
    // that, and a caller needs both.
    bool describes(const Shape* receiverShape) const noexcept {
        return isRealShape() && !isAbsent() && !isStatics() && cached_shape == receiverShape &&
               (realDepth() == 0 || cached_epoch == protoMutationEpoch());
    }

    // A function receiver's chain entry (BRONZE_ABI_IC_DEPTH_STATICS_FLAG):
    // a static inherited through `extends`, `staticsDepth()` links up the
    // function's statics chain (its shape's root names the base constructor;
    // fn.h). realDepth() keeps the flag, so to every consumer that does not
    // ask this the depth is one no chain has.
    bool isStatics() const noexcept {
        return (cached_depth & BRONZE_ABI_IC_DEPTH_STATICS_FLAG) != 0;
    }
    uint32_t staticsDepth() const noexcept {
        return realDepth() & ~BRONZE_ABI_IC_DEPTH_STATICS_FLAG;
    }

    // What a FUNCTION receiver at `fnShape` may take from this entry
    // (rtFunctionCachedMember): an own data property or accessor, which a
    // shape describes for any object it is the shape of, or a statics chain
    // entry while the epoch holds. Never an absent entry or a plain object's
    // chain entry: a function's chain is not a plain object's.
    bool describesForFunction(const Shape* fnShape) const noexcept {
        if (!isRealShape() || isAbsent() || cached_shape != fnShape) return false;
        if (realDepth() == 0) return true;
        return isStatics() && cached_epoch == protoMutationEpoch();
    }

    // The same question for the negative answer. Its validity is the depth > 0
    // entry's, and for the same two reasons: the receiver's shape covers every
    // own add, and the epoch covers every way the key could have appeared on
    // the chain. It is a SEPARATE question from `describes` because the two
    // answers are different — a value from a slot, or `undefined` with no walk
    // — and a caller that confused them would read slot 0 of the receiver.
    bool describesAbsent(const Shape* receiverShape) const noexcept {
        return isRealShape() && isAbsent() && cached_shape == receiverShape &&
               cached_epoch == protoMutationEpoch();
    }

    // The same question for a WRITE, which additionally requires depth 0: the
    // slot is written on the RECEIVER, so an entry naming an ancestor's slot
    // would put the value in an unrelated own property. Set sites and get
    // sites never share a table entry, so no entry a write path sees has ever
    // been filled at depth > 0 — this asks anyway, because that is a fact
    // about the compiler's site numbering and this is the runtime.
    bool describesOwn(const Shape* receiverShape) const noexcept {
        return isRealShape() && !isAccessor() && !isAbsent() && realDepth() == 0 &&
               cached_shape == receiverShape;
    }

    void fill(Shape* receiverShape, uint32_t slot, uint32_t depth) noexcept {
        assign(receiverShape, slot, depth, protoMutationEpoch());
    }

    // Same fill for a scratch `InlineCache` not residing in any module's IC
    // table (e.g. stack-local carriers into `elemCacheFill` or `mega_prop`),
    // avoiding the hot-row table notification call.
    void fillLocal(Shape* receiverShape, uint32_t slot, uint32_t depth) noexcept {
        cached_shape = receiverShape;
        cached_slot = slot;
        cached_depth = depth;
        cached_epoch = protoMutationEpoch();
    }

    // The same fill for a SET site, which additionally says what the slot's
    // representation asks of a store (Shape::setEntryFlags): the f64 flag or
    // the object flag. Separate from `fill`, and the flags read off the shape
    // here rather than passed in, so no set-site entry can name a claimed slot
    // without saying so.
    void fillForSet(Shape* receiverShape, uint32_t slot) noexcept {
        assign(receiverShape, slot, receiverShape->setEntryFlags(slot), protoMutationEpoch());
    }

    // A SET site's fill by a store to a property the receiver already had.
    // The way is the same as `fillForSet`'s but for its epoch, which no epoch
    // ever equals: the transition hit (object.cpp, il_ic_lowering.cpp), the
    // only reader of a write way's epoch, then refuses the way and the add
    // that follows refills it, and a harvest (ic_harvest.cpp) can say the
    // site stored to the key rather than added it.
    static constexpr uint64_t kStoreFilledEpoch = ~uint64_t{0};
    void fillForStore(Shape* receiverShape, uint32_t slot) noexcept {
        assign(receiverShape, slot, receiverShape->setEntryFlags(slot), kStoreFilledEpoch);
    }
    bool isStoreFilled() const noexcept {
        return isRealShape() && !isAccessor() && !isAbsent() && realDepth() == 0 && cached_epoch == kStoreFilledEpoch;
    }

    void fillAccessor(Shape* receiverShape, uint32_t slot, uint32_t depth) noexcept {
        assign(receiverShape, slot, depth | BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG, protoMutationEpoch());
    }

    void fillAbsent(Shape* receiverShape) noexcept {
        assign(receiverShape, 0, BRONZE_ABI_IC_DEPTH_ABSENT_FLAG, protoMutationEpoch());
    }

    void fillArrayMethod(uint32_t methodId) noexcept {
        assign(reinterpret_cast<Shape*>(BRONZE_ABI_IC_SHAPE_ARRAY_METHOD), methodId, 0, 0);
    }

private:
    // Every fill of a table entry: the four words, and the packed way-0 row
    // told only when one of the two words it copies changed. A slow path that
    // runs on every call of a site (a store that grows the object, a setter)
    // refills the entry it hit with what it already held, and that refill
    // costs four compares.
    void assign(Shape* receiverShape, uint32_t slot, uint32_t depth, uint64_t epoch) noexcept {
        const bool rowSame = cached_shape == receiverShape && cached_slot == slot && cached_depth == depth;
        cached_shape = receiverShape;
        cached_slot = slot;
        cached_depth = depth;
        cached_epoch = epoch;
        if (!rowSame) rtIcHotNoteWrite(this);
    }
};

// One property site's cache: BRONZE_ABI_IC_WAYS entries, way 0 first.
//
// A site rather than an entry is the table's stride because three.js asks the
// same question of several shapes at one source position — `object.isMesh` in
// `WebGLRenderer.projectObject` sees an Object3D, a Mesh, a Scene and two
// lights on one pass over a tree — and a single-entry cache filled by the last
// of them misses for every other one, forever.
//
// The layout is an ARRAY OF ENTRIES rather than parallel columns so that way
// 0's three words share one cache line: the overwhelming majority of sites are
// monomorphic, and their hit must stay exactly the load it was before the
// other three ways existed.
struct InlineCacheSite {
    InlineCache ways[BRONZE_ABI_IC_WAYS];

    // The entry describing `receiverShape`, or null.
    InlineCache* find(const Shape* receiverShape) noexcept {
        for (uint32_t i = 0; i < BRONZE_ABI_IC_WAYS; ++i) {
            if (ways[i].isRealShape() && ways[i].cached_shape == receiverShape) return &ways[i];
        }
        return nullptr;
    }

    // Where the next entry for `receiverShape` goes, with the old entries
    // shifted down to make room at way 0 — MOVE TO FRONT, so the shape that
    // just missed is the first one generated code compares next time and the
    // least recently installed falls off the end.
    //
    // Two things it will not disturb. An entry ALREADY describing this shape
    // is rewritten in place (a refill after an epoch bump must not evict three
    // healthy entries to say the same thing about a fourth). And an array-
    // method sentinel at way 0 stays at way 0: generated code's array arm
    // looks there and nowhere else, so shifting it away would silently retire
    // a cache that is still correct. Sites mixing an array receiver with a
    // plain one are rare; sites where the shift would have cost one is rarer
    // still, and the alternative is an arm that reads four ways on every
    // `arr.push`.
    //
    // Null for a SENTINEL shape (Shape::uncacheable): a proxy's or a
    // namespace's shape word must match no entry, so none is ever made for
    // it. Every install below refuses the same way.
    InlineCache* slotForInstall(const Shape* receiverShape) noexcept {
        if (receiverShape == nullptr || receiverShape->uncacheable) return nullptr;
        constexpr uint32_t ways_n = BRONZE_ABI_IC_WAYS;
        for (uint32_t i = 0; i < ways_n; ++i) {
            if (ways[i].isRealShape() && ways[i].cached_shape == receiverShape) return &ways[i];
        }
        const uint32_t first = ways[0].isArrayMethod() ? 1u : 0u;
        if (first >= ways_n) return nullptr;
        for (uint32_t i = ways_n - 1; i > first; --i) ways[i] = ways[i - 1];
        return &ways[first];
    }

    // The entry describing `receiverShape` among a write site's ways, or null.
    InlineCache* findForSet(const Shape* receiverShape) noexcept {
        for (uint32_t i = 0; i < BRONZE_ABI_IC_SET_WAYS; ++i) {
            if (ways[i].isRealShape() && ways[i].cached_shape == receiverShape) return &ways[i];
        }
        return nullptr;
    }

    // Where an overwrite or accessor entry for `receiverShape` goes on a write
    // site (ways 0..BRONZE_ABI_IC_SET_WAYS-1, leaving way 3's shape word zero
    // and word 11's mega counter intact). Empty ways fill in order 0..2 so the
    // initial shape stays at way 0 for inline way-0 guards; once all three ways
    // are occupied, MRU insertion shifts 2 <- 1 <- 0 and writes way 0 so hot
    // steady-state shapes displace cold warm-up shapes on relatch.
    InlineCache* slotForSetInstall(const Shape* receiverShape) noexcept {
        if (receiverShape == nullptr || receiverShape->uncacheable) return nullptr;
        constexpr uint32_t ways_n = BRONZE_ABI_IC_SET_WAYS;
        for (uint32_t i = 0; i < ways_n; ++i) {
            if (ways[i].isRealShape() && ways[i].cached_shape == receiverShape) return &ways[i];
        }
        for (uint32_t i = 0; i < ways_n; ++i) {
            if (!ways[i].isRealShape()) return &ways[i];
        }
        for (uint32_t i = ways_n - 1; i > 0; --i) ways[i] = ways[i - 1];
        return &ways[0];
    }

    // Where an adding transition entry (`nextShape`) goes on a write site:
    // generated code's transition arm checks way 0 alone, so `nextShape` always
    // lands at way 0 without duplicating an existing way.
    InlineCache* slotForSetTransition(const Shape* nextShape) noexcept {
        if (nextShape == nullptr || nextShape->uncacheable) return nullptr;
        if (ways[0].isRealShape() && ways[0].cached_shape == nextShape) return &ways[0];
        if (ways[1].isRealShape() && ways[1].cached_shape == nextShape) {
            ways[1] = ways[0];
            return &ways[0];
        }
        for (uint32_t i = BRONZE_ABI_IC_SET_WAYS - 1; i > 0; --i) ways[i] = ways[i - 1];
        return &ways[0];
    }
};

// The whole site is plain words the collector never touches, for the entry's
// reason: shapes are immortal arena allocations, and no way ever holds a
// Value. Nothing here needs rooting and nothing here can be mistaken for a
// heap pointer by the payload scan, because the scan never reads a module's
// BSS at all.
static_assert(sizeof(InlineCacheSite) == BRONZE_ABI_IC_SITE_SIZE);
static_assert(alignof(InlineCacheSite) <= 8);
static_assert(offsetof(InlineCacheSite, ways) == 0,
              "generated code takes the site pointer as way 0's entry pointer");

struct ObjectHeader {
    HeapObjectHeader header;
    Shape* shape{nullptr};
    // Undefined, or an Object-tagged pointer to the HEADER of a heap block
    // of Values holding slots kOverflowSlot and up. Stored as a Value so the
    // generic GC payload scan forwards it like any other slot; header, not
    // payload, because every heap reference in a Value points at a header.
    HeapValue overflow;

    // The DEFAULT number of inline property slots: an ordinary `{}`'s, and
    // every object's that carries internal slots — those sit right after
    // these at fixed offsets (map.h, regexp.h, typed_array.h). How many inline
    // slots a given object has is its shape's `inline_slots`, chosen when the
    // object is allocated (bronze_abi.h, BRONZE_ABI_OBJ_OVERFLOW_SLOT).
    static constexpr uint32_t kInlineSlots = BRONZE_ABI_OBJ_INLINE_SLOTS;
    // The slot-number split: a slot below it is inline, slot kOverflowSlot +
    // i is the overflow block's Value i. Also the most inline slots any
    // object has.
    static constexpr uint32_t kOverflowSlot = BRONZE_ABI_OBJ_OVERFLOW_SLOT;

    // A cycle in a prototype chain would hang the property path rather than
    // crash it, so every walk over it is bounded and says so by name. Real
    // chains are 1–3 links.
    static constexpr uint32_t kMaxPrototypeDepth = 1000;

    // `shape` is required: it decides the object's prototype, and minting a
    // fresh root shape per object would give every `{}` literal an unrelated
    // hidden class.
    static ObjectHeader* create(Heap& heap, NonMovingArena& arena, Shape* shape);

    // The same object with INTERNAL SLOTS (ECMA-262 6.1.7.2): `count` Values
    // the object carries that are not properties and cannot be reached as any.
    //
    // They live immediately after the inline property slots, where the property
    // path cannot address them: such an object has the default kInlineSlots
    // inline slots (its shape says so, and creation refuses any other), slot
    // numbers past those are placed from kOverflowSlot and resolved against
    // `overflow`, so nothing a shape or a dictionary can name lands here. That is the whole
    // point. An internal slot is invisible to `Object.keys`, to `for-in`, to
    // `getOwnPropertyNames` AND to `getOwnPropertySymbols`; spelling one as a
    // property under a reserved name buys the first two and nothing else, which
    // is all the retired `@@` convention could ever do.
    //
    // The collector needs nothing added for them: it traces an object's payload
    // as an array of Values sized by `header.size`, so a wider block is traced
    // by the same walk that already traces the inline slots. `layout` is how:
    // GcLayout::WeakLast makes the LAST internal slot a weak reference (a
    // WeakRef's target).
    static ObjectHeader* createWithInternalSlots(Heap& heap, NonMovingArena& arena, Shape* shape,
                                                 uint32_t count, GcLayout layout = GcLayout::Cell);

    // How many this object was created with — 0 for every ordinary object.
    // Part of the BRAND a runtime iterator checks its receiver with: an object
    // forged with `Object.create(<that prototype>)` was not allocated with
    // these, so it answers 0 and is refused rather than read past its end.
    uint32_t internalSlotCount() const noexcept;
    Value internalSlot(uint32_t index) const;
    void setInternalSlot(uint32_t index, Value val);

    // The object `cached_depth` prototype links up from this one, or null
    // if the chain is shorter than that. No allocation, so the raw pointer
    // is safe to the next allocation.
    ObjectHeader* protoAncestor(uint32_t depth) noexcept;

    // The same walk, made safe for an INLINE CACHE to read a slot off the
    // end of. An entry is `(shape, slot, depth)`, and the receiver's shape is
    // all it checks — so nothing an entry holds notices a change to an object
    // between the receiver and the holder. Two such changes exist: a delete
    // (which renumbers slots) and a prototype swap (which replaces the holder
    // entirely), and BOTH put the object they touch into dictionary mode. So
    // this refuses the walk if any link it crosses — the holder included — is
    // a dictionary, which turns both into a cache miss and a correct slow
    // lookup.
    //
    // `crossedDictionary` separates the two ways to answer null: a chain that
    // is genuinely shorter than `depth` is impossible (the prototype lives on
    // the shape, so it cannot change without the shape changing) and stays a
    // tripwire; a dictionary on the path is ordinary and expected.
    //
    // The third change — an ADD to an intermediate, which takes a shape
    // transition and leaves no dictionary behind — is NOT visible here and
    // cannot be: this walk sees the chain as it is now, not as it was when the
    // entry was filled. `cached_epoch` is what covers it, and the two
    // mechanisms are kept separate because they answer different questions —
    // "is this walk safe to take" and "is this entry still about the same
    // chain".
    ObjectHeader* cachedProtoHolder(uint32_t depth, bool& crossedDictionary) noexcept;

    // `Object.setPrototypeOf`. The prototype lives on the shape's ROOT, which
    // every object sharing that root shares — so a swap cannot write through it
    // and must give this object a shape of its own. Dictionary mode is that
    // shape, and it is not merely convenient: a dictionary is what
    // `cachedProtoHolder` above refuses, so an entry that walks THROUGH this
    // object stops hitting the moment the swap happens.
    static void setPrototype(NonMovingArena& arena, Rooted<Value>& self, class Shape* newRoot);

    // May allocate and may run USER CODE: a property whose own-or-inherited
    // definition is an accessor calls its getter here. So `this` must be
    // reachable from a root at the call and must not be reused afterwards — the
    // same contract setProp has always had.
    //
    // `receiver` is what `this` is bound to if the property turns out to be an
    // accessor: the object itself for every ordinary read, which is why it
    // defaults to null. A read that STARTS at a holder other than the
    // receiver — `super.k`, an inherited static — passes the receiver down so
    // a getter sees it rather than the holder.
    // `absentWitness`, when given, is set true exactly when the walk found the
    // key NOWHERE and reached the prototype chain's END — as opposed to
    // stopping at a link it could not continue through, which is not an answer
    // about the property at all. It is an out-param rather than a second walk
    // because the walk that knows is this one, and a caller that asked again
    // would pay a full lookup per link a second time.
    Value getProp(Heap& heap, Rooted<Value>& key, InlineCacheSite* ic = nullptr,
                  const Value* receiver = nullptr, bool* absentWitness = nullptr);

    // Is this receiver's prototype chain one a shape-keyed NEGATIVE entry may
    // speak for? A question about the chain's STRUCTURE and not about any key,
    // which is why it is separate from the witness above and cheap enough to
    // ask on the install path: a few pointer loads per link, no property
    // lookup anywhere.
    //
    // Requires the receiver's shape and every link's to be a non-dictionary
    // (a dictionary's shape belongs to one object and its slots are not
    // shape-indexed), every link to be a plain object, and the walk to reach
    // an end within kMaxPrototypeDepth.
    //
    // Every link's shape must also be MARKED `used_as_prototype`. That is the
    // negative entry's invalidation contract stated as a check: an add to an
    // unmarked shape does not bump the prototype-mutation epoch, so an entry
    // filled over one could survive the very mutation that makes it wrong.
    // Shape::createRoot marks every object that becomes a prototype and
    // Shape::addProperty carries the mark across transitions, so this holds
    // for every real chain — asking anyway is what keeps it a fact about the
    // cache rather than a fact about two other files.
    bool chainIsCacheable(bool allowStableReceiverDict = false) const noexcept;

    // Called before a write REPLACES the value in own data slot `slot`. A
    // method-call site's DIRECT entry caches the code of a function it found on
    // a prototype, and overwriting that slot moves no shape — so when this
    // object is somebody's prototype and the slot held a function, the epoch
    // those entries are validated against moves. Any other overwrite is left
    // alone: a property read re-loads the slot, so only a cached callee can go
    // stale, and no entry can have cached what was never a function.
    void notePrototypeSlotOverwrite(uint32_t slot) const noexcept;
    // May allocate (overflow growth), which can move this object; use the
    // returned pointer afterwards, not `this`. May also run user code, for
    // the same reason getProp can: an inherited setter.
    //
    // `enumerable` decides the ATTRIBUTE a newly created property gets, and is
    // therefore part of the shape transition it takes. It is false for exactly
    // one caller — a class method definition — and an ordinary assignment never
    // reaches it, because assignment always creates an enumerable property.
    //
    // `defineOwn` switches from Set (ECMA-262 10.1.9) to DefineOwnProperty
    // (10.1.6): a definition never runs an inherited setter. A class method
    // and an object spread are definitions; `o.k = v` is not, and the
    // difference is only observable now that a prototype can carry one.
    //
    // `refused` reports the three ways ECMA-262 10.1.9.2 can answer FALSE. The
    // answer is discarded by a sloppy assignment and turned into a TypeError by
    // a strict one (13.15.2 PutValue step 6.d), so the reason has to survive
    // the call — and it is an enum rather than a bool because the three want
    // three different messages, and "the write did not happen" with no reason
    // named is the diagnostic that sends a reader nowhere.
    ObjectHeader* setProp(Heap& heap, NonMovingArena& arena, Rooted<Value>& key,
                          Rooted<Value>& val, InlineCache* ic = nullptr,
                          bool enumerable = true, bool defineOwn = false,
                          const Value* receiver = nullptr, SetRefusal* refused = nullptr,
                          bool writable = true, bool configurable = true,
                          InlineCacheSite* setSite = nullptr);

    // `delete o.k`, which removes an OWN property and answers true — also when
    // the property was never there, and when only a prototype has it (ECMA-262
    // 13.5.1 / 10.5.6). Removing from the middle of a transition chain is
    // impossible, so the first successful delete moves the object to dictionary
    // mode. Allocates nothing on the heap; the dictionary and its shape live in
    // the arena.
    bool deleteProperty(NonMovingArena& arena, PropertyKey name);

    // `get k() {}` / `set k(v) {}`. Defines ONE property with two halves: a
    // second call for the other half of the same name updates the pair
    // rather than creating a second property. Allocates (a shape transition
    // may grow the overflow block), so it takes the object through a root
    // and the caller must re-derive any raw pointer afterwards.
    // `configurable` defaults true because the language forms that reach here
    // — literal accessors, class accessors, __defineGetter__ — all produce
    // configurable properties; Object.defineProperty passes what its
    // descriptor says (absent means FALSE there, 6.2.6.5).
    static void defineAccessor(Heap& heap, NonMovingArena& arena, Rooted<Value>& self,
                               Rooted<Value>& key, Rooted<Value>& getter, Rooted<Value>& setter,
                               bool enumerable, bool configurable = true);

    // The object's own properties as a table that can be removed from the
    // middle of, and a private shape naming it. Idempotent.
    static void toDictionary(NonMovingArena& arena, Rooted<Value>& self);

    // A dictionary-mode object moved to a new private shape holding a copy of
    // its table, so every inline cache that latched the old shape misses.
    // For the one change made to a FROZEN object (rt_replaceable_builtins.h):
    // a frozen table's shape is read-cacheable because nothing can change it.
    static void reshapeDictionary(Rooted<Value>& self);
    // Retires a read-cached mutable dictionary shape shell (keeping it
    // immortal so stale ICs miss cleanly) and gives `obj` a fresh shape.
    static void detachCachedDictShape(ObjectHeader* obj);

    // Define an own property on a DICTIONARY-mode object, returning the live
    // object and, through `out_slot`, where the property's value goes. A name
    // already present keeps its POSITION in the enumeration order even when
    // its kind changes, which is what DefineOwnProperty says and what makes
    // dictionary mode the general answer for a redefinition the transition
    // tree cannot express.
    static ObjectHeader* dictDefine(Heap& heap, NonMovingArena& arena, Rooted<Value>& self,
                                    PropertyKey name, bool enumerable, bool accessor,
                                    uint32_t& out_slot, bool configurable = true);
    // Insert a data property already proven absent from `self`'s dictionary,
    // stamping `writable` and `configurable` directly without re-probing `find`.
    static ObjectHeader* dictAddAbsent(Heap& heap, NonMovingArena& arena, Rooted<Value>& self,
                                       PropertyKey name, bool enumerable, bool writable,
                                       bool configurable, uint32_t& out_slot);
    // The form of `name` a dictionary entry keeps (dictionary.cpp): a symbol
    // or an arena string as it is, else a string of the old generation. May
    // allocate.
    static PropertyKey dictKeyToStore(Heap& heap, NonMovingArena& arena, PropertyKey name);

    // Grow the out-of-line block so that `needed` overflow slots — or, for
    // ensureSlots, slot indices [0, count) — are addressable. Allocates, so
    // the object is reached through the root and `this` must not be reused.
    static ObjectHeader* ensureOverflow(Heap& heap, Rooted<Value>& self, uint32_t needed);
    static ObjectHeader* ensureSlots(Heap& heap, Rooted<Value>& self, uint32_t count);

    // A plain object with no internal slots: the header word its shape's
    // `bare_header` names, which is the test generated code's inline adds
    // make (an internal slot is not a place a property may go).
    bool isBarePlain() const noexcept;

    // A property slot's value.
    //
    // Unchanged by stage R1, and that is the point rather than an oversight. A
    // double slot holds the double's bits NaN-canonicalized (slot_repr.h), and
    // bronze boxes a Number as its own bits — so the word in a double slot IS
    // the boxed Value for that number, and every reader of a slot keeps working
    // with no test added to the hottest read in the runtime. Stage R2 is where
    // a reader that KNOWS the representation stops boxing on the way out.
    inline Value getSlot(uint32_t index) const {
        return rawSlot(index);
    }

    // A property slot's value, honouring the slot's representation.
    //
    // THE CHOKE POINT. Every way a property can be written ends here — the
    // runtime's own paths by calling it, and generated code's bare stores by
    // testing the value before they write (a Number for a double slot, a plain
    // object for an object one) and missing to here when it does not fit (the
    // set stub's DOUBLE and OBJECT arms, il_static_slot.cpp's static guard).
    // That is what makes the representation a fact about the slot rather than
    // a hope about the writer, and it is why the check is HERE and not
    // repeated at seventeen call sites.
    //
    // Costs a shape with no claimed slot one load of a word the caller has
    // usually already touched and one not-taken branch.
    inline void setSlot(uint32_t index, Value val) {
        if (BRONZE_UNLIKELY(shape != nullptr && (shape->double_slots | shape->object_slots) != 0)) {
            // A Number into a double slot, inline: the runtime's copies
            // (object spread, Object.assign) store field after field here.
            if (shape->slotIsDouble(index) && slotReprAcceptsValue(val)) {
                rawSetSlot(index, slotReprCanonicalize(val));
                return;
            }
            setSlotWithRepr(index, val);
            return;
        }
        rawSetSlot(index, val);
    }

    // The bits, with no representation in the question. For the collector, the
    // slot-block copy in `ensureOverflow`, and the two accessor halves — none
    // of which is a property write and all of which would be wrong to route
    // through the generalization above.
    inline Value rawSlot(uint32_t index) const {
        if (index < kOverflowSlot) {
            return slotsData()[index];
        }
        uint32_t oi = index - kOverflowSlot;
        if (oi >= overflowCapacity()) {
            fatal("object slot index beyond overflow capacity (corrupt shape?)");
        }
        return overflow.asObject<HeapObjectHeader>()->payload<Value>()[oi];
    }

    inline void rawSetSlot(uint32_t index, Value val) {
        if (index < kOverflowSlot) {
            slotsData()[index] = val;
            return;
        }
        uint32_t oi = index - kOverflowSlot;
        if (oi >= overflowCapacity()) {
            fatal("object slot index beyond overflow capacity (corrupt shape?)");
        }
        overflow.asObject<HeapObjectHeader>()->payload<HeapValue>()[oi] = val;
    }

    // Out of line, and reached only from a receiver whose shape has at least
    // one claimed slot: store a value that fits (a double canonicalized), or
    // GENERALIZE the slot and store the value as it came. Allocates in the ARENA only (a shape rebuild), never on
    // the heap — so nothing here can move `this`, which is what lets the
    // choke point sit inside a raw-pointer store.
    void setSlotWithRepr(uint32_t index, Value val);

    uint32_t overflowCapacity() const noexcept {
        if (!overflow.isPointer()) return 0;
        const auto* hdr = overflow.asObject<HeapObjectHeader>();
        return static_cast<uint32_t>((hdr->size - sizeof(HeapObjectHeader)) / sizeof(Value));
    }

    HeapValue* slotsData() noexcept {
        return reinterpret_cast<HeapValue*>(this + 1);
    }
    const Value* slotsData() const noexcept {
        return reinterpret_cast<const Value*>(this + 1);
    }
};

// Inline, and the reason is a host call: every native-handle read goes through
// these — the env cell a host function's trampoline reads its callable from,
// the receiver HostClass::unwrap checks on each WebGL method — and out of line
// they were two calls per read, 15 % of a host-method call loop.
//
// The base payload is the plain object's: the fields after the heap header,
// plus the inline property slots its shape gives it. Anything past it is an
// internal slot, which is how the count is recovered from `header.size`
// without a field of its own — a field would be one more word on every `{}`
// literal in a program to describe a thing almost none of them have.
inline uint32_t ObjectHeader::internalSlotCount() const noexcept {
    const size_t basePayload = (shape != nullptr ? (shape->bare_header >> 32) : BRONZE_ABI_PLAIN_OBJECT_BYTES) -
                               sizeof(HeapObjectHeader);
    const size_t payload = header.size - sizeof(HeapObjectHeader);
    if (payload <= basePayload) return 0;
    return static_cast<uint32_t>((payload - basePayload) / sizeof(Value));
}

inline bool ObjectHeader::isBarePlain() const noexcept {
    uint64_t word = 0;
    static_assert(sizeof(HeapObjectHeader) == sizeof(word));
    std::memcpy(&word, &header, sizeof(word));
    return shape != nullptr && word == shape->bare_header;
}

inline Value ObjectHeader::internalSlot(uint32_t index) const {
    if (index >= internalSlotCount()) [[unlikely]] {
        fatal("internal slot index beyond what the object was created with");
    }
    return slotsData()[kInlineSlots + index];
}

inline void ObjectHeader::setInternalSlot(uint32_t index, Value val) {
    if (index >= internalSlotCount()) [[unlikely]] {
        fatal("internal slot index beyond what the object was created with");
    }
    slotsData()[kInlineSlots + index] = val;
}

// These two layouts are part of the generated-code ABI: compiled code loads the
// shape word and the cache entry itself rather than calling a helper to do it.
// The constants live in bronze_abi.h, which is pure C and cannot see a C++
// class, so this is where the two sides are tied together — deliberately in the
// HEADER, so every translation unit that can see the structs also checks them.
// Adding or reordering a field breaks the build here instead of miscompiling
// every property read.
static_assert(sizeof(InlineCache) == BRONZE_ABI_IC_ENTRY_SIZE);
static_assert(alignof(InlineCache) <= 8);
static_assert(offsetof(InlineCache, cached_shape) == BRONZE_ABI_IC_SHAPE_OFFSET);
static_assert(offsetof(InlineCache, cached_slot) == BRONZE_ABI_IC_SLOT_OFFSET);
static_assert(offsetof(InlineCache, cached_depth) == BRONZE_ABI_IC_DEPTH_OFFSET);
static_assert(offsetof(InlineCache, cached_epoch) == BRONZE_ABI_IC_EPOCH_OFFSET);
static_assert(sizeof(InlineCache::cached_slot) == 4 && sizeof(InlineCache::cached_depth) == 4,
              "the fast path reads slot and depth as one u64; both halves must be 32 bits");

static_assert(offsetof(HeapObjectHeader, flags) == BRONZE_ABI_OBJ_FLAGS_OFFSET);
static_assert(offsetof(HeapObjectHeader, size) == BRONZE_ABI_HDR_SIZE_OFFSET);
// The method-IC slot form reads an overflow block's Values at this offset
// from the block's header — the same payload() computes.
static_assert(sizeof(HeapObjectHeader) == BRONZE_ABI_HDR_BYTES);
// Generated code writes and tests these kinds' numbers as literals (the
// inline array allocation, the dense-array and typed-array element guards), so
// they are part of the ABI and the registry in heap.h must agree with them.
// The other kinds are runtime-internal and free to move.
static_assert(HeapKind::Plain == BRONZE_ABI_OBJ_FLAGS_PLAIN);
static_assert(HeapKind::Array == BRONZE_ABI_OBJ_FLAGS_ARRAY);
static_assert(HeapKind::TypedArray == BRONZE_ABI_OBJ_FLAGS_TYPED_ARRAY);
static_assert(offsetof(ObjectHeader, shape) == BRONZE_ABI_OBJ_SHAPE_OFFSET);
static_assert(offsetof(ObjectHeader, overflow) == BRONZE_ABI_OBJ_OVERFLOW_OFFSET);
static_assert(sizeof(ObjectHeader) == BRONZE_ABI_OBJ_SLOTS_OFFSET,
              "inline slots start immediately after ObjectHeader");
static_assert(ObjectHeader::kInlineSlots == BRONZE_ABI_OBJ_INLINE_SLOTS);
static_assert(ObjectHeader::kOverflowSlot == Shape::kOverflowSlot &&
              ObjectHeader::kInlineSlots == Shape::kDefaultInlineSlots);

}  // namespace bronze
