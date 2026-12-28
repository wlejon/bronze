// `Iterator.zip` and `Iterator.zipKeyed` (proposal-joint-iteration): several
// iterators walked together, an array or an object of one value from each at
// every step.
//
// The answer is an Iterator Helper like `map`'s (iterator_helpers.cpp), whose
// `next` and `return` come here for the two kinds. Everything open is closed
// when the walk ends early, last opened first (IteratorCloseAll), the first
// failure being the one that is thrown.

#include <cstdint>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/builtin_object.h"
#include "runtime/exception.h"
#include "runtime/iterator.h"
#include "runtime/iterator_helpers_internal.h"
#include "runtime/object.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_property.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime::iterator_helpers {

namespace {

enum Mode : uint32_t { Shortest = 0, Longest, Strict };

uint32_t count(const Rooted<Value>& list) { return list.get().asObject<ArrayHeader>()->length; }
Value at(const Rooted<Value>& list, uint32_t i) { return list.get().asObject<ArrayHeader>()->getElem(i); }
void put(Rooted<Value>& list, uint32_t i, Rooted<Value>& v) {
    list.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, v);
}
void append(Rooted<Value>& list, Rooted<Value>& v) { put(list, count(list), v); }

// `iters` holds [iterator, next, iterator, next, ...]; one that has finished
// is null.
void retire(Rooted<Value>& iters, uint32_t i) {
    Rooted<Value> none{Value::fromNull()};
    put(iters, i * 2, none);
}

// IteratorCloseAll. With `failed`, what a `return` raises is dropped; without,
// the first such error is the outcome, thrown once all are closed.
void closeAll(Rooted<Value>& iters, bool failed) {
    Rooted<Value> error;
    bool raised = false;
    for (uint32_t i = count(iters) / 2; i-- > 0;) {
        Rooted<Value> iter{at(iters, i * 2)};
        if (!iter.get().isObject()) continue;
        Value caught;
        if (rtTryCatch([&] { closeIterator(iter, failed || raised); }, caught)) {
            error.set(caught);
            raised = true;
        }
    }
    if (raised) rtThrow(error.get());
}

// IfAbruptCloseIterators: `also`, when given, is closed after the others.
template <typename Body>
void closeAllOnThrow(Rooted<Value>& iters, Body&& body, Rooted<Value>* also = nullptr) {
    Value caught;
    if (!rtTryCatch(std::forward<Body>(body), caught)) return;
    Rooted<Value> thrown{caught};
    closeAll(iters, /*failed=*/true);
    if (also) closeIterator(*also, /*suppress=*/true);
    rtThrow(thrown.get());
}

Value get(Rooted<Value>& obj, const char* name) {
    Rooted<Value> key{rtMakeString(name)};
    return Value(bronze_elem_get(obj.get().rawBits(), key.get().rawBits()));
}

// 7.4.2 GetIterator, its iterator and `next` as plain values.
void openIterable(Rooted<Value>& source, const char* what, Rooted<Value>& iter, Rooted<Value>& next) {
    Rooted<Value> key{Value::fromSymbol(rtSymbolIterator())};
    Rooted<Value> method{Value(bronze_elem_get(source.get().rawBits(), key.get().rawBits()))};
    if (!isCallable(method.get())) rtThrowTypeError(std::string(what) + " is not iterable");
    iter.set(Value(bronze_dynamic_call(method.get().rawBits(), source.get().rawBits(), 0, nullptr)));
    if (!iter.get().isObject()) rtThrowTypeError(std::string(what) + ": the iterator is not an object");
    next.set(get(iter, "next"));
}

struct Options {
    Mode mode = Shortest;
    Rooted<Value> padding;
};

void readOptions(Rooted<Value>& options, const char* member, Options& out) {
    if (options.get().isUndefined()) return;
    if (!options.get().isObject()) rtThrowTypeError(std::string(member) + ": options is not an object");
    Rooted<Value> mode{get(options, "mode")};
    if (!mode.get().isUndefined()) {
        const std::string text = mode.get().isString() ? rtUtf8Chars(mode.get().asString<StringHeader>()) : "";
        if (text == "longest") {
            out.mode = Longest;
        } else if (text == "strict") {
            out.mode = Strict;
        } else if (text != "shortest") {
            rtThrowTypeError(std::string(member) + ": mode must be \"shortest\", \"longest\" or \"strict\"");
        }
    }
    if (out.mode != Longest) return;
    out.padding.set(get(options, "padding"));
    if (!out.padding.get().isUndefined() && !out.padding.get().isObject()) {
        rtThrowTypeError(std::string(member) + ": padding is not an object");
    }
}

// Opens one of the iterables and appends it.
void appendFlattened(Rooted<Value>& iters, Rooted<Value>& value, const char* member, Rooted<Value>* also) {
    Rooted<Value> iter;
    Rooted<Value> next;
    closeAllOnThrow(
        iters, [&] { getIteratorFlattenable(value, /*allowStringPrimitive=*/false, member, iter, next); }, also);
    append(iters, iter);
    append(iters, next);
}

uint64_t makeZip(Rooted<Value>& iters, Rooted<Value>& padding, Rooted<Value>& keys, Mode mode) {
    Rooted<Value> helper{rtNewIteratorObject(IteratorProto::Helper)};
    const auto set = [&](uint32_t slot, Value v) {
        helper.get().asObject<ObjectHeader>()->setInternalSlot(slot, v);
    };
    set(IteratorHelperSlot::Kind, Value::fromDouble(KindZip));
    set(IteratorHelperSlot::Iterated, iters.get());
    set(IteratorHelperSlot::NextMethod, padding.get());
    set(IteratorHelperSlot::Fn, keys.get());
    set(IteratorHelperSlot::Counter, Value::fromDouble(static_cast<double>(mode)));
    set(IteratorHelperSlot::State, Value::fromDouble(StateStart));
    return helper.get().rawBits();
}

[[noreturn]] void refuseUneven(Rooted<Value>& iters) {
    closeAll(iters, /*failed=*/true);
    rtThrowTypeError("the iterators given to a strict zip are of different lengths");
}

// Iterator i was the first of a strict round to finish: every other must
// finish with it. Their results' `value`s are not read.
void requireAllDone(Rooted<Value>& iters, uint32_t i) {
    if (i != 0) refuseUneven(iters);
    for (uint32_t k = 1; k < count(iters) / 2; ++k) {
        Rooted<Value> iter{at(iters, k * 2)};
        Rooted<Value> next{at(iters, k * 2 + 1)};
        // Retired while it runs: what throws, or is done, is not closed.
        retire(iters, k);
        Step step = Step::Done;
        closeAllOnThrow(iters, [&] { step = stepIterator(iter, next, nullptr); });
        if (step == Step::Done) continue;
        put(iters, k * 2, iter);
        refuseUneven(iters);
    }
}

}  // namespace

Step advanceZip(Rooted<Value>& helper, Rooted<Value>& out) {
    const auto slot = [&](uint32_t s) { return helper.get().asObject<ObjectHeader>()->internalSlot(s); };
    Rooted<Value> iters{slot(IteratorHelperSlot::Iterated)};
    Rooted<Value> padding{slot(IteratorHelperSlot::NextMethod)};
    Rooted<Value> keys{slot(IteratorHelperSlot::Fn)};
    const auto mode = static_cast<Mode>(static_cast<uint32_t>(slot(IteratorHelperSlot::Counter).asNumber()));
    const uint32_t n = count(iters) / 2;
    if (n == 0) return Step::Done;

    Rooted<Value> results{Value(bronze_create_array(0))};
    for (uint32_t i = 0; i < n; ++i) {
        Rooted<Value> iter{at(iters, i * 2)};
        Rooted<Value> value;
        if (iter.get().isObject()) {
            Rooted<Value> next{at(iters, i * 2 + 1)};
            retire(iters, i);
            Step step = Step::Done;
            closeAllOnThrow(iters, [&] { step = stepIterator(iter, next, value); });
            if (step == Step::Produced) {
                put(iters, i * 2, iter);
                append(results, value);
                continue;
            }
            if (mode == Shortest) {
                closeAll(iters, /*failed=*/false);
                return Step::Done;
            }
            if (mode == Strict) {
                requireAllDone(iters, i);
                return Step::Done;
            }
            bool open = false;
            for (uint32_t k = 0; k < n && !open; ++k) open = at(iters, k * 2).isObject();
            if (!open) return Step::Done;
        }
        value.set(at(padding, i));
        append(results, value);
    }
    if (keys.get().isUndefined()) {
        out.set(results.get());
        return Step::Produced;
    }
    out.set(Value::fromObject(
        ObjectHeader::create(rtHeap(), rtArena(), rtRootShapeForPrototype(Value::fromNull()))));
    out.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;
    for (uint32_t i = 0; i < n; ++i) {
        const Value value = at(results, i);
        bronze_elem_define(out.get().rawBits(), at(keys, i).rawBits(), value.rawBits());
    }
    return Step::Produced;
}

void closeZip(Rooted<Value>& helper) {
    Rooted<Value> iters{helper.get().asObject<ObjectHeader>()->internalSlot(IteratorHelperSlot::Iterated)};
    closeAll(iters, /*failed=*/false);
}

uint64_t iteratorZip(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    constexpr const char* kMember = "Iterator.zip";
    Rooted<Value> iterables{args[0]};
    if (!iterables.get().isObject()) return rtThrowTypeError("Iterator.zip: iterables is not an object").rawBits();
    Rooted<Value> given{args[1]};
    Options options;
    readOptions(given, kMember, options);

    Rooted<Value> iters{Value(bronze_create_array(0))};
    Rooted<Value> input;
    Rooted<Value> inputNext;
    openIterable(iterables, "the argument of Iterator.zip", input, inputNext);
    for (;;) {
        Rooted<Value> value;
        Step step = Step::Done;
        closeAllOnThrow(iters, [&] { step = stepIterator(input, inputNext, value); });
        if (step == Step::Done) break;
        appendFlattened(iters, value, kMember, &input);
    }

    Rooted<Value> padding{Value(bronze_create_array(0))};
    if (options.mode == Longest) {
        const uint32_t n = count(iters) / 2;
        bool reading = options.padding.get().isObject();
        Rooted<Value> iter;
        Rooted<Value> next;
        closeAllOnThrow(iters, [&] {
            if (reading) openIterable(options.padding, "the padding of Iterator.zip", iter, next);
            for (uint32_t i = 0; i < n; ++i) {
                Rooted<Value> value;
                if (reading && stepIterator(iter, next, value) == Step::Done) reading = false;
                append(padding, value);
            }
            if (reading) closeIterator(iter, /*suppress=*/false);
        });
    }
    Rooted<Value> noKeys;
    return makeZip(iters, padding, noKeys, options.mode);
}

uint64_t iteratorZipKeyed(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    constexpr const char* kMember = "Iterator.zipKeyed";
    Rooted<Value> iterables{args[0]};
    if (!iterables.get().isObject()) {
        return rtThrowTypeError("Iterator.zipKeyed: iterables is not an object").rawBits();
    }
    Rooted<Value> given{args[1]};
    Options options;
    readOptions(given, kMember, options);

    Rooted<Value> iters{Value(bronze_create_array(0))};
    Rooted<Value> keys{Value(bronze_create_array(0))};
    Rooted<Value> all{rtReflectOwnKeys(iterables)};
    for (uint32_t i = 0; i < count(all); ++i) {
        Rooted<Value> key{at(all, i)};
        Rooted<Value> value;
        closeAllOnThrow(iters, [&] {
            OwnPropertyDetail own;
            const bool there = iterables.get().asObject<HeapObjectHeader>()->flags == HeapKind::Proxy
                                   ? rtProxyGetOwnProperty(iterables.get(), key.get(), own)
                                   : rtOwnPropertyOf(iterables, key.get(), own);
            if (there && own.enumerable) {
                value.set(Value(bronze_elem_get(iterables.get().rawBits(), key.get().rawBits())));
            }
        });
        if (value.get().isUndefined()) continue;
        append(keys, key);
        appendFlattened(iters, value, kMember, nullptr);
    }

    Rooted<Value> padding{Value(bronze_create_array(0))};
    if (options.mode == Longest) {
        closeAllOnThrow(iters, [&] {
            for (uint32_t i = 0; i < count(keys); ++i) {
                Rooted<Value> value;
                if (options.padding.get().isObject()) {
                    value.set(Value(bronze_elem_get(options.padding.get().rawBits(), at(keys, i).rawBits())));
                }
                append(padding, value);
            }
        });
    }
    return makeZip(iters, padding, keys, options.mode);
}

}  // namespace bronze::runtime::iterator_helpers
