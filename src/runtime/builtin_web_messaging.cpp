#include "runtime/builtin_web_internal.h"

#include <cstdint>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/integrity.h"
#include "runtime/iterator.h"
#include "runtime/microtask.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

constexpr double kBrandMessageChannel = 9007199254740952.0;

// Slots 0..13 MUST match EventSlot in builtin_web_events.cpp identically.
namespace MsgEventSlot {
enum : uint32_t {
    Brand = 0,
    Type = 1,
    Target = 2,
    CurrentTarget = 3,
    EventPhase = 4,
    Bubbles = 5,
    Cancelable = 6,
    Composed = 7,
    DefaultPrevented = 8,
    StopProp = 9,
    StopImmediate = 10,
    State = 11,
    TimeStamp = 12,
    Detail = 13,
    Data = 14,
    Origin = 15,
    LastEventId = 16,
    Source = 17,
    Ports = 18,
    kCount = 19,
};
}

// Slots 0..1 MUST match TargetSlot in builtin_web_events.cpp identically.
namespace PortSlot {
enum : uint32_t {
    Brand = 0,
    Listeners = 1,
    Peer = 2,
    Queue = 3,
    QueueHead = 4,
    Started = 5,
    Closed = 6,
    Neutered = 7,
    OnMessage = 8,
    OnMessageError = 9,
    OnMessageBridge = 10,
    OnMessageErrorBridge = 11,
    DrainScheduled = 12,
    kCount = 13,
};
}

namespace ChannelSlot {
enum : uint32_t { Brand = 0, Port1 = 1, Port2 = 2, kCount = 3 };
}

inline Value getSlot(Rooted<Value>& o, uint32_t s) noexcept {
    return o.get().asObject<ObjectHeader>()->internalSlot(s);
}
inline void setSlot(Rooted<Value>& o, uint32_t s, Value v) noexcept {
    o.get().asObject<ObjectHeader>()->setInternalSlot(s, v);
}
inline double getNum(Rooted<Value>& o, uint32_t s) noexcept {
    const Value v = getSlot(o, s);
    return v.isNumber() ? v.asNumber() : 0.0;
}
inline bool getBool(Rooted<Value>& o, uint32_t s) noexcept {
    return bronze_truthy(getSlot(o, s).rawBits()) != 0;
}

bool isMsgEvent(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == MsgEventSlot::kCount &&
           o->internalSlot(0).rawBits() == Value::fromDouble(kBrandMessageEvent).rawBits();
}

bool isPort(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == PortSlot::kCount &&
           o->internalSlot(0).rawBits() == Value::fromDouble(kBrandMessagePort).rawBits();
}

bool isChannel(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == ChannelSlot::kCount &&
           o->internalSlot(0).rawBits() == Value::fromDouble(kBrandMessageChannel).rawBits();
}

// ---- MessageEvent -----------------------------------------------------------

// A `sequence<MessagePort>` argument, read into `out`, an array of our own.
void readPorts(Rooted<Value>& source, Rooted<Value>& out) {
    Rooted<Value> rec{rtOpenIterator(source.get())};
    rtCloseIteratorOnThrow(rec, [&] {
        while (bronze_iter_step(rec.get().rawBits())) {
            Rooted<Value> item{Value(bronze_iter_value(rec.get().rawBits()))};
            if (!isPort(item.get())) rtThrowTypeError("a MessageEvent's ports must be MessagePorts");
            const uint32_t idx = out.get().asObject<ArrayHeader>()->length;
            out.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, item);
        }
    });
}

// `portsArr` is an array nothing else holds; reading `ports` freezes it.
Value createMessageEventObj(Rooted<Value>& typeStr, Rooted<Value>& dataVal,
                            Rooted<Value>& originStr, Rooted<Value>& lastEventIdStr,
                            Rooted<Value>& sourceVal, Rooted<Value>& portsArr, bool bubbles,
                            bool cancelable, bool composed, Shape* customShape = nullptr) {
    Shape* shape = customShape ? customShape : rtRootShapeForPrototype(webBuiltins().messageEventProto);
    ObjectHeader* inst =
        ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(), shape, MsgEventSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> ev{Value::fromObject(inst)};
    setSlot(ev, MsgEventSlot::Brand, Value::fromDouble(kBrandMessageEvent));
    setSlot(ev, MsgEventSlot::Type, typeStr.get());
    setSlot(ev, MsgEventSlot::Target, Value::fromNull());
    setSlot(ev, MsgEventSlot::CurrentTarget, Value::fromNull());
    setSlot(ev, MsgEventSlot::EventPhase, Value::fromDouble(0.0));
    setSlot(ev, MsgEventSlot::Bubbles, Value::fromBool(bubbles));
    setSlot(ev, MsgEventSlot::Cancelable, Value::fromBool(cancelable));
    setSlot(ev, MsgEventSlot::Composed, Value::fromBool(composed));
    setSlot(ev, MsgEventSlot::DefaultPrevented, Value::fromBool(false));
    setSlot(ev, MsgEventSlot::StopProp, Value::fromBool(false));
    setSlot(ev, MsgEventSlot::StopImmediate, Value::fromBool(false));
    setSlot(ev, MsgEventSlot::State, Value::fromDouble(0.0));
    setSlot(ev, MsgEventSlot::TimeStamp, Value::fromDouble(eventNowMs()));
    setSlot(ev, MsgEventSlot::Detail, Value::fromNull());
    setSlot(ev, MsgEventSlot::Data, dataVal.get());
    setSlot(ev, MsgEventSlot::Origin, originStr.get());
    setSlot(ev, MsgEventSlot::LastEventId, lastEventIdStr.get());
    setSlot(ev, MsgEventSlot::Source, sourceVal.get());
    setSlot(ev, MsgEventSlot::Ports, portsArr.get());
    defineEventIsTrusted(ev);
    return ev.get();
}

uint64_t messageEventCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (!Value(thisBits).isObject()) {
        return rtThrowTypeError("Constructor MessageEvent requires 'new'").rawBits();
    }
    if (argc < 1) {
        return rtThrowTypeError("MessageEvent constructor requires type argument").rawBits();
    }
    if (!args[1].isObject() && !args[1].isUndefined() && !args[1].isNull()) {
        return rtThrowTypeError("MessageEvent constructor: the init argument is not an object").rawBits();
    }
    Shape* shape = subclassShapeOr(thisBits, webBuiltins().messageEventCtor);
    Rooted<Value> typeStr{rtValueToString(args[0])};
    Rooted<Value> dataVal{Value::fromNull()};
    Rooted<Value> originStr{rtMakeString("")};
    Rooted<Value> lastEventIdStr{rtMakeString("")};
    Rooted<Value> sourceVal{Value::fromNull()};
    Rooted<Value> portsArr{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    bool bubbles = false;
    bool cancelable = false;
    bool composed = false;

    if (argc >= 2 && args[1].isObject()) {
        Rooted<Value> init{args[1]};
        auto readBool = [&](const char* k) -> bool {
            Rooted<Value> key{rtMakeString(k)};
            return bronze_truthy(bronze_elem_get(init.get().rawBits(), key.get().rawBits())) != 0;
        };
        bubbles = readBool("bubbles");
        cancelable = readBool("cancelable");
        composed = readBool("composed");
        {
            Rooted<Value> k{rtMakeString("data")};
            Value v(bronze_elem_get(init.get().rawBits(), k.get().rawBits()));
            if (!v.isUndefined()) dataVal.set(v);
        }
        {
            Rooted<Value> k{rtMakeString("origin")};
            Value v(bronze_elem_get(init.get().rawBits(), k.get().rawBits()));
            if (!v.isUndefined()) originStr.set(rtValueToString(v));
        }
        {
            Rooted<Value> k{rtMakeString("lastEventId")};
            Value v(bronze_elem_get(init.get().rawBits(), k.get().rawBits()));
            if (!v.isUndefined()) lastEventIdStr.set(rtValueToString(v));
        }
        {
            Rooted<Value> k{rtMakeString("source")};
            Value v(bronze_elem_get(init.get().rawBits(), k.get().rawBits()));
            if (!v.isUndefined()) sourceVal.set(v);
        }
        {
            Rooted<Value> k{rtMakeString("ports")};
            Rooted<Value> pv{Value(bronze_elem_get(init.get().rawBits(), k.get().rawBits()))};
            if (!pv.get().isUndefined()) readPorts(pv, portsArr);
        }
    }
    return createMessageEventObj(typeStr, dataVal, originStr, lastEventIdStr, sourceVal, portsArr,
                                 bubbles, cancelable, composed, shape)
        .rawBits();
}

uint64_t msgEventGetSlot(uint64_t t, uint32_t slot, const char* name) {
    Value self(t);
    if (!isMsgEvent(self)) {
        std::string msg = std::string("MessageEvent.prototype.") + name + ": incompatible receiver";
        return rtThrowTypeError(msg).rawBits();
    }
    return self.asObject<ObjectHeader>()->internalSlot(slot).rawBits();
}

uint64_t msgEventGetData(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    return msgEventGetSlot(t, MsgEventSlot::Data, "data");
}
uint64_t msgEventGetOrigin(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    return msgEventGetSlot(t, MsgEventSlot::Origin, "origin");
}
uint64_t msgEventGetLastEventId(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    return msgEventGetSlot(t, MsgEventSlot::LastEventId, "lastEventId");
}
uint64_t msgEventGetSource(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    return msgEventGetSlot(t, MsgEventSlot::Source, "source");
}
// A FrozenArray: one array, the same at every read. Frozen when first read,
// because a frozen array's shape is never freed and most events are never asked.
uint64_t msgEventGetPorts(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> ports{Value(msgEventGetSlot(t, MsgEventSlot::Ports, "ports"))};
    if (ports.get().isObject() && ports.get().asObject<HeapObjectHeader>()->flags == HeapKind::Array &&
        rtIntegrityLevel(ports.get()) != IntegrityLevel::Frozen) {
        rtFreezeObject(ports.get());
    }
    return ports.get().rawBits();
}

// initMessageEvent(type, bubbles, cancelable, data, origin, lastEventId,
// source, ports), HTML's legacy initializer.
uint64_t msgEventInit(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    if (!isMsgEvent(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("MessageEvent.initMessageEvent: 1 argument required").rawBits();
    Rooted<Value> typeStr{rtValueToString(args[0])};
    Rooted<Value> originStr{args[4].isUndefined() ? rtMakeString("") : rtValueToString(args[4])};
    Rooted<Value> idStr{args[5].isUndefined() ? rtMakeString("") : rtValueToString(args[5])};
    Rooted<Value> ports{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    if (args[7].isObject()) {
        Rooted<Value> given{args[7]};
        readPorts(given, ports);
    }
    if ((eventStateBits(self.get()) & kEventDispatching) != 0) return Value::fromUndefined().rawBits();
    setSlot(self, MsgEventSlot::Type, typeStr.get());
    setSlot(self, MsgEventSlot::Target, Value::fromNull());
    setSlot(self, MsgEventSlot::Bubbles, Value::fromBool(bronze_truthy(args[1].rawBits()) != 0));
    setSlot(self, MsgEventSlot::Cancelable, Value::fromBool(bronze_truthy(args[2].rawBits()) != 0));
    setEventStateBits(self.get(),
                      kEventStopped | kEventStoppedNow | kEventCanceled | kEventUninitialized | kEventTrusted,
                      false);
    setSlot(self, MsgEventSlot::Data, args[3].isUndefined() ? Value::fromNull() : args[3]);
    setSlot(self, MsgEventSlot::Origin, originStr.get());
    setSlot(self, MsgEventSlot::LastEventId, idStr.get());
    setSlot(self, MsgEventSlot::Source, args[6].isUndefined() ? Value::fromNull() : args[6]);
    setSlot(self, MsgEventSlot::Ports, ports.get());
    return Value::fromUndefined().rawBits();
}

// ---- MessagePort & MessageChannel -------------------------------------------

bool portQueueEmpty(Rooted<Value>& port) noexcept {
    const Value q = getSlot(port, PortSlot::Queue);
    const uint32_t head = static_cast<uint32_t>(getNum(port, PortSlot::QueueHead));
    return head >= q.asObject<ArrayHeader>()->length;
}

void schedulePortDrain(Rooted<Value>& port);

// Takes the oldest queued message off a port whose queue is not empty.
void takeQueued(Rooted<Value>& port, Rooted<Value>& data, Rooted<Value>& ports) {
    Rooted<Value> q{getSlot(port, PortSlot::Queue)};
    const uint32_t head = static_cast<uint32_t>(getNum(port, PortSlot::QueueHead));
    data.set(q.get().asObject<ArrayHeader>()->getElem(head));
    ports.set(q.get().asObject<ArrayHeader>()->getElem(head + 1));
    const uint32_t nextHead = head + 2;
    if (nextHead >= q.get().asObject<ArrayHeader>()->length) {
        Rooted<Value> empty{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
        setSlot(port, PortSlot::Queue, empty.get());
        setSlot(port, PortSlot::QueueHead, Value::fromDouble(0.0));
    } else {
        setSlot(port, PortSlot::QueueHead, Value::fromDouble(static_cast<double>(nextHead)));
        schedulePortDrain(port);
    }
}

uint64_t drainPortTask(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> port{Value(envBits)};
    setSlot(port, PortSlot::DrainScheduled, Value::fromBool(false));
    if (!isPort(port.get())) return Value::fromUndefined().rawBits();
    if (!getBool(port, PortSlot::Started) || getBool(port, PortSlot::Closed) ||
        getBool(port, PortSlot::Neutered)) {
        return Value::fromUndefined().rawBits();
    }
    if (portQueueEmpty(port)) return Value::fromUndefined().rawBits();

    Rooted<Value> dataVal{Value::fromUndefined()};
    Rooted<Value> portsArr{Value::fromUndefined()};
    takeQueued(port, dataVal, portsArr);

    Rooted<Value> typeStr{rtMakeString("message")};
    Rooted<Value> emptyStr{rtMakeString("")};
    Rooted<Value> nullVal{Value::fromNull()};
    Rooted<Value> ev{createMessageEventObj(typeStr, dataVal, emptyStr, emptyStr, nullVal, portsArr,
                                           /*bubbles=*/false, /*cancelable=*/false,
                                           /*composed=*/false)};
    setEventStateBits(ev.get(), kEventTrusted, true);
    dispatchEventOnTarget(port, ev);
    return Value::fromUndefined().rawBits();
}

void schedulePortDrain(Rooted<Value>& port) {
    if (getBool(port, PortSlot::DrainScheduled)) return;
    if (!getBool(port, PortSlot::Started) || getBool(port, PortSlot::Closed) ||
        getBool(port, PortSlot::Neutered) || portQueueEmpty(port)) {
        return;
    }
    setSlot(port, PortSlot::DrainScheduled, Value::fromBool(true));
    Rooted<Value> job{rtMakeNativeClosure(drainPortTask, port, 0)};
    // A posted message is a task (HTML 9.4.3): after the microtasks queued
    // with it. Without a host loop to take the task, a microtask.
    if (rtPostHostTask(job.get())) return;
    rtEnqueueReactionJob(job.get(), Value::fromUndefined(), Value::fromUndefined(), false);
}

void startPort(Rooted<Value>& port) {
    if (getBool(port, PortSlot::Closed) || getBool(port, PortSlot::Neutered)) return;
    setSlot(port, PortSlot::Started, Value::fromBool(true));
    schedulePortDrain(port);
}

uint64_t portCtorImpl(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return webIllegalConstructor("MessagePort");
}

uint64_t portStart(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!isPort(self.get())) {
        return rtThrowTypeError("MessagePort.prototype.start: incompatible receiver").rawBits();
    }
    startPort(self);
    return Value::fromUndefined().rawBits();
}

uint64_t portClose(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!isPort(self.get())) {
        return rtThrowTypeError("MessagePort.prototype.close: incompatible receiver").rawBits();
    }
    setSlot(self, PortSlot::Closed, Value::fromBool(true));
    Rooted<Value> peer{getSlot(self, PortSlot::Peer)};
    if (isPort(peer.get())) {
        setSlot(peer, PortSlot::Peer, Value::fromUndefined());
    }
    setSlot(self, PortSlot::Peer, Value::fromUndefined());
    return Value::fromUndefined().rawBits();
}

uint64_t portPostMessage(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isPort(self.get())) {
        return rtThrowTypeError("MessagePort.prototype.postMessage: incompatible receiver")
            .rawBits();
    }
    if (argc < 1) {
        return rtThrowTypeError("MessagePort.prototype.postMessage requires at least 1 argument")
            .rawBits();
    }
    Rooted<Value> msg{args[0]};
    Rooted<Value> transferVal{Value::fromUndefined()};
    if (argc >= 2 && !args[1].isUndefined() && !args[1].isNull()) {
        if (!args[1].isObject()) {
            return rtThrowTypeError("postMessage transfer/options must be an object or iterable")
                .rawBits();
        }
        Rooted<Value> arg1{args[1]};
        Rooted<Value> symIter{Value::fromSymbol(rtSymbolIterator())};
        Value iterFn(bronze_elem_get(arg1.get().rawBits(), symIter.get().rawBits()));
        if (rtIsCallableValue(iterFn)) {
            transferVal.set(arg1.get());
        } else {
            Rooted<Value> tk{rtMakeString("transfer")};
            transferVal.set(Value(bronze_elem_get(arg1.get().rawBits(), tk.get().rawBits())));
        }
    }

    Rooted<Value> peer{getSlot(self, PortSlot::Peer)};
    Rooted<Value> outPorts{Value::fromUndefined()};
    Rooted<Value> cloned{structuredCloneWithTransfer(msg, transferVal, self.get(),
                                                     Value::fromUndefined(), outPorts)};

    if (getBool(self, PortSlot::Closed) || getBool(self, PortSlot::Neutered)) {
        return Value::fromUndefined().rawBits();
    }
    if (!isPort(peer.get()) || getBool(peer, PortSlot::Closed) ||
        getBool(peer, PortSlot::Neutered)) {
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> q{getSlot(peer, PortSlot::Queue)};
    const uint32_t idx = q.get().asObject<ArrayHeader>()->length;
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, cloned);
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx + 1, outPorts);
    if (getBool(peer, PortSlot::Started)) {
        schedulePortDrain(peer);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t portOnMessageBridgeFn(uint64_t envBits, uint64_t thisBits, uint32_t argc,
                               const uint64_t* argv) {
    Rooted<Value> env{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> port{env.get().asObject<ArrayHeader>()->getElem(0)};
    const uint32_t slot = static_cast<uint32_t>(
        env.get().asObject<ArrayHeader>()->getElem(1).asNumber());
    Rooted<Value> handler{getSlot(port, slot)};
    if (rtIsCallableValue(handler.get())) {
        RootedBlock cargs(argc);
        for (uint32_t i = 0; i < argc; ++i) cargs.set(i, args[i]);
        bronze_dynamic_call(handler.get().rawBits(), thisBits, argc, cargs.data());
    }
    return Value::fromUndefined().rawBits();
}

uint64_t portSetEventHandler(uint64_t thisBits, uint32_t argc, const uint64_t* argv,
                             uint32_t handlerSlot, uint32_t bridgeSlot, const char* evName,
                             bool autoStart) {
    Rooted<Value> self{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isPort(self.get())) {
        return rtThrowTypeError("MessagePort handler setter: incompatible receiver").rawBits();
    }
    Rooted<Value> val{argc > 0 ? args[0] : Value::fromNull()};
    if (rtIsCallableValue(val.get())) {
        setSlot(self, handlerSlot, val.get());
        if (getSlot(self, bridgeSlot).isUndefined()) {
            Rooted<Value> env{Value::fromObject(ArrayHeader::create(rtHeap(), 2))};
            env.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, self);
            Rooted<Value> slotVal{Value::fromDouble(static_cast<double>(handlerSlot))};
            env.get().asObject<ArrayHeader>()->setElem(rtHeap(), 1, slotVal);
            Rooted<Value> bridge{rtMakeNativeClosure(portOnMessageBridgeFn, env, 1)};
            setSlot(self, bridgeSlot, bridge.get());
            Rooted<Value> ak{rtMakeString("addEventListener")};
            Rooted<Value> afn{Value(bronze_elem_get(self.get().rawBits(), ak.get().rawBits()))};
            RootedBlock cargs(2);
            cargs.set(0, rtMakeString(evName));
            cargs.set(1, bridge.get());
            bronze_dynamic_call(afn.get().rawBits(), self.get().rawBits(), 2, cargs.data());
        }
    } else {
        setSlot(self, handlerSlot, Value::fromNull());
        Rooted<Value> bridge{getSlot(self, bridgeSlot)};
        if (!bridge.get().isUndefined()) {
            setSlot(self, bridgeSlot, Value::fromUndefined());
            Rooted<Value> rk{rtMakeString("removeEventListener")};
            Rooted<Value> rfn{Value(bronze_elem_get(self.get().rawBits(), rk.get().rawBits()))};
            RootedBlock cargs(2);
            cargs.set(0, rtMakeString(evName));
            cargs.set(1, bridge.get());
            bronze_dynamic_call(rfn.get().rawBits(), self.get().rawBits(), 2, cargs.data());
        }
    }
    if (autoStart) startPort(self);
    return Value::fromUndefined().rawBits();
}

uint64_t portGetOnMessage(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(t)};
    if (!isPort(self.get())) {
        return rtThrowTypeError("MessagePort.prototype.onmessage: incompatible receiver").rawBits();
    }
    return getSlot(self, PortSlot::OnMessage).rawBits();
}

uint64_t portSetOnMessage(uint64_t, uint64_t t, uint32_t c, const uint64_t* v) {
    return portSetEventHandler(t, c, v, PortSlot::OnMessage, PortSlot::OnMessageBridge, "message",
                               /*autoStart=*/true);
}

uint64_t portGetOnMessageError(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(t)};
    if (!isPort(self.get())) {
        return rtThrowTypeError("MessagePort.prototype.onmessageerror: incompatible receiver")
            .rawBits();
    }
    return getSlot(self, PortSlot::OnMessageError).rawBits();
}

uint64_t portSetOnMessageError(uint64_t, uint64_t t, uint32_t c, const uint64_t* v) {
    return portSetEventHandler(t, c, v, PortSlot::OnMessageError, PortSlot::OnMessageErrorBridge,
                               "messageerror", /*autoStart=*/false);
}

uint64_t channelCtorImpl(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> p1{createDetachedMessagePort()};
    Rooted<Value> p2{createDetachedMessagePort()};
    setSlot(p1, PortSlot::Peer, p2.get());
    setSlot(p2, PortSlot::Peer, p1.get());

    ObjectHeader* ch = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtRootShapeForPrototype(webBuiltins().messageChannelProto),
        ChannelSlot::kCount);
    ch->header.flags = HeapKind::Plain;
    ch->setInternalSlot(ChannelSlot::Brand, Value::fromDouble(kBrandMessageChannel));
    ch->setInternalSlot(ChannelSlot::Port1, p1.get());
    ch->setInternalSlot(ChannelSlot::Port2, p2.get());
    return Value::fromObject(ch).rawBits();
}

uint64_t channelGetPort1(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Value self(t);
    if (!isChannel(self)) {
        return rtThrowTypeError("MessageChannel.prototype.port1: incompatible receiver").rawBits();
    }
    return self.asObject<ObjectHeader>()->internalSlot(ChannelSlot::Port1).rawBits();
}

uint64_t channelGetPort2(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Value self(t);
    if (!isChannel(self)) {
        return rtThrowTypeError("MessageChannel.prototype.port2: incompatible receiver").rawBits();
    }
    return self.asObject<ObjectHeader>()->internalSlot(ChannelSlot::Port2).rawBits();
}

}  // namespace

bool isMessagePortValue(Value v) noexcept { return isPort(v); }

bool receiveMessageOnPort(Rooted<Value>& port, Rooted<Value>& message) {
    if (!isPort(port.get()) || getBool(port, PortSlot::Closed) || getBool(port, PortSlot::Neutered) ||
        portQueueEmpty(port)) {
        return false;
    }
    Rooted<Value> ports{Value::fromUndefined()};
    takeQueued(port, message, ports);
    return true;
}

Value createMessageEventInstance(Rooted<Value>& typeStr, Rooted<Value>& dataVal,
                                 Rooted<Value>& originStr, Rooted<Value>& lastEventIdStr,
                                 Rooted<Value>& sourceVal, Rooted<Value>& portsArr, bool bubbles,
                                 bool cancelable, bool composed) {
    const Value ev = createMessageEventObj(typeStr, dataVal, originStr, lastEventIdStr, sourceVal, portsArr,
                                           bubbles, cancelable, composed);
    setEventStateBits(ev, kEventTrusted, true);
    return ev;
}

bool isMessagePortNeutered(Value v) noexcept {
    if (!isPort(v)) return false;
    return bronze_truthy(v.asObject<ObjectHeader>()->internalSlot(PortSlot::Neutered).rawBits()) !=
           0;
}

Value createDetachedMessagePort() {
    ObjectHeader* p = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtRootShapeForPrototype(webBuiltins().messagePortProto),
        PortSlot::kCount);
    p->header.flags = HeapKind::Plain;
    Rooted<Value> port{Value::fromObject(p)};
    Rooted<Value> listeners{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    Rooted<Value> queue{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    setSlot(port, PortSlot::Brand, Value::fromDouble(kBrandMessagePort));
    setSlot(port, PortSlot::Listeners, listeners.get());
    setSlot(port, PortSlot::Peer, Value::fromUndefined());
    setSlot(port, PortSlot::Queue, queue.get());
    setSlot(port, PortSlot::QueueHead, Value::fromDouble(0.0));
    setSlot(port, PortSlot::Started, Value::fromBool(false));
    setSlot(port, PortSlot::Closed, Value::fromBool(false));
    setSlot(port, PortSlot::Neutered, Value::fromBool(false));
    setSlot(port, PortSlot::OnMessage, Value::fromNull());
    setSlot(port, PortSlot::OnMessageError, Value::fromNull());
    setSlot(port, PortSlot::OnMessageBridge, Value::fromUndefined());
    setSlot(port, PortSlot::OnMessageErrorBridge, Value::fromUndefined());
    setSlot(port, PortSlot::DrainScheduled, Value::fromBool(false));
    return port.get();
}

void completeMessagePortTransfer(Rooted<Value>& srcPort, Rooted<Value>& dstPort) {
    Rooted<Value> peer{getSlot(srcPort, PortSlot::Peer)};
    if (isPort(peer.get())) {
        setSlot(peer, PortSlot::Peer, dstPort.get());
        setSlot(dstPort, PortSlot::Peer, peer.get());
    }
    setSlot(srcPort, PortSlot::Peer, Value::fromUndefined());

    // Move any queued messages from srcPort to dstPort.
    Rooted<Value> srcQ{getSlot(srcPort, PortSlot::Queue)};
    const uint32_t srcHead = static_cast<uint32_t>(getNum(srcPort, PortSlot::QueueHead));
    const uint32_t srcLen = srcQ.get().asObject<ArrayHeader>()->length;
    if (srcHead < srcLen) {
        Rooted<Value> dstQ{getSlot(dstPort, PortSlot::Queue)};
        for (uint32_t i = srcHead; i < srcLen; ++i) {
            Rooted<Value> el{srcQ.get().asObject<ArrayHeader>()->getElem(i)};
            const uint32_t idx = dstQ.get().asObject<ArrayHeader>()->length;
            dstQ.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, el);
        }
    }
    Rooted<Value> emptyQ{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    setSlot(srcPort, PortSlot::Queue, emptyQ.get());
    setSlot(srcPort, PortSlot::QueueHead, Value::fromDouble(0.0));
    setSlot(srcPort, PortSlot::Neutered, Value::fromBool(true));
    setSlot(srcPort, PortSlot::Closed, Value::fromBool(true));
}

void initMessagingBuiltins() {
    auto& w = webBuiltins();
    buildWebClass("MessageEvent", messageEventCtorImpl, 1, w.messageEventCtor, w.messageEventProto,
                  w.eventProto, /*arity=*/0);
    {
        Rooted<Value> proto{w.messageEventProto};
        setProtoMethod(proto, "initMessageEvent", msgEventInit, 0, 1);
        setProtoGetter(proto, "data", msgEventGetData);
        setProtoGetter(proto, "origin", msgEventGetOrigin);
        setProtoGetter(proto, "lastEventId", msgEventGetLastEventId);
        setProtoGetter(proto, "source", msgEventGetSource);
        setProtoGetter(proto, "ports", msgEventGetPorts);
        w.messageEventProto = proto.get();
    }

    buildWebClass("MessagePort", portCtorImpl, 0, w.messagePortCtor, w.messagePortProto,
                  w.eventTargetProto);
    {
        Rooted<Value> proto{w.messagePortProto};
        setProtoMethod(proto, "postMessage", portPostMessage, 2, 1);
        setProtoMethod(proto, "start", portStart, 0, 0);
        setProtoMethod(proto, "close", portClose, 0, 0);
        setProtoAccessor(proto, "onmessage", portGetOnMessage, portSetOnMessage);
        setProtoAccessor(proto, "onmessageerror", portGetOnMessageError, portSetOnMessageError);
        w.messagePortProto = proto.get();
    }

    buildWebClass("MessageChannel", channelCtorImpl, 0, w.messageChannelCtor, w.messageChannelProto);
    {
        Rooted<Value> proto{w.messageChannelProto};
        setProtoGetter(proto, "port1", channelGetPort1);
        setProtoGetter(proto, "port2", channelGetPort2);
        w.messageChannelProto = proto.get();
    }
}

}  // namespace bronze::runtime::web_detail
