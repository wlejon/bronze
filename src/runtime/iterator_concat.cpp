// ES2026 Iterator.concat(...items) (proposal-iterator-sequencing).
//
// Validates every argument upfront (each item must be an object with a
// callable [Symbol.iterator] method fetched eagerly before returning the lazy
// iterator), then lazily opens and yields from each iterable in turn,
// forwarding `.return()` to any currently open inner iterator on early exit.

#include <cstdint>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/iterator.h"
#include "runtime/iterator_helpers_internal.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime::iterator_helpers {

namespace {

enum ConcatSlot : uint32_t {
    Brand = 0,
    Items,       // Array of [iterable0, method0, iterable1, method1, ...]
    Index,       // F64 cursor into Items (step 2)
    Inner,       // Currently open inner iterator (or undefined)
    InnerNext,   // Inner's `next` method (or undefined)
    State,       // 0 = suspended-start, 1 = executing, 2 = suspended-yield, 3 = completed
    kCount,
};

constexpr double kBrandIterConcat = 9007199254740881.0;
constexpr double kStateSuspendedStart = 0.0;
constexpr double kStateExecuting = 1.0;
constexpr double kStateSuspendedYield = 2.0;
constexpr double kStateCompleted = 3.0;

thread_local Value g_concatProto = Value::fromUndefined();

bool isConcatIter(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == ConcatSlot::kCount &&
           o->internalSlot(ConcatSlot::Brand).rawBits() == Value::fromDouble(kBrandIterConcat).rawBits();
}

Value slotGet(Rooted<Value>& o, uint32_t s) {
    return o.get().asObject<ObjectHeader>()->internalSlot(s);
}

void slotSet(Rooted<Value>& o, uint32_t s, Value v) {
    o.get().asObject<ObjectHeader>()->setInternalSlot(s, v);
}

uint64_t concatNext(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!isConcatIter(self.get())) {
        return rtThrowTypeError("Iterator.concat.next called on incompatible receiver").rawBits();
    }
    const double st = slotGet(self, ConcatSlot::State).asNumber();
    if (st == kStateExecuting) {
        return rtThrowTypeError("Iterator.concat generator is already executing").rawBits();
    }
    if (st == kStateCompleted) {
        Rooted<Value> undef{Value::fromUndefined()};
        return iterResult(undef, true).rawBits();
    }
    slotSet(self, ConcatSlot::State, Value::fromDouble(kStateExecuting));

    Rooted<Value> items{slotGet(self, ConcatSlot::Items)};
    Rooted<Value> inner{slotGet(self, ConcatSlot::Inner)};
    Rooted<Value> innerNext{slotGet(self, ConcatSlot::InnerNext)};
    Rooted<Value> val{Value::fromUndefined()};

    Value caught;
    bool threw = false;
    bool produced = false;

    threw = rtTryCatch([&] {
        while (true) {
            if (!inner.get().isObject()) {
                const uint32_t idx = static_cast<uint32_t>(slotGet(self, ConcatSlot::Index).asNumber());
                const uint32_t total = items.get().asObject<ArrayHeader>()->length;
                if (idx + 1 >= total) {
                    return;
                }
                Rooted<Value> iterable{items.get().asObject<ArrayHeader>()->getElem(idx)};
                Rooted<Value> method{items.get().asObject<ArrayHeader>()->getElem(idx + 1)};
                slotSet(self, ConcatSlot::Index, Value::fromDouble(static_cast<double>(idx + 2)));
                Rooted<Value> opened{
                    Value(bronze_dynamic_call(method.get().rawBits(), iterable.get().rawBits(), 0, nullptr))};
                if (!opened.get().isObject()) {
                    rtThrowTypeError("Iterator.concat: [Symbol.iterator] did not return an object");
                }
                Rooted<Value> nextFn;
                getIteratorDirect(opened, "concat", nextFn);
                inner.set(opened.get());
                innerNext.set(nextFn.get());
                slotSet(self, ConcatSlot::Inner, inner.get());
                slotSet(self, ConcatSlot::InnerNext, innerNext.get());
            }
            if (stepIterator(inner, innerNext, val) == Step::Produced) {
                produced = true;
                return;
            }
            inner.set(Value::fromUndefined());
            innerNext.set(Value::fromUndefined());
            slotSet(self, ConcatSlot::Inner, Value::fromUndefined());
            slotSet(self, ConcatSlot::InnerNext, Value::fromUndefined());
        }
    }, caught);

    if (threw) {
        slotSet(self, ConcatSlot::Inner, Value::fromUndefined());
        slotSet(self, ConcatSlot::InnerNext, Value::fromUndefined());
        slotSet(self, ConcatSlot::State, Value::fromDouble(kStateCompleted));
        rtThrow(caught);
    }
    if (produced) {
        slotSet(self, ConcatSlot::State, Value::fromDouble(kStateSuspendedYield));
        return iterResult(val, false).rawBits();
    }
    slotSet(self, ConcatSlot::State, Value::fromDouble(kStateCompleted));
    Rooted<Value> undef{Value::fromUndefined()};
    return iterResult(undef, true).rawBits();
}

uint64_t concatReturn(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!isConcatIter(self.get())) {
        return rtThrowTypeError("Iterator.concat.return called on incompatible receiver").rawBits();
    }
    const double st = slotGet(self, ConcatSlot::State).asNumber();
    if (st == kStateExecuting) {
        return rtThrowTypeError("Iterator.concat generator is already executing").rawBits();
    }
    if (st == kStateCompleted) {
        Rooted<Value> undef{Value::fromUndefined()};
        return iterResult(undef, true).rawBits();
    }
    slotSet(self, ConcatSlot::State, Value::fromDouble(kStateCompleted));
    Rooted<Value> inner{slotGet(self, ConcatSlot::Inner)};
    slotSet(self, ConcatSlot::Inner, Value::fromUndefined());
    slotSet(self, ConcatSlot::InnerNext, Value::fromUndefined());
    if (inner.get().isObject()) {
        closeIterator(inner, /*suppress=*/false);
    }
    Rooted<Value> undef{Value::fromUndefined()};
    return iterResult(undef, true).rawBits();
}

Value ensureConcatProto() {
    if (g_concatProto.isObject()) return g_concatProto;
    Rooted<Value> parent{rtIteratorSharedPrototype()};
    Shape* shape = rtNewRootShape(parent.get());
    shape->used_as_prototype = true;
    ObjectHeader* protoObj = ObjectHeader::create(rtHeap(), rtArena(), shape);
    protoObj->header.flags = HeapKind::Plain;
    Rooted<Value> proto{Value::fromObject(protoObj)};
    g_concatProto = proto.get();
    rtHeap().add_permanent_root(&g_concatProto);
    const NativeMethod methods[] = {
        {"next", concatNext, 0, 0},
        {"return", concatReturn, 0, 0},
    };
    rtDefineMethods(proto, methods, std::size(methods));
    rtDefineToStringTag(proto, "Iterator Helper");
    return g_concatProto;
}

}  // namespace

uint64_t iteratorConcat(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> items{Value(bronze_create_array(argc * 2))};
    Rooted<Value> iterSym{Value::fromSymbol(rtSymbolIterator())};
    for (uint32_t i = 0; i < argc; ++i) {
        Rooted<Value> item{args[i]};
        if (!item.get().isObject()) {
            return rtThrowTypeError("Iterator.concat: argument must be an iterable object").rawBits();
        }
        Rooted<Value> method{
            Value(bronze_elem_get(item.get().rawBits(), iterSym.get().rawBits()))};
        if (!isCallable(method.get())) {
            return rtThrowTypeError("Iterator.concat: argument is not iterable").rawBits();
        }
        items.get().asObject<ArrayHeader>()->setElem(rtHeap(), i * 2, item);
        items.get().asObject<ArrayHeader>()->setElem(rtHeap(), i * 2 + 1, method);
    }
    Rooted<Value> proto{ensureConcatProto()};
    ObjectHeader* obj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtRootShapeForPrototype(proto.get()), ConcatSlot::kCount);
    obj->header.flags = HeapKind::Plain;
    Rooted<Value> out{Value::fromObject(obj)};
    slotSet(out, ConcatSlot::Brand, Value::fromDouble(kBrandIterConcat));
    slotSet(out, ConcatSlot::Items, items.get());
    slotSet(out, ConcatSlot::Index, Value::fromDouble(0.0));
    slotSet(out, ConcatSlot::Inner, Value::fromUndefined());
    slotSet(out, ConcatSlot::InnerNext, Value::fromUndefined());
    slotSet(out, ConcatSlot::State, Value::fromDouble(kStateSuspendedStart));
    return out.get().rawBits();
}

}  // namespace bronze::runtime::iterator_helpers
