// `for-in`, as a snapshot of the keys it will visit.
//
// The list is built ONCE, before the first iteration, and the loop then walks
// it like any other array. That is what makes the loop itself nothing more
// than for-of's index walk, and it is also the answer to the one question
// ECMA-262 deliberately leaves open: a property added during the enumeration
// may or may not be visited (14.7.5.6 note), so bronze visits the keys that
// existed when the loop began and says so.
//
// A key DELETED before the loop reaches it is not visited (14.7.5.9), and that
// is the one thing a snapshot cannot know by itself. The loop compares the
// thread's for_in_epoch, which moves on every removal of a dictionary entry
// and every prototype-mutation bump (object.h, noteForInKeyRemoved), with the
// epoch the snapshot was taken at (`forin.guard` / `forin.same`, lower_iter_loop.cpp): equal,
// and nothing anywhere has lost a key since, so the key is visited without a
// question — one load and one compare an iteration. Otherwise, and for every
// key of a receiver whose keys can go without that count moving (arrays,
// typed arrays, proxies), `bronze_for_in_live` asks the chain for the key.
//
// What the walk collects is own AND INHERITED enumerable string keys, level by
// level from the receiver up its prototype chain, each key visited once even
// where several levels define it. Per level the order is own-enumerable order:
// integer -like keys ascending, then the rest in insertion order.

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/iterator.h"
#include "runtime/object.h"
#include "runtime/builtin_object.h"
#include "runtime/exception.h"
#include "runtime/profile.h"
#include "runtime/namespace.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/typed_array.h"
#include "runtime/tls_block.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

// A cycle in a prototype chain would hang the enumeration rather than crash
// it, exactly as the property path's own walk would; bounded, and named.
constexpr uint32_t kMaxPrototypeDepth = 1000;

bool alreadySeen(const StringKeyList& seen, const StringHeader* key) {
    for (const StringHeader* s : seen) {
        if (s->equals(*key)) return true;
    }
    return false;
}

// The receivers whose own enumerable properties are their INDICES and nothing
// else: an array, a typed array and a string. `length` is not among them —
// it is a non-enumerable own property in the language, and bronze stores it
// outside the shape system entirely, so it could not be enumerated by
// accident. Returns false for anything that is not one of the three.
bool indexedLength(Value v, uint32_t& outLength) {
    if (v.isString()) {
        outLength = v.asString<StringHeader>()->getLength();
        return true;
    }
    if (!v.isObject()) return false;
    if (Value data; rtStringWrapperData(v, data)) {
        outLength = data.asString<StringHeader>()->getLength();
        return true;
    }
    HeapObjectHeader* hdr = v.asObject<HeapObjectHeader>();
    if (hdr->flags == HeapKind::Array) {
        outLength = reinterpret_cast<ArrayHeader*>(hdr)->length;
        return true;
    }
    if (hdr->flags == TypedArrayHeader::kFlags) {
        outLength = reinterpret_cast<TypedArrayHeader*>(hdr)->length;
        return true;
    }
    return false;
}

// The object a receiver's named properties live on: itself, for an ordinary
// object or a function (whose statics are its own shape's). Null when the
// receiver keeps no named properties this walk reads.
ObjectHeader* namedPropertyHolder(Value v) {
    if (!v.isObject()) return nullptr;
    HeapObjectHeader* hdr = v.asObject<HeapObjectHeader>();
    if (HeapKind::shapeNamesPrototype(hdr->flags) || hdr->flags == HeapKind::Function) {
        return reinterpret_cast<ObjectHeader*>(hdr);
    }
    return nullptr;
}

// The next link of the walk, of any kind: a function's is its statics root
// (the base class, `extends` set it) and, where that ends, its [[Prototype]]
// (`FunctionHeader::parent`, %Function.prototype% for an ordinary function);
// any other holder's is its shape's root.
Value rawNextLink(const ObjectHeader* holder) {
    if (!holder->shape) return Value::fromNull();
    const Value root = holder->shape->prototypeValue();
    if (holder->header.flags == HeapKind::Function && !root.isObject()) {
        return reinterpret_cast<const FunctionHeader*>(holder)->parent;
    }
    return root;
}

// Whether the walk reads a link's keys off its shape: an ordinary object or a
// function.
bool ordinaryLink(uint16_t kind) {
    return HeapKind::shapeNamesPrototype(kind) || kind == HeapKind::Function;
}

// A level whose own keys its shape does not hold (rt_exotic_link.cpp): an
// array, a typed array, a String wrapper, a namespace. Its keys and their
// enumerability are asked of its internal methods, as a proxy's are. A
// function is not one here: its enumerable own keys are all statics, which
// its shape holds.
bool exoticLevel(Value level) {
    return level.isObject() && level.asObject<HeapObjectHeader>()->flags != HeapKind::Function &&
           rtAnswersOffShape(level);
}

// Is this key already in the first `count` elements of `list`? The string
// comparison the arena-key walk below does with `alreadySeen`, over HEAP
// strings instead — which is what a proxy level forces: a trap's key list is
// whatever the handler built, so there is no interned form to compare
// pointers with.
bool listHasKey(Rooted<Value>& list, uint32_t count, Value key) {
    StringHeader* wanted = key.asString<StringHeader>();
    for (uint32_t i = 0; i < count; ++i) {
        Value seen = list.get().asObject<ArrayHeader>()->getElem(i);
        if (seen.isString() && seen.asString<StringHeader>()->equals(*wanted)) return true;
    }
    return false;
}

// Does the chain above `holder` pass through a Proxy? The plain walk in
// `bronze_for_in_keys` reads shape keys and stops at any link that has no
// shape, which for a proxy link would silently drop everything the proxy (and
// whatever is above it) contributes. Asked before that walk so the receiver
// takes the trap-driven walk instead.
bool chainHasProxyLink(const ObjectHeader* holder) {
    for (uint32_t depth = 0; depth <= kMaxPrototypeDepth && holder != nullptr; ++depth) {
        const Value proto = rawNextLink(holder);
        if (!proto.isObject()) return false;
        const auto* hdr = proto.asObject<HeapObjectHeader>();
        if (hdr->flags == ProxyHeader::kFlags) return true;
        // So does an exotic link: the shape walk would miss its elements.
        // (The gated test: this runs ahead of the enumeration cache.)
        if (hdr->flags != HeapKind::Function && rtIsExoticLink(proto)) return true;
        if (!ordinaryLink(hdr->flags)) return false;
        holder = reinterpret_cast<const ObjectHeader*>(hdr);
    }
    return false;
}

// The next link of an ordinary level: its shape's prototype whatever kind it
// is, because a Proxy there is a level of this walk rather than its end.
Value nextLinkOf(ObjectHeader* holder) {
    const Value proto = rawNextLink(holder);
    if (!proto.isObject()) return Value::fromNull();
    const uint16_t kind = proto.asObject<HeapObjectHeader>()->flags;
    if (kind == ProxyHeader::kFlags || ordinaryLink(kind) || exoticLevel(proto)) return proto;
    return Value::fromNull();
}

// The string keys of `holder` and every ordinary link above it, nearest level
// first, each name once. Shape keys and dictionary keys, which never move and
// which the lists root (key_list.h), so the walk allocates nothing and no raw
// pointer here has to survive a collection.
void collectChainStringKeys(ObjectHeader* holder, StringKeyList& keys) {
    // Every own name a level reports, enumerable or not: 14.7.5.6's `visited`
    // set, which is what lets a NON-enumerable own property shadow an
    // enumerable inherited one of the same name (proxyChainForInKeys below
    // keeps the same two lists for the same reason).
    StringKeyList visited;
    for (uint32_t depth = 0; depth <= kMaxPrototypeDepth && holder != nullptr; ++depth) {
        // String keys only: 14.7.5.6 EnumerateObjectProperties yields
        // property names, and a symbol key is not one. It is the same filter
        // `Object.keys` applies, asked in the same place, so the two cannot
        // disagree about what a `for-in` visits.
        for (StringHeader* key : rtOwnStringKeysOrdered(holder, /*enumerableOnly=*/false)) {
            // A key redefined further up the chain is visited once, at the
            // level nearest the receiver — the level whose value a read would
            // find (ECMA-262 14.7.5.6).
            if (alreadySeen(visited, key)) continue;
            visited.push_back(key);
            PropertyInfo info;
            if (holder->shape != nullptr &&
                holder->shape->lookupProperty(PropertyKey::forString(key), info) && info.enumerable) {
                keys.push_back(key);
            }
        }
        if (depth == kMaxPrototypeDepth) rtThrowTypeError("prototype chain too deep (a cycle?)");
        const Value next = rawNextLink(holder);
        holder = next.isObject() && ordinaryLink(next.asObject<HeapObjectHeader>()->flags)
                     ? next.asObject<ObjectHeader>()
                     : nullptr;
    }
}

// 14.7.5.6 EnumerateObjectProperties spelled out over the INTERNAL METHODS,
// for a chain that has a Proxy or an exotic link somewhere in it.
//
// The ordinary walk in `bronze_for_in_keys` reads shape keys directly, which
// is both faster and impossible here: a proxy's own keys are the `ownKeys`
// trap's answer and its enumerability is the `getOwnPropertyDescriptor`
// trap's, so each level is calls into user code that allocate and can throw.
//
// The walk asks in the order a program can observe. 14.7.5.6 leaves it
// unspecified, and V8 collects the whole chain's keys first — `ownKeys` then
// `getPrototypeOf`, level by level — and asks `getOwnPropertyDescriptor` of a
// proxy's key only when the loop reaches it (bronze_for_in_live below, which
// every key of such a chain goes through), so a handler that logs its traps
// sees `ownKeys, getPrototypeOf`, then one descriptor per iteration between
// the bodies. bronze asks in that order so the same program logs the same
// thing; a proxy level's keys are listed here unfiltered.
//
// Phase two keeps TWO lists. The specification's `visited` set records every
// own string key a level reports, enumerable or not, and only the enumerable
// ones are yielded — so a non-enumerable own property SHADOWS an inherited
// enumerable one of the same name rather than being skipped past. Collapsing
// the two into one list would let the inherited one through.
uint64_t proxyChainForInKeys(Value receiver) {
    // Rooted FIRST: every array below is an allocation, and the receiver is
    // a raw Value that a collection would leave pointing into from-space.
    Rooted<Value> level{receiver};
    // Phase one's record, one entry per level: the level object and its own
    // key list live in two rooted arrays (a Rooted<> is a shadow-stack slot,
    // so a vector of them could not be reallocated), and the per-key
    // enumerability of an ORDINARY level rides alongside, read off the shape
    // at the same moment as the key. A proxy level's entry is empty: its
    // answer is the `getOwnPropertyDescriptor` trap's, asked per iteration.
    // An exotic level's (an array, a typed array, a String wrapper:
    // rt_exotic_link.cpp) is read off its own descriptors as the keys are
    // listed, which runs no user code.
    Rooted<Value> levelKeyLists{Value(bronze_create_array(0))};
    std::vector<std::vector<bool>> levelEnumerability;
    std::vector<bool> levelAsked;
    uint32_t levelCount = 0;
    Rooted<Value> out{Value(bronze_create_array(0))};
    for (uint32_t depth = 0; depth <= kMaxPrototypeDepth; ++depth) {
        if (!level.get().isObject()) break;
        const bool isProxy =
            level.get().asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags;
        if (isProxy) {
            Rooted<Value> keys{rtProxyOwnKeys(level.get())};
            levelKeyLists.get().asObject<ArrayHeader>()->setElem(rtHeap(), levelCount, keys);
            levelEnumerability.emplace_back();
            levelAsked.push_back(true);
            ++levelCount;
            Value proto = rtProxyGetPrototypeOf(level.get());
            level.set(proto);
            continue;
        }
        // An exotic level (an array, a typed array, a String wrapper): its
        // own names, indices first (6.1.7.1), each one's enumerability read
        // off its own descriptor.
        if (exoticLevel(level.get())) {
            const uint64_t call[1] = {level.get().rawBits()};
            Rooted<Value> keys{Value(rtObjectGetOwnPropertyNames(0, 0, 1, call))};
            const uint32_t keyCount = keys.get().asObject<ArrayHeader>()->length;
            std::vector<bool> levelEnumerable(keyCount, false);
            for (uint32_t ki = 0; ki < keyCount; ++ki) {
                OwnPropertyDetail found;
                levelEnumerable[ki] = rtOwnPropertyOf(level, keys.get().asObject<ArrayHeader>()->getElem(ki), found) &&
                                      found.enumerable;
            }
            levelKeyLists.get().asObject<ArrayHeader>()->setElem(rtHeap(), levelCount, keys);
            levelEnumerability.push_back(std::move(levelEnumerable));
            levelAsked.push_back(false);
            ++levelCount;
            const uint64_t protoCall[1] = {level.get().rawBits()};
            level.set(Value(objectGetPrototypeOf(0, 0, 1, protoCall)));
            continue;
        }
        // An ordinary level. Its keys are read straight off the shapes, which
        // is the walk `bronze_for_in_keys` takes for a receiver with no proxy
        // in it — asked here for both enumerabilities so the shadowing rule
        // above still holds across the boundary. Keys and flags are read
        // before a single allocation, which is what lets `holder` stay a raw
        // pointer; the list roots the keys across the allocations after.
        ObjectHeader* holder = namedPropertyHolder(level.get());
        if (!holder) break;
        const StringKeyList levelKeys =
            rtOwnStringKeysOrdered(holder, /*enumerableOnly=*/false);
        std::vector<bool> levelEnumerable;
        levelEnumerable.reserve(levelKeys.size());
        for (StringHeader* key : levelKeys) {
            PropertyInfo info;
            levelEnumerable.push_back(
                holder->shape != nullptr &&
                holder->shape->lookupProperty(PropertyKey::forString(key), info) &&
                info.enumerable);
        }
        Rooted<Value> next{nextLinkOf(holder)};
        Rooted<Value> keys{Value(bronze_create_array(static_cast<uint32_t>(levelKeys.size())))};
        for (size_t i = 0; i < levelKeys.size(); ++i) {
            Rooted<Value> copy{rtKeyAsValue(levelKeys[i])};
            keys.get().asObject<ArrayHeader>()->setElem(rtHeap(), static_cast<uint32_t>(i), copy);
        }
        levelKeyLists.get().asObject<ArrayHeader>()->setElem(rtHeap(), levelCount, keys);
        levelEnumerability.push_back(std::move(levelEnumerable));
        levelAsked.push_back(false);
        ++levelCount;
        level.set(next.get());
    }

    Rooted<Value> visited{Value(bronze_create_array(0))};
    uint32_t seenCount = 0;
    uint32_t at = 0;
    for (uint32_t li = 0; li < levelCount; ++li) {
        Rooted<Value> keys{levelKeyLists.get().asObject<ArrayHeader>()->getElem(li)};
        const uint32_t keyCount = keys.get().asObject<ArrayHeader>()->length;
        for (uint32_t ki = 0; ki < keyCount; ++ki) {
            Rooted<Value> key{keys.get().asObject<ArrayHeader>()->getElem(ki)};
            // A symbol key is not a property NAME, and 14.7.5.6 yields names.
            if (!key.get().isString()) continue;
            if (listHasKey(visited, seenCount, key.get())) continue;
            visited.get().asObject<ArrayHeader>()->setElem(rtHeap(), seenCount++, key);
            // A proxy level's key is listed whatever it is: whether it is
            // enumerable is the `getOwnPropertyDescriptor` trap's answer,
            // asked when the loop reaches the key (bronze_for_in_live), not
            // here — V8 asks it then, between one iteration's body and the
            // next, and a handler that logs sees that order.
            if (!levelAsked[li] && !levelEnumerability[li][ki]) continue;
            out.get().asObject<ArrayHeader>()->setElem(rtHeap(), at++, key);
        }
    }
    return out.get().rawBits();
}

// An empty array, which is what a nullish receiver enumerates: ECMA-262
// 14.7.5.5 returns an empty completion for null and undefined rather than
// throwing, and a program that writes `for (const k in maybe)` depends on it.
uint64_t emptyKeyArray() {
    ArrayHeader* arr = ArrayHeader::create(rtHeap(), 4);
    arr->length = 0;
    return Value::fromObject(arr).rawBits();
}

// ---- the shape-keyed enumeration cache -------------------------------------
//
// A `for-in` over a plain-object chain answers a question that is a pure
// function of (holder shape, prototype-mutation epoch) whenever the chain is
// one the IC machinery can already vouch for: the shape pins the holder's own
// enumerable keys AND its prototype (a Shape carries its chain root), the
// epoch moves on every way a key can appear on a marked chain — an add to any
// marked-prototype shape, a dictionary define, a prototype swap — and
// `chainIsCacheable` (the ABSENT entry's own witness, runtime/object.cpp)
// proves at probe time that no link has since been demoted to a dictionary,
// which is what a DELETE on a prototype does. So the guard is exactly the
// negative-entry validity condition, asked of the holder: same shape, same
// epoch, chain still provable.
//
// What the cache holds is the ordered key LIST — arena-interned StringHeader
// pointers, immortal and non-moving — so the entry contains no heap pointer at
// all and the collector never needs to know the cache exists. Only a chain of
// transition nodes and FROZEN dictionaries is cached (chainIsCacheable), and
// both keep arena keys: a dictionary's heap keys move to the arena when it
// freezes (integrity.cpp), which is what lets a plain vector hold them here. A hit skips the
// chain walk, the per-level key-vector allocations, and the O(keys^2)
// cross-level dedup that made three.js's per-mesh-per-frame enumerations (1.8M
// a run on `many_meshes`) the third-largest helper cost. The result ARRAY is
// cached as well, under the same guard, by ArrayCache below.
struct EnumCacheEntry {
    uint64_t epoch = 0;
    std::vector<StringHeader*> keys;
};

std::unordered_map<Shape*, EnumCacheEntry>& enumCache() {
    static thread_local std::unordered_map<Shape*, EnumCacheEntry> cache;
    return cache;
}

// The result ARRAYS of the most recent shapes, direct-mapped: V8's enum cache,
// which hands a for-in over a same-shape object the array the last one built.
// It may, because the array never reaches the program: a for-in's key array
// is only ever the target of the loop's own iteration record (lower_iter_loop,
// lowerForInStmt), which reads it and nothing else, and every other caller of
// bronze_for_in_keys's array (Object.keys and friends) has its own entry
// point. A for-in that ran into a frozen-in-place array would see exactly the
// keys a fresh build gives, since the entry is valid under the key list's own
// guard (shape, epoch, chain provable).
//
// The slots are visited with the thread's runtime tables (rt_state.cpp,
// rtVisitForInArrayRoots), and the table is FIXED so a collection visits
// kSlots words however many shapes a program enumerates (an unbounded map of
// arrays would cost every minor collection a walk). It is emptied when the
// thread's heap is made, so it never holds another heap's arrays.
struct ArrayCache {
    static constexpr uint32_t kSlots = 64;
    struct Slot {
        Shape* shape = nullptr;
        uint64_t epoch = 0;
        Value array = Value::fromUndefined();
    };
    Slot slots[kSlots];

    static uint32_t indexOf(const Shape* shape) noexcept {
        return static_cast<uint32_t>((reinterpret_cast<uintptr_t>(shape) * 0x9E3779B97F4A7C15ull) >> 58);
    }
};
static_assert(ArrayCache::kSlots == 64, "indexOf takes the hash's top six bits");

thread_local ArrayCache t_arrayCache;

ArrayCache& arrayCache() { return t_arrayCache; }

// The result array for a key list: the arena keys THEMSELVES, for the same
// identity-latch reason the walk's own foot states below.
template <typename List>
uint64_t keyListToArray(const List& keys) {
    const auto total = static_cast<uint32_t>(keys.size());
    Rooted<Value> out{Value::fromObject(ArrayHeader::create(rtHeap(), total ? total : 4))};
    uint32_t at = 0;
    for (StringHeader* key : keys) {
        Rooted<Value> keyVal{rtKeyAsValue(key)};
        out.get().asObject<ArrayHeader>()->setElem(rtHeap(), at++, keyVal);
    }
    return out.get().rawBits();
}

// Puts a fresh for-in array in its shape's slot and returns it. The epoch is
// the one its keys were collected (or found) at: building the array allocates
// but runs no user code, so nothing could have moved it since.
uint64_t cacheArray(Shape* shape, uint64_t epoch, uint64_t array) {
    ArrayCache::Slot& slot = arrayCache().slots[ArrayCache::indexOf(shape)];
    slot.shape = shape;
    slot.epoch = epoch;
    slot.array = Value(array);
    return array;
}

// The for-in ITERATION RECORD, reused. A for-in lowers to the key array this
// file builds, then `iter.open` over it, steps, and exhausts — and the record
// that walk needs is the only thing a for-in over a cached shape still
// allocated (three.js: one per draw, `for (name in programAttributes)`).
//
// What makes reuse sound is when a for-in record is dead, which is a fact
// about the lowering (lower_iter_loop.cpp): its record is read by the loop's
// own `iter.step` / `iter.value` and by the `iter.close` of a break, a return
// or a throw out of the BODY; the step that answers `done` branches to the
// loop's exit, where nothing names the record again. So the step that
// exhausts it is its last use, and that is where it comes back here. A record
// a break abandoned is never done and is simply garbage, as before.
//
// Only a record opened over the array `bronze_for_in_keys` JUST returned is
// one of these: `t_forInFresh` holds that array (the open is the very next
// instruction the lowering emits), the open takes it, and the record carries
// kForInMark in `nextFn`, a word the Array kind never reads. No other
// iteration — a for-of or a destructuring, whose records can be stepped after
// `done` — ever gets the mark, because none of them sees a for-in key array:
// the array never reaches the program.
//
// The stash and the pool are roots (rtVisitForInArrayRoots), so both follow a
// collection; a pool of four covers nesting, and a deeper one allocates.
constexpr uint64_t kForInMark = BRONZE_ABI_TRUE_BITS;
constexpr uint32_t kForInPoolSize = 4;
thread_local Value t_forInFresh = Value::fromUndefined();
thread_local Value t_forInPool[kForInPoolSize] = {Value::fromUndefined(), Value::fromUndefined(),
                                                  Value::fromUndefined(), Value::fromUndefined()};
thread_local uint32_t t_forInPoolCount = 0;

}  // namespace

Value rtOpenForInRecord(Value source) {
    if (!source.isObject() || source.rawBits() != t_forInFresh.rawBits()) {
        return Value::fromUndefined();
    }
    t_forInFresh = Value::fromUndefined();
    IterRecordHeader* rec = nullptr;
    if (t_forInPoolCount > 0) {
        Value& pooled = t_forInPool[--t_forInPoolCount];
        rec = pooled.asObject<IterRecordHeader>();
        pooled = Value::fromUndefined();
        rec->current = Value::fromUndefined();
        rec->cursor = Value::fromDouble(0.0);
        rec->done = Value::fromBool(false);
    } else {
        Rooted<Value> src{source};
        rec = IterRecordHeader::create(rtHeap(), IterRecordHeader::Array);
        source = src.get();
    }
    rec->nextFn = Value(kForInMark);
    rec->target = source;
    return Value::fromObject(rec);
}

void rtReleaseForInRecord(Value record) {
    auto* rec = record.asObject<IterRecordHeader>();
    if (rec->nextFn.rawBits() != kForInMark || t_forInPoolCount == kForInPoolSize) return;
    rec->nextFn = Value::fromUndefined();
    rec->target = Value::fromUndefined();
    t_forInPool[t_forInPoolCount++] = record;
}

void rtVisitForInArrayRoots(const Heap::RootVisitor& visit) {
    for (auto& slot : t_arrayCache.slots) visit(slot.array);
    visit(t_forInFresh);
    for (uint32_t i = 0; i < t_forInPoolCount; ++i) visit(t_forInPool[i]);
    rtVisitObjectKeysCacheRoots(visit);
}

void rtResetForInArrayCache() {
    for (auto& slot : t_arrayCache.slots) slot = ArrayCache::Slot{};
    t_forInFresh = Value::fromUndefined();
    for (Value& pooled : t_forInPool) pooled = Value::fromUndefined();
    t_forInPoolCount = 0;
    rtResetObjectKeysCache();
}

namespace {

// `askEachKey` is set for a receiver whose keys can go without a removal
// noteForInKeyRemoved counts: an array (a hole, `pop`, a shorter `length`,
// some of them inline in generated code), a typed array (its buffer shrinks)
// and any chain with a proxy on it (its traps answer, and V8 asks them).
uint64_t forInKeys(uint64_t objBits, bool& askEachKey) {
    askEachKey = false;
    Value v(objBits);
    // The common receiver first: a BARE plain object (no internal slots, so
    // not a Map, a Set or a String wrapper, and its own named-property
    // holder) whose shape's array is cached at the current epoch. Every
    // question the walk below asks before its own probe of this slot is one
    // the fill already answered for this shape — no index keys, no proxy
    // link, a cacheable chain — and nothing can change those answers without
    // moving the shape or the epoch. three.js's `for (name in
    // programAttributes)` runs once a draw.
    if (v.isObject() && v.asObject<HeapObjectHeader>()->flags == BRONZE_ABI_OBJ_FLAGS_PLAIN) {
        const auto* obj = v.asObject<ObjectHeader>();
        if (obj->isBarePlain()) {
            const ArrayCache::Slot& cached = arrayCache().slots[ArrayCache::indexOf(obj->shape)];
            if (cached.shape == obj->shape && cached.epoch == protoMutationEpoch()) {
                return cached.array.rawBits();
            }
        }
    }
    if (v.isNull() || v.isUndefined()) return emptyKeyArray();

    uint32_t indexCount = 0;
    if (indexedLength(v, indexCount)) {
        // Nothing in this branch reads a shape, so nothing allocated below can
        // invalidate it; the source is rooted anyway, because the array of
        // digit strings is built one allocation at a time.
        Rooted<Value> src{v};
        // A wrapper or a view below a proxy or an exotic link: the walk over
        // internal methods takes the whole chain. (An array asks below.)
        if (v.isObject() && HeapKind::shapeNamesPrototype(v.asObject<HeapObjectHeader>()->flags) &&
            chainHasProxyLink(v.asObject<ObjectHeader>())) {
            askEachKey = true;
            return proxyChainForInKeys(v);
        }
        // Which of the three this receiver is, asked once. An array is the only
        // one that can have a HOLE — an index a `delete` turned into one is no
        // longer an own property, so the enumeration skips it (14.7.5.6 visits
        // own keys, and a hole is not one), and the result is therefore not
        // simply `0..indexCount-1`, which is why the length is left to the
        // writes below rather than set up front. It is also the only one that
        // can have a NAMED own property, which the tail below appends.
        //
        // Asked BEFORE the allocation below, and of the ROOT: a plain `v`
        // read afterwards is a pointer into dead from-space, which under
        // --gc-stress reported every string as an array and every array as
        // something else on the very first case that had a hole in it.
        const bool isArray =
            src.get().isObject() &&
            src.get().asObject<HeapObjectHeader>()->flags == HeapKind::Array;
        askEachKey = isArray || (src.get().isObject() &&
                                 src.get().asObject<HeapObjectHeader>()->flags == TypedArrayHeader::kFlags);
        Rooted<Value> out{Value::fromObject(
            ArrayHeader::create(rtHeap(), indexCount ? indexCount : 4))};
        uint32_t at = 0;
        for (uint32_t i = 0; i < indexCount; ++i) {
            if (isArray && !rtArrayOwnsIndex(src.get(), i, /*enumerableOnly=*/true)) continue;
            char buf[16];
            auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), i);
            Rooted<Value> key{Value::fromString(
                StringHeader::createFromUTF8(rtHeap(), std::string_view(buf, end - buf)))};
            out.get().asObject<ArrayHeader>()->setElem(rtHeap(), at++, key);
        }
        // An array's own named properties, AFTER its indices — 6.1.7.1's order,
        // which needs no sort here because an integer-like key names an element
        // and can never have reached the named storage. (A string's and a
        // typed array's named keys and chains are the branches after this one.)
        if (isArray) {
            // The list roots the keys, so it survives the allocations
            // `setElem` makes — and the array is handed the keys THEMSELVES
            // (rtKeyAsValue), which is what keeps the
            // computed-read cache's identity latch hitting for keys a program
            // reads back through `a[k]`.
            for (StringHeader* named : rtArrayOwnNamedKeys(src.get())) {
                Rooted<Value> key{rtKeyAsValue(named)};
                out.get().asObject<ArrayHeader>()->setElem(rtHeap(), at++, key);
            }
            // Then the chain's enumerable string keys (14.7.5.6 visits
            // inherited ones too): `Array.prototype` has none of its own, but
            // `Object.prototype[1] = v`, `Object.prototype.k = v` or a custom
            // prototype can, and until this step an array's for-in reported
            // none of them. A key the array owns shadows it — an element that
            // is there, a named property, the non-enumerable `length` — and a
            // hole does not. The walk reads arena keys only, so it allocates
            // nothing; the appends below do, through the root.
            StringKeyList inherited;
            {
                const uint64_t call[1] = {src.get().rawBits()};
                const Value proto(objectGetPrototypeOf(0, 0, 1, call));
                // A proxy or an exotic object above the array (an array made
                // its prototype): the internal-method walk takes the whole
                // enumeration, the array's own level included.
                if (proto.isObject() &&
                    (proto.asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags || exoticLevel(proto) ||
                     (HeapKind::shapeNamesPrototype(proto.asObject<HeapObjectHeader>()->flags) &&
                      chainHasProxyLink(proto.asObject<ObjectHeader>())))) {
                    return proxyChainForInKeys(src.get());
                }
                if (proto.isObject() && HeapKind::shapeNamesPrototype(proto.asObject<HeapObjectHeader>()->flags) &&
                    !chainHasProxyLink(proto.asObject<ObjectHeader>()) &&
                    proto.asObject<HeapObjectHeader>()->flags != ProxyHeader::kFlags) {
                    collectChainStringKeys(proto.asObject<ObjectHeader>(), inherited);
                }
            }
            for (StringHeader* key : inherited) {
                const std::string text = rtUtf8Chars(key);
                if (text == "length") continue;
                uint32_t index = 0;
                Rooted<Value> keyVal{rtKeyAsValue(key)};
                if (rtValueToElementIndex(keyVal.get(), index)) {
                    if (rtArrayOwnsIndex(src.get(), index, /*enumerableOnly=*/false)) continue;
                } else {
                    PropertyInfo own;
                    if (rtArrayOwnNamed(src.get(), key, own)) continue;
                }
                out.get().asObject<ArrayHeader>()->setElem(rtHeap(), at++, keyVal);
            }
        }
        // A typed array carries a shape: its named own properties (a subclass
        // field, an expando) come after the indices (10.4.5.7), and the chain
        // above it is walked like any ordinary object's — nothing 23.2.3 puts
        // there is enumerable, but a program may have added something. No
        // enumeration cache: the keys are a function of the elements' count as
        // well as of the shape.
        if (src.get().isObject() &&
            src.get().asObject<HeapObjectHeader>()->flags == TypedArrayHeader::kFlags) {
            StringKeyList named;
            collectChainStringKeys(src.get().asObject<ObjectHeader>(), named);
            for (StringHeader* key : named) {
                Rooted<Value> keyVal{rtKeyAsValue(key)};
                out.get().asObject<ArrayHeader>()->setElem(rtHeap(), at++, keyVal);
            }
        } else if (!isArray) {
            // A string, or a String wrapper: after its indices, the wrapper's
            // named own properties and then the chain's (`String.prototype`
            // and up) enumerable keys — 10.4.3.3 then 14.7.5.6, as for any
            // object. The wrapper is its own named-property holder; a
            // primitive's walk starts at its prototype. An integer-like key
            // below the length names one of the string's own (non-configurable)
            // indices, which shadow it. The walk reads arena keys and
            // allocates nothing; the appends below do, through the roots.
            StringKeyList named;
            {
                Value start = src.get();
                if (!start.isObject()) {
                    const uint64_t call[1] = {start.rawBits()};
                    start = Value(objectGetPrototypeOf(0, 0, 1, call));
                }
                if (start.isObject() && HeapKind::shapeNamesPrototype(start.asObject<HeapObjectHeader>()->flags) &&
                    !chainHasProxyLink(start.asObject<ObjectHeader>())) {
                    collectChainStringKeys(start.asObject<ObjectHeader>(), named);
                }
            }
            for (StringHeader* key : named) {
                Rooted<Value> keyVal{rtKeyAsValue(key)};
                uint32_t index = 0;
                if (rtValueToElementIndex(keyVal.get(), index) && index < indexCount) continue;
                out.get().asObject<ArrayHeader>()->setElem(rtHeap(), at++, keyVal);
            }
        }
        return out.get().rawBits();
    }

    // A module namespace has no prototype at all (10.4.6.1), so a `for-in` over
    // one visits exactly its exports — in 10.4.6.2's sorted order, which is the
    // same list and the same order `Object.keys` reports and is answered by the
    // same function so the two cannot drift.
    if (rtIsModuleNamespace(v)) return bronze_object_keys(objBits);

    // A PROXY has no storage of its own to read: 10.5.11 makes its own keys the
    // `ownKeys` trap's answer, so the shape walk below would find nothing and
    // report a proxy over `{a: 1}` as having no properties at all. The
    // trap-driven walk answers instead — and answers for the whole chain,
    // because a proxy's [[GetPrototypeOf]] is a trap too.
    if (v.isObject() && v.asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
        askEachKey = true;
        return proxyChainForInKeys(v);
    }

    // A number, a boolean, an ArrayBuffer: no own enumerable properties, and
    // no prototype bronze models as an object, so nothing to visit.
    ObjectHeader* holder = namedPropertyHolder(v);
    if (!holder) return emptyKeyArray();

    // `Object.create(proxy)`: the receiver is ordinary but a link above it is
    // a Proxy, whose keys are its traps' to give (14.7.5.6 step 5's
    // `[[OwnPropertyKeys]]` on each object of the chain). The shape walk
    // below cannot cross it, so the trap-driven walk takes the whole chain.
    if (chainHasProxyLink(holder)) {
        askEachKey = true;
        return proxyChainForInKeys(v);
    }

    // The enumeration cache, probed and (on the walk below) filled under one
    // decision: the holder's key list is a function of (shape, epoch) only for
    // a shape over a chain `chainIsCacheable` vouches for — a transition-tree
    // node, or a frozen dictionary's (Shape::readCacheable). Both
    // sides ask before anything allocates, so the raw holder pointer is live
    // for the whole question; shapes are immortal, so `cacheShape` outlives
    // everything below.
    Shape* cacheShape = nullptr;
    const uint64_t epochNow = protoMutationEpoch();
    // Not for a function: its walk leaves the shape chain for its
    // [[Prototype]] (rawNextLink), which chainIsCacheable does not vouch for.
    if (holder->shape && holder->header.flags != HeapKind::Function &&
        holder->chainIsCacheable()) {
        cacheShape = holder->shape;
        ArrayCache::Slot& cached = arrayCache().slots[ArrayCache::indexOf(cacheShape)];
        if (cached.shape == cacheShape && cached.epoch == epochNow) return cached.array.rawBits();
        auto& cache = enumCache();
        if (auto it = cache.find(cacheShape);
            it != cache.end() && it->second.epoch == epochNow) {
            return cacheArray(cacheShape, epochNow, keyListToArray(it->second.keys));
        }
    }

    // Phase one collects keys only, which never move and which the list roots.
    // That is what lets the whole chain be walked before a single allocation
    // happens: no raw object pointer here has to survive one.
    StringKeyList keys;
    collectChainStringKeys(holder, keys);

    // The fill: exactly what the walk just proved, under the decision taken
    // before it ran. The epoch could not have moved in between — phase one
    // neither allocates nor runs user code — so the entry's epoch is the one
    // the keys were collected at.
    if (cacheShape) {
        EnumCacheEntry& entry = enumCache()[cacheShape];
        entry.epoch = epochNow;
        entry.keys.assign(keys.begin(), keys.end());
    }

    // The result array holds the arena keys THEMSELVES (rtKeyAsValue), not
    // per-call heap copies. That is what makes `for (name in attributes)
    // ... attributes[name]` present the SAME string object every frame, which
    // the computed-read cache's identity latch (elem_ic.h's `key_ident`)
    // turns into an inline hit — and it deletes the one-heap-string-per-key-
    // per-enumeration bill the copy used to run (three.js's many_meshes made
    // ~5M such copies a run).
    const uint64_t array = keyListToArray(keys);
    return cacheShape ? cacheArray(cacheShape, epochNow, array) : array;
}

}  // namespace

extern "C" {

uint64_t bronze_for_in_keys(uint64_t objBits) {
    recordHelperCall("bronze_for_in_keys");
    bool askEachKey = false;
    const uint64_t array = forInKeys(objBits, askEachKey);
    t_forInFresh = Value(array);
    // What the loop's `forin.guard` reads next (bronze_abi_tls.h): the
    // epoch the keys were taken at, or -1.0, which no epoch is.
    bronze_tls_block* tls = rtTls();
    tls->for_in_guard = askEachKey ? 0xBFF0000000000000ull : tls->for_in_epoch;
    return array;
}

// Whether the loop still visits `key`, asked only once something may have
// removed one since the snapshot (the epoch moved) or for a receiver whose
// every key is asked (bronze_for_in_keys). The question is V8's ForInFilter
// (HasEnumerableProperty), which node's answers are: the key is visited when
// an object of the chain has it as an own property, enumerable or not, and
// at a proxy level when the `getOwnPropertyDescriptor` trap reports it
// enumerable — an absent answer goes on to the proxy's `getPrototypeOf`. A
// key deleted and defined again before the loop reaches it is visited, in its
// old place. A primitive's keys are a string's indices, which nothing removes.
bool bronze_for_in_live(uint64_t objBits, uint64_t keyBits) {
    recordHelperCall("bronze_for_in_live");
    if (!Value(objBits).isObject()) return true;
    Rooted<Value> level{Value(objBits)};
    Rooted<Value> key{Value(keyBits)};
    for (uint32_t depth = 0; depth <= kMaxPrototypeDepth; ++depth) {
        if (!level.get().isObject()) return false;
        OwnPropertyDetail found;
        if (level.get().asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
            if (rtProxyGetOwnProperty(level.get(), key.get(), found)) return found.enumerable;
            level.set(rtProxyGetPrototypeOf(level.get()));
            continue;
        }
        if (rtOwnPropertyOf(level, key.get(), found)) return true;
        const uint64_t call[1] = {level.get().rawBits()};
        level.set(Value(objectGetPrototypeOf(0, 0, 1, call)));
    }
    rtThrowTypeError("prototype chain too deep (a cycle?)");
    return false;
}

}  // extern "C"

}  // namespace bronze::runtime
