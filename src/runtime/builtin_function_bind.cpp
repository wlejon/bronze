// `Function.prototype.bind` (ECMA-262 20.2.3.2) and the bound function it
// makes (10.4.1).
//
// bronze has one function representation — a code pointer and an environment —
// so a bound function is not a new kind: it is a FunctionHeader whose code is
// the one trampoline below and whose env_record is a heap cell holding
// [[BoundTargetFunction]], [[BoundThis]] and [[BoundArguments]]. That is the
// arrangement chunk-one's host functions ride (embed_function.cpp), with the
// cell an EnvHeader instead of a native handle: every slot is a Value, so the
// collector's generic payload scan keeps the target, the receiver and every
// bound argument alive and current for exactly as long as the bound function
// is — no root source, no finalizer.
//
// `f.bind(a).bind(b)` NESTS: the outer bound function's target is the inner
// one, and its [[Call]] runs the inner trampoline, which prepends the inner
// args and replaces the receiver again — b is ignored, because the inner
// binding already fixed `this` to a. That is 20.2.3.2 run twice, literally,
// and 10.4.1.1 makes the nested call's answer identical to a flattened one's.
// [[Construct]] is where 10.4.1.2 demands the flattening — the instance's
// prototype must be the ULTIMATE target's — and bronze_construct gets it by
// recursion: it unwraps one bound layer, prepends that layer's args, and
// constructs the target, which unwraps the next (rt_object.cpp).

#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/builtin_object.h"
#include "runtime/env.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/proxy.h"
#include "runtime/realm.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/selfhost.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

// The env cell's slots. An EnvHeader and not a plain object: no shape, no
// keys, Values the payload scan forwards — and a program can never reach it,
// since nothing hands the env_record of a function out. `FirstBoundArg..` hold
// `[[BoundArguments]]` inline so bind allocates a single EnvHeader without a
// separate backing ArrayHeader.
enum BoundSlot : uint32_t { Target, BoundThis, FirstBoundArg, kMinBoundSlots = FirstBoundArg };

Value readBoundSlot(Rooted<Value>& env, uint32_t slot) {
    return env.get().asObject<EnvHeader>()->slotsData()[slot];
}

// One trampoline for every bound function; what tells two apart is the env
// cell. Built through FunctionHeader::create and never the singleton table —
// interning on this shared code pointer would collapse every bound function
// in the program into the first one, exactly as it would collapse closures.
uint64_t boundCallTrampoline(uint64_t envBits, uint64_t thisBits, uint32_t argc,
                             const uint64_t* argv) {
    // The target may be a bound function too, entered below with no prologue.
    rtCheckNativeStack();
    // Fast path when total arguments fit on the stack (<= 8): skip RootedArgs
    // + RootedBlock allocation when calling directly into the same realm
    // without missing arguments.
    constexpr uint32_t kInlineMaxArgs = 8;
    const Value envVal(envBits);
    if (envVal.isObject() && envVal.asObject<HeapObjectHeader>()->flags == EnvHeader::kFlags) {
        const EnvHeader* envHdr = envVal.asObject<EnvHeader>();
        if (envHdr->slotCount() >= BoundSlot::kMinBoundSlots) {
            const Value* slots = envHdr->slotsData();
            const Value targetVal = slots[BoundSlot::Target];
            const Value boundThisVal = slots[BoundSlot::BoundThis];
            const uint32_t bound = envHdr->slotCount() - BoundSlot::kMinBoundSlots;
            const uint64_t total64 = uint64_t{bound} + argc;
            if (total64 <= kInlineMaxArgs && targetVal.isObject() &&
                targetVal.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
                const FunctionHeader* targetFn = targetVal.asObject<FunctionHeader>();
                const uint32_t total = static_cast<uint32_t>(total64);
                const bool isNative = targetFn->isNativeCode() &&
                                      !rtIsSelfHostedCode(reinterpret_cast<const void*>(targetFn->code));
                const bool arityOk =
                    isNative ? (total >= targetFn->arity) : (targetFn->arity <= kInlineMaxArgs);
                if (rtEntersWithoutScope(targetFn) && arityOk) {
                    const uint32_t realm = targetFn->realmSlot();
                    if (realm == 0 || realm == rtCurrentRealmSlot()) {
                        const uint32_t callArgc =
                            (!isNative && total < targetFn->arity) ? targetFn->arity : total;
                        const uint64_t* callArgv = argv;
                        uint64_t stackArgs[kInlineMaxArgs];
                        if (bound != 0 || callArgc != argc) {
                            for (uint32_t i = 0; i < bound; ++i) {
                                stackArgs[i] = slots[BoundSlot::FirstBoundArg + i].rawBits();
                            }
                            for (uint32_t i = 0; i < argc; ++i) {
                                stackArgs[bound + i] = argv[i];
                            }
                            for (uint32_t i = total; i < callArgc; ++i) {
                                stackArgs[i] = Value::fromUndefined().rawBits();
                            }
                            callArgv = stackArgs;
                        }
                        if (isNative) {
                            return targetFn->code(targetFn->env_record.rawBits(),
                                                  boundThisVal.rawBits(), callArgc, callArgv);
                        }
                        return rtEnterJs(targetFn->code, targetFn->env_record.rawBits(),
                                         boundThisVal.rawBits(), callArgc, callArgv);
                    }
                }
            }
        }
    }

    // The builtin prologue: arguments into roots before anything can allocate.
    // `thisBits` is DISCARDED after this line, which is 10.4.1.1 step 5:
    // whatever receiver the call arrived with, the target sees [[BoundThis]].
    RootedArgs args(argc, argv);
    Rooted<Value> env{Value(envBits)};
    if (!env.get().isObject() ||
        env.get().asObject<HeapObjectHeader>()->flags != EnvHeader::kFlags) {
        fatal("internal: a bound function whose environment is not its binding cell");
    }
    (void)thisBits;
    Rooted<Value> target{readBoundSlot(env, BoundSlot::Target)};
    Rooted<Value> boundThis{readBoundSlot(env, BoundSlot::BoundThis)};

    const uint32_t bound = env.get().asObject<EnvHeader>()->slotCount() - BoundSlot::kMinBoundSlots;
    // A RootedBlock, not a stack array: the callee may allocate before its
    // prologue copies, and this block was built by the runtime rather than by
    // generated code's rooted frame (rt_roots.h's RootedBlock header says
    // why that combination is the one that needs it).
    RootedBlock block(bound + args.count());
    const HeapValue* boundSlots = env.get().asObject<EnvHeader>()->slotsData();
    for (uint32_t i = 0; i < bound; ++i) {
        block.set(i, boundSlots[BoundSlot::FirstBoundArg + i]);
    }
    for (uint32_t i = 0; i < args.count(); ++i) block.set(bound + i, args[i]);
    return bronze_dynamic_call(target.get().rawBits(), boundThis.get().rawBits(),
                               bound + args.count(), block.data());
}

static thread_local const StringHeader* t_lastBoundTarget = nullptr;
static thread_local StringHeader* t_lastBoundName = nullptr;
static thread_local std::unordered_map<const StringHeader*, StringHeader*>* t_boundNames = nullptr;

// Zero-allocation O(1) lookup of an already-interned `"bound <name>"` header.
StringHeader* boundNameCached(const StringHeader* targetName) noexcept {
    if (targetName == t_lastBoundTarget) return t_lastBoundName;
    if (!t_boundNames) return nullptr;
    const auto it = t_boundNames->find(targetName);
    if (it == t_boundNames->end()) return nullptr;
    t_lastBoundTarget = targetName;
    t_lastBoundName = it->second;
    return it->second;
}

// "bound " + the target's name (20.2.3.2 step 4 via SetFunctionName's prefix),
// as the arena-interned header a FunctionHeader's `name` field must be.
// Memoized on the TARGET's name pointer — itself arena-interned and immortal —
// so `f.bind(x)` in a loop mints one arena string, not one per iteration.
// A bind chain still pays one per level ("bound f", "bound bound f", ...),
// which is as many distinct names as the program can observe.
StringHeader* boundName(const StringHeader* targetName) {
    if (StringHeader* hit = boundNameCached(targetName)) return hit;
    const std::string text = "bound " + rtUtf8Chars(targetName);
    StringHeader* tmp = StringHeader::createFromUTF8(rtHeap(), std::string_view(text));
    StringHeader* interned = StringHeader::internToArena(rtArena(), tmp);
    if (!t_boundNames) t_boundNames = new std::unordered_map<const StringHeader*, StringHeader*>();
    t_boundNames->emplace(targetName, interned);
    t_lastBoundTarget = targetName;
    t_lastBoundName = interned;
    return interned;
}

}  // namespace

// 20.2.3.2. An own property of `Function.prototype` (builtin_function.cpp),
// reached as a member of any function with the target as `this`.
uint64_t rtFunctionBindBuiltin(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> target{Value(thisBits)};
    // Step 1 is IsCallable: a proxy over a function binds too, and its
    // [[Call]] and [[Construct]] are then reached through the trampoline and
    // `bronze_construct`'s unwrapping exactly as a function's would be.
    if (!rtIsCallableValue(target.get())) {
        return rtThrowTypeError(
                   "Function.prototype.bind called on a value that is not a function")
            .rawBits();
    }
    const bool targetIsProxy =
        target.get().asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags;
    Rooted<Value> boundThis{args[0]};

    // [[BoundArguments]] directly in the trailing EnvHeader slots, so bind
    // makes a single allocation without an intermediate JS array.
    const uint32_t boundCount = args.count() > 1 ? args.count() - 1 : 0;
    Rooted<Value> parent{Value::fromUndefined()};
    Rooted<Value> env{Value::fromObject(
        EnvHeader::create(rtHeap(), parent, BoundSlot::kMinBoundSlots + boundCount))};
    // Slot writes allocate nothing, so one derivation of the cell serves
    // everything — each VALUE still read through its own root.
    EnvHeader* cell = env.get().asObject<EnvHeader>();
    HeapValue* slots = cell->slotsData();
    slots[BoundSlot::Target] = target.get();
    slots[BoundSlot::BoundThis] = boundThis.get();
    for (uint32_t i = 0; i < boundCount; ++i) {
        slots[BoundSlot::FirstBoundArg + i] = args[i + 1];
    }

    // The same shape as bronze_create_function: allocate first, then read the
    // environment through its root — the allocation can collect.
    FunctionHeader* fn =
        // NATIVE alone: a bound function exotic object has no `prototype`
        // property (10.4.1 lists only `length` and `name`), and its
        // [[Construct]] is the TARGET's — `bronze_construct` reads it off the
        // target a few lines into its bound-function branch, before it ever
        // asks this header. So both of the ordinary bits would be answers
        // about the wrong function.
        FunctionHeader::create(rtHeap(), boundCallTrampoline, Value::fromUndefined(), 0,
                               BRONZE_ABI_FN_FLAG_NATIVE | BRONZE_ABI_FN_FLAG_NEEDS_ENV);
    fn->env_record = env.get();
    fn->header.flags = HeapKind::Function;
    // Keep realmSlot == 0 (universal native) so generated code can enter
    // boundCallTrampoline directly via kNativeCallBits; boundCallTrampoline
    // enforces targetFn's realm against rtCurrentRealmSlot() before direct call.
    // A function whose own statics or a delete may answer for the header's
    // `name` and `length` is asked as a proxy is.
    const bool asksTarget = !targetIsProxy && [&] {
        const FunctionHeader* t = target.get().asObject<FunctionHeader>();
        return t->name != nullptr && (t->name_deleted || t->length_deleted || t->hasOwnStatics());
    }();
    if (targetIsProxy || asksTarget) {
        Rooted<Value> fnRoot{Value::fromObject(fn)};
        // 10.4.1.3 step 1 and 20.2.3.2 steps 3-6 spelled as the internal
        // methods they are, in their order: [[GetPrototypeOf]], then
        // HasOwnProperty(Target, "length"), Get(Target, "length") if it has
        // one, and Get(Target, "name") — each a trap a handler observes.
        if (targetIsProxy) rtProxyGetPrototypeOf(target.get());
        Rooted<Value> lengthKey{rtMakeString("length")};
        OwnPropertyDetail ignored;
        const bool hasLength = targetIsProxy
                                   ? rtProxyGetOwnProperty(target.get(), lengthKey.get(), ignored)
                                   : target.get().asObject<FunctionHeader>()->ownsHeaderLength() ||
                                         rtOwnPropertyOf(target, lengthKey.get(), ignored);
        uint32_t length = 0;
        double wide = 0;  // a length the header's word can not hold, or 0
        if (hasLength) {
            const Value targetLen(bronze_elem_get(target.get().rawBits(), lengthKey.get().rawBits()));
            // Step 5.b: a Number's ToIntegerOrInfinity, less the bound count,
            // floored at zero; anything else leaves L at zero.
            if (targetLen.isNumber() && targetLen.asNumber() > 0) {
                const double whole = std::floor(targetLen.asNumber());
                const double left = whole - static_cast<double>(boundCount);
                if (left > 4294967295.0) wide = left;
                else if (left > 0) length = static_cast<uint32_t>(left);
            }
        }
        Rooted<Value> nameKey{rtMakeString("name")};
        Rooted<Value> targetName{Value(bronze_elem_get(target.get().rawBits(), nameKey.get().rawBits()))};
        // Step 7: a name that is not a string is the empty string.
        if (!targetName.get().isString()) targetName.set(rtMakeString(""));
        StringHeader* interned =
            StringHeader::internToArena(rtArena(), targetName.get().asString<StringHeader>());
        StringHeader* named = boundName(interned);  // allocates
        FunctionHeader* live = fnRoot.get().asObject<FunctionHeader>();
        live->name = named;
        live->length = length;
        if (wide > 0) {
            Rooted<Value> desc{Value(bronze_create_object())};
            Rooted<Value> valueKey{rtMakeString("value")};
            bronze_elem_set(desc.get().rawBits(), valueKey.get().rawBits(), Value::fromDouble(wide).rawBits(),
                            /*strict=*/false);
            const uint64_t define[3] = {fnRoot.get().rawBits(), lengthKey.get().rawBits(), desc.get().rawBits()};
            rtObjectDefineProperty(0, 0, 3, define);
        }
        return fnRoot.get().rawBits();
    }

    // `name` = "bound " + target name and `length` = max(0, target length −
    // bound count) — 20.2.3.2 steps 2-4 — but only when the target CARRIES the
    // pair. A native builtin records neither (rt_builtins.h's rtNativeFunction
    // says why), and a bound function over one inherits the same diagnosed
    // absence rather than two invented facts.
    const FunctionHeader* targetFn = target.get().asObject<FunctionHeader>();
    if (targetFn->name != nullptr) {
        const uint32_t targetLength = targetFn->length;
        const uint32_t boundLength = targetLength > boundCount ? targetLength - boundCount : 0;
        if (StringHeader* cached = boundNameCached(targetFn->name)) {
            fn->name = cached;
            fn->length = boundLength;
        } else {
            Rooted<Value> fnRoot{Value::fromObject(fn)};
            StringHeader* named = boundName(targetFn->name);  // allocates
            FunctionHeader* live = fnRoot.get().asObject<FunctionHeader>();
            live->name = named;
            live->length = boundLength;
            return fnRoot.get().rawBits();
        }
    }
    return Value::fromObject(fn).rawBits();
}

// The brand and the cell, for `bronze_construct`'s unwrapping. True only for a
// function whose code IS the trampoline; the three outputs are the cell's
// slots, read without allocating so the caller may hold them briefly before
// rooting.
bool rtBoundFunctionState(Value fn, Value& target, Value& boundThis, Value& boundArgs) {
    if (!fn.isObject() || fn.asObject<HeapObjectHeader>()->flags != HeapKind::Function) {
        return false;
    }
    const FunctionHeader* header = fn.asObject<FunctionHeader>();
    if (header->code != boundCallTrampoline) return false;
    const Value env = header->env_record;
    if (!env.isObject() || env.asObject<HeapObjectHeader>()->flags != EnvHeader::kFlags) {
        fatal("internal: a bound function whose environment is not its binding cell");
    }
    const HeapValue* slots = env.asObject<EnvHeader>()->slotsData();
    target = slots[BoundSlot::Target];
    boundThis = slots[BoundSlot::BoundThis];
    boundArgs = env;
    return true;
}

}  // namespace bronze::runtime
