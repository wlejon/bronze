#include "runtime/object.h"
#include "runtime/intrinsic_additions.h"
#include "runtime/tls_block.h"

#include "runtime/accessor.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/host_globals.h"
#include "runtime/host_property_watch.h"
#include "runtime/native_handle.h"
#include "runtime/ic_harvest.h"
#include "runtime/proxy.h"
#include "runtime/lockdown.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/realm.h"
#include "runtime/rt_replaceable_builtins.h"
#include "runtime/rt_state.h"
#include "runtime/slot_repr.h"
#include "runtime/shape_leave.h"

#include <algorithm>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace bronze {

// The out-of-line half of `setSlot`, and the whole of what stage R1 does to a
// store. Two outcomes, and the second is the one the design turns on:
//
//   the value is a Number  -> it goes in as a canonical double. Same eight
//                             bytes a box would have written, so nothing that
//                             reads the slot without asking about the
//                             representation is disturbed.
//
//   anything else          -> the claim was wrong for THIS object, so the
//                             object leaves the shape that made it. Shape
//                             nodes are immutable, so every other object at the
//                             old shape still holds a double there and is not
//                             touched; compiled guards keyed on the old shape
//                             simply stop matching for this one. That is
//                             invalidation without deopt, which is the only
//                             kind bronze has.
//
// The rebuild allocates in the arena and never on the heap, so `this` cannot
// move under it and the caller's raw pointer stays good.
void ObjectHeader::setSlotWithRepr(uint32_t index, Value val) {
    if (shape->slotIsDouble(index)) {
        if (BRONZE_LIKELY(slotReprAcceptsValue(val))) {
            rawSetSlot(index, slotReprCanonicalize(val));
            return;
        }
    } else if (!shape->slotIsObject(index) || BRONZE_LIKELY(slotReprAcceptsObject(val))) {
        rawSetSlot(index, val);
        return;
    }
    Shape* const from = shape;
    shape = Shape::withSlotBoxed(runtime::rtArena(), shape, index);
    if (shape != from) runtime::noteShapeLeave(from, shape, ShapeLeave::Generalize);
    rawSetSlot(index, val);
}

// What representation a store that CREATES a property should ask the transition
// tree for. Everything here is a condition the double edge would otherwise have
// to be sound without:
//
//   - the key is one the pins manifest made eligible (slot_repr.h). An
//     unpinned name has no promise behind it, so its slot stays boxed.
//   - the value in hand is a Number. A double slot born from an `undefined`
//     initialization would generalize on its very first real store.
//   - a plain, enumerable, writable, configurable DATA property. The other
//     shapes of property are rare, their slots are not what this stage is
//     about, and each of them is a case the generalization rebuild would have
//     to be re-argued for.
static SlotRepr desiredSlotRepr(PropertyKey key, Value val, bool enumerable, bool accessor,
                                bool writable, bool configurable) {
    if (accessor || !enumerable || !writable || !configurable) return SlotRepr::Boxed;
    // The object representation: a plain object in hand under a key a
    // harvest made eligible for one (slot_repr.h).
    if (slotReprAcceptsObject(val)) {
        return runtime::slotReprEligible(key, SlotRepr::Object) ? SlotRepr::Object : SlotRepr::Boxed;
    }
    if (!slotReprAcceptsValue(val)) return SlotRepr::Boxed;
    if (!runtime::slotReprEligible(key)) {
        ++runtime::slotReprMutableCounters().refused_ineligible;
        return SlotRepr::Boxed;
    }
    return SlotRepr::Double;
}

// While a harvest is armed: a property add through the runtime made `node`
// (rtIcHarvestNoteBirth). The adds generated code's transition arm answers are
// not seen; what they stored is, by the harvest's heap walk.
static void noteHarvestBirth(const Shape* node, Value val, bool plainData) {
    if (BRONZE_UNLIKELY(runtime::rtIcHarvestArmed())) {
        const uint8_t kinds = !plainData                     ? 0
                              : slotReprAcceptsValue(val)    ? runtime::kHarvestBirthNumber
                              : slotReprAcceptsObject(val)   ? runtime::kHarvestBirthObject
                                                             : 0;
        runtime::rtIcHarvestNoteBirth(node, kinds);
    }
}

// Starts at 1 so that a zero-initialized IC entry — which is what the table
// in a freshly loaded object file is — can never read as "filled at the
// current epoch". A depth > 0 entry with a null shape would miss on the
// shape compare anyway; this makes it miss twice over rather than rely on
// that one guard staying first.
//
// A field of the per-thread ABI block rather than a static, because
// generated code reads it: the inline proto-hit and shape-transition fast
// paths compare an entry's fill epoch against it, which is the same question
// `describes` asks here. Per-thread because the shapes and ICs it guards are.
uint64_t protoMutationEpoch() noexcept { return runtime::rtTls()->proto_epoch; }
// By an even step (bronze_abi.h, BRONZE_ABI_PROTO_EPOCH_STEP): guards read the
// TLS block's first word as the header of a receiver that is no object, and
// an even epoch is never a header, so the header compare alone refuses it.
static_assert(BRONZE_ABI_PROTO_EPOCH_FIRST % 2 == 0 && BRONZE_ABI_PROTO_EPOCH_STEP % 2 == 0 &&
                  BRONZE_ABI_TAG_OBJECT % 2 == 1,
              "an epoch must never read as a heap header");
void bumpProtoMutationEpoch() noexcept {
    runtime::rtTls()->proto_epoch += BRONZE_ABI_PROTO_EPOCH_STEP;
    noteForInKeyRemoved();
    // The accessor and method cells' guards compare no epoch
    // (accessor_cell.cpp): the cells are emptied here instead.
    runtime::rtForgetPublishedCells();
}

void noteForInKeyRemoved() noexcept {
    bronze_tls_block* tls = runtime::rtTls();
    double epoch;
    std::memcpy(&epoch, &tls->for_in_epoch, sizeof epoch);
    epoch += 1.0;
    std::memcpy(&tls->for_in_epoch, &epoch, sizeof epoch);
}

void tripArrayIndexHazard(const char* why) noexcept {
    bronze_tls_block* tls = runtime::rtTls();
    if (!runtime::rtLockedDown()) tls->bare_array_elems_tag_mask = 0;
    if (tls->array_index_hazard != 0) return;
    tls->array_index_hazard = 0xFFFFFFFFu;  // bronze_abi_tls.h: an index OR'd with it passes no bound
    tls->array_elems_tag_mask = 0;  // bronze_abi_tls.h: every dense-array guard now fails
    // The diagnosis for a program that runs slower than expected on its holes
    // and appends: which event made generated code stop answering them alone.
    static const bool trace = [] {
        const char* env = std::getenv("BRONZE_TRACE_INDEX_HAZARD");
        return env && env[0] && env[0] != '0';
    }();
    if (trace) std::fprintf(stderr, "[bronze] array index hazard: %s\n", why);
}

void tripBareArrayIndexHazard(const char* why) noexcept {
    runtime::rtTls()->bare_array_elems_tag_mask = 0;
    tripArrayIndexHazard(why);
}

void noteObjectBecomingPrototype(const ObjectHeader* obj) noexcept {
    if (!obj) return;
    const uint64_t objBits = Value::fromObject(const_cast<ObjectHeader*>(obj)).rawBits();
    const bool isBareProto = (objBits == runtime::rtArrayPrototypeObjectIfBuilt().rawBits() ||
                              objBits == runtime::rtObjectPrototypeIfBuilt().rawBits());
    if (obj->header.flags == HeapKind::TypedArray) {
        if (isBareProto) tripBareArrayIndexHazard("a typed array made a prototype");
        else tripArrayIndexHazard("a typed array made a prototype");
        return;
    }
    // `String.prototype` is itself a wrapper, of "", which holds no index.
    if (Value data; runtime::rtStringWrapperData(Value::fromObject(const_cast<ObjectHeader*>(obj)), data) &&
                    data.isString() && data.asString<StringHeader>()->getLength() > 0) {
        if (isBareProto) tripBareArrayIndexHazard("a String wrapper made a prototype");
        else tripArrayIndexHazard("a String wrapper made a prototype");
        return;
    }
    if (!obj->shape) return;
    for (StringHeader* key : runtime::rtOwnStringKeysOrdered(obj, /*enumerableOnly=*/false)) {
        if (keyCouldBeArrayIndex(PropertyKey::forString(key))) {
            if (isBareProto) tripBareArrayIndexHazard("an object holding an index key made a prototype");
            else tripArrayIndexHazard("an object holding an index key made a prototype");
            return;
        }
    }
}

bool keyCouldBeArrayIndex(PropertyKey key) noexcept {
    const StringHeader* s = key.string();
    if (!s) return false;
    const std::string text = runtime::rtUtf8Chars(s);
    if (text.empty()) return false;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

namespace {

// The payload of an object with the default inline slots and no internal
// ones: the fields after the heap header, plus the inline property slots.
// Anything past an object's inline slots (its shape's count) is an internal
// slot, which is how `internalSlotCount` recovers the number from
// `header.size` without a field of its own — a field would be one more word on
// every `{}` literal in a program to describe a thing almost none of them have.
constexpr size_t kObjectBasePayload =
    (sizeof(ObjectHeader) - sizeof(HeapObjectHeader)) + ObjectHeader::kInlineSlots * sizeof(Value);

// The inline `new` fast path allocates this exact object — header word,
// shape, overflow, the shape's undefined inline slots — as raw stores against
// the bump cursor, so the total is an ABI fact: the size the shape's
// `bare_header` carries. It must also be what Heap::allocate would have
// written into header.size (the trace bounds an object's Value words by that
// field), which the 8-alignment half of the assert pins.
static_assert(sizeof(HeapObjectHeader) + kObjectBasePayload == BRONZE_ABI_PLAIN_OBJECT_BYTES);
static_assert(BRONZE_ABI_PLAIN_OBJECT_BYTES % 8 == 0);
static_assert((Shape::bareHeaderFor(Shape::kDefaultInlineSlots) >> 32) == BRONZE_ABI_PLAIN_OBJECT_BYTES);

}  // namespace

ObjectHeader* ObjectHeader::create(Heap& heap, NonMovingArena& arena, Shape* shape) {
    return createWithInternalSlots(heap, arena, shape, 0);
}

ObjectHeader* ObjectHeader::createWithInternalSlots(Heap& heap, NonMovingArena& arena,
                                                    Shape* shape, uint32_t count, GcLayout layout) {
    (void)arena;
    if (!shape) {
        fatal("object creation without a shape (the shape carries the prototype)");
    }
    // Internal slots sit at fixed offsets after the DEFAULT inline slots, so
    // an object that has any must be at a shape with that many.
    const uint32_t inline_slots = shape->inline_slots;
    if (count != 0 && inline_slots != kInlineSlots) {
        fatal("internal: internal slots on a shape with a non-default inline capacity");
    }
    size_t payload_bytes = kObjectBasePayload + (inline_slots - kInlineSlots + count) * sizeof(Value);
    HeapObjectHeader* raw_hdr = heap.allocate(payload_bytes, Tag::Object, layout);
    auto* obj = reinterpret_cast<ObjectHeader*>(raw_hdr);
    obj->shape = shape;
    obj->overflow = Value::fromUndefined();

    // The internal slots are initialized with the inline ones and by the same
    // loop: every payload word is a Value, and `undefined` is what an unset
    // internal slot reads as. Non-pointer constant needs no write barrier.
    Value* rawSlots = reinterpret_cast<Value*>(obj->slotsData());
    const Value undef = Value::fromUndefined();
    for (uint32_t i = 0; i < inline_slots + count; ++i) {
        rawSlots[i] = undef;
    }
    return obj;
}

// Grow self's overflow block to hold at least `needed` out-of-line slots.
// Allocation may collect and move both the object and its old block, so
// everything is re-derived through the root after allocating.
ObjectHeader* ObjectHeader::ensureOverflow(Heap& heap, Rooted<Value>& self, uint32_t needed) {
    auto* obj = self.get().asObject<ObjectHeader>();
    uint32_t cap = obj->overflowCapacity();
    if (needed <= cap) {
        return obj;
    }
    Shape* root = (obj->shape && !obj->shape->isDictionary()) ? obj->shape->root : nullptr;
    const bool trackHint = root != nullptr && !runtime::rtIsPlainObjectRoot(root);
    uint32_t target = needed;
    if (trackHint) {
        const uint32_t hint = std::min<uint32_t>(root->run_overflow_hint, Shape::kDictionaryThreshold);
        if (hint > target) target = hint;
    }
    // A first block as big as asked, from 8: a copy that sizes its target
    // once (spread_plain.cpp) asks for what it needs, and an object grown a
    // key at a time doubles from there.
    uint32_t new_cap = cap ? cap * 2 : (target < 8 ? 8 : target);
    while (new_cap < target) {
        new_cap *= 2;
    }
    if (trackHint && root->run_overflow_hint < new_cap && new_cap <= Shape::kDictionaryThreshold) {
        root->run_overflow_hint = new_cap;
    }
    HeapObjectHeader* block = heap.allocate(new_cap * sizeof(Value), Tag::Object);
    // A kind of its own, and not the zero `Heap::allocate` leaves behind: the
    // collector dispatches on this word to decide whether a header's payload is
    // an object's (whose shape says which slots are doubles) — and a block that
    // read back as `HeapKind::Plain` would have its first SLOT read as a
    // `Shape*`. See HeapKind::SlotBlock.
    static_assert(HeapKind::SlotBlock == BRONZE_ABI_OBJ_FLAGS_SLOT_BLOCK);
    block->flags = HeapKind::SlotBlock;
    obj = self.get().asObject<ObjectHeader>();

    Value* rawSlots = block->payload<Value>();
    uint32_t i = 0;
    if (obj->overflow.isPointer()) {
        // A raw copy, deliberately not a slot-by-slot `setSlot`: the bits in
        // the old block are already in the representation the shape names, and
        // growing storage changes no property's representation.
        const Value* old_raw = obj->overflow.asObject<HeapObjectHeader>()->payload<Value>();
        if (heap.is_movable(block)) {
            std::memcpy(rawSlots, old_raw, cap * sizeof(Value));
            i = cap;
        } else {
            HeapValue* slots = block->payload<HeapValue>();
            for (; i < cap; ++i) {
                slots[i] = old_raw[i];
            }
        }
    }
    const Value undef = Value::fromUndefined();
    for (; i < new_cap; ++i) {
        rawSlots[i] = undef;
    }
    obj->overflow = Value::fromObject(block);
    return obj;
}

// Slot indices [0, count) must be addressable. An accessor occupies two, so
// the caller's "highest slot" and "slot count" differ by more than one and
// the arithmetic belongs here rather than at each call site. A slot below the
// split is an inline one, which the object's shape only ever names when the
// object has it (Shape::placeSlot), so only the overflow part can need room.
ObjectHeader* ObjectHeader::ensureSlots(Heap& heap, Rooted<Value>& self, uint32_t count) {
    if (count <= kOverflowSlot) return self.get().asObject<ObjectHeader>();
    return ensureOverflow(heap, self, count - kOverflowSlot);
}

ObjectHeader* ObjectHeader::protoAncestor(uint32_t depth) noexcept {
    ObjectHeader* cur = this;
    for (uint32_t i = 0; i < depth; ++i) {
        if (!cur->shape) return nullptr;
        Value proto = cur->shape->prototypeValue();
        if (!proto.isObject()) return nullptr;
        auto* hdr = proto.asObject<HeapObjectHeader>();
        if (!HeapKind::shapeNamesPrototype(hdr->flags)) return nullptr;
        cur = reinterpret_cast<ObjectHeader*>(hdr);
    }
    return cur;
}

// A cached hit whose holder is an ANCESTOR is only sound while every object
// between the receiver and that holder is the one the entry was filled against,
// with the slot numbering it had then. Adding a property to a prototype never
// renumbers an existing slot, so the transition tree keeps half of that promise
// for free — but a delete reuses freed slots for unrelated names and a
// prototype swap replaces the holder outright, and both leave a dictionary
// behind. One pointer load per link rules both out, on the proto-hit path only.
ObjectHeader* ObjectHeader::cachedProtoHolder(uint32_t depth, bool& crossedDictionary) noexcept {
    crossedDictionary = false;
    // A typed array or a String wrapper on the chain carries a shape but
    // answers its numeric keys beside it (rt_exotic_link.cpp), so no entry
    // crosses one; either on a chain set the hazard, and while it is clear
    // that costs this one test.
    const bool hazard = runtime::rtTls()->array_index_hazard != 0;
    ObjectHeader* cur = this;
    for (uint32_t i = 0; i < depth; ++i) {
        if (!cur->shape) return nullptr;
        Value proto = cur->shape->prototypeValue();
        if (!proto.isObject()) return nullptr;
        auto* hdr = proto.asObject<HeapObjectHeader>();
        if (!HeapKind::shapeNamesPrototype(hdr->flags)) return nullptr;
        if (hazard && runtime::rtIsExoticLink(proto)) return nullptr;
        cur = reinterpret_cast<ObjectHeader*>(hdr);
        if (cur->shape && !cur->shape->protoLinkCacheable()) {
            crossedDictionary = true;
            return nullptr;
        }
    }
    return cur;
}

bool ObjectHeader::chainIsCacheable(bool allowStableReceiverDict) const noexcept {
    if (!shape || !(allowStableReceiverDict ? shape->receiverReadCacheable() : shape->readCacheable())) {
        return false;
    }
    // cachedProtoHolder's rule for a typed array or a String wrapper link.
    const bool hazard = runtime::rtTls()->array_index_hazard != 0;
    const ObjectHeader* cur = this;
    for (uint32_t depth = 0; depth <= kMaxPrototypeDepth; ++depth) {
        const Value proto = cur->shape->prototypeValue();
        if (!proto.isObject()) return true;  // the chain ENDS here
        const auto* hdr = proto.asObject<HeapObjectHeader>();
        if (!HeapKind::shapeNamesPrototype(hdr->flags)) return false;
        if (hazard && runtime::rtIsExoticLink(proto)) return false;
        cur = reinterpret_cast<const ObjectHeader*>(hdr);
        if (!cur->shape || !cur->shape->readCacheable()) return false;
        // A frozen dictionary is exempt from the mark: the mark exists so an
        // add bumps the epoch, and nothing can be added to one.
        if (!cur->shape->used_as_prototype && !cur->shape->isDictionary()) return false;
    }
    return false;  // a cycle, or a chain past the bound: not an answer
}

void ObjectHeader::notePrototypeSlotOverwrite(uint32_t slot) const noexcept {
    if (!shape || !shape->used_as_prototype) return;
    const Value old = getSlot(slot);
    if (old.isObject() && old.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        bumpProtoMutationEpoch();
    }
}

void ObjectHeader::setPrototype(NonMovingArena& arena, Rooted<Value>& self, Shape* newRoot) {
    // The most direct form of "the chain an entry was filled against is not
    // the chain any more". Dictionary mode below already makes every walk
    // crossing this object miss; the bump says so in the mechanism that owns
    // the question rather than leaving it to a side effect.
    bumpProtoMutationEpoch();
    const uint64_t selfBits = self.get().rawBits();
    if (selfBits == runtime::rtArrayPrototypeObjectIfBuilt().rawBits() ||
        selfBits == runtime::rtObjectPrototypeIfBuilt().rawBits()) {
        tripBareArrayIndexHazard("intrinsic prototype mutated");
    }
    {
        runtime::ShapeLeaveReason why(ShapeLeave::SetPrototype);
        toDictionary(arena, self);
    }
    if (auto* live = self.get().asObject<ObjectHeader>(); live->shape && live->shape->dict &&
                                                          live->shape->dict->was_read_cached) {
        detachCachedDictShape(live);
    }
    // Only the root of a transition tree carries a prototype, and a dictionary
    // shape belongs to exactly one object — so repointing its root moves this
    // object's prototype and nobody else's. Shade the new prototype for an open
    // incremental marking cycle, since `traceShapePrototype` only runs on full GC.
    self.get().asObject<ObjectHeader>()->shape->root = newRoot;
    if (newRoot) gcShadeEdge(newRoot->prototypeValue());
    // A realm's global object given a prototype (a host's Window) keeps its
    // writes noted (rtNoteGlobalObjectWrite): the write paths find it by root.
    if (rtRealmOfGlobal(self.get())) {
        self.get().asObject<ObjectHeader>()->shape->used_as_prototype = true;
        runtime::rtWatchGlobalObjectRoot(newRoot);
    }
}

Value ObjectHeader::getProp(Heap& heap, Rooted<Value>& key, InlineCacheSite* site,
                            const Value* receiver, bool* absentWitness) {
    (void)heap;
    const PropertyKey prop_name = PropertyKey::fromValue(key.get());
    if (!prop_name.valid()) {
        runtime::rtThrowTypeError("property key must be a string or a symbol");
        return Value::fromUndefined();
    }

    // A symbol key never reaches an inline cache, and that is a fact about the
    // COMPILER rather than a rule enforced here: an entry belongs to a property
    // site whose key is a compile-time constant, and the only syntax that can
    // produce a symbol key is a computed access, which has no site entry. So a
    // key-representation change cannot desynchronise the open-coded fast path
    // in generated code — it compares a shape pointer and nothing else, and a
    // shape that gained a symbol-keyed transition is a different pointer.
    InlineCache* ic = site ? site->find(shape) : nullptr;
    if (ic && ic->describesAbsent(shape)) return Value::fromUndefined();
    if (ic && ic->describes(shape)) {
        if (ic->isAccessor()) {
            uint32_t depth = ic->realDepth();
            ObjectHeader* holder = this;
            if (depth > 0) {
                bool crossedDictionary = false;
                holder = cachedProtoHolder(depth, crossedDictionary);
            }
            if (holder) {
                Value getter = holder->getSlot(ic->cached_slot);
                Rooted<Value> self{receiver ? *receiver : Value::fromObject(this)};
                if (getter.isObject() &&
                    getter.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
                    FunctionHeader* fn = getter.asObject<FunctionHeader>();
                    if (fn->code && fn->arity == 0) {
                        return Value(rtEnterJs(fn->code, fn->env_record.rawBits(), self.get().rawBits(), 0, nullptr));
                    }
                }
                return callGetter(getter, self);
            }
        } else {
            if (ic->cached_depth == 0) return getSlot(ic->cached_slot);
            bool crossedDictionary = false;
            ObjectHeader* holder = cachedProtoHolder(ic->cached_depth, crossedDictionary);
            if (holder) return holder->getSlot(ic->cached_slot);
            if (!crossedDictionary) {
                // The chain got shorter than the cache says, which the shape check
                // should have caught: the prototype lives on the shape, so it
                // cannot change without the shape changing.
                fatal("inline cache depth outruns the prototype chain (corrupt shape?)");
            }
        }
        // Fall through and look it up properly; the entry is refilled below,
        // or left alone if the answer is no longer cacheable.
    }

    // Own property first, then up the prototype chain. Nothing here
    // allocates until an accessor is found, so these raw pointers stay valid
    // for the whole walk — and the accessor branch stops using them.
    ObjectHeader* holder = this;
    for (uint32_t depth = 0; depth <= kMaxPrototypeDepth; ++depth) {
        PropertyInfo info;
        if (holder->shape && holder->shape->lookupProperty(prop_name, info)) {
            if (info.accessor) {
                bool crossedDictionary = false;
                if (site && shape && shape->receiverReadCacheable() &&
                    (depth == 0 || cachedProtoHolder(depth, crossedDictionary) == holder)) {
                    if (InlineCache* into = site->slotForInstall(shape)) {
                        into->fillAccessor(shape, info.slot, depth);
                        if (shape->isDictionary()) shape->dict->was_read_cached = true;
                    }
                }
                Rooted<Value> self{receiver ? *receiver : Value::fromObject(this)};
                Value getter = holder->getSlot(info.slot);
                if (getter.isObject() &&
                    getter.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
                    FunctionHeader* fn = getter.asObject<FunctionHeader>();
                    if (fn->code && fn->arity == 0) {
                        return Value(rtEnterJs(fn->code, fn->env_record.rawBits(), self.get().rawBits(), 0, nullptr));
                    }
                }
                return callGetter(getter, self);
            }
            bool crossedDictionary = false;
            if (site && shape && shape->receiverReadCacheable() &&
                (depth == 0 || cachedProtoHolder(depth, crossedDictionary) == holder)) {
                if (InlineCache* into = site->slotForInstall(shape)) {
                    into->fill(shape, info.slot, depth);
                    if (shape->isDictionary()) shape->dict->was_read_cached = true;
                }
            }
            return holder->getSlot(info.slot);
        }
        // One step up, with the two ways `protoAncestor` answers null told
        // apart: a prototype that is not an object is the chain's END, and
        // nothing having the key by then is what a negative entry records.
        // A link that is not a plain object is a walk that STOPPED, which
        // says nothing about whether the property exists.
        if (!holder->shape) return Value::fromUndefined();
        const Value proto = holder->shape->prototypeValue();
        if (!proto.isObject()) {
            // Found nowhere: a realm's addition to a frozen intrinsic on the
            // chain is where it would have been (intrinsic_additions.h). Not
            // cached either way, and no miss is witnessed.
            if (Value added; runtime::rtIntrinsicAdditionGet(this, prop_name, added)) return added;
            // The realm's global object: the host's named globals
            // (host_globals.h), whose absence is no fact about the shape.
            if (shape && prop_name.isString() && runtime::rtMaybeGlobalObjectShape(shape) &&
                rtRealmOfGlobal(Value::fromObject(this)) == rtCurrentRealm()) {
                return runtime::rtNamedGlobalLookup(runtime::rtUtf8Chars(prop_name.string())).value;
            }
            if (absentWitness) *absentWitness = true;
            return Value::fromUndefined();
        }
        auto* protoHdr = proto.asObject<HeapObjectHeader>();
        if (protoHdr->flags == ProxyHeader::kFlags) {
            // 10.1.8.1 step 3: `parent.[[Get]](P, Receiver)` — the rest of the
            // read belongs to the proxy's own [[Get]] (10.5.8), trap and all,
            // with the receiver the read started from. Nothing is cached:
            // a trap's answer is not a slot.
            const Value self = receiver ? *receiver : Value::fromObject(this);
            return runtime::rtProxyGet(proto, key.get(), self);
        }
        // A function's shape root is its statics chain (the base class),
        // which its own ladder walks (rt_prop_function.cpp).
        if (holder->header.flags != HeapKind::Function && runtime::rtIsExoticLink(proto)) {
            // The same step at a link whose members its shape does not hold:
            // an array's elements, a String wrapper's indices, ...
            // (rt_exotic_link.cpp). Nothing is cached past it.
            Rooted<Value> link{proto};
            Rooted<Value> self{receiver ? *receiver : Value::fromObject(this)};
            return runtime::rtLinkGet(link, key, self);
        }
        if (!HeapKind::shapeNamesPrototype(protoHdr->flags)) return Value::fromUndefined();
        holder = reinterpret_cast<ObjectHeader*>(protoHdr);
    }
    return runtime::rtThrowTypeError("prototype chain too deep (a cycle?)");
}

namespace {
// Is this add the one that shows the object to be a map keyed by ids
// (Shape::kIndexKeyedMapAfter)?
bool indexKeyedMapAdd(const Shape* shape, PropertyKey added) noexcept {
    if (shape->slotsUsedAfterAdd() <= Shape::kIndexKeyedMapAfter) return false;
    const StringHeader* s = added.string();
    if (s == nullptr || !s->isLatin1()) return false;
    uint32_t index = 0;
    return runtime::rtIsIntegerLikeKey(std::string_view(s->latin1Data(), s->getLength()), index);
}
}  // namespace

ObjectHeader* ObjectHeader::setProp(Heap& heap, NonMovingArena& arena, Rooted<Value>& key,
                                    Rooted<Value>& val, InlineCache* ic, bool enumerable,
                                    bool defineOwn, const Value* receiver, SetRefusal* refused,
                                    bool writable, bool configurable, InlineCacheSite* setSite) {
    const PropertyKey prop_name = PropertyKey::fromValue(key.get());
    if (!prop_name.valid()) {
        runtime::rtThrowTypeError("property key must be a string or a symbol");
        return this;
    }
    if (shape && runtime::rtMaybeGlobalObjectShape(shape)) {
        runtime::rtNoteGlobalObjectWrite(this, prop_name);
        // A definition may change a property's attributes in place, which
        // the cached bare-name writes (rt_global_cache.cpp) do not see.
        if (defineOwn) runtime::rtBumpGlobalReadEpoch();
    }

    InlineCache* hitIc = setSite ? setSite->findForSet(shape) : ic;

    // A set-site entry only ever describes an OWN DATA property of a
    // non-dictionary shape (below), so a shape match is a slot write with
    // nothing left to check.
    if (hitIc && hitIc->describesOwn(shape)) {
        setSlot(hitIc->cached_slot, val.get());
        return this;
    }

    if (hitIc && hitIc->isRealShape() && hitIc->describes(shape) && hitIc->isAccessor()) {
        uint32_t depth = hitIc->realDepth();
        ObjectHeader* holder = this;
        if (depth > 0) {
            bool crossedDictionary = false;
            holder = cachedProtoHolder(depth, crossedDictionary);
        }
        if (holder) {
            Value setter = holder->getSlot(hitIc->cached_slot + 1);
            Rooted<Value> live{Value::fromObject(this)};
            Rooted<Value> recv{receiver ? *receiver : live.get()};
            bool noSetter = false;
            callSetter(setter, recv, val, &noSetter);
            if (noSetter && refused) *refused = SetRefusal::NoSetter;
            return live.get().asObject<ObjectHeader>();
        }
    }

    // The shape-transition hit: the receiver is one property short of the
    // shape this site cached, and that missing property is this site's key —
    // which is what a constructor body's `this.x = x` is on every `new` after
    // the first. Taking the recorded transition skips the own-miss walk, the
    // inherited-setter walk and the transition scan, and each guard is one of
    // those walks' conclusions:
    //  - `cached_shape->parent == shape`: one add above the receiver, on the
    //    same chain (chains are immutable, so the fill-time layout still
    //    holds).
    //  - `slot_index == cached_slot`: the cached shape's OWN node is where
    //    the fill found this site's key — slots are unique along a chain, so
    //    this is the key-identity check — and `key.matches` restates it
    //    directly because a guard whose soundness is an inference deserves
    //    the direct form beside it.
    //  - the attribute bytes: an assignment creates an enumerable, writable,
    //    configurable DATA property; a node recording anything else belongs
    //    to a definition and must not be reused by one.
    //  - the epoch: the fill-time walk proved no inherited setter shadows
    //    this key. Every way one could have appeared since — an add to any
    //    marked-prototype shape, a dictionary define, a prototype swap —
    //    bumps the epoch, exactly the discipline the depth > 0 read entries
    //    already lean on.
    InlineCache* trIc = setSite ? &setSite->ways[0] : ic;
    if (trIc && trIc->isRealShape() && !trIc->isAccessor() && !trIc->isAbsent() &&
        trIc->realDepth() == 0 && shape && !shape->isDictionary() &&
        !trIc->cached_shape->repr_generalized &&
        slotReprFits(trIc->cached_shape->repr, val.get()) &&
        trIc->cached_shape->parent == shape &&
        trIc->cached_shape->slot_index == trIc->cached_slot &&
        trIc->cached_shape->enumerable && !trIc->cached_shape->accessor &&
        trIc->cached_shape->writable && trIc->cached_shape->configurable &&
        enumerable && writable && configurable &&
        trIc->cached_epoch == protoMutationEpoch() &&
        trIc->cached_shape->key.matches(prop_name)) {
        Shape* next = trIc->cached_shape;
        const uint32_t slot = trIc->cached_slot;
        // Same bump the slow path performs: if this object is somebody's
        // prototype, the add shadows what depth > 0 entries below it point at.
        if (shape->used_as_prototype) {
            bumpProtoMutationEpoch();
            runtime::rtNoteGlobalShapeChange(shape);
        }
        runtime::noteShapeLeave(shape, next, ShapeLeave::Add);
        noteHarvestBirth(next, val.get(), true);
        Rooted<Value> self{Value::fromObject(this)};
        ObjectHeader* live = ensureSlots(heap, self, slot + 1);
        live->shape = next;
        // Refill rather than leave alone: the bump above (or an epoch the
        // entry outlived) would otherwise expire an entry that has just
        // proven itself.
        if (!next->used_as_prototype) {
            trIc->fillForSet(next, slot);
        }
        live->setSlot(slot, val.get());
        return live;
    }

    PropertyInfo own;
    if (shape && shape->lookupProperty(prop_name, own)) {
        if (own.accessor) {
            if (defineOwn) {
                // CreateDataProperty over an accessor: the pair goes and the
                // name keeps its place with a data slot, which a transition
                // tree cannot say and a dictionary can.
                if (!own.configurable) {
                    runtime::rtThrowTypeError("Cannot redefine property: a getter or setter that is not configurable");
                    return this;
                }
                if (shape && runtime::rtMaybeGlobalObjectShape(shape)) runtime::rtBumpGlobalReadEpoch();
                Rooted<Value> self{Value::fromObject(this)};
                toDictionary(arena, self);
                uint32_t slot = 0;
                ObjectHeader* live = dictDefine(heap, arena, self, PropertyKey::fromValue(key.get()), enumerable,
                                                /*accessor=*/false, slot, configurable);
                live->setSlot(slot, val.get());
                live->shape->dict->find(PropertyKey::fromValue(key.get()))->writable = writable;
                return live;
            }
            if ((setSite || ic) && !shape->isDictionary()) {
                InlineCache* dst = setSite ? setSite->slotForSetInstall(shape) : ic;
                dst->fillAccessor(shape, own.slot, /*depth=*/0);
            }
            Rooted<Value> live{Value::fromObject(this)};
            Rooted<Value> recv{receiver ? *receiver : live.get()};
            bool noSetter = false;
            callSetter(getSlot(own.slot + 1), recv, val, &noSetter);
            if (noSetter && refused) *refused = SetRefusal::NoSetter;
            return live.get().asObject<ObjectHeader>();
        }
        // A non-writable own property discards the write in sloppy mode
        // (10.1.9.2 -> 10.1.6.3 returns false, and 13.15.2 PutValue only throws
        // for a STRICT reference — the same reading given to a getter-only
        // property). Reachable only through `Object.defineProperty` or
        // `Object.freeze`, both of which put the object in dictionary mode, so
        // the IC fill below is already unreachable for it — but the guard is
        // written here rather than inferred from that, because "the cache
        // happens to miss" is not a reason a write is discarded.
        if (!own.writable) {
            // `Math.random` and `Date.now` take the write for the current
            // realm (rt_replaceable_builtins.h).
            {
                Rooted<Value> live{Value::fromObject(this)};
                if (runtime::rtReplaceBuiltinOnWrite(this, prop_name, val.get())) {
                    return live.get().asObject<ObjectHeader>();
                }
            }
            if (refused) *refused = SetRefusal::NotWritable;
            return this;
        }
        // A prototype's shape is never cached for a store: generated code's
        // inline store would overwrite a method without the epoch moving
        // (Shape::markObjectAsPrototype). Every such write lands here instead.
        if ((setSite || ic) && (!shape->isDictionary() || shape->sealedWriteCacheable()) &&
            !shape->used_as_prototype) {
            if (InlineCache* dst = setSite ? setSite->slotForSetInstall(shape) : ic) {
                dst->fillForStore(shape, own.slot);
            }
        }
        notePrototypeSlotOverwrite(own.slot);
        setSlot(own.slot, val.get());
        return this;
    }

    // No own property. An assignment then walks the prototype chain looking
    // for an ACCESSOR to run (ECMA-262 10.1.9.2): an inherited setter takes
    // the write, an inherited data property is merely shadowed by the new own
    // one. Before accessors existed this walk could be skipped outright,
    // which is why the write path used to say it never walked.
    if (!defineOwn) {
        ObjectHeader* holder = this;
        for (uint32_t depth = 1; depth <= kMaxPrototypeDepth; ++depth) {
            // A PROXY link takes the rest of the write: 10.1.9.1 step 2.c is
            // `parent.[[Set]](P, V, Receiver)`, which is the proxy's own
            // [[Set]] (10.5.9) — its trap, or the forward that hands the
            // write back to the receiver as a definition. A false answer is
            // the refusal 13.15.2 spends as strict code's TypeError.
            if (holder->shape) {
                const Value parent = holder->shape->prototypeValue();
                if (parent.isObject() &&
                    parent.asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
                    Rooted<Value> live{Value::fromObject(this)};
                    Rooted<Value> recv{receiver ? *receiver : live.get()};
                    const bool ok = runtime::rtProxySet(parent, key.get(), val.get(),
                                                        /*strict=*/false, recv.get());
                    // A trap that throws never returns here; a false is the
                    // trap's refusal, for the caller to report.
                    if (!ok && refused) {
                        *refused = SetRefusal::TrapRefused;
                    }
                    return live.get().asObject<ObjectHeader>();
                }
                // The same step at a link whose members its shape does not
                // hold (rt_exotic_link.cpp): its setter runs, its read-only
                // property refuses, or the write becomes this object's own
                // property — defined with no cache, since a cached add would
                // not see the link's elements change.
                if (parent.isObject() && holder->header.flags != HeapKind::Function &&
                    runtime::rtIsExoticLink(parent)) {
                    Rooted<Value> live{Value::fromObject(this)};
                    Rooted<Value> recv{receiver ? *receiver : live.get()};
                    Rooted<Value> link{parent};
                    bool addOwn = false;
                    const SetRefusal why = runtime::rtLinkSet(link, key, val, recv, addOwn);
                    if (!addOwn) {
                        if (why != SetRefusal::None && refused) *refused = why;
                        return live.get().asObject<ObjectHeader>();
                    }
                    return live.get().asObject<ObjectHeader>()->setProp(
                        heap, arena, key, val, /*ic=*/nullptr, enumerable, /*defineOwn=*/true,
                        receiver, refused, writable, configurable, /*setSite=*/nullptr);
                }
            }
            holder = holder->protoAncestor(1);
            if (!holder) break;
            PropertyInfo info;
            if (!holder->shape || !holder->shape->lookupProperty(prop_name, info)) continue;
            if (!info.accessor) {
                // 10.1.9.2 step 2: an inherited NON-WRITABLE data property
                // refuses the write outright. It does not merely fail to be
                // shadowed — OrdinarySetWithOwnDescriptor reaches step 2.a with
                // the PARENT's descriptor and returns false there, so no own
                // property is created and a strict assignment throws. A
                // WRITABLE one is shadowed by the own property created below,
                // which is the case this loop used to be the whole of.
                //
                // Except where the holder is a HARDENED intrinsic (lockdown.h):
                // there the write defines the receiver's own property, the
                // override-mistake fix. The holder is never `this` here — an
                // own property was answered above — so the intrinsic itself
                // still refuses every write.
                if (!info.writable && !(holder->shape->isDictionary() &&
                                        holder->shape->dict->hardened)) {
                    if (refused) *refused = SetRefusal::NotWritable;
                    return this;
                }
                break;
            }
            bool crossedDictionary = false;
            if ((setSite || ic) && shape && !shape->isDictionary() &&
                cachedProtoHolder(depth, crossedDictionary) == holder) {
                InlineCache* dst = setSite ? setSite->slotForSetInstall(shape) : ic;
                dst->fillAccessor(shape, info.slot, depth);
            }
            Rooted<Value> live{Value::fromObject(this)};
            Rooted<Value> recv{receiver ? *receiver : live.get()};
            bool noSetter = false;
            callSetter(holder->getSlot(info.slot + 1), recv, val, &noSetter);
            if (noSetter && refused) *refused = SetRefusal::NoSetter;
            return live.get().asObject<ObjectHeader>();
        }
    }

    // A frozen or sealed object adds nothing (10.1.9.2 step 3 -> 10.1.6.3
    // step 2.b), silently, for the same sloppy-mode reason a non-writable
    // property discards its write.
    if (shape->isDictionary() && !shape->dict->extensible) {
        // A frozen intrinsic takes the key as the realm's addition
        // (intrinsic_additions.h).
        if (runtime::rtIntrinsicAdditionSet(this, PropertyKey::fromValue(key.get()), val.get())) return this;
        if (refused) *refused = SetRefusal::NotExtensible;
        return this;
    }

    // There is no rule here about what a key is SPELLED like, and there must not
    // be one. A symbol key is enumerable (10.1.9.2 -> 7.3.5 CreateDataProperty:
    // `enumerable: true`) and is absent from `Object.keys` and `for-in` because
    // those are defined over string keys, not because it is hidden — so forcing
    // one non-enumerable would make `Object.assign` and `{ ...o }` drop
    // symbol-keyed properties 10.1.9.2 requires them to copy. And the state the
    // runtime's iterator objects carry is not a property at all now
    // (`ObjectHeader::internalSlot`), so nothing needs a reserved prefix either.

    // Create the own property: a shape transition, or an entry in the
    // dictionary once one delete has made the chain unusable. Both may grow
    // the overflow block, which allocates and can move this object — operate
    // through a root from here on.
    Rooted<Value> self{Value::fromObject(this)};
    uint32_t new_slot = 0;
    ObjectHeader* live = nullptr;
    // Past the threshold the object is a MAP the program keys by id, and the
    // transition tree is the wrong structure for it: every lookup that misses
    // its cache walks a chain as long as the key count. The table it moves to
    // is hashed (dictionary.h), and the move is one-way, exactly as a delete's.
    // The same move for a computed key the transition tree will not grow for
    // (Shape::refusesNewTransition): a map keyed by names nobody else has.
    if (!shape->isDictionary() && (shape->slotsUsedAfterAdd() > Shape::kDictionaryThreshold ||
                                   shape->refusesNewTransition(prop_name) ||
                                   indexKeyedMapAdd(shape, prop_name))) {
        runtime::ShapeLeaveReason why(ShapeLeave::Threshold);
        toDictionary(arena, self);
    }
    if (self.get().asObject<ObjectHeader>()->shape->isDictionary()) {
        live = dictAddAbsent(heap, arena, self, prop_name, enumerable, writable, configurable,
                             new_slot);
    } else {
        // If this object is somebody's prototype, the property just created
        // shadows whatever the depth > 0 entries below it point at, and their
        // receivers' shapes are untouched — so those entries have to miss. One
        // load and a not-taken branch for every other add, which is what keeps
        // `new Point(x, y)` in a loop from invalidating the whole program's
        // proto caches.
        if (shape->used_as_prototype) {
            bumpProtoMutationEpoch();
            runtime::rtNoteGlobalShapeChange(shape);
        }
        Shape* next_shape = shape->addProperty(
            arena, heap, key, new_slot, enumerable, /*is_accessor=*/false, writable, configurable,
            desiredSlotRepr(prop_name, val.get(), enumerable, /*accessor=*/false, writable,
                            configurable));
        runtime::noteShapeLeave(shape, next_shape, ShapeLeave::Add);
        noteHarvestBirth(next_shape, val.get(), enumerable && writable && configurable);
        live = ensureSlots(heap, self, new_slot + 1);
        live->shape = next_shape;
        // A set-site entry is what generated code's inline store paths consume,
        // and those store the value's bits with no question asked about the
        // slot — unless the entry SAYS the slot is an f64 one, which is what
        // the flag is for: the arm then tests the value for Number and misses
        // to here when it is not, where `setSlot` below generalizes the slot
        // and the next fill hands back an ordinary entry.
        if ((setSite || ic) && !next_shape->used_as_prototype) {
            InlineCache* dst = setSite ? setSite->slotForSetTransition(next_shape) : ic;
            dst->fillForSet(next_shape, new_slot);
        }
    }
    live->setSlot(new_slot, val.get());
    if (const auto watch = runtime::g_hostPropertyWatch.load(std::memory_order_relaxed);
        watch && !defineOwn && live->internalSlotCount() != 0 && runtime::rtIsHandle(self.get())) [[unlikely]] {
        watch(self, key);
        return self.get().asObject<ObjectHeader>();
    }
    return live;
}

}  // namespace bronze
