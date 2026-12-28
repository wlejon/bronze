// The Proxy exotic object's internal methods (ECMA-262 10.5), plus the
// constructor and 28.2.2.1's revocable pair. An array's methods read through a
// proxy are Array.prototype's own, which take any receiver and so go through
// the traps element by element (builtin_array_mutators.cpp).
//
// Two rules run through everything here.
//
// A TRAP IS FOUND WITH GetMethod, never with a shape read: 10.5's internal
// methods all begin `GetMethod(handler, "trap")`, which is an ordinary [[Get]]
// through the handler's whole chain followed by a callable check. That is what
// makes any object a legal handler, an inherited trap findable, and a handler
// with no trap for an operation a forwarder rather than a refusal.
//
// EVERY OPERATION IS A GC POINT AND A THROW POINT. A trap is user code: it can
// allocate, it can collect, and it can throw. So every value a step still needs
// afterwards is rooted before the call, and a throw unwinds out of the step
// before any later step uses a result.

#include <cstring>
#include <new>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/bigint.h"
#include "runtime/builtin_object.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/proxy.h"
#include "runtime/realm.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/selfhost.h"
#include "runtime/string.h"

namespace bronze {

ProxyHeader* ProxyHeader::create(Heap& heap, Rooted<Value>& target, Rooted<Value>& handler) {
    Shape* sentinel = runtime::rtProxyShape();
    HeapObjectHeader* raw =
        heap.allocate(sizeof(ProxyHeader) - sizeof(HeapObjectHeader), Tag::Object);
    auto* proxy = reinterpret_cast<ProxyHeader*>(raw);
    proxy->header.flags = kFlags;
    proxy->shape = sentinel;
    proxy->overflow = Value::fromUndefined();
    proxy->target = target.get();
    proxy->handler = handler.get();
    // 10.5.14 ProxyCreate: [[Call]] is installed on the proxy if and only if
    // the target is callable AT CREATION. Recorded rather than re-derived,
    // because the target is gone after revocation and `typeof` still has to
    // answer.
    bool callable = false;
    bool constructible = false;
    if (target.get().isObject()) {
        const uint16_t kind = target.get().asObject<HeapObjectHeader>()->flags;
        if (kind == HeapKind::Function) {
            callable = true;
            // 10.5.14 step 7: [[Construct]] only if the target has one.
            constructible = runtime::rtIsConstructorValue(target.get());
        } else if (kind == kFlags) {
            // A proxy over a proxy inherits both answers, as the inner
            // proxy's own creation decided them.
            const auto* inner = target.get().asObject<ProxyHeader>();
            callable = inner->callable.asBool();
            constructible = inner->constructible.asBool();
        }
    }
    proxy->callable = Value::fromBool(callable);
    proxy->constructible = Value::fromBool(constructible);
    return proxy;
}

namespace runtime {

namespace {

StringHeader* internedTrapKey(const char* name) {
    struct Entry {
        const char* name;
        StringHeader* str;
    };
    thread_local const NonMovingArena* t_arena = nullptr;
    thread_local Entry t_entries[16]{};
    thread_local size_t t_count = 0;
    NonMovingArena& arena = rtArena();
    if (t_arena != &arena) {
        t_arena = &arena;
        t_count = 0;
    }
    for (size_t i = 0; i < t_count; ++i) {
        if (t_entries[i].name == name || std::strcmp(t_entries[i].name, name) == 0) {
            return t_entries[i].str;
        }
    }
    StringHeader* interned = StringHeader::internToArena(
        arena, StringHeader::createLatin1InArena(arena, name, static_cast<uint32_t>(std::strlen(name))));
    if (t_count < 16) t_entries[t_count++] = {name, interned};
    return interned;
}

// 7.3.11 GetMethod(handler, name): an ordinary read, then `undefined` for
// null/undefined and a TypeError for anything else that is not callable.
// Undefined out means "no trap", which is every internal method's forward
// case. The read itself can throw (an accessor on the handler).
Value trapOf(Rooted<Value>& handlerRoot, const char* name) {
    if (handlerRoot.get().isObject() &&
        handlerRoot.get().asObject<HeapObjectHeader>()->flags == BRONZE_ABI_OBJ_FLAGS_PLAIN) {
        ObjectHeader* hObj = handlerRoot.get().asObject<ObjectHeader>();
        if (hObj->shape != nullptr && !hObj->shape->isDictionary()) {
            PropertyInfo info;
            if (hObj->shape->lookupProperty(PropertyKey::forString(internedTrapKey(name)), info) &&
                !info.accessor) {
                const Value found = hObj->getSlot(info.slot);
                if (found.isUndefined() || found.isNull()) return Value::fromUndefined();
                if (!rtIsCallableValue(found)) {
                    rtThrowTypeError(std::string("'") + name + "' trap on proxy is not a function");
                    return Value::fromUndefined();
                }
                return found;
            }
        }
    }
    Rooted<Value> key{rtMakeString(name)};
    Value found = Value(bronze_elem_get(handlerRoot.get().rawBits(), key.get().rawBits()));
    if (found.isUndefined() || found.isNull()) return Value::fromUndefined();
    if (!rtIsCallableValue(found)) {
        rtThrowTypeError(std::string("'") + name + "' trap on proxy is not a function");
        return Value::fromUndefined();
    }
    return found;
}

}  // namespace

// A proxy's own keys, as the target answers them. `bronze_object_keys` reports
// own ENUMERABLE string keys and 10.5.11 wants every own key, so this asks the
// broader question the own-key walk already knows how to answer for the kinds
// a target can be.
Value rtProxyTargetOwnKeys(Rooted<Value>& targetRoot) {
    Value t = targetRoot.get();
    if (t.isObject() && t.asObject<HeapObjectHeader>()->flags == BRONZE_ABI_OBJ_FLAGS_PLAIN) {
        // The vector of PropertyKeys is safe where a vector of VALUES would not
        // be: a PropertyKey names an arena-interned shape string, which is
        // immortal and never moves, and each key is copied into the heap
        // straight into the rooted result one at a time.
        const PropertyKeyList names =
            rtOwnKeysOrdered(t.asObject<ObjectHeader>(), /*enumerableOnly=*/false);
        Rooted<Value> out{Value(bronze_create_array(0))};
        uint32_t at = 0;
        for (PropertyKey name : names) {
            Rooted<Value> key{name.isSymbol() ? name.toValue() : rtKeyAsValue(name.string())};
            out.get().asObject<ArrayHeader>()->setElem(rtHeap(), at++, key);
        }
        return out.get();
    }
    // Every other target kind: the enumerable string keys the own-key walk
    // gives, which is the complete answer for an array (its indices and named
    // properties) and for a collection, and which is what every caller of this
    // in bronze — spread, `Object.keys`, `for-in` — asked for anyway.
    return Value(bronze_object_keys(targetRoot.get().rawBits()));
}

bool rtIsCallableValue(Value v) {
    if (!v.isObject()) return false;
    const uint16_t kind = v.asObject<HeapObjectHeader>()->flags;
    if (kind == HeapKind::Function) return true;
    if (kind != ProxyHeader::kFlags) return false;
    return v.asObject<ProxyHeader>()->callable.isBool() &&
           v.asObject<ProxyHeader>()->callable.asBool();
}

bool rtIsConstructorValue(Value v) {
    if (!v.isObject()) return false;
    const HeapObjectHeader* h = v.asObject<HeapObjectHeader>();
    if (h->flags == ProxyHeader::kFlags) return v.asObject<ProxyHeader>()->constructible.asBool();
    if (h->flags != HeapKind::Function) return false;
    // 10.4.1.3: a bound function has the [[Construct]] of its target.
    if (Value target, boundThis, boundArgs; rtBoundFunctionState(v, target, boundThis, boundArgs)) {
        return rtIsConstructorValue(target);
    }
    // 21.2.1.1: `BigInt` is callable and carries no [[Construct]], and it is
    // the one native whose function object says otherwise.
    return v.asObject<FunctionHeader>()->hasConstruct() && !rtIsBigIntConstructor(v);
}

bool rtProxyRefuseIfRevoked(Value proxyVal, const char* operation) {
    // Every internal method opens here, and one with no trap forwards to a
    // target that may be a proxy too.
    rtCheckNativeStack();
    if (!proxyVal.asObject<ProxyHeader>()->revoked()) return false;
    // 10.5.1 step 2 and its siblings: every internal method of a revoked proxy
    // throws a TypeError, and the language names the error rather than bronze
    // refusing — so a program that revokes defensively can catch it.
    rtThrowTypeError(std::string("Cannot perform '") + operation +
                     "' on a proxy that has been revoked");
    return true;
}

namespace {

// The three pieces every internal method opens with, in one place so that no
// arm can forget the revoked check or root one of the two halves by value.
// A revoked proxy is the TypeError it throws; it answers true when it returns.
bool openProxy(Value proxyVal, const char* operation, Rooted<Value>& targetRoot,
               Rooted<Value>& handlerRoot) {
    if (rtProxyRefuseIfRevoked(proxyVal, operation)) return false;
    targetRoot.set(proxyVal.asObject<ProxyHeader>()->target);
    handlerRoot.set(proxyVal.asObject<ProxyHeader>()->handler);
    return true;
}

// 28.2.2.1.1, the revoker: nulls both slots and answers undefined. Idempotent
// — step 1 returns early when the pair is already broken — which is what makes
// the documented "revoke defensively" idiom safe. The proxy it closes over is
// its environment (step 3's [[RevocableProxy]] slot), the arrangement a
// promise's resolving functions already use, so the revoker is an ordinary
// anonymous function: `name` "", `length` 0, and no receiver of its own.
uint64_t proxyRevoke(uint64_t env, uint64_t, uint32_t, const uint64_t*) {
    Value self(env);
    if (!self.isObject() || self.asObject<HeapObjectHeader>()->flags != ProxyHeader::kFlags) {
        fatal("internal: a Proxy revoker whose environment is not its proxy");
    }
    auto* proxy = self.asObject<ProxyHeader>();
    proxy->target = Value::fromNull();
    proxy->handler = Value::fromNull();
    return Value::fromUndefined().rawBits();
}

// The two operands 28.2.1.1 step 1 and 28.2.2.1 step 1 both check.
bool requireProxyOperands(uint32_t argc, const uint64_t* argv) {
    if (argc < 2 || !Value(argv[0]).isObject() || !Value(argv[1]).isObject()) {
        rtThrowTypeError("Cannot create proxy with a non-object as target or handler");
        return false;
    }
    return true;
}

}  // namespace

uint64_t rtProxyConstructor(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (!requireProxyOperands(argc, argv)) return Value::fromUndefined().rawBits();
    Rooted<Value> targetRoot{Value(argv[0])};
    Rooted<Value> handlerRoot{Value(argv[1])};
    ProxyHeader* proxy = ProxyHeader::create(rtHeap(), targetRoot, handlerRoot);
    return Value::fromObject(reinterpret_cast<HeapObjectHeader*>(proxy)).rawBits();
}

uint64_t rtProxyRevocable(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (!requireProxyOperands(argc, argv)) return Value::fromUndefined().rawBits();
    Rooted<Value> targetRoot{Value(argv[0])};
    Rooted<Value> handlerRoot{Value(argv[1])};
    Rooted<Value> proxy{Value::fromObject(
        reinterpret_cast<HeapObjectHeader*>(ProxyHeader::create(rtHeap(), targetRoot, handlerRoot)))};
    // 28.2.2.1.1 creates the revoker as an anonymous built-in function with
    // `length` 0 (10.3.4 step 9 gives it the name ""), closing over the proxy
    // through its [[RevocableProxy]] slot — here the environment.
    Rooted<Value> revoke{rtMakeNativeClosure(proxyRevoke, proxy, /*arity=*/0)};
    rtSetFunctionNameAndLength(revoke.get().asObject<FunctionHeader>(),
                               bronze_register_key_string(""), 0);

    Rooted<Value> out{Value(bronze_create_object())};
    Rooted<Value> proxyKey{rtMakeString("proxy")};
    bronze_elem_set(out.get().rawBits(), proxyKey.get().rawBits(), proxy.get().rawBits(),
                    /*strict=*/false);
    Rooted<Value> revokeKey{rtMakeString("revoke")};
    bronze_elem_set(out.get().rawBits(), revokeKey.get().rawBits(), revoke.get().rawBits(),
                    /*strict=*/false);
    return out.get().rawBits();
}

void rtProxyTrapKey(Rooted<Value>& key) {
    if (key.get().isString() || key.get().isSymbol()) return;
    // rtToPropertyKey only runs step 1's ToPrimitive and leaves any other
    // primitive as it is (the element paths want the number); a trap wants
    // step 2's string.
    Rooted<Value> prim{rtToPropertyKey(key)};
    key = prim.get().isSymbol() || prim.get().isString() ? prim.get() : rtToStringValue(prim);
}

Value rtProxyGet(Value proxyVal, Value keyVal, Value receiver) {
    Rooted<Value> proxyRoot{proxyVal};
    Rooted<Value> keyRoot{keyVal};
    Rooted<Value> receiverRoot{receiver};
    Rooted<Value> targetRoot;
    Rooted<Value> handlerRoot;
    if (!openProxy(proxyVal, "get", targetRoot, handlerRoot)) return Value::fromUndefined();

    Value trap = trapOf(handlerRoot, "get");
    if (trap.isUndefined()) {
        // 10.5.8 step 6: no trap means the target's own [[Get]], receiver and
        // all. A getter runs with the receiver (the proxy, for `p.x`) as
        // `this`, so a built-in accessor that wants its own kind of object —
        // a typed array's `length`, a Map's `size` — refuses a proxy as the
        // spec has it, and a user getter sees the proxy it was read through.
        return receiverRoot.get().rawBits() == targetRoot.get().rawBits()
                   ? Value(bronze_elem_get(targetRoot.get().rawBits(), keyRoot.get().rawBits()))
                   : rtGetWithReceiver(targetRoot, keyRoot, receiverRoot);
    }
    Rooted<Value> trapRoot{trap};
    rtProxyTrapKey(keyRoot);
    const uint64_t args[3] = {targetRoot.get().rawBits(), keyRoot.get().rawBits(),
                              receiverRoot.get().rawBits()};
    Rooted<Value> result{Value(bronze_dynamic_call(trapRoot.get().rawBits(),
                                                  handlerRoot.get().rawBits(), 3, args))};
    rtProxyCheckGet(targetRoot, keyRoot, result);
    return result.get();
}

bool rtProxySet(Value proxyVal, Value keyVal, Value val, bool strict, Value receiver) {
    Rooted<Value> proxyRoot{proxyVal};
    Rooted<Value> keyRoot{keyVal};
    Rooted<Value> valRoot{val};
    Rooted<Value> receiverRoot{receiver};
    Rooted<Value> targetRoot;
    Rooted<Value> handlerRoot;
    if (!openProxy(proxyVal, "set", targetRoot, handlerRoot)) return false;

    Value trap = trapOf(handlerRoot, "set");
    if (trap.isUndefined()) {
        // 10.5.9 step 6: the target's own [[Set]], receiver and all. Through
        // the receiver-aware ordinary set when the receiver is not the target
        // — a proxy on an ordinary object's chain hands the write back to
        // that object (10.1.9.2 step 2.c) — and through the funnel otherwise,
        // which is the same algorithm with the receiver folded in.
        if (receiverRoot.get().rawBits() != targetRoot.get().rawBits() &&
            receiverRoot.get().isObject() &&
            targetRoot.get().asObject<HeapObjectHeader>()->flags != ProxyHeader::kFlags) {
            const SetRefusal refusal =
                rtOrdinarySetWithReceiver(targetRoot, keyRoot, valRoot, receiverRoot);
            if (refusal != SetRefusal::None) {
                Rooted<Value> keyText{rtValueToString(keyRoot.get())};
                rtReportSetRefusal(refusal, strict,
                                   rtUtf8Chars(keyText.get().asString<StringHeader>()));
                return false;
            }
            return true;
        }
        if (targetRoot.get().asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
            return rtProxySet(targetRoot.get(), keyRoot.get(), valRoot.get(), strict,
                              receiverRoot.get());
        }
        bronze_elem_set(targetRoot.get().rawBits(), keyRoot.get().rawBits(),
                        valRoot.get().rawBits(), strict);
        return true;
    }
    Rooted<Value> trapRoot{trap};
    rtProxyTrapKey(keyRoot);
    const uint64_t args[4] = {targetRoot.get().rawBits(), keyRoot.get().rawBits(),
                              valRoot.get().rawBits(), receiverRoot.get().rawBits()};
    const uint64_t result = bronze_dynamic_call(trapRoot.get().rawBits(),
                                                handlerRoot.get().rawBits(), 4, args);
    // 13.15.2 via 10.5.9 step 6: a trap that answers false refused the write,
    // and strict code turns that refusal into a TypeError.
    if (!bronze_truthy(result)) {
        if (strict) rtThrowTypeError("'set' on proxy: trap returned falsish");
        // Step 9 runs only after a SUCCESSFUL write: a refusal changed nothing
        // and so can contradict nothing.
        return false;
    }
    rtProxyCheckSet(targetRoot, keyRoot, valRoot);
    return true;
}

bool rtProxyHas(Value proxyVal, Value keyVal) {
    Rooted<Value> keyRoot{keyVal};
    Rooted<Value> targetRoot;
    Rooted<Value> handlerRoot;
    if (!openProxy(proxyVal, "has", targetRoot, handlerRoot)) return false;

    Value trap = trapOf(handlerRoot, "has");
    if (trap.isUndefined()) {
        return bronze_has_property(keyRoot.get().rawBits(), targetRoot.get().rawBits());
    }
    Rooted<Value> trapRoot{trap};
    rtProxyTrapKey(keyRoot);
    const uint64_t args[2] = {targetRoot.get().rawBits(), keyRoot.get().rawBits()};
    const bool answer = bronze_truthy(bronze_dynamic_call(trapRoot.get().rawBits(),
                                                          handlerRoot.get().rawBits(), 2, args));
    rtProxyCheckHas(targetRoot, keyRoot, answer);
    return answer;
}

bool rtProxyDelete(Value proxyVal, Value keyVal, bool strict) {
    Rooted<Value> keyRoot{keyVal};
    Rooted<Value> targetRoot;
    Rooted<Value> handlerRoot;
    if (!openProxy(proxyVal, "deleteProperty", targetRoot, handlerRoot)) return true;

    Value trap = trapOf(handlerRoot, "deleteProperty");
    if (trap.isUndefined()) {
        return bronze_elem_delete(targetRoot.get().rawBits(), keyRoot.get().rawBits(), strict);
    }
    Rooted<Value> trapRoot{trap};
    rtProxyTrapKey(keyRoot);
    const uint64_t args[2] = {targetRoot.get().rawBits(), keyRoot.get().rawBits()};
    const uint64_t result = bronze_dynamic_call(trapRoot.get().rawBits(),
                                                handlerRoot.get().rawBits(), 2, args);
    const bool ok = bronze_truthy(result);
    // 13.5.1.2 step 5.b, the same rule an ordinary non-configurable delete
    // takes: false is quiet in sloppy code and a TypeError in strict.
    if (!ok && strict) {
        rtThrowTypeError("'deleteProperty' on proxy: trap returned falsish");
    }
    if (ok) rtProxyCheckDelete(targetRoot, keyRoot, ok);
    return ok;
}

Value rtProxyOwnKeys(Value proxyVal) {
    Rooted<Value> targetRoot;
    Rooted<Value> handlerRoot;
    // BEFORE the result array is allocated: `proxyVal` arrives by value, and
    // the first allocation in this function moves the proxy out from under it.
    if (!openProxy(proxyVal, "ownKeys", targetRoot, handlerRoot)) {
        return Value(bronze_create_array(0));
    }
    Rooted<Value> out{Value(bronze_create_array(0))};

    Value trap = trapOf(handlerRoot, "ownKeys");
    if (trap.isUndefined()) return rtProxyTargetOwnKeys(targetRoot);

    Rooted<Value> trapRoot{trap};
    const uint64_t args[1] = {targetRoot.get().rawBits()};
    Rooted<Value> listRoot{Value(bronze_dynamic_call(trapRoot.get().rawBits(),
                                                     handlerRoot.get().rawBits(), 1, args))};
    // 7.3.18 CreateListFromArrayLike with the String/Symbol element filter of
    // 10.5.11 step 6: anything else in the list is the TypeError that step
    // names, not a key silently dropped.
    if (!listRoot.get().isObject()) {
        rtThrowTypeError("'ownKeys' on proxy: trap result is not a list of property keys");
        return out.get();
    }
    Rooted<Value> lengthKey{rtMakeString("length")};
    const double lenNum =
        rtToNumber(Value(bronze_elem_get(listRoot.get().rawBits(), lengthKey.get().rawBits())));
    const auto len = static_cast<uint32_t>(lenNum < 0 ? 0 : lenNum);
    for (uint32_t i = 0; i < len; ++i) {
        Rooted<Value> idx{Value::fromDouble(i)};
        Rooted<Value> elem{
            Value(bronze_elem_get(listRoot.get().rawBits(), idx.get().rawBits()))};
        if (!elem.get().isString() && !elem.get().isSymbol()) {
            rtThrowTypeError("'ownKeys' on proxy: trap result contains a value that is not a "
                             "property key");
            return out.get();
        }
        out.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, elem);
    }
    rtProxyCheckOwnKeys(targetRoot, out);
    return out.get();
}

ProxyOwnProperty rtProxyGetOwnPropertyTrapped(Value proxyVal, Value keyVal,
                                              OwnPropertyDetail& out) {
    out = OwnPropertyDetail{};
    Rooted<Value> keyRoot{keyVal};
    Rooted<Value> targetRoot;
    Rooted<Value> handlerRoot;
    if (!openProxy(proxyVal, "getOwnPropertyDescriptor", targetRoot, handlerRoot)) {
        return ProxyOwnProperty::Absent;
    }

    Value trap = trapOf(handlerRoot, "getOwnPropertyDescriptor");
    if (trap.isUndefined()) return ProxyOwnProperty::Forwarded;
    Rooted<Value> trapRoot{trap};
    rtProxyTrapKey(keyRoot);
    const uint64_t args[2] = {targetRoot.get().rawBits(), keyRoot.get().rawBits()};
    Rooted<Value> desc{Value(bronze_dynamic_call(trapRoot.get().rawBits(),
                                                 handlerRoot.get().rawBits(), 2, args))};
    // 10.5.5 step 6: anything that is neither an object nor undefined is a
    // TypeError. Step 7's `undefined` still goes through the invariant check,
    // which is what makes "the target has a non-configurable `k`" impossible to
    // hide behind an absent descriptor.
    if (!desc.get().isObject() && !desc.get().isUndefined()) {
        rtThrowTypeError("'getOwnPropertyDescriptor' on proxy: trap returned neither an object "
                         "nor undefined");
        return ProxyOwnProperty::Absent;
    }
    // Steps 9-17, and steps 12-13 with them: the check decodes and completes
    // the trap's descriptor once and hands it back, so what every caller
    // reads — `propertyIsEnumerable`'s bit, a descriptor object's four fields
    // — is the trap's own answer with a field it left off completed to
    // false, and no field getter runs a second time.
    rtProxyCheckGetOwnProperty(targetRoot, keyRoot, desc, out);
    if (desc.get().isUndefined()) return ProxyOwnProperty::Absent;
    return ProxyOwnProperty::Present;
}

bool rtProxyGetOwnProperty(Value proxyVal, Value keyVal, OwnPropertyDetail& out) {
    Rooted<Value> proxyRoot{proxyVal};
    Rooted<Value> keyRoot{keyVal};
    switch (rtProxyGetOwnPropertyTrapped(proxyVal, keyVal, out)) {
        case ProxyOwnProperty::Absent: return false;
        case ProxyOwnProperty::Present: return true;
        case ProxyOwnProperty::Forwarded: break;
    }
    // Forwarded: the target's own-property question, asked the way
    // `hasOwnProperty` asks it so the two cannot disagree.
    Rooted<Value> t{proxyRoot.get().asObject<ProxyHeader>()->target};
    return rtOwnPropertyOf(t, keyRoot.get(), out);
}

Value rtProxyGetPrototypeOf(Value proxyVal) {
    Rooted<Value> targetRoot;
    Rooted<Value> handlerRoot;
    if (!openProxy(proxyVal, "getPrototypeOf", targetRoot, handlerRoot)) {
        return Value::fromUndefined();
    }
    Value trap = trapOf(handlerRoot, "getPrototypeOf");
    if (trap.isUndefined()) {
        const uint64_t args[1] = {targetRoot.get().rawBits()};
        return Value(objectGetPrototypeOf(0, 0, 1, args));
    }
    Rooted<Value> trapRoot{trap};
    const uint64_t args[1] = {targetRoot.get().rawBits()};
    Value result = Value(bronze_dynamic_call(trapRoot.get().rawBits(),
                                             handlerRoot.get().rawBits(), 1, args));
    // 10.5.1 step 6: a prototype is an object or null, and nothing else.
    if (!result.isObject() && !result.isNull()) {
        rtThrowTypeError("'getPrototypeOf' on proxy: trap returned neither an object nor null");
        return Value::fromUndefined();
    }
    Rooted<Value> resultRoot{result};
    rtProxyCheckPrototype(targetRoot, resultRoot);
    return resultRoot.get();
}

namespace {

// 7.3.17 CreateArrayFromList, which both [[Call]] and [[Construct]] hand the
// trap. A real Array, not an `arguments` object: `Array.isArray(args)` inside
// an `apply` trap is true, and a trap that called `.map` on what it received
// would otherwise fail on the first line.
Value argumentsArrayFromRooted(const RootedBlock& incoming) {
    const uint32_t count = incoming.count();
    const uint64_t* src = incoming.data();
    Rooted<Value> arr{Value(bronze_create_array(count))};
    auto* ah = arr.get().asObject<ArrayHeader>();
    if (count <= 64 && ah->elements.isPointer() && ah->head_offset == 0 && count <= ah->capacity) {
        HeapValue* dst = ah->elementsKeepingNumbers();
        for (uint32_t i = 0; i < count; ++i) {
            const Value v(src[i]);
            if (v.rawBits() > kNumberMaxBits) ah->forgetNumbers();
            dst[i] = v;
        }
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            Rooted<Value> elem{Value(src[i])};
            arr.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, elem);
        }
    }
    return arr.get();
}

enum class ApplyLookup : uint8_t { Slow, Absent, OwnSlot };

ApplyLookup proxyHandlerApplyLookup(ObjectHeader* hObj, uint32_t& outSlot) {
    if (hObj->shape == nullptr || hObj->shape->isDictionary()) return ApplyLookup::Slow;
    const uint64_t epoch = protoMutationEpoch();
    static thread_local const Shape* t_applyShape = nullptr;
    static thread_local uint64_t t_applyEpoch = 0;
    static thread_local ApplyLookup t_applyState = ApplyLookup::Slow;
    static thread_local uint32_t t_applySlot = 0;
    if (hObj->shape == t_applyShape && epoch == t_applyEpoch) {
        outSlot = t_applySlot;
        return t_applyState;
    }

    const Shape* const startShape = hObj->shape;
    const PropertyKey applyKey = PropertyKey::forString(internedTrapKey("apply"));
    PropertyInfo ownInfo;
    if (startShape->lookupProperty(applyKey, ownInfo)) {
        const ApplyLookup state =
            ownInfo.accessor ? ApplyLookup::Slow : ApplyLookup::OwnSlot;
        t_applyShape = startShape;
        t_applyEpoch = epoch;
        t_applyState = state;
        t_applySlot = ownInfo.slot;
        outSlot = ownInfo.slot;
        return state;
    }
    const Shape* sh = startShape;
    for (int step = 0; step < 16; ++step) {
        if (sh == nullptr || sh->isDictionary() || sh->uncacheable) return ApplyLookup::Slow;
        if (step > 0) {
            PropertyInfo info;
            if (sh->lookupProperty(applyKey, info)) {
                t_applyShape = startShape;
                t_applyEpoch = epoch;
                t_applyState = ApplyLookup::Slow;
                t_applySlot = 0;
                return ApplyLookup::Slow;
            }
        }
        const Value proto = sh->root ? sh->root->prototype : Value::fromNull();
        if (proto.isNull() || proto.isUndefined()) {
            t_applyShape = startShape;
            t_applyEpoch = epoch;
            t_applyState = ApplyLookup::Absent;
            t_applySlot = 0;
            return ApplyLookup::Absent;
        }
        if (!proto.isObject() || proto.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
            return ApplyLookup::Slow;
        }
        sh = proto.asObject<ObjectHeader>()->shape;
    }
    return ApplyLookup::Slow;
}

uint64_t forwardProxyTargetCall(Value targetVal, Value thisArg, uint32_t argc,
                                const uint64_t* argv) {
    if (targetVal.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        const auto* fnHdr = targetVal.asObject<FunctionHeader>();
        const bool isJs = !fnHdr->isNativeCode() ||
                          rtIsSelfHostedCode(reinterpret_cast<const void*>(fnHdr->code));
        if ((fnHdr->realmSlot() == 0 || fnHdr->realmSlot() == rtCurrentRealmSlot()) &&
            rtEntersWithoutScope(fnHdr) &&
            (isJs ? (fnHdr->arity <= 8) : (fnHdr->arity == 0 || argc >= fnHdr->arity))) {
            if (isJs && argc < fnHdr->arity) {
                uint64_t stackArgs[8];
                const uint64_t undefBits = Value::fromUndefined().rawBits();
                for (uint32_t i = 0; i < argc; ++i) stackArgs[i] = argv[i];
                for (uint32_t i = argc; i < fnHdr->arity; ++i) stackArgs[i] = undefBits;
                return rtEnterJs(fnHdr->code, fnHdr->env_record.rawBits(), thisArg.rawBits(),
                                 fnHdr->arity, stackArgs);
            }
            return isJs ? rtEnterJs(fnHdr->code, fnHdr->env_record.rawBits(), thisArg.rawBits(),
                                    argc, argv)
                        : fnHdr->code(fnHdr->env_record.rawBits(), thisArg.rawBits(), argc, argv);
        }
    }
    return bronze_dynamic_call(targetVal.rawBits(), thisArg.rawBits(), argc, argv);
}

}  // namespace

uint64_t rtProxyCall(Value proxyVal, Value thisArg, uint32_t argc, const uint64_t* argv) {
    const auto* proxy = proxyVal.asObject<ProxyHeader>();
    if (proxy->callable.asBool() && proxy->handler.isObject() && proxy->target.isObject() &&
        proxy->handler.asObject<HeapObjectHeader>()->flags == HeapKind::Plain) {
        ObjectHeader* handlerObj = proxy->handler.asObject<ObjectHeader>();
        uint32_t ownSlot = 0;
        const ApplyLookup lookup = proxyHandlerApplyLookup(handlerObj, ownSlot);
        if (lookup == ApplyLookup::Absent) {
            return forwardProxyTargetCall(proxy->target, thisArg, argc, argv);
        }
        if (lookup == ApplyLookup::OwnSlot) {
            const Value trap = handlerObj->getSlot(ownSlot);
            if (trap.isUndefined() || trap.isNull()) {
                return forwardProxyTargetCall(proxy->target, thisArg, argc, argv);
            }
            if (argc <= 16 && trap.isObject() &&
                trap.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
                const auto* trapFn = trap.asObject<FunctionHeader>();
                const bool isJs = !trapFn->isNativeCode() ||
                                  rtIsSelfHostedCode(reinterpret_cast<const void*>(trapFn->code));
                if ((trapFn->realmSlot() == 0 || trapFn->realmSlot() == rtCurrentRealmSlot()) &&
                    rtEntersWithoutScope(trapFn) &&
                    (isJs ? (trapFn->arity <= 8) : (trapFn->arity == 0 || 3 >= trapFn->arity))) {
                    Heap& heap = rtHeap();
                    Shape* const arrShape = rtArrayShape();
                    HeapObjectHeader* blkRaw =
                        argc > 0 ? heap.tryAllocate(argc * sizeof(Value), Tag::Object, GcLayout::Cell)
                                 : nullptr;
                    if (blkRaw != nullptr) blkRaw->flags = HeapKind::ValueBlock;
                    HeapObjectHeader* arrRaw =
                        (argc == 0 || blkRaw != nullptr)
                            ? heap.tryAllocate(sizeof(ArrayHeader) - sizeof(HeapObjectHeader),
                                               Tag::Object, GcLayout::Cell)
                            : nullptr;
                    if (arrRaw != nullptr) {
                        arrRaw->flags = HeapKind::Array;
                        auto* arr = reinterpret_cast<ArrayHeader*>(arrRaw);
                        arr->shape = arrShape;
                        new (&arr->overflow) HeapValue(Value::fromUndefined());
                        arr->length = argc;
                        arr->capacity = argc;
                        arr->head_offset = 0;
                        arr->reserved = 0;
                        if (argc > 0) {
                            Value* dst = blkRaw->payload<Value>();
                            for (uint32_t i = 0; i < argc; ++i) dst[i] = Value(argv[i]);
                            new (&arr->elements) HeapValue(Value::fromObject(blkRaw));
                        } else {
                            new (&arr->elements) HeapValue(Value::fromUndefined());
                        }
                        uint64_t trapArgs[8];
                        trapArgs[0] = proxy->target.rawBits();
                        trapArgs[1] = thisArg.rawBits();
                        trapArgs[2] = Value::fromObject(arr).rawBits();
                        const uint32_t callArgc =
                            (isJs && trapFn->arity > 3) ? trapFn->arity : 3u;
                        if (callArgc > 3) {
                            const uint64_t undefBits = Value::fromUndefined().rawBits();
                            for (uint32_t i = 3; i < callArgc; ++i) trapArgs[i] = undefBits;
                        }
                        return isJs ? rtEnterJs(trapFn->code, trapFn->env_record.rawBits(),
                                                proxy->handler.rawBits(), callArgc, trapArgs)
                                    : trapFn->code(trapFn->env_record.rawBits(),
                                                   proxy->handler.rawBits(), 3, trapArgs);
                    }
                }
            }
        }
    }
    Rooted<Value> thisRoot{thisArg};
    // 13.3.6.2 step 5 asks IsCallable before [[Call]]: a proxy over a plain
    // object HAS no [[Call]] (10.5.14 step 7 installs it only for a callable
    // target), so `p()` is "not a function" and no `apply` trap is consulted.
    if (!proxyVal.asObject<ProxyHeader>()->callable.asBool()) {
        return rtThrowTypeError("proxy is not a function").rawBits();
    }
    Rooted<Value> targetRoot;
    Rooted<Value> handlerRoot;
    if (!openProxy(proxyVal, "apply", targetRoot, handlerRoot)) {
        return Value::fromUndefined().rawBits();
    }
    // Copied out of `argv` before anything can allocate: the block belongs to
    // the caller's frame, and the trap lookup below is a read that can collect.
    RootedBlock incoming(argc);
    for (uint32_t i = 0; i < argc; ++i) incoming.set(i, Value(argv[i]));

    Value trap = trapOf(handlerRoot, "apply");
    if (trap.isUndefined()) {
        // 10.5.12 step 4: the call forwards unchanged — same `this`, same
        // arguments. `thisArgument` is whatever the call site passed, which for
        // `p.m()` is the PROXY, and that is the answer the specification gives.
        return bronze_dynamic_call(targetRoot.get().rawBits(), thisRoot.get().rawBits(),
                                   incoming.count(), incoming.data());
    }
    Rooted<Value> trapRoot{trap};
    Rooted<Value> argArray{argumentsArrayFromRooted(incoming)};
    const uint64_t args[3] = {targetRoot.get().rawBits(), thisRoot.get().rawBits(),
                              argArray.get().rawBits()};
    const Value trapFnVal = trapRoot.get();
    if (trapFnVal.isObject() && trapFnVal.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        const auto* fnHdr = trapFnVal.asObject<FunctionHeader>();
        if ((fnHdr->realmSlot() == 0 || fnHdr->realmSlot() == rtCurrentRealmSlot()) &&
            rtEntersWithoutScope(fnHdr) && (fnHdr->arity == 0 || 3 >= fnHdr->arity)) {
            if (!fnHdr->isNativeCode() || rtIsSelfHostedCode(reinterpret_cast<const void*>(fnHdr->code))) {
                return rtEnterJs(fnHdr->code, fnHdr->env_record.rawBits(), handlerRoot.get().rawBits(), 3, args);
            }
            return fnHdr->code(fnHdr->env_record.rawBits(), handlerRoot.get().rawBits(), 3, args);
        }
    }
    return bronze_dynamic_call(trapFnVal.rawBits(), handlerRoot.get().rawBits(), 3, args);
}

uint64_t rtProxyConstruct(Value proxyVal, uint32_t argc, const uint64_t* argv, Value newTarget) {
    Rooted<Value> proxyRoot{proxyVal};
    Rooted<Value> newTargetRoot{newTarget};
    // 13.3.5.1.1 step 5 asks IsConstructor BEFORE [[Construct]] runs, so a
    // proxy without one is refused here — revoked or not, and without its
    // handler ever being consulted.
    if (!proxyRoot.get().asObject<ProxyHeader>()->constructible.asBool()) {
        return rtThrowTypeError("proxy is not a constructor").rawBits();
    }
    Rooted<Value> targetRoot;
    Rooted<Value> handlerRoot;
    if (!openProxy(proxyVal, "construct", targetRoot, handlerRoot)) {
        return Value::fromUndefined().rawBits();
    }
    RootedBlock incoming(argc);
    for (uint32_t i = 0; i < argc; ++i) incoming.set(i, Value(argv[i]));

    Value trap = trapOf(handlerRoot, "construct");
    if (trap.isUndefined()) {
        // 10.5.13 step 5: `Construct(target, argumentsList, newTarget)`. The
        // newTarget is the PROXY for `new p()`, so the instance's prototype
        // is `Get(p, "prototype")` — through the `get` trap, which is why
        // this is not a plain `bronze_construct` of the target.
        return rtConstructWithNewTarget(targetRoot, incoming.count(), incoming.data(),
                                        newTargetRoot);
    }
    Rooted<Value> trapRoot{trap};
    Rooted<Value> argArray{argumentsArrayFromRooted(incoming)};
    const uint64_t args[3] = {targetRoot.get().rawBits(), argArray.get().rawBits(),
                              newTargetRoot.get().rawBits()};
    Value result = Value(
        bronze_dynamic_call(trapRoot.get().rawBits(), handlerRoot.get().rawBits(), 3, args));
    // 10.5.13 step 9: a non-object return is a TypeError, not a value quietly
    // replaced by the instance the way an ordinary constructor's would be.
    if (!result.isObject()) {
        return rtThrowTypeError("'construct' on proxy: trap returned a non-object").rawBits();
    }
    return result.rawBits();
}

}  // namespace runtime
}  // namespace bronze
