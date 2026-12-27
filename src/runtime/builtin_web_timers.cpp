#include "runtime/builtin_web_internal.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/host_globals.h"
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
#include "runtime/value.h"

namespace bronze::runtime {

namespace web_detail {

namespace {

using SteadyClock = std::chrono::steady_clock;

struct WebTimerEntry {
    uint64_t id = 0;
    SteadyClock::time_point due;
    std::chrono::milliseconds interval{0};
    bool repeating = false;
    Value callback = Value::fromUndefined();
    Value argsArr = Value::fromUndefined();
};

thread_local std::vector<WebTimerEntry> g_timers;
thread_local uint64_t g_nextTimerId = 1;
thread_local std::vector<Value> g_broadcastChannels;
thread_local bool g_timerRootsRegistered = false;

void ensureTimerRoots() {
    if (g_timerRootsRegistered) return;
    g_timerRootsRegistered = true;
    rtHeap().add_root_source([](const Heap::RootVisitor& visit) {
        for (auto& t : g_timers) {
            visit(t.callback);
            visit(t.argsArr);
        }
        for (Value& ch : g_broadcastChannels) visit(ch);
    });
}

std::chrono::milliseconds parseTimerDelay(uint32_t argc, const RootedArgs& args) {
    if (argc < 2 || args[1].isUndefined()) return std::chrono::milliseconds(0);
    double d = rtToNumber(args[1]);
    if (!std::isfinite(d) || d <= 0.0) return std::chrono::milliseconds(0);
    if (d > 2147483647.0) d = 2147483647.0;
    return std::chrono::milliseconds(static_cast<int64_t>(std::trunc(d)));
}

uint64_t scheduleTimer(uint32_t argc, const uint64_t* argv, bool repeating) {
    ensureTimerRoots();
    RootedArgs args{argc, argv};
    if (argc < 1 || !rtIsCallableValue(args[0])) {
        return rtThrowTypeError("Timer callback must be a function").rawBits();
    }
    const auto delay = parseTimerDelay(argc, args);
    const uint32_t extraCount = argc > 2 ? argc - 2 : 0;
    Rooted<Value> cb{args[0]};
    Rooted<Value> extra{Value::fromObject(ArrayHeader::create(rtHeap(), extraCount))};
    for (uint32_t i = 0; i < extraCount; ++i) {
        Rooted<Value> v{args[i + 2]};
        extra.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, v);
    }
    const uint64_t id = g_nextTimerId++;
    WebTimerEntry entry;
    entry.id = id;
    entry.due = SteadyClock::now() + delay;
    entry.interval = delay;
    entry.repeating = repeating;
    entry.callback = cb.get();
    entry.argsArr = extra.get();
    g_timers.push_back(entry);
    return Value::fromDouble(static_cast<double>(id)).rawBits();
}

void cancelTimerById(Value idVal) {
    if (idVal.isUndefined() || idVal.isNull()) return;
    const double d = rtToNumber(idVal);
    if (!std::isfinite(d) || d <= 0.0) return;
    const uint64_t id = static_cast<uint64_t>(std::trunc(d));
    for (size_t i = 0; i < g_timers.size(); ++i) {
        if (g_timers[i].id == id) {
            g_timers.erase(g_timers.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
    }
}

uint64_t webSetTimeout(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return scheduleTimer(argc, argv, /*repeating=*/false);
}

uint64_t webSetInterval(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return scheduleTimer(argc, argv, /*repeating=*/true);
}

uint64_t webClearTimeout(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc >= 1) cancelTimerById(args[0]);
    return Value::fromUndefined().rawBits();
}

uint64_t webClearInterval(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc >= 1) cancelTimerById(args[0]);
    return Value::fromUndefined().rawBits();
}

// ---- AbortSignal.timeout(ms) ------------------------------------------------

uint64_t abortTimeoutFireClosure(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> sig{Value(envBits)};
    Rooted<Value> reason{makeDomException("The operation was aborted due to timeout", "TimeoutError")};
    abortSignalTrigger(sig, reason);
    return Value::fromUndefined().rawBits();
}

uint64_t abortSignalStaticTimeout(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    ensureTimerRoots();
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("AbortSignal.timeout requires 1 argument").rawBits();
    const double d = rtToNumber(args[0]);
    if (!std::isfinite(d) || d < 0.0 || d > 9007199254740991.0) {
        return rtThrowTypeError("AbortSignal.timeout: invalid milliseconds argument").rawBits();
    }
    const int64_t ms = static_cast<int64_t>(std::trunc(d));
    Rooted<Value> sig{createAbortSignalInstance()};
    Rooted<Value> fireFn{rtMakeNativeClosure(abortTimeoutFireClosure, sig, 0)};
    // Under a host with timers of its own the signal is one of those: the
    // drain waits for the timers below, and would hold up the host's loop.
    Rooted<Value> hostTimeout{Value::fromUndefined()};
    if (Value found; rtHostGlobalLookup("setTimeout", found)) hostTimeout.set(found);
    if (rtIsCallableValue(hostTimeout.get())) {
        // (setTimeout takes a longer time for none at all.)
        constexpr int64_t kLongest = std::numeric_limits<int32_t>::max();
        RootedBlock timerArgs(2);
        timerArgs.set(0, fireFn.get());
        timerArgs.set(1, Value::fromDouble(static_cast<double>(std::min(ms, kLongest))));
        bronze_dynamic_call(hostTimeout.get().rawBits(), Value::fromUndefined().rawBits(), 2,
                            timerArgs.data());
        return sig.get().rawBits();
    }
    Rooted<Value> emptyArgs{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    WebTimerEntry entry;
    entry.id = g_nextTimerId++;
    entry.due = SteadyClock::now() + std::chrono::milliseconds(ms);
    entry.interval = std::chrono::milliseconds(0);
    entry.repeating = false;
    entry.callback = fireFn.get();
    entry.argsArr = emptyArgs.get();
    g_timers.push_back(entry);
    return sig.get().rawBits();
}

// ---- BroadcastChannel -------------------------------------------------------

// Slots 0..1 MUST match TargetSlot in builtin_web_events.cpp identically.
namespace BcSlot {
enum : uint32_t { Brand = 0, Listeners = 1, Name = 2, Closed = 3, OnMessage = 4, OnMessageError = 5, kCount = 6 };
}

bool isBroadcastChannel(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == BcSlot::kCount &&
           o->internalSlot(0).rawBits() == Value::fromDouble(kBrandBroadcastChannel).rawBits();
}

uint64_t bcDeliverThunk(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> env{Value(envBits)};
    auto* arr = env.get().asObject<ArrayHeader>();
    Rooted<Value> target{arr->getElem(0)};
    Rooted<Value> dataVal{arr->getElem(1)};
    if (!isBroadcastChannel(target.get())) return Value::fromUndefined().rawBits();
    if (bronze_truthy(target.get().asObject<ObjectHeader>()->internalSlot(BcSlot::Closed).rawBits()) != 0) {
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> typeStr{rtMakeString("message")};
    Rooted<Value> originStr{rtMakeString("")};
    Rooted<Value> lastIdStr{rtMakeString("")};
    Rooted<Value> sourceVal{Value::fromNull()};
    Rooted<Value> portsArr{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    Rooted<Value> ev{createMessageEventInstance(typeStr, dataVal, originStr, lastIdStr, sourceVal,
                                                portsArr, false, false, false)};
    Rooted<Value> handler{target.get().asObject<ObjectHeader>()->internalSlot(BcSlot::OnMessage)};
    dispatchEventOnTarget(target, ev, handler.get());
    return Value::fromUndefined().rawBits();
}

uint64_t broadcastChannelCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc,
                                  const uint64_t* argv) {
    ensureTimerRoots();
    RootedArgs args{argc, argv};
    if (argc < 1) {
        return rtThrowTypeError("BroadcastChannel constructor requires name argument").rawBits();
    }
    Rooted<Value> nameStr{rtValueToString(args[0])};
    Shape* shape = subclassShapeOr(thisBits, webBuiltins().broadcastChannelCtor);
    ObjectHeader* inst =
        ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(), shape, BcSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    initEventTargetSlots(self, kBrandBroadcastChannel);
    self.get().asObject<ObjectHeader>()->setInternalSlot(BcSlot::Name, nameStr.get());
    self.get().asObject<ObjectHeader>()->setInternalSlot(BcSlot::Closed, Value::fromBool(false));
    self.get().asObject<ObjectHeader>()->setInternalSlot(BcSlot::OnMessage, Value::fromNull());
    self.get().asObject<ObjectHeader>()->setInternalSlot(BcSlot::OnMessageError, Value::fromNull());
    g_broadcastChannels.push_back(self.get());
    return self.get().rawBits();
}

uint64_t bcGetName(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Value self(t);
    if (!isBroadcastChannel(self)) return rtThrowTypeError("Illegal invocation").rawBits();
    return self.asObject<ObjectHeader>()->internalSlot(BcSlot::Name).rawBits();
}

uint64_t bcGetOnMessage(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Value self(t);
    if (!isBroadcastChannel(self)) return rtThrowTypeError("Illegal invocation").rawBits();
    return self.asObject<ObjectHeader>()->internalSlot(BcSlot::OnMessage).rawBits();
}

uint64_t bcSetOnMessage(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    RootedArgs args{argc, argv};
    if (!isBroadcastChannel(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    Value v = (argc > 0 && rtIsCallableValue(args[0])) ? args[0] : Value::fromNull();
    self.get().asObject<ObjectHeader>()->setInternalSlot(BcSlot::OnMessage, v);
    return Value::fromUndefined().rawBits();
}

uint64_t bcGetOnMessageError(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Value self(t);
    if (!isBroadcastChannel(self)) return rtThrowTypeError("Illegal invocation").rawBits();
    return self.asObject<ObjectHeader>()->internalSlot(BcSlot::OnMessageError).rawBits();
}

uint64_t bcSetOnMessageError(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    RootedArgs args{argc, argv};
    if (!isBroadcastChannel(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    Value v = (argc > 0 && rtIsCallableValue(args[0])) ? args[0] : Value::fromNull();
    self.get().asObject<ObjectHeader>()->setInternalSlot(BcSlot::OnMessageError, v);
    return Value::fromUndefined().rawBits();
}

uint64_t bcClose(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(t)};
    if (!isBroadcastChannel(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    self.get().asObject<ObjectHeader>()->setInternalSlot(BcSlot::Closed, Value::fromBool(true));
    for (size_t i = 0; i < g_broadcastChannels.size(); ++i) {
        if (g_broadcastChannels[i].rawBits() == self.get().rawBits()) {
            g_broadcastChannels.erase(g_broadcastChannels.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    return Value::fromUndefined().rawBits();
}

uint64_t bcPostMessage(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    RootedArgs args{argc, argv};
    if (!isBroadcastChannel(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    if (bronze_truthy(self.get().asObject<ObjectHeader>()->internalSlot(BcSlot::Closed).rawBits()) != 0) {
        rtThrow(makeDomException("BroadcastChannel is closed", "InvalidStateError"));
    }
    Rooted<Value> msg{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> noTransfer{Value::fromUndefined()};
    Rooted<Value> outPorts{Value::fromUndefined()};
    // Validate clonability synchronously even when there are no peer channels.
    (void)structuredCloneWithTransfer(msg, noTransfer, Value::fromUndefined(),
                                      Value::fromUndefined(), outPorts);

    const std::string myName = rtUtf8Chars(
        self.get().asObject<ObjectHeader>()->internalSlot(BcSlot::Name).asString<StringHeader>());
    Rooted<Value> peers{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    for (const Value& ch : g_broadcastChannels) {
        if (ch.rawBits() == self.get().rawBits()) continue;
        if (!isBroadcastChannel(ch)) continue;
        if (bronze_truthy(ch.asObject<ObjectHeader>()->internalSlot(BcSlot::Closed).rawBits()) != 0) {
            continue;
        }
        const std::string chName = rtUtf8Chars(
            ch.asObject<ObjectHeader>()->internalSlot(BcSlot::Name).asString<StringHeader>());
        if (chName == myName) {
            Rooted<Value> chR{ch};
            const uint32_t idx = peers.get().asObject<ArrayHeader>()->length;
            peers.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, chR);
        }
    }
    const uint32_t count = peers.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i < count; ++i) {
        Rooted<Value> peer{peers.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> cloned{structuredCloneWithTransfer(msg, noTransfer, Value::fromUndefined(),
                                                         Value::fromUndefined(), outPorts)};
        Rooted<Value> env{Value::fromObject(ArrayHeader::create(rtHeap(), 2))};
        env.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, peer);
        env.get().asObject<ArrayHeader>()->setElem(rtHeap(), 1, cloned);
        Rooted<Value> thunk{rtMakeNativeClosure(bcDeliverThunk, env, 0)};
        // A task of the host's, as a MessagePort's message is; a microtask
        // without a host loop to take it.
        if (rtPostHostTask(thunk.get())) continue;
        rtEnqueueReactionJob(thunk.get(), Value::fromUndefined(), Value::fromUndefined(),
                             /*rejected=*/false);
    }
    return Value::fromUndefined().rawBits();
}

}  // namespace

void initTimerAndBroadcastBuiltins() {
    auto& w = webBuiltins();
    w.setTimeoutFn = rtNativeFunction(webSetTimeout, 2, "setTimeout", 1);
    w.clearTimeoutFn = rtNativeFunction(webClearTimeout, 1, "clearTimeout", 0);
    w.setIntervalFn = rtNativeFunction(webSetInterval, 2, "setInterval", 1);
    w.clearIntervalFn = rtNativeFunction(webClearInterval, 1, "clearInterval", 0);

    {
        Rooted<Value> ctorRoot{w.abortSignalCtor};
        setCtorStaticMethod(ctorRoot, "timeout", abortSignalStaticTimeout, 1, 1);
        w.abortSignalCtor = ctorRoot.get();
    }

    buildWebClass("BroadcastChannel", broadcastChannelCtorImpl, 1, w.broadcastChannelCtor,
                  w.broadcastChannelProto, w.eventTargetProto);
    {
        Rooted<Value> proto{w.broadcastChannelProto};
        setProtoGetter(proto, "name", bcGetName);
        setProtoAccessor(proto, "onmessage", bcGetOnMessage, bcSetOnMessage);
        setProtoAccessor(proto, "onmessageerror", bcGetOnMessageError, bcSetOnMessageError);
        setProtoMethod(proto, "postMessage", bcPostMessage, 1, 1);
        setProtoMethod(proto, "close", bcClose, 0, 0);
        w.broadcastChannelProto = proto.get();
    }
}

}  // namespace web_detail

bool rtWebTimersPending() { return !web_detail::g_timers.empty(); }

double rtNextWebTimerMs() {
    double soonest = std::numeric_limits<double>::infinity();
    const auto now = web_detail::SteadyClock::now();
    for (const auto& timer : web_detail::g_timers) {
        const double ms = std::chrono::duration<double, std::milli>(timer.due - now).count();
        soonest = ms < soonest ? ms : soonest;
    }
    return soonest > 0 ? soonest : 0;
}

void rtRunDueWebTimers() {
    using namespace web_detail;
    if (g_timers.empty()) return;

    size_t bestIdx = 0;
    for (size_t i = 1; i < g_timers.size(); ++i) {
        if (g_timers[i].due < g_timers[bestIdx].due ||
            (g_timers[i].due == g_timers[bestIdx].due && g_timers[i].id < g_timers[bestIdx].id)) {
            bestIdx = i;
        }
    }
    const auto due = g_timers[bestIdx].due;
    const auto now = SteadyClock::now();
    if (now < due) {
        std::this_thread::sleep_until(due);
    }

    Rooted<Value> cb{g_timers[bestIdx].callback};
    Rooted<Value> argsArr{g_timers[bestIdx].argsArr};
    if (g_timers[bestIdx].repeating) {
        g_timers[bestIdx].due = SteadyClock::now() + g_timers[bestIdx].interval;
    } else {
        g_timers.erase(g_timers.begin() + static_cast<std::ptrdiff_t>(bestIdx));
    }

    const uint32_t argc =
        (argsArr.get().isObject() &&
         argsArr.get().asObject<HeapObjectHeader>()->flags == HeapKind::Array)
            ? argsArr.get().asObject<ArrayHeader>()->length
            : 0;
    RootedBlock callArgs(argc);
    for (uint32_t i = 0; i < argc; ++i) {
        callArgs.set(i, argsArr.get().asObject<ArrayHeader>()->getElem(i));
    }

    Value caught;
    const bool threw = rtTryCatch(
        [&] {
            bronze_dynamic_call(cb.get().rawBits(), Value::fromUndefined().rawBits(), argc,
                                argc > 0 ? callArgs.data() : nullptr);
        },
        caught);
    if (threw) {
        Rooted<Value> thrown{caught};
        const std::string text = rtUncaughtText(thrown.get());
        std::fflush(stdout);
        std::fprintf(stderr, "%s in a timer callback\n", text.c_str());
        std::fflush(stderr);
    }
}

}  // namespace bronze::runtime
