// `delete o.k` and `delete o[i]` (ECMA-262 13.5.1, 10.5.6, 10.4.2.1).
//
// The operator's answer is a BOOLEAN, and it is `true` far more often than
// people expect: for a property that was removed, for one that was never
// there, and for one only a prototype defines — all three are already the
// state delete wants. `false` is reserved for a non-configurable property,
// which `Object.defineProperty`, `Object.seal` and `Object.freeze` create.
//
// In STRICT code that false is not an answer at all: 13.5.1.2 step 5.b makes
// it a TypeError, on the same rule that turns a refused assignment into one.
// `strict` is therefore a parameter here rather than a fact the runtime could
// look up — strictness is a property of the code the operator was WRITTEN in,
// and only the compiler still knows that.
//
// Deleting is not writing `undefined`. `"k" in o` goes false, the key leaves
// every enumeration, and an inherited property it was shadowing becomes
// visible again — none of which a write can do.

#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/integrity.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/proxy.h"
#include "runtime/namespace.h"
#include "runtime/regexp.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

// The object a receiver keeps its NAMED properties in: itself, for an ordinary
// object or a function (its statics). Null when the receiver has nowhere for
// one to be, which makes the delete a no-op that still answers true.
ObjectHeader* namedPropertyOwner(Value v) {
    if (!v.isObject()) return nullptr;
    HeapObjectHeader* hdr = v.asObject<HeapObjectHeader>();
    if (HeapKind::shapeNamesPrototype(hdr->flags) || hdr->flags == HeapKind::Function) {
        return reinterpret_cast<ObjectHeader*>(hdr);
    }
    return nullptr;
}

// A global constructor's table statics are written into its own slots before a
// delete looks there (rtPrepareFunctionOwnWrite), so `delete Array.isArray`
// removes the one a read finds. Every other receiver is returned as is.
// Allocates only on a constructor's first write, and the caller holds no raw
// pointer across it.
Value prepareDeleteReceiver(Value v) {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Function ||
        rtIntrinsicConstructorName(v) == nullptr) {
        return v;
    }
    Rooted<Value> root{v};
    rtPrepareFunctionOwnWrite(root);
    return root.get();
}

// `name` and `length` of a function live in its header, not its box, and are
// configurable (10.2.9) until the function is sealed or frozen, which every
// builtin is (lockdown.h): then the delete is refused like any other of a
// non-configurable property, which is the `true` here. Otherwise the header's
// is gone, and the delete goes on to one the program defined over it.
bool refuseFunctionHeaderDelete(Value v, const std::string& key) {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Function) return false;
    auto* fn = v.asObject<FunctionHeader>();
    if (!fn->ownsHeaderKey(key)) return false;
    if (rtIntegrityLevel(v) != IntegrityLevel::Open) return true;
    fn->dropHeaderKey(key);
    return false;
}

// A String wrapper's characters and `length` (10.4.3.4, 10.4.3.5) are
// non-configurable, so deleting one is refused; its other keys are its shape's.
bool stringWrapperOwns(Value v, Value keyVal, std::string& keyText) {
    Value data;
    if (keyVal.isSymbol() || !v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain ||
        !rtStringWrapperData(v, data)) {
        return false;
    }
    if (uint32_t index = 0; keyVal.isNumber()) {
        if (!rtValueToElementIndex(keyVal, index)) return false;
        keyText = std::to_string(index);
    } else if (keyVal.isString()) {
        keyText = rtUtf8Chars(keyVal.asString<StringHeader>());
    } else {
        return false;
    }
    return rtStringDataHasOwnKey(data, keyText);
}

// 10.4.5.4 [[Delete]] on a typed array, for the NUMERIC half of its keys: a
// valid index names an element, which is non-configurable, so the delete
// answers false; any other canonical numeric string names nothing and answers
// true. Neither reaches the shape. Returns false with `answered` clear for a
// key that is a name, which the ordinary delete then handles. Allocates
// nothing: the key text is derived here rather than through ToString.
bool typedArrayNumericDelete(Value objVal, Value keyVal, bool& answered) {
    answered = false;
    auto* view = objVal.asObject<TypedArrayHeader>();
    uint32_t idx = 0;
    if (keyVal.isNumber()) {
        // Every number is a canonical numeric string of itself (7.1.21), so
        // this half never reaches the shape.
        answered = true;
        return !(rtValueToElementIndex(keyVal, idx) && idx < view->length);
    }
    if (!keyVal.isString()) return false;
    const std::string text = rtUtf8Chars(keyVal.asString<StringHeader>());
    if (rtIsIntegerLikeKey(text, idx)) {
        answered = true;
        return idx >= view->length;
    }
    if (rtIsCanonicalNumericString(text)) {
        answered = true;
        return true;
    }
    return false;
}

// `delete a[i]` on an array leaves a HOLE: `length` is a separate own
// property and 10.4.2.1 only intercepts writes to it, so it does not move.
//
// It answers false on exactly one condition — a SEALED array, whose elements
// 7.3.14 made non-configurable — which is the same false a plain object's
// non-configurable property gives, and travels to the same TypeError through
// the same `reportRefusedDelete`. `outIndex` is the index it resolved, which is
// what that message quotes: ToString of a canonical array index is its digits,
// so the number and the string spellings of `delete a[1]` name it the same way.
bool deleteElementByIndex(Value objVal, Value idxVal, uint32_t& outIndex) {
    HeapObjectHeader* hdr = objVal.asObject<HeapObjectHeader>();
    if (hdr->flags != HeapKind::Array) return true;

    uint32_t& idx = outIndex;
    idx = 0;
    if (idxVal.isNumber()) {
        double d = idxVal.asNumber();
        if (!(d >= 0.0 && d <= 4294967294.0) || d != static_cast<double>(static_cast<uint32_t>(d))) {
            return true;  // not a canonical index: no such own property
        }
        idx = static_cast<uint32_t>(d);
    } else if (idxVal.isString()) {
        const StringHeader* s = idxVal.asString<StringHeader>();
        if (!s->isLatin1() ||
            !rtIsIntegerLikeKey(std::string_view(s->latin1Data(), s->getLength()), idx)) {
            return true;
        }
    } else {
        return true;
    }
    // An index that is not an own property — past the end, or already a hole —
    // is in the state delete wants whatever the integrity level says, so a
    // sealed array still answers true for one (10.5.6 step 3).
    auto* arr = reinterpret_cast<ArrayHeader*>(hdr);
    if (!arr->hasElem(idx)) return rtArrayExoticDelete(objVal, idx);  // an exotic element, or none
    if (!rtArrayElementsConfigurable(objVal)) return false;
    arr->deleteElem(idx);
    return true;
}

// `delete a.k` for ANY key, which is the whole of an array's [[Delete]]: an
// element, `length` — non-configurable from birth (10.4.2.2), so the answer is
// FALSE — or a named property in the side object.
//
// One function rather than three arms in two callers, because it is one
// question: which of an array's three kinds of own property does this key name.
// Splitting it is how `delete a.length` came to answer true.
//
// `outKeyText` is what a refusal quotes, and it is the key's ToString spelling
// in every arm — the digits of a canonical index, `length`, or the name.
bool deleteArrayProperty(Rooted<Value>& objRoot, Value keyVal, std::string& outKeyText) {
    // A SYMBOL is already a property key, of a property in the array's shape.
    if (keyVal.isSymbol()) {
        outKeyText = "<symbol>";
        return rtArrayNamedDelete(objRoot.get(), PropertyKey::fromValue(keyVal));
    }
    uint32_t idx = 0;
    if (keyVal.isNumber() || keyVal.isString()) {
        const bool isIndex =
            keyVal.isNumber()
                ? rtValueToElementIndex(keyVal, idx)
                : (keyVal.asString<StringHeader>()->isLatin1() &&
                   rtIsIntegerLikeKey(
                       std::string_view(keyVal.asString<StringHeader>()->latin1Data(),
                                        keyVal.asString<StringHeader>()->getLength()),
                       idx));
        if (isIndex) {
            outKeyText = std::to_string(idx);
            return deleteElementByIndex(objRoot.get(), keyVal, idx);
        }
    }
    // Not an index, so it names a property — through ToString, which allocates,
    // so the array is reached through the root from here on. `a[1.5]` arrives
    // here as the name "1.5", which is what the WRITE stored it under.
    Rooted<Value> key{rtValueToString(keyVal)};
    StringHeader* keyHeader = key.get().asString<StringHeader>();
    outKeyText = rtUtf8Chars(keyHeader);
    if (outKeyText == "length") return false;
    return rtArrayNamedDelete(objRoot.get(), keyHeader);
}

}  // namespace

extern "C" {

// The strict half of 13.5.1.2 step 5.b, in one place because `delete o.k` and
// `delete o[i]` differ only in how they spell the key.
static bool reportRefusedDelete(bool removed, bool strict, const std::string& key) {
    if (removed || !strict) return removed;
    rtThrowTypeError("Cannot delete property '" + key + "': it is not configurable");
    return false;
}

bool bronze_prop_delete(uint64_t objBits, uint32_t keyIndex, bool strict) {
    recordPropCall("bronze_prop_delete", keyIndex, nullptr);
    Value objVal(objBits);
    // ToObject first, exactly as a read does: `delete null.x` is the
    // TypeError of 13.5.1 step 5.
    if (objVal.isNull() || objVal.isUndefined()) {
        rtThrowTypeError("Cannot convert " +
                         std::string(objVal.isNull() ? "null" : "undefined") +
                         " to object (deleting '" + rtKeyString(keyIndex) + "')");
        return true;
    }
    if (!objVal.isObject()) return true;

    StringHeader* keyHeader = rtKeyHeader(keyIndex);
    if (!keyHeader) fatal("property delete with an unregistered key index");

    // A key that names an ARRAY ELEMENT reaches the elements, not a shape:
    // `delete a["1"]` and `delete a[1]` are the same property (7.1.19).
    // Everything else is one of the two properties an array has beside them.
    if (objVal.asObject<HeapObjectHeader>()->flags == HeapKind::Array) {
        Rooted<Value> arrRoot{objVal};
        std::string keyText;
        return reportRefusedDelete(
            deleteArrayProperty(arrRoot, Value::fromString(keyHeader), keyText), strict, keyText);
    }
    if (objVal.asObject<HeapObjectHeader>()->flags == TypedArrayHeader::kFlags) {
        bool answered = false;
        const bool removed = typedArrayNumericDelete(objVal, Value::fromString(keyHeader), answered);
        if (answered) return reportRefusedDelete(removed, strict, rtKeyString(keyIndex));
    }
    if (std::string text; stringWrapperOwns(objVal, Value::fromString(keyHeader), text)) {
        return reportRefusedDelete(false, strict, text);
    }
    // 22.2.3.2: a RegExp's `lastIndex` is non-configurable, so its delete is
    // the refusal 10.1.10.1 step 3 gives — false, a TypeError in strict code.
    if (objVal.asObject<HeapObjectHeader>()->flags == RegExpHeader::kFlags &&
        rtKeyString(keyIndex) == "lastIndex") {
        return reportRefusedDelete(false, strict, "lastIndex");
    }

    // 10.4.6.10: deleting an EXPORTED name answers false — a namespace property
    // is non-configurable — and deleting anything else answers true, because it
    // was never there. The `!owner` fall-through below would answer true for
    // both, which is the wrong half of the pair.
    if (rtIsModuleNamespace(objVal)) {
        const bool exported =
            reinterpret_cast<ModuleNamespaceHeader*>(objVal.asObject<HeapObjectHeader>())
                ->indexOf(keyHeader) >= 0;
        return reportRefusedDelete(!exported, strict, rtKeyString(keyIndex));
    }

    // 10.5.10 [[Delete]]: the `deleteProperty` trap, or the target's delete.
    // Returns rather than falling through, because the whole question moves —
    // the proxy has no property table of its own for the tail below to walk.
    if (objVal.asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
        return rtProxyDelete(objVal, Value::fromString(keyHeader), strict);
    }

    if (refuseFunctionHeaderDelete(objVal, rtKeyString(keyIndex))) {
        return reportRefusedDelete(false, strict, rtKeyString(keyIndex));
    }
    objVal = prepareDeleteReceiver(objVal);
    ObjectHeader* owner = namedPropertyOwner(objVal);
    if (!owner) return true;
    return reportRefusedDelete(owner->deleteProperty(rtArena(), keyHeader), strict,
                               rtKeyString(keyIndex));
}

bool bronze_elem_delete(uint64_t objBits, uint64_t idxBits, bool strict) {
    recordElemCall("bronze_elem_delete", objBits, idxBits);
    Value objVal(objBits);
    Value idxVal(idxBits);
    if (objVal.isNull() || objVal.isUndefined()) {
        rtThrowTypeError("Cannot convert " +
                         std::string(objVal.isNull() ? "null" : "undefined") + " to object");
        return true;
    }
    if (!objVal.isObject()) return true;

    // 7.1.19 ToPropertyKey for an OBJECT key, before the receiver's header is
    // read: the conversion is a user `toString` and can collect, so the
    // receiver goes through a root and the helper is re-entered with the
    // primitive key every branch below was written for.
    if (rtKeyNeedsConversion(idxVal)) {
        Rooted<Value> objRoot{objVal};
        Rooted<Value> keyRoot{idxVal};
        keyRoot.set(rtToPropertyKey(keyRoot));
        return bronze_elem_delete(objRoot.get().rawBits(), keyRoot.get().rawBits(), strict);
    }

    // A map's key (dict_keyed.cpp): removed, or never there.
    if (rtIdKeyedDelete(objVal, idxVal)) return true;
    if (objVal.asObject<HeapObjectHeader>()->flags == HeapKind::Array) {
        Rooted<Value> arrRoot{objVal};
        std::string keyText;
        return reportRefusedDelete(deleteArrayProperty(arrRoot, idxVal, keyText), strict, keyText);
    }
    if (objVal.asObject<HeapObjectHeader>()->flags == TypedArrayHeader::kFlags) {
        bool answered = false;
        const bool removed = typedArrayNumericDelete(objVal, idxVal, answered);
        if (answered) {
            return reportRefusedDelete(
                removed, strict,
                idxVal.isString() ? rtUtf8Chars(idxVal.asString<StringHeader>())
                                  : rtUtf8Chars(rtValueToString(idxVal).asString<StringHeader>()));
        }
    }
    if (std::string text; stringWrapperOwns(objVal, idxVal, text)) {
        return reportRefusedDelete(false, strict, text);
    }
    // The same non-configurable `lastIndex` as the named entry above; a key
    // that is already a string is the only spelling that can name it, the
    // object-key case having been sent through the named entry.
    if (objVal.asObject<HeapObjectHeader>()->flags == RegExpHeader::kFlags &&
        idxVal.isString() && rtUtf8Chars(idxVal.asString<StringHeader>()) == "lastIndex") {
        return reportRefusedDelete(false, strict, "lastIndex");
    }

    if (objVal.asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
        return rtProxyDelete(objVal, idxVal, strict);
    }

    // 10.4.6.10: an export and `@@toStringTag` stay; nothing else was there.
    if (objVal.asObject<HeapObjectHeader>()->flags == HeapKind::ModuleNamespace) {
        if (idxVal.isSymbol()) {
            return reportRefusedDelete(idxVal.asSymbol<SymbolHeader>() != rtSymbolToStringTag(), strict, "<symbol>");
        }
        Rooted<Value> ns{objVal};
        Rooted<Value> key{rtValueToString(idxVal)};
        const auto* name = key.get().asString<StringHeader>();
        return reportRefusedDelete(!rtModuleNamespaceHasExport(ns.get(), name), strict, rtUtf8Chars(name));
    }

    // Only a function has the sealed header keys, so only a function's delete
    // spells the key out to ask.
    if (idxVal.isString() && objVal.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        const std::string text = rtUtf8Chars(idxVal.asString<StringHeader>());
        if (refuseFunctionHeaderDelete(objVal, text)) return reportRefusedDelete(false, strict, text);
    }
    {
        // The key is a primitive here and may be a heap string, so it rides
        // through the constructor's first write on a root.
        Rooted<Value> idxRoot{idxVal};
        objVal = prepareDeleteReceiver(objVal);
        idxVal = idxRoot.get();
    }
    ObjectHeader* owner = namedPropertyOwner(objVal);
    if (!owner) return true;
    // A SYMBOL key is already a property key, so ToPropertyKey is the identity
    // for it — and running ToString on one would throw where `delete o[sym]`
    // must simply remove the property. It also cannot allocate, so the owner
    // pointer taken above is still live.
    if (idxVal.isSymbol()) {
        return reportRefusedDelete(owner->deleteProperty(rtArena(), PropertyKey::fromValue(idxVal)),
                                   strict, "<symbol>");
    }
    // ToPropertyKey allocates the key string, so the owner is reached through
    // a root afterwards rather than through the pointer taken above.
    Rooted<Value> ownerRoot{Value::fromObject(owner)};
    Rooted<Value> key{rtValueToString(idxVal)};
    StringHeader* keyHeader = key.get().asString<StringHeader>();
    // The key's text is the refusal's message and nothing else: a delete
    // that removed its property, a cache evicting an entry, builds none.
    if (ownerRoot.get().asObject<ObjectHeader>()->deleteProperty(rtArena(), keyHeader)) return true;
    return reportRefusedDelete(false, strict, rtUtf8Chars(key.get().asString<StringHeader>()));
}

}  // extern "C"

}  // namespace bronze::runtime
