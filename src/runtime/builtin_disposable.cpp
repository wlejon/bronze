// Explicit Resource Management (ES2026): `DisposableStack` and `AsyncDisposableStack`.

#include <cstdint>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/native_base.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

constexpr double kBrandDisposableStack = 9007199254740970.0;
constexpr double kBrandAsyncDisposableStack = 9007199254740971.0;

// Disposal entry kind stored in `Kinds` parallel array.
constexpr double kKindUse = 0.0;             // method.call(value)
constexpr double kKindAdopt = 1.0;           // onDispose(value)
constexpr double kKindDefer = 2.0;           // onDispose()
constexpr double kKindUseSyncFallback = 3.0; // sync [Symbol.dispose].call(value), ignore return value

namespace DsSlot {
enum : uint32_t { Brand = 0, Disposed = 1, Values = 2, Callbacks = 3, Kinds = 4, kCount = 5 };
}

struct DisposableIntrinsics {
    Value syncCtor = Value::fromUndefined();
    Value syncProto = Value::fromUndefined();
    Value asyncCtor = Value::fromUndefined();
    Value asyncProto = Value::fromUndefined();
};

thread_local DisposableIntrinsics g_disp;
thread_local bool g_dispRootsRegistered = false;

void ensureDisposableRoots() {
    if (g_dispRootsRegistered) return;
    g_dispRootsRegistered = true;
    rtHeap().add_root_source([](const Heap::RootVisitor& visit) {
        visit(g_disp.syncCtor);
        visit(g_disp.syncProto);
        visit(g_disp.asyncCtor);
        visit(g_disp.asyncProto);
    });
}

bool hasStackBrand(Value v, double brand) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == DsSlot::kCount &&
           o->internalSlot(DsSlot::Brand).rawBits() == Value::fromDouble(brand).rawBits();
}

Value createStackInstance(Shape* shape, double brand) {
    Rooted<Value> vals{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> cbs{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> kinds{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    ObjectHeader* inst =
        ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(), shape, DsSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    inst->setInternalSlot(DsSlot::Brand, Value::fromDouble(brand));
    inst->setInternalSlot(DsSlot::Disposed, Value::fromBool(false));
    inst->setInternalSlot(DsSlot::Values, vals.get());
    inst->setInternalSlot(DsSlot::Callbacks, cbs.get());
    inst->setInternalSlot(DsSlot::Kinds, kinds.get());
    return Value::fromObject(inst);
}

void pushDisposer(Rooted<Value>& stack, Rooted<Value>& val, Rooted<Value>& cb, double kind) {
    Rooted<Value> vals{stack.get().asObject<ObjectHeader>()->internalSlot(DsSlot::Values)};
    Rooted<Value> cbs{stack.get().asObject<ObjectHeader>()->internalSlot(DsSlot::Callbacks)};
    Rooted<Value> kinds{stack.get().asObject<ObjectHeader>()->internalSlot(DsSlot::Kinds)};
    Rooted<Value> kVal{Value::fromDouble(kind)};
    bronze_array_append(vals.get().rawBits(), val.get().rawBits());
    bronze_array_append(cbs.get().rawBits(), cb.get().rawBits());
    bronze_array_append(kinds.get().rawBits(), kVal.get().rawBits());
}

void requireNotDisposed(Rooted<Value>& stack, const char* where) {
    if (stack.get().asObject<ObjectHeader>()->internalSlot(DsSlot::Disposed).asBool()) {
        rtThrowReferenceError(std::string(where) + ": DisposableStack is already disposed");
    }
}

// --- DisposableStack ---------------------------------------------------------

bool isValidConstructThis(Value recv, Value targetProto) noexcept {
    if (!recv.isObject() || recv.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
        return false;
    }
    const auto* obj = recv.asObject<ObjectHeader>();
    if (obj->internalSlotCount() != 0) return false;
    Value cur = (obj->shape && obj->shape->root) ? obj->shape->root->prototype : Value::fromNull();
    while (cur.isObject()) {
        if (cur.rawBits() == targetProto.rawBits()) return true;
        if (cur.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) break;
        const auto* po = cur.asObject<ObjectHeader>();
        cur = (po->shape && po->shape->root) ? po->shape->root->prototype : Value::fromNull();
    }
    return false;
}

uint64_t dsCtorImpl(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> recv{Value(thisBits)};
    if (!isValidConstructThis(recv.get(), g_disp.syncProto)) {
        return rtThrowTypeError("Constructor DisposableStack requires 'new'").rawBits();
    }
    Shape* shape = g_disp.syncCtor.asObject<FunctionHeader>()->instance_shape;
    if (recv.get().isObject() && recv.get().asObject<HeapObjectHeader>()->flags == HeapKind::Plain) {
        if (Shape* s = recv.get().asObject<ObjectHeader>()->shape) {
            if (s->root && s->root->prototype.isObject() &&
                s->root->prototype.rawBits() != g_disp.syncProto.rawBits()) {
                shape = rtRootShapeForPrototype(s->root->prototype);
            }
        }
    }
    return createStackInstance(shape, kBrandDisposableStack).rawBits();
}

uint64_t dsDisposedGetter(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    if (!hasStackBrand(Value(thisBits), kBrandDisposableStack)) {
        return rtThrowTypeError("DisposableStack.prototype.disposed called on incompatible receiver")
            .rawBits();
    }
    return Value(thisBits).asObject<ObjectHeader>()->internalSlot(DsSlot::Disposed).rawBits();
}

uint64_t dsUse(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!hasStackBrand(self.get(), kBrandDisposableStack)) {
        return rtThrowTypeError("DisposableStack.prototype.use called on incompatible receiver").rawBits();
    }
    requireNotDisposed(self, "DisposableStack.prototype.use");
    RootedArgs args{argc, argv};
    Rooted<Value> val{argc > 0 ? args[0] : Value::fromUndefined()};
    if (val.get().isNull() || val.get().isUndefined()) return val.get().rawBits();
    if (!val.get().isObject()) {
        return rtThrowTypeError("DisposableStack.prototype.use: value must be an object, null, or undefined")
            .rawBits();
    }
    Rooted<Value> sym{Value::fromSymbol(rtSymbolDispose())};
    Rooted<Value> method{Value(bronze_elem_get(val.get().rawBits(), sym.get().rawBits()))};
    if (!rtIsCallableValue(method.get())) {
        return rtThrowTypeError("DisposableStack.prototype.use: value[Symbol.dispose] is not a function")
            .rawBits();
    }
    pushDisposer(self, val, method, kKindUse);
    return val.get().rawBits();
}

uint64_t dsAdopt(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!hasStackBrand(self.get(), kBrandDisposableStack)) {
        return rtThrowTypeError("DisposableStack.prototype.adopt called on incompatible receiver")
            .rawBits();
    }
    requireNotDisposed(self, "DisposableStack.prototype.adopt");
    RootedArgs args{argc, argv};
    Rooted<Value> val{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> cb{argc > 1 ? args[1] : Value::fromUndefined()};
    if (!rtIsCallableValue(cb.get())) {
        return rtThrowTypeError("DisposableStack.prototype.adopt: onDispose is not a function").rawBits();
    }
    pushDisposer(self, val, cb, kKindAdopt);
    return val.get().rawBits();
}

uint64_t dsDefer(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!hasStackBrand(self.get(), kBrandDisposableStack)) {
        return rtThrowTypeError("DisposableStack.prototype.defer called on incompatible receiver")
            .rawBits();
    }
    requireNotDisposed(self, "DisposableStack.prototype.defer");
    RootedArgs args{argc, argv};
    Rooted<Value> cb{argc > 0 ? args[0] : Value::fromUndefined()};
    if (!rtIsCallableValue(cb.get())) {
        return rtThrowTypeError("DisposableStack.prototype.defer: onDispose is not a function").rawBits();
    }
    Rooted<Value> undef{Value::fromUndefined()};
    pushDisposer(self, undef, cb, kKindDefer);
    return Value::fromUndefined().rawBits();
}

uint64_t dsMove(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!hasStackBrand(self.get(), kBrandDisposableStack)) {
        return rtThrowTypeError("DisposableStack.prototype.move called on incompatible receiver").rawBits();
    }
    requireNotDisposed(self, "DisposableStack.prototype.move");
    Rooted<Value> next{
        createStackInstance(g_disp.syncCtor.asObject<FunctionHeader>()->instance_shape,
                            kBrandDisposableStack)};
    auto* src = self.get().asObject<ObjectHeader>();
    auto* dst = next.get().asObject<ObjectHeader>();
    dst->setInternalSlot(DsSlot::Values, src->internalSlot(DsSlot::Values));
    dst->setInternalSlot(DsSlot::Callbacks, src->internalSlot(DsSlot::Callbacks));
    dst->setInternalSlot(DsSlot::Kinds, src->internalSlot(DsSlot::Kinds));
    Rooted<Value> e1{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> e2{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> e3{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    src = self.get().asObject<ObjectHeader>();
    src->setInternalSlot(DsSlot::Disposed, Value::fromBool(true));
    src->setInternalSlot(DsSlot::Values, e1.get());
    src->setInternalSlot(DsSlot::Callbacks, e2.get());
    src->setInternalSlot(DsSlot::Kinds, e3.get());
    return next.get().rawBits();
}

uint64_t dsDispose(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!hasStackBrand(self.get(), kBrandDisposableStack)) {
        return rtThrowTypeError("DisposableStack.prototype.dispose called on incompatible receiver")
            .rawBits();
    }
    if (self.get().asObject<ObjectHeader>()->internalSlot(DsSlot::Disposed).asBool()) {
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> vals{self.get().asObject<ObjectHeader>()->internalSlot(DsSlot::Values)};
    Rooted<Value> cbs{self.get().asObject<ObjectHeader>()->internalSlot(DsSlot::Callbacks)};
    Rooted<Value> kinds{self.get().asObject<ObjectHeader>()->internalSlot(DsSlot::Kinds)};
    Rooted<Value> empty1{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> empty2{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> empty3{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    auto* hdr = self.get().asObject<ObjectHeader>();
    hdr->setInternalSlot(DsSlot::Disposed, Value::fromBool(true));
    hdr->setInternalSlot(DsSlot::Values, empty1.get());
    hdr->setInternalSlot(DsSlot::Callbacks, empty2.get());
    hdr->setInternalSlot(DsSlot::Kinds, empty3.get());

    const uint32_t count = cbs.get().asObject<ArrayHeader>()->length;
    bool hasErr = false;
    Rooted<Value> prevErr{Value::fromUndefined()};
    for (uint32_t rev = count; rev > 0; --rev) {
        const uint32_t i = rev - 1;
        Rooted<Value> v{vals.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> cb{cbs.get().asObject<ArrayHeader>()->getElem(i)};
        const double kind = kinds.get().asObject<ArrayHeader>()->getElem(i).asNumber();
        Value caught;
        if (rtTryCatch(
                [&] {
                    if (kind == kKindUse) {
                        bronze_dynamic_call(cb.get().rawBits(), v.get().rawBits(), 0, nullptr);
                    } else if (kind == kKindAdopt) {
                        const uint64_t arg = v.get().rawBits();
                        bronze_dynamic_call(cb.get().rawBits(), Value::fromUndefined().rawBits(), 1, &arg);
                    } else {
                        bronze_dynamic_call(cb.get().rawBits(), Value::fromUndefined().rawBits(), 0, nullptr);
                    }
                },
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
    return Value::fromUndefined().rawBits();
}

// --- AsyncDisposableStack ----------------------------------------------------

namespace AsyncDisposeEnvSlot {
enum : uint32_t { Values = 0, Callbacks = 1, Kinds = 2, Index = 3, HasErr = 4, PrevErr = 5, Cap = 6, kCount = 7 };
}

void stepAsyncDispose(Rooted<Value>& env);

uint64_t asyncDisposeOnFulfilled(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> env{Value(envBits)};
    stepAsyncDispose(env);
    return Value::fromUndefined().rawBits();
}

uint64_t asyncDisposeOnRejected(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> env{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> newErr{argc > 0 ? args[0] : Value::fromUndefined()};
    auto* o = env.get().asObject<ObjectHeader>();
    if (!o->internalSlot(AsyncDisposeEnvSlot::HasErr).asBool()) {
        o->setInternalSlot(AsyncDisposeEnvSlot::HasErr, Value::fromBool(true));
        o->setInternalSlot(AsyncDisposeEnvSlot::PrevErr, newErr.get());
    } else {
        Rooted<Value> prev{o->internalSlot(AsyncDisposeEnvSlot::PrevErr)};
        Rooted<Value> sup{rtNewSuppressedError(newErr, prev, "An error was suppressed during disposal")};
        env.get().asObject<ObjectHeader>()->setInternalSlot(AsyncDisposeEnvSlot::PrevErr, sup.get());
    }
    stepAsyncDispose(env);
    return Value::fromUndefined().rawBits();
}

void stepAsyncDispose(Rooted<Value>& env) {
    while (true) {
        auto* o = env.get().asObject<ObjectHeader>();
        const uint32_t idx = static_cast<uint32_t>(o->internalSlot(AsyncDisposeEnvSlot::Index).asNumber());
        if (idx == 0) {
            Rooted<Value> cap{o->internalSlot(AsyncDisposeEnvSlot::Cap)};
            if (o->internalSlot(AsyncDisposeEnvSlot::HasErr).asBool()) {
                Rooted<Value> err{o->internalSlot(AsyncDisposeEnvSlot::PrevErr)};
                rtSettleCapability(cap, err, /*reject=*/true);
            } else {
                Rooted<Value> undef{Value::fromUndefined()};
                rtSettleCapability(cap, undef, /*reject=*/false);
            }
            return;
        }
        const uint32_t cur = idx - 1;
        o->setInternalSlot(AsyncDisposeEnvSlot::Index, Value::fromDouble(static_cast<double>(cur)));
        Rooted<Value> vals{o->internalSlot(AsyncDisposeEnvSlot::Values)};
        Rooted<Value> cbs{o->internalSlot(AsyncDisposeEnvSlot::Callbacks)};
        Rooted<Value> kinds{o->internalSlot(AsyncDisposeEnvSlot::Kinds)};
        Rooted<Value> v{vals.get().asObject<ArrayHeader>()->getElem(cur)};
        Rooted<Value> cb{cbs.get().asObject<ArrayHeader>()->getElem(cur)};
        const double kind = kinds.get().asObject<ArrayHeader>()->getElem(cur).asNumber();

        Rooted<Value> result{Value::fromUndefined()};
        Value caught;
        if (rtTryCatch(
                [&] {
                    if (kind == kKindUse) {
                        result.set(Value(bronze_dynamic_call(cb.get().rawBits(), v.get().rawBits(), 0, nullptr)));
                    } else if (kind == kKindUseSyncFallback) {
                        // ES2026 27.1.3.2 CreateDisposableResource sync fallback:
                        // invoke [Symbol.dispose]() and resolve to undefined.
                        (void)bronze_dynamic_call(cb.get().rawBits(), v.get().rawBits(), 0, nullptr);
                        result.set(Value::fromUndefined());
                    } else if (kind == kKindAdopt) {
                        const uint64_t arg = v.get().rawBits();
                        result.set(Value(bronze_dynamic_call(cb.get().rawBits(),
                                                             Value::fromUndefined().rawBits(), 1, &arg)));
                    } else {
                        result.set(Value(bronze_dynamic_call(cb.get().rawBits(),
                                                             Value::fromUndefined().rawBits(), 0, nullptr)));
                    }
                },
                caught)) {
            Rooted<Value> newErr{caught};
            auto* eo = env.get().asObject<ObjectHeader>();
            if (!eo->internalSlot(AsyncDisposeEnvSlot::HasErr).asBool()) {
                eo->setInternalSlot(AsyncDisposeEnvSlot::HasErr, Value::fromBool(true));
                eo->setInternalSlot(AsyncDisposeEnvSlot::PrevErr, newErr.get());
            } else {
                Rooted<Value> prev{eo->internalSlot(AsyncDisposeEnvSlot::PrevErr)};
                Rooted<Value> sup{
                    rtNewSuppressedError(newErr, prev, "An error was suppressed during disposal")};
                env.get().asObject<ObjectHeader>()->setInternalSlot(AsyncDisposeEnvSlot::PrevErr, sup.get());
            }
            continue;
        }

        Rooted<Value> p{rtPromiseResolveValue(result)};
        Rooted<Value> onFul{rtMakeNativeClosure(asyncDisposeOnFulfilled, env, 1)};
        Rooted<Value> onRej{rtMakeNativeClosure(asyncDisposeOnRejected, env, 1)};
        Rooted<Value> noCap{Value::fromUndefined()};
        rtPerformPromiseThen(p, onFul, onRej, noCap);
        return;
    }
}

uint64_t adsCtorImpl(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> recv{Value(thisBits)};
    if (!isValidConstructThis(recv.get(), g_disp.asyncProto)) {
        return rtThrowTypeError("Constructor AsyncDisposableStack requires 'new'").rawBits();
    }
    Shape* shape = g_disp.asyncCtor.asObject<FunctionHeader>()->instance_shape;
    if (recv.get().isObject() && recv.get().asObject<HeapObjectHeader>()->flags == HeapKind::Plain) {
        if (Shape* s = recv.get().asObject<ObjectHeader>()->shape) {
            if (s->root && s->root->prototype.isObject() &&
                s->root->prototype.rawBits() != g_disp.asyncProto.rawBits()) {
                shape = rtRootShapeForPrototype(s->root->prototype);
            }
        }
    }
    return createStackInstance(shape, kBrandAsyncDisposableStack).rawBits();
}

uint64_t adsDisposedGetter(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    if (!hasStackBrand(Value(thisBits), kBrandAsyncDisposableStack)) {
        return rtThrowTypeError("AsyncDisposableStack.prototype.disposed called on incompatible receiver")
            .rawBits();
    }
    return Value(thisBits).asObject<ObjectHeader>()->internalSlot(DsSlot::Disposed).rawBits();
}

uint64_t adsUse(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!hasStackBrand(self.get(), kBrandAsyncDisposableStack)) {
        return rtThrowTypeError("AsyncDisposableStack.prototype.use called on incompatible receiver")
            .rawBits();
    }
    requireNotDisposed(self, "AsyncDisposableStack.prototype.use");
    RootedArgs args{argc, argv};
    Rooted<Value> val{argc > 0 ? args[0] : Value::fromUndefined()};
    if (val.get().isNull() || val.get().isUndefined()) return val.get().rawBits();
    if (!val.get().isObject()) {
        return rtThrowTypeError("AsyncDisposableStack.prototype.use: value must be an object, null, or undefined")
            .rawBits();
    }
    Rooted<Value> asyncSym{Value::fromSymbol(rtSymbolAsyncDispose())};
    Rooted<Value> method{Value(bronze_elem_get(val.get().rawBits(), asyncSym.get().rawBits()))};
    double kind = kKindUse;
    if (method.get().isUndefined() || method.get().isNull()) {
        Rooted<Value> syncSym{Value::fromSymbol(rtSymbolDispose())};
        method.set(Value(bronze_elem_get(val.get().rawBits(), syncSym.get().rawBits())));
        kind = kKindUseSyncFallback;
    }
    if (!rtIsCallableValue(method.get())) {
        return rtThrowTypeError("AsyncDisposableStack.prototype.use: value has no disposable method")
            .rawBits();
    }
    pushDisposer(self, val, method, kind);
    return val.get().rawBits();
}

uint64_t adsAdopt(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!hasStackBrand(self.get(), kBrandAsyncDisposableStack)) {
        return rtThrowTypeError("AsyncDisposableStack.prototype.adopt called on incompatible receiver")
            .rawBits();
    }
    requireNotDisposed(self, "AsyncDisposableStack.prototype.adopt");
    RootedArgs args{argc, argv};
    Rooted<Value> val{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> cb{argc > 1 ? args[1] : Value::fromUndefined()};
    if (!rtIsCallableValue(cb.get())) {
        return rtThrowTypeError("AsyncDisposableStack.prototype.adopt: onDisposeAsync is not a function")
            .rawBits();
    }
    pushDisposer(self, val, cb, kKindAdopt);
    return val.get().rawBits();
}

uint64_t adsDefer(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!hasStackBrand(self.get(), kBrandAsyncDisposableStack)) {
        return rtThrowTypeError("AsyncDisposableStack.prototype.defer called on incompatible receiver")
            .rawBits();
    }
    requireNotDisposed(self, "AsyncDisposableStack.prototype.defer");
    RootedArgs args{argc, argv};
    Rooted<Value> cb{argc > 0 ? args[0] : Value::fromUndefined()};
    if (!rtIsCallableValue(cb.get())) {
        return rtThrowTypeError("AsyncDisposableStack.prototype.defer: onDisposeAsync is not a function")
            .rawBits();
    }
    Rooted<Value> undef{Value::fromUndefined()};
    pushDisposer(self, undef, cb, kKindDefer);
    return Value::fromUndefined().rawBits();
}

uint64_t adsMove(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!hasStackBrand(self.get(), kBrandAsyncDisposableStack)) {
        return rtThrowTypeError("AsyncDisposableStack.prototype.move called on incompatible receiver")
            .rawBits();
    }
    requireNotDisposed(self, "AsyncDisposableStack.prototype.move");
    Rooted<Value> next{
        createStackInstance(g_disp.asyncCtor.asObject<FunctionHeader>()->instance_shape,
                            kBrandAsyncDisposableStack)};
    auto* src = self.get().asObject<ObjectHeader>();
    auto* dst = next.get().asObject<ObjectHeader>();
    dst->setInternalSlot(DsSlot::Values, src->internalSlot(DsSlot::Values));
    dst->setInternalSlot(DsSlot::Callbacks, src->internalSlot(DsSlot::Callbacks));
    dst->setInternalSlot(DsSlot::Kinds, src->internalSlot(DsSlot::Kinds));
    Rooted<Value> e1{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> e2{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> e3{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    src = self.get().asObject<ObjectHeader>();
    src->setInternalSlot(DsSlot::Disposed, Value::fromBool(true));
    src->setInternalSlot(DsSlot::Values, e1.get());
    src->setInternalSlot(DsSlot::Callbacks, e2.get());
    src->setInternalSlot(DsSlot::Kinds, e3.get());
    return next.get().rawBits();
}

uint64_t adsDisposeAsync(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    Rooted<Value> cap{rtNewPromiseCapabilityForIntrinsic()};
    if (!hasStackBrand(self.get(), kBrandAsyncDisposableStack)) {
        Rooted<Value> err{rtNewErrorValue(
            ErrorKind::TypeError,
            "AsyncDisposableStack.prototype.disposeAsync called on incompatible receiver")};
        rtSettleCapability(cap, err, /*reject=*/true);
        return rtCapabilityPromise(cap.get()).rawBits();
    }
    if (self.get().asObject<ObjectHeader>()->internalSlot(DsSlot::Disposed).asBool()) {
        Rooted<Value> undef{Value::fromUndefined()};
        rtSettleCapability(cap, undef, /*reject=*/false);
        return rtCapabilityPromise(cap.get()).rawBits();
    }
    Rooted<Value> vals{self.get().asObject<ObjectHeader>()->internalSlot(DsSlot::Values)};
    Rooted<Value> cbs{self.get().asObject<ObjectHeader>()->internalSlot(DsSlot::Callbacks)};
    Rooted<Value> kinds{self.get().asObject<ObjectHeader>()->internalSlot(DsSlot::Kinds)};
    Rooted<Value> empty1{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> empty2{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> empty3{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    auto* hdr = self.get().asObject<ObjectHeader>();
    hdr->setInternalSlot(DsSlot::Disposed, Value::fromBool(true));
    hdr->setInternalSlot(DsSlot::Values, empty1.get());
    hdr->setInternalSlot(DsSlot::Callbacks, empty2.get());
    hdr->setInternalSlot(DsSlot::Kinds, empty3.get());

    const uint32_t count = cbs.get().asObject<ArrayHeader>()->length;
    ObjectHeader* envObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtPlainObjectShape(), AsyncDisposeEnvSlot::kCount);
    envObj->header.flags = HeapKind::Plain;
    envObj->setInternalSlot(AsyncDisposeEnvSlot::Values, vals.get());
    envObj->setInternalSlot(AsyncDisposeEnvSlot::Callbacks, cbs.get());
    envObj->setInternalSlot(AsyncDisposeEnvSlot::Kinds, kinds.get());
    envObj->setInternalSlot(AsyncDisposeEnvSlot::Index, Value::fromDouble(static_cast<double>(count)));
    envObj->setInternalSlot(AsyncDisposeEnvSlot::HasErr, Value::fromBool(false));
    envObj->setInternalSlot(AsyncDisposeEnvSlot::PrevErr, Value::fromUndefined());
    envObj->setInternalSlot(AsyncDisposeEnvSlot::Cap, cap.get());
    Rooted<Value> env{Value::fromObject(envObj)};
    stepAsyncDispose(env);
    return rtCapabilityPromise(cap.get()).rawBits();
}

void defineGetter(Rooted<Value>& proto, const char* name, bronze_fn_code code) {
    Rooted<Value> key{rtMakeString(name)};
    std::string gname = std::string("get ") + name;
    Rooted<Value> getter{rtNativeFunction(code, 0, gname.c_str(), 0)};
    Rooted<Value> setter{Value::fromUndefined()};
    ObjectHeader::defineAccessor(rtHeap(), rtArena(), proto, key, getter, setter,
                                 /*enumerable=*/false, /*configurable=*/true);
}

void defineMethod(Rooted<Value>& proto, const char* name, bronze_fn_code code, uint32_t arity,
                  uint32_t length) {
    Rooted<Value> key{rtMakeString(name)};
    Rooted<Value> fn{rtNativeFunction(code, arity, name, length)};
    proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, fn, nullptr,
                                                  /*enumerable=*/false, /*defineOwn=*/true);
}

void ensureDisposableIntrinsics() {
    (void)rtHeap();
    if (g_disp.syncCtor.isObject()) return;
    ensureDisposableRoots();

    // DisposableStack
    {
        Rooted<Value> objProto{rtObjectPrototype()};
        ObjectHeader* pObj =
            ObjectHeader::create(rtHeap(), rtArena(), rtNewRootShape(objProto.get()));
        pObj->header.flags = HeapKind::Plain;
        Rooted<Value> proto{Value::fromObject(pObj)};
        Rooted<Value> ctor{rtNativeFunction(dsCtorImpl, 0, "DisposableStack", 0)};
        Rooted<Value> ctorKey{rtMakeString("constructor")};
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), ctorKey, ctor, nullptr,
                                                      /*enumerable=*/false, /*defineOwn=*/true);
        defineGetter(proto, "disposed", dsDisposedGetter);
        defineMethod(proto, "use", dsUse, 1, 1);
        defineMethod(proto, "adopt", dsAdopt, 2, 2);
        defineMethod(proto, "defer", dsDefer, 1, 1);
        defineMethod(proto, "move", dsMove, 0, 0);
        // Spec: DisposableStack.prototype[Symbol.dispose] === DisposableStack.prototype.dispose
        Rooted<Value> disposeFn{rtNativeFunction(dsDispose, 0, "dispose", 0)};
        Rooted<Value> disposeKey{rtMakeString("dispose")};
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), disposeKey, disposeFn,
                                                      nullptr, /*enumerable=*/false, /*defineOwn=*/true);
        Rooted<Value> symKey{Value::fromSymbol(rtSymbolDispose())};
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), symKey, disposeFn,
                                                      nullptr, /*enumerable=*/false, /*defineOwn=*/true);
        rtDefineToStringTag(proto, "DisposableStack");

        auto* fn = ctor.get().asObject<FunctionHeader>();
        fn->prototype = proto.get();
        fn->prototype_readonly = true;
        fn->instance_shape = rtNewRootShape(proto.get());
        g_disp.syncCtor = ctor.get();
        g_disp.syncProto = proto.get();
    }

    // AsyncDisposableStack
    {
        Rooted<Value> objProto{rtObjectPrototype()};
        ObjectHeader* pObj =
            ObjectHeader::create(rtHeap(), rtArena(), rtNewRootShape(objProto.get()));
        pObj->header.flags = HeapKind::Plain;
        Rooted<Value> proto{Value::fromObject(pObj)};
        Rooted<Value> ctor{rtNativeFunction(adsCtorImpl, 0, "AsyncDisposableStack", 0)};
        Rooted<Value> ctorKey{rtMakeString("constructor")};
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), ctorKey, ctor, nullptr,
                                                      /*enumerable=*/false, /*defineOwn=*/true);
        defineGetter(proto, "disposed", adsDisposedGetter);
        defineMethod(proto, "use", adsUse, 1, 1);
        defineMethod(proto, "adopt", adsAdopt, 2, 2);
        defineMethod(proto, "defer", adsDefer, 1, 1);
        defineMethod(proto, "move", adsMove, 0, 0);
        // Spec: AsyncDisposableStack.prototype[Symbol.asyncDispose] === disposeAsync
        Rooted<Value> disposeFn{rtNativeFunction(adsDisposeAsync, 0, "disposeAsync", 0)};
        Rooted<Value> disposeKey{rtMakeString("disposeAsync")};
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), disposeKey, disposeFn,
                                                      nullptr, /*enumerable=*/false, /*defineOwn=*/true);
        Rooted<Value> symKey{Value::fromSymbol(rtSymbolAsyncDispose())};
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), symKey, disposeFn,
                                                      nullptr, /*enumerable=*/false, /*defineOwn=*/true);
        rtDefineToStringTag(proto, "AsyncDisposableStack");

        auto* fn = ctor.get().asObject<FunctionHeader>();
        fn->prototype = proto.get();
        fn->prototype_readonly = true;
        fn->instance_shape = rtNewRootShape(proto.get());
        g_disp.asyncCtor = ctor.get();
        g_disp.asyncProto = proto.get();
    }
}

}  // namespace

Value rtDisposableConstructor(const std::string& name) {
    if (name == "DisposableStack") {
        ensureDisposableIntrinsics();
        return g_disp.syncCtor;
    }
    if (name == "AsyncDisposableStack") {
        ensureDisposableIntrinsics();
        return g_disp.asyncCtor;
    }
    return Value::fromUndefined();
}

}  // namespace bronze::runtime
