// An array's own properties that are NOT elements: `length`, and the named
// ones.
//
// The seam is a receiver kind's non-element storage, and it exists because six
// paths have to agree about it — a read, a write, `in`, `delete`, `for-in` and
// the own-key walks — and each of them reaches an array from its own file. The
// question "does this array have an own property called `k`" was answered in
// three of those places by hand before there was anything but a match array's
// `index` to answer for; a program can write one now, so the answer moved here
// and each path asks rather than restates it.
//
// WHERE A NAMED PROPERTY LIVES. In the array's own shape and overflow block,
// the object prefix every object value carries (heap.h carriesShape) — where a
// match array's `index`/`input`/`groups` and an `arguments` object's `callee`
// live too. The shape's root is NOT the array's [[Prototype]]: it is null for
// an ordinary array and the subclass prototype for a subclass instance
// (array.h), so the root says nothing about Array.prototype, which the ladder
// in rt_prop.cpp answers. Two consequences are the whole design:
//
//   - the ELEMENT path is untouched. An array that never takes a named write
//     stays at the bare array shape (ArrayHeader::isBare), and the element
//     fast path's one test is a compare of that word.
//   - an inline cache names an array's own named property the way it names a
//     plain object's: the shape word and a slot.
//
// `length` is not a named property and never lands in that object. It is the
// exotic own property of 10.4.2, stored as the array's `length` field, and
// writing it is ArraySetLength (10.4.2.4) — a truncation or a run of holes,
// which is why it is here rather than beside the ordinary write.

#include <cmath>
#include <string>

#include "runtime/array.h"
#include "runtime/builtin_object.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/integrity.h"
#include "runtime/object.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {

bool rtArrayOwnNamed(Value arrVal, PropertyKey name, PropertyInfo& out) {
    const ObjectHeader* holder = arrVal.asObject<ArrayHeader>()->object();
    return holder->shape && holder->shape->lookupProperty(name, out);
}

StringKeyList rtArrayOwnNamedKeys(Value arrVal, bool enumerableOnly) {
    auto* arr = arrVal.asObject<ArrayHeader>();
    if (arr->isBare()) return {};
    StringKeyList keys = rtOwnStringKeysOrdered(arr->object(), enumerableOnly);
    if (!arr->hasExoticElements()) return keys;
    // An exotic element's key is an index, which the listers report in the
    // index part (rtArrayOwnsIndex), not here.
    StringKeyList named;
    for (StringHeader* k : keys) {
        uint32_t index = 0;
        if (k->isLatin1() && rtIsIntegerLikeKey(std::string_view(k->latin1Data(), k->getLength()), index)) continue;
        named.push_back(k);
    }
    return named;
}

SetRefusal rtArrayNamedSet(Rooted<Value>& arr, Rooted<Value>& key, Rooted<Value>& val, bool askChain) {
    // 10.1.9.2: a name the array does not own is asked of its chain first. The
    // shape's root is not the array's [[Prototype]] (null for an ordinary
    // array), so the own write below would never see an inherited setter —
    // which is how `a.__proto__ = p` made an own property named `__proto__`
    // rather than running Object.prototype's setter. A define onto the array
    // (askChain false: the chain already answered) skips the walk.
    OwnPropertyDetail own;
    const bool owned = rtOwnPropertyOf(arr, key.get(), own);
    SetRefusal refusal = SetRefusal::None;
    if (askChain && !owned && rtInheritedNamedSet(arr, key, val, refusal)) return refusal;
    // The chain has answered: a name still not owned is defined, not set.
    // The array's [[Extensible]] is its own dictionary's (integrity.h), which
    // is where `Object.preventExtensions(a); a.foo = 1` is refused. No inline
    // cache: the stores that reach here are the ones the miss path did not
    // cache, and a fill from here would be the first to name an array's shape
    // for a store.
    arr.get().asObject<ArrayHeader>()->object()->setProp(rtHeap(), rtArena(), key, val,
                                                        /*ic=*/nullptr, /*enumerable=*/true,
                                                        /*defineOwn=*/!owned, arr.slot_ptr(),
                                                        &refusal);
    return refusal;
}

bool rtArrayNamedDelete(Value arrVal, PropertyKey name) {
    auto* arr = arrVal.asObject<ArrayHeader>();
    // Nothing was ever written, so the property is already absent — which is
    // the state `delete` wants, and 13.5.1 answers true for it.
    if (arr->isBare()) return true;
    return arr->object()->deleteProperty(rtArena(), name);
}

SetRefusal rtArrayOwnIndexWrite(Rooted<Value>& arr, uint32_t index, Rooted<Value>& val) {
    // An exotic element there (CreateDataProperty over it, 10.1.6.3): a
    // configurable one is replaced by a plain element, a writable data one
    // takes the value only when it already has the plain attributes, and
    // anything else refuses.
    if (PropertyInfo own; rtArrayExoticEntry(arr.get(), index, own)) {
        if (!own.configurable) return SetRefusal::NotWritable;
        rtArrayExoticDelete(arr.get(), index);
    }
    const SetRefusal refusal = rtArrayElementWriteRefusal(arr.get(), index);
    if (refusal != SetRefusal::None) return refusal;
    if (index > arr.get().asObject<ArrayHeader>()->length) {
        ArrayHeader::setLength(rtHeap(), arr, index + 1);
    }
    arr.get().asObject<ArrayHeader>()->setElem(rtHeap(), index, val);
    return SetRefusal::None;
}

void rtArrayIndexSet(Value arrVal, uint32_t index, Value v, bool strict) {
    Rooted<Value> arr{arrVal};
    Rooted<Value> val{v};
    // 10.1.9.1: an own element is written in place; an index the array does
    // not own asks the chain first, which only a chain holding an index can
    // answer (rt_array_holes.cpp).
    if (!arr.get().asObject<ArrayHeader>()->hasElem(index) && rtArrayChainHoldsIndex(arr.get())) {
        bool ok = true;
        if (rtArrayInheritedSet(arr, index, val, strict, ok)) return;
    }
    const SetRefusal refusal = rtArrayOwnIndexWrite(arr, index, val);
    if (refusal != SetRefusal::None) rtReportSetRefusal(refusal, strict, std::to_string(index));
}

// `arr.length = n` that truncates (or keeps) an ordinary array: what
// rtArraySetLength does for it, without its tests that cannot fail here. An
// array at the bare array shape is open — extensible, its elements
// configurable, `length` writable (integrity.cpp keeps a sealed or frozen
// array's attributes in its dictionary) — and a Number that is an integer in
// [0, length] is its own ToUint32, so neither the RangeError nor the sealed
// stop applies. Shrinking allocates nothing. False when the write is not that
// one, for the caller's ordinary path.
bool rtArrayTruncateFast(Value arrVal, uint32_t keyIndex, Value newLenVal) {
    if (!newLenVal.isNumber()) return false;
    auto* arr = arrVal.asObject<ArrayHeader>();
    if (!arr->isBare() || !rtKeyInfo(keyIndex).isLength) return false;
    const double num = newLenVal.asNumber();
    if (!(num >= 0.0) || num > static_cast<double>(arr->length) || std::floor(num) != num) {
        return false;
    }
    arr->truncate(static_cast<uint32_t>(num));
    return true;
}

// 10.4.2.4 steps 3 to 5: ToUint32 and then ToNumber of the value, each of which
// runs an object's conversion, must have the same mathematical value, or it was
// never an array length. NaN, a negative, a fraction and 2^32 all fail this and
// all get the RangeError the specification names, the one `new Array(x)` raises.
uint32_t rtArrayLengthFrom(Value newLenVal) {
    Rooted<Value> given{newLenVal};
    double asUint32 = rtToNumber(given.get());
    const double num = given.get().isObject() ? rtToNumber(given.get()) : asUint32;
    asUint32 = std::isfinite(asUint32) ? std::fmod(std::trunc(asUint32), 4294967296.0) : 0.0;
    if (asUint32 < 0.0) asUint32 += 4294967296.0;
    if (asUint32 != num) rtThrowRangeError("Invalid array length");
    return static_cast<uint32_t>(asUint32);
}

SetRefusal rtArraySetLength(Rooted<Value>& arr, Value newLenVal, bool define) {
    // 10.1.9.2 step 2.a: an assignment asks for writability before anything.
    if (!define && !rtArrayLengthWritable(arr.get())) return SetRefusal::NotWritable;
    const uint32_t newLen = rtArrayLengthFrom(newLenVal);
    const uint32_t oldLen = arr.get().asObject<ArrayHeader>()->length;
    // 10.1.6.3 step 4: a definition restating the value of a non-writable
    // property succeeds.
    if (newLen == oldLen) return SetRefusal::None;
    if (!rtArrayLengthWritable(arr.get())) {
        return SetRefusal::NotWritable;
    }

    if (newLen > oldLen) {
        // The new slots are HOLES and not `undefined`: 10.4.2.4 only moves
        // `length`, and nothing it moves past becomes an own property. bronze's
        // elements are dense, so the holes are stored — and a length the
        // language allows is therefore not thereby a length this heap can hold.
        // Refused BEFORE the allocation, so `std::bad_alloc` never unwinds out
        // of a helper generated code called (the rule `new Array(n)` follows).
        const size_t bytes = static_cast<size_t>(newLen) * sizeof(Value);
        if (bytes + 64 >= Heap::kMaxObjectBytes) {
            rtThrowRangeError("Array allocation failed: " + std::to_string(newLen) +
                              " elements does not fit in the heap");
            return SetRefusal::None;
        }
        ArrayHeader::setLength(rtHeap(), arr, newLen);
        return SetRefusal::None;
    }

    // Shrinking DELETES the elements above the new length (10.4.2.4 step 17),
    // so a SEALED array — whose elements 7.3.14 made non-configurable — stops
    // at the highest one it cannot remove and reports false. A hole is not an
    // own property and is passed over freely, which is why the stop is the
    // highest PRESENT index rather than simply `oldLen`.
    uint32_t stop = newLen;
    if (!rtArrayElementsConfigurable(arr.get())) {
        const ArrayHeader* a = arr.get().asObject<ArrayHeader>();
        for (uint32_t i = oldLen; i > newLen; --i) {
            if (a->hasElem(i - 1)) {
                stop = i;
                break;
            }
        }
    }
    // The exotic elements above the block's stop are deleted one by one,
    // highest first, and one that is not configurable stops the shrink one
    // past itself.
    stop = rtArrayExoticTruncate(arr.get(), stop);
    ArrayHeader::setLength(rtHeap(), arr, stop);
    return stop == newLen ? SetRefusal::None : SetRefusal::NotWritable;
}

}  // namespace bronze::runtime
