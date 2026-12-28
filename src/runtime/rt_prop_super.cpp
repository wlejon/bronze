// `super.k` and `super[k]` reads (bronze_super_get, bronze_super_elem_get).
// The walk starts at the home object's prototype and an accessor runs with
// `this` as its receiver; `super.k = v` is a write and lives in
// rt_prop_write.cpp.

#include <string>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_prop_mega.h"
#include "runtime/rt_property.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {

// `super.k` where the home object's prototype keeps members beside its shape
// (a static element's base constructor, an array): a static of its own, else
// the generic walk from it (rt_exotic_link.cpp), `this` the receiver.
static Value superLinkRead(Rooted<Value>& base, Rooted<Value>& key, Rooted<Value>& receiver) {
    if (base.get().asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        auto* fnObj = base.get().asObject<ObjectHeader>();
        PropertyInfo info;
        if (fnObj->shape && fnObj->shape->lookupProperty(PropertyKey::fromValue(key.get()), info)) {
            return fnObj->getProp(rtHeap(), key, /*ic=*/nullptr, receiver.slot_ptr());
        }
    }
    return rtLinkGet(base, key, receiver);
}

extern "C" {

// `super.k` — a read of the PARENT prototype's property, with `this` as the
// receiver (ECMA-262 13.3.7.3, MakeSuperPropertyReference). For a method the
// receiver makes no difference: the value is the same function object either
// way, which is why lowering could spell `super.m` as an ordinary read for as
// long as bronze had no accessors. For a GETTER it is the whole difference —
// running it against the prototype would read the prototype's fields on every
// instance, silently.
uint64_t bronze_super_get(uint64_t protoBits, uint32_t keyIndex, uint64_t thisBits) {
    recordPropCall("bronze_super_get", keyIndex, nullptr);
    Value protoVal(protoBits);
    StringHeader* keyHeader = rtKeyHeader(keyIndex);
    if (!keyHeader) fatal("super property read with an unregistered key index");

    if (protoVal.isNull() || protoVal.isUndefined()) {
        return rtThrowTypeError("Cannot read properties of " +
                                std::string(protoVal.isNull() ? "null" : "undefined") +
                                " (reading '" + std::string(rtKeyString(keyIndex)) + "')")
            .rawBits();
    }

    Rooted<Value> receiver{Value(thisBits)};
    Rooted<Value> protoRoot{protoVal};

    if (protoVal.isObject() && protoVal.asObject<HeapObjectHeader>()->flags == HeapKind::Proxy) {
        Rooted<Value> key(Value::fromString(keyHeader));
        return rtProxyGet(protoRoot.get(), key.get(), receiver.get()).rawBits();
    }

    if (protoVal.isObject() && rtIsExoticLink(protoVal)) {
        Rooted<Value> key(Value::fromString(keyHeader));
        return superLinkRead(protoRoot, key, receiver).rawBits();
    }
    if (!protoVal.isObject() ||
        !HeapKind::shapeNamesPrototype(protoVal.asObject<HeapObjectHeader>()->flags)) {
        fatal("internal: super property read on a base whose prototype is not an object");
    }
    Rooted<Value> key(Value::fromString(keyHeader));
    auto* protoObj = protoRoot.get().asObject<ObjectHeader>();
    Shape* protoShape = protoObj->shape;
    if (protoShape != nullptr && protoShape->receiverReadCacheable()) {
        if (InlineCache* hit = rtMegaPropProbe(protoShape, keyIndex)) {
            if (hit->describes(protoShape) && !hit->isAccessor()) {
                const uint32_t depth = hit->realDepth();
                if (depth == 0) return protoObj->getSlot(hit->cached_slot).rawBits();
                bool crossedDict = false;
                if (ObjectHeader* holder = protoObj->cachedProtoHolder(depth, crossedDict);
                    holder && !crossedDict) {
                    return holder->getSlot(hit->cached_slot).rawBits();
                }
            }
        }
        // Cacheable own or chain data lookup: populate TLS mega_prop so
        // `__bronze_super_get_stub` hits subsequent reads inline.
        const PropertyKey pkey = PropertyKey::forString(keyHeader);
        ObjectHeader* holder = protoObj;
        for (uint32_t depth = 0; depth <= ObjectHeader::kMaxPrototypeDepth; ++depth) {
            PropertyInfo info;
            if (holder->shape && holder->shape->lookupProperty(pkey, info)) {
                if (info.accessor) break;
                bool crossedDict = false;
                if (depth == 0 || protoObj->cachedProtoHolder(depth, crossedDict) == holder) {
                    if (protoShape->isDictionary() && protoShape->dict != nullptr) {
                        protoShape->dict->was_read_cached = true;
                    }
                    rtMegaPropFillSlot(protoShape, keyIndex, info.slot, depth);
                }
                return holder->getSlot(info.slot).rawBits();
            }
            if (!holder->shape) break;
            const Value nextProto = holder->shape->prototypeValue();
            if (!nextProto.isObject()) break;
            auto* nextHdr = nextProto.asObject<HeapObjectHeader>();
            if (nextHdr->flags == HeapKind::Proxy || !HeapKind::shapeNamesPrototype(nextHdr->flags) ||
                rtIsExoticLink(nextProto)) {
                break;
            }
            holder = reinterpret_cast<ObjectHeader*>(nextHdr);
        }
    }
    return protoRoot.get()
        .asObject<ObjectHeader>()
        ->getProp(rtHeap(), key, /*ic=*/nullptr, receiver.slot_ptr())
        .rawBits();
}

uint64_t bronze_delete_super(uint64_t protoBits) {
    recordHelperCall("bronze_delete_super");
    (void)protoBits;
    return rtThrowReferenceError("Unsupported reference to 'super'").rawBits();
}

uint64_t bronze_super_elem_get(uint64_t protoBits, uint64_t keyBits, uint64_t thisBits) {
    Value protoVal(protoBits);
    if (protoVal.isNull() || protoVal.isUndefined()) {
        return rtThrowTypeError("Cannot read properties of " +
                                std::string(protoVal.isNull() ? "null" : "undefined"))
            .rawBits();
    }
    Rooted<Value> protoRoot{protoVal};
    Rooted<Value> keyRoot{Value(keyBits)};
    Rooted<Value> receiver{Value(thisBits)};

    // A string or a symbol: the walks below take a key, not a Number or a boolean.
    keyRoot.set(rtPropertyKeyValue(keyRoot.get()));

    if (protoVal.isObject() && protoVal.asObject<HeapObjectHeader>()->flags == HeapKind::Proxy) {
        return rtProxyGet(protoRoot.get(), keyRoot.get(), receiver.get()).rawBits();
    }

    if (protoRoot.get().isObject() && rtIsExoticLink(protoRoot.get())) {
        return superLinkRead(protoRoot, keyRoot, receiver).rawBits();
    }
    if (!protoVal.isObject() ||
        !HeapKind::shapeNamesPrototype(protoVal.asObject<HeapObjectHeader>()->flags)) {
        return bronze_elem_get(protoRoot.get().rawBits(), keyRoot.get().rawBits());
    }

    return protoRoot.get()
        .asObject<ObjectHeader>()
        ->getProp(rtHeap(), keyRoot, /*ic=*/nullptr, receiver.slot_ptr())
        .rawBits();
}

}  // extern "C"

}  // namespace bronze::runtime
