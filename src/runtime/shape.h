#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/dictionary.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/key_list.h"
#include "runtime/property_key.h"
#include "runtime/slot_repr.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze {

// Where a property lives and what KIND it is. A slot index alone was the whole
// answer while every property was a value in a shape-indexed slot; an accessor
// is a pair of functions to CALL, and both facts have to reach the inline
// caches, which must refuse to cache the second.
struct PropertyInfo {
    uint32_t slot{0};
    bool enumerable{true};
    // `slot` holds the getter and `slot + 1` the setter; either may be
    // `undefined` for a half-written accessor.
    bool accessor{false};
    // The other two attributes of 6.2.6.1. A transition key carries them
    // (ShapeTransition below), so a shape node answers them for real and a
    // non-writable property does NOT imply dictionary mode — which is why
    // anything that reads a node's attributes has to copy all four, not the
    // two that used to be the whole of it.
    bool writable{true};
    bool configurable{true};
    // How the slot's eight bytes are to be read (runtime/slot_repr.h). Always
    // `Boxed` for a dictionary entry: dictionary mode does not participate in
    // stage R1, and its slots are not shape-indexed anyway.
    SlotRepr repr{SlotRepr::Boxed};
    bool frozen{false};  // DictEntry::frozen
};

struct ShapeTransition {
    PropertyKey key;
    class Shape* next_shape{nullptr};
    // Part of the KEY, not payload: `enumerable` and `accessor` are attributes
    // of the property, so two objects that added the same name with different
    // attributes have different layouts and must not share a node. Every plain
    // `{}` and every class prototype start from the one root shape, so a
    // transition matched on name alone would hand `o.m = 1` the non-enumerable
    // node a class method left behind — or, worse, the two-slot accessor node a
    // getter left there, after which a plain data read would return the getter
    // function.
    bool enumerable{true};
    bool accessor{false};
    bool writable{true};
    bool configurable{true};
    // Also part of the KEY. Two objects that added the same name at the same
    // attributes but stored a number in one and a string in the other have
    // different STORAGE for that slot, and storage is layout — so they must not
    // share a node, for the reason an accessor and a data property must not.
    // A parent therefore carries at most two edges per (key, attributes): the
    // boxed one and the double one, and `addProperty` picks between them from
    // what the store has in hand.
    SlotRepr repr{SlotRepr::Boxed};
};

// The next shape's `mega_hash` on this thread (shape.cpp).
uint32_t nextShapeMegaHash() noexcept;

// A hidden class: one node of a transition tree, immortal and non-moving, so
// shape identity is a raw pointer compare for the life of the program and IC
// words never need GC fixup.
//
// The prototype is recorded on the SHAPE rather than on the object, which is
// what makes a proto-hit IC sound: matching the receiver's shape then implies
// its prototype. Only the ROOT of a transition tree stores it — children reach
// it through `root` — so the collector forwards one slot per distinct prototype
// rather than one per shape.
class Shape {
public:
    Shape* parent{nullptr};
    // The own property this node adds: a string key or a symbol key, matched
    // by PropertyKey's one rule. Invalid on a root shape, which owns none.
    PropertyKey key;
    uint32_t slot_index{0};
    // Whether the property this node owns is visible to enumeration —
    // `Object.keys`, object spread, and `for-in`. False for a class method,
    // which ECMA-262 15.7.14 defines with `enumerable: false`, and for a class
    // accessor, which 15.7.14 defines the same way. An accessor in an OBJECT
    // LITERAL is enumerable, like any other property definition there.
    bool enumerable{true};
    // This node's property is an accessor pair occupying `slot_index` and
    // `slot_index + 1`, so the node is two slots wide and the next property
    // starts past both.
    bool accessor{false};
    bool writable{true};
    bool configurable{true};
    Shape* root{nullptr};  // self, for a root shape
    Value prototype;       // meaningful on a root shape only
    // Non-null on a DICTIONARY shape: a private, unshared shape belonging to
    // exactly one object, whose own properties live in the table rather than in
    // this chain. `parent` is null and `transitions` stays empty on one — a
    // dictionary is a leaf that never becomes anyone's parent.
    Dictionary* dict{nullptr};
    // Some object AT this shape is the prototype recorded on some root shape,
    // so adding a property to such an object shadows what inline-cache entries
    // BELOW it point at. Only adds from a marked shape bump the
    // prototype-mutation epoch, which is what keeps ordinary object
    // construction from invalidating every proto cache in the program.
    //
    // It is a property of the SHAPE and shapes are shared, so an object that
    // merely has the same layout as a prototype is marked too. That direction
    // is safe — it can only cost an extra miss — and the direction that would
    // not be, a prototype whose shape is unmarked, is what `addProperty`'s
    // propagation and `createRoot`'s marking exist to rule out.
    bool used_as_prototype{false};
    // How many inline Values an object at this shape has (object.h): fixed
    // when the object is allocated, so every shape the object can ever be at
    // carries the same number — a child copies its parent's, a dictionary
    // shape the one it came from, and a root is given it when it is made
    // (createRoot). It decides where the next property's slot goes
    // (`placeSlot`): the inline Values first, then the overflow block, whose
    // slots are numbered from kOverflowSlot whatever this is.
    uint8_t inline_slots{kDefaultInlineSlots};
    uint16_t key_hash16{0};
    // What the megamorphic property cache hashes this shape by
    // (rt_prop_mega.h): its number among the shapes its thread made, where
    // the address would make the table's collisions, so which entries survive
    // and which sites fill their own ways, differ from one run of a program
    // to the next (and a harvest of it with them).
    uint32_t mega_hash{nextShapeMegaHash()};
    // Which proven class layout this shape's own properties BEGIN with, as the
    // process-wide id `bronze_family_stamp` assigns — or `UNSTAMPED` (never
    // asked) or `NONE` (asked, and no registered class's field list is a prefix
    // of this shape's properties).
    //
    // A fact about the shape, verified against the shape: the stamper walks
    // this chain and compares every name, slot and attribute against the
    // class's declared layout before it writes anything here. That is what lets
    // a site in `Object3D.updateMatrixWorld` load `this.matrixWorld` at a
    // constant offset from a Group, a Mesh and a Scene alike — the three have
    // three shapes, and all three were checked to start with Object3D's fields.
    //
    // Written once and never invalidated, which is sound because every way a
    // property's name, slot or attributes can change under an object either
    // transitions it to a different shape or drops it into dictionary mode
    // (`delete`, `Object.freeze`, a writable:true->false redefinition,
    // `setPrototypeOf`). A dictionary shape is never stamped.
    uint64_t family_stamp{BRONZE_ABI_FAMILY_UNSTAMPED};
    // WHICH SLOTS OF AN OBJECT AT THIS SHAPE HOLD A DOUBLE (slot_repr.h), bit
    // N for slot N. A summary of the whole chain, computed once when the node
    // is created (`parent->double_slots | this node's bit`) and never changed —
    // shape nodes are immutable, and this word is the reason the collector can
    // answer "which of your slots must I not trace" with one load instead of a
    // walk. Always zero on a dictionary shape.
    uint64_t double_slots{0};
    // The representation of the ONE slot this node owns. `double_slots` and
    // `object_slots` cannot say which node introduced a bit, and both the
    // generalization rebuild and the census need exactly that.
    SlotRepr repr{SlotRepr::Boxed};
    // Set on a DOUBLE or OBJECT node whose slot has generalized at least once.
    // It makes the demotion sticky: the next object to install this key on
    // this parent takes the boxed edge even with a fitting value in hand, so a
    // field that turns over splits the shape tree once rather than once per
    // object.
    //
    // The only mutable word on a shape besides `family_stamp` and
    // `used_as_prototype`, and like those two it is monotone and affects only
    // what FUTURE nodes are chosen — never the layout of a node that exists, on
    // which some object's storage already depends.
    bool repr_generalized{false};
    // STABLE LAYOUT (docs/aot-specialization.md, "S1"): some compiled
    // assumption names this shape (a static-slot identity cell holds it, or a
    // family stamp was written on it), so a LAYOUT-BREAKING move of an object
    // away from it — a dictionary conversion, a double slot generalizing, a
    // move to a private prototype chain (shape_leave.h) — bumps the layout
    // epoch, which compiled code may compare after a call instead of guarding
    // each receiver again. An append (`addProperty`) breaks nothing: every
    // slot the shape describes keeps its key, index, attributes and
    // representation in the child.
    //
    // Closed under transition-tree descent: `watch` marks the whole subtree
    // and `addPropertyKey` marks a child created under a watched parent, so an
    // object that only appended since it was at a watched shape is at a watched
    // shape. Compiled transitions follow existing edges only, which is why
    // they need no check of their own. Monotone, like the words above; no
    // generated code reads it.
    bool watched{false};
    // True once this dictionary shape is guaranteed to outlive any IC / mega-cache
    // reference to it (`Frozen`, `Sealed`, or detached read-cached dictionary).
    uint8_t immortal_dict{0};
    // On a ROOT: how many overflow slots a transition run gives an object born
    // here that has no block yet (runtime/transition_run.cpp) — the most any
    // published run on this root's objects needed, so one allocation serves
    // the constructor's later runs too. Generated code reads it through the
    // address the run's cell holds, never at an offset, so it is no ABI.
    // Monotone, like the two words above.
    uint32_t run_overflow_hint{0};
    // The header word of a plain object with no internal slots at this shape
    // (bronze_abi.h BRONZE_ABI_SHAPE_BARE_HEADER_OFFSET): what generated code's
    // inline adds compare a receiver's header with, and the size its inline
    // `new` allocates. Follows `inline_slots`, set with it.
    uint64_t bare_header{bareHeaderFor(kDefaultInlineSlots)};
    // WHICH SLOTS OF AN OBJECT AT THIS SHAPE HOLD A PLAIN OBJECT (slot_repr.h,
    // the OBJECT representation): `double_slots`' sibling, computed the same
    // way and as immutable. Always zero on a dictionary shape.
    uint64_t object_slots{0};
    // THE SLOT-KEY TABLE (bronze_abi_layout.h BRONZE_ABI_SHAPE_SLOTKEYS_OFFSET):
    // null until generated code first asks (bronze_shape_slot_keys builds it,
    // shape_slot_keys.cpp), then word 0 the entry count and word 1 + s what
    // slot s holds, so "does an object at this shape have key K as an own
    // data property at slot s" is two loads and a compare whatever the shape.
    // That is the test of a property site whose receivers come in more shapes
    // than a chain of identity compares covers (three.js's Object3D fields,
    // one slot in every subclass). Immutable once built, like the node.
    const uint64_t* slot_keys{nullptr};
    // LAST, and that position is load-bearing: generated code reads every
    // field above this one (the ABI offsets in bronze_abi.h, pinned below),
    // and a standard-library type's size may differ between build
    // configurations — so nothing the backend reads may sit after one.
    std::vector<ShapeTransition> transitions;
    // Positions in `transitions` by key hash, built once the list is long:
    // a root that every `{}` starts from gains an edge per distinct name ever
    // added to an empty object, and a program that adds a fresh name to each
    // new object (an id-keyed record) made every add scan all of them — 100k
    // such objects took 10 s. Only the runtime's two scans in shape.cpp read
    // it; generated code follows IC entries, never this list.
    std::unique_ptr<std::unordered_map<uint32_t, std::vector<uint32_t>>> transition_index;
    // How many of `transitions` were minted for a COMPUTED key: a heap string
    // the program built at run time (`o['id' + n] = v`, a parsed name), as
    // against a key constant or a name already in the arena. What bounds the
    // tree (`refusesNewTransition`).
    uint32_t computed_transitions{0};
    // True once any node from the root through `this` carries a Symbol key, so
    // `Object.getOwnPropertySymbols` can return `[]` immediately on symbol-free
    // non-dictionary objects without walking the chain or allocating a key list.
    bool has_symbol_keys{false};
    // True once any node from the root through `this` carries a key that a
    // shape's name (runtime/shape_naming.h) cannot spell: one with a `,` or a
    // brace, which read back as other keys, or one that begins with a mark the
    // name puts before keys. `{'a, b': 1}` and `{a: 1, ' b': 1}` would share a
    // name and differ in every later slot, so such a shape has none, and no
    // compiled code is made for its slots.
    bool has_unnameable_keys{false};
    // A SENTINEL root (createSentinel): the shape word of a kind whose
    // properties no slot can answer — a proxy, a module namespace. Every
    // cache fill refuses it (InlineCacheSite's install points, the
    // megamorphic table, the computed-read cache), so the word at offset 8 of
    // such an object matches no entry, and an inline cache hit needs no kind
    // test to be sound. Never given a property: those kinds answer every key
    // from their own dispatch before any shape is read.
    bool uncacheable{false};
    // Shared frozen dictionary shape derived cleanly from this transition shape
    // by Object.freeze(plainObj), so freezing many instances shares one shape.
    Shape* frozen_shape{nullptr};
    // Shared sealed dictionary shape derived cleanly from this transition shape
    // by Object.seal(plainObj), so sealing many instances shares one shape.
    Shape* sealed_shape{nullptr};
    mutable std::unique_ptr<const Shape*[]> chain_cells;
    mutable uint32_t chain_mask{0};

    // The slot-number split (bronze_abi.h BRONZE_ABI_OBJ_OVERFLOW_SLOT): a slot
    // below it is an inline Value, slot kOverflowSlot + i is Value i of the
    // overflow block. Also the most inline Values any object has.
    static constexpr uint32_t kOverflowSlot = BRONZE_ABI_OBJ_OVERFLOW_SLOT;
    // An ordinary object's inline Values, and every exotic object's: their
    // internal slots sit right after these at fixed offsets.
    static constexpr uint32_t kDefaultInlineSlots = BRONZE_ABI_OBJ_INLINE_SLOTS;

    static bool keyIsUnnameable(PropertyKey k) noexcept {
        const StringHeader* s = k.string();
        if (s == nullptr) return false;
        for (uint32_t i = 0, n = s->getLength(); i < n; ++i) {
            const uint16_t c = s->charAt(i);
            if (c == ',' || c == '{' || c == '}') return true;
            if (i == 0 && (c == '&' || c == '!' || c == '%')) return true;
        }
        return false;
    }

    static uint16_t keyHashTag(PropertyKey k) noexcept {
        if (StringHeader* s = k.string()) return static_cast<uint16_t>((s->hash() >> 2) | 1u);
        return 0;
    }

    // A requested capacity made one an object can have: 0 (no request) and
    // anything below the default is the default, anything above the split
    // is the split.
    static constexpr uint32_t clampInlineSlots(uint32_t n) noexcept {
        return n < kDefaultInlineSlots ? kDefaultInlineSlots : n > kOverflowSlot ? kOverflowSlot : n;
    }
    static constexpr uint64_t bareHeaderFor(uint32_t inlineSlots) noexcept {
        const uint64_t bytes = BRONZE_ABI_PLAIN_OBJECT_BYTES + 8u * (inlineSlots - kDefaultInlineSlots);
        return (bytes << 32) | (uint64_t{BRONZE_ABI_OBJ_FLAGS_PLAIN} << 16) | BRONZE_ABI_TAG_OBJECT;
    }
    // Where a property `width` slots wide goes when the first free slot
    // number is `next`, on an object with `inlineSlots` inline Values: there
    // when it fits inline or is already past the split, else at the split.
    // An accessor pair never straddles the two, and the numbers between the
    // inline Values and the split are never handed out.
    static constexpr uint32_t placeSlot(uint32_t next, uint32_t width, uint32_t inlineSlots) noexcept {
        return next < kOverflowSlot && next + width > inlineSlots ? kOverflowSlot : next;
    }

    Shape() : root(this), prototype(Value::fromUndefined()) {}
    ~Shape();
    Shape(Shape* parent_shape, PropertyKey prop_key, uint32_t slot, Shape* root_shape,
          bool is_enumerable, bool is_accessor, bool is_writable = true,
          bool is_configurable = true, SlotRepr slot_repr = SlotRepr::Boxed)
        : parent(parent_shape),
          key(prop_key),
          slot_index(slot),
          enumerable(is_enumerable),
          accessor(is_accessor),
          writable(is_writable),
          configurable(is_configurable),
          root(root_shape),
          prototype(Value::fromUndefined()),
          inline_slots(parent_shape != nullptr ? parent_shape->inline_slots
                                               : static_cast<uint8_t>(kDefaultInlineSlots)),
          key_hash16(keyHashTag(prop_key)),
          double_slots(parent_shape == nullptr
                           ? 0u
                           : parent_shape->double_slots |
                                 ((slot_repr == SlotRepr::Double && slot < kSlotReprLimit)
                                      ? (uint64_t{1} << slot)
                                      : 0u)),
          repr(slot_repr),
          bare_header(parent_shape != nullptr ? parent_shape->bare_header
                                              : bareHeaderFor(kDefaultInlineSlots)),
          object_slots(parent_shape == nullptr
                           ? 0u
                           : parent_shape->object_slots |
                                 ((slot_repr == SlotRepr::Object && slot < kSlotReprLimit)
                                      ? (uint64_t{1} << slot)
                                      : 0u)),
          has_symbol_keys((parent_shape != nullptr && parent_shape->has_symbol_keys) ||
                          prop_key.isSymbol()),
          has_unnameable_keys((parent_shape != nullptr && parent_shape->has_unnameable_keys) ||
                              keyIsUnnameable(prop_key)) {}

    // Creates a root shape whose instances have `proto` as their
    // prototype. A root carrying a non-undefined prototype also has to be
    // handed to the collector, and only the owner of the arena knows
    // whether its lifetime matches a heap's — so registration is the
    // caller's job (see newRootShape in rt_helpers), not this one's.
    //
    // `inlineSlots` is how many inline Values every object of the tree has
    // (clampInlineSlots applies); an object is allocated to its shape's count,
    // so an EXOTIC object's root — internal slots at fixed offsets after the
    // default inline Values — must keep the default.
    static Shape* createRoot(NonMovingArena& arena, Value proto = Value::fromUndefined(),
                             uint32_t inlineSlots = kDefaultInlineSlots);

    // A root whose objects have NO inline Values: every property it numbers
    // is an overflow slot (placeSlot puts slot 0 at the split). The shape of
    // an ARRAY and of a FUNCTION (array.h, fn.h), whose kind-specific fields
    // follow the object prefix where a plain object's inline slots would be.
    // Its `bare_header` is 0, which no header word is, so generated code's
    // inline adds and `isBarePlain` never take an object at such a shape.
    static Shape* createBareRoot(NonMovingArena& arena, Value proto);

    // A per-kind SENTINEL (`uncacheable` above): a bare root over null that
    // no cache records. One per kind and thread (rt_state.cpp).
    static Shape* createSentinel(NonMovingArena& arena);

    // Give this (fresh, childless) shape `inlineSlots` inline Values.
    void setInlineSlots(uint32_t inlineSlots) noexcept {
        const uint32_t n = clampInlineSlots(inlineSlots);
        inline_slots = static_cast<uint8_t>(n);
        bare_header = bareHeaderFor(n);
    }
    // Give this (fresh, childless) shape the storage `from` describes — the
    // same inline Values, bare ones (0) included, which `setInlineSlots`
    // would clamp up: an object keeps its storage when it moves to a
    // dictionary or a private root.
    void copyInlineSlots(const Shape* from) noexcept {
        inline_slots = from->inline_slots;
        bare_header = from->bare_header;
    }

    // Mark `obj` as somebody's prototype, the one entry every route to a
    // prototype takes (createRoot above, and the callers that hand an object
    // its prototype without minting a root).
    //
    // A marked shape is the contract the store side of the method cache rests
    // on: a set-site entry is never filled for one, so every write to a
    // prototype's own slot reaches the runtime, which bumps the epoch when it
    // overwrites a function (`ObjectHeader::setProp`). An object that becomes
    // a prototype LATE may sit on a shape some set site already cached — so
    // instead of marking that shared shape in place, the object moves to a
    // private, marked copy of its chain that no transition table leads to:
    // slot for slot the same layout, and a shape no existing entry can name.
    //
    // Arena-only, like `withSlotBoxed`: the object does not move.
    static void markObjectAsPrototype(NonMovingArena& arena, struct ObjectHeader* obj);
    // The step of it for an object on the transition tree (shape_upkeep.h).
    static void moveToMarkedNodes(NonMovingArena& arena, struct ObjectHeader* obj);

    // Mark `shape` and every node below it in its transition tree watched
    // (`watched` above). Stops at a watched node, whose subtree already is, so
    // the total work over a run is one visit per shape. Cold: the runtime
    // calls it when it publishes a static cell or writes a family stamp.
    static void watch(Shape* shape);

    bool isDictionary() const noexcept { return dict != nullptr; }

    // May a READ cache name an object at this shape, or walk through one? A
    // transition-tree node always: its layout is immutable and the epoch covers
    // what an add elsewhere on the chain could shadow. A dictionary only once it
    // is FROZEN: until then a delete renumbers its slots and a define or a
    // prototype swap changes what it answers with no shape moving. A frozen one
    // can do none of those, ever — no add, no delete, no redefinition, no
    // [[SetPrototypeOf]] (it is not extensible), and no data write — so its
    // private shape names one fixed key-to-slot map for the object's life,
    // which is all an entry needs. That is what keeps the intrinsics lockdown
    // freezes as fast to read as they were before it: `Object.prototype` sits
    // at the end of every chain a negative entry speaks for. The shape is an
    // arena node and immortal, so an entry can never come to name a different
    // object at a reused address. Write paths keep refusing every dictionary.
    bool readCacheable() const noexcept {
        return dict == nullptr || dict->level == IntegrityLevel::Frozen ||
               dict->level == IntegrityLevel::Sealed;
    }

    // Receiver-side IC caching (read / absent): also admits mutable dictionaries
    // (including prototype objects), within `kMaxReadCacheReshapes` detachments
    // so any structural change (add/delete/redefine/setPrototype) detaches to a
    // fresh shape pointer (preserving `used_as_prototype` and bumping the
    // prototype epoch) and retires every IC entry that cached the old shape.
    bool receiverReadCacheable() const noexcept {
        return readCacheable() ||
               (!uncacheable &&
                dict->read_cache_reshapes < Dictionary::kMaxReadCacheReshapes);
    }

    // Own-slot write IC caching: allowed on shared `Object.seal` shapes where
    // every property is non-configurable and no new properties can be added.
    bool sealedWriteCacheable() const noexcept {
        return dict != nullptr && dict->shared && dict->level == IntegrityLevel::Sealed &&
               !used_as_prototype;
    }

    // May a read's chain entry walk through, or take its holder at, an object
    // at this shape reached as a PROTOTYPE (ObjectHeader::cachedProtoHolder)?
    // Everything readCacheable allows, and also a dictionary marked as a
    // prototype: every change to one that could change what a read finds
    // through it bumps the prototype epoch the entry is checked against — an
    // add, a delete, a redefinition to other storage (dictionary.cpp) and a
    // prototype swap (ObjectHeader::setPrototype) — while a read of a key it
    // keeps reads the slot as it is now. A constructor's prototype made a map
    // of constants (`for (k of keys) P[k] = GL[k]` past the dictionary
    // threshold: a WebGL context's six hundred enums) is read through this.
    bool protoLinkCacheable() const noexcept {
        return readCacheable() || used_as_prototype;
    }

    // How many slots this node's own property occupies.
    uint32_t slotWidth() const noexcept { return accessor ? 2u : 1u; }
    // One past the last slot an object at this shape uses: what its storage
    // must cover. A root shape owns no property, so it is 0.
    uint32_t slotEnd() const noexcept {
        return !key.valid() ? 0u : slot_index + slotWidth();
    }
    // The slot a property `width` slots wide added after this one takes.
    uint32_t nextSlotIndex(uint32_t width = 1) const noexcept {
        return placeSlot(slotEnd(), width, inline_slots);
    }
    // How many slots precede `slot` on an object with `inlineSlots` inline
    // Values: the slot number with the unused gap before the split taken out.
    // What the dictionary threshold counts, so it is the same number of
    // properties whatever the capacity.
    static constexpr uint32_t slotsBefore(uint32_t slot, uint32_t inlineSlots) noexcept {
        return slot >= kOverflowSlot ? slot - (kOverflowSlot - inlineSlots) : slot;
    }
    // The slots an object at this shape uses once a property `width` wide is
    // added: what the dictionary threshold is compared against.
    uint32_t slotsUsedAfterAdd(uint32_t width = 1) const noexcept {
        return slotsBefore(nextSlotIndex(width), inline_slots) + width;
    }

    // Does slot `index` of an object at this shape hold a raw double? One AND
    // against a word the caller has usually already loaded.
    bool slotIsDouble(uint32_t index) const noexcept {
        return index < kSlotReprLimit && (double_slots & (uint64_t{1} << index)) != 0;
    }
    bool hasDoubleSlots() const noexcept { return double_slots != 0; }
    // Does slot `index` hold a plain object on every object at this shape?
    bool slotIsObject(uint32_t index) const noexcept {
        return index < kSlotReprLimit && (object_slots & (uint64_t{1} << index)) != 0;
    }
    // Is slot `index` of either claimed representation (a store must fit it)?
    bool slotIsClaimed(uint32_t index) const noexcept {
        return index < kSlotReprLimit && ((double_slots | object_slots) & (uint64_t{1} << index)) != 0;
    }
    // The flag a SET-site cache entry naming slot `index` of this shape
    // carries (bronze_abi_layout.h BRONZE_ABI_IC_DEPTH_DOUBLE_FLAG /
    // _OBJECT_FLAG): what a store arm must test the value for first.
    uint32_t setEntryFlags(uint32_t index) const noexcept {
        if (slotIsDouble(index)) return BRONZE_ABI_IC_DEPTH_DOUBLE_FLAG;
        if (slotIsObject(index)) return BRONZE_ABI_IC_DEPTH_OBJECT_FLAG;
        return 0u;
    }

    Shape* addProperty(NonMovingArena& arena, Heap& heap, Rooted<Value>& name, uint32_t& out_slot,
                       bool is_enumerable = true, bool is_accessor = false,
                       bool is_writable = true, bool is_configurable = true,
                       SlotRepr desired = SlotRepr::Boxed);

    // The same transition, taken from an ALREADY-INTERNED key. `addProperty`
    // above is the entry a property write reaches, where the name arrives as a
    // heap Value that has to be rooted and copied into the arena; this one is
    // for callers whose key already lives in the arena because it came off a
    // shape node — the generalization rebuild below, and nothing else so far.
    // Nothing here touches the heap, so no rooting is needed and none is taken.
    Shape* addPropertyKey(NonMovingArena& arena, PropertyKey stored_key, uint32_t& out_slot,
                          bool is_enumerable, bool is_accessor, bool is_writable,
                          bool is_configurable, SlotRepr desired);

    // The shape this one would have been if slot `index` had been created
    // BOXED — the generalization step (slot_repr.h), for a double slot or an
    // object one. Every other node keeps the representation it has, so an
    // object that moves here keeps every other claimed slot it had.
    //
    // It is a REBUILD from the root rather than an edit, because a shape node
    // is shared: editing this chain would silently re-type the slot of every
    // object that reached the same layout, including the ones still holding a
    // double there. The rebuild reuses the transition tree's own deduplication,
    // so the second object to generalize the same shape lands on the same node
    // the first one made.
    //
    // Arena-only: no heap allocation, so the caller's object cannot move and
    // this is safe to call with a raw `ObjectHeader*` in hand. Returns `this`
    // unchanged when the slot is neither a double nor an object one.
    static Shape* withSlotBoxed(NonMovingArena& arena, Shape* shape, uint32_t index);

    // Existence and location of an own property. The `out_slot` overload is
    // for callers that only ask "is it there, and where" — `in`, and the
    // unit tests that pin the transition tree.
    bool lookupProperty(PropertyKey name, PropertyInfo& out) const noexcept;
    bool lookupProperty(PropertyKey name, uint32_t& out_slot) const noexcept;
    // The thread's lookup memo (shape.cpp), emptied when the arena that owns
    // every shape and immortal key it names is destroyed.
    static void forgetLookupMemo() noexcept;

    // Own property names in INSERTION order. For a transition-tree shape the
    // chain already IS that order, newest first, so this walks to the root and
    // reverses — no per-object key list to allocate or keep in sync, and
    // objects sharing a shape share the answer. For a dictionary shape it is
    // the entry vector, which is the same order kept explicitly because a
    // delete made the chain unable to keep it.
    //
    // `enumerableOnly` is what every ENUMERATION caller passes: `Object.keys`,
    // object spread and `for-in` all speak of own *enumerable* keys, and a
    // class method is not one.
    //
    // BOTH kinds of key come back, in one list, because insertion order is one
    // order — 6.1.7.1's "symbols after strings" is a rule about the ANSWER a
    // caller builds, and `rtOwnKeysOrdered` is where it is applied. A caller
    // that only wants string keys says so there rather than trusting this to
    // have filtered for it.
    //
    // A KeyList, which roots its keys: a dictionary's are heap strings that a
    // delete during the caller's walk could otherwise free (key_list.h).
    PropertyKeyList ownKeysInInsertionOrder(bool enumerableOnly = false) const;

    // Past this many own properties an object is a map, not a record, and
    // the transition tree is the wrong structure for it: a lookup walks the
    // chain, so the thousandth key of `cache[id] = v` costs a thousand
    // compares, and every one of those keys is a transition node the arena
    // never frees. The add that would cross this moves the object to
    // dictionary mode instead (`ObjectHeader::toDictionary`), whose hashed
    // index answers in constant time. One way: a record never comes back.
    //
    // Well above what a record has — a class instance or a literal is a
    // few dozen names, a builtin prototype a few hundred at most — so the
    // objects the inline caches are for never convert.
    static constexpr uint32_t kDictionaryThreshold = 1024;

    // An object given an array index for a name ("7", "1024") once it already
    // has this many properties is a map keyed by ids, whatever its size: each
    // id is a transition node, each node a new shape for every cache that
    // spoke of the object, and an id is not a name a call site carries. The
    // add moves it to dictionary mode. A record with a few numbered fields, or
    // a table of a few dozen enum values, stays a record.
    static constexpr uint32_t kIndexKeyedMapAfter = 32;

    // THE TRANSITION BOUND. Shape nodes are immortal, so every edge the tree
    // grows is kept for the life of the thread — which is right for a key the
    // program names in its text (bounded by the text) and wrong for one it
    // computes: an object per request keyed by fresh ids, a cache of paths
    // dropped and rebuilt, `{}` given one new name each, grew the tree by a
    // node per key, without end. So a computed key may extend the tree only
    // while
    //   - the node it would hang from has minted fewer than
    //     `kComputedTransitionLimit` computed edges (a node that keeps being
    //     handed names nobody else has is a map's root, not a record's), and
    //   - the thread has minted fewer than `kComputedTransitionBudget` such
    //     nodes in all (fresh keys spread over many nodes, each under the
    //     limit, still end);
    // past either, an add that would MINT an edge for a computed key moves the
    // object to dictionary mode instead, whose keys and table the collector
    // frees with the object (dictionary.h). An edge that already exists is
    // always taken — the hundredth JSON record of one layout follows the first
    // one's nodes — and a key constant is never refused, so class instances,
    // literals and constructors keep their shapes.
    //
    // The limit is wide because the busiest node is `{}`'s root, where a map
    // keyed by ids and a program's singletons — a texture-unit cache keyed by
    // 33984, a uniform map keyed by names read out of shader text — both start.
    // At 256, three.js's 410 mixers (an object keyed by each mesh's uuid) used
    // the root up before the renderer's first frame, and its per-frame caches
    // were dictionaries the inline caches could not hold (+6.5% a frame).
    static constexpr uint32_t kComputedTransitionLimit = 4096;
    static constexpr uint32_t kComputedTransitionBudget = 1u << 16;
    // Would adding `key` (with any attributes) have to mint an edge the bound
    // refuses? Cheap unless a limit is reached: a key constant answers at once.
    bool refusesNewTransition(PropertyKey added) const noexcept;

    Value prototypeValue() const noexcept { return root ? root->prototype : Value::fromUndefined(); }
};

uint32_t nextShapeMegaHash() noexcept;

// Part of the generated-code ABI: the depth > 0 proto-hit read walks
// shape -> root -> prototype and refuses a dictionary not marked a prototype
// inline (protoLinkCacheable), and the
// shape-transition write hit reads parent, slot_index, the attribute bytes
// and the prototype mark. Pinned HERE, beside the type that owns the layout,
// so a reorder breaks the build instead of miscompiling every cached access.
// std::unique_ptr (transition_index) is not standard-layout under libstdc++,
// which triggers Clang's -Winvalid-offsetof even on layout-stable prefix fields.
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
#endif
static_assert(offsetof(Shape, parent) == BRONZE_ABI_SHAPE_PARENT_OFFSET);
static_assert(offsetof(Shape, slot_index) == BRONZE_ABI_SHAPE_SLOTINDEX_OFFSET);
static_assert(offsetof(Shape, enumerable) == BRONZE_ABI_SHAPE_ATTRS_OFFSET);
static_assert(offsetof(Shape, accessor) == BRONZE_ABI_SHAPE_ATTRS_OFFSET + 1 &&
              offsetof(Shape, writable) == BRONZE_ABI_SHAPE_ATTRS_OFFSET + 2 &&
              offsetof(Shape, configurable) == BRONZE_ABI_SHAPE_ATTRS_OFFSET + 3,
              "the write fast path reads the four attribute bools as one little-endian u32");
static_assert(sizeof(Shape::enumerable) == 1 && sizeof(Shape::accessor) == 1 &&
              sizeof(Shape::writable) == 1 && sizeof(Shape::configurable) == 1);
static_assert(offsetof(Shape, root) == BRONZE_ABI_SHAPE_ROOT_OFFSET);
static_assert(offsetof(Shape, prototype) == BRONZE_ABI_SHAPE_PROTO_OFFSET);
static_assert(offsetof(Shape, dict) == BRONZE_ABI_SHAPE_DICT_OFFSET);
static_assert(offsetof(Shape, used_as_prototype) == BRONZE_ABI_SHAPE_USEDPROTO_OFFSET);
static_assert(offsetof(Shape, inline_slots) == BRONZE_ABI_SHAPE_INLINE_SLOTS_OFFSET);
static_assert(offsetof(Shape, mega_hash) == BRONZE_ABI_SHAPE_MEGA_HASH_OFFSET);
static_assert(offsetof(Shape, bare_header) == BRONZE_ABI_SHAPE_BARE_HEADER_OFFSET);
static_assert(BRONZE_ABI_OBJ_OVERFLOW_SLOT <= BRONZE_ABI_SHAPE_DOUBLE_SLOT_LIMIT &&
              BRONZE_ABI_OBJ_OVERFLOW_SLOT < 256,
              "the split must be a slot the representation bitmap covers and inline_slots can hold");
static_assert(offsetof(Shape, family_stamp) == BRONZE_ABI_SHAPE_FAMILY_OFFSET);
// Stage R2's raw-f64 loads test this word against the slot they are about to
// read, so it is ABI the moment it exists rather than the moment it is first
// read — pinning it now is what keeps a later reorder a build break.
static_assert(offsetof(Shape, double_slots) == BRONZE_ABI_SHAPE_DOUBLESLOTS_OFFSET);
static_assert(offsetof(Shape, repr) == BRONZE_ABI_SHAPE_REPR_OFFSET);
static_assert(offsetof(Shape, repr_generalized) == BRONZE_ABI_SHAPE_REPR_GENERALIZED_OFFSET);
static_assert(offsetof(Shape, immortal_dict) == BRONZE_ABI_SHAPE_IMMORTAL_DICT_OFFSET);
static_assert(offsetof(Shape, object_slots) == BRONZE_ABI_SHAPE_OBJECTSLOTS_OFFSET);
static_assert(offsetof(Shape, slot_keys) == BRONZE_ABI_SHAPE_SLOTKEYS_OFFSET);
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
static_assert(sizeof(Shape::repr) == 1);
static_assert(static_cast<uint8_t>(SlotRepr::Boxed) == BRONZE_ABI_SLOT_REPR_BOXED &&
              static_cast<uint8_t>(SlotRepr::Double) == BRONZE_ABI_SLOT_REPR_DOUBLE &&
              static_cast<uint8_t>(SlotRepr::Object) == BRONZE_ABI_SLOT_REPR_OBJECT);

}  // namespace bronze
