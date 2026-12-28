// The `Reflect` namespace (ECMA-262 28.1).
//
// Its members ARE the essential internal methods, one function per method,
// which is why it is a file of its own rather than a corner of rt_object.cpp:
// every one of them is the same operation an ordinary expression performs
// (`Reflect.get` is `o[k]`, `Reflect.has` is `k in o`), so each body is a
// forward to the funnel that already implements it, and the value of the file
// is that the nine forwards sit together where a tenth can be checked against
// them.
//
// It is also the naming authority for Proxy: a trap is named after the
// Reflect member of the same operation, and a handler that wants default
// behaviour calls the Reflect member. Keeping the list here keeps that
// correspondence in one place.
//
// `Reflect.get` and `Reflect.set` are the two that are more than a forward.
// Each takes a RECEIVER distinct from the target (28.1.6 step 4, 28.1.13 step
// 5), which decides what `this` a getter or setter found on the target runs
// against — and bronze's ABI read and write funnels bind the receiver to the
// object they were handed. So those two dispatch on WHERE an accessor could be
// stored and reach `ObjectHeader::getProp`/`setProp` (which have taken a
// receiver since `super.k` needed one) or the proxy trap directly. The enum
// below names the four cases and says why the fourth cannot observe a
// receiver at all.

#include <cstdint>
#include <iterator>
#include <string>

#include "runtime/bigint.h"
#include "runtime/builtin_object.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/array.h"
#include "runtime/heap.h"
#include "runtime/integrity.h"
#include "runtime/native_base.h"
#include "runtime/object.h"
#include "runtime/proxy.h"
#include "runtime/realm.h"
#include "runtime/env.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/selfhost.h"
#include "runtime/string.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime {


static uint64_t reflectApply(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (argc < 3) {
        return rtThrowTypeError("Reflect.apply requires at least 3 arguments").rawBits();
    }
    Value target(argv[0]);
    Value thisArg(argv[1]);
    Value argsList(argv[2]);
    if (target.isObject() && target.asObject<HeapObjectHeader>()->flags == HeapKind::Function &&
        argsList.isObject() && argsList.asObject<HeapObjectHeader>()->flags == HeapKind::Array &&
        !rtArrayChainHoldsIndex(argsList)) {
        const auto* fnHdr = target.asObject<FunctionHeader>();
        const auto* arr = argsList.asObject<ArrayHeader>();
        const uint32_t count = arr->length;
        const bool isJs =
            !fnHdr->isNativeCode() || rtIsSelfHostedCode(reinterpret_cast<const void*>(fnHdr->code));
        if ((fnHdr->realmSlot() == 0 || fnHdr->realmSlot() == rtCurrentRealmSlot()) &&
            rtEntersWithoutScope(fnHdr) &&
            (isJs ? (fnHdr->arity <= 16) : (fnHdr->arity == 0 || count >= fnHdr->arity))) {
            if (count == 0) {
                uint64_t stackArgs[16];
                uint32_t callArgc = 0;
                if (isJs && fnHdr->arity > 0) {
                    const uint64_t undefBits = Value::fromUndefined().rawBits();
                    for (uint32_t i = 0; i < fnHdr->arity; ++i) stackArgs[i] = undefBits;
                    callArgc = fnHdr->arity;
                }
                return isJs ? rtEnterJs(fnHdr->code, fnHdr->env_record.rawBits(), thisArg.rawBits(),
                                        callArgc, callArgc > 0 ? stackArgs : nullptr)
                            : fnHdr->code(fnHdr->env_record.rawBits(), thisArg.rawBits(), 0,
                                          nullptr);
            }
            if (count <= 16 && arr->elements.isPointer() && arr->head_offset <= arr->capacity &&
                count <= arr->capacity - arr->head_offset) {
                uint64_t stackArgs[16];
                const Value* src = arr->elementsData();
                const uint64_t holeBits = Value::fromHole().rawBits();
                const uint64_t undefBits = Value::fromUndefined().rawBits();
                for (uint32_t i = 0; i < count; ++i) {
                    const uint64_t bits = src[i].rawBits();
                    stackArgs[i] = bits == holeBits ? undefBits : bits;
                }
                uint32_t callArgc = count;
                if (isJs && count < fnHdr->arity) {
                    for (uint32_t i = count; i < fnHdr->arity; ++i) stackArgs[i] = undefBits;
                    callArgc = fnHdr->arity;
                }
                return isJs ? rtEnterJs(fnHdr->code, fnHdr->env_record.rawBits(), thisArg.rawBits(),
                                        callArgc, stackArgs)
                            : fnHdr->code(fnHdr->env_record.rawBits(), thisArg.rawBits(), count,
                                          stackArgs);
            }
        }
    }
    // 28.1.1 step 1 is IsCallable, which a proxy over a function satisfies
    // (10.5.14): the call below then reaches its `apply` trap.
    if (!rtIsCallableValue(target)) {
        return rtThrowTypeError("Reflect.apply: target must be a function").rawBits();
    }
    if (!argsList.isObject()) {
        // 28.1.1 step 2's CreateListFromArrayLike (7.3.19) step 1: a primitive
        // argument list is a TypeError, and `null` is not the "no arguments"
        // spelling here that it is for `Function.prototype.apply` — 20.2.3.1
        // has an extra step for it that 28.1.1 does not.
        return rtThrowTypeError("Reflect.apply: arguments must be an object").rawBits();
    }
    // 7.3.19 over ANY object with a `length`, the same walk
    // `Function.prototype.apply` takes. Both reads can run a getter, so the
    // list is held through a root and the argument block is rooted with it.
    Rooted<Value> targetRoot{target};
    Rooted<Value> thisRoot{thisArg};
    Rooted<Value> listRoot{argsList};
    const uint32_t count = rtArrayLikeLength(listRoot);
    if (!rtCheckAppliedArgumentCount(count, "Reflect.apply")) {
        return Value::fromUndefined().rawBits();
    }
    RootedBlock block(count);
    for (uint32_t i = 0; i < count; ++i) {
        block.set(i, rtArrayLikeElement(listRoot, i));
    }
    return bronze_dynamic_call(targetRoot.get().rawBits(), thisRoot.get().rawBits(), count,
                               block.data());
}

// Where a receiver DISTINCT from the target can be observed, and where it
// cannot.
//
// It is observable exactly where an accessor can be stored, because binding
// `this` is the only thing a receiver does. That is a PLAIN object's shape, a
// FUNCTION's statics object (which is a plain object, and is what
// `Object.defineProperty` on a function writes into), and a PROXY — whose trap
// is handed the receiver as an argument and may do anything with it.
//
// Every other kind stores no accessor: an array's, a Map's and a typed array's
// members are answered from C tables beside the value (rt_prop.cpp), and
// `Object.defineProperty` refuses all of them by name, so there is no route by
// which one could hold a getter for a receiver to matter to. For those the
// receiver is not ignored — it is unobservable, and the forward is exact.
enum class ReceiverRoute {
    Plain,     // the receiver reaches ObjectHeader::getProp / setProp
    Function,  // ... after stepping onto the statics object
    Proxy,     // ... as the trap's own argument
    Unobservable,
};

static ReceiverRoute receiverRoute(Value target) {
    if (!target.isObject()) return ReceiverRoute::Unobservable;
    const uint16_t kind = target.asObject<HeapObjectHeader>()->flags;
    // The byte-store family carries a shape and holds its accessors on an
    // ordinary chain, so it takes the plain route — for a NAME. A typed
    // array's numeric keys never reach its shape (10.4.5.4 answers them from
    // the elements), and `typedArrayNumericKey` below diverts those first.
    if (HeapKind::shapeNamesPrototype(kind)) return ReceiverRoute::Plain;
    switch (kind) {
        case HeapKind::Function: return ReceiverRoute::Function;
        case HeapKind::Proxy: return ReceiverRoute::Proxy;
        default: return ReceiverRoute::Unobservable;
    }
}

// Is `key` (already a property key) one a typed array `target` answers from
// its elements rather than its shape: a number, or a canonical numeric string
// (10.4.5.4 step 1.b). False for any other target.
static bool typedArrayNumericKey(Value target, Value key) {
    if (!target.isObject() ||
        target.asObject<HeapObjectHeader>()->flags != TypedArrayHeader::kFlags) {
        return false;
    }
    if (key.isNumber()) return true;
    return key.isString() && rtIsCanonicalNumericString(rtUtf8Chars(key.asString<StringHeader>()));
}

// 10.1.9.2 OrdinarySetWithOwnDescriptor, reduced to the one question bronze's
// write funnel cannot answer for itself: WHERE does a write with a distinct
// receiver land?
//
// Step 3 sends an accessor write to the setter the target's chain holds, with
// the receiver as `this` — which the funnel has done since `super.k = v` needed
// it. Step 2 sends a DATA write somewhere else entirely: to the RECEIVER, as a
// new own property. `Reflect.set(o, 'a', 9, other)` leaves `o.a` at 1 and gives
// `other` an `a` of 9, and the funnel would have written `o.a`. So the
// destination is decided here and then dispatched to.
//
// The walk is the chain walk of step 1, and it stops at a kind whose prototype
// cannot be asked for; that is not a shortcut — a kind with no shape holds no
// accessor either (the enum above says why), so the answer past that point is
// step 1.d's, which is this one.
enum class SetDestination {
    Accessor,           // the target's chain has a setter; the funnel runs it
    DataOntoReceiver,   // step 2: a new own property of the receiver
    Refused,            // a non-writable data property
};

static SetDestination setDestination(Rooted<Value>& target, Rooted<Value>& key) {
    Rooted<Value> holder{target.get()};
    for (uint32_t depth = 0; depth < 64; ++depth) {
        OwnPropertyDetail found;
        const bool own = rtOwnPropertyOf(holder, key.get(), found);
        if (own) {
            if (found.accessor) return SetDestination::Accessor;
            // A hardened holder is shadowed rather than refusing (lockdown.h,
            // the override mistake); when the receiver IS the holder, its own
            // non-writable property refuses in receiverRefusalForData.
            return found.writable || rtShadowsReadOnly(holder.get(), key.get())
                       ? SetDestination::DataOntoReceiver
                       : SetDestination::Refused;
        }
        if (receiverRoute(holder.get()) == ReceiverRoute::Unobservable) break;
        const uint64_t call[1] = {holder.get().rawBits()};
        Value proto = Value(objectGetPrototypeOf(0, 0, 1, call));
        if (!proto.isObject()) break;  // step 1.d: the absent-everywhere case
        holder.set(proto);
    }
    return SetDestination::DataOntoReceiver;
}

// Step 2's own last tests, asked of the RECEIVER: an own accessor or an own
// non-writable data property there refuses the write rather than taking it,
// and an ABSENT one makes the write a CreateDataProperty (step 2.c.ii) — which
// is [[DefineOwnProperty]], and 10.1.6.3 step 2.b answers false for a receiver
// that is not extensible. Missing that last test is what let
// `Reflect.set(Object.freeze(o), 'new', 1)` answer true about a store that
// never happened.
//
// The reason, not a bare bool: `super.k = v` spends the same answer as a
// TypeError and has to name which of the three refusals it was.
static SetRefusal receiverRefusalForData(Rooted<Value>& receiver, Rooted<Value>& key,
                                         bool& existed) {
    existed = false;
    if (!receiver.get().isObject()) return SetRefusal::NotExtensible;  // step 2.b
    OwnPropertyDetail existing;
    if (!rtOwnPropertyOf(receiver, key.get(), existing)) {
        // A proxy receiver's extensibility is its [[DefineOwnProperty]]'s
        // business (step 2.c.ii reaches the trap, and 10.5.6 checks the
        // target), so it is not asked here.
        if (receiver.get().asObject<HeapObjectHeader>()->flags == HeapKind::Proxy) {
            return SetRefusal::None;
        }
        return rtIsExtensible(receiver.get()) ? SetRefusal::None : SetRefusal::NotExtensible;
    }
    existed = true;
    if (existing.accessor) return SetRefusal::NoSetter;
    return existing.writable ? SetRefusal::None : SetRefusal::NotWritable;
}

// Step 2.c's [[DefineOwnProperty]] on a PROXY receiver: `{ [[Value]]: V }`
// over an existing property (2.c.i), or the full data descriptor
// CreateDataProperty spells (2.c.ii) — each through the `defineProperty` trap,
// which is the one way a proxy can be written as a receiver.
static SetRefusal defineOntoProxyReceiver(Rooted<Value>& receiver, Rooted<Value>& key,
                                          Rooted<Value>& val, bool existed) {
    Rooted<Value> desc{Value(bronze_create_object())};
    Rooted<Value> valueKey{rtMakeString("value")};
    bronze_elem_set(desc.get().rawBits(), valueKey.get().rawBits(), val.get().rawBits(),
                    /*strict=*/false);
    if (!existed) {
        Rooted<Value> yes{Value::fromBool(true)};
        for (const char* field : {"writable", "enumerable", "configurable"}) {
            Rooted<Value> fieldKey{rtMakeString(field)};
            bronze_elem_set(desc.get().rawBits(), fieldKey.get().rawBits(), yes.get().rawBits(),
                            /*strict=*/false);
        }
    }
    const bool ok = rtProxyDefineOwnProperty(receiver.get(), key.get(), desc.get(),
                                             /*throwOnRefusal=*/false);
    return ok ? SetRefusal::None : SetRefusal::NotWritable;
}

// 10.1.9.2 step 2: the chain has decided the write is a DATA write, and it
// lands on the RECEIVER as its own property (or refuses there).
SetRefusal rtSetDataOnReceiver(Rooted<Value>& receiver, Rooted<Value>& key, Rooted<Value>& val) {
    bool existed = false;
    const SetRefusal why = receiverRefusalForData(receiver, key, existed);
    if (why != SetRefusal::None) return why;
    if (receiver.get().asObject<HeapObjectHeader>()->flags == HeapKind::Proxy) {
        return defineOntoProxyReceiver(receiver, key, val, existed);
    }
    // Step 2.c: the write lands on the RECEIVER, as its own property. Writing
    // it onto the holder instead is what made `super.k = v` store into the
    // base prototype, where the next instance of the class read back the
    // previous one's value.
    //
    // Step 2.c.ii is CreateDataProperty — a [[DefineOwnProperty]] on the
    // receiver, NOT a [[Set]] — so a plain receiver takes the define-own
    // write. A [[Set]] would walk the receiver's chain again, and when that
    // chain holds the proxy whose forward brought the write here, the walk
    // arrives back here forever.
    if (rtObjectIsPlain(receiver.get())) {
        // The key has been through ToPropertyKey by every caller; what is
        // left is the ToString of a primitive that is not yet a string (an
        // index), which `setProp` wants as one.
        Rooted<Value> keyAsKey{key.get().isSymbol() ? key.get() : rtElemKeyAsString(key.get())};
        SetRefusal refusal = SetRefusal::None;
        receiver.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), keyAsKey, val, /*ic=*/nullptr,
                                                         /*enumerable=*/true, /*defineOwn=*/true,
                                                         /*receiver=*/nullptr, &refusal, /*writable=*/true,
                                                         /*configurable=*/true);
        return refusal;
    }
    // An ARRAY receiver's index is defined as its own element, not written
    // with [[Set]]: the chain has already been asked (this is where an
    // array's own chain walk, rtArrayInheritedSet, lands through a proxy's
    // forward), and asking it again would arrive back here.
    uint32_t index = 0;
    if (receiver.get().asObject<HeapObjectHeader>()->flags == HeapKind::Array) {
        if (rtValueToElementIndex(key.get(), index)) return rtArrayOwnIndexWrite(receiver, index, val);
        // A named key the same way: its own property, the chain
        // (rtInheritedNamedSet) not asked again.
        Rooted<Value> keyAsKey{key.get().isSymbol() ? key.get() : rtElemKeyAsString(key.get())};
        if (!keyAsKey.get().isSymbol() && rtUtf8Chars(keyAsKey.get().asString<StringHeader>()) == "length") {
            return rtArraySetLength(receiver, val.get());
        }
        return rtArrayNamedSet(receiver, keyAsKey, val, /*askChain=*/false);
    }
    bronze_elem_set(receiver.get().rawBits(), key.get().rawBits(), val.get().rawBits(), /*strict=*/false);
    return SetRefusal::None;
}

// 10.1.9.2 OrdinarySetWithOwnDescriptor where the RECEIVER is not the object
// the chain walk starts at. Two spellings need exactly this and must not hold
// two opinions about where the write lands: `Reflect.set(target, k, v,
// receiver)`, which reports the boolean, and `super.k = v`, whose receiver is
// `this` and whose refusal is 13.15.2's TypeError.
//
// The refusal is RETURNED rather than raised, so each caller spends it its own
// way. A throw on the way — a trap, a getter, a `toString` — propagates.
//
// `target` must not be a proxy: 10.5.9 makes a proxy's [[Set]] the trap rather
// than this algorithm, so the two callers answer that case before arriving.
SetRefusal rtOrdinarySetWithReceiver(Rooted<Value>& target, Rooted<Value>& key,
                                     Rooted<Value>& val, Rooted<Value>& receiver) {
    switch (setDestination(target, key)) {
        case SetDestination::Refused:
            // A non-writable data property on the chain (step 2.a).
            return SetRefusal::NotWritable;
        case SetDestination::DataOntoReceiver:
            return rtSetDataOnReceiver(receiver, key, val);
        case SetDestination::Accessor:
            break;
    }

    // The setter, run by the funnel with the receiver bound as `this`. A
    // FUNCTION target keeps its writable properties in its own shape, so the
    // ordinary write over it (its statics chain) is what puts the receiver in
    // front of `setProp`.
    SetRefusal refusal = SetRefusal::None;
    target.get().asObject<ObjectHeader>()->setProp(
        rtHeap(), rtArena(), key, val, /*ic=*/nullptr, /*enumerable=*/true,
        /*defineOwn=*/false, receiver.slot_ptr(), &refusal);
    return refusal;
}

// 28.1.6 Reflect.get(target, propertyKey, receiver).
static uint64_t reflectGet(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (argc < 2) return BRONZE_ABI_UNDEFINED_BITS;
    // Step 1. A primitive target has no [[Get]] to call, and answering
    // `undefined` for one would make `Reflect.get(null, 'x')` quieter than
    // `null.x`.
    if (!Value(argv[0]).isObject()) {
        return rtThrowTypeError("Reflect.get called on a value that is not an object").rawBits();
    }
    // Step 3: the receiver defaults to the target, which is the case every
    // ordinary property read is.
    if (argc <= 2 || argv[2] == argv[0]) return bronze_elem_get(argv[0], argv[1]);

    Rooted<Value> target{Value(argv[0])};
    Rooted<Value> key{Value(argv[1])};
    Rooted<Value> receiver{Value(argv[2])};
    // An element read has no accessor for a receiver to matter to.
    if (typedArrayNumericKey(target.get(), key.get())) {
        return bronze_elem_get(target.get().rawBits(), key.get().rawBits());
    }
    // An exotic target other than a function (below): its own [[Get]] with
    // the receiver, which an array's accessor element and a String wrapper's
    // indices need (rt_exotic_link.cpp).
    if (rtAnswersOffShape(target.get()) && target.get().asObject<HeapObjectHeader>()->flags != HeapKind::Function) {
        key.set(rtToPropertyKey(key));
        return rtLinkGet(target, key, receiver).rawBits();
    }
    switch (receiverRoute(target.get())) {
        case ReceiverRoute::Proxy:
            return rtProxyGet(target.get(), key.get(), receiver.get()).rawBits();
        case ReceiverRoute::Function: {
            // A function's own `name`, `length` and `prototype` are data
            // properties in the header, so only its statics (own, or up the
            // statics chain) can hold an accessor — and reading them off the
            // holder is what makes the receiver arrive at `getProp`. A key no
            // static holds is the target's own answer.
            key.set(rtToPropertyKey(key));
            Value found;
            if (rtFunctionStaticsGet(target, key, receiver, found)) return found.rawBits();
            return bronze_elem_get(target.get().rawBits(), key.get().rawBits());
        }
        case ReceiverRoute::Plain:
            // No inline cache, for `bronze_super_get`'s reason: an entry
            // describes ONE shape and this read has two objects.
            key.set(rtToPropertyKey(key));
            return target.get()
                .asObject<ObjectHeader>()
                ->getProp(rtHeap(), key, /*ic=*/nullptr, receiver.slot_ptr())
                .rawBits();
        case ReceiverRoute::Unobservable:
            return bronze_elem_get(target.get().rawBits(), key.get().rawBits());
    }
    return BRONZE_ABI_UNDEFINED_BITS;
}

Value rtGetWithReceiver(Rooted<Value>& target, Rooted<Value>& key, Rooted<Value>& receiver) {
    const uint64_t argv[3] = {target.get().rawBits(), key.get().rawBits(),
                              receiver.get().rawBits()};
    return Value(reflectGet(0, 0, 3, argv));
}

// 28.1.13 Reflect.set(target, propertyKey, V, receiver).
static uint64_t reflectSet(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (argc < 3) return Value::fromBool(false).rawBits();
    if (!Value(argv[0]).isObject()) {
        return rtThrowTypeError("Reflect.set called on a value that is not an object").rawBits();
    }
    Rooted<Value> target{Value(argv[0])};
    Rooted<Value> key{Value(argv[1])};
    Rooted<Value> val{Value(argv[2])};
    // Step 3: an absent receiver IS the target, so the two spellings are one
    // operation and take one route. There used to be a short-circuit here that
    // forwarded the three-argument form to `bronze_elem_set` with `strict`
    // false — and a sloppy Set DISCARDS a refusal rather than reporting it, so
    // the boolean 28.1.13 answers was computed from an exception that a sloppy
    // write never raises. `Reflect.set(Object.freeze(o), 'a', 9)` answered true
    // about a store that did not happen, which is the one answer a predicate
    // whose whole job is to report the refusal must never give.
    Rooted<Value> receiver{argc > 3 ? Value(argv[3]) : Value(argv[0])};
    key.set(rtToPropertyKey(key));

    // 10.4.5.5 step 1.b: a typed array's numeric key is an element store when
    // the receiver IS the view (1.b.i), a successful no-op when the index is
    // invalid (1.b.ii), and only otherwise the ordinary algorithm below.
    if (typedArrayNumericKey(target.get(), key.get())) {
        if (receiver.get().rawBits() == target.get().rawBits()) {
            bronze_elem_set(target.get().rawBits(), key.get().rawBits(), val.get().rawBits(),
                            /*strict=*/false);
            return Value::fromBool(true).rawBits();
        }
        uint32_t idx = 0;
        const bool valid = rtValueToElementIndex(key.get(), idx) &&
                           idx < target.get().asObject<TypedArrayHeader>()->length;
        if (!valid) return Value::fromBool(true).rawBits();
    }

    if (receiverRoute(target.get()) == ReceiverRoute::Proxy) {
        // 10.5.9 hands the receiver to the trap and stops there: a proxy's
        // [[Set]] is the trap, not OrdinarySet, so none of the chain walk below
        // applies to one.
        const bool ok =
            rtProxySet(target.get(), key.get(), val.get(), /*strict=*/false, receiver.get());
        return Value::fromBool(ok).rawBits();
    }

    // An array's own [[Set]] of an index it does not own asks its chain, which
    // the walk below (stopping at a kind with no shape) cannot.
    uint32_t index = 0;
    if (receiver.get().rawBits() == target.get().rawBits() && target.get().isObject() &&
        target.get().asObject<HeapObjectHeader>()->flags == HeapKind::Array &&
        rtValueToElementIndex(key.get(), index)) {
        if (!target.get().asObject<ArrayHeader>()->hasElem(index) && rtArrayChainHoldsIndex(target.get())) {
            bool ok = true;
            if (rtArrayInheritedSet(target, index, val, /*strict=*/false, ok)) return Value::fromBool(ok).rawBits();
        }
        return Value::fromBool(rtArrayOwnIndexWrite(target, index, val) == SetRefusal::None).rawBits();
    }

    // 28.1.13 answers the BOOLEAN [[Set]] returned, which is exactly the
    // absence of a refusal; a throw on the way (a getter, a `toString`)
    // propagates.
    const SetRefusal refusal = rtOrdinarySetWithReceiver(target, key, val, receiver);
    return Value::fromBool(refusal == SetRefusal::None).rawBits();
}

static uint64_t reflectHas(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (argc < 2) return Value::fromBool(false).rawBits();
    return Value::fromBool(bronze_has_property(argv[1], argv[0])).rawBits();
}

// 28.1.11 Reflect.ownKeys(target): [[OwnPropertyKeys]] itself, which is
// 6.1.7.1's WHOLE list — integer-like keys, then the remaining strings, then
// the SYMBOLS. It is the one member of the namespace that spans both halves of
// the `Object` pair: `getOwnPropertyNames` is the string half and
// `getOwnPropertySymbols` the symbol half, and reporting only the first made a
// symbol-keyed property invisible to the very operation a Proxy `ownKeys` trap
// is written against.
static uint64_t reflectOwnKeys(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (argc == 0) return rtThrowTypeError("Reflect.ownKeys called on non-object").rawBits();
    if (!Value(argv[0]).isObject()) {
        // 28.1.11 step 1 is "if target is not an Object, throw" and NOT
        // ToObject, so a primitive is refused here where `getOwnPropertyNames`
        // would have boxed it and answered.
        return rtThrowTypeError("Reflect.ownKeys called on a value that is not an object")
            .rawBits();
    }
    // A PROXY's [[OwnPropertyKeys]] is the `ownKeys` trap, whose list is
    // already both halves in the order the trap chose — 10.5.11 applies no
    // filter of its own. Splitting it into a names call and a symbols call
    // would run the trap twice and reorder what it returned.
    if (Value(argv[0]).asObject<HeapObjectHeader>()->flags == HeapKind::Proxy) {
        Rooted<Value> proxy{Value(argv[0])};
        return rtProxyOwnKeys(proxy.get()).rawBits();
    }
    const uint64_t call[1] = {argv[0]};
    Rooted<Value> names{Value(rtObjectGetOwnPropertyNames(0, 0, 1, call))};
    // Re-read the target through a root: the names walk above allocates.
    Rooted<Value> target{Value(argv[0])};
    const uint64_t symCall[1] = {target.get().rawBits()};
    Rooted<Value> symbols{Value(rtObjectGetOwnPropertySymbols(0, 0, 1, symCall))};

    const uint32_t nameCount = names.get().asObject<ArrayHeader>()->length;
    const uint32_t symCount = symbols.get().asObject<ArrayHeader>()->length;
    Rooted<Value> out{Value(bronze_create_array(0))};
    uint32_t at = 0;
    for (uint32_t i = 0; i < nameCount; ++i) {
        Rooted<Value> key{names.get().asObject<ArrayHeader>()->getElem(i)};
        out.get().asObject<ArrayHeader>()->setElem(rtHeap(), at++, key);
    }
    for (uint32_t i = 0; i < symCount; ++i) {
        Rooted<Value> key{symbols.get().asObject<ArrayHeader>()->getElem(i)};
        out.get().asObject<ArrayHeader>()->setElem(rtHeap(), at++, key);
    }
    return out.get().rawBits();
}

Value rtReflectOwnKeys(Rooted<Value>& target) {
    const uint64_t bits = target.get().rawBits();
    return Value(reflectOwnKeys(0, 0, 1, &bits));
}

static uint64_t reflectGetPrototypeOf(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return objectGetPrototypeOf(0, 0, argc, argv);
}

// 28.1.13 Reflect.setPrototypeOf: the BOOLEAN [[SetPrototypeOf]] answers,
// where `Object.setPrototypeOf` answers the object and turns a false into a
// TypeError. Step 1 refuses a primitive target outright — ToObject is the
// other member's step 2, not this one's.
static uint64_t reflectSetPrototypeOf(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (!args[0].isObject()) {
        return rtThrowTypeError("Reflect.setPrototypeOf called on a value that is not an object")
            .rawBits();
    }
    if (!args[1].isObject() && !args[1].isNull()) {
        return rtThrowTypeError("Object prototype may only be an Object or null").rawBits();
    }
    Rooted<Value> self{args[0]};
    Rooted<Value> proto{args[1]};
    const bool ok = rtObjectSetPrototypeOfOrdinary(self, proto);
    return Value::fromBool(ok).rawBits();
}

// 28.1.4 Reflect.deleteProperty: [[Delete]]'s boolean, which is `delete` in
// sloppy code — a refusal is false and never a throw.
static uint64_t reflectDeleteProperty(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (!args[0].isObject()) {
        return rtThrowTypeError("Reflect.deleteProperty called on a value that is not an object")
            .rawBits();
    }
    const bool deleted =
        bronze_elem_delete(args[0].rawBits(), args[1].rawBits(), /*strict=*/false);
    return Value::fromBool(deleted).rawBits();
}

// 28.1.9 and 28.1.12: [[IsExtensible]] and [[PreventExtensions]] as the
// booleans they answer. The `Object` pair boxes a primitive (20.1.2.16 step 1)
// and turns a false [[PreventExtensions]] into a TypeError; here both are the
// internal method's own answer over an object the caller must supply.
static uint64_t reflectIsExtensible(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (!args[0].isObject()) {
        return rtThrowTypeError("Reflect.isExtensible called on a value that is not an object")
            .rawBits();
    }
    Rooted<Value> self{args[0]};
    const bool extensible = rtIsExtensibleOf(self);
    return Value::fromBool(extensible).rawBits();
}

static uint64_t reflectPreventExtensions(uint64_t, uint64_t, uint32_t argc,
                                         const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (!args[0].isObject()) {
        return rtThrowTypeError(
                   "Reflect.preventExtensions called on a value that is not an object")
            .rawBits();
    }
    Rooted<Value> self{args[0]};
    if (self.get().asObject<HeapObjectHeader>()->flags == HeapKind::Proxy) {
        const bool ok = rtProxyPreventExtensions(self.get());
        return Value::fromBool(ok).rawBits();
    }
    // Every other kind the member handles answers true or raises — 10.1.4.1
    // has no false — so the member's own answer is the boolean.
    const uint64_t call[1] = {self.get().rawBits()};
    rtObjectPreventExtensions(0, 0, 1, call);
    return Value::fromBool(true).rawBits();
}

static bool isConstructor(Value v) { return rtIsConstructorValue(v); }

static uint64_t reflectConstruct(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (argc < 2) {
        return rtThrowTypeError("Reflect.construct requires at least 2 arguments").rawBits();
    }
    Value target(argv[0]);
    Value argsList(argv[1]);
    Value newTarget = (argc > 2 && !Value(argv[2]).isUndefined()) ? Value(argv[2]) : target;

    if (!isConstructor(target)) {
        return rtThrowTypeError("Reflect.construct: target must be a constructor").rawBits();
    }
    if (!isConstructor(newTarget)) {
        return rtThrowTypeError("Reflect.construct: newTarget must be a constructor").rawBits();
    }
    if (!argsList.isObject()) {
        return rtThrowTypeError("Reflect.construct: arguments must be an object").rawBits();
    }

    Rooted<Value> targetRoot{target};
    Rooted<Value> newTargetRoot{newTarget};
    Rooted<Value> listRoot{argsList};
    const uint32_t count = rtArrayLikeLength(listRoot);
    if (!rtCheckAppliedArgumentCount(count, "Reflect.construct")) {
        return Value::fromUndefined().rawBits();
    }
    RootedBlock block(count);
    for (uint32_t i = 0; i < count; ++i) {
        block.set(i, rtArrayLikeElement(listRoot, i));
    }
    return rtConstructWithNewTarget(targetRoot, count, block.data(), newTargetRoot);
}

// 7.3.15 Construct(F, argumentsList, newTarget), for a `newTarget` that may
// differ from `F`. Shared by `Reflect.construct` and by a Proxy's forwarded
// [[Construct]] (10.5.13 step 5), which constructs its target with the
// PROXY — or whatever `Reflect.construct` / `super()` handed the proxy — as
// newTarget. `argv` is the caller's rooted block: the ordinary path below
// allocates the instance before it reads the arguments.
uint64_t rtConstructWithNewTarget(Rooted<Value>& targetRoot, uint32_t count, const uint64_t* argv,
                                  Rooted<Value>& newTargetRoot) {
    NewTargetScope targetScope(newTargetRoot.get());
    if (newTargetRoot.get().rawBits() == targetRoot.get().rawBits()) {
        return bronze_construct(targetRoot.get().rawBits(), count, argv);
    }

    // 10.4.1.2: a bound function constructs its target, its own arguments first.
    if (Value target, boundThis, boundArgs;
        rtBoundFunctionState(targetRoot.get(), target, boundThis, boundArgs)) {
        Rooted<Value> inner{target};
        Rooted<Value> cell{boundArgs};
        const uint32_t bound = cell.get().asObject<EnvHeader>()->slotCount() - 2;
        RootedBlock block(bound + count);
        const HeapValue* const slots = cell.get().asObject<EnvHeader>()->slotsData();
        for (uint32_t i = 0; i < bound; ++i) block.set(i, slots[2 + i]);
        for (uint32_t i = 0; i < count; ++i) block.set(bound + i, Value(argv[i]));
        return rtConstructWithNewTarget(inner, bound + count, block.data(), newTargetRoot);
    }

    // Proxy target with different newTarget
    if (targetRoot.get().isObject() &&
        targetRoot.get().asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
        return rtProxyConstruct(targetRoot.get(), count, argv, newTargetRoot.get());
    }
    Value* args = const_cast<Value*>(reinterpret_cast<const Value*>(argv));

    // Native exotic constructor target with different newTarget
    if (const uint8_t nativeBase = rtNativeBaseOf(targetRoot.get());
        nativeBase != NativeBase::None) {
        Rooted<Value> self{rtAllocateNativeBaseInstance(nativeBase, targetRoot, newTargetRoot)};
        NativeReceiverScope receiverScope(self.get());
        FunctionHeader* live = targetRoot.get().asObject<FunctionHeader>();
        Value result = live->call(self.get(), count, args);
        return result.isObject() ? result.rawBits() : self.get().rawBits();
    }

    // Ordinary constructor with different newTarget
    // The key is made before newTarget's bits are read: making it allocates,
    // and an argument list may be evaluated left to right (clang does), so
    // bits read first can be stale once a collection has moved newTarget.
    Rooted<Value> key{rtMakeString("prototype")};
    Rooted<Value> proto{Value(bronze_elem_get(newTargetRoot.get().rawBits(), key.get().rawBits()))};
    // Step 4 of 10.1.14: the target's own intrinsic prototype, for a builtin.
    const bool native = targetRoot.get().asObject<FunctionHeader>()->isNativeCode();
    if (!proto.get().isObject() && native) {
        proto.set(targetRoot.get().asObject<FunctionHeader>()->prototype);
    }
    if (!proto.get().isObject()) {
        proto.set(rtObjectPrototype());
    }
    Rooted<Value> self{Value::fromObject(ObjectHeader::create(rtHeap(), rtArena(), rtRootShapeForPrototype(proto.get())))};
    self.get().asObject<HeapObjectHeader>()->flags = BRONZE_ABI_OBJ_FLAGS_PLAIN;
    Value result = Value::fromUndefined();
    if (!native || !rtConstructValueBuiltin(targetRoot.get(), count, argv, result)) {
        result = targetRoot.get().asObject<FunctionHeader>()->call(self.get(), count, args);
    }
    if (!result.isObject()) return self.get().rawBits();
    if (!native) return result.rawBits();
    Rooted<Value> made{result};
    rtAdoptReceiverPrototype(targetRoot, self, made);
    return made.get().rawBits();
}

static uint64_t reflectGetOwnPropertyDescriptor(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return rtObjectGetOwnPropertyDescriptor(0, 0, argc, argv);
}

// 28.1.3 Reflect.defineProperty: the BOOLEAN [[DefineOwnProperty]] answers,
// where `Object.defineProperty` answers the target and turns a refusal into a
// TypeError. The distinction is the whole reason the member exists — a program
// that wants to know whether the define landed cannot ask a member that throws
// — so a refused define must come back as `false` and not as an exception.
// What still throws is what 28.1.3 throws before the define is attempted: a
// target that is not an object (step 1) and a descriptor ToPropertyDescriptor
// rejects (step 3).
static uint64_t reflectDefineProperty(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    const bool defined = rtObjectDefineOwnProperty(argc, argv, /*throwOnRefusal=*/false);
    return Value::fromBool(defined).rawBits();
}

static thread_local Value g_reflectNamespace = Value::fromUndefined();

Value rtReflectNamespace() {
    if (g_reflectNamespace.isUndefined()) {
        // 28.1 gives `Reflect` the ordinary [[Prototype]], %Object.prototype%.
        // `null` here said the opposite, and a chain walk over the global
        // object's members read it as an object deliberately cut off from
        // `Object.prototype` — which the namespace is not.
        Rooted<Value> ns{Value::fromObject(
            ObjectHeader::create(rtHeap(), rtArena(), rtRootShapeForPrototype(rtObjectPrototype())))};
        ns.get().asObject<HeapObjectHeader>()->flags = BRONZE_ABI_OBJ_FLAGS_PLAIN;
        g_reflectNamespace = ns.get();
        rtHeap().add_permanent_root(&g_reflectNamespace);

        const NativeMethod methods[] = {
            {"apply", reflectApply, 3, 3},
            {"construct", reflectConstruct, 2, 2},
            {"get", reflectGet, 2, 2},
            {"set", reflectSet, 3, 3},
            {"has", reflectHas, 2, 2},
            {"deleteProperty", reflectDeleteProperty, 2, 2},
            {"ownKeys", reflectOwnKeys, 1, 1},
            {"getPrototypeOf", reflectGetPrototypeOf, 1, 1},
            {"setPrototypeOf", reflectSetPrototypeOf, 2, 2},
            {"isExtensible", reflectIsExtensible, 1, 1},
            {"preventExtensions", reflectPreventExtensions, 1, 1},
            {"getOwnPropertyDescriptor", reflectGetOwnPropertyDescriptor, 2, 2},
            {"defineProperty", reflectDefineProperty, 3, 3},
        };
        rtDefineMethods(ns, methods, std::size(methods));
        // 28.1.14: `Reflect[@@toStringTag]` is "Reflect", an own property —
        // the same arrangement `Math`, `JSON` and `Atomics` have, and what
        // makes `Object.prototype.toString.call(Reflect)` read
        // "[object Reflect]" instead of "[object Object]".
        rtDefineToStringTag(ns, "Reflect");
    }
    return g_reflectNamespace;
}
}  // namespace bronze::runtime
