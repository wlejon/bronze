// The `in` operator (ECMA-262 13.10.1 RelationalExpression `in` ShiftExpression):
// `bronze_has_property` and its 2-way site-cell helper `bronze_has_property_cell`.

#include <cstdint>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/env.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/host_globals.h"
#include "runtime/intrinsic_additions.h"
#include "runtime/namespace.h"
#include "runtime/native_base.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/proxy.h"
#include "runtime/realm.h"
#include "runtime/regexp.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime {
namespace {

std::string keyText(Value key) {
    Rooted<Value> str{rtValueToString(key)};
    return rtAsciiChars(str.get().asString<StringHeader>());
}

bool plainObjectHas(ObjectHeader* holder, PropertyKey name) {
    for (uint32_t depth = 0; depth <= 1000; ++depth) {
        uint32_t slot = 0;
        if (holder->shape && holder->shape->lookupProperty(name, slot)) return true;
        if (!holder->shape) return false;
        const Value proto = holder->shape->prototypeValue();
        if (!proto.isObject()) return false;
        if (proto.asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
            const Value key = name.isSymbol() ? name.toValue() : rtKeyAsValue(name.string());
            return rtProxyHas(proto, key);
        }
        if (holder->header.flags != HeapKind::Function && rtIsExoticLink(proto)) {
            Rooted<Value> link{proto};
            Rooted<Value> key{name.isSymbol() ? name.toValue() : rtKeyAsValue(name.string())};
            return rtLinkHas(link, key);
        }
        ObjectHeader* next = holder->header.flags == HeapKind::Function
                                 ? rtStaticsAncestor(holder, 1)
                                 : holder->protoAncestor(1);
        if (!next) return false;
        holder = next;
    }
    rtThrowTypeError("prototype chain too deep (a cycle?)");
}

static_assert(HeapKind::Count == 21,
              "a HeapKind was added or removed: give `in` an arm for it in the two switches "
              "below, or refuse it there by name. A kind with no arm used to fall through to "
              "a cast that read its payload's first word as a Shape*.");

[[noreturn]] void refuseInternalKind(uint16_t kind) {
    if (kind == HeapKind::SlotBlock) fatal("internal: 'in' on an object's slot block");
    if (kind == HeapKind::ValueBlock || kind == HeapKind::NumberBlock) {
        fatal("internal: 'in' on an element or entry block");
    }
    if (kind == EnvHeader::kFlags) fatal("internal: 'in' on an environment record");
    fatal("internal: 'in' on an iteration record");
}

bool hasSymbolProperty(Rooted<Value>& objRoot, Value key) {
    const uint16_t kind = objRoot.get().asObject<HeapObjectHeader>()->flags;
    ObjectHeader* holder = nullptr;
    switch (kind) {
        case HeapKind::Plain:
        case HeapKind::TypedArray:
        case HeapKind::ArrayBuffer:
        case HeapKind::DataView:
        case HeapKind::RegExp:
            holder = reinterpret_cast<ObjectHeader*>(objRoot.get().asObject<HeapObjectHeader>());
            break;
        case HeapKind::Function: {
            const PropertyKey name = PropertyKey::fromValue(key);
            if (plainObjectHas(objRoot.get().asObject<ObjectHeader>(), name)) return true;
            Rooted<Value> fp{rtFunctionPrototypeObject()};
            if (plainObjectHas(fp.get().asObject<ObjectHeader>(), name)) return true;
            holder = rtObjectPrototype().asObject<ObjectHeader>();
            break;
        }
        case HeapKind::Array: {
            Rooted<Value> keyRoot{key};
            PropertyInfo own;
            const auto* arr = objRoot.get().asObject<ArrayHeader>();
            if (arr->shape && arr->shape->lookupProperty(PropertyKey::fromValue(key), own)) return true;
            const Value given = rtExoticSubclassPrototype(objRoot.get());
            const Value proto = given.isUndefined() ? rtArrayPrototypeObject() : given;
            return proto.isObject() && bronze_has_property(keyRoot.get().rawBits(), proto.rawBits());
        }
        case HeapKind::ModuleNamespace:
            return key.asSymbol<SymbolHeader>() == rtSymbolToStringTag();
        case HeapKind::Proxy:
            return rtProxyHas(objRoot.get(), key);
        case HeapKind::Iterator:
        case HeapKind::Env:
        case HeapKind::SlotBlock:
        case HeapKind::ValueBlock:
        case HeapKind::NumberBlock:
            refuseInternalKind(kind);
        default:
            fatal((std::string("internal: 'in' with a symbol key on ") +
                   rtObjectKindName(objRoot.get()) + ", a heap kind the operator has no arm for")
                      .c_str());
    }
    return plainObjectHas(holder, PropertyKey::fromValue(key));
}

bool hasNamedProperty(Rooted<Value>& objRoot, const std::string& key) {
    HeapObjectHeader* hdr = objRoot.get().asObject<HeapObjectHeader>();
    uint32_t index = 0;
    switch (hdr->flags) {
        case HeapKind::Array: {
            auto* arr = reinterpret_cast<ArrayHeader*>(hdr);
            if (key == "length") return true;
            if (rtIsIntegerLikeKey(key, index)) {
                if (arr->hasElem(index)) return true;
                if (rtArrayChainHoldsIndex(objRoot.get())) return rtArrayInheritedHas(objRoot, index);
            }
            {
                Rooted<Value> keyStr{rtMakeString(key)};
                PropertyInfo info;
                if (rtArrayOwnNamed(objRoot.get(), keyStr.get().asString<StringHeader>(), info)) {
                    return true;
                }
                // A subclass instance, or an array given a prototype: that
                // chain answers, and is the whole of it.
                const Value proto = rtExoticSubclassPrototype(objRoot.get());
                if (!proto.isUndefined()) {
                    return proto.isObject() && bronze_has_property(keyStr.get().rawBits(), proto.rawBits());
                }
            }
            if (rtArrayHasMember(key)) return true;
            break;
        }
        case HeapKind::TypedArray: {
            auto* view = reinterpret_cast<TypedArrayHeader*>(hdr);
            if (rtIsIntegerLikeKey(key, index)) return index < view->length;
            if (rtIsCanonicalNumericString(key)) return false;
            [[fallthrough]];
        }
        case HeapKind::RegExp:
            if (hdr->flags == HeapKind::RegExp && key == "lastIndex") return true;
            [[fallthrough]];
        case HeapKind::ArrayBuffer:
        case HeapKind::DataView:
        case HeapKind::Plain: {
            if (Value data; rtStringWrapperData(objRoot.get(), data)) {
                if (rtStringDataHasOwnKey(data, key)) return true;
            }
            Rooted<Value> keyStr{rtMakeString(key)};
            auto* holder =
                reinterpret_cast<ObjectHeader*>(objRoot.get().asObject<HeapObjectHeader>());
            return plainObjectHas(holder, keyStr.get().asString<StringHeader>());
        }
        case HeapKind::ModuleNamespace: {
            Rooted<Value> keyStr{rtMakeString(key)};
            return rtModuleNamespaceHasExport(objRoot.get(),
                                              keyStr.get().asString<StringHeader>());
        }
        case HeapKind::Proxy: {
            Rooted<Value> keyStr{rtMakeString(key)};
            return rtProxyHas(objRoot.get(), keyStr.get());
        }
        case HeapKind::Function: {
            if (key == "prototype") {
                return objRoot.get().asObject<FunctionHeader>()->hasPrototypeProperty();
            }
            // Its own, or %Function.prototype%'s.
            if ((key == "length" || key == "name") &&
                (objRoot.get().asObject<FunctionHeader>()->ownsHeaderKey(key) ||
                 objRoot.get().asObject<FunctionHeader>()->parent.isUndefined())) {
                return true;
            }
            Rooted<Value> keyStr{rtMakeString(key)};
            if (plainObjectHas(objRoot.get().asObject<ObjectHeader>(),
                               keyStr.get().asString<StringHeader>())) {
                return true;
            }
            Rooted<Value> fpBox{rtFunctionPrototypeObject()};
            if (plainObjectHas(fpBox.get().asObject<ObjectHeader>(),
                               keyStr.get().asString<StringHeader>())) {
                return true;
            }
            break;
        }
        case HeapKind::Iterator:
        case HeapKind::Env:
        case HeapKind::SlotBlock:
        case HeapKind::ValueBlock:
        case HeapKind::NumberBlock:
            refuseInternalKind(hdr->flags);
        default:
            fatal((std::string("internal: 'in' on ") + rtObjectKindName(objRoot.get()) +
                   ", a heap kind the operator has no arm for")
                      .c_str());
    }
    return rtObjectProtoHasMember(key);
}

struct HasPropMemoEntry {
    const Shape* shape{nullptr};
    const StringHeader* key{nullptr};
    uint64_t epoch{0};
    bool result{false};
};
constexpr uint32_t kHasPropMemoSize = 256;
thread_local HasPropMemoEntry t_hasPropMemo[kHasPropMemoSize];

bool hasPropertyWalk(uint64_t keyBits, uint64_t objBits) {
    Rooted<Value> objRoot{Value(objBits)};
    if (!objRoot.get().isObject()) {
        rtThrowTypeError("Cannot use 'in' operator: the right-hand side is not an object");
        return false;
    }
    if (Value(keyBits).isSymbol()) return hasSymbolProperty(objRoot, Value(keyBits));
    if (uint32_t index = 0; Value(keyBits).isNumber() &&
                            objRoot.get().asObject<HeapObjectHeader>()->flags == HeapKind::Array &&
                            rtValueToElementIndex(Value(keyBits), index) &&
                            objRoot.get().asObject<ArrayHeader>()->hasElem(index)) {
        return true;
    }
    if (Value(keyBits).isString() && objRoot.get().asObject<HeapObjectHeader>()->flags == HeapKind::Plain) {
        if (Value data; !rtStringWrapperData(objRoot.get(), data)) {
            return plainObjectHas(objRoot.get().asObject<ObjectHeader>(),
                                  PropertyKey::forString(Value(keyBits).asString<StringHeader>()));
        }
    }
    return hasNamedProperty(objRoot, keyText(Value(keyBits)));
}

// The running realm's global object, whose absent names the host is asked for.
bool isCurrentGlobal(Value obj) {
    if (!obj.isObject() || obj.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const Shape* shape = obj.asObject<ObjectHeader>()->shape;
    return shape != nullptr && rtMaybeGlobalObjectShape(shape) && rtRealmOfGlobal(obj) == rtCurrentRealm();
}

bool hasProperty(uint64_t keyBits, uint64_t objBits) {
    const Value keyVal(keyBits);
    const Value objVal(objBits);
    if (objVal.isObject() && keyVal.isString() &&
        objVal.asObject<HeapObjectHeader>()->flags == HeapKind::Plain &&
        !rtIntrinsicAdditionsAny()) {
        auto* obj = objVal.asObject<ObjectHeader>();
        const Shape* shape = obj->shape;
        auto* str = keyVal.asString<StringHeader>();
        if (shape != nullptr && !shape->isDictionary() && !shape->uncacheable) {
            const PropertyKey pkey = PropertyKey::forString(str);
            const uint64_t ep = protoMutationEpoch();
            if (pkey.immortal()) {
                const uint32_t idx = static_cast<uint32_t>(
                    ((reinterpret_cast<uintptr_t>(shape) >> 4) ^ (reinterpret_cast<uintptr_t>(str) >> 4)) &
                    (kHasPropMemoSize - 1u));
                HasPropMemoEntry& slot = t_hasPropMemo[idx];
                if (slot.shape == shape && slot.key == str && slot.epoch == ep) {
                    return slot.result;
                }
                if (obj->chainIsCacheable()) {
                    if (Value data; !rtStringWrapperData(objVal, data)) {
                        const bool ans = plainObjectHas(obj, pkey);
                        slot.shape = shape;
                        slot.key = str;
                        slot.epoch = ep;
                        slot.result = ans;
                        return ans;
                    }
                }
            } else if (obj->chainIsCacheable()) {
                if (Value data; !rtStringWrapperData(objVal, data)) {
                    return plainObjectHas(obj, pkey);
                }
            }
        }
    }
    Rooted<Value> objRoot{objVal};
    Rooted<Value> keyRoot{keyVal};
    if (hasPropertyWalk(keyBits, objBits)) return true;
    if (!rtIntrinsicAdditionsAny()) return false;
    if (keyRoot.get().isObject()) return false;
    if (!keyRoot.get().isString() && !keyRoot.get().isSymbol()) {
        keyRoot.set(rtValueToString(keyRoot.get()));
    }
    return rtIntrinsicAdditionHas(objRoot, PropertyKey::fromValue(keyRoot.get()));
}

}  // namespace

extern "C" {

bool bronze_has_property(uint64_t keyBits, uint64_t objBits) {
    recordHelperCall("bronze_has_property");
    if (Value(keyBits).isObject() && Value(objBits).isObject()) {
        Rooted<Value> obj{Value(objBits)};
        Rooted<Value> key{Value(keyBits)};
        key.set(rtToPropertyKey(key));
        return bronze_has_property(key.get().rawBits(), obj.get().rawBits());
    }
    if (!isCurrentGlobal(Value(objBits))) return hasProperty(keyBits, objBits);
    Rooted<Value> obj{Value(objBits)};
    Rooted<Value> key{Value(keyBits)};
    key.set(rtToPropertyKey(key));
    if (hasProperty(key.get().rawBits(), obj.get().rawBits())) return true;
    // The named globals (host_globals.h), as a read of the name finds them.
    return key.get().isString() && rtNamedGlobalLookup(rtUtf8Chars(key.get().asString<StringHeader>())).found;
}

bool bronze_has_property_cell(uint64_t keyBits, uint64_t objBits, uint64_t* cell) {
    if (cell != nullptr) {
        const Value keyVal(keyBits);
        const Value objVal(objBits);
        if (objVal.isObject() && keyVal.isString() &&
            objVal.asObject<HeapObjectHeader>()->flags == HeapKind::Plain &&
            !rtIntrinsicAdditionsAny()) {
            auto* obj = objVal.asObject<ObjectHeader>();
            const Shape* shape = obj->shape;
            auto* str = keyVal.asString<StringHeader>();
            if (shape != nullptr && obj->internalSlotCount() == 0 && !rtMaybeGlobalObjectShape(shape) &&
                !shape->isDictionary() && !shape->uncacheable && str->isArena()) {
                const PropertyKey pkey = PropertyKey::forString(str);
                const uint64_t ep = protoMutationEpoch();
                const uint32_t idx = static_cast<uint32_t>(
                    ((reinterpret_cast<uintptr_t>(shape) >> 4) ^ (reinterpret_cast<uintptr_t>(str) >> 4)) &
                    (kHasPropMemoSize - 1u));
                HasPropMemoEntry& slot = t_hasPropMemo[idx];
                bool haveAns = false;
                bool ans = false;
                if (slot.shape == shape && slot.key == str && slot.epoch == ep) {
                    ans = slot.result;
                    haveAns = true;
                } else if (obj->chainIsCacheable()) {
                    if (Value data; !rtStringWrapperData(objVal, data)) {
                        ans = plainObjectHas(obj, pkey);
                        slot.shape = shape;
                        slot.key = str;
                        slot.epoch = ep;
                        slot.result = ans;
                        haveAns = true;
                    }
                }
                if (haveAns) {
                    recordHelperCall("bronze_has_property");
                    const uint64_t shapeWord = reinterpret_cast<uint64_t>(shape);
                    const uint64_t oldShape0 = cell[0];
                    const uint64_t oldKey0 = cell[1];
                    const uint64_t oldWord4 = cell[4];
                    cell[0] = 0;
                    if ((oldWord4 >> 2) == ep && oldShape0 != 0 &&
                        !(oldShape0 == shapeWord && oldKey0 == keyBits)) {
                        cell[2] = oldShape0;
                        cell[3] = oldKey0;
                        cell[4] = (ep << 2) | ((oldWord4 & 1u) << 1) | uint64_t(ans ? 1u : 0u);
                    } else {
                        cell[2] = 0;
                        cell[3] = 0;
                        cell[4] = (ep << 2) | uint64_t(ans ? 1u : 0u);
                    }
                    cell[1] = keyBits;
                    cell[0] = shapeWord;
                    return ans;
                }
            }
        }
    }
    return bronze_has_property(keyBits, objBits);
}

}  // extern "C"

}  // namespace bronze::runtime
