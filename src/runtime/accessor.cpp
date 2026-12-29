// Accessor properties: a property that is a PAIR OF FUNCTIONS rather than a
// value in a slot. Defining one is here; reading and writing through one is
// object.cpp's property path, which is the only thing that knows a receiver.

#include "runtime/accessor.h"
#include "runtime/upkeep_world.h"

#include <string>

#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/heap.h"
#include "runtime/object.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/shape_leave.h"

namespace bronze {

namespace {

// An accessor half is either `undefined` (the half was never written) or
// callable (6.2.6.5): a function, or a Proxy of one. Anything else means a slot
// pair was built from something that is not an accessor, which is a runtime bug
// and not a program error.
Value callHalf(Value half, const char* which, Rooted<Value>& receiver, uint32_t argc, Value* argv) {
    if (half.isObject() && half.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        // 10.2.1 [[Call]]: `new.target` is undefined in it, whatever the
        // construction it is reached from.
        if (rtEntersWithoutScope(half.asObject<FunctionHeader>())) {
            return half.asObject<FunctionHeader>()->call(receiver.get(), argc, argv);
        }
        Rooted<Value> held{half};
        runtime::NewTargetScope scope(Value::fromUndefined());
        return held.get().asObject<FunctionHeader>()->call(receiver.get(), argc, argv);
    }
    if (!runtime::rtIsCallableValue(half)) {
        fatal((std::string("internal: a property's ") + which + " slot holds something that is not callable").c_str());
    }
    static_assert(sizeof(Value) == sizeof(uint64_t));
    return Value(bronze_dynamic_call(half.rawBits(), receiver.get().rawBits(), argc,
                                     reinterpret_cast<const uint64_t*>(argv)));
}

}  // namespace

Value callGetter(Value getter, Rooted<Value>& receiver) {
    if (getter.isUndefined()) return getter;
    return callHalf(getter, "getter", receiver, 0, nullptr);
}

void callSetter(Value setter, Rooted<Value>& receiver, Rooted<Value>& value,
                bool* noSetter) {
    if (setter.isUndefined()) {
        // A get-only property written to: 10.1.9.2 step 5.c returns false. What
        // that MEANS is decided two frames up, by whether the reference was
        // strict — a sloppy write is the silent no-op `accessor_properties`
        // pins, a strict one is a TypeError — so this reports and does not
        // choose.
        if (noSetter) *noSetter = true;
        return;
    }
    // The argument buffer is the ROOT's slot, so the value stays live across
    // whatever the setter allocates before it copies its parameter out.
    callHalf(setter, "setter", receiver, 1, value.slot_ptr());
}

// `get k() {}` and `set k(v) {}` define ONE property with two halves, so the
// second half of a name must find the first rather than create a rival
// property. Three ways in, in the order the cost rises:
//
//  - the name is already an accessor here: both halves have a home, and the
//    shape does not change. That is what makes `{ get x() {}, set x(v) {} }`
//    one property, and what lets two literals written the same way share a
//    hidden class;
//  - the object is a dictionary already: an entry, at the position it has;
//  - the name is an own DATA property: the transition tree cannot widen a
//    one-slot property into a two-slot one without renumbering slots it
//    shares with other objects, so this is exactly the case dictionary mode
// exists for.
void ObjectHeader::defineAccessor(Heap& heap, NonMovingArena& arena, Rooted<Value>& self,
                                  Rooted<Value>& key, Rooted<Value>& getter,
                                  Rooted<Value>& setter, bool enumerable, bool configurable) {
    const PropertyKey name = PropertyKey::fromValue(key.get());
    if (!name.valid()) {
        runtime::rtThrowTypeError("property name must be a string or a symbol");
        return;
    }
    if (ObjectHeader* target = self.get().asObject<ObjectHeader>();
        target->shape && runtime::rtMaybeGlobalObjectShape(target->shape)) {
        runtime::rtNoteGlobalObjectWrite(target, name);
    }
    if (!self.get().isObject()) {
        runtime::rtThrowTypeError("an accessor defined on a value that is not an object");
        return;
    }
    auto* obj = self.get().asObject<ObjectHeader>();
    if (!obj->shape) {
        runtime::rtThrowTypeError("internal: an accessor defined on an object with no shape");
        return;
    }

    uint32_t slot = 0;
    PropertyInfo own;
    const bool hasOwn = obj->shape->lookupProperty(name, own);
    if (hasOwn && own.accessor && own.enumerable == enumerable &&
        own.configurable == configurable) {
        slot = own.slot;
        // The pair is rewritten in place, so no shape moves; on a prototype
        // the epoch has to. The latches that verify a prototype's getters
        // only when the epoch changes (rtTypedArrayChainPristine, which
        // generated code's inline view `length` reads too) would otherwise
        // keep answering for the getter this call replaced.
        if (obj->shape->used_as_prototype) bumpProtoMutationEpoch();
    } else if (obj->shape->isDictionary()) {
        obj = dictDefine(heap, arena, self, name, enumerable, /*accessor=*/true, slot, configurable);
        if (hasOwn && obj->shape->used_as_prototype) bumpProtoMutationEpoch();
    } else if (hasOwn || obj->shape->slotsUsedAfterAdd(2) > Shape::kDictionaryThreshold ||
               obj->shape->refusesNewTransition(name)) {
        // A redefinition the chain cannot express, or the map-sized object
        // `setProp` moves for the same reason (a pair is two slots, so the
        // test is on the second).
        toDictionary(arena, self);
        obj = dictDefine(heap, arena, self, name, enumerable, /*accessor=*/true, slot, configurable);
        if (hasOwn && obj->shape->used_as_prototype) bumpProtoMutationEpoch();
    } else {
        // An add on a shape-chain object, exactly like `setProp`'s: if this
        // object is somebody's prototype, the pair just defined shadows what
        // every depth > 0 entry below it points at.
        runtime::HeapUpkeep world{obj};
        runtime::readyNodeAdd(world);
        Shape* next = obj->shape->addProperty(arena, heap, key, slot, enumerable,
                                              /*is_accessor=*/true, /*is_writable=*/true,
                                              configurable);
        runtime::noteShapeLeave(obj->shape, next, ShapeLeave::Add);
        obj = ensureSlots(heap, self, slot + 2);
        obj->shape = next;
        // A pair starts empty, so the half this call does not write reads as
        // absent rather than as whatever the slot last held.
        obj->setSlot(slot, Value::fromUndefined());
        obj->setSlot(slot + 1, Value::fromUndefined());
    }

    if (!getter.get().isUndefined()) obj->setSlot(slot, getter.get());
    if (!setter.get().isUndefined()) obj->setSlot(slot + 1, setter.get());
    // Re-read the key from its root: `dictDefine`, `addProperty`, and
    // `ensureSlots` above may have triggered a moving collection that evacuated
    // a young heap-string `name`.
    const PropertyKey liveName = PropertyKey::fromValue(key.get());
    if (liveName.isSymbol()) runtime::rtNoteSymbolKeyAdded(liveName);
}

}  // namespace bronze
