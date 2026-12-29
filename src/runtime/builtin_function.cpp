// `Function` and `Function.prototype` — the Function global constructor and
// its prototype object (ECMA-262 20.2), holder of `call`, `apply`, `bind`,
// `toString`, `constructor` and `[Symbol.hasInstance]` as its own statics,
// which is where every function object keeps its own named properties and
// where the function-receiver read ladder ends
// (rt_prop_function.cpp).
//
// `Function.prototype` is itself a callable function object (20.2.3) that
// returns undefined when called, with no `prototype` and no [[Construct]].
// Constructor-from-string (`new Function(...)` or `Function(...)`) is out of
// scope for an AOT compiler and is diagnosed by name with a TypeError.
//
// `bind` is a row here and a body elsewhere: it has to MAKE a function, and
// the making — the trampoline, the cell that holds [[BoundTargetFunction]],
// [[BoundThis]] and [[BoundArguments]], and the construct-path unwrapping —
// is builtin_function_bind.cpp's whole subject.

#include <cstdint>
#include <string>
#include <string_view>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/eval_scope.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/selfhost.h"
#include "runtime/host_globals.h"
#include "runtime/fn_source.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/integrity.h"
#include "runtime/profile.h"
#include "runtime/proxy.h"
#include "runtime/realm.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

// 20.2.1 The Function Constructor.
// Constructor-from-string (`new Function(...)` or `Function(...)`) is out of
// scope for an AOT compiler — refused by name, UNLESS the embedding host
// installed an answer of its own (host_globals.h, rtSetDynamicFunctionHost).
// The refusal is the default and stays the whole story for a standalone
// program; a host that runs an interpreter beside the compiled code can
// legitimately do what bronze cannot.
uint64_t functionConstructorBody(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (const DynamicFunctionHost& host = rtDynamicFunctionHost()) {
        // Rooted before the call and read through the block, not copied out of
        // it: the host allocates (it is building a function object), and a copy
        // taken here would name a pre-collection address by the time the host
        // read it.
        RootedArgs args(argc, argv);
        return host(DynamicFunctionKind::Ordinary,
                    std::span<const Value>(args.data(), args.count()))
            .rawBits();
    }
    return rtThrowTypeError(
               "Function: dynamic code compilation from strings is out of scope for an AOT compiler")
        .rawBits();
}

// 20.2.3 The Function Prototype Object is itself a built-in function object.
// When called, it accepts any arguments and returns undefined.
//
// The profile record is what keeps this a code pointer of its own: interning
// is by code pointer, and MSVC's `/OPT:ICF` folds every `return undefined`
// native — a test's placeholder, a no-op callback — into ONE address, after
// which `rtNativeFunction(thatBody)` would hand back %Function.prototype%
// itself, with its own members and without a `prototype` (iterator.cpp's
// async self-hook says the same).
uint64_t functionPrototypeBody(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    recordHelperCall("functionPrototypeBody");
    return Value::fromUndefined().rawBits();
}

static thread_local Value g_functionPrototype = Value::fromUndefined();
static thread_local Value g_functionConstructor = Value::fromUndefined();

uint64_t functionCall(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t functionApply(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t functionToString(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*);

// 20.2.3.1-.5 as `Function.prototype`'s own data properties, in the clause's
// order after `constructor`. `bind` is a row here and a body elsewhere
// (builtin_function_bind.cpp).
const NativeMethod kFunctionMethods[] = {
    {"apply", functionApply, 2, 2, "Function.apply"},
    {"bind", rtFunctionBindBuiltin, 1, 1, "Function.bind"},
    {"call", functionCall, 1, 1, "Function.call"},
    {"toString", functionToString, 0, 0, "Function.toString"},
};

uint64_t throwTypeErrorBody(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return rtThrowTypeError("'caller', 'callee', and 'arguments' properties may not be accessed on "
                            "strict mode functions or the arguments objects for calls to them")
        .rawBits();
}

void ensureFunctionIntrinsics() {
    if (g_functionPrototype.isObject()) return;

    // 20.2.3: Function.prototype is a callable function object, with 20.2.3's
    // own `name` "" and `length` 0, and no `prototype` property and no
    // [[Construct]], as every native that is not named as a constructor.
    Rooted<Value> proto{rtNativeFunction(functionPrototypeBody, 0, "", 0)};

    // 20.2.1: Function constructor object.
    Rooted<Value> ctor{rtNativeFunction(functionConstructorBody, 1, "Function", 1)};
    ctor.get().asObject<FunctionHeader>()->prototype = proto.get();
    ctor.get().asObject<FunctionHeader>()->instance_shape =
        rtRootShapeForPrototype(proto.get());
    // 20.2.2.2: `Function.prototype` is neither writable nor configurable.
    ctor.get().asObject<FunctionHeader>()->prototype_readonly = true;

    g_functionPrototype = proto.get();
    g_functionConstructor = ctor.get();
    rtHeap().add_permanent_root(&g_functionPrototype);
    rtHeap().add_permanent_root(&g_functionConstructor);

    // The members are the prototype's own statics, which is where every
    // function object keeps its own named properties; every function
    // receiver's read ladder ends at them (rt_prop_function.cpp), so
    // `f.call` finds the same slot `Object.getOwnPropertyDescriptor(
    // Function.prototype, "call")` describes.
    rtEnsureFunctionProperties(proto);
    {
        // 20.2.3.1, a DEFINITION so it does not write through.
        Rooted<Value> key{rtMakeString("constructor")};
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, ctor, nullptr,
                                                    /*enumerable=*/false, /*defineOwn=*/true);
    }
    rtDefineMethods(proto, kFunctionMethods, std::size(kFunctionMethods));
    // 20.2.3.6: { writable: false, enumerable: false, configurable: false },
    // the one member of the five that a program cannot replace — 7.3.22
    // OrdinaryHasInstance is what `instanceof` runs, and a non-writable hook
    // is what keeps that a fact about every function.
    Rooted<Value> hasInstKey{Value::fromSymbol(rtSymbolHasInstance())};
    Rooted<Value> hasInstFn{
        rtNativeFunction(rtFunctionHasInstanceBuiltin, 1, "[Symbol.hasInstance]", 1)};
    proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), hasInstKey, hasInstFn,
                                                /*ic=*/nullptr, /*enumerable=*/false,
                                                /*defineOwn=*/true, /*receiver=*/nullptr,
                                                /*refused=*/nullptr, /*writable=*/false,
                                                /*configurable=*/false);
    // 10.2.4 AddRestrictedFunctionProperties.
    Rooted<Value> thrower{rtThrowTypeErrorFunction()};
    for (const char* name : {"caller", "arguments"}) {
        Rooted<Value> key{rtMakeString(name)};
        ObjectHeader::defineAccessor(rtHeap(), rtArena(), proto, key, thrower, thrower,
                                     /*enumerable=*/false);
    }
}

bool requireFunctionReceiver(Value self, const char* method) {
    // 20.2.3.1 and 20.2.3.3 step 1 are "If IsCallable(func) is false, throw" —
    // IsCallable, not "is a function object", which is what lets
    // `proxyOverFunction.call(...)` reach the proxy's [[Call]] instead of
    // being refused for a receiver the language considers callable.
    if (rtIsCallableValue(self)) return true;
    rtThrowTypeError(std::string("Function.prototype.") + method +
                     " called on a value that is not a function");
    return false;
}

// 20.2.3.3 Function.prototype.call(thisArg, ...args).
//
// The argument block is a RootedBlock rather than `argv + 1`. `argv` is the raw
// block this helper was entered with, and `bronze_dynamic_call` may reach a
// callee that allocates before it reads it — so the values are re-rooted here
// rather than assumed to still be where the caller left them.
static uint64_t dispatchForwardedCall(uint64_t calleeBits, uint64_t thisArgBits, uint32_t forwarded,
                                      const uint64_t* fwdArgv) {
    const Value selfVal(calleeBits);
    if (selfVal.isObject() && selfVal.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        const auto* fnHdr = selfVal.asObject<FunctionHeader>();
        if ((fnHdr->realmSlot() == 0 || fnHdr->realmSlot() == rtCurrentRealmSlot()) &&
            rtEntersWithoutScope(fnHdr) && (fnHdr->arity == 0 || forwarded >= fnHdr->arity)) {
            if (!fnHdr->isNativeCode() || rtIsSelfHostedCode(reinterpret_cast<const void*>(fnHdr->code))) {
                return rtEnterJs(fnHdr->code, fnHdr->env_record.rawBits(), thisArgBits, forwarded, fwdArgv);
            }
            return fnHdr->code(fnHdr->env_record.rawBits(), thisArgBits, forwarded, fwdArgv);
        }
    }
    return bronze_dynamic_call(calleeBits, thisArgBits, forwarded, fwdArgv);
}

uint64_t functionCall(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    const Value selfVal(thisBits);
    if (selfVal.isObject() && selfVal.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        const uint32_t forwarded = argc > 1 ? argc - 1 : 0;
        const uint64_t thisArgBits = argc > 0 ? argv[0] : Value::fromUndefined().rawBits();
        const uint64_t* fwdArgv = forwarded > 0 ? (argv + 1) : nullptr;
        return dispatchForwardedCall(thisBits, thisArgBits, forwarded, fwdArgv);
    }
    RootedArgs args(argc, argv);
    Rooted<Value> fn{Value(thisBits)};
    if (!requireFunctionReceiver(fn.get(), "call")) return Value::fromUndefined().rawBits();
    Rooted<Value> thisArg{args[0]};

    const uint32_t forwarded = args.count() > 1 ? args.count() - 1 : 0;
    const uint64_t* fwdArgv =
        forwarded > 0 ? reinterpret_cast<const uint64_t*>(args.data() + 1) : nullptr;
    return bronze_dynamic_call(fn.get().rawBits(), thisArg.get().rawBits(), forwarded, fwdArgv);
}

// 20.2.3.1 Function.prototype.apply(thisArg, argArray).
//
// `null` and `undefined` for the array mean "no arguments" (step 3), which is
// what separates `f.apply(o)` from `f.apply(o, [])` in spelling only. Anything
// else goes through 7.3.19 CreateListFromArrayLike, which accepts ANY object
// with a `length` — a real array, an `arguments` object, a NodeList, a
// hand-written `{length: 2, 0: "a", 1: "b"}`. A PRIMITIVE is the one refusal
// step 1 names, and it is a catchable TypeError rather than a fatal, because
// the specification says exactly what that call means.
//
// `f.apply(null, arrayLike)` is how a program spells "call with these
// arguments" when it does not have an array in hand, and it is common enough in
// library code that refusing it stopped real programs. The refusal it replaces
// said bronze had no array-like protocol; it has one now (rt_builtins.h), and
// `Array.from` and the typed-array constructors read the same one.
BRONZE_NOINLINE uint64_t functionApplySlow(uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    if (argc >= 2 && Value(argv[1]).isObject() &&
        Value(argv[1]).asObject<HeapObjectHeader>()->flags == HeapKind::Array &&
        !rtArrayChainHoldsIndex(Value(argv[1]))) {
        const bool isFn = Value(thisBits).isObject() &&
                          Value(thisBits).asObject<HeapObjectHeader>()->flags == HeapKind::Function;
        if (isFn || rtIsCallableValue(Value(thisBits))) {
            const ArrayHeader* arr = Value(argv[1]).asObject<ArrayHeader>();
            const uint32_t count = arr->length;
            if (count <= kMaxAppliedArguments) {
                const uint64_t thisArg = argv[0];
                if (count == 0) {
                    return dispatchForwardedCall(thisBits, thisArg, 0, nullptr);
                }
                const bool dense = arr->elements.isPointer() && arr->head_offset <= arr->capacity &&
                                   count <= arr->capacity - arr->head_offset;
                if (dense && count <= 16 && arr->elementsAreNumbers()) {
                    uint64_t stackArgs[16];
                    const Value* src = std::as_const(*arr).elementsData();
                    const uint64_t holeBits = Value::fromHole().rawBits();
                    const uint64_t undefBits = Value::fromUndefined().rawBits();
                    for (uint32_t i = 0; i < count; ++i) {
                        const uint64_t bits = src[i].rawBits();
                        stackArgs[i] = bits == holeBits ? undefBits : bits;
                    }
                    return dispatchForwardedCall(thisBits, thisArg, count, stackArgs);
                }
                RootedBlock block(count);
                if (dense) {
                    const Value* src = std::as_const(*arr).elementsData();
                    for (uint32_t i = 0; i < count; ++i) {
                        const Value v = src[i];
                        block.set(i, v.isHole() ? Value::fromUndefined() : v);
                    }
                } else {
                    for (uint32_t i = 0; i < count; ++i) block.set(i, arr->getElem(i));
                }
                return dispatchForwardedCall(thisBits, thisArg, count, block.data());
            }
        }
    }
    RootedArgs args(argc, argv);
    Rooted<Value> fn{Value(thisBits)};
    if (!requireFunctionReceiver(fn.get(), "apply")) return Value::fromUndefined().rawBits();
    Rooted<Value> thisArg{args[0]};
    Rooted<Value> list{args[1]};

    if (list.get().isNull() || list.get().isUndefined()) {
        RootedBlock empty(0);
        return bronze_dynamic_call(fn.get().rawBits(), thisArg.get().rawBits(), 0, empty.data());
    }
    if (!list.get().isObject()) {
        return rtThrowTypeError(
                   "CreateListFromArrayLike called on a non-object: Function.prototype.apply "
                   "needs an array-like argument list")
            .rawBits();
    }
    // The length is read before the block is built, and each element through
    // the rooted source — both reads can run a getter, and the block's
    // construction allocates.
    const uint32_t count = rtArrayLikeLength(list);
    if (!rtCheckAppliedArgumentCount(count, "Function.prototype.apply")) {
        return Value::fromUndefined().rawBits();
    }
    RootedBlock block(count);
    // An array whose chain holds no index (the common list: an array literal,
    // a rest array, an `arguments` object) has its elements read straight out
    // of it, a hole as undefined: that is Get for every index, and no read
    // can run script, so the answer cannot change under the loop.
    if (list.get().asObject<HeapObjectHeader>()->flags == HeapKind::Array &&
        !rtArrayChainHoldsIndex(list.get())) {
        const ArrayHeader* arr = list.get().asObject<ArrayHeader>();
        for (uint32_t i = 0; i < count; ++i) block.set(i, arr->getElem(i));
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            block.set(i, rtArrayLikeElement(list, i));
        }
    }
    return bronze_dynamic_call(fn.get().rawBits(), thisArg.get().rawBits(), count, block.data());
}

BRONZE_NOINLINE uint64_t functionApplySmallDirect(const FunctionHeader* fnHdr, uint64_t thisArg,
                                                    const ArrayHeader* arr, uint32_t count, bool isJs) {
    uint64_t stackArgs[16];
    const Value* src = std::as_const(*arr).elementsData();
    const uint64_t holeBits = Value::fromHole().rawBits();
    const uint64_t undefBits = Value::fromUndefined().rawBits();
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t bits = src[i].rawBits();
        stackArgs[i] = bits == holeBits ? undefBits : bits;
    }
    if (isJs) {
        uint32_t callArgc = count;
        if (count < fnHdr->arity) {
            for (uint32_t i = count; i < fnHdr->arity; ++i) stackArgs[i] = undefBits;
            callArgc = fnHdr->arity;
        }
        return rtEnterJs(fnHdr->code, fnHdr->env_record.rawBits(), thisArg, callArgc, stackArgs);
    }
    return fnHdr->code(fnHdr->env_record.rawBits(), thisArg, count, stackArgs);
}

uint64_t functionApply(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    // Leaf fast path: no RootedBlock / stackArgs in this frame so the compiler
    // omits stack-canary setup for common dense <= 16-arg direct JS/native calls.
    if (argc >= 2 && Value(argv[1]).isObject() &&
        Value(argv[1]).asObject<HeapObjectHeader>()->flags == HeapKind::Array &&
        !rtArrayChainHoldsIndex(Value(argv[1]))) {
        const Value fnVal(thisBits);
        if (fnVal.isObject() && fnVal.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
            const auto* fnHdr = fnVal.asObject<FunctionHeader>();
            const auto* arr = Value(argv[1]).asObject<ArrayHeader>();
            const uint32_t count = arr->length;
            const bool isJs =
                !fnHdr->isNativeCode() || rtIsSelfHostedCode(reinterpret_cast<const void*>(fnHdr->code));
            if ((fnHdr->realmSlot() == 0 || fnHdr->realmSlot() == rtCurrentRealmSlot()) &&
                rtEntersWithoutScope(fnHdr)) {
                if (count == 0) {
                    if (fnHdr->arity == 0) {
                        return isJs ? rtEnterJs(fnHdr->code, fnHdr->env_record.rawBits(), argv[0], 0, nullptr)
                                    : fnHdr->code(fnHdr->env_record.rawBits(), argv[0], 0, nullptr);
                    }
                    if (isJs && fnHdr->arity <= 16) {
                        return functionApplySmallDirect(fnHdr, argv[0], arr, 0, true);
                    }
                } else if (count <= 16 && arr->elements.isPointer() && arr->head_offset <= arr->capacity &&
                           count <= arr->capacity - arr->head_offset) {
                    if (isJs ? (fnHdr->arity <= 16) : (fnHdr->arity == 0 || count >= fnHdr->arity)) {
                        return functionApplySmallDirect(fnHdr, argv[0], arr, count, isJs);
                    }
                }
            }
        }
    }
    return functionApplySlow(thisBits, argc, argv);
}

// 20.2.3.5 Function.prototype.toString().
//
// The spec's first branch is the one that matters: a function with source text
// returns THAT TEXT, verbatim, and the string is expected to parse back into
// an equivalent function. Every engine honours it, and library code leans on
// it — argument-name extraction for dependency injection, `Function.toString`
// checks that decide whether a hook is still the original, and the class-name
// sniffing that reads `class X` off the front of a constructor. Answering
// `[native code]` for every one of them was a wrong answer with no diagnostic:
// the caller cannot tell a compiled function from a builtin, so it silently
// took the builtin path.
//
// A NATIVE function — a builtin, a bound function, a host one — has no source
// text and the NativeFunction string is the whole of the correct answer.
uint64_t functionToString(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Value self(thisBits);
    if (!requireFunctionReceiver(self, "toString")) return Value::fromUndefined().rawBits();
    // 20.2.3.5 step 3: a callable that is not a function object — a proxy
    // over a function — has no source text and no [[InitialName]], so it is
    // the anonymous NativeFunction form.
    if (self.asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
        return rtMakeString("function () { [native code] }").rawBits();
    }
    auto* fn = self.asObject<FunctionHeader>();
    if (!fn->isNativeCode()) {
        const std::string_view text = rtFunctionSourceText(reinterpret_cast<void*>(fn->code));
        if (!text.empty()) return rtMakeString(text).rawBits();
        // One of the library's own, written in JavaScript (selfhost_objects.h).
        if (fn->realmSlot() == 0) {
            const std::string own = fn->name ? rtUtf8Chars(fn->name) : std::string();
            return rtMakeString("function " + own + "() { [native code] }").rawBits();
        }
        // Compiled, and its text was left out of the image. That is what
        // `--no-fn-source` does, and saying so by name is the point: the
        // alternative is the `[native code]` answer this function exists to
        // stop handing back, which no caller can tell from a real one.
        std::string name = fn->name ? rtUtf8Chars(fn->name) : std::string();
        return rtThrowTypeError("Function.prototype.toString: no source text for " +
                                (name.empty() ? std::string("this function")
                                              : "'" + name + "'") +
                                " (the program was built with --no-fn-source)")
            .rawBits();
    }
    if (fn->name && fn->name->getLength() > 0) {
        std::string name = rtUtf8Chars(fn->name);
        return rtMakeString("function " + name + "() { [native code] }").rawBits();
    }
    return rtMakeString("function () { [native code] }").rawBits();
}

}  // namespace

Value rtFunctionConstructorObject() {
    ensureFunctionIntrinsics();
    return g_functionConstructor;
}

Value rtFunctionPrototypeObject() {
    ensureFunctionIntrinsics();
    return g_functionPrototype;
}

Value rtThrowTypeErrorFunction() {
    Rooted<Value> fn{rtNativeFunction(throwTypeErrorBody, 0, "", 0)};
    // 10.2.4.1: not extensible, its `name` and `length` fixed.
    if (!rtIsHardened(fn.get()) && rtIntegrityLevel(fn.get()) != IntegrityLevel::Frozen) {
        rtFreezeObject(fn.get());
    }
    return fn.get();
}

Value rtFunctionPrototypeIfBuilt() {
    return g_functionPrototype;
}

bool rtIsFunctionConstructor(Value fn) {
    if (!fn.isObject()) return false;
    HeapObjectHeader* hdr = fn.asObject<HeapObjectHeader>();
    if (hdr->flags != HeapKind::Function) return false;
    return reinterpret_cast<FunctionHeader*>(hdr)->code == functionConstructorBody;
}

uint64_t rtFunctionHasInstanceBuiltin(uint64_t, uint64_t thisBits, uint32_t argc,
                                      const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Value self(thisBits);
    Value v = args[0];
    return Value::fromBool(rtOrdinaryHasInstance(self, v)).rawBits();
}

// 19.2.1 The eval Function — `Function`'s sibling, and it lives here beside
// the constructor whose story it shares. The body performs step 2 itself (a
// non-string argument comes straight back — `eval(5)` is 5 with or without a
// host, because no compilation is involved), and delegates source text to the
// host's answer exactly as functionConstructorBody above does. This is the
// indirect eval, of the global environment; a call by the name `eval` is
// __bronze_direct_eval's (eval_scope.h), which knows this function by its
// address. At namespace scope for that, and because builtin_number.cpp's
// global-function table takes its address at static initialization.
uint64_t rtGlobalEvalBody(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (args.count() == 0) return Value::fromUndefined().rawBits();
    if (!args[0].isString()) return args[0].rawBits();
    return rtEvalSource(args[0], std::string()).rawBits();
}

}  // namespace bronze::runtime

extern "C" uint64_t bronze_function_apply(uint64_t fnBits, uint64_t thisArg, uint64_t argArr) {
    const uint64_t args[2] = {thisArg, argArr};
    return bronze::runtime::functionApply(0, fnBits, 2, args);
}
