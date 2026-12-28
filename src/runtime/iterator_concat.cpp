// ES2026 Iterator.concat(...items) (proposal-iterator-sequencing).
//
// Validates every argument upfront (each item must be an object with a
// callable [Symbol.iterator] method, fetched before the lazy iterator is
// returned), then opens and yields from each iterable in turn. The answer is
// an Iterator Helper (iterator_helpers.cpp), whose `return` closes the one
// that is open. Its slots: Iterated the list [iterable, method, iterable,
// method, ...], Counter the place in it, Inner and InnerNext the open one.

#include <cstdint>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/iterator.h"
#include "runtime/iterator_helpers_internal.h"
#include "runtime/object.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime::iterator_helpers {

namespace {

Value slotGet(Rooted<Value>& o, uint32_t s) { return o.get().asObject<ObjectHeader>()->internalSlot(s); }
void slotSet(Rooted<Value>& o, uint32_t s, Value v) { o.get().asObject<ObjectHeader>()->setInternalSlot(s, v); }

}  // namespace

Step advanceConcat(Rooted<Value>& helper, Rooted<Value>& out) {
    Rooted<Value> items{slotGet(helper, IteratorHelperSlot::Iterated)};
    for (;;) {
        Rooted<Value> inner{slotGet(helper, IteratorHelperSlot::Inner)};
        if (!inner.get().isObject()) {
            const auto at = static_cast<uint32_t>(slotGet(helper, IteratorHelperSlot::Counter).asNumber());
            if (at + 1 >= items.get().asObject<ArrayHeader>()->length) return Step::Done;
            Rooted<Value> iterable{items.get().asObject<ArrayHeader>()->getElem(at)};
            Rooted<Value> method{items.get().asObject<ArrayHeader>()->getElem(at + 1)};
            slotSet(helper, IteratorHelperSlot::Counter, Value::fromDouble(at + 2.0));
            inner.set(
                Value(bronze_dynamic_call(method.get().rawBits(), iterable.get().rawBits(), 0, nullptr)));
            if (!inner.get().isObject()) {
                rtThrowTypeError("Iterator.concat: [Symbol.iterator] did not return an object");
            }
            Rooted<Value> next;
            getIteratorDirect(inner, "concat", next);
            slotSet(helper, IteratorHelperSlot::Inner, inner.get());
            slotSet(helper, IteratorHelperSlot::InnerNext, next.get());
        }
        Rooted<Value> next{slotGet(helper, IteratorHelperSlot::InnerNext)};
        if (stepIterator(inner, next, out) == Step::Produced) return Step::Produced;
        slotSet(helper, IteratorHelperSlot::Inner, Value::fromUndefined());
        slotSet(helper, IteratorHelperSlot::InnerNext, Value::fromUndefined());
    }
}

uint64_t iteratorConcat(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> items{Value(bronze_create_array(argc * 2))};
    Rooted<Value> iterSym{Value::fromSymbol(rtSymbolIterator())};
    for (uint32_t i = 0; i < argc; ++i) {
        Rooted<Value> item{args[i]};
        if (!item.get().isObject()) {
            return rtThrowTypeError("Iterator.concat: argument must be an iterable object").rawBits();
        }
        Rooted<Value> method{Value(bronze_elem_get(item.get().rawBits(), iterSym.get().rawBits()))};
        if (!isCallable(method.get())) {
            return rtThrowTypeError("Iterator.concat: argument is not iterable").rawBits();
        }
        items.get().asObject<ArrayHeader>()->setElem(rtHeap(), i * 2, item);
        items.get().asObject<ArrayHeader>()->setElem(rtHeap(), i * 2 + 1, method);
    }
    Rooted<Value> helper{rtNewIteratorObject(IteratorProto::Helper)};
    slotSet(helper, IteratorHelperSlot::Kind, Value::fromDouble(KindConcat));
    slotSet(helper, IteratorHelperSlot::Iterated, items.get());
    slotSet(helper, IteratorHelperSlot::Counter, Value::fromDouble(0.0));
    slotSet(helper, IteratorHelperSlot::State, Value::fromDouble(StateStart));
    return helper.get().rawBits();
}

}  // namespace bronze::runtime::iterator_helpers
