// %GeneratorPrototype% (ECMA-262 27.5.1) and the generator object's three
// methods. What is here is [[GeneratorState]] and nothing else: the WALK lives
// in compiled code — the generator's body, running on a brass coroutine frame
// (runtime/coro.h) — and this file decides only whether it may be entered and
// what a resumption that never reaches it answers.
//
// The split is the spec's own. 27.5.3.2 and 27.5.3.3 are almost entirely a
// state machine over [[GeneratorState]] with one step that says "resume the
// execution context"; that one step is the resume below and everything around
// it is here. Keeping it here rather than in the compiled body also puts the
// two rules that a program can observe from OUTSIDE the body in one place:
//
//   - 27.5.3.2 step 2: resuming a generator that is already executing is a
//     TypeError. It is not a state the body can be asked about, because the
//     body is on the stack when it happens.
//   - a completed generator stays completed. `next()` answers
//     `{ value: undefined, done: true }` for ever, `return(v)` answers
//     `{ value: v, done: true }`, and `throw(e)` raises `e` — none of which
//     re-enters the body at all.
//
// The three methods live on the PROTOTYPE and not on the object, which is where
// 27.5.1 puts them: a generator object therefore has no own property of any
// kind, and `Object.getOwnPropertyNames` and `getOwnPropertySymbols` of one are
// both empty.

#include <string>

#include "abi/bronze_abi.h"
#include "runtime/coro.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/generator.h"
#include "runtime/heap.h"
#include "runtime/iterator.h"
#include "runtime/iterator_internal.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime {
namespace {

Value readSlot(Rooted<Value>& obj, uint32_t slot) {
    return obj.get().asObject<ObjectHeader>()->internalSlot(slot);
}

void writeSlot(Rooted<Value>& obj, uint32_t slot, Value val) {
    obj.get().asObject<ObjectHeader>()->setInternalSlot(slot, val);
}

uint32_t stateOf(Rooted<Value>& gen) {
    return static_cast<uint32_t>(readSlot(gen, GeneratorSlot::State).asNumber());
}

void setState(Rooted<Value>& gen, uint32_t state) {
    writeSlot(gen, GeneratorSlot::State, Value::fromDouble(static_cast<double>(state)));
}

// 7.4.1 CreateIterResultObject, in the field order the spec writes it —
// `value` then `done`, which is the order `Object.keys` of one reports.
Value iterResult(Rooted<Value>& value, bool done) { return rtCreateIterResult(value, done); }

// A completed generator never enters its body again, so it lets go of the
// frame and everything the frame held.
void complete(Rooted<Value>& gen) {
    setState(gen, GeneratorState::Completed);
    writeSlot(gen, GeneratorSlot::Frame, Value::fromUndefined());
}

// 27.5.3.1 GeneratorValidate, plus the resumption itself. One function for all
// three methods because the spec's two — GeneratorResume and
// GeneratorResumeAbrupt — differ in exactly what they do in the states that
// never reach the body, and share every step that does.
uint64_t resume(uint64_t thisBits, uint32_t mode, Rooted<Value>& sent, const char* method) {
    Rooted<Value> self{Value(thisBits)};
    // The brand (27.5.3.1 step 2): a [[GeneratorState]] slot, asked for the way
    // every other iterator kind's is — the kind's prototype AND the kind's slot
    // count, because a forged prototype has no slots to read.
    if (!rtIsIteratorObject(self.get(), IteratorProto::Generator)) {
        return rtThrowTypeError("Generator.prototype." + std::string(method) +
                                " called on a value that is not a generator")
            .rawBits();
    }
    const uint32_t state = stateOf(self);
    if (state == GeneratorState::Executing) {
        // 27.5.3.2 step 2. The generator is on the stack below this call, and
        // re-entering it would run one body in two places at once.
        return rtThrowTypeError("Generator.prototype." + std::string(method) +
                                " called on a generator that is already running")
            .rawBits();
    }
    if (state == GeneratorState::Completed) {
        if (mode == GeneratorResumeMode::Throw) return rtThrow(sent.get()).rawBits();
        // `next()` answers undefined and `return(v)` answers v, both done.
        Rooted<Value> value{mode == GeneratorResumeMode::Return ? sent.get()
                                                                : Value::fromUndefined()};
        return iterResult(value, true).rawBits();
    }
    if (state == GeneratorState::SuspendedStart && mode != GeneratorResumeMode::Next) {
        // 27.5.3.3 on a generator that has not started: the body never runs at
        // all, so there is no `finally` to reach and nothing to resume.
        complete(self);
        if (mode == GeneratorResumeMode::Throw) return rtThrow(sent.get()).rawBits();
        return iterResult(sent, true).rawBits();
    }

    Rooted<Value> frame{readSlot(self, GeneratorSlot::Frame)};
    setState(self, GeneratorState::Executing);
    Rooted<Value> out{Value::fromUndefined()};
    CoroStep step;
    Value caught;
    if (rtTryCatch([&] { step = rtCoroResume(frame, mode, sent, out); }, caught)) {
        // An exception out of the body ends the walk (27.5.3.2 step 8 leaves
        // the generator completed however the resumption finished).
        Rooted<Value> thrown{caught};
        complete(self);
        rtThrow(thrown.get());
    }
    if (step.done) {
        complete(self);
        return iterResult(out, true).rawBits();
    }
    setState(self, GeneratorState::SuspendedYield);
    // A `yield*` hands out the inner iterator's result object as it is
    // (27.5.3.8 GeneratorYield of the inner result).
    if (step.kind == BRONZE_ABI_SUSPEND_DELEGATE) return out.get().rawBits();
    return iterResult(out, false).rawBits();
}

uint64_t generatorNext(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> sent{args[0]};
    return resume(thisBits, GeneratorResumeMode::Next, sent, "next");
}

uint64_t generatorReturn(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> sent{args[0]};
    return resume(thisBits, GeneratorResumeMode::Return, sent, "return");
}

uint64_t generatorThrow(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> sent{args[0]};
    return resume(thisBits, GeneratorResumeMode::Throw, sent, "throw");
}

struct GenIterCacheEntry {
    const Shape* shape = nullptr;
    uint64_t epoch = 0;
    bool iterNextOk = false;
    bool returnOk = false;
};

// By shape, and each generator function has one of its own.
constexpr size_t kGenIterCacheSize = 64;
thread_local GenIterCacheEntry g_genIterCache[kGenIterCacheSize];

bool lookupInheritedNative(const ObjectHeader* start, PropertyKey pk, NativeFunctionCode& outCode) {
    if (!start->shape || !start->shape->readCacheable()) return false;
    PropertyInfo ownInfo;
    if (start->shape->lookupProperty(pk, ownInfo)) return false;
    Value protoVal = start->shape->prototypeValue();
    for (uint32_t depth = 1; depth <= 8 && !protoVal.isNull(); ++depth) {
        if (!protoVal.isObject() || protoVal.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
            return false;
        }
        const auto* cur = protoVal.asObject<ObjectHeader>();
        const Shape* cs = cur->shape;
        if (!cs || !cs->readCacheable() || !cs->used_as_prototype) return false;
        PropertyInfo info;
        if (cs->lookupProperty(pk, info)) {
            if (info.accessor) return false;
            const Value fnVal = cur->getSlot(info.slot);
            if (!fnVal.isObject() || fnVal.asObject<HeapObjectHeader>()->flags != HeapKind::Function) {
                return false;
            }
            outCode = fnVal.asObject<FunctionHeader>()->code;
            return true;
        }
        protoVal = cs->prototypeValue();
    }
    return false;
}

const GenIterCacheEntry* lookupGeneratorIterCache(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return nullptr;
    if (!rtIsIteratorObject(v, IteratorProto::Generator)) return nullptr;
    const auto* obj = v.asObject<ObjectHeader>();
    const Shape* shape = obj->shape;
    if (!shape || !shape->readCacheable()) return nullptr;
    const uint64_t epoch = protoMutationEpoch();
    GenIterCacheEntry& entry = g_genIterCache[(reinterpret_cast<uintptr_t>(shape) >> 4) & (kGenIterCacheSize - 1)];
    if (entry.shape == shape && entry.epoch == epoch) return &entry;

    NativeFunctionCode iterCode = nullptr;
    NativeFunctionCode nextCode = nullptr;
    NativeFunctionCode retCode = nullptr;
    const bool iterOk =
        lookupInheritedNative(obj, PropertyKey::forSymbol(rtSymbolIterator()), iterCode) &&
        rtIsIteratorProtoSelfCode(iterCode);
    const bool nextOk =
        lookupInheritedNative(obj, PropertyKey::forString(keyNext()), nextCode) &&
        nextCode == &generatorNext;
    const bool retOk =
        lookupInheritedNative(obj, PropertyKey::forString(keyReturn()), retCode) &&
        retCode == &generatorReturn;
    entry = GenIterCacheEntry{shape, epoch, iterOk && nextOk, retOk};
    return &entry;
}

}  // namespace

void rtInstallGeneratorPrototype(Rooted<Value>& proto) {
    // 27.5.1.2 through 27.5.1.4, in the order the spec lists them, each taking
    // one argument.
    const NativeMethod methods[] = {
        {"next", generatorNext, 0, 1},
        {"return", generatorReturn, 0, 1},
        {"throw", generatorThrow, 0, 1},
    };
    for (const auto& method : methods) {
        Rooted<Value> fn{rtNativeFunction(method.code, method.arity, method.name, method.length)};
        Rooted<Value> key{rtMakeString(method.name)};
        // Non-enumerable, as every builtin method is (ECMA-262 18): a for-in
        // over a generator object lists none of them.
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, fn, /*ic=*/nullptr,
                                                      /*enumerable=*/false, /*defineOwn=*/true);
    }
}

// A GENERATOR OBJECT (ECMA-262 27.5.1): %GeneratorPrototype% for a prototype,
// [[GeneratorState]] at suspendedStart, and [[GeneratorContext]] holding the
// body's frame. The two internal slots are real fields rather than properties
// under a reserved name, which is what keeps a generator object's own-key list
// empty — `next` is inherited, and the state is not a property at all.
//
// 15.5.3 binds the arguments when the generator function is CALLED, so the
// body runs here up to its START suspension; a throw from the argument
// binding leaves the call, and the generator object is never handed out.
Value rtCreateGeneratorObject(Rooted<Value>& frame) {
    Rooted<Value> gen{rtNewIteratorObject(IteratorProto::Generator)};
    writeSlot(gen, GeneratorSlot::Brand, Value::fromBool(true));
    gen.get().asObject<ObjectHeader>()->setInternalSlot(
        GeneratorSlot::State, Value::fromDouble(GeneratorState::Executing));
    gen.get().asObject<ObjectHeader>()->setInternalSlot(GeneratorSlot::Frame, frame.get());
    rtCoroAdopt(frame);
    Rooted<Value> undef{Value::fromUndefined()};
    Rooted<Value> out{Value::fromUndefined()};
    const CoroStep step = rtCoroResume(frame, GeneratorResumeMode::Next, undef, out);
    if (step.done || step.kind != BRONZE_ABI_SUSPEND_START) {
        fatal("internal: a generator body did not stop at its start");
    }
    setState(gen, GeneratorState::SuspendedStart);
    return gen.get();
}

void rtForgetGeneratorIterCache() noexcept {
    for (GenIterCacheEntry& e : g_genIterCache) e = {};
}

bool rtIsUnmodifiedGenerator(Value v) noexcept {
    const GenIterCacheEntry* e = lookupGeneratorIterCache(v);
    return e && e->iterNextOk;
}

bool rtGeneratorReturnIsDefault(Value v) noexcept {
    const GenIterCacheEntry* e = lookupGeneratorIterCache(v);
    return e && e->returnOk;
}

bool rtGeneratorStepDirect(Rooted<Value>& gen, Rooted<Value>& outValue) {
    const uint32_t state = stateOf(gen);
    if (state == GeneratorState::Executing) {
        rtThrowTypeError("Generator.prototype.next called on a generator that is already running");
        return false;
    }
    if (state == GeneratorState::Completed) return false;
    Rooted<Value> frame{readSlot(gen, GeneratorSlot::Frame)};
    setState(gen, GeneratorState::Executing);
    Rooted<Value> sent{Value::fromUndefined()};
    Rooted<Value> out{Value::fromUndefined()};
    CoroStep step;
    Value caught;
    if (rtTryCatch([&] { step = rtCoroResume(frame, GeneratorResumeMode::Next, sent, out); }, caught)) {
        Rooted<Value> thrown{caught};
        complete(gen);
        rtThrow(thrown.get());
    }
    if (step.done) {
        complete(gen);
        return false;
    }
    setState(gen, GeneratorState::SuspendedYield);
    if (step.kind == BRONZE_ABI_SUSPEND_DELEGATE) {
        if (!out.get().isObject()) rtThrowTypeError("Iterator result is not an object");
        const Value done = namedProp(out.get(), keyDone());
        if (bronze_truthy(done.rawBits())) return false;
        outValue.set(namedProp(out.get(), keyValue()));
        return true;
    }
    outValue.set(out.get());
    return true;
}

void rtGeneratorReturnDirect(Rooted<Value>& gen) {
    const uint32_t state = stateOf(gen);
    if (state == GeneratorState::Executing) {
        rtThrowTypeError("Generator.prototype.return called on a generator that is already running");
        return;
    }
    if (state == GeneratorState::Completed) return;
    if (state == GeneratorState::SuspendedStart) {
        complete(gen);
        return;
    }
    Rooted<Value> frame{readSlot(gen, GeneratorSlot::Frame)};
    setState(gen, GeneratorState::Executing);
    Rooted<Value> sent{Value::fromUndefined()};
    Rooted<Value> out{Value::fromUndefined()};
    CoroStep step;
    Value caught;
    if (rtTryCatch([&] { step = rtCoroResume(frame, GeneratorResumeMode::Return, sent, out); }, caught)) {
        Rooted<Value> thrown{caught};
        complete(gen);
        rtThrow(thrown.get());
    }
    if (step.done) {
        complete(gen);
        return;
    }
    setState(gen, GeneratorState::SuspendedYield);
    if (step.kind == BRONZE_ABI_SUSPEND_DELEGATE && !out.get().isObject()) {
        rtThrowTypeError("iterator return() result is not an object");
    }
}

Value rtGeneratorDelegateNext(Rooted<Value>& gen, Rooted<Value>& sent) {
    return Value(resume(gen.get().rawBits(), GeneratorResumeMode::Next, sent, "next"));
}

}  // namespace bronze::runtime
