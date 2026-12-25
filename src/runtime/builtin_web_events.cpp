#include "runtime/builtin_web_internal.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/builtin_object.h"
#include "runtime/event_hooks.h"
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

namespace bronze::runtime {

namespace {
thread_local EventHooks g_eventHooks;
}  // namespace

EventHooks& rtEventHooks() noexcept { return g_eventHooks; }

bool rtReportUncaught(Value thrown) { return g_eventHooks.report != nullptr && g_eventHooks.report(thrown); }

}  // namespace bronze::runtime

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
    State,  // the EventStateBit flags, as a number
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
inline bool isTrueSlot(Value ev, uint32_t s) noexcept {
    return ev.asObject<ObjectHeader>()->internalSlot(s).rawBits() == Value::fromBool(true).rawBits();
}

uint32_t stateOf(Value ev) noexcept {
    const Value v = ev.asObject<ObjectHeader>()->internalSlot(EventSlot::State);
    return v.isNumber() ? static_cast<uint32_t>(v.asNumber()) : 0u;
}
void setState(Value ev, uint32_t bits, bool on) noexcept {
    const uint32_t was = stateOf(ev);
    const uint32_t now = on ? (was | bits) : (was & ~bits);
    if (now != was) {
        ev.asObject<ObjectHeader>()->setInternalSlot(EventSlot::State,
                                                     Value::fromDouble(static_cast<double>(now)));
    }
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

uint64_t eventIsTrustedGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    const Value s(t);
    return isEventValue(s) ? Value::fromBool((stateOf(s) & kEventTrusted) != 0).rawBits()
                           : rtThrowTypeError("Illegal invocation").rawBits();
}

Value createEventObj(Shape* shape, double brand, Rooted<Value>& typeStr, bool bubbles, bool cancelable,
                     bool composed, Rooted<Value>& detail) {
    ObjectHeader* inst =
        ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(), shape, EventSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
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
    setSlot(self, EventSlot::State, Value::fromDouble(0.0));
    setSlot(self, EventSlot::TimeStamp, Value::fromDouble(eventNowMs()));
    setSlot(self, EventSlot::Detail, detail.get());
    defineEventIsTrusted(self);
    return self.get();
}

// The body of `new Event` and `new CustomEvent`: a type, then an EventInit
// dictionary (its members read in the dictionary's order).
uint64_t constructEvent(uint64_t thisBits, uint32_t argc, const uint64_t* argv, const char* name,
                        Value baseCtor, double brand, bool isCustom) {
    RootedArgs args{argc, argv};
    if (!Value(thisBits).isObject()) {
        return rtThrowTypeError(std::string("Constructor ") + name + " requires 'new'").rawBits();
    }
    Rooted<Value> receiver{Value(thisBits)};
    if (argc < 1) {
        return rtThrowTypeError(std::string("Failed to construct '") + name +
                                "': 1 argument required, but only 0 present")
            .rawBits();
    }
    Rooted<Value> base{baseCtor};
    Rooted<Value> typeStr{rtValueToString(args[0])};
    Rooted<Value> init{args[1]};
    if (!init.get().isObject() && !init.get().isUndefined() && !init.get().isNull()) {
        return rtThrowTypeError(std::string("Failed to construct '") + name +
                                "': the init argument is not an object")
            .rawBits();
    }
    bool bubbles = false;
    bool cancelable = false;
    bool composed = false;
    Rooted<Value> detail{Value::fromNull()};
    if (init.get().isObject()) {
        auto readBool = [&](const char* k) -> bool {
            Rooted<Value> key{rtMakeString(k)};
            return bronze_truthy(bronze_elem_get(init.get().rawBits(), key.get().rawBits())) != 0;
        };
        bubbles = readBool("bubbles");
        cancelable = readBool("cancelable");
        composed = readBool("composed");
        if (isCustom) {
            Rooted<Value> dk{rtMakeString("detail")};
            Value dv(bronze_elem_get(init.get().rawBits(), dk.get().rawBits()));
            if (!dv.isUndefined()) detail.set(dv);
        }
    }
    Shape* shape = subclassShapeOr(receiver.get().rawBits(), base.get());
    return createEventObj(shape, brand, typeStr, bubbles, cancelable, composed, detail).rawBits();
}

uint64_t eventCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return constructEvent(thisBits, argc, argv, "Event", webBuiltins().eventCtor, kBrandEvent, false);
}

uint64_t customEventCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return constructEvent(thisBits, argc, argv, "CustomEvent", webBuiltins().customEventCtor,
                          kBrandCustomEvent, true);
}

#define EVENT_SLOT_GETTER(fnName, slotIdx)                                                         \
    uint64_t fnName(uint64_t, uint64_t t, uint32_t, const uint64_t*) {                             \
        const Value s(t);                                                                          \
        return isEventValue(s) ? s.asObject<ObjectHeader>()->internalSlot(slotIdx).rawBits()       \
                               : rtThrowTypeError("Illegal invocation").rawBits();                 \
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
EVENT_SLOT_GETTER(eventCancelBubbleGet, EventSlot::StopProp)
#undef EVENT_SLOT_GETTER

// `srcElement` is `target` under its old name. A body of its own beside
// eventTargetGet's, so the two are two functions however the linker folds.
uint64_t eventSrcElementGet(uint64_t env, uint64_t t, uint32_t argc, const uint64_t* argv) {
    recordHelperCall("Event.srcElement");
    return eventTargetGet(env, t, argc, argv);
}

void cancelEvent(Value ev) noexcept {
    if (isTrueSlot(ev, EventSlot::Cancelable) && (stateOf(ev) & kEventPassive) == 0) {
        ev.asObject<ObjectHeader>()->setInternalSlot(EventSlot::DefaultPrevented, Value::fromBool(true));
    }
}

uint64_t eventReturnValueGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    const Value s(t);
    if (!isEventValue(s)) return rtThrowTypeError("Illegal invocation").rawBits();
    return Value::fromBool(!isTrueSlot(s, EventSlot::DefaultPrevented)).rawBits();
}

uint64_t eventReturnValueSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    const Value s(t);
    if (!isEventValue(s)) return rtThrowTypeError("Illegal invocation").rawBits();
    if (argc > 0 && bronze_truthy(argv[0]) == 0) cancelEvent(s);
    return Value::fromUndefined().rawBits();
}

uint64_t eventCancelBubbleSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    const Value s(t);
    if (!isEventValue(s)) return rtThrowTypeError("Illegal invocation").rawBits();
    if (argc > 0 && bronze_truthy(argv[0]) != 0) {
        s.asObject<ObjectHeader>()->setInternalSlot(EventSlot::StopProp, Value::fromBool(true));
    }
    return Value::fromUndefined().rawBits();
}

uint64_t customEventDetailGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isCustomEventValue(s.get()) ? getSlot(s, EventSlot::Detail).rawBits()
                                       : rtThrowTypeError("Illegal invocation").rawBits();
}

uint64_t eventPreventDefault(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    const Value s(t);
    if (!isEventValue(s)) return rtThrowTypeError("Illegal invocation").rawBits();
    cancelEvent(s);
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
    if (auto* hostPath = rtEventHooks().composedPath) {
        const Value path = hostPath(s.get());
        if (path.isObject()) return path.rawBits();
    }
    Rooted<Value> arr{Value::fromObject(ArrayHeader::create(rtHeap(), 1))};
    Rooted<Value> ct{getSlot(s, EventSlot::CurrentTarget)};
    if (!ct.get().isNull() && !ct.get().isUndefined()) {
        arr.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, ct);
    }
    return arr.get().rawBits();
}

// DOM "initialize an event".
void initializeEvent(Rooted<Value>& ev, Rooted<Value>& typeStr, bool bubbles, bool cancelable) {
    setSlot(ev, EventSlot::Type, typeStr.get());
    setSlot(ev, EventSlot::Bubbles, Value::fromBool(bubbles));
    setSlot(ev, EventSlot::Cancelable, Value::fromBool(cancelable));
    setSlot(ev, EventSlot::StopProp, Value::fromBool(false));
    setSlot(ev, EventSlot::StopImmediate, Value::fromBool(false));
    setSlot(ev, EventSlot::DefaultPrevented, Value::fromBool(false));
    setSlot(ev, EventSlot::Target, Value::fromNull());
    setState(ev.get(), kEventUninitialized | kEventTrusted, false);
}

uint64_t eventInitEvent(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(t)};
    if (!isEventValue(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("Event.initEvent: 1 argument required").rawBits();
    Rooted<Value> typeStr{rtValueToString(args[0])};
    if ((stateOf(s.get()) & kEventDispatching) != 0) return Value::fromUndefined().rawBits();
    initializeEvent(s, typeStr, bronze_truthy(args[1].rawBits()) != 0,
                    bronze_truthy(args[2].rawBits()) != 0);
    return Value::fromUndefined().rawBits();
}

uint64_t customEventInit(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(t)};
    if (!isCustomEventValue(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("CustomEvent.initCustomEvent: 1 argument required").rawBits();
    Rooted<Value> typeStr{rtValueToString(args[0])};
    if ((stateOf(s.get()) & kEventDispatching) != 0) return Value::fromUndefined().rawBits();
    initializeEvent(s, typeStr, bronze_truthy(args[1].rawBits()) != 0,
                    bronze_truthy(args[2].rawBits()) != 0);
    setSlot(s, EventSlot::Detail, args[3].isUndefined() ? Value::fromNull() : args[3]);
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
    if (!Value(thisBits).isObject()) {
        return rtThrowTypeError("Constructor EventTarget requires 'new'").rawBits();
    }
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
    const bool noListener = cb.get().isNull() || cb.get().isUndefined();
    if (!noListener && !isValidListener(cb.get())) {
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
            if (!signalVal.get().isUndefined() && !isAbortSignalValue(signalVal.get())) {
                return rtThrowTypeError("addEventListener: `signal` is not an AbortSignal").rawBits();
            }
        } else {
            capture = bronze_truthy(args[2].rawBits()) != 0;
        }
    }
    if (noListener) return Value::fromUndefined().rawBits();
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
    if (args[1].isNull() || args[1].isUndefined()) return Value::fromUndefined().rawBits();
    removeTargetListener(self, rtUtf8Chars(typeStr.get().asString<StringHeader>()), args[1], capture);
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
    if ((stateOf(ev.get()) & (kEventDispatching | kEventUninitialized)) != 0) {
        Rooted<Value> ex{makeDomException("The event is already being dispatched, or not initialized",
                                          "InvalidStateError")};
        rtThrow(ex.get());
    }
    setState(ev.get(), kEventTrusted, false);
    Rooted<Value> noHandler{Value::fromUndefined()};
    return dispatchStamped(self, ev, noHandler);
}

// Calls one listener or handler: a function, or an object whose handleEvent is
// looked up now. What it throws is reported, as an uncaught exception is, and
// the dispatch goes on to the next: a listener's exception never reaches
// dispatchEvent's caller or keeps the listeners after it from running.
void callListener(Rooted<Value>& listener, Rooted<Value>& self, Rooted<Value>& ev) {
    RootedBlock callArgs(1);
    callArgs.set(0, ev.get());
    auto* swapCurrent = rtEventHooks().swapCurrent;
    Rooted<Value> previous{swapCurrent ? swapCurrent(ev.get()) : Value::fromUndefined()};
    Value caught;
    const bool threw = rtTryCatch(
        [&] {
            if (rtIsCallableValue(listener.get())) {
                bronze_dynamic_call(listener.get().rawBits(), self.get().rawBits(), 1, callArgs.data());
                return;
            }
            Rooted<Value> hk{rtMakeString("handleEvent")};
            Rooted<Value> hf{Value(bronze_elem_get(listener.get().rawBits(), hk.get().rawBits()))};
            if (!rtIsCallableValue(hf.get())) {
                rtThrowTypeError("The listener's handleEvent is not a function");
            }
            bronze_dynamic_call(hf.get().rawBits(), listener.get().rawBits(), 1, callArgs.data());
        },
        caught);
    if (threw) {
        Rooted<Value> thrown{caught};
        if (!rtReportUncaught(thrown.get())) {
            const std::string text = rtUncaughtText(thrown.get());
            std::fflush(stdout);
            std::fprintf(stderr, "%s in an event listener\n", text.c_str());
            std::fflush(stderr);
        }
    }
    if (swapCurrent) swapCurrent(previous.get());
}

// The target's listeners of one kind (capture, then bubble), those present as
// the kind's turn comes.
void runListeners(Rooted<Value>& self, Rooted<Value>& ev, const std::string& evType, bool capture) {
    // Snapshot the matching listeners (cb, once, passive).
    Rooted<Value> snap{Value::fromUndefined()};
    {
        Rooted<Value> arrVal{getSlot(self, TargetSlot::Listeners)};
        const uint32_t len = arrVal.get().asObject<ArrayHeader>()->length;
        for (uint32_t i = 0; i + 4 < len; i += 5) {
            Value lt = arrVal.get().asObject<ArrayHeader>()->getElem(i);
            if (!lt.isString() ||
                (bronze_truthy(arrVal.get().asObject<ArrayHeader>()->getElem(i + 2).rawBits()) != 0) !=
                    capture ||
                rtUtf8Chars(lt.asString<StringHeader>()) != evType) {
                continue;
            }
            if (snap.get().isUndefined()) {
                snap.set(Value::fromObject(ArrayHeader::create(rtHeap(), 6)));
            }
            const uint32_t dst = snap.get().asObject<ArrayHeader>()->length;
            const uint32_t from[3] = {i + 1, i + 3, i + 4};
            for (uint32_t k = 0; k < 3; ++k) {
                Rooted<Value> elem{arrVal.get().asObject<ArrayHeader>()->getElem(from[k])};
                snap.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst + k, elem);
            }
        }
    }
    if (snap.get().isUndefined()) return;

    const uint32_t slen = snap.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i + 2 < slen; i += 3) {
        if (isTrueSlot(ev.get(), EventSlot::StopImmediate)) break;
        Rooted<Value> cb{snap.get().asObject<ArrayHeader>()->getElem(i)};
        const bool once =
            bronze_truthy(snap.get().asObject<ArrayHeader>()->getElem(i + 1).rawBits()) != 0;
        const bool passive =
            bronze_truthy(snap.get().asObject<ArrayHeader>()->getElem(i + 2).rawBits()) != 0;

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

        if (passive) setState(ev.get(), kEventPassive, true);
        callListener(cb, self, ev);
        if (passive) setState(ev.get(), kEventPassive, false);
    }
}

uint64_t dispatchStamped(Rooted<Value>& self, Rooted<Value>& ev, Rooted<Value>& handler) {
    const std::string evType =
        rtUtf8Chars(getSlot(ev, EventSlot::Type).asString<StringHeader>());
    setSlot(ev, EventSlot::Target, self.get());
    setSlot(ev, EventSlot::CurrentTarget, self.get());
    setSlot(ev, EventSlot::EventPhase, Value::fromDouble(2.0));  // AT_TARGET
    setState(ev.get(), kEventDispatching, true);

    // A stop asked for before the dispatch, or by a capture listener, keeps
    // what comes after it from running.
    if (!isTrueSlot(ev.get(), EventSlot::StopProp)) {
        if (rtIsCallableValue(handler.get())) callListener(handler, self, ev);
        if (!isTrueSlot(ev.get(), EventSlot::StopImmediate)) runListeners(self, ev, evType, true);
        if (!isTrueSlot(ev.get(), EventSlot::StopProp)) runListeners(self, ev, evType, false);
    }

    setState(ev.get(), kEventDispatching, false);
    setSlot(ev, EventSlot::StopProp, Value::fromBool(false));
    setSlot(ev, EventSlot::StopImmediate, Value::fromBool(false));
    setSlot(ev, EventSlot::EventPhase, Value::fromDouble(0.0));
    setSlot(ev, EventSlot::CurrentTarget, Value::fromNull());
    return Value::fromBool(!isTrueSlot(ev.get(), EventSlot::DefaultPrevented)).rawBits();
}

}  // namespace

double eventNowMs() {
    if (auto* now = rtEventHooks().now) return now();
    static const auto t0 = std::chrono::steady_clock::now();
    const auto dt = std::chrono::steady_clock::now() - t0;
    return std::chrono::duration<double, std::milli>(dt).count();
}

// `isTrusted` is [LegacyUnforgeable]: an accessor each event has of its own.
void defineEventIsTrusted(Rooted<Value>& ev) {
    Rooted<Value> key{rtMakeString("isTrusted")};
    Rooted<Value> getter{rtNativeFunction(eventIsTrustedGet, 0, "get isTrusted", 0)};
    Rooted<Value> setter{Value::fromUndefined()};
    ObjectHeader::defineAccessor(rtHeap(), rtArena(), ev, key, getter, setter,
                                 /*enumerable=*/true, /*configurable=*/false);
}

bool isEventObj(Value v) noexcept { return isEventValue(v); }

uint32_t eventStateBits(Value ev) noexcept {
    uint32_t bits = stateOf(ev);
    if (isTrueSlot(ev, EventSlot::Bubbles)) bits |= kEventBubbles;
    if (isTrueSlot(ev, EventSlot::Cancelable)) bits |= kEventCancelable;
    if (isTrueSlot(ev, EventSlot::Composed)) bits |= kEventComposed;
    if (isTrueSlot(ev, EventSlot::DefaultPrevented)) bits |= kEventCanceled;
    if (isTrueSlot(ev, EventSlot::StopProp)) bits |= kEventStopped;
    if (isTrueSlot(ev, EventSlot::StopImmediate)) bits |= kEventStoppedNow;
    return bits;
}

void setEventStateBits(Value ev, uint32_t bits, bool on) noexcept {
    setState(ev, bits & (kEventPassive | kEventTrusted | kEventDispatching | kEventUninitialized), on);
    auto* o = ev.asObject<ObjectHeader>();
    if (bits & kEventCanceled) o->setInternalSlot(EventSlot::DefaultPrevented, Value::fromBool(on));
    if (bits & kEventStopped) o->setInternalSlot(EventSlot::StopProp, Value::fromBool(on));
    if (bits & kEventStoppedNow) o->setInternalSlot(EventSlot::StopImmediate, Value::fromBool(on));
}

void setEventStepSlots(Value ev, Value target, Value currentTarget, double phase) noexcept {
    auto* o = ev.asObject<ObjectHeader>();
    o->setInternalSlot(EventSlot::Target, target);
    o->setInternalSlot(EventSlot::CurrentTarget, currentTarget);
    o->setInternalSlot(EventSlot::EventPhase, Value::fromDouble(phase));
}

Value eventTypeValue(Value ev) noexcept {
    return ev.asObject<ObjectHeader>()->internalSlot(EventSlot::Type);
}

Value createEventInstance(Rooted<Value>& proto, Rooted<Value>& typeStr, uint32_t bits) {
    Shape* shape = proto.get().isObject()
                       ? rtDefaultRootShapeForPrototype(proto.get())
                       : webBuiltins().eventCtor.asObject<FunctionHeader>()->instance_shape;
    Rooted<Value> detail{Value::fromNull()};
    Rooted<Value> ev{createEventObj(shape, kBrandEvent, typeStr, (bits & kEventBubbles) != 0,
                                    (bits & kEventCancelable) != 0, (bits & kEventComposed) != 0, detail)};
    setState(ev.get(), bits & (kEventTrusted | kEventUninitialized), true);
    return ev.get();
}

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
    // The constructors take what they are called with (no padding to their
    // `length`), so `new Event()` is seen to have no type.
    buildWebClass("Event", eventCtorImpl, 1, w.eventCtor, w.eventProto, Value::fromUndefined(),
                  /*arity=*/0);
    {
        Rooted<Value> ctor{w.eventCtor};
        rtEnsureFunctionProperties(ctor);
        Rooted<Value> proto{w.eventProto};
        setProtoGetter(proto, "type", eventTypeGet);
        setProtoGetter(proto, "target", eventTargetGet);
        setProtoGetter(proto, "srcElement", eventSrcElementGet);
        setProtoGetter(proto, "currentTarget", eventCurrentTargetGet);
        setProtoGetter(proto, "eventPhase", eventPhaseGet);
        setProtoGetter(proto, "bubbles", eventBubblesGet);
        setProtoGetter(proto, "cancelable", eventCancelableGet);
        setProtoGetter(proto, "composed", eventComposedGet);
        setProtoGetter(proto, "defaultPrevented", eventDefaultPreventedGet);
        setProtoGetter(proto, "timeStamp", eventTimeStampGet);
        setProtoAccessor(proto, "returnValue", eventReturnValueGet, eventReturnValueSet);
        setProtoAccessor(proto, "cancelBubble", eventCancelBubbleGet, eventCancelBubbleSet);
        setProtoMethod(proto, "preventDefault", eventPreventDefault, 0, 0);
        setProtoMethod(proto, "stopPropagation", eventStopPropagation, 0, 0);
        setProtoMethod(proto, "stopImmediatePropagation", eventStopImmediatePropagation, 0, 0);
        setProtoMethod(proto, "composedPath", eventComposedPath, 0, 0);
        setProtoMethod(proto, "initEvent", eventInitEvent, 0, 1);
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
                  w.eventProto, /*arity=*/0);
    {
        Rooted<Value> proto{w.customEventProto};
        setProtoGetter(proto, "detail", customEventDetailGet);
        setProtoMethod(proto, "initCustomEvent", customEventInit, 0, 1);
        w.customEventProto = proto.get();
    }

    buildWebClass("EventTarget", eventTargetCtorImpl, 0, w.eventTargetCtor, w.eventTargetProto);
    {
        Rooted<Value> proto{w.eventTargetProto};
        setProtoMethod(proto, "addEventListener", eventTargetAdd, 0, 2);
        setProtoMethod(proto, "removeEventListener", eventTargetRemove, 0, 2);
        setProtoMethod(proto, "dispatchEvent", eventTargetDispatch, 0, 1);
        w.eventTargetProto = proto.get();
    }
}

}  // namespace bronze::runtime::web_detail
