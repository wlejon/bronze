#pragma once

#include "runtime/accessor.h"
#include "runtime/fatal.h"
#include "runtime/object.h"
#include "runtime/property_key.h"
#include "runtime/property_read.h"
#include "runtime/proxy.h"
#include "runtime/rt_property.h"
#include "runtime/shape.h"
#include "runtime/tls_block.h"

namespace bronze::runtime {

// The world property_read.h's templates run in here: objects, their shapes and
// the thread's prototype epoch. Raw pointers throughout: nothing asked of it
// allocates but `callGetter`, after which nothing of a read is used.
struct ChainWorld {
    using Object = const ObjectHeader*;
    using Shape = bronze::Shape*;
    using Value = bronze::Value;
    using SlotNumber = uint32_t;

    uint32_t depthLimit() const noexcept { return ObjectHeader::kMaxPrototypeDepth; }
    Shape shapeOf(Object o) const noexcept { return o->shape; }
    bool hasShape(Shape s) const noexcept { return s != nullptr; }
    bool sameObject(Object a, Object b) const noexcept { return a == b; }
    Value slotValue(Object o, uint32_t slot) const { return o->getSlot(slot); }
    Value prototype(Shape s) const noexcept { return s->prototypeValue(); }
    bool isObject(Value v) const noexcept { return v.isObject(); }
    bool isUndefined(Value v) const noexcept { return v.isUndefined(); }
    Value undefined() const noexcept { return Value::fromUndefined(); }
    bool linkIsProxy(Value v) const noexcept { return kind(v) == ProxyHeader::kFlags; }
    bool linkIsExotic(Value v) const noexcept { return rtIsExoticLink(v); }
    bool linkHasShape(Value v) const noexcept { return HeapKind::shapeNamesPrototype(kind(v)); }
    Object asObject(Value v) const noexcept { return reinterpret_cast<Object>(v.asObject<HeapObjectHeader>()); }
    bool hazard() const noexcept { return rtTls()->array_index_hazard != 0; }
    uint64_t epoch() const noexcept { return protoMutationEpoch(); }
    bool linkCacheable(Shape s) const noexcept { return s->protoLinkCacheable(); }
    bool closedOrShaped(Shape s) const noexcept { return s->readCacheable(); }
    bool receiverCacheable(Shape s) const noexcept { return s->receiverReadCacheable(); }
    bool marked(Shape s) const noexcept { return s->used_as_prototype; }
    bool isDictionary(Shape s) const noexcept { return s->isDictionary(); }

private:
    static uint16_t kind(Value v) noexcept { return v.asObject<HeapObjectHeader>()->flags; }
};

// The same with something to be a getter's `this`: what a cached read needs.
struct EntryReadWorld : ChainWorld {
    explicit EntryReadWorld(Value receiver) : receiver_(receiver) {}
    Value callGetter(Value getter) const {
        Rooted<Value> self{receiver_};
        return bronze::callGetter(getter, self);
    }

private:
    Value receiver_;
};

// What `entry` answers for a read of `object`, with `receiver` as an accessor's
// `this`; false when it does not speak of the object any more.
inline bool rtReadThroughEntry(const ObjectHeader* object, Value receiver, const InlineCache& entry, Value& out) {
    EntryReadWorld world{receiver};
    return readThroughEntry(world, object, entry, out);
}

}  // namespace bronze::runtime
