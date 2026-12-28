// `Iterator.prototype.chunks` and `windows` (proposal-iterator-chunking), the
// two lazy helpers that answer arrays: the elements n at a time, and every run
// of n neighbours.
//
// Both are Iterator Helpers like `map`'s (iterator_helpers.cpp), whose `next`
// comes here for the two kinds. The slots they use: Fn holds the size,
// InnerNext the elements gathered so far, Counter whether a short last window
// is wanted.

#include <cmath>
#include <cstdint>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/iterator.h"
#include "runtime/iterator_helpers_internal.h"
#include "runtime/object.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime::iterator_helpers {

namespace {

Value slotOf(Rooted<Value>& helper, uint32_t slot) {
    return helper.get().asObject<ObjectHeader>()->internalSlot(slot);
}
void setSlot(Rooted<Value>& helper, uint32_t slot, Value v) {
    helper.get().asObject<ObjectHeader>()->setInternalSlot(slot, v);
}

void append(Rooted<Value>& list, Rooted<Value>& value) {
    list.get().asObject<ArrayHeader>()->setElem(rtHeap(), list.get().asObject<ArrayHeader>()->length, value);
}

// The iterator ran out while a last array is still to be answered: the helper
// lets go of it, so neither `next` nor `return` reaches it again.
void letGo(Rooted<Value>& helper) { setSlot(helper, IteratorHelperSlot::Iterated, Value::fromUndefined()); }

// The size both take: an integer from 1 to 2^32 - 1, never converted. The
// receiver is closed before either error.
void checkSize(Rooted<Value>& self, Value size, const char* member) {
    const std::string who = "Iterator.prototype." + std::string(member);
    const double n = size.isNumber() ? size.asNumber() : std::nan("");
    if (!std::isfinite(n) || n != std::trunc(n)) closeAndThrowTypeError(self, who + " requires an integer size");
    if (n < 1.0 || n > 4294967295.0) closeAndThrowRangeError(self, who + ": the size must be from 1 to 4294967295");
}

void checkReceiver(Rooted<Value>& self, const char* member) {
    if (self.get().isObject()) return;
    rtThrowTypeError("Iterator.prototype." + std::string(member) + " called on a value that is not an object");
}

uint64_t makeGrouping(Rooted<Value>& self, double size, bool partial, uint32_t kind, const char* member) {
    Rooted<Value> next;
    getIteratorDirect(self, member, next);
    Rooted<Value> gathered{Value(bronze_create_array(0))};
    Rooted<Value> helper{rtNewIteratorObject(IteratorProto::Helper)};
    setSlot(helper, IteratorHelperSlot::Kind, Value::fromDouble(kind));
    setSlot(helper, IteratorHelperSlot::Iterated, self.get());
    setSlot(helper, IteratorHelperSlot::NextMethod, next.get());
    setSlot(helper, IteratorHelperSlot::Fn, Value::fromDouble(size));
    setSlot(helper, IteratorHelperSlot::Counter, Value::fromDouble(partial ? 1.0 : 0.0));
    setSlot(helper, IteratorHelperSlot::InnerNext, gathered.get());
    setSlot(helper, IteratorHelperSlot::State, Value::fromDouble(StateStart));
    return helper.get().rawBits();
}

}  // namespace

Step advanceChunks(Rooted<Value>& helper, Rooted<Value>& out) {
    Rooted<Value> iter{slotOf(helper, IteratorHelperSlot::Iterated)};
    if (!iter.get().isObject()) return Step::Done;
    Rooted<Value> next{slotOf(helper, IteratorHelperSlot::NextMethod)};
    const double size = slotOf(helper, IteratorHelperSlot::Fn).asNumber();
    out.set(Value(bronze_create_array(0)));
    for (;;) {
        Rooted<Value> value;
        if (stepIterator(iter, next, value) == Step::Done) {
            if (out.get().asObject<ArrayHeader>()->length == 0) return Step::Done;
            letGo(helper);
            return Step::Produced;
        }
        append(out, value);
        if (out.get().asObject<ArrayHeader>()->length >= size) return Step::Produced;
    }
}

Step advanceWindows(Rooted<Value>& helper, Rooted<Value>& out) {
    Rooted<Value> iter{slotOf(helper, IteratorHelperSlot::Iterated)};
    if (!iter.get().isObject()) return Step::Done;
    Rooted<Value> next{slotOf(helper, IteratorHelperSlot::NextMethod)};
    Rooted<Value> window{slotOf(helper, IteratorHelperSlot::InnerNext)};
    const double size = slotOf(helper, IteratorHelperSlot::Fn).asNumber();
    for (;;) {
        Rooted<Value> value;
        const uint32_t held = window.get().asObject<ArrayHeader>()->length;
        if (stepIterator(iter, next, value) == Step::Done) {
            const bool partial = slotOf(helper, IteratorHelperSlot::Counter).asNumber() != 0.0;
            if (!partial || held == 0 || held >= size) return Step::Done;
            out.set(window.get());
            letGo(helper);
            return Step::Produced;
        }
        if (held < size) {
            append(window, value);
            if (held + 1 < size) continue;
        } else {
            for (uint32_t i = 1; i < held; ++i) {
                Rooted<Value> moved{window.get().asObject<ArrayHeader>()->getElem(i)};
                window.get().asObject<ArrayHeader>()->setElem(rtHeap(), i - 1, moved);
            }
            window.get().asObject<ArrayHeader>()->setElem(rtHeap(), held - 1, value);
        }
        // The program's to change, so a copy.
        out.set(Value(bronze_create_array(0)));
        const uint32_t n = window.get().asObject<ArrayHeader>()->length;
        for (uint32_t i = 0; i < n; ++i) {
            Rooted<Value> element{window.get().asObject<ArrayHeader>()->getElem(i)};
            append(out, element);
        }
        return Step::Produced;
    }
}

uint64_t iteratorChunks(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    checkReceiver(self, "chunks");
    checkSize(self, args[0], "chunks");
    return makeGrouping(self, args[0].asNumber(), false, KindChunks, "chunks");
}

uint64_t iteratorWindows(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    checkReceiver(self, "windows");
    checkSize(self, args[0], "windows");
    bool partial = false;
    if (!args[1].isUndefined()) {
        const std::string text = args[1].isString() ? rtUtf8Chars(args[1].asString<StringHeader>()) : "";
        partial = text == "allow-partial";
        if (!partial && text != "only-full") {
            closeAndThrowTypeError(
                self, "Iterator.prototype.windows: undersized must be \"only-full\" or \"allow-partial\"");
        }
    }
    return makeGrouping(self, args[0].asNumber(), partial, KindWindows, "windows");
}

}  // namespace bronze::runtime::iterator_helpers
