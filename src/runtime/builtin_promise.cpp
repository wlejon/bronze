// The Promise INTRINSIC OBJECTS (ECMA-262 27.2.3-27.2.5): the constructor and
// its executor protocol, `Promise.prototype`'s three methods, and the six
// statics. The abstract machinery they all sit on — states, reactions,
// resolution, jobs — is promise.cpp, reached through promise.h.
//
// The arrangement is the Error family's: the prototype is a real object built
// with a root shape, its methods are non-enumerable own properties, the
// constructor carries `prototype` / `instance_shape` / a `constructor`
// back-pointer, and one initializer builds both because each holds the other.
//
// SUBCLASSING runs through two hooks that have to agree, and both are here.
// `Promise.resolve` and the six statics construct through `this` (27.2.4.7.1
// PromiseResolve(C, x)), so `MyPromise.resolve(1)` is a MyPromise; `then`,
// `catch` and `finally` build their result through SpeciesConstructor
// (7.3.20) and NewPromiseCapability (27.2.1.5), so a chain started on a
// subclass stays in it. Both funnel through promise.h's capability record, and
// both take a one-compare fast path — "this promise's prototype is
// %Promise.prototype%" — for every promise a program did not subclass.

#include <string>

#include "abi/bronze_abi.h"
#include "runtime/iterator.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/heap.h"
#include "runtime/native_base.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_replaceable_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

thread_local Value g_promiseCtor = Value::fromUndefined();
thread_local Value g_promiseProto = Value::fromUndefined();
thread_local Shape* g_instanceShape = nullptr;

bool isCallable(Value v) { return rtIsCallableValue(v); }

// First-use registration, for the initialization-order reason
// ensureExceptionRoots records.
void ensurePromiseRoots() {
    Heap& heap = rtHeap();
    static thread_local bool registered = false;
    if (!registered) {
        registered = true;
        heap.add_root_source([](const Heap::RootVisitor& visit) {
            visit(g_promiseCtor);
            visit(g_promiseProto);
        });
    }
}

// A plain-shaped object used only as a closure's ENVIRONMENT: internal slots
// carry the captures, so nothing a program can reach ever sees them.
Value makeEnvObject(uint32_t slotCount) {
    ObjectHeader* env = ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(),
                                                              rtPlainObjectShape(), slotCount);
    env->header.flags = HeapKind::Plain;
    return Value::fromObject(env);
}

// ---- the constructor (27.2.3.1) ---------------------------------------------

uint64_t promiseConstructorBody(uint64_t, uint64_t thisBits, uint32_t argc,
                                const uint64_t* argv) {
    // Step 1: NewTarget undefined is a TypeError. The uniform convention
    // cannot see NewTarget, but it can see the RECEIVER the running
    // construction allocated — 27.2.3.1 step 3 is
    // OrdinaryCreateFromConstructor over NewTarget, and bronze performs it at
    // the one site every `new` goes through, so this body is handed the promise
    // it has to fill. `Promise(f)` without `new` has no such receiver.
    Rooted<Value> promise{Value(thisBits)};
    if (!rtIsNativeConstructReceiver(promise.get()) || !rtIsPromiseObject(promise.get())) {
        return rtThrowTypeError("Constructor Promise requires 'new'").rawBits();
    }
    RootedArgs args{argc, argv};
    if (!isCallable(args[0])) {
        return rtThrowTypeError("Promise resolver is not a function").rawBits();
    }
    Rooted<Value> executor{args[0]};
    Rooted<Value> resolveFn{rtMakeResolvingFunction(promise, /*isReject=*/false)};
    Rooted<Value> rejectFn{rtMakeResolvingFunction(promise, /*isReject=*/true)};

    // Step 10: the executor's throw is the promise's rejection — through the
    // reject function's latch, so an executor that resolved and THEN threw
    // keeps its first answer.
    Value caught;
    if (rtTryCatch(
            [&] {
                uint64_t block[2] = {resolveFn.get().rawBits(), rejectFn.get().rawBits()};
                bronze_dynamic_call(executor.get().rawBits(), Value::fromUndefined().rawBits(), 2,
                                    block);
            },
            caught)) {
        Rooted<Value> thrown{caught};
        rtRejectPromise(promise, thrown);
    }
    return promise.get().rawBits();
}

// ---- Promise.prototype.then / catch / finally -------------------------------

uint64_t promiseThen(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    RootedArgs args{argc, argv};
    // 27.2.5.4 step 2 is the BRAND — an object allocated as a promise — and not
    // the identity of its prototype: a subclass instance is a promise and every
    // one of 27.2.5's methods works on it.
    if (!rtIsPromiseObject(self.get())) {
        return rtThrowTypeError(
                   "Promise.prototype.then called on a value that is not a promise")
            .rawBits();
    }
    // Step 3: SpeciesConstructor(promise, %Promise%), then NewPromiseCapability
    // over it — so `sub.then(...)` answers a `sub` and
    // `static get [Symbol.species]() { return Promise }` opts back out.
    Rooted<Value> species{rtPromiseSpeciesConstructor(self)};
    Rooted<Value> cap{rtNewPromiseCapability(species)};
    Rooted<Value> onF{args[0]};
    Rooted<Value> onR{args[1]};
    rtPerformPromiseThen(self, onF, onR, cap);
    return rtCapabilityPromise(cap.get()).rawBits();
}

// Invoke(target, "then", onF, onR). A promise nothing was done to has the
// intrinsic one, called without the read.
Value invokeThen(Rooted<Value>& target, Rooted<Value>& onF, Rooted<Value>& onR) {
    const auto callWith = [&](auto&& call) {
        const uint64_t both[2] = {onF.get().rawBits(), onR.get().rawBits()};
        return Value(call(both));
    };
    if (rtIsUntouchedPromise(target.get())) {
        return callWith([&](const uint64_t* both) {
            return promiseThen(0, target.get().rawBits(), 2, both);
        });
    }
    if (target.get().isUndefined() || target.get().isNull()) {
        return rtThrowTypeError("Cannot read properties of undefined or null (reading 'then')");
    }
    Rooted<Value> key{rtMakeString("then")};
    Rooted<Value> then{Value(bronze_elem_get(target.get().rawBits(), key.get().rawBits()))};
    if (!isCallable(then.get())) return rtThrowTypeError("'then' is not a function");
    return callWith([&](const uint64_t* both) {
        return bronze_dynamic_call(then.get().rawBits(), target.get().rawBits(), 2, both);
    });
}

// The same where nothing looks at what `then` answers, so for the intrinsic no
// promise is made for it.
void subscribeThen(Rooted<Value>& target, Rooted<Value>& onF, Rooted<Value>& onR) {
    if (rtIsUntouchedPromise(target.get())) {
        Rooted<Value> noCap{Value::fromUndefined()};
        rtPerformPromiseThen(target, onF, onR, noCap);
        return;
    }
    invokeThen(target, onF, onR);
}

// 27.2.5.1: Invoke(this, "then", undefined, onRejected).
uint64_t promiseCatch(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> self{Value(thisBits)};
    Rooted<Value> onF{Value::fromUndefined()};
    Rooted<Value> onR{args[0]};
    return invokeThen(self, onF, onR).rawBits();
}

// The two 27.2.5.3.1 thunks. Each returns a promise that waits for
// onFinally's result and then reinstates the ORIGINAL completion — value
// passed through, reason re-thrown — which is what makes `finally` observe
// without participating.

uint64_t valueThunk(uint64_t env, uint64_t, uint32_t, const uint64_t*) {
    return env;  // the captured value, unchanged
}

uint64_t reasonThrower(uint64_t env, uint64_t, uint32_t, const uint64_t*) {
    return rtThrow(Value(env)).rawBits();
}

uint64_t finallyStep(uint64_t env, uint32_t argc, const uint64_t* argv, bool rethrow) {
    RootedArgs args{argc, argv};
    Rooted<Value> onFinally{Value(env)};
    Rooted<Value> ctor{Value::fromUndefined()};
    // Over a species the closure holds the pair (promiseFinally).
    if (onFinally.get().asObject<HeapObjectHeader>()->flags == HeapKind::Array) {
        ctor.set(onFinally.get().asObject<ArrayHeader>()->getElem(1));
        onFinally.set(onFinally.get().asObject<ArrayHeader>()->getElem(0));
    }
    Rooted<Value> completion{args[0]};
    Rooted<Value> result{
        Value(bronze_dynamic_call(onFinally.get().rawBits(),
                                  Value::fromUndefined().rawBits(), 0, nullptr))};
    // onFinally's throw replaces the completion (27.2.5.3.1 has no step
    // catching it): it propagates, and the reaction job running this thunk
    // rejects its capability with it.
    Rooted<Value> inner{rtPromiseResolveWith(ctor, result)};
    Rooted<Value> restore{
        rtMakeNativeClosure(rethrow ? reasonThrower : valueThunk, completion, 0)};
    Rooted<Value> noHandler{Value::fromUndefined()};
    // Returning this promise makes the OUTER capability adopt it, which is
    // exactly the wait 27.2.5.3.1 step 6 spells as `then(thenFinally)`.
    return invokeThen(inner, restore, noHandler).rawBits();
}

uint64_t thenFinally(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    return finallyStep(env, argc, argv, /*rethrow=*/false);
}

uint64_t catchFinally(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    return finallyStep(env, argc, argv, /*rethrow=*/true);
}

uint64_t promiseFinally(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    RootedArgs args{argc, argv};
    // 27.2.5.3 step 2 requires an Object and leaves the promise-ness to the
    // `then` it forwards to.
    if (!self.get().isObject()) {
        return rtThrowTypeError(
                   "Promise.prototype.finally called on a value that is not an object")
            .rawBits();
    }
    Rooted<Value> species{rtPromiseSpeciesConstructor(self)};
    Rooted<Value> onF{Value::fromUndefined()};
    Rooted<Value> onR{Value::fromUndefined()};
    if (isCallable(args[0])) {
        // 27.2.5.3 step 5: both sides run the same callback, each through the
        // thunk that restores its own completion afterwards.
        Rooted<Value> onFinally{args[0]};
        if (!species.get().isUndefined()) {
            Rooted<Value> pair{Value(bronze_create_array(0))};
            bronze_array_append(pair.get().rawBits(), onFinally.get().rawBits());
            bronze_array_append(pair.get().rawBits(), species.get().rawBits());
            onFinally.set(pair.get());
        }
        onF.set(rtMakeNativeClosure(thenFinally, onFinally, 1));
        onR.set(rtMakeNativeClosure(catchFinally, onFinally, 1));
    } else {
        // Step 4: a non-callable onFinally is passed straight through to
        // `then`, where it counts as absent — `finally(42)` is `then()`.
        onF.set(args[0]);
        onR.set(args[0]);
    }
    return invokeThen(self, onF, onR).rawBits();
}

// ---- the combinators (27.2.4.1-27.2.4.6) ------------------------------------
//
// One skeleton, three finishes. Each element subscribes NO-capability
// reactions closing over a SHARED record (the capability, the results array,
// the remaining count) plus its own index — because a pass-through reaction
// with the capability would settle it with each element's value, which is
// `race` and only `race`. `race` therefore IS the pass-through form, and the
// promise-level latch on the capability is what makes its first settle win.

namespace SharedSlot {
enum : uint32_t { Capability, Values, Remaining, Kind, kCount };
}
namespace ElementSlot {
enum : uint32_t { Shared, Index, kCount };
}

enum CombinatorKind : uint32_t { kAll, kAllSettled, kAny };

double sharedRemaining(Value shared) {
    return shared.asObject<ObjectHeader>()->internalSlot(SharedSlot::Remaining).asNumber();
}

// The last element (or the driver, for the final decrement) finishes the
// combinator: `all` and `allSettled` resolve with the results array, `any` —
// whose results are the REASONS — rejects with an AggregateError over them.
void combinatorFinish(Rooted<Value>& shared) {
    Rooted<Value> cap{shared.get().asObject<ObjectHeader>()->internalSlot(SharedSlot::Capability)};
    Rooted<Value> values{shared.get().asObject<ObjectHeader>()->internalSlot(SharedSlot::Values)};
    const auto kind = static_cast<uint32_t>(
        shared.get().asObject<ObjectHeader>()->internalSlot(SharedSlot::Kind).asNumber());
    if (kind == kAny) {
        // 27.2.4.3 step 4 via 27.2.4.3.1 step 8.c: the message is the spec's.
        Rooted<Value> err{rtNewErrorValue(ErrorKind::AggregateError,
                                          "All promises were rejected")};
        Rooted<Value> errorsKey{rtMakeString("errors")};
        err.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), errorsKey, values,
                                                    /*ic=*/nullptr, /*enumerable=*/false,
                                                    /*defineOwn=*/true);
        rtSettleCapability(cap, err, /*reject=*/true);
        return;
    }
    rtSettleCapability(cap, values, /*reject=*/false);
}

void combinatorDecrement(Rooted<Value>& shared) {
    const double remaining = sharedRemaining(shared.get()) - 1;
    shared.get().asObject<ObjectHeader>()->setInternalSlot(SharedSlot::Remaining,
                                                           Value::fromDouble(remaining));
    if (remaining == 0) combinatorFinish(shared);
}

// Store `v` at this element's index. In range by construction: the driver
// appended an `undefined` placeholder per element (27.2.4.1.2 step 8.j), so
// settling out of order never writes past `length`. Then the element is spent
// ([[AlreadyCalled]], which allSettled's two functions share): a `then` of the
// program's own may call them as often as it likes, and only once counts.
void elementSettle(Rooted<Value>& element, Rooted<Value>& v) {
    Rooted<Value> shared{element.get().asObject<ObjectHeader>()->internalSlot(ElementSlot::Shared)};
    Rooted<Value> values{shared.get().asObject<ObjectHeader>()->internalSlot(SharedSlot::Values)};
    Value index = element.get().asObject<ObjectHeader>()->internalSlot(ElementSlot::Index);
    if (index.isUndefined()) return;
    element.get().asObject<ObjectHeader>()->setInternalSlot(ElementSlot::Index,
                                                            Value::fromUndefined());
    bronze_elem_set(values.get().rawBits(), index.rawBits(), v.get().rawBits(),
                    /*strict=*/false);
    combinatorDecrement(shared);
}

uint64_t allOnFulfilled(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> element{Value(env)};
    Rooted<Value> v{args[0]};
    elementSettle(element, v);
    return Value::fromUndefined().rawBits();
}

// `{ status, value }` / `{ status, reason }` in that key order — creation
// order is enumeration order, and allSettled's result objects are exactly
// what a program prints.
uint64_t settledElement(uint64_t env, uint32_t argc, const uint64_t* argv, bool rejected) {
    RootedArgs args{argc, argv};
    Rooted<Value> element{Value(env)};
    Rooted<Value> completion{args[0]};
    Rooted<Value> record{Value(bronze_create_object())};
    Rooted<Value> statusKey{rtMakeString("status")};
    Rooted<Value> statusVal{rtMakeString(rejected ? "rejected" : "fulfilled")};
    record.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), statusKey, statusVal);
    Rooted<Value> completionKey{rtMakeString(rejected ? "reason" : "value")};
    record.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), completionKey,
                                                   completion);
    elementSettle(element, record);
    return Value::fromUndefined().rawBits();
}

uint64_t settledOnFulfilled(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    return settledElement(env, argc, argv, /*rejected=*/false);
}

uint64_t settledOnRejected(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    return settledElement(env, argc, argv, /*rejected=*/true);
}

uint64_t anyOnRejected(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> element{Value(env)};
    Rooted<Value> reason{args[0]};
    elementSettle(element, reason);
    return Value::fromUndefined().rawBits();
}

// The pass-through halves whose env is the CAPABILITY itself: `all`'s
// rejection, `any`'s fulfillment. The capability's latch makes the first
// caller win, so many elements may share the one function value.
uint64_t capResolve(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> cap{Value(env)};
    Rooted<Value> v{args[0]};
    rtSettleCapability(cap, v, /*reject=*/false);
    return Value::fromUndefined().rawBits();
}

uint64_t capReject(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> cap{Value(env)};
    Rooted<Value> reason{args[0]};
    rtSettleCapability(cap, reason, /*reject=*/true);
    return Value::fromUndefined().rawBits();
}

// The loop half of IfAbruptRejectPromise around an open iterator: a throw
// while walking it closes it (a no-op when the throw was the iterator's own
// step, which leaves the record done) and rejects the capability. True when
// the walk completed.
template <typename Body>
bool rejectAndCloseOnThrow(Rooted<Value>& cap, Rooted<Value>& rec, Body&& body) {
    Value caught;
    if (!rtTryCatch(std::forward<Body>(body), caught)) return true;
    Rooted<Value> reason{caught};
    bronze_iter_close(rec.get().rawBits(), /*suppress=*/true);
    rtSettleCapability(cap, reason, /*reject=*/true);
    return false;
}

// Every static builds through its `this`, which has to be a constructor.
bool requirePromiseReceiver(Value ctor, const char* method) {
    if (rtIsConstructorValue(ctor)) return true;
    rtThrowTypeError(std::string("Promise.") + method +
                     " called on a value that is not a constructor");
    return false;
}

// 27.2.4.1.1 GetPromiseResolve(C): C's `resolve`, read once before the walk
// and called per element. Undefined for %Promise% itself, whose own is the
// intrinsic. False when the read failed, the capability then rejected.
bool readPromiseResolve(Rooted<Value>& ctor, Rooted<Value>& cap, Rooted<Value>& resolveFn) {
    if (rtIsPromiseConstructor(ctor.get())) return true;
    return rtRejectCapabilityOnThrow(cap, [&] {
        Rooted<Value> key{rtMakeString("resolve")};
        resolveFn.set(Value(bronze_elem_get(ctor.get().rawBits(), key.get().rawBits())));
        if (!isCallable(resolveFn.get())) rtThrowTypeError("Promise resolve is not a function");
    });
}

Value resolveElement(Rooted<Value>& ctor, Rooted<Value>& resolveFn, Rooted<Value>& item) {
    if (resolveFn.get().isUndefined()) return rtPromiseResolveValue(item);
    const uint64_t one[1] = {item.get().rawBits()};
    return Value(bronze_dynamic_call(resolveFn.get().rawBits(), ctor.get().rawBits(), 1, one));
}

// One of the capability's two functions, as a value to hand to `then`: the one
// its constructor gave, or for %Promise%, which gives none, one made here.
Value capabilityFunction(Rooted<Value>& cap, bool reject) {
    const Value given = cap.get().asObject<ObjectHeader>()->internalSlot(
        reject ? CapabilitySlot::Reject : CapabilitySlot::Resolve);
    if (isCallable(given)) return given;
    return rtMakeNativeClosure(reject ? capReject : capResolve, cap, 1);
}

// `ctor` is the combinator's `this` (27.2.4.1 step 1: "Let C be the this
// value"), so `MyPromise.all([...])` answers a MyPromise and every element is
// adopted through C's own `resolve`.
uint64_t runCombinator(Rooted<Value>& ctor, uint32_t argc, const uint64_t* argv,
                       uint32_t kind) {
    RootedArgs args{argc, argv};
    Rooted<Value> source{args[0]};
    Rooted<Value> cap{rtNewPromiseCapability(ctor)};
    Rooted<Value> resolveFn{Value::fromUndefined()};
    if (!readPromiseResolve(ctor, cap, resolveFn)) return rtCapabilityPromise(cap.get()).rawBits();
    // The side of an element that settles the whole at once.
    Rooted<Value> passThrough{kind == kAllSettled ? Value::fromUndefined()
                                                  : capabilityFunction(cap, /*reject=*/kind == kAll)};
    Rooted<Value> values{Value(bronze_create_array(0))};
    Rooted<Value> shared{makeEnvObject(SharedSlot::kCount)};
    {
        ObjectHeader* env = shared.get().asObject<ObjectHeader>();
        env->setInternalSlot(SharedSlot::Capability, cap.get());
        env->setInternalSlot(SharedSlot::Values, values.get());
        // Starts at 1 and the driver decrements once after the loop
        // (27.2.4.1.2): the extra count is what keeps an already-settled
        // element from finishing the combinator while iteration is mid-walk.
        env->setInternalSlot(SharedSlot::Remaining, Value::fromDouble(1));
        env->setInternalSlot(SharedSlot::Kind, Value::fromDouble(kind));
    }

    Rooted<Value> rec{Value::fromUndefined()};
    if (!rtRejectCapabilityOnThrow(
            cap, [&] { rec.set(rtOpenIterator(source.get())); })) {
        return rtCapabilityPromise(cap.get()).rawBits();
    }
    const bool walked = rejectAndCloseOnThrow(cap, rec, [&] {
        double index = 0;
        while (bronze_iter_step(rec.get().rawBits())) {
            Rooted<Value> item{Value(bronze_iter_value(rec.get().rawBits()))};
            Rooted<Value> undef{Value::fromUndefined()};
            bronze_array_append(values.get().rawBits(), undef.get().rawBits());
            Rooted<Value> p{resolveElement(ctor, resolveFn, item)};
            Rooted<Value> element{makeEnvObject(ElementSlot::kCount)};
            element.get().asObject<ObjectHeader>()->setInternalSlot(ElementSlot::Shared,
                                                                    shared.get());
            element.get().asObject<ObjectHeader>()->setInternalSlot(ElementSlot::Index,
                                                                    Value::fromDouble(index));
            Rooted<Value> onF{Value::fromUndefined()};
            Rooted<Value> onR{Value::fromUndefined()};
            switch (kind) {
                case kAll:
                    onF.set(rtMakeNativeClosure(allOnFulfilled, element, 1));
                    onR.set(passThrough.get());
                    break;
                case kAllSettled:
                    onF.set(rtMakeNativeClosure(settledOnFulfilled, element, 1));
                    onR.set(rtMakeNativeClosure(settledOnRejected, element, 1));
                    break;
                default:  // kAny
                    onF.set(passThrough.get());
                    onR.set(rtMakeNativeClosure(anyOnRejected, element, 1));
                    break;
            }
            // Counted before `then`, which may settle the element at once.
            shared.get().asObject<ObjectHeader>()->setInternalSlot(
                SharedSlot::Remaining, Value::fromDouble(sharedRemaining(shared.get()) + 1));
            subscribeThen(p, onF, onR);
            index += 1;
        }
    });
    // The finish calls the capability's own function, whose throw is a
    // rejection too (the iterator is done, so nothing is closed).
    if (walked) rtRejectCapabilityOnThrow(cap, [&] { combinatorDecrement(shared); });
    return rtCapabilityPromise(cap.get()).rawBits();
}

// ---- the statics ------------------------------------------------------------

// 27.2.4.7: `this` is the constructor the result is built through, which is
// the hook that makes `MyPromise.resolve(1)` a MyPromise.
uint64_t staticResolve(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> ctor{Value(thisBits)};
    Rooted<Value> v{args[0]};
    if (!requirePromiseReceiver(ctor.get(), "resolve")) return Value::fromUndefined().rawBits();
    return rtPromiseResolveWith(ctor, v).rawBits();
}

uint64_t staticReject(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> ctor{Value(thisBits)};
    Rooted<Value> reason{args[0]};
    if (!requirePromiseReceiver(ctor.get(), "reject")) return Value::fromUndefined().rawBits();
    Rooted<Value> cap{rtNewPromiseCapability(ctor)};
    // No pass-through here, unlike `resolve`: 27.2.4.6 always mints a new
    // rejected promise, even for a promise argument.
    rtSettleCapability(cap, reason, /*reject=*/true);
    return rtCapabilityPromise(cap.get()).rawBits();
}

uint64_t staticAll(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> ctor{Value(thisBits)};
    if (!requirePromiseReceiver(ctor.get(), "all")) return Value::fromUndefined().rawBits();
    return runCombinator(ctor, argc, argv, kAll);
}

uint64_t staticAllSettled(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> ctor{Value(thisBits)};
    if (!requirePromiseReceiver(ctor.get(), "allSettled")) return Value::fromUndefined().rawBits();
    return runCombinator(ctor, argc, argv, kAllSettled);
}

uint64_t staticAny(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> ctor{Value(thisBits)};
    if (!requirePromiseReceiver(ctor.get(), "any")) return Value::fromUndefined().rawBits();
    return runCombinator(ctor, argc, argv, kAny);
}

uint64_t staticRace(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> ctor{Value(thisBits)};
    Rooted<Value> source{args[0]};
    if (!requirePromiseReceiver(ctor.get(), "race")) return Value::fromUndefined().rawBits();
    Rooted<Value> cap{rtNewPromiseCapability(ctor)};
    Rooted<Value> resolveFn{Value::fromUndefined()};
    if (!readPromiseResolve(ctor, cap, resolveFn)) return rtCapabilityPromise(cap.get()).rawBits();
    Rooted<Value> rec{Value::fromUndefined()};
    if (!rtRejectCapabilityOnThrow(
            cap, [&] { rec.set(rtOpenIterator(source.get())); })) {
        return rtCapabilityPromise(cap.get()).rawBits();
    }
    rejectAndCloseOnThrow(cap, rec, [&] {
        // 27.2.4.5.1 hands each element the SAME resolving pair.
        Rooted<Value> onF{Value::fromUndefined()};
        Rooted<Value> onR{Value::fromUndefined()};
        while (bronze_iter_step(rec.get().rawBits())) {
            Rooted<Value> item{Value(bronze_iter_value(rec.get().rawBits()))};
            Rooted<Value> p{resolveElement(ctor, resolveFn, item)};
            if (rtIsUntouchedPromise(p.get())) {
                // The pass-through form: absent handlers with the capability,
                // so every element's settle tries to settle the capability
                // directly and the latch keeps the first.
                Rooted<Value> noHandler{Value::fromUndefined()};
                rtPerformPromiseThen(p, noHandler, noHandler, cap);
                continue;
            }
            if (onF.get().isUndefined()) {
                onF.set(capabilityFunction(cap, /*reject=*/false));
                onR.set(capabilityFunction(cap, /*reject=*/true));
            }
            invokeThen(p, onF, onR);
        }
    });
    return rtCapabilityPromise(cap.get()).rawBits();
}

// 27.2.4.8 Promise.withResolvers(). One capability, handed out as an object
// instead of being hidden inside an executor — which is the whole point of the
// member: `const {promise, resolve} = Promise.withResolvers()` settles a
// promise from OUTSIDE the closure the constructor form forces you to write in.
//
// The two functions are built here rather than read off the capability record
// because for %Promise% the record's function slots are deliberately EMPTY
// (promise.h says why: `rtSettleCapability` goes through the promise's own
// latch, and per-`then` resolving functions would buy nothing observable).
// Nothing observed them before this member; `withResolvers` hands them to the
// program, so on the intrinsic path they have to exist as real function
// objects, and they are exactly the pair the executor form is given.
//
// The three properties are ORDINARY data properties — enumerable, writable,
// configurable — because 27.2.4.8 steps 4-6 are CreateDataPropertyOrThrow and
// not the non-enumerable definition every intrinsic's own members get. So
// `Object.keys(Promise.withResolvers())` really is ["promise","resolve","reject"].
uint64_t staticWithResolvers(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> ctor{Value(thisBits)};
    // Step 2's NewPromiseCapability(C) requires IsConstructor(C). A detached
    // `const f = Promise.withResolvers; f()` arrives with no receiver at all,
    // and `rtNewPromiseCapability` reads `undefined` as "the intrinsic" — which
    // would answer a promise for a call the language refuses.
    if (!ctor.get().isObject()) {
        return rtThrowTypeError("Promise.withResolvers called on a value that is not a "
                                "constructor")
            .rawBits();
    }
    Rooted<Value> cap{rtNewPromiseCapability(ctor)};
    Rooted<Value> promise{rtCapabilityPromise(cap.get())};
    Rooted<Value> resolveFn{
        cap.get().asObject<ObjectHeader>()->internalSlot(CapabilitySlot::Resolve)};
    Rooted<Value> rejectFn{
        cap.get().asObject<ObjectHeader>()->internalSlot(CapabilitySlot::Reject)};
    if (!isCallable(resolveFn.get())) resolveFn.set(rtMakeResolvingFunction(promise, false));
    if (!isCallable(rejectFn.get())) rejectFn.set(rtMakeResolvingFunction(promise, true));

    Rooted<Value> out{Value(bronze_create_object())};
    struct Entry {
        const char* key;
        Rooted<Value>* value;
    };
    const Entry entries[] = {
        {"promise", &promise}, {"resolve", &resolveFn}, {"reject", &rejectFn}};
    for (const Entry& e : entries) {
        Rooted<Value> key{rtMakeString(e.key)};
        out.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, *e.value);
    }
    return out.get().rawBits();
}

// 27.2.4.7 Promise.try(f, ...args): `f` is called SYNCHRONOUSLY, before this
// returns, and whatever it does is captured into a promise — a return value
// fulfils (a thenable is adopted), a throw rejects. Step 4 is
// `Completion(Call(f, undefined, args))`, so a non-callable `f` takes the
// same path as a throwing one: the TypeError `Call` raises is captured, and
// `Promise.try(5)` rejects rather than throwing.
//
// The constructor runs once, after `f`: for the rejected promise, or in
// PromiseResolve for the answer.
uint64_t staticTry(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> ctor{Value(thisBits)};
    if (!ctor.get().isObject()) {
        return rtThrowTypeError("Promise.try called on a value that is not a constructor")
            .rawBits();
    }
    Rooted<Value> fn{args[0]};
    Rooted<Value> receiver{Value::fromUndefined()};
    // The trailing arguments, read from the rooted block: the collector keeps
    // those slots current.
    const uint32_t rest = argc > 0 ? argc - 1 : 0;
    const uint64_t* restArgv = rest > 0 ? reinterpret_cast<const uint64_t*>(args.data() + 1)
                                        : nullptr;
    Rooted<Value> result{Value::fromUndefined()};
    Value thrown;
    if (rtTryCatch(
            [&] {
                result.set(Value(bronze_dynamic_call(fn.get().rawBits(), receiver.get().rawBits(), rest, restArgv)));
            },
            thrown)) {
        Rooted<Value> reason{thrown};
        Rooted<Value> cap{rtNewPromiseCapability(ctor)};
        rtSettleCapability(cap, reason, /*reject=*/true);
        return rtCapabilityPromise(cap.get()).rawBits();
    }
    // PromiseResolve(C, result): a promise of this constructor is itself.
    const uint64_t resolved[1] = {result.get().rawBits()};
    return staticResolve(0, ctor.get().rawBits(), 1, resolved);
}

// ---- building the intrinsics ------------------------------------------------

void ensurePromiseIntrinsics() {
    (void)rtHeap();
    if (g_promiseProto.isObject()) return;
    ensurePromiseRoots();

    // The prototype, with its [[Prototype]] named: 27.2.3.1 says
    // `Promise.prototype`'s is `Object.prototype`, and the chain-end fallback
    // does not stand in for it here. That fallback is a step the property path
    // takes for receivers whose members come from a TABLE beside the value; a
    // promise is an ordinary object, so its walk ended at null and
    // `Promise.resolve(1).hasOwnProperty` was `undefined`.
    Rooted<Value> parent{rtObjectPrototype()};
    ObjectHeader* protoObj =
        ObjectHeader::create(rtHeap(), rtArena(), rtNewRootShape(parent.get()));
    protoObj->header.flags = HeapKind::Plain;
    Rooted<Value> proto{Value::fromObject(protoObj)};

    // 27.2.5.5: @@toStringTag is "Promise", non-enumerable.
    rtDefineToStringTag(proto, "Promise");

    // 27.2.5.4, 27.2.5.1, 27.2.5.3, with the spec's lengths.
    const NativeMethod methods[] = {
        {"then", promiseThen, 2, 2, "Promise.then"},
        {"catch", promiseCatch, 1, 1, "Promise.catch"},
        {"finally", promiseFinally, 1, 1, "Promise.finally"},
    };
    rtDefineMethods(proto, methods, 3);

    // 27.2.3: `Promise` has length 1 (the executor).
    Rooted<Value> ctor{rtNativeFunction(promiseConstructorBody, 1, "Promise", 1)};
    rtEnsureFunctionProperties(ctor);
    Rooted<Value> props{ctor.get()};
    // 27.2.4's function properties, non-enumerable like every intrinsic's.
    const NativeMethod statics[] = {
        {"resolve", staticResolve, 1, 1}, {"reject", staticReject, 1, 1},
        {"all", staticAll, 1, 1},         {"allSettled", staticAllSettled, 1, 1},
        {"race", staticRace, 1, 1},       {"any", staticAny, 1, 1},
        {"withResolvers", staticWithResolvers, 0, 0},
        {"try", staticTry, 1, 1},
    };
    for (const NativeMethod& s : statics) {
        Rooted<Value> key{rtMakeString(s.name)};
        Rooted<Value> val{rtNativeFunction(s.code, s.arity, s.name, s.length)};
        // DEFINED rather than assigned, and non-enumerable, for the reason
        // rtInstallNumberStatics gives about every intrinsic's statics:
        // `Object.keys(Promise)` is `[]`. The properties object is re-derived
        // through its root each turn, because both lines above allocate.
        props.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, val, nullptr,
                                                      /*enumerable=*/false,
                                                      /*defineOwn=*/true);
        if (std::strcmp(s.name, "try") == 0) {
            rtRegisterReplaceableBuiltin(props.get(), "try", ReplaceableBuiltin::PromiseTry,
                                         val.get());
        }
    }

    // 27.2.4.6 `get [Symbol.species]`.
    rtDefineSpeciesGetter(ctor);

    // 27.2.5.2: the back-pointer, a DEFINITION so it does not write through.
    Rooted<Value> ctorKey{rtMakeString("constructor")};
    proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), ctorKey, ctor,
                                                  /*ic=*/nullptr, /*enumerable=*/false,
                                                  /*defineOwn=*/true);

    FunctionHeader* fn = ctor.get().asObject<FunctionHeader>();
    fn->prototype = proto.get();
    fn->instance_shape = rtNewRootShape(proto.get());
    g_instanceShape = fn->instance_shape;
    g_promiseCtor = ctor.get();
    g_promiseProto = proto.get();
}

}  // namespace

Value rtPromisePrototype() {
    ensurePromiseIntrinsics();
    return g_promiseProto;
}

Shape* rtPromiseInstanceShape() {
    ensurePromiseIntrinsics();
    return g_instanceShape;
}

Value rtPromiseConstructor(const std::string& name) {
    if (name != "Promise") return Value::fromUndefined();
    ensurePromiseIntrinsics();
    return g_promiseCtor;
}

bool rtIsPromiseConstructor(Value fn) {
    return g_promiseCtor.isObject() && fn.rawBits() == g_promiseCtor.rawBits();
}

}  // namespace bronze::runtime
