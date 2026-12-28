#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/integrity.h"
#include "runtime/iterator.h"
#include "runtime/object.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime {
namespace array_internal {

inline bool isArray(Value v) {
    return v.isObject() && v.asObject<HeapObjectHeader>()->flags == HeapKind::Array;
}

inline bool requireArray(Value v, const char* method) {
    if (isArray(v)) return true;
    rtThrowTypeError(std::string("Array.prototype.") + method +
                     " called on a value that is not an array");
    return false;
}

inline Value toObject(Value v, const char* method) {
    (void)method;
    return rtToObject(v);
}

// HasProperty and Get of an index, which on an array are its own element and,
// for a hole, the prototype chain's answer (rt_array_holes.cpp) — so a method
// written in these reads through holes as 23.1.3 says, and pays for it only
// on a hole and only when the chain could hold an index at all.
//
// An index is 64 bits because the length of an object that is no array goes to
// 2^53 - 1 (7.3.18). An array's elements end at 2^32 - 2; past that its key is
// a name like any other.
inline bool isElementIndex(Value v, uint64_t index) { return isArray(v) && index < 0xFFFFFFFFull; }

inline Value indexKey(uint64_t index) { return Value::fromDouble(static_cast<double>(index)); }

inline bool rtArrayLikeHasElement(Rooted<Value>& src, uint64_t index) {
    if (isElementIndex(src.get(), index)) {
        const auto at = static_cast<uint32_t>(index);
        if (src.get().asObject<ArrayHeader>()->hasElem(at)) return true;
        return rtArrayChainHoldsIndex(src.get()) && rtArrayInheritedHas(src, at);
    }
    Rooted<Value> key{indexKey(index)};
    return bronze_has_property(key.get().rawBits(), src.get().rawBits());
}

inline Value rtArrayLikeGetElement(Rooted<Value>& src, uint64_t index) {
    if (isElementIndex(src.get(), index)) {
        const auto at = static_cast<uint32_t>(index);
        const ArrayHeader* arr = src.get().asObject<ArrayHeader>();
        if (arr->hasElem(at) || !rtArrayChainHoldsIndex(src.get())) return arr->getElem(at);
        return rtArrayInheritedGet(src, at);
    }
    return Value(bronze_elem_get(src.get().rawBits(), indexKey(index).rawBits()));
}

// Set and DeletePropertyOrThrow of an index. An array at the bare array shape
// is open — extensible, every element writable and configurable — so its block
// takes the change directly; any other may be sealed, frozen or non-extensible
// (the level lives in its dictionary), and the full write or delete is what
// refuses.
//
// An index the array does not own (a hole, or past the end) is a Set the
// chain may take — a setter, a non-writable element, a proxy — so it reaches
// the full write whenever the chain could hold an index.
inline void rtArrayLikeSetElement(Rooted<Value>& src, uint64_t index, Rooted<Value>& val) {
    if (const auto at = static_cast<uint32_t>(index);
        isElementIndex(src.get(), index) && src.get().asObject<ArrayHeader>()->isBare() &&
        (src.get().asObject<ArrayHeader>()->hasElem(at) || !rtArrayChainHoldsIndex(src.get()))) {
        src.get().asObject<ArrayHeader>()->setElem(rtHeap(), at, val.get());
        return;
    }
    Rooted<Value> key{indexKey(index)};
    bronze_elem_set(src.get().rawBits(), key.get().rawBits(), val.get().rawBits(), /*strict=*/true);
}

inline void rtArrayLikeDeleteElement(Rooted<Value>& src, uint64_t index) {
    if (isElementIndex(src.get(), index) && src.get().asObject<ArrayHeader>()->isBare()) {
        src.get().asObject<ArrayHeader>()->deleteElem(static_cast<uint32_t>(index));
        return;
    }
    Rooted<Value> key{indexKey(index)};
    bronze_elem_delete(src.get().rawBits(), key.get().rawBits(), /*strict=*/true);
}

// Set(O, "length", n, true). An array with an element that may not go (sealed,
// frozen) takes the full write, which is what refuses.
inline void rtArrayLikeSetLength(Rooted<Value>& src, uint64_t newLen) {
    if (isArray(src.get()) && newLen <= 0xFFFFFFFFull &&
        (src.get().asObject<ArrayHeader>()->isBare() || rtArrayElementsConfigurable(src.get()))) {
        ArrayHeader::setLength(rtHeap(), src, static_cast<uint32_t>(newLen));
        return;
    }
    Rooted<Value> lenKey{rtMakeString("length")};
    Rooted<Value> lenVal{indexKey(newLen)};
    bronze_elem_set(src.get().rawBits(), lenKey.get().rawBits(), lenVal.get().rawBits(), /*strict=*/true);
}

// CreateDataPropertyOrThrow of an index, on what a method builds its result
// in. @@species lets that be any object at all (a plain one, a typed array, a
// proxy, a frozen array), so only an array at the bare array shape is written
// in place; everything else takes the full define.
inline void rtCreateDataPropertyOrThrow(Rooted<Value>& target, uint64_t index, Rooted<Value>& val) {
    if (isElementIndex(target.get(), index) && target.get().asObject<ArrayHeader>()->isBare()) {
        const auto at = static_cast<uint32_t>(index);
        if (at <= target.get().asObject<ArrayHeader>()->length) {
            target.get().asObject<ArrayHeader>()->setElem(rtHeap(), at, val);
            return;
        } else {
            ArrayHeader::setLength(rtHeap(), target, at + 1);
            target.get().asObject<ArrayHeader>()->elementsData()[at] = val.get();
            return;
        }
    }
    bronze_elem_define(target.get().rawBits(), indexKey(index).rawBits(), val.get().rawBits());
}

inline uint32_t lengthOf(Value v) { return v.asObject<ArrayHeader>()->length; }
inline Value elemOf(Value v, uint32_t i) { return v.asObject<ArrayHeader>()->getElem(i); }
inline bool hasIndex(Value self, uint32_t i) { return self.asObject<ArrayHeader>()->hasElem(i); }

inline double toInteger(double d) {
    if (std::isnan(d)) return 0.0;
    if (std::isinf(d)) return d;
    const double t = std::trunc(d);
    return t == 0.0 ? 0.0 : t;
}

// 7.3.18 LengthOfArrayLike.
inline uint64_t anyLengthOf(Rooted<Value>& src) {
    return isArray(src.get()) ? lengthOf(src.get()) : rtLengthOfArrayLike(src);
}

inline constexpr double kMaxArrayLikeLength = 9007199254740991.0;  // 2^53 - 1

inline uint64_t relativeIndex(double rel, uint64_t len) {
    if (rel < 0) {
        const double from = static_cast<double>(len) + rel;
        return from < 0 ? 0u : static_cast<uint64_t>(from);
    }
    return static_cast<uint64_t>(std::min(rel, static_cast<double>(len)));
}

inline bool sameValueZero(Value a, Value b) {
    if (a.isNumber() && b.isNumber()) {
        const double da = a.asNumber();
        const double db = b.asNumber();
        if (std::isnan(da) && std::isnan(db)) return true;
        return da == db;
    }
    return bronze_strict_eq(a.rawBits(), b.rawBits());
}

inline Value newArray() { return Value(bronze_create_array(0)); }

// Append to a list the method made itself: `arrRoot` MUST hold an array. What
// rtArraySpeciesCreate answers may not be one, and is written with
// rtCreateDataPropertyOrThrow.
inline void appendTo(Rooted<Value>& arrRoot, Rooted<Value>& val) {
    bronze_array_append(arrRoot.get().rawBits(), val.get().rawBits());
}

inline bool isCallable(Value v) {
    return rtIsCallableValue(v);
}

inline bool requireCallable(Value v, const char* method) {
    if (isCallable(v)) return true;
    rtThrowTypeError(std::string("Array.prototype.") + method + " callback is not a function");
    return false;
}

inline Value callBack(Rooted<Value>& fn, Rooted<Value>& thisArg, Rooted<Value>& elem, uint64_t index,
                      Rooted<Value>& self) {
    Value block[3] = {elem.get(), Value::fromDouble(static_cast<double>(index)), self.get()};
    return Value(bronze_dynamic_call(fn.get().rawBits(), thisArg.get().rawBits(), 3,
                                     reinterpret_cast<const uint64_t*>(block)));
}

inline bool requireExtensible(Value self, const char* method) {
    if (rtIsExtensible(self)) return true;
    rtThrowTypeError(std::string("Cannot add elements to an array that is not extensible (Array.prototype.") +
                     method + ")");
    return false;
}

inline bool requireConfigurableElements(Value self, const char* method) {
    if (rtArrayElementsConfigurable(self)) return true;
    rtThrowTypeError(std::string("Cannot modify elements of a sealed array (Array.prototype.") +
                     method + ")");
    return false;
}

inline bool requireWritableElements(Value self, const char* method) {
    if (rtIntegrityLevel(self) != IntegrityLevel::Frozen) return true;
    rtThrowTypeError(std::string("Cannot assign to read only element of a frozen array (Array.prototype.") +
                     method + ")");
    return false;
}

}  // namespace array_internal

using namespace array_internal;

// Species & Spreadable helpers
Value rtArraySpeciesCreate(Rooted<Value>& originalArray, uint64_t length);
bool rtIsConcatSpreadable(Rooted<Value>& item);

// Declarations of method entry points:
// Mutators
extern "C" uint64_t bronze_array_pop(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
extern "C" uint64_t bronze_array_push(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
extern "C" uint64_t bronze_array_shift(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayPush(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayPop(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayShift(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayUnshift(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayReverse(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayFill(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arraySplice(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayCopyWithin(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);

// Search
uint64_t arrayIndexOf(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayLastIndexOf(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayIncludes(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayAt(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);

// Transform
uint64_t arraySlice(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayConcat(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayJoin(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayFlat(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayFlatMap(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayToSorted(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayToReversed(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayToSpliced(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t arrayWith(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);

// Iteration
uint64_t arrayReduceRight(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);

}  // namespace bronze::runtime
