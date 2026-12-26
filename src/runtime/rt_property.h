#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "runtime/array.h"
#include "runtime/gc.h"
#include "runtime/object.h"
#include "runtime/property_key.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/tls_block.h"
#include "runtime/value.h"

// The property and member protocol: how a key is decoded, what order own keys
// come back in, and what a receiver answers for a name ECMA-262 defines and
// bronze has not built.
//
// A key means the same thing whichever direction it is used in, so the READ
// dispatch (rt_prop.cpp), the WRITE dispatch (rt_prop_write.cpp), `delete`,
// `in` and the enumeration walks all ask these through one implementation
// rather than each carrying its own. Two copies of the canonical-index test
// would be two answers to `a["01"]`.

namespace bronze::runtime {

// A plain object's own keys in ECMA-262 6.1.7.1 OwnPropertyKeys order:
// integer-like keys ascending, then the remaining STRING keys in insertion
// order, then the SYMBOL keys in insertion order. The list roots its keys
// (key_list.h): a transition node's are arena strings, but a dictionary's are
// heap strings that live only while their entries do, and a getter or a trap
// the caller runs while walking the list may delete them.
PropertyKeyList rtOwnKeysOrdered(const struct ObjectHeader* obj, bool enumerableOnly = true);

// The same walk with the symbol keys dropped, which is what every ENUMERATION
// caller wants: `Object.keys`, `Object.entries`, `for-in`, `JSON.stringify` and
// `Object.getOwnPropertyNames` are all defined over string keys alone (7.3.23
// EnumerableOwnProperties takes `key-of-type-String` as a filter). Its own
// function rather than a flag, so that a caller reading the result as strings
// cannot have got a symbol.
StringKeyList rtOwnStringKeysOrdered(const struct ObjectHeader* obj, bool enumerableOnly = true);

// The own enumerable string keys of a TRANSITION-TREE shape in that order,
// remembered per shape: a tree shape's keys never change and are arena
// strings, so the list is built once and read with no allocation by
// `Object.keys` and the copies (`{...o}`, `Object.assign`), which ask it of
// the same few shapes all day. Null for a dictionary shape, whose keys are
// its one object's to change. The pointer holds until the calling thread
// next asks this of another shape.
const std::vector<StringHeader*>* rtShapeEnumerableStringKeys(const Shape* shape);
// Emptied with the arena whose shapes and keys it names.
void rtForgetShapeKeyLists() noexcept;

// An arena-interned key as an ordinary JS value — the arena object ITSELF,
// not a copy. A JS string has no observable identity (`===` is content
// equality) and every string is immutable, so a program cannot tell the
// immortal arena key from the heap copy this used to mint; the collector
// skips out-of-reservation payloads by design. What handing out the one
// object buys is stated at the definition (rt_object.cpp): no allocation per
// key per enumeration, and frame-stable identity for the computed-read
// cache's string-key latch.
Value rtKeyAsValue(const StringHeader* key);

// The own keys of a STRING as a fresh array of heap strings, in 10.4.3.3
// OwnPropertyKeys order: the indices ascending, then `length` — which
// `enumerableOnly` drops, because 10.4.3.4 defines it non-enumerable where
// 10.4.3.5 makes every index enumerable. That one flag is the whole difference
// between `Object.keys("ab")` and `Object.getOwnPropertyNames("ab")`.
Value rtStringOwnKeyNames(Value strVal, bool enumerableOnly);

// The own string keys of an ARRAY, on the same terms: the indices it HAS
// (a hole is not an own property) ascending, then `length` — created by
// ArrayCreate before anything else and non-enumerable, so it is where
// `enumerableOnly` cuts — then the named properties of the side object in
// their insertion order, filtered by the same flag.
Value rtArrayOwnKeyNames(Value arrVal, bool enumerableOnly);

// Is this key an ARRAY INDEX spelled as a string? Enumeration order asks it and
// so does console.log of an object, which reports the same order — one test, so
// the two answers cannot drift.
bool rtIsIntegerLikeKey(std::string_view key, uint32_t& out);

// ---- maps: computed keys of a dictionary-mode object (dict_keyed.cpp) ----
//
// `map[k]`, `map[k] = v` and `delete map[k]` on a bare plain object in
// dictionary mode that is no prototype (where a map keyed by ids or by
// computed strings lives: Shape::kIndexKeyedMapAfter, the transition bound),
// for a String key or a Number that is a uint32 integer. A Number is never
// made a string to be looked up: its digits are hashed and compared in a
// buffer (Dictionary::findLatin1), and only a key the map stores becomes one.
// Each answers false for any other receiver, key or case, which is then the
// generic path's.
//
// The read: the own data entry's value, or, for a key the map lacks, the
// prototype chain's answer while every link is a bare plain object holding
// the name as data or not at all (for a Number key, while the array index
// hazard says no prototype holds a digit key: object.h). Allocates nothing on
// the GC heap. An answer that is the own data entry sets `ownSlot` (when
// given): what the computed-read table keeps (elem_ic.h elemCacheFillDict).
bool rtIdKeyedRead(Value objVal, Value key, Value& out, uint32_t* ownSlot = nullptr);
// The write (10.1.9.2 OrdinarySet): an own writable data entry is stored; a
// key the map lacks is added as an enumerable, writable, configurable data
// property when the map is extensible and no link of the chain (as the read
// asks it) holds the name. May allocate (the stored key, the slot storage).
bool rtIdKeyedWrite(Value objVal, Value key, Value val);
// The delete (10.1.10.1): true, with the entry removed, or with none there;
// false (generic) for a non-configurable one, whose refusal is the generic
// path's to report.
bool rtIdKeyedDelete(Value objVal, Value key);

// Diagnose `key` if it is a real member of `receiver` that bronze has not
// implemented; return quietly otherwise, so the caller reads `undefined`,
// which is what the language says for a property that does not exist.
// The tables are the ECMA-262 question "does this member exist?", never
// "have we got round to it?" — see rt_members.cpp.
void rtCheckUnimplementedMember(const char* receiver, const char* const* names, size_t count,
                                const std::string& key);

// The same check against each prototype rt_members.cpp carries a table for.
// A member that lands leaves its table, so these only ever fire for names
// ECMA-262 defines and bronze has not built.
void rtCheckArrayMember(const std::string& key);
void rtCheckStringMember(const std::string& key);

// The Array table asked without the refusal: does 23.1.3 define this member,
// whether or not bronze has built it. `in` needs the question in this form —
// the property EXISTS and only its value is missing — where a READ of the same
// name is the hard error above.
bool rtArrayMemberUnimplemented(const std::string& key);

// ToPropertyKey (7.1.19) as a string or symbol Value, which the caller roots,
// and own-property existence over it. Both are shared by the `Object` statics
// and the `Object.prototype` methods, which are the same operations with the
// receiver in a different position (20.1.2.13 and 20.1.3.2) — writing either
// twice is how the two would come to disagree about a dictionary-mode object.
Value rtPropertyKeyValue(Value keyVal);
bool rtHasOwnPropertyNamed(Rooted<Value>& self, Value key);

// 7.3.7 CreateDataPropertyOrThrow (rt_prop_define.cpp): the store of every
// object-literal property, class field and spread copy — a DEFINITION, which
// never walks the prototype chain. `name` must already be interned; `ic` is a
// define site's own entry or null, never an assignment site's. Returns false
// when it threw.
bool rtCreateDataPropertyOrThrow(Rooted<Value>& target, PropertyKey name, Rooted<Value>& value,
                                 InlineCache* ic);

// A property read on a PRIMITIVE receiver (rt_prop_primitive.cpp): a string
// reaches `String.prototype` and a boolean `Boolean.prototype` by the ordinary
// prototype walk, while a number's and a symbol's members are still handed out
// beside the value. The one branch of the property path that is not about the
// receiver's own storage, which is why it is not in rt_prop.cpp.
Value rtPrimitiveMember(Value objVal, const std::string* optKeyStr, StringHeader* keyHeader,
                        struct InlineCacheSite* ic);

// And the WRITE half of the same receiver kind, in the same file, because the
// two are one question about one kind: where does the answer come from when it
// does not come from the receiver? `key` is the name as a value, `keyStr` the
// same name as text for the message, and `strict` decides whether 13.15.2 step
// 8's false becomes a TypeError or nothing at all. Both spellings of the write
// call it, so a refusal cannot be built into one of them and not the other.
void rtPrimitiveWrite(Rooted<Value>& recv, Rooted<Value>& key, const std::string& keyStr,
                      Rooted<Value>& val, bool strict);

// A property read on a FUNCTION receiver (rt_prop_function.cpp): a class
// constructor, an ordinary function, one of the interned intrinsic singletons.
// Its own file for the same reason the primitive one is: it is one receiver
// kind, and it is the kind whose answer comes from four places in a fixed
// order rather than from a shape and a slot. `site` is the read's inline-cache
// site, which this may warm when the answer turns out to be one of the
// function's statics — the one step of that order that IS a shape and a slot.
uint64_t rtFunctionMember(Value objVal, const std::string& keyStr, StringHeader* keyHeader,
                          struct InlineCacheSite* site);
uint64_t rtFunctionMember(Value objVal, StringHeader* keyHeader,
                          struct InlineCacheSite* site);

// May a shape-keyed entry describe this function receiver's statics (`self` is
// the function's own object prefix, FunctionHeader::object())? The refusals —
// intrinsic constructor, dictionary shape — and why each
// is a correctness condition are stated once, at the definition in
// rt_prop_function.cpp. Asked by the read fill there and by the method-call
// latch in rt_method_call.cpp; an ACCESSOR property is each caller's own gate,
// since only the caller knows whether what it found is one.
bool rtStaticsCacheable(Value fnVal, const ObjectHeader* self) noexcept;

// The holder `depth` links up a function's statics chain: its shape root, which
// `extends` sets to the base class, and on from there. A link may be a function
// or an ordinary object (one a program put there with setPrototypeOf); any
// other kind ends the chain (null). `crossedDictionary`, when given, is set and
// null returned if a link past the receiver is a dictionary — an inline-cache
// entry may not walk through one (ObjectHeader::cachedProtoHolder).
ObjectHeader* rtStaticsAncestor(ObjectHeader* fnObj, uint32_t depth,
                                bool* crossedDictionary = nullptr);

// A key some static on the function's statics chain holds (own, or up the
// chain `rtStaticsAncestor` walks), read off its holder with `receiver` as
// `this` for an accessor: true with the value in `out`. False when no link
// holds it: the answer is then the function's header properties' or
// %Function.prototype%'s, which the caller asks. The one walk for every read
// that starts at a function: `ObjectHeader::getProp` stops at a function link
// (its root names the statics chain, not the [[Prototype]]: heap.h
// shapeNamesPrototype), so reading a function's statics through it alone
// misses every inherited one.
bool rtFunctionStaticsGet(Rooted<Value>& fn, Rooted<Value>& key, Rooted<Value>& receiver, Value& out);

// Whether the function arms of the read paths (the read stub's, and
// rtFunctionCachedMember) serve this receiver: a function compiled from
// source (BRONZE_ABI_FN_FLAG_NATIVE clear, so no intrinsic constructor, bound
// function or host function, whose answers can come from ahead of its statics)
// that has a `prototype` property (BRONZE_ABI_FN_FLAG_PROTOTYPE, so a write or
// define of `prototype` goes to its slot and no statics shape holds that key).
bool rtStaticsArmServes(Value fnVal) noexcept;

// A function receiver's read answered from the site's ways against its
// own shape (InlineCache::describesForFunction), as the read stub's
// function arm answers it; false when no way answers. May run a getter.
bool rtFunctionCachedMember(Value fnVal, struct InlineCacheSite* site, uint32_t keyIndex,
                            uint64_t& out);
inline bool rtFunctionCachedMember(Value fnVal, struct InlineCacheSite* site, uint64_t& out) {
    return rtFunctionCachedMember(fnVal, site, BRONZE_ABI_KEY_NONE, out);
}

// ---- the property path's shared key decoding (rt_prop.cpp) ------------------
//
// A key means the same thing whichever direction it is used in, so the READ
// dispatch (rt_prop.cpp) and the WRITE dispatch (rt_prop_write.cpp) ask these
// through one implementation rather than each carrying its own. Two copies of
// the canonical-index test would be two answers to `a["01"]`, and the pair of
// them would drift the way `o.k` and `o[k]` once did.

// The inline-cache entry a property site owns, as the runtime's type. Inline
// because it is a cast on the hot path and nothing else; the entry is null only
// for a caller with no site to cache against.
inline struct InlineCache* rtAsCache(uint64_t* entry) noexcept {
    return reinterpret_cast<struct InlineCache*>(entry);
}

// The same pointer read as the whole SITE. Way 0 is at offset 0, so the two
// casts of one pointer agree by construction — which is what lets a write
// path keep speaking of a single entry while a read path scans four.
inline struct InlineCacheSite* rtAsCacheSite(uint64_t* entry) noexcept {
    return reinterpret_cast<struct InlineCacheSite*>(entry);
}

// Record, in this site's cache, that `keyStr` is on NEITHER the receiver nor
// any link of its prototype chain — after which generated code answers
// `undefined` inline instead of walking. Refuses for every receiver and key a
// shape-keyed entry cannot speak for; rt_prop_absent.cpp lists them.
//
// Called from the read path's plain-object tail only, and only once the
// diagnostics for a name ECMA-262 defines and bronze has not built have run.
void rtInstallAbsentEntry(struct InlineCacheSite* site, Value objVal, const std::string& keyStr);

// Does this key name an ELEMENT of a receiver that stores its elements by
// index? The canonical-array-index test and nothing else, in both spellings a
// key arrives in — already a string, or still a value.
bool rtKeyAsIndex(const std::string& key, uint32_t& out);
bool rtValueToElementIndex(Value idxVal, uint32_t& out);

// The REST of ToPropertyKey (7.1.19), for a computed key that named no element:
// the ToString of a primitive, as a heap string. Step 1 — ToPrimitive, for an
// object key — is not here and must already have run at the ABI entry point,
// because it calls user code where this only allocates. rt_key.cpp says why the
// split falls there.
Value rtElemKeyAsString(Value idxVal);

// Is this array the one an `arguments` binding holds (ECMA-262 10.2.11)? bronze
// stands an ordinary array in for the object, so this is the brand: the `callee`
// accessor is the one own named property it is ever given, and nothing a program
// can write puts a named property on an array. `Object.prototype.toString`'s
// step 5 asks it; nothing else can tell the two receivers apart.
bool rtIsArgumentsObject(Value v);

// The object a receiver keeps SYMBOL-keyed properties on: itself, for every
// kind whose shape lists its named properties (HeapKind::holdsNamedProperties).
// Null for every other receiver, which the two directions report differently
// and so is not decided here.
struct ObjectHeader* rtSymbolKeyHolder(Value objVal);

// ---- what a symbol key names, for the receivers with no prototype object
//      to name it on (rt_prop_symbol.cpp) ----

// The answer a WELL-KNOWN symbol has on a receiver whose intrinsic prototype
// bronze does not build. `handled` separates "no answer here" from "the answer
// is undefined" — the same bits and different facts, since only the first may
// fall through to the ordinary walk. ALLOCATES: several answers are heap
// strings, one materializes an intrinsic, and even the well-known-symbol
// COMPARISONS intern on first use — which is why the receiver and key arrive
// as roots rather than values: every internal read stays current across
// those allocations.
Value rtWellKnownSymbolMember(Rooted<Value>& obj, Rooted<Value>& key, bool& handled);

// Where a symbol-keyed READ starts its prototype walk. Deliberately not
// `rtSymbolKeyHolder`: a primitive has no storage to write a symbol-keyed
// property into, but it does have a chain to read one off. ALLOCATES, because
// the first read of any intrinsic builds it.
Value rtSymbolReadStart(Value v);

// The one place a refused Set becomes a TypeError: ECMA-262 10.1.9.2 answers
// false three ways, and 13.15.2 PutValue step 6.d raises for a STRICT
// reference and discards for a sloppy one. Declared here rather than kept
// private to rt_prop_write.cpp because `throw` is not always the CODE's
// strictness: 20.1.2.1 Object.assign spells its copy `Set(to, k, v, true)`, so
// it raises out of sloppy code too, and it must raise the same three errors a
// strict `to.k = v` would rather than a fourth opinion about the same refusal.
void rtReportSetRefusal(SetRefusal refusal, bool strict, const std::string& key);

// 10.1.9.2 OrdinarySetWithOwnDescriptor with a RECEIVER that is not the object
// the chain walk starts at. `Reflect.set` and `super.k = v` are the two
// spellings, and step 2 sends a data write to the RECEIVER rather than to the
// holder — which is the whole content of the operation, so it is answered once
// (rt_reflect.cpp) rather than restated per spelling. The key must already
// have been through ToPropertyKey, and `target` must not be a proxy; a throw
// from a setter or a conversion propagates.
SetRefusal rtOrdinarySetWithReceiver(Rooted<Value>& target, Rooted<Value>& key,
                                     Rooted<Value>& val, Rooted<Value>& receiver);

// 28.1.6 Reflect.get(target, key, receiver) from C++: [[Get]] of `key` on
// `target` with `receiver` as the `this` an accessor runs against.
Value rtGetWithReceiver(Rooted<Value>& target, Rooted<Value>& key, Rooted<Value>& receiver);

// 10.1.9.2 step 2 alone: a DATA write the chain has let through, defined on
// `receiver` as its own property (or refused there: an own accessor or
// read-only property, a receiver that is not extensible).
SetRefusal rtSetDataOnReceiver(Rooted<Value>& receiver, Rooted<Value>& key, Rooted<Value>& val);

// ---- an exotic object as a prototype (rt_exotic_link.cpp) ----
//
// An array, a typed array, a String wrapper, a function or a module
// namespace keeps members a shape does not hold, so a chain walk that
// reaches one as a LINK hands it the rest of the operation with the walk's
// receiver, as at a proxy. The file's head says what keeps the caches sound.

// Does this object keep own members its shape does not hold? Exact, for any
// object; a walk asks rtIsExoticLink instead.
bool rtAnswersOffShape(Value obj) noexcept;

// The same of a LINK a walk has reached, cheap where it is asked on every
// step of an ordinary walk: a kind test, and for a plain object (a String
// wrapper is one) only once the array-index hazard is set, which putting a
// String wrapper on a chain trips. A proxy is not one: every walk takes its
// trap before asking.
bool rtIsExoticLinkSlow(Value link) noexcept;
inline bool rtIsExoticLink(Value link) noexcept {
    const uint16_t kind = link.asObject<HeapObjectHeader>()->flags;
    if (kind == HeapKind::Plain) return rtTls()->array_index_hazard != 0 && rtIsExoticLinkSlow(link);
    return kind == HeapKind::Array || kind == HeapKind::Function || kind == HeapKind::TypedArray ||
           kind == HeapKind::ModuleNamespace;
}

// From `link` up the chain's end: [[Get]] of `key` with `receiver` as an
// accessor's `this` (10.1.8.1), and [[HasProperty]] (10.1.7.1). `key` is a
// property key (a string or a symbol, or a Number index). Both may run user
// code.
Value rtLinkGet(Rooted<Value>& link, Rooted<Value>& key, Rooted<Value>& receiver);
bool rtLinkHas(Rooted<Value>& link, Rooted<Value>& key);

// 10.1.9.2 from `link` up, for a receiver that does not own `key`: runs an
// inherited setter, refuses for a read-only property, or sets `addOwn` when
// the write must become the receiver's own data property, which the caller
// then defines (a typed array's invalid index answers None with no add:
// 10.4.5.5's no-op).
SetRefusal rtLinkSet(Rooted<Value>& link, Rooted<Value>& key, Rooted<Value>& val, Rooted<Value>& receiver,
                     bool& addOwn);

// ---- an array's own properties that are not elements (rt_prop_array.cpp) ----
//
// `length` and the named ones. Six paths ask — a read, a write, `in`, `delete`,
// `for-in` and the own-key walks — and each reaches an array from its own file,
// so the question is answered in one place rather than restated in six.

// Is `name` an own NAMED property of this array, and with what attributes? No
// allocation, so the answer is good until the next one. The receiver must be an
// array; every caller has already dispatched on the kind.
bool rtArrayOwnNamed(Value arrVal, PropertyKey name, PropertyInfo& out);

// This array's own named keys in insertion order. They come AFTER the indices
// in every own-key answer, which is 6.1.7.1's order and needs no sort here: an
// integer-like key names an element and can never reach the named storage.
StringKeyList rtArrayOwnNamedKeys(Value arrVal, bool enumerableOnly = true);

// `a.foo = v`, creating the side object on first use. Allocates and may run an
// inherited setter, so the array arrives through a root.
SetRefusal rtArrayNamedSet(Rooted<Value>& arr, Rooted<Value>& key, Rooted<Value>& val, bool askChain = true);

// `delete a.foo`, whose false is 13.5.1's — a non-configurable property, which
// only `Object.seal` and `Object.freeze` create here.
bool rtArrayNamedDelete(Value arrVal, PropertyKey name);

// `a.length = v` — ECMA-262 10.4.2.4 ArraySetLength, which truncates or leaves
// a run of holes. Throws the RangeError 10.4.2.4 names for a value that is not
// an array length; the refusal is a frozen `length` or a sealed array's
// elements refusing to be deleted.
SetRefusal rtArraySetLength(Rooted<Value>& arr, Value newLenVal);
// The open-array truncation `arr.length = n` (n an integral Number in
// [0, length]) done in place; false when the write is anything else.
bool rtArrayTruncateFast(Value arrVal, uint32_t keyIndex, Value newLenVal);

// ---- an array's holes (rt_array_holes.cpp) ----
//
// A hole is not an own property, so [[HasProperty]] and [[Get]] of its index go
// on up the chain (10.1.7.1, 10.1.8.1) — and so do the array methods' reads,
// which are those two operations. What a hole finds there is almost always
// nothing, and these are what let every fast path keep saying so with one
// cached test rather than a walk.

// Could anything but the element block answer an array index of this array —
// a link of its prototype chain, or its own exotic elements (array.h
// kExoticElements, which the block holds as holes)? False means every hole
// reads as `undefined` and as absent, which is the fast paths' whole premise. Cached per chain and per prototype-mutation epoch,
// so a run of holes asks it once; true is conservative for a link that is no
// ordinary object (a proxy answers for itself). The receiver must be an array.
//
// Inline for its common answer: the TLS hazard word clear means no prototype
// anywhere holds an index (one load, the test generated code makes too), and
// only a set word, or BRONZE_CHECK_INDEX_HAZARD's verification, calls out.
// A push or an indexOf asked it through a call of its own, and through a
// second one for the TLS block (4% of pixi_graphics' calls).
extern const bool g_checkIndexHazard;
bool rtArrayChainHoldsIndexSlow(Value arr);
inline bool rtArrayChainHoldsIndex(Value arr) {
    const auto* hdr = arr.asObject<ArrayHeader>();
    if (!g_checkIndexHazard && !hdr->hasExoticElements()) {
        const bronze_tls_block* tls = rtTls();
        if (tls->array_index_hazard == 0) return false;
        if (tls->bare_array_elems_tag_mask == 0xFFFF000000000000ULL &&
            reinterpret_cast<uint64_t>(hdr->shape) == tls->array_shape) {
            return false;
        }
    }
    return rtArrayChainHoldsIndexSlow(arr);
}

// Whether every array index is absent from `obj`, an object of plain kind
// and tree shape with no such key of its own, while no chain holds one either:
// `Array.from({length: n}, f)` asks n of them. False is "not known".
// Allocates nothing on the GC heap and runs no user code.
bool rtHoldsNoIndex(Value obj);

// The same question and a scan of [0, length) for a hole, which is when a
// method that MOVES elements (`shift`, `splice`, `reverse`, ...) must take the
// specification's walk: with no hole every index it reads is an own element
// and the block can be moved as it stands.
bool rtArrayHolesSeeChain(Value arr);

// [[HasProperty]] and [[Get]] of `index` past the block: the array's own
// exotic element there, else the PROTOTYPE's answer, which is what a hole at
// `index` answers; a getter runs with the array as `this`. Both may run user
// code (a proxy, a getter).
bool rtArrayInheritedHas(Rooted<Value>& arr, uint32_t index);
Value rtArrayInheritedGet(Rooted<Value>& arr, uint32_t index);

// [[Get]] of `index` on an array: its own element, else (a hole, or past the
// length) the chain's answer when the chain could hold one, else `undefined`.
// Allocates and may run user code only on that inherited path; the receiver
// needs no root from the caller.
Value rtArrayIndexGet(Value arr, uint32_t index);

// The chain half of 10.1.9.1 OrdinarySet for an index the array does NOT own
// in its block (a hole, or at or past `length`), asked only when
// rtArrayChainHoldsIndex says the chain could answer; an own exotic element
// there decides the write the same way (10.1.9.2 over the array itself). True when the chain decided the write: a setter
// ran (with the array as `this`), an inherited non-writable element or a
// setter-less accessor refused it (reported per `strict`), a proxy's [[Set]]
// took it, or a typed array's absent index made it a silent success; `ok` is
// the boolean [[Set]] answers. False when the write lands on the array as an
// own element, which the caller then makes (its own refusals included).
bool rtArrayInheritedSet(Rooted<Value>& arr, uint32_t index, Rooted<Value>& val, bool strict, bool& ok);

// The same walk for a NAMED key (no index, not `length`) an array or a
// function does not own (their shape roots are bare, not their
// [[Prototype]], so the own write's chain walk never sees it): true when the
// chain took the write — a setter run with the receiver as `this`
// (Object.prototype's `__proto__` among them), a non-writable data property
// refusing it, a proxy's [[Set]] — with its refusal in `refusal`; false when
// the write lands on the receiver as its own property.
bool rtInheritedNamedSet(Rooted<Value>& receiver, Rooted<Value>& key, Rooted<Value>& val, SetRefusal& refusal);

// ---- an array's exotic elements (rt_array_exotic.cpp) ----
//
// An element that is no plain writable, enumerable, configurable data value
// (array.h kExoticElements): an entry of the array's dictionary under its
// canonical index key, with a hole in the block at its index.

// The exotic element at `index`, or false. Allocates nothing.
bool rtArrayExoticEntry(Value arr, uint32_t index, PropertyInfo& out);
// Is `index` an own property of the array — a block element or an exotic one
// (and, with `enumerableOnly`, an enumerable one)? Allocates nothing.
bool rtArrayOwnsIndex(Value arr, uint32_t index, bool enumerableOnly);
// [[Get]] and the own half of OrdinarySet of an exotic element, which must be
// there; the set reports a refusal per `strict` and answers [[Set]]'s boolean.
Value rtArrayExoticGet(Rooted<Value>& arr, uint32_t index, const PropertyInfo& info);
bool rtArrayExoticSet(Rooted<Value>& arr, uint32_t index, const PropertyInfo& info, Rooted<Value>& val,
                      bool strict);
// [[Delete]] of an exotic element, which must be there: false when it is not
// configurable.
bool rtArrayExoticDelete(Value arr, uint32_t index);
// ArraySetLength's deletes (10.4.2.4 step 17) of the exotic elements at or
// past `newLen`, highest first, stopping at a non-configurable one: the
// length the array may shrink to (newLen, or one past the element that
// stopped it).
uint32_t rtArrayExoticTruncate(Value arr, uint32_t newLen);
// The block element at `index` moved, as it is, into an exotic one (the array
// put in dictionary mode first), so that a descriptor can give it attributes
// of its own; with no element there, only the mode and the mark.
void rtArrayMakeExotic(Rooted<Value>& arr, uint32_t index);

// An own element write: the array's own refusals (frozen, sealed,
// non-extensible), then the store, growing `length` past it. No chain is
// asked — this is CreateDataProperty's half, and what the chain walk lands on.
SetRefusal rtArrayOwnIndexWrite(Rooted<Value>& arr, uint32_t index, Rooted<Value>& val);

// `a[index] = v` in full (10.1.9.1 on an array receiver): the chain for an
// index the array does not own, else the own write; a refusal is reported per
// `strict`. Allocates; the receiver needs no root from the caller.
void rtArrayIndexSet(Value arr, uint32_t index, Value val, bool strict);

// `undefined` for a name that is not an implemented method, so the property
// path can fall through to the unimplemented-member table and then to the
// language's own answer for a property that does not exist. An array's members
// are still answered BESIDE the value this way; a string's moved onto
// `String.prototype` and are found by the ordinary prototype walk.
Value rtArrayMethod(const std::string& key);

// The same table asked for EXISTENCE, which is `in`'s question and allocates
// nothing — a method's value is a function object this would otherwise have to
// build to throw away. Its own function so that `'push' in a` and `a.push` are
// answered from one list: they were two, and `in` reported false for every
// method an array has.
bool rtArrayHasMember(const std::string& key);

}  // namespace bronze::runtime
