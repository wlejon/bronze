// Internal runtime helpers for ES2026 `using` and `await using` lexical
// disposal scopes (ECMA-262 7.5.4 AddDisposableResource, 7.5.6 DisposeResources).
//
// Deliberately bypasses user-visible `DisposableStack.prototype` and
// `AsyncDisposableStack.prototype` so prototype mutations cannot interfere
// with statement-level resource management.

#include <cstdint>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

constexpr double kScopeSync = 0.0;              // sync [Symbol.dispose].call(v)
constexpr double kScopeAsync = 1.0;             // async [Symbol.asyncDispose].call(v), await result
constexpr double kScopeAsyncSyncFallback = 2.0; // sync [Symbol.dispose].call(v), ignore result, await undefined

namespace ScopeSlot {
enum : uint32_t { Values = 0, Callbacks = 1, Kinds = 2, NeedsAwait = 3, kCount = 4 };
}

namespace AsyncStepSlot {
enum : uint32_t {
    Values = 0,
    Callbacks = 1,
    Kinds = 2,
    Index = 3,
    HasErr = 4,
    PrevErr = 5,
    Cap = 6,
    NeedsAwait = 7,
    HasAwaited = 8,
    kCount = 9
};
}

void recordSuppressedError(Rooted<Value>& env, Rooted<Value>& newErr) {
    auto* eo = env.get().asObject<ObjectHeader>();
    if (!eo->internalSlot(AsyncStepSlot::HasErr).asBool()) {
        eo->setInternalSlot(AsyncStepSlot::HasErr, Value::fromBool(true));
        eo->setInternalSlot(AsyncStepSlot::PrevErr, newErr.get());
    } else {
        Rooted<Value> prev{eo->internalSlot(AsyncStepSlot::PrevErr)};
        Rooted<Value> sup{rtNewSuppressedError(newErr, prev, "An error was suppressed during disposal")};
        env.get().asObject<ObjectHeader>()->setInternalSlot(AsyncStepSlot::PrevErr, sup.get());
    }
}

void stepScopeAsyncDispose(Rooted<Value>& env);

uint64_t scopeAsyncOnFulfilled(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> env{Value(envBits)};
    stepScopeAsyncDispose(env);
    return Value::fromUndefined().rawBits();
}

uint64_t scopeAsyncOnRejected(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> env{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> newErr{argc > 0 ? args[0] : Value::fromUndefined()};
    recordSuppressedError(env, newErr);
    stepScopeAsyncDispose(env);
    return Value::fromUndefined().rawBits();
}

void stepScopeAsyncDispose(Rooted<Value>& env) {
    while (true) {
        auto* o = env.get().asObject<ObjectHeader>();
        const uint32_t idx = static_cast<uint32_t>(o->internalSlot(AsyncStepSlot::Index).asNumber());
        if (idx == 0) {
            if (o->internalSlot(AsyncStepSlot::NeedsAwait).asBool() &&
                !o->internalSlot(AsyncStepSlot::HasAwaited).asBool()) {
                o->setInternalSlot(AsyncStepSlot::NeedsAwait, Value::fromBool(false));
                o->setInternalSlot(AsyncStepSlot::HasAwaited, Value::fromBool(true));
                Rooted<Value> undef{Value::fromUndefined()};
                Rooted<Value> p{rtPromiseResolveValue(undef)};
                Rooted<Value> onFul{rtMakeNativeClosure(scopeAsyncOnFulfilled, env, 1)};
                Rooted<Value> onRej{rtMakeNativeClosure(scopeAsyncOnRejected, env, 1)};
                Rooted<Value> noCap{Value::fromUndefined()};
                rtPerformPromiseThen(p, onFul, onRej, noCap);
                return;
            }
            Rooted<Value> cap{o->internalSlot(AsyncStepSlot::Cap)};
            if (o->internalSlot(AsyncStepSlot::HasErr).asBool()) {
                Rooted<Value> err{o->internalSlot(AsyncStepSlot::PrevErr)};
                rtSettleCapability(cap, err, /*reject=*/true);
            } else {
                Rooted<Value> undef{Value::fromUndefined()};
                rtSettleCapability(cap, undef, /*reject=*/false);
            }
            return;
        }
        const uint32_t cur = idx - 1;
        o->setInternalSlot(AsyncStepSlot::Index, Value::fromDouble(static_cast<double>(cur)));
        Rooted<Value> vals{o->internalSlot(AsyncStepSlot::Values)};
        Rooted<Value> cbs{o->internalSlot(AsyncStepSlot::Callbacks)};
        Rooted<Value> kinds{o->internalSlot(AsyncStepSlot::Kinds)};
        Rooted<Value> v{vals.get().asObject<ArrayHeader>()->getElem(cur)};
        Rooted<Value> cb{cbs.get().asObject<ArrayHeader>()->getElem(cur)};
        const double kind = kinds.get().asObject<ArrayHeader>()->getElem(cur).asNumber();

        Rooted<Value> result{Value::fromUndefined()};
        Value caught;
        if (rtTryCatch(
                [&] {
                    if (kind == kScopeAsync) {
                        result.set(Value(bronze_dynamic_call(cb.get().rawBits(), v.get().rawBits(), 0, nullptr)));
                    } else {
                        (void)bronze_dynamic_call(cb.get().rawBits(), v.get().rawBits(), 0, nullptr);
                    }
                },
                caught)) {
            Rooted<Value> newErr{caught};
            recordSuppressedError(env, newErr);
            continue;
        }

        if (kind == kScopeSync) continue;

        env.get().asObject<ObjectHeader>()->setInternalSlot(AsyncStepSlot::HasAwaited, Value::fromBool(true));
        Rooted<Value> p{rtPromiseResolveValue(result)};
        Rooted<Value> onFul{rtMakeNativeClosure(scopeAsyncOnFulfilled, env, 1)};
        Rooted<Value> onRej{rtMakeNativeClosure(scopeAsyncOnRejected, env, 1)};
        Rooted<Value> noCap{Value::fromUndefined()};
        rtPerformPromiseThen(p, onFul, onRej, noCap);
        return;
    }
}

Value makeRejectedPromise(Rooted<Value>& reason) {
    Rooted<Value> p{rtNewPromise()};
    rtRejectPromise(p, reason);
    return p.get();
}

}  // namespace

}  // namespace bronze::runtime

extern "C" {

using namespace bronze;
using namespace bronze::runtime;

uint64_t bronze_dispose_open(void) {
    Rooted<Value> vals{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> cbs{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> kinds{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    ObjectHeader* scope =
        ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(), rtPlainObjectShape(), ScopeSlot::kCount);
    scope->header.flags = HeapKind::Plain;
    scope->setInternalSlot(ScopeSlot::Values, vals.get());
    scope->setInternalSlot(ScopeSlot::Callbacks, cbs.get());
    scope->setInternalSlot(ScopeSlot::Kinds, kinds.get());
    scope->setInternalSlot(ScopeSlot::NeedsAwait, Value::fromBool(false));
    return Value::fromObject(scope).rawBits();
}

void bronze_dispose_add(uint64_t scopeBits, uint64_t valBits, bool isAsync) {
    Rooted<Value> scope{Value(scopeBits)};
    Rooted<Value> val{Value(valBits)};
    if (val.get().isNull() || val.get().isUndefined()) {
        if (isAsync) {
            scope.get().asObject<ObjectHeader>()->setInternalSlot(ScopeSlot::NeedsAwait, Value::fromBool(true));
        }
        return;
    }
    if (!val.get().isObject()) {
        rtThrowTypeError("Using declaration value must be an object, null, or undefined");
    }
    Rooted<Value> method{Value::fromUndefined()};
    double kind = kScopeSync;
    if (isAsync) {
        Rooted<Value> asyncSym{Value::fromSymbol(rtSymbolAsyncDispose())};
        method.set(Value(bronze_elem_get(val.get().rawBits(), asyncSym.get().rawBits())));
        if (method.get().isUndefined() || method.get().isNull()) {
            Rooted<Value> syncSym{Value::fromSymbol(rtSymbolDispose())};
            method.set(Value(bronze_elem_get(val.get().rawBits(), syncSym.get().rawBits())));
            kind = kScopeAsyncSyncFallback;
        } else {
            kind = kScopeAsync;
        }
    } else {
        Rooted<Value> syncSym{Value::fromSymbol(rtSymbolDispose())};
        method.set(Value(bronze_elem_get(val.get().rawBits(), syncSym.get().rawBits())));
        kind = kScopeSync;
    }
    if (!rtIsCallableValue(method.get())) {
        rtThrowTypeError(isAsync ? "Value has no callable [Symbol.asyncDispose] or [Symbol.dispose] method"
                                 : "Value has no callable [Symbol.dispose] method");
    }
    Rooted<Value> vals{scope.get().asObject<ObjectHeader>()->internalSlot(ScopeSlot::Values)};
    Rooted<Value> cbs{scope.get().asObject<ObjectHeader>()->internalSlot(ScopeSlot::Callbacks)};
    Rooted<Value> kinds{scope.get().asObject<ObjectHeader>()->internalSlot(ScopeSlot::Kinds)};
    Rooted<Value> kVal{Value::fromDouble(kind)};
    bronze_array_append(vals.get().rawBits(), val.get().rawBits());
    bronze_array_append(cbs.get().rawBits(), method.get().rawBits());
    bronze_array_append(kinds.get().rawBits(), kVal.get().rawBits());
}

void bronze_dispose_sync(uint64_t scopeBits, uint64_t errBits, bool hasErr) {
    Rooted<Value> scope{Value(scopeBits)};
    Rooted<Value> prevErr{hasErr ? Value(errBits) : Value::fromUndefined()};
    Rooted<Value> vals{scope.get().asObject<ObjectHeader>()->internalSlot(ScopeSlot::Values)};
    Rooted<Value> cbs{scope.get().asObject<ObjectHeader>()->internalSlot(ScopeSlot::Callbacks)};
    Rooted<Value> empty1{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> empty2{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> empty3{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    auto* hdr = scope.get().asObject<ObjectHeader>();
    hdr->setInternalSlot(ScopeSlot::Values, empty1.get());
    hdr->setInternalSlot(ScopeSlot::Callbacks, empty2.get());
    hdr->setInternalSlot(ScopeSlot::Kinds, empty3.get());
    hdr->setInternalSlot(ScopeSlot::NeedsAwait, Value::fromBool(false));

    const uint32_t count = cbs.get().asObject<ArrayHeader>()->length;
    for (uint32_t rev = count; rev > 0; --rev) {
        const uint32_t i = rev - 1;
        Rooted<Value> v{vals.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> cb{cbs.get().asObject<ArrayHeader>()->getElem(i)};
        Value caught;
        if (rtTryCatch(
                [&] { (void)bronze_dynamic_call(cb.get().rawBits(), v.get().rawBits(), 0, nullptr); },
                caught)) {
            Rooted<Value> newErr{caught};
            if (!hasErr) {
                prevErr.set(newErr.get());
                hasErr = true;
            } else {
                prevErr.set(rtNewSuppressedError(newErr, prevErr, "An error was suppressed during disposal"));
            }
        }
    }
    if (hasErr) rtThrow(prevErr.get());
}

uint64_t bronze_dispose_async(uint64_t scopeBits, uint64_t errBits, bool hasErr) {
    Rooted<Value> scope{Value(scopeBits)};
    Rooted<Value> prevErr{hasErr ? Value(errBits) : Value::fromUndefined()};
    Rooted<Value> vals{scope.get().asObject<ObjectHeader>()->internalSlot(ScopeSlot::Values)};
    Rooted<Value> cbs{scope.get().asObject<ObjectHeader>()->internalSlot(ScopeSlot::Callbacks)};
    Rooted<Value> kinds{scope.get().asObject<ObjectHeader>()->internalSlot(ScopeSlot::Kinds)};
    const bool needsAwait = scope.get().asObject<ObjectHeader>()->internalSlot(ScopeSlot::NeedsAwait).asBool();

    Rooted<Value> empty1{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> empty2{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> empty3{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    auto* hdr = scope.get().asObject<ObjectHeader>();
    hdr->setInternalSlot(ScopeSlot::Values, empty1.get());
    hdr->setInternalSlot(ScopeSlot::Callbacks, empty2.get());
    hdr->setInternalSlot(ScopeSlot::Kinds, empty3.get());
    hdr->setInternalSlot(ScopeSlot::NeedsAwait, Value::fromBool(false));

    const uint32_t count = cbs.get().asObject<ArrayHeader>()->length;
    if (count == 0) {
        if (!needsAwait) {
            if (hasErr) rtThrow(prevErr.get());
            return Value::fromUndefined().rawBits();
        }
        if (hasErr) return makeRejectedPromise(prevErr).rawBits();
        Rooted<Value> undef{Value::fromUndefined()};
        return rtPromiseResolveValue(undef).rawBits();
    }

    // Fast exact 1-tick path for a single resource in scope so `await` in the
    // caller performs the single ES2026 Await tick with no extra promise hop.
    if (count == 1) {
        Rooted<Value> v{vals.get().asObject<ArrayHeader>()->getElem(0)};
        Rooted<Value> cb{cbs.get().asObject<ArrayHeader>()->getElem(0)};
        const double kind = kinds.get().asObject<ArrayHeader>()->getElem(0).asNumber();
        if (kind == kScopeSync || kind == kScopeAsyncSyncFallback) {
            Value caught;
            if (rtTryCatch(
                    [&] { (void)bronze_dynamic_call(cb.get().rawBits(), v.get().rawBits(), 0, nullptr); },
                    caught)) {
                Rooted<Value> newErr{caught};
                if (!hasErr) {
                    prevErr.set(newErr.get());
                    hasErr = true;
                } else {
                    prevErr.set(rtNewSuppressedError(newErr, prevErr, "An error was suppressed during disposal"));
                }
            }
            if (kind == kScopeSync && !needsAwait) {
                if (hasErr) rtThrow(prevErr.get());
                return Value::fromUndefined().rawBits();
            }
            if (hasErr) return makeRejectedPromise(prevErr).rawBits();
            Rooted<Value> undef{Value::fromUndefined()};
            return rtPromiseResolveValue(undef).rawBits();
        }
        if (!hasErr) {
            Rooted<Value> result{Value::fromUndefined()};
            Value caught;
            if (rtTryCatch(
                    [&] {
                        result.set(Value(bronze_dynamic_call(cb.get().rawBits(), v.get().rawBits(), 0, nullptr)));
                    },
                    caught)) {
                rtThrow(caught);
            }
            return rtPromiseResolveValue(result).rawBits();
        }
    }

    Rooted<Value> cap{rtNewPromiseCapabilityForIntrinsic()};
    ObjectHeader* envObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtPlainObjectShape(), AsyncStepSlot::kCount);
    envObj->header.flags = HeapKind::Plain;
    envObj->setInternalSlot(AsyncStepSlot::Values, vals.get());
    envObj->setInternalSlot(AsyncStepSlot::Callbacks, cbs.get());
    envObj->setInternalSlot(AsyncStepSlot::Kinds, kinds.get());
    envObj->setInternalSlot(AsyncStepSlot::Index, Value::fromDouble(static_cast<double>(count)));
    envObj->setInternalSlot(AsyncStepSlot::HasErr, Value::fromBool(hasErr));
    envObj->setInternalSlot(AsyncStepSlot::PrevErr, prevErr.get());
    envObj->setInternalSlot(AsyncStepSlot::Cap, cap.get());
    envObj->setInternalSlot(AsyncStepSlot::NeedsAwait, Value::fromBool(needsAwait));
    envObj->setInternalSlot(AsyncStepSlot::HasAwaited, Value::fromBool(false));
    Rooted<Value> env{Value::fromObject(envObj)};
    stepScopeAsyncDispose(env);
    return rtCapabilityPromise(cap.get()).rawBits();
}

}  // extern "C"
