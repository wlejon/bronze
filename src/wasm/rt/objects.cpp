#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/native_handle.h"
#include "runtime/rt_roots.h"
#include "wasm/compile/thunks.h"
#include "wasm/rt/helpers.h"
#include "wasm/rt/runtime.h"
#include "wasm/rt/store.h"
#include "wasm/type_registry.h"

#include <algorithm>
#include <memory>

// Tables, globals, tags, host functions, exceptions, and the errors.

namespace bronze::wasm {

// ---------------------------------------------------------------- Errors

void setHooks(const Hooks& hooks) { Store::current().hooks() = hooks; }

Value makeError(ErrorClass kind, const std::string& message) {
    const Hooks& hooks = Store::current().hooks();
    if (hooks.makeError) return hooks.makeError(kind, message);
    return runtime::rtNewErrorValue(runtime::ErrorKind::Error, message);
}

void throwError(ErrorClass kind, const std::string& message) { runtime::rtThrow(makeError(kind, message)); }

const char* trapMessage(Trap trap) {
    switch (trap) {
        case Trap::Unreachable: return "unreachable";
        case Trap::MemoryOutOfBounds: return "memory access out of bounds";
        case Trap::UnalignedAccess: return "operation does not support unaligned accesses";
        case Trap::DivideByZero: return "divide by zero";
        case Trap::DivideUnrepresentable: return "divide result unrepresentable";
        case Trap::RemainderByZero: return "remainder by zero";
        case Trap::FloatUnrepresentable: return "float unrepresentable in integer range";
        case Trap::TableOutOfBounds: return "table index is out of bounds";
        case Trap::SignatureMismatch: return "null function or function signature mismatch";
        case Trap::DataSegmentOutOfBounds: return "data segment out of bounds";
        case Trap::ElementSegmentOutOfBounds: return "element segment out of bounds";
        case Trap::RethrowNull: return "rethrowing null value";
        case Trap::WaitNotAllowed: return "Atomics.wait cannot be called in this context";
        case Trap::NullReference: return "dereferencing a null pointer";
        case Trap::IllegalCast: return "illegal cast";
        case Trap::ArrayOutOfBounds: return "array element access out of bounds";
        case Trap::ArrayTooLarge: return "requested new array is too large";
    }
    return "unreachable";
}

void raiseTrap(Trap trap) {
    ShadowStackFrame frame;
    Store& store = Store::current();
    const Value error = makeError(ErrorClass::RuntimeError, trapMessage(trap));
    store.noteTrap(error);
    runtime::rtThrow(error);
}

// ---------------------------------------------------------------- Table

namespace {

// The most elements a table holds, as V8 has it.
constexpr uint64_t kMaxTableSize = 10'000'000;

// An entity edge for a funcref's bits, the value itself for a JS value.
void visitSlot(EdgeVisitor& visitor, ValType type, uint64_t* bits) {
    if (isTaggedType(type)) {
        visitor.value(bits);
    } else if (isFuncFamily(type) && *bits != 0) {
        visitor.entity(reinterpret_cast<const Func*>(*bits)->owner);
    }
}

}  // namespace

Pinned<TableObject> TableObject::create(ValType element, const Limits& limits, uint64_t initial) {
    if (limits.min > kMaxTableSize) return {};
    auto* table = new TableObject(element, limits);
    ShadowStackFrame frame;
    Rooted<Value> value{isTaggedType(element) ? Value(initial) : Value::fromUndefined()};
    Pinned<TableObject> pinned = Store::current().adopt(table);
    table->elements_.assign(static_cast<size_t>(limits.min),
                            isTaggedType(element) ? value.get().rawBits() : initial);
    table->data_ = {table->elements_.data(), limits.min};
    return pinned;
}

void TableObject::visitEdges(EdgeVisitor& visitor) {
    for (uint64_t& bits : elements_) visitSlot(visitor, element_, &bits);
}

int64_t TableObject::grow(uint64_t delta, uint64_t bits) {
    const uint64_t before = elements_.size();
    const uint64_t most = limits_.hasMax ? std::min(limits_.max, kMaxTableSize) : kMaxTableSize;
    if (before > most || delta > most - before) return -1;
    if (delta != 0) {
        elements_.resize(static_cast<size_t>(before + delta), bits);
        data_ = {elements_.data(), before + delta};
    }
    return static_cast<int64_t>(before);
}

// ---------------------------------------------------------------- Global, Tag

Pinned<GlobalObject> GlobalObject::create(ValType type, bool isMutable, const Slot& initial) {
    auto* global = new GlobalObject(type, isMutable);
    ShadowStackFrame frame;
    Rooted<Value> value{isTaggedType(type) ? Value(initial.lo) : Value::fromUndefined()};
    Pinned<GlobalObject> pinned = Store::current().adopt(global);
    global->own_ = isTaggedType(type) ? Slot::fromBits(value.get().rawBits()) : initial;
    return pinned;
}

void GlobalObject::visitEdges(EdgeVisitor& visitor) {
    if (home_) {
        visitor.entity(home_);  // which reports the cell
    } else {
        visitSlot(visitor, type_, &own_.lo);
    }
}

Pinned<TagObject> TagObject::create(const Signature* signature, uint32_t typeId) {
    if (typeId == kNoIndex) typeId = plainFunctionType(signature->params, signature->results);
    return Store::current().adopt(new TagObject(signature, typeId));
}

// ---------------------------------------------------------------- Functions

const Signature& HostCall::signature() const { return *function_.func_.signature; }
void* HostCall::user() const { return function_.user_; }

Pinned<HostFunction> HostFunction::create(const Signature* signature, HostCallback callback, Value target,
                                          void* user, void (*freeUser)(void*), uint32_t typeId) {
    ShadowStackFrame frame;
    Rooted<Value> targetRoot{target};
    if (!signature->host.load(std::memory_order_acquire)) compileSignatureThunks({&signature, 1});
    Store& store = Store::current();
    auto* made = new HostFunction();
    Pinned<HostFunction> pinned = store.adopt(made);
    made->callback_ = callback;
    made->user_ = user;
    made->freeUser_ = freeUser;
    made->target_ = targetRoot.get().rawBits();
    made->instance_ = {store.context(), made};
    Func& func = made->func_;
    func.typeId = typeId != kNoIndex ? typeId : plainFunctionType(signature->params, signature->results);
    func.index = kNoIndex;
    func.instance = &made->instance_;
    func.code = signature->host.load(std::memory_order_acquire);
    func.tailCode = func.code;
    func.owner = made;
    func.signature = signature;
    return pinned;
}

HostFunction::~HostFunction() {
    if (freeUser_) freeUser_(user_);
}

void HostFunction::visitEdges(EdgeVisitor& visitor) {
    visitor.value(&target_);
    visitor.wrapper(&func_.wrapper);
}

void setFuncWrapper(const Func* func, Value object) {
    func->wrapper = object.rawBits();
    if (func->owner->kind() == Entity::Kind::Instance) {
        static_cast<Instance*>(func->owner)->wrapped_.push_back(func);
    }
}

// The slots hold the arguments, then room for the results; `hostThunk` made
// them and reads the results as soon as this returns.
void hostCall(HostInstance* instance, Slot* slots) {
    ShadowStackFrame frame;
    const HostFunction& function = *instance->self;
    const Signature& signature = *function.func_.signature;
    const auto argCount = static_cast<uint32_t>(signature.params.size());
    const auto resultCount = static_cast<uint32_t>(signature.results.size());
    runtime::RootedBlock refs(1 + argCount + resultCount);
    refs.set(0, Value(function.target_));
    for (uint32_t i = 0; i < argCount; ++i) {
        if (isTaggedType(signature.params[i])) refs.set(1 + i, Value(slots[i].lo));
    }
    Slot* results = slots + argCount;
    for (uint32_t i = 0; i < resultCount; ++i) {
        results[i] = {};
        if (isTaggedType(signature.results[i])) {
            refs.set(1 + argCount + i, Value(nullRefBits(signature.results[i])));
        }
    }
    HostCall call(function, slots, refs.slots());
    function.callback_(call);
    for (uint32_t i = 0; i < resultCount; ++i) {
        if (isTaggedType(signature.results[i])) results[i].lo = refs.slots()[1 + argCount + i].rawBits();
    }
}

void callFunc(const Func* func, std::span<const Slot> args, std::span<Slot> results) {
    const Signature& signature = *func->signature;
    const void* code = signature.enter.load(std::memory_order_acquire);
    if (!code) {
        ShadowStackFrame frame;
        runtime::RootedBlock refs(static_cast<uint32_t>(args.size()));
        for (size_t i = 0; i < args.size(); ++i) {
            if (isTaggedType(signature.params[i])) refs.set(static_cast<uint32_t>(i), Value(args[i].lo));
        }
        const Signature* one = &signature;
        compileSignatureThunks({&one, 1});
        std::vector<Slot> again(args.begin(), args.end());
        for (size_t i = 0; i < args.size(); ++i) {
            if (isTaggedType(signature.params[i])) again[i].lo = refs.slots()[i].rawBits();
        }
        return callFunc(func, again, results);
    }

    constexpr size_t kInline = 16;
    Slot few[kInline];
    std::unique_ptr<Slot[]> many;
    Slot* slots = few;
    const size_t count = std::max(args.size(), results.size());
    if (count > kInline) {
        many = std::make_unique<Slot[]>(count);
        slots = many.get();
    }
    std::copy(args.begin(), args.end(), slots);
    Store& store = Store::current();
    {
        ShadowStackFrame frame;
        Store::Activation active(store);
        rtEnterJs(reinterpret_cast<bronze_fn_code>(reinterpret_cast<uintptr_t>(code)),
                  reinterpret_cast<uintptr_t>(func), reinterpret_cast<uintptr_t>(store.context()), 0,
                  reinterpret_cast<const uint64_t*>(slots));
    }
    std::copy(slots, slots + results.size(), results.begin());
}

// ---------------------------------------------------------------- Exceptions

namespace {
// Marks the handles that stand for ExceptionData. A class tag's low bits are
// the handle's own.
alignas(8) const char kExceptionClass = 0;
}  // namespace

Value makeException(TagObject* tag, std::span<const Slot> payload) {
    ShadowStackFrame frame;
    Store& store = Store::current();
    const std::vector<ValType>& types = tag->signature().params;
    runtime::RootedBlock refs(static_cast<uint32_t>(types.size()));
    auto data = std::make_unique<ExceptionData>();
    data->tag = tag;
    data->payload.assign(payload.begin(), payload.end());
    for (uint32_t i = 0; i < types.size(); ++i) {
        if (isTaggedType(types[i])) refs.set(i, Value(payload[i].lo));
    }
    Rooted<Value> prototype{store.hooks().exceptionPrototype ? store.hooks().exceptionPrototype()
                                                             : Value::fromUndefined()};
    const Value handle = runtime::rtMakeHandle(data.get(), &Store::destroyException,
                                               runtime::Finalize::InSweep, prototype.get(), &kExceptionClass);
    for (uint32_t i = 0; i < types.size(); ++i) {
        if (isTaggedType(types[i])) data->payload[i].lo = refs.slots()[i].rawBits();
    }
    data->handle = handle.rawBits();
    store.addException(data.release());
    return handle;
}

const ExceptionData* exceptionOf(Value value) {
    if (!value.isObject() || runtime::rtHandleClassTag(value) != &kExceptionClass) return nullptr;
    return static_cast<const ExceptionData*>(runtime::rtHandleDataAnyRealm(value));
}

}  // namespace bronze::wasm
