#include "wasm/api/internal.h"

#include "runtime/builtin_object.h"
#include "runtime/fn.h"
#include "runtime/heap.h"
#include "runtime/promise.h"
#include "wasm/rt/store.h"

#include <algorithm>
#include <array>

// Calls between JS and WebAssembly: exported functions, whose function objects
// hold their `const Func*` as the environment, and JS callables as imports.

namespace bronze::wasm::api {

namespace {

// Storage for a call's slots, on the stack for the usual few.
class SlotList {
public:
    explicit SlotList(size_t count) : count_(count) {
        if (count > few_.size()) many_.resize(count);
    }
    std::span<Slot> span() { return {count_ > few_.size() ? many_.data() : few_.data(), count_}; }

private:
    size_t count_;
    std::array<Slot, 6> few_{};
    std::vector<Slot> many_;
};

[[noreturn]] void throwNotCallable() {
    runtime::rtThrowTypeError("type incompatibility when transforming from/to JS");
}

bool allCross(const std::vector<ValType>& types) {
    return std::all_of(types.begin(), types.end(), [](ValType type) { return crossesToJs(type); });
}

// The results of a call as its JS value: undefined, the one, or an array. The
// slots are read before anything allocates.
Value resultsToJs(std::span<const Slot> results, const std::vector<ValType>& types) {
    if (results.empty()) return Value::fromUndefined();
    if (results.size() == 1) return fromSlot(results[0], types[0]);
    const auto count = static_cast<uint32_t>(results.size());
    RootedBlock references(count);
    std::vector<Pinned<Entity>> functions;
    for (uint32_t i = 0; i < count; ++i) {
        if (isTaggedType(types[i])) references.set(i, Value(results[i].lo));
        if (isFuncFamily(types[i])) {
            functions.push_back(pinFunc(reinterpret_cast<const Func*>(static_cast<uintptr_t>(results[i].lo))));
        }
    }
    Rooted<Value> list{Value(bronze_create_array(0))};
    for (uint32_t i = 0; i < count; ++i) {
        Slot slot = results[i];
        if (isTaggedType(types[i])) slot.lo = references.slots()[i].rawBits();
        const Value value = fromSlot(slot, types[i]);
        bronze_array_append(list.get().rawBits(), value.rawBits());
    }
    return list.get();
}

uint64_t callExported(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    return callFromJs(reinterpret_cast<const Func*>(static_cast<uintptr_t>(env)), args).rawBits();
}

}  // namespace

Value callFromJs(const Func* func, RootedArgs& args) {
    const Pinned<Entity> keep = pinFunc(func);
    const Signature& signature = *func->signature;
    if (!allCross(signature.params) || !allCross(signature.results)) throwNotCallable();

    const auto count = static_cast<uint32_t>(signature.params.size());
    SlotList params(count);
    const std::span<Slot> slots = params.span();
    onCallerStack([&] {
        for (uint32_t i = 0; i < count; ++i) {
            const ValType type = signature.params[i];
            const Value given = args[i];
            if (type == ValType::ExternRef) continue;
            if (given.isNumber() && type == ValType::F64) {
                slots[i] = Slot::fromF64(given.asNumber());
                continue;
            }
            Rooted<Value> value{given};
            slots[i] = toSlot(value, type);
        }
    });
    // Last, since the conversions above may run code that moves them.
    for (uint32_t i = 0; i < count; ++i) {
        const ValType type = signature.params[i];
        if (!isTaggedType(type)) continue;
        if (type == ValType::ExternRef) {
            slots[i] = Slot::fromBits(args[i].rawBits());
        } else {
            toReference(args[i], type, slots[i]);
        }
    }

    SlotList returned(signature.results.size());
    Rooted<Value> result{Value::fromUndefined()};
    callWasm([&] {
        callFunc(func, slots, returned.span());
        result.set(resultsToJs(returned.span(), signature.results));
    });
    return result.get();
}

namespace {

// The `user` of a host function whose import was wrapped in a Suspending.
char g_suspends = 0;

// Calls the JS function of an import, giving what it returned.
void callTarget(HostCall& call, Rooted<Value>& result) {
    const Signature& signature = call.signature();
    const uint32_t count = call.argCount();
    RootedBlock args(count);
    for (uint32_t i = 0; i < count; ++i) {
        const ValType type = signature.params[i];
        const Slot slot = isTaggedType(type) ? Slot::fromBits(call.argRef(i).rawBits()) : call.arg(i);
        args.set(i, fromSlot(slot, type));
    }
    result.set(Value(
        bronze_dynamic_call(call.target().rawBits(), Value::fromUndefined().rawBits(), count, args.data())));
}

// Makes the call's results of the JS value `result`.
void setResults(HostCall& call, Rooted<Value>& result) {
    const Signature& signature = call.signature();
    const auto setResult = [&](uint32_t i, Rooted<Value>& value) {
        const ValType type = signature.results[i];
        const Slot slot = toSlot(value, type);
        if (isTaggedType(type)) {
            call.setResultRef(i, Value(slot.lo));
        } else {
            call.setResult(i, slot);
        }
    };
    const auto wanted = static_cast<uint32_t>(signature.results.size());
    if (wanted == 0) return;
    if (wanted == 1) {
        setResult(0, result);
        return;
    }
    if (!result.get().isObject()) runtime::rtThrowTypeError("multi-return value must be iterable");
    Rooted<Value> list{listOf(result)};
    if (listLength(list.get()) != wanted) runtime::rtThrowTypeError("multi-return length mismatch");
    for (uint32_t i = 0; i < wanted; ++i) {
        Rooted<Value> value{listAt(list.get(), i)};
        setResult(i, value);
    }
}

// The callback of a JS function WebAssembly imports.
void callImported(HostCall& call) {
    const Signature& signature = call.signature();
    if (!allCross(signature.params) || !allCross(signature.results)) throwNotCallable();

    Value caught;
    const bool threw = runtime::rtTryCatch(
        [&] {
            Rooted<Value> result{Value::fromUndefined()};
            bool pending = false;
            onCallerStack([&] {
                callTarget(call, result);
                pending = call.user() == &g_suspends && runtime::rtIsPromiseObject(result.get());
                if (!pending) setResults(call, result);
            });
            if (!pending) return;
            awaitPromise(result);
            onCallerStack([&] { setResults(call, result); });
        },
        caught);
    if (!threw) return;

    Rooted<Value> thrown{caught};
    // A trap stays one, and a WebAssembly.Exception is what it is; any other
    // JS value travels through WebAssembly as an exception of the JSTag.
    if (Store::current().isTrap(thrown.get().rawBits()) || exceptionOf(thrown.get())) {
        runtime::rtThrow(thrown.get());
    }
    TagObject* tag = jsTag();
    const Slot payload = Slot::fromBits(thrown.get().rawBits());
    runtime::rtThrow(makeException(tag, {&payload, 1}));
}

}  // namespace

void rethrowToJs(Rooted<Value>& thrown) {
    const ExceptionData* exception = exceptionOf(thrown.get());
    if (exception && exception->tag == threadState().jsTag) runtime::rtThrow(Value(exception->payload[0].lo));
    runtime::rtThrow(thrown.get());
}

Value functionObject(const Func* func, uint32_t nameIndex) {
    if (!funcWrapper(func).isUndefined()) return funcWrapper(func);
    const Pinned<Entity> keep = pinFunc(func);
    const uint32_t index = func->index == kNoIndex ? nameIndex : func->index;
    // The pointer reads as a tiny Number, which the collector leaves alone.
    const Value env = Value::fromRawBits(reinterpret_cast<uintptr_t>(func));
    Rooted<Value> made{makeFunction(&callExported, std::to_string(index),
                                    static_cast<uint32_t>(func->signature->params.size()), env)};
    Rooted<Value> prototype{classPrototype(ClassId::Function)};
    runtime::rtObjectSetPrototypeOfOrdinary(made, prototype);
    setFuncWrapper(func, made.get());
    return made.get();
}

const Func* functionOf(Value value) {
    if (!value.isObject() || value.asObject<HeapObjectHeader>()->flags != HeapKind::Function) return nullptr;
    const auto* fn = value.asObject<FunctionHeader>();
    if (fn->code != &callExported) return nullptr;
    const Value env = fn->env_record;
    return reinterpret_cast<const Func*>(static_cast<uintptr_t>(env.rawBits()));
}

Pinned<HostFunction> importFunction(const Signature* signature, Rooted<Value>& target, uint32_t typeId) {
    return HostFunction::create(signature, &callImported, target.get(), nullptr, nullptr, typeId);
}

Pinned<HostFunction> importSuspending(const Signature* signature, Rooted<Value>& target, uint32_t typeId) {
    return HostFunction::create(signature, &callImported, target.get(), &g_suspends, nullptr, typeId);
}

}  // namespace bronze::wasm::api
