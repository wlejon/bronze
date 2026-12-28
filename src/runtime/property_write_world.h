#pragma once

#include "runtime/accessor.h"
#include "runtime/fn.h"
#include "runtime/property_read_world.h"
#include "runtime/property_write.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_state.h"
#include "runtime/shape_leave.h"
#include "runtime/slot_repr.h"

namespace bronze::runtime {

// What a write asks of an object's shape about the name `name`.
struct NamedWriteWorld : ChainWorld {
    struct Own {
        uint32_t slot = 0;
        bool accessor = false;
        bool writable = false;
        bool frozen = false;  // read-only since a freeze
    };
    const PropertyKey& name;

    bool own(Shape s, Own& out) const {
        PropertyInfo info;
        if (!s->lookupProperty(name, info)) return false;
        out = {info.slot, info.accessor, info.writable, info.frozen};
        return true;
    }
    Value setterValue(Object o, uint32_t slot) const { return o->getSlot(slot + 1); }
    bool extensible(Shape s) const noexcept { return !s->isDictionary() || s->dict->extensible; }
    // A HARDENED intrinsic's (lockdown.h): a write below it defines the
    // receiver's own property, the override-mistake fix.
    bool overridable(Shape s, const Own& own) const noexcept { return own.frozen && s->isDictionary() && s->dict->hardened; }
};

// A write by an entry of a site or a table (property_write.h
// writeThroughEntry): ends in why it was refused, if it was.
struct EntryWriteWorld : ChainWorld {
    using Done = SetRefusal;
    Value receiver;
    Value val;

    Value setterValue(Object o, uint32_t slot) const { return o->getSlot(slot + 1); }
    Done store(Object o, uint32_t slot) const {
        // setSlot, which asks the shape what the slot holds (slot_repr.h).
        const_cast<ObjectHeader*>(o)->setSlot(slot, val);
        return SetRefusal::None;
    }
    Done callSetter(Value setter) const {
        Rooted<Value> recv{receiver};
        Rooted<Value> value{val};
        bool noSetter = false;
        bronze::callSetter(setter, recv, value, &noSetter);
        return noSetter ? SetRefusal::NoSetter : SetRefusal::None;
    }
    Done refuseNoSetter() const { return SetRefusal::NoSetter; }
    // An add is setProp's, which has the key.
    bool isPlainAddOf(Shape, Shape, uint32_t) const { return false; }
    Done addAs(Object, Shape, uint32_t) const { return SetRefusal::None; }
};

// A computed one, by an entry of `name`; null for a key that is no string.
// Adds too, to an object that is nobody's prototype and that nothing watches.
struct ElementEntryWriteWorld : EntryWriteWorld {
    const StringHeader* name = nullptr;

    bool isPlainAddOf(Shape next, Shape shape, uint32_t slot) const {
        return name != nullptr && next->parent == shape && next->slot_index == slot && next->enumerable &&
               !next->accessor && next->writable && next->configurable && !next->repr_generalized &&
               slotReprFits(next->repr, val) && !shape->used_as_prototype && next->key.isString() &&
               (next->key.string() == name || next->key.string()->equals(*name)) &&
               receiver.asObject<ObjectHeader>()->isBarePlain() && !rtMaybeGlobalObjectShape(shape);
    }
    Done addAs(Object, Shape next, uint32_t slot) const {
        auto* obj = receiver.asObject<ObjectHeader>();
        noteShapeLeave(obj->shape, next, ShapeLeave::Add);
        if (slot < ObjectHeader::kOverflowSlot || slot - ObjectHeader::kOverflowSlot < obj->overflowCapacity()) {
            obj->shape = next;
            obj->setSlot(slot, val);
            return SetRefusal::None;
        }
        Rooted<Value> self{receiver};
        Rooted<Value> value{val};
        ObjectHeader* live = ObjectHeader::ensureSlots(rtHeap(), self, slot + 1);
        live->shape = next;
        live->setSlot(slot, value.get());
        return SetRefusal::None;
    }
};

}  // namespace bronze::runtime
