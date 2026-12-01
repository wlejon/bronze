#include <cstring>
#include <new>
#include "runtime/fn.h"

#include <cstdlib>
#include <iostream>
#include <vector>

#include <brass/gc/native_frames.hpp>
#include <brass/interpreter/interpreter.hpp>
#include <brass/runtime/exception.hpp>

#include "runtime/builtin_object.h"
#include "runtime/exception.h"
#include "runtime/profile.h"
#include "runtime/realm.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/tls_block.h"

namespace bronze {

bool FunctionHeader::hasOwnStatics() const noexcept {
    return shape != nullptr && (shape->key.valid() || shape->isDictionary());
}

FunctionHeader* FunctionHeader::create(Heap& heap, NativeFunctionCode code, Value env_record,
                                       uint32_t arity, uint32_t function_flags) {
    // The shape first: its first use builds the thread's function root, an
    // arena node, so nothing about it moves.
    Shape* shape = runtime::rtFunctionShape();
    size_t payload_bytes = sizeof(FunctionHeader) - sizeof(HeapObjectHeader);
    HeapObjectHeader* raw_hdr = heap.allocate(payload_bytes, Tag::Object);
    // HERE, and not at the four call sites that used to do it after this
    // returns. `Heap::allocate` leaves `flags` zero, which reads as
    // `HeapKind::Plain`, and every reader that dispatches on the kind must
    // see a function from the first word on. The window was only ever as wide
    // as the caller's next few lines; it is now not a window at all.
    raw_hdr->flags = HeapKind::Function;
    auto* fn = reinterpret_cast<FunctionHeader*>(raw_hdr);
    fn->shape = shape;
    fn->overflow = Value::fromUndefined();
    fn->code = code;
    fn->env_record = env_record;
    fn->prototype = Value::fromUndefined();
    fn->instance_shape = nullptr;
    fn->name = nullptr;
    fn->arity = arity;
    fn->length = 0;
    // A native compiled code may call as the function it is: C++ (or a
    // self-hosted builtin) that reads no new.target scope, which every native
    // but the Object constructor is (builtin_object_methods.cpp reads it).
    // The bit is what generated code's call test reads (bronze_abi.h,
    // BRONZE_ABI_FN_FLAG_DIRECT_CALL), with the native's arity and realm.
    if ((function_flags & BRONZE_ABI_FN_FLAG_NATIVE) != 0 && code != &runtime::objectConstructorBody) {
        function_flags |= BRONZE_ABI_FN_FLAG_DIRECT_CALL;
    }
    fn->function_flags = static_cast<uint8_t>(function_flags);
    // Explicit, like every field here: the memory is a raw heap block, so a
    // field the constructor-syntax initializers name is still garbage until
    // this function writes it.
    fn->construct_vetted = false;
    // NOT ordinary padding, and the difference is why it is written here rather
    // than left to the loop below: `bronze_construct` DISPATCHES on this byte,
    // so residue in it makes an ordinary closure allocate a Map — a type
    // confusion whose symptom is a segfault in whatever reads the object next,
    // and which only appears once the heap has recycled a block with the right
    // byte in the right place.
    fn->native_base = 0;
    // The byte whole first: its other six bits are padding the scan reads.
    std::memset(reinterpret_cast<uint8_t*>(fn) + BRONZE_ABI_FN_FLAGS_WORD_OFFSET + 3, 0, 1);
    fn->prototype_readonly = (function_flags & BRONZE_ABI_FN_FLAG_CLASS_CTOR) != 0;
    fn->harden_on_write = false;
    fn->statics_materialized = 0;
    // The bits above the flag byte are the compiler's instance-capacity
    // prediction (bronze_abi.h, BRONZE_ABI_FN_INLINE_SLOTS_SHIFT), packed into
    // `statics_materialized` bits 1..6.
    const uint32_t inlineWant =
        (function_flags >> BRONZE_ABI_FN_INLINE_SLOTS_SHIFT) & BRONZE_ABI_FN_INLINE_SLOTS_MASK;
    if (inlineWant != 0) {
        fn->setPredictedInlineSlots(Shape::clampInlineSlots(inlineWant));
    }
    // The word these bools share is scanned as a Value; unwritten padding in
    // it is recycled-memory residue that can parse as a heap pointer (fn.h).
    // The realm compiled code is made in (fn.h): the current one, or 0 before
    // any realm exists on the thread. A native (a builtin, a host function, a
    // promise's resolver) is 0, every realm's: it runs in whichever realm
    // calls it, and a builtin that calls back into a program (a sort
    // comparator, a getter) must not move the program out of its own realm.
    // A bound function takes its target's (builtin_function_bind.cpp).
    fn->setRealmSlot((function_flags & BRONZE_ABI_FN_FLAG_NATIVE) != 0 ? 0 : rtCurrentRealmSlot());
    // Undefined, not null: null is a legal [[Prototype]] a program can set,
    // so the "never written" state needs a value of its own.
    fn->parent = Value::fromUndefined();
    return fn;
}

namespace {

BRONZE_NOINLINE FunctionHeader* createCompiledSlow(Heap& heap, NativeFunctionCode code, uint32_t arity,
                                                   uint32_t length, uint32_t nameKey, uint32_t fnFlags,
                                                   uint64_t envBits) {
    Rooted<Value> env{Value(envBits)};
    FunctionHeader* fn =
        FunctionHeader::create(heap, code, Value::fromUndefined(), arity, fnFlags);
    fn->env_record = env.get().isUndefined() ? Value::fromObject(fn) : env.get();
    runtime::rtSetFunctionNameAndLength(fn, nameKey, length);
    return fn;
}

}  // namespace

FunctionHeader* FunctionHeader::createCompiled(Heap& heap, NativeFunctionCode code, uint32_t arity,
                                               uint32_t length, uint32_t nameKey, uint32_t fnFlags,
                                               uint64_t envBits) {
    constexpr size_t kPayloadBytes = sizeof(FunctionHeader) - sizeof(HeapObjectHeader);
    HeapObjectHeader* raw_hdr = heap.tryAllocate(kPayloadBytes, Tag::Object);
    if (!raw_hdr) [[unlikely]] {
        return createCompiledSlow(heap, code, arity, length, nameKey, fnFlags, envBits);
    }
    raw_hdr->flags = HeapKind::Function;
    auto* fn = reinterpret_cast<FunctionHeader*>(raw_hdr);
    fn->shape = runtime::rtFunctionShape();
    // No collection happened and `fn` is guaranteed young, so initial fields
    // need neither roots nor interior write-barrier checks.
    new (&fn->overflow) HeapValue(Value::fromUndefined());
    fn->code = code;
    const Value envVal =
        (envBits == BRONZE_ABI_UNDEFINED_BITS) ? Value::fromObject(fn) : Value(envBits);
    new (&fn->env_record) HeapValue(envVal);
    uint64_t zero = 0;
    std::memcpy(reinterpret_cast<uint8_t*>(fn) + BRONZE_ABI_FN_FLAGS_WORD_OFFSET, &zero, 8);
    uint32_t flags = fnFlags;
    if ((flags & BRONZE_ABI_FN_FLAG_NATIVE) != 0 && code != &runtime::objectConstructorBody) {
        flags |= BRONZE_ABI_FN_FLAG_DIRECT_CALL;
    }
    fn->function_flags = static_cast<uint8_t>(flags);
    fn->prototype_readonly = (flags & BRONZE_ABI_FN_FLAG_CLASS_CTOR) != 0;
    bronze_tls_block* const tls = runtime::rtTls();
    fn->setRealmSlot((flags & BRONZE_ABI_FN_FLAG_NATIVE) != 0
                         ? 0u
                         : static_cast<uint32_t>(tls->realm_slot));
    new (&fn->prototype) HeapValue(Value::fromUndefined());
    fn->instance_shape = nullptr;
    fn->arity = arity;
    new (&fn->parent) HeapValue(Value::fromUndefined());
    if ((fnFlags >> BRONZE_ABI_FN_INLINE_SLOTS_SHIFT) != 0) [[unlikely]] {
        const uint32_t inlineWant =
            (fnFlags >> BRONZE_ABI_FN_INLINE_SLOTS_SHIFT) & BRONZE_ABI_FN_INLINE_SLOTS_MASK;
        if (inlineWant != 0) {
            fn->setPredictedInlineSlots(Shape::clampInlineSlots(inlineWant));
        }
    }
    if (nameKey == BRONZE_ABI_FN_NAME_NONE) {
        fn->name = nullptr;
        fn->length = 0;
    } else if (nameKey < tls->key_header_count && tls->key_header_tbl[nameKey] != 0) {
        fn->name = reinterpret_cast<StringHeader*>(tls->key_header_tbl[nameKey]);
        fn->length = length;
    } else {
        fn->name = nullptr;
        fn->length = 0;
        runtime::rtSetFunctionNameAndLength(fn, nameKey, length);
    }
    return fn;
}

Value FunctionHeader::call(Value thisArg, uint32_t argc, Value* argv) const {
    if (!code) {
        std::cerr << "Hard runtime error: Attempted to call uninitialized function code pointer" << std::endl;
        std::abort();
    }

    static_assert(sizeof(Value) == sizeof(uint64_t) && alignof(Value) == alignof(uint64_t));
    // The callee runs in its own realm (realm.h, CalleeRealmScope): a builtin
    // calling a program's callback, a super() into another realm's class.
    CalleeRealmScope realm(realmSlot());
    if (realm.dead()) return runtime::rtThrowTypeError(kDeadRealmCall);
    if (arity == 0 || argc >= arity) {
        return Value(rtEnterJs(code, env_record.rawBits(), thisArg.rawBits(), argc,
                               reinterpret_cast<const uint64_t*>(argv)));
    }

    // Arity adaptation: extend args with undefined up to arity. Unrooted, and
    // safe only because the callee's prologue stores its parameters into its
    // own root frame before it can allocate.
    constexpr uint32_t kStackArgsCap = 32;
    Value stack_args[kStackArgsCap];
    Value* args_data = stack_args;
    std::vector<Value> heap_args;
    if (arity > kStackArgsCap) {
        heap_args.resize(arity, Value::fromUndefined());
        args_data = heap_args.data();
    } else {
        for (uint32_t i = argc; i < arity; ++i) {
            stack_args[i] = Value::fromUndefined();
        }
    }
    for (uint32_t i = 0; i < argc; ++i) {
        args_data[i] = argv[i];
    }

    return Value(rtEnterJs(code, env_record.rawBits(), thisArg.rawBits(), arity,
                           reinterpret_cast<const uint64_t*>(args_data)));
}

static thread_local EnterJsHook s_enter_js_hook = nullptr;

EnterJsHook rtGetEnterJsHook() noexcept {
    return s_enter_js_hook;
}

void rtSetEnterJsHook(EnterJsHook hook) noexcept {
    s_enter_js_hook = hook;
}

namespace {

// A throw an interpreted frame made that no frame caught arrives as brass's
// interpreter exception; the runtime knows one kind (exception.h), so it
// continues as that. Out of line and past the catch, for exception.h's reason.
[[noreturn]] void rethrowAsBrass(uint64_t bits) {
    throw brass::runtime::BrassException(brass::HostValue::from_raw(bits));
}

BRONZE_NOINLINE uint64_t rtEnterJsInSlow(const JsEntryContext& ctx, bronze_fn_code code,
                                         uint64_t env_bits, uint64_t this_bits, uint32_t argc,
                                         const uint64_t* argv) {
    runtime::ActiveDynamicTokenScope activeScope(reinterpret_cast<const void*>(code));
    uint64_t thrown = 0;
    try {
        if (auto* hook = ctx.hook) {
            uint64_t result = 0;
            if (hook(code, env_bits, this_bits, argc, argv, &result)) return result;
        }
        brass::GeneratedCodeEntryScope entry;
        return bronze_enter_js_tls(code, env_bits, this_bits, argc, argv, ctx.tls);
    } catch (const brass::InterpreterThrownException& e) {
        thrown = e.value().raw_bits();
    }
    rethrowAsBrass(thrown);
}

}  // namespace

uint64_t rtEnterJs(bronze_fn_code code, uint64_t env_bits, uint64_t this_bits, uint32_t argc,
                   const uint64_t* argv) {
    const JsEntryContext ctx{s_enter_js_hook, bronze_tls_enter()};
    return rtEnterJsIn(ctx, code, env_bits, this_bits, argc, argv);
}

JsEntryContext JsEntryContext::current() noexcept {
    return JsEntryContext{s_enter_js_hook, bronze_tls_enter()};
}

uint64_t rtEnterJsIn(const JsEntryContext& ctx, bronze_fn_code code, uint64_t env_bits,
                     uint64_t this_bits, uint32_t argc, const uint64_t* argv) {
    if (BRONZE_UNLIKELY(ctx.hook != nullptr || runtime::rtHasDynamicModules())) {
        return rtEnterJsInSlow(ctx, code, env_bits, this_bits, argc, argv);
    }
    uint64_t thrown = 0;
    try {
        // Marks where C++ called generated code: a native raise lands at a
        // pad below it, never past this frame's destructors (the unwinder
        // carries it here as a C++ exception instead).
        brass::GeneratedCodeEntryScope entry;
        return bronze_enter_js_tls(code, env_bits, this_bits, argc, argv, ctx.tls);
    } catch (const brass::InterpreterThrownException& e) {
        thrown = e.value().raw_bits();
    }
    rethrowAsBrass(thrown);
}

void rtCallModuleEntry(void (*entry)()) {
    uint64_t thrown = 0;
    try {
        brass::GeneratedCodeEntryScope scope;
        entry();
        return;
    } catch (const brass::InterpreterThrownException& e) {
        thrown = e.value().raw_bits();
    }
    rethrowAsBrass(thrown);
}

}  // namespace bronze
