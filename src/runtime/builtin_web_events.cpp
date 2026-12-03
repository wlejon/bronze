#include "runtime/builtin_web_internal.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/builtin_object.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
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
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

constexpr double kBrandEvent = 9007199254740933.0;
constexpr double kBrandCustomEvent = 9007199254740934.0;
constexpr double kBrandEventTarget = 9007199254740935.0;

namespace EventSlot {
enum : uint32_t {
    Brand,
    Type,
    Target,
    CurrentTarget,
    EventPhase,
    Bubbles,
    Cancelable,
    Composed,
    DefaultPrevented,
    StopProp,
    StopImmediate,
    InPassive,
    TimeStamp,
    Detail,
    kCount
};
}

namespace TargetSlot {
// Listeners is a flat array of 5-tuples: [type, callback, capture, once, passive].
enum : uint32_t { Brand, Listeners, kCount };
}

inline Value getSlot(Rooted<Value>& o, uint32_t s) noexcept {
    return o.get().asObject<ObjectHeader>()->internalSlot(s);
}
inline void setSlot(Rooted<Value>& o, uint32_t s, Value v) noexcept {
    o.get().asObject<ObjectHeader>()->setInternalSlot(s, v);
}

bool isEventValue(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    if (o->internalSlotCount() < EventSlot::kCount) return false;
    const uint64_t b = o->internalSlot(0).rawBits();
    return b == Value::fromDouble(kBrandEvent).rawBits() ||
           b == Value::fromDouble(kBrandCustomEvent).rawBits() ||
           b == Value::fromDouble(kBrandMessageEvent).rawBits();
}

bool isCustomEventValue(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == EventSlot::kCount &&
           o->internalSlot(0).rawBits() == Value::fromDouble(kBrandCustomEvent).rawBits();
}

bool isEventTargetValue(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    if (o->internalSlotCount() < TargetSlot::kCount) return false;
    const uint64_t b = o->internalSlot(0).rawBits();
    return b == Value::fromDouble(kBrandEventTarget).rawBits() ||
           b == Value::fromDouble(kBrandMessagePort).rawBits() ||
           b == Value::fromDouble(kBrandAbortSignal).rawBits() ||
           b == Value::fromDouble(kBrandBroadcastChannel).rawBits();
}

double nowMs() {
    static const auto t0 = std::chrono::steady_clock::now();
    const auto dt = std::chrono::steady_clock::now() - t0;
    return std::chrono::duration<double, std::milli>(dt).count();
}

Value createEventObj(Shape* shape, double brand, Rooted<Value>& typeStr, Rooted<Value>& initVal,
                     bool isCustom) {
    ObjectHeader* inst =
        ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(), shape, EventSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    bool bubbles = false;
    bool cancelable = false;
    bool composed = false;
    Rooted<Value> detail{Value::fromNull()};
    if (initVal.get().isObject()) {
        auto readBool = [&](const char* k) -> bool {
            Rooted<Value> key{rtMakeString(k)};
            Value v(bronze_elem_get(initVal.get().rawBits(), key.get().rawBits()));
            return bronze_truthy(v.rawBits()) != 0;
        };
        bubbles = readBool("bubbles");
        cancelable = readBool("cancelable");
        composed = readBool("composed");
        if (isCustom) {
            Rooted<Value> dk{rtMakeString("detail")};
            Value dv(bronze_elem_get(initVal.get().rawBits(), dk.get().rawBits()));
            if (!dv.isUndefined()) detail.set(dv);
        }
    }
    setSlot(self, EventSlot::Brand, Value::fromDouble(brand));
    setSlot(self, EventSlot::Type, typeStr.get());
    setSlot(self, EventSlot::Target, Value::fromNull());
    setSlot(self, EventSlot::CurrentTarget, Value::fromNull());
    setSlot(self, EventSlot::EventPhase, Value::fromDouble(0.0));
    setSlot(self, EventSlot::Bubbles, Value::fromBool(bubbles));
    setSlot(self, EventSlot::Cancelable, Value::fromBool(cancelable));
    setSlot(self, EventSlot::Composed, Value::fromBool(composed));
    setSlot(self, EventSlot::DefaultPrevented, Value::fromBool(false));
    setSlot(self, EventSlot::StopProp, Value::fromBool(false));
    setSlot(self, EventSlot::StopImmediate, Value::fromBool(false));
    setSlot(self, EventSlot::InPassive, Value::fromBool(false));
    setSlot(self, EventSlot::TimeStamp, Value::fromDouble(nowMs()));
    setSlot(self, EventSlot::Detail, detail.get());
    return self.get();
}

uint64_t eventCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("Event constructor requires type argument").rawBits();
    Rooted<Value> typeStr{rtValueToString(args[0])};
    Rooted<Value> initVal{argc >= 2 ? args[1] : Value::fromUndefined()};
    Shape* shape = subclassShapeOr(thisBits, webBuiltins().eventCtor);
    return createEventObj(shape, kBrandEvent, typeStr, initVal, false).rawBits();
}

uint64_t customEventCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc < 1) {
        return rtThrowTypeError("CustomEvent constructor requires type argument").rawBits();
    }
    Rooted<Value> typeStr{rtValueToString(args[0])};
    Rooted<Value> initVal{argc >= 2 ? args[1] : Value::fromUndefined()};
    Shape* shape = subclassShapeOr(thisBits, webBuiltins().customEventCtor);
    return createEventObj(shape, kBrandCustomEvent, typeStr, initVal, true).rawBits();
}

#define EVENT_SLOT_GETTER(fnName, slotIdx)                                                         \
    uint64_t fnName(uint64_t, uint64_t t, uint32_t, const uint64_t*) {                             \
        Rooted<Value> s{Value(t)};                                                                 \
        return isEventValue(s.get()) ? getSlot(s, slotIdx).rawBits()                               \
                                     : rtThrowTypeError("Illegal invocation").rawBits();           \
    }

EVENT_SLOT_GETTER(eventTypeGet, EventSlot::Type)
EVENT_SLOT_GETTER(eventTargetGet, EventSlot::Target)
EVENT_SLOT_GETTER(eventCurrentTargetGet, EventSlot::CurrentTarget)
EVENT_SLOT_GETTER(eventPhaseGet, EventSlot::EventPhase)
EVENT_SLOT_GETTER(eventBubblesGet, EventSlot::Bubbles)
EVENT_SLOT_GETTER(eventCancelableGet, EventSlot::Cancelable)
EVENT_SLOT_GETTER(eventComposedGet, EventSlot::Composed)
EVENT_SLOT_GETTER(eventDefaultPreventedGet, EventSlot::DefaultPrevented)
EVENT_SLOT_GETTER(eventTimeStampGet, EventSlot::TimeStamp)
#undef EVENT_SLOT_GETTER

uint64_t eventIsTrustedGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isEventValue(s.get()) ? Value::fromBool(false).rawBits()
                                 : rtThrowTypeError("Illegal invocation").rawBits();
}

uint64_t customEventDetailGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isCustomEventValue(s.get()) ? getSlot(s, EventSlot::Detail).rawBits()
                                       : rtThrowTypeError("Illegal invocation").rawBits();
}

uint64_t eventPreventDefault(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    if (!isEventValue(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    if (bronze_truthy(getSlot(s, EventSlot::Cancelable).rawBits()) != 0 &&
        bronze_truthy(getSlot(s, EventSlot::InPassive).rawBits()) == 0) {
        setSlot(s, EventSlot::DefaultPrevented, Value::fromBool(true));
    }
    return Value::fromUndefined().rawBits();
}

uint64_t eventStopPropagation(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    if (!isEventValue(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    setSlot(s, EventSlot::StopProp, Value::fromBool(true));
    return Value::fromUndefined().rawBits();
}

uint64_t eventStopImmediatePropagation(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    if (!isEventValue(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    setSlot(s, EventSlot::StopProp, Value::fromBool(true));
    setSlot(s, EventSlot::StopImmediate, Value::fromBool(true));
    return Value::fromUndefined().rawBits();
}

uint64_t eventComposedPath(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    if (!isEventValue(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    Rooted<Value> arr{Value::fromObject(ArrayHeader::create(rtHeap(), 1))};
    Rooted<Value> ct{getSlot(s, EventSlot::CurrentTarget)};
    if (!ct.get().isNull() && !ct.get().isUndefined()) {
        arr.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, ct);
    }
    return arr.get().rawBits();
}

uint64_t eventInitEvent(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(t)};
    if (!isEventValue(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("Event.prototype.initEvent requires type").rawBits();
    if (getSlot(s, EventSlot::EventPhase).asNumber() != 0.0) {
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> typeStr{rtValueToString(args[0])};
    const bool bubbles = argc >= 2 && bronze_truthy(args[1].rawBits()) != 0;
    const bool cancelable = argc >= 3 && bronze_truthy(args[2].rawBits()) != 0;
    setSlot(s, EventSlot::Type, typeStr.get());
    setSlot(s, EventSlot::Bubbles, Value::fromBool(bubbles));
    setSlot(s, EventSlot::Cancelable, Value::fromBool(cancelable));
    setSlot(s, EventSlot::StopProp, Value::fromBool(false));
    setSlot(s, EventSlot::StopImmediate, Value::fromBool(false));
    setSlot(s, EventSlot::DefaultPrevented, Value::fromBool(false));
    setSlot(s, EventSlot::Target, Value::fromNull());
    return Value::fromUndefined().rawBits();
}

// ---- EventTarget -----------------------------------------------------------

bool isValidListener(Value cb) {
    return rtIsCallableValue(cb) || cb.isObject();
}

void removeTargetListener(Rooted<Value>& self, const std::string& type, Value cb, bool capture) {
    Rooted<Value> arrVal{getSlot(self, TargetSlot::Listeners)};
    if (!arrVal.get().isObject() ||
        arrVal.get().asObject<HeapObjectHeader>()->flags != HeapKind::Array) {
        return;
    }
    auto* arr = arrVal.get().asObject<ArrayHeader>();
    for (uint32_t i = 0; i + 4 < arr->length; i += 5) {
        Value t = arr->getElem(i);
        if (!t.isString()) continue;
        if (arr->getElem(i + 1).rawBits() == cb.rawBits() &&
            (bronze_truthy(arr->getElem(i + 2).rawBits()) != 0) == capture &&
            rtUtf8Chars(t.asString<StringHeader>()) == type) {
            arr->setElem(rtHeap(), i, Value::fromUndefined());
            arr->setElem(rtHeap(), i + 1, Value::fromUndefined());
            return;
        }
    }
}

uint64_t eventTargetAbortCleanup(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> env{Value(envBits)};
    if (!env.get().isObject() ||
        env.get().asObject<HeapObjectHeader>()->flags != HeapKind::Array) {
        return Value::fromUndefined().rawBits();
    }
    auto* a = env.get().asObject<ArrayHeader>();
    Rooted<Value> target{a->getElem(0)};
    Rooted<Value> typeStr{a->getElem(1)};
    Rooted<Value> cb{a->getElem(2)};
    const bool capture = bronze_truthy(a->getElem(3).rawBits()) != 0;
    if (isEventTargetValue(target.get()) && typeStr.get().isString()) {
        removeTargetListener(target, rtUtf8Chars(typeStr.get().asString<StringHeader>()),
                             cb.get(), capture);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t eventTargetCtorImpl(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    // Support subclasses (`class MyBus extends EventTarget`) by checking `this`.
    Shape* shape = subclassShapeOr(thisBits, webBuiltins().eventTargetCtor);
    ObjectHeader* inst =
        ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(), shape, TargetSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> out{Value::fromObject(inst)};
    Rooted<Value> list{Value::fromObject(ArrayHeader::create(rtHeap(), 10))};
    setSlot(out, TargetSlot::Brand, Value::fromDouble(kBrandEventTarget));
    setSlot(out, TargetSlot::Listeners, list.get());
    return out.get().rawBits();
}

uint64_t eventTargetAdd(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    if (!isEventTargetValue(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 2) return rtThrowTypeError("addEventListener requires 2 arguments").rawBits();
    Rooted<Value> typeStr{rtValueToString(args[0])};
    Rooted<Value> cb{args[1]};
    if (cb.get().isNull() || cb.get().isUndefined()) return Value::fromUndefined().rawBits();
    if (!isValidListener(cb.get())) {
        return rtThrowTypeError("EventTarget listener must be a function or object").rawBits();
    }
    bool capture = false;
    bool once = false;
    bool passive = false;
    Rooted<Value> signalVal{Value::fromUndefined()};
    if (argc >= 3) {
        if (args[2].isObject()) {
            Rooted<Value> opts{args[2]};
            auto rb = [&](const char* k) -> bool {
                Rooted<Value> key{rtMakeString(k)};
                return bronze_truthy(bronze_elem_get(opts.get().rawBits(), key.get().rawBits())) != 0;
            };
            capture = rb("capture");
            once = rb("once");
            passive = rb("passive");
            Rooted<Value> sk{rtMakeString("signal")};
            signalVal.set(Value(bronze_elem_get(opts.get().rawBits(), sk.get().rawBits())));
        } else {
            capture = bronze_truthy(args[2].rawBits()) != 0;
        }
    }
    if (signalVal.get().isObject()) {
        Rooted<Value> abKey{rtMakeString("aborted")};
        if (bronze_truthy(bronze_elem_get(signalVal.get().rawBits(), abKey.get().rawBits())) != 0) {
            return Value::fromUndefined().rawBits();
        }
    }

    const std::string typeUtf8 = rtUtf8Chars(typeStr.get().asString<StringHeader>());
    Rooted<Value> arrVal{getSlot(self, TargetSlot::Listeners)};
    auto* arr = arrVal.get().asObject<ArrayHeader>();
    for (uint32_t i = 0; i + 4 < arr->length; i += 5) {
        Value curT = arr->getElem(i);
        if (!curT.isString()) continue;
        if (arr->getElem(i + 1).rawBits() == cb.get().rawBits() &&
            (bronze_truthy(arr->getElem(i + 2).rawBits()) != 0) == capture &&
            rtUtf8Chars(curT.asString<StringHeader>()) == typeUtf8) {
            return Value::fromUndefined().rawBits();
        }
    }
    const uint32_t idx = arr->length;
    arrVal.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, typeStr);
    arrVal.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx + 1, cb);
    Rooted<Value> vCap{Value::fromBool(capture)};
    Rooted<Value> vOnce{Value::fromBool(once)};
    Rooted<Value> vPas{Value::fromBool(passive)};
    arrVal.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx + 2, vCap);
    arrVal.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx + 3, vOnce);
    arrVal.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx + 4, vPas);

    if (signalVal.get().isObject()) {
        Rooted<Value> envArr{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
        envArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, self);
        envArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), 1, typeStr);
        envArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), 2, cb);
        envArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), 3, vCap);
        Rooted<Value> cleanupFn{rtMakeNativeClosure(eventTargetAbortCleanup, envArr, 0)};
        Rooted<Value> addKey{rtMakeString("addEventListener")};
        Rooted<Value> addFn{
            Value(bronze_elem_get(signalVal.get().rawBits(), addKey.get().rawBits()))};
        if (rtIsCallableValue(addFn.get())) {
            RootedBlock callArgs(2);
            callArgs.set(0, rtMakeString("abort"));
            callArgs.set(1, cleanupFn.get());
            bronze_dynamic_call(addFn.get().rawBits(), signalVal.get().rawBits(), 2,
                                callArgs.data());
        }
    }
    return Value::fromUndefined().rawBits();
}

uint64_t eventTargetRemove(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    if (!isEventTargetValue(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 2) return rtThrowTypeError("removeEventListener requires 2 arguments").rawBits();
    Rooted<Value> typeStr{rtValueToString(args[0])};
    Value cb = args[1];
    if (cb.isNull() || cb.isUndefined()) return Value::fromUndefined().rawBits();
    bool capture = false;
    if (argc >= 3) {
        if (args[2].isObject()) {
            Rooted<Value> opts{args[2]};
            Rooted<Value> ck{rtMakeString("capture")};
            capture = bronze_truthy(bronze_elem_get(opts.get().rawBits(), ck.get().rawBits())) != 0;
        } else {
            capture = bronze_truthy(args[2].rawBits()) != 0;
        }
    }
    removeTargetListener(self, rtUtf8Chars(typeStr.get().asString<StringHeader>()), cb, capture);
    return Value::fromUndefined().rawBits();
}

uint64_t dispatchStamped(Rooted<Value>& self, Rooted<Value>& ev, Rooted<Value>& handler);

uint64_t eventTargetDispatch(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    if (!isEventTargetValue(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1 || !isEventValue(args[0])) {
        return rtThrowTypeError("dispatchEvent argument must be an Event").rawBits();
    }
    Rooted<Value> ev{args[0]};
    Rooted<Value> noHandler{Value::fromUndefined()};
    return dispatchStamped(self, ev, noHandler);
}

// Calls one listener or handler. What it throws is reported, as an uncaught
// exception is, and the dispatch goes on to the next: a listener's exception
// never reaches dispatchEvent's caller or keeps the listeners after it from
// running.
void callListener(Value fn, Value thisVal, RootedBlock& callArgs) {
    Value caught;
    const bool threw = rtTryCatch(
        [&] { bronze_dynamic_call(fn.rawBits(), thisVal.rawBits(), 1, callArgs.data()); }, caught);
    if (threw) {
        Rooted<Value> thrown{caught};
        const std::string text = rtUncaughtText(thrown.get());
        std::fflush(stdout);
        std::fprintf(stderr, "%s in an event listener\n", text.c_str());
        std::fflush(stderr);
    }
}

uint64_t dispatchStamped(Rooted<Value>& self, Rooted<Value>& ev, Rooted<Value>& handler) {
    const std::string evType =
        rtUtf8Chars(getSlot(ev, EventSlot::Type).asString<StringHeader>());
    setSlot(ev, EventSlot::Target, self.get());
    setSlot(ev, EventSlot::CurrentTarget, self.get());
    setSlot(ev, EventSlot::EventPhase, Value::fromDouble(2.0));  // AT_TARGET
    setSlot(ev, EventSlot::StopProp, Value::fromBool(false));
    setSlot(ev, EventSlot::StopImmediate, Value::fromBool(false));

    if (rtIsCallableValue(handler.get())) {
        RootedBlock callArgs(1);
        callArgs.set(0, ev.get());
        callListener(handler.get(), self.get(), callArgs);
    }

    // Snapshot matching listeners (cb, capture, once, passive)
    Rooted<Value> snap{Value::fromObject(ArrayHeader::create(rtHeap(), 8))};
    {
        Rooted<Value> arrVal{getSlot(self, TargetSlot::Listeners)};
        const uint32_t len = arrVal.get().asObject<ArrayHeader>()->length;
        for (uint32_t i = 0; i + 4 < len; i += 5) {
            Value lt = arrVal.get().asObject<ArrayHeader>()->getElem(i);
            if (!lt.isString() || rtUtf8Chars(lt.asString<StringHeader>()) != evType) continue;
            const uint32_t dst = snap.get().asObject<ArrayHeader>()->length;
            for (uint32_t k = 1; k <= 4; ++k) {
                Rooted<Value> elem{arrVal.get().asObject<ArrayHeader>()->getElem(i + k)};
                snap.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst + (k - 1), elem);
            }
        }
    }

    const uint32_t slen = snap.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i + 3 < slen; i += 4) {
        if (bronze_truthy(getSlot(ev, EventSlot::StopImmediate).rawBits()) != 0) break;
        Rooted<Value> cb{snap.get().asObject<ArrayHeader>()->getElem(i)};
        const bool capture =
            bronze_truthy(snap.get().asObject<ArrayHeader>()->getElem(i + 1).rawBits()) != 0;
        const bool once =
            bronze_truthy(snap.get().asObject<ArrayHeader>()->getElem(i + 2).rawBits()) != 0;
        const bool passive =
            bronze_truthy(snap.get().asObject<ArrayHeader>()->getElem(i + 3).rawBits()) != 0;

        // Check listener was not removed by an earlier listener during this dispatch
        bool stillPresent = false;
        {
            const auto* arr = getSlot(self, TargetSlot::Listeners).asObject<ArrayHeader>();
            for (uint32_t j = 0; j + 4 < arr->length; j += 5) {
                Value lt = arr->getElem(j);
                if (!lt.isString()) continue;
                if (arr->getElem(j + 1).rawBits() == cb.get().rawBits() &&
                    (bronze_truthy(arr->getElem(j + 2).rawBits()) != 0) == capture &&
                    rtUtf8Chars(lt.asString<StringHeader>()) == evType) {
                    stillPresent = true;
                    break;
                }
            }
        }
        if (!stillPresent) continue;
        if (once) removeTargetListener(self, evType, cb.get(), capture);

        setSlot(ev, EventSlot::InPassive, Value::fromBool(passive));
        RootedBlock callArgs(1);
        callArgs.set(0, ev.get());
        if (rtIsCallableValue(cb.get())) {
            callListener(cb.get(), self.get(), callArgs);
        } else if (cb.get().isObject()) {
            Rooted<Value> hk{rtMakeString("handleEvent")};
            Rooted<Value> hf{Value(bronze_elem_get(cb.get().rawBits(), hk.get().rawBits()))};
            if (rtIsCallableValue(hf.get())) callListener(hf.get(), cb.get(), callArgs);
        }
        setSlot(ev, EventSlot::InPassive, Value::fromBool(false));
    }

    setSlot(ev, EventSlot::EventPhase, Value::fromDouble(0.0));
    setSlot(ev, EventSlot::CurrentTarget, Value::fromNull());
    const bool prevented = bronze_truthy(getSlot(ev, EventSlot::DefaultPrevented).rawBits()) != 0;
    return Value::fromBool(!prevented).rawBits();
}

}  // namespace

bool isEventTargetObj(Value v) noexcept { return isEventTargetValue(v); }

void initEventTargetSlots(Rooted<Value>& obj, double brand) {
    Rooted<Value> list{Value::fromObject(ArrayHeader::create(rtHeap(), 10))};
    setSlot(obj, TargetSlot::Brand, Value::fromDouble(brand));
    setSlot(obj, TargetSlot::Listeners, list.get());
}

bool dispatchEventOnTarget(Rooted<Value>& target, Rooted<Value>& ev, Value handler) {
    Rooted<Value> h{handler};
    return bronze_truthy(dispatchStamped(target, ev, h)) != 0;
}

// For the builtins whose instances come from a shared creator (URL, Headers,
// the Writable / Transform / Compression streams), which cannot take a shape
// from subclassShapeOr: `super()` takes the object the base's body returns as
// `this`, so a subclass instance must be given NewTarget's prototype after it
// is built (10.1.14 GetPrototypeFromConstructor), or `new (class extends
// URL)()` is a plain URL. The receiver the derived construction allocated
// carries that prototype; a receiver that is no instance of `ctor` (a plain
// call, `URL.call({})`) leaves the instance as it is.
void webAdoptSubclassPrototype(Value ctor, Rooted<Value>& receiver, Rooted<Value>& instance) {
    const Shape* own = ctor.asObject<FunctionHeader>()->instance_shape;
    const Value r = receiver.get();
    if (!instance.get().isObject() || !r.isObject() ||
        r.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
        return;
    }
    const Shape* rs = r.asObject<ObjectHeader>()->shape;
    if (rs == nullptr) return;
    Rooted<Value> proto{rs->prototypeValue()};
    if (!proto.get().isObject() || (own && proto.get().rawBits() == own->prototypeValue().rawBits())) {
        return;
    }
    if (!rtOrdinaryHasInstance(ctor, receiver.get())) return;
    rtObjectSetPrototypeOfOrdinary(instance, proto);
}

void initEventBuiltins() {
    auto& w = webBuiltins();
    buildWebClass("Event", eventCtorImpl, 1, w.eventCtor, w.eventProto);
    {
        Rooted<Value> ctor{w.eventCtor};
        rtEnsureFunctionProperties(ctor);
        Rooted<Value> proto{w.eventProto};
        setProtoGetter(proto, "type", eventTypeGet);
        setProtoGetter(proto, "target", eventTargetGet);
        setProtoGetter(proto, "currentTarget", eventCurrentTargetGet);
        setProtoGetter(proto, "eventPhase", eventPhaseGet);
        setProtoGetter(proto, "bubbles", eventBubblesGet);
        setProtoGetter(proto, "cancelable", eventCancelableGet);
        setProtoGetter(proto, "composed", eventComposedGet);
        setProtoGetter(proto, "defaultPrevented", eventDefaultPreventedGet);
        setProtoGetter(proto, "isTrusted", eventIsTrustedGet);
        setProtoGetter(proto, "timeStamp", eventTimeStampGet);
        setProtoMethod(proto, "preventDefault", eventPreventDefault, 0, 0);
        setProtoMethod(proto, "stopPropagation", eventStopPropagation, 0, 0);
        setProtoMethod(proto, "stopImmediatePropagation", eventStopImmediatePropagation, 0, 0);
        setProtoMethod(proto, "composedPath", eventComposedPath, 0, 0);
        setProtoMethod(proto, "initEvent", eventInitEvent, 3, 1);
        static constexpr std::pair<const char*, double> kPhases[] = {
            {"NONE", 0.0},
            {"CAPTURING_PHASE", 1.0},
            {"AT_TARGET", 2.0},
            {"BUBBLING_PHASE", 3.0},
        };
        for (const auto& [name, val] : kPhases) {
            Rooted<Value> v{Value::fromDouble(val)};
            setOwnProp(ctor, name, v, /*enumerable=*/true);
            setOwnProp(proto, name, v, /*enumerable=*/true);
        }
        w.eventCtor = ctor.get();
        w.eventProto = proto.get();
    }

    buildWebClass("CustomEvent", customEventCtorImpl, 1, w.customEventCtor, w.customEventProto,
                  w.eventProto);
    {
        Rooted<Value> proto{w.customEventProto};
        setProtoGetter(proto, "detail", customEventDetailGet);
        w.customEventProto = proto.get();
    }

    buildWebClass("EventTarget", eventTargetCtorImpl, 0, w.eventTargetCtor, w.eventTargetProto);
    {
        Rooted<Value> proto{w.eventTargetProto};
        setProtoMethod(proto, "addEventListener", eventTargetAdd, 3, 2);
        setProtoMethod(proto, "removeEventListener", eventTargetRemove, 3, 2);
        setProtoMethod(proto, "dispatchEvent", eventTargetDispatch, 1, 1);
        w.eventTargetProto = proto.get();
    }
}

}  // namespace bronze::runtime::web_detail
