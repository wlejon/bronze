#include "runtime/builtin_web_internal.h"

#include <cmath>
#include <cstdint>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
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
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

constexpr double kWsWritable = 0.0;
constexpr double kWsClosed = 1.0;
constexpr double kWsErrored = 2.0;

constexpr double kBrandWs = 9007199254740940.0;
constexpr double kBrandWsWriter = 9007199254740941.0;
constexpr double kBrandWsCtrl = 9007199254740942.0;

namespace WsSlot {
enum : uint32_t { Brand, State, Writer, StoredError, Controller, CloseRequested, kCount };
}

namespace WsCtrlSlot {
enum : uint32_t {
    Brand,
    Stream,
    UnderlyingSink,
    WriteFn,
    CloseFn,
    AbortFn,
    Queue,
    QueueHead,
    QueueTotalSize,
    HighWaterMark,
    SizeFn,
    Started,
    InFlight,
    AbortController,
    Signal,
    kCount,
};
}

namespace WsWriterSlot {
enum : uint32_t { Brand, Stream, ReadyProm, ClosedProm, kCount };
}


bool hasBrand(Value v, uint32_t slots, double brand) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == slots &&
           o->internalSlot(0).rawBits() == Value::fromDouble(brand).rawBits();
}

bool isWs(Value v) noexcept { return hasBrand(v, WsSlot::kCount, kBrandWs); }
bool isWsWriter(Value v) noexcept { return hasBrand(v, WsWriterSlot::kCount, kBrandWsWriter); }
bool isWsCtrl(Value v) noexcept { return hasBrand(v, WsCtrlSlot::kCount, kBrandWsCtrl); }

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

void markHandled(Value p) {
    if (!rtIsPromiseObject(p)) return;
    p.asObject<ObjectHeader>()->setInternalSlot(PromiseSlot::IsHandled, Value::fromBool(true));
}

Value makeRejected(Rooted<Value>& reason, bool handled = false) {
    Rooted<Value> p{rtNewPromise()};
    if (handled) markHandled(p.get());
    rtRejectPromise(p, reason);
    return p.get();
}

Value makeRejectedTypeError(const char* msg, bool handled = false) {
    Rooted<Value> err{rtNewErrorValue(ErrorKind::TypeError, msg)};
    return makeRejected(err, handled);
}

Value makeResolvedUndef() {
    Rooted<Value> u{Value::fromUndefined()};
    return rtPromiseResolveValue(u);
}

Value callMethod1(Rooted<Value>& obj, const char* name, Rooted<Value>& a0) {
    Rooted<Value> k{rtMakeString(name)};
    Rooted<Value> fn{Value(bronze_elem_get(obj.get().rawBits(), k.get().rawBits()))};
    RootedBlock args(1);
    args.set(0, a0.get());
    return Value(bronze_dynamic_call(fn.get().rawBits(), obj.get().rawBits(), 1, args.data()));
}


// ---- WritableStream queue & state transitions -------------------------------

void wsQueuePush(Rooted<Value>& ctrl, double kind, Rooted<Value>& chunk, double size,
                 Rooted<Value>& prom) {
    Rooted<Value> q{getSlot(ctrl, WsCtrlSlot::Queue)};
    const uint32_t base = q.get().asObject<ArrayHeader>()->length;
    Rooted<Value> kv{Value::fromDouble(kind)};
    Rooted<Value> sv{Value::fromDouble(size)};
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), base, kv);
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), base + 1, chunk);
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), base + 2, sv);
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), base + 3, prom);
    setSlot(ctrl, WsCtrlSlot::QueueTotalSize,
            Value::fromDouble(getNum(ctrl, WsCtrlSlot::QueueTotalSize) + size));
}

bool wsQueueEmpty(Rooted<Value>& ctrl) noexcept {
    const Value q = getSlot(ctrl, WsCtrlSlot::Queue);
    const uint32_t head = static_cast<uint32_t>(getNum(ctrl, WsCtrlSlot::QueueHead));
    return head >= q.asObject<ArrayHeader>()->length;
}

void wsUpdateReadyPromise(Rooted<Value>& stream, Rooted<Value>& ctrl) {
    Rooted<Value> writer{getSlot(stream, WsSlot::Writer)};
    if (!isWsWriter(writer.get())) return;
    if (getNum(stream, WsSlot::State) != kWsWritable) return;
    const double ds = getNum(ctrl, WsCtrlSlot::HighWaterMark) -
                      getNum(ctrl, WsCtrlSlot::QueueTotalSize);
    Rooted<Value> ready{getSlot(writer, WsWriterSlot::ReadyProm)};
    const uint32_t st = rtPromiseStateOf(ready.get());
    if (ds <= 0.0) {
        if (st != PromiseState::Pending) {
            Rooted<Value> p{rtNewPromise()};
            setSlot(writer, WsWriterSlot::ReadyProm, p.get());
        }
    } else if (st == PromiseState::Pending) {
        Rooted<Value> u{Value::fromUndefined()};
        rtResolvePromise(ready, u);
    }
}

void wsErrorStream(Rooted<Value>& stream, Rooted<Value>& reason) {
    if (getNum(stream, WsSlot::State) != kWsWritable) return;
    setSlot(stream, WsSlot::State, Value::fromDouble(kWsErrored));
    setSlot(stream, WsSlot::StoredError, reason.get());

    Rooted<Value> ctrl{getSlot(stream, WsSlot::Controller)};
    Rooted<Value> q{getSlot(ctrl, WsCtrlSlot::Queue)};
    uint32_t head = static_cast<uint32_t>(getNum(ctrl, WsCtrlSlot::QueueHead));
    const uint32_t len = q.get().asObject<ArrayHeader>()->length;
    while (head + 3 < len) {
        Rooted<Value> p{q.get().asObject<ArrayHeader>()->getElem(head + 3)};
        markHandled(p.get());
        rtRejectPromise(p, reason);
        head += 4;
    }
    Rooted<Value> empty{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    setSlot(ctrl, WsCtrlSlot::Queue, empty.get());
    setSlot(ctrl, WsCtrlSlot::QueueHead, Value::fromDouble(0.0));
    setSlot(ctrl, WsCtrlSlot::QueueTotalSize, Value::fromDouble(0.0));

    Rooted<Value> writer{getSlot(stream, WsSlot::Writer)};
    if (isWsWriter(writer.get())) {
        Rooted<Value> closed{getSlot(writer, WsWriterSlot::ClosedProm)};
        markHandled(closed.get());
        rtRejectPromise(closed, reason);
        Rooted<Value> ready{getSlot(writer, WsWriterSlot::ReadyProm)};
        if (rtPromiseStateOf(ready.get()) == PromiseState::Pending) {
            markHandled(ready.get());
            rtRejectPromise(ready, reason);
        } else {
            Rooted<Value> rej{makeRejected(reason, /*handled=*/true)};
            setSlot(writer, WsWriterSlot::ReadyProm, rej.get());
        }
    }
}

void wsAdvanceQueue(Rooted<Value>& ctrl);

uint64_t onWsWriteFulfilled(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> env{Value(envBits)};
    Rooted<Value> ctrl{env.get().asObject<ArrayHeader>()->getElem(0)};
    Rooted<Value> prom{env.get().asObject<ArrayHeader>()->getElem(1)};
    const double size = env.get().asObject<ArrayHeader>()->getElem(2).asNumber();
    Rooted<Value> u{Value::fromUndefined()};
    rtResolvePromise(prom, u);
    double rem = getNum(ctrl, WsCtrlSlot::QueueTotalSize) - size;
    if (rem < 0.0) rem = 0.0;
    setSlot(ctrl, WsCtrlSlot::QueueTotalSize, Value::fromDouble(rem));
    setSlot(ctrl, WsCtrlSlot::InFlight, Value::fromBool(false));
    Rooted<Value> stream{getSlot(ctrl, WsCtrlSlot::Stream)};
    wsUpdateReadyPromise(stream, ctrl);
    wsAdvanceQueue(ctrl);
    return Value::fromUndefined().rawBits();
}

uint64_t onWsWriteRejected(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> env{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> ctrl{env.get().asObject<ArrayHeader>()->getElem(0)};
    Rooted<Value> prom{env.get().asObject<ArrayHeader>()->getElem(1)};
    Rooted<Value> reason{argc > 0 ? args[0] : Value::fromUndefined()};
    setSlot(ctrl, WsCtrlSlot::InFlight, Value::fromBool(false));
    rtRejectPromise(prom, reason);
    Rooted<Value> stream{getSlot(ctrl, WsCtrlSlot::Stream)};
    wsErrorStream(stream, reason);
    return Value::fromUndefined().rawBits();
}

uint64_t onWsCloseFulfilled(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> env{Value(envBits)};
    Rooted<Value> ctrl{env.get().asObject<ArrayHeader>()->getElem(0)};
    Rooted<Value> prom{env.get().asObject<ArrayHeader>()->getElem(1)};
    setSlot(ctrl, WsCtrlSlot::InFlight, Value::fromBool(false));
    Rooted<Value> stream{getSlot(ctrl, WsCtrlSlot::Stream)};
    Rooted<Value> u{Value::fromUndefined()};
    if (getNum(stream, WsSlot::State) == kWsWritable) {
        setSlot(stream, WsSlot::State, Value::fromDouble(kWsClosed));
        rtResolvePromise(prom, u);
        Rooted<Value> writer{getSlot(stream, WsSlot::Writer)};
        if (isWsWriter(writer.get())) {
            Rooted<Value> closed{getSlot(writer, WsWriterSlot::ClosedProm)};
            rtResolvePromise(closed, u);
            Rooted<Value> ready{getSlot(writer, WsWriterSlot::ReadyProm)};
            if (rtPromiseStateOf(ready.get()) == PromiseState::Pending) {
                Rooted<Value> err{rtNewErrorValue(ErrorKind::TypeError, "WritableStream is closed")};
                markHandled(ready.get());
                rtRejectPromise(ready, err);
            }
        }
    } else {
        Rooted<Value> err{getSlot(stream, WsSlot::StoredError)};
        rtRejectPromise(prom, err);
    }
    return Value::fromUndefined().rawBits();
}

void wsAdvanceQueue(Rooted<Value>& ctrl) {
    if (!getBool(ctrl, WsCtrlSlot::Started) || getBool(ctrl, WsCtrlSlot::InFlight)) return;
    Rooted<Value> stream{getSlot(ctrl, WsCtrlSlot::Stream)};
    if (getNum(stream, WsSlot::State) != kWsWritable) return;
    if (wsQueueEmpty(ctrl)) return;

    Rooted<Value> q{getSlot(ctrl, WsCtrlSlot::Queue)};
    const uint32_t head = static_cast<uint32_t>(getNum(ctrl, WsCtrlSlot::QueueHead));
    const double kind = q.get().asObject<ArrayHeader>()->getElem(head).asNumber();
    Rooted<Value> chunk{q.get().asObject<ArrayHeader>()->getElem(head + 1)};
    const double size = q.get().asObject<ArrayHeader>()->getElem(head + 2).asNumber();
    Rooted<Value> prom{q.get().asObject<ArrayHeader>()->getElem(head + 3)};
    const uint32_t nextHead = head + 4;
    if (nextHead >= q.get().asObject<ArrayHeader>()->length) {
        Rooted<Value> empty{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
        setSlot(ctrl, WsCtrlSlot::Queue, empty.get());
        setSlot(ctrl, WsCtrlSlot::QueueHead, Value::fromDouble(0.0));
    } else {
        setSlot(ctrl, WsCtrlSlot::QueueHead, Value::fromDouble(static_cast<double>(nextHead)));
    }
    setSlot(ctrl, WsCtrlSlot::InFlight, Value::fromBool(true));

    Rooted<Value> env{Value::fromObject(ArrayHeader::create(rtHeap(), 3))};
    env.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, ctrl);
    env.get().asObject<ArrayHeader>()->setElem(rtHeap(), 1, prom);
    Rooted<Value> sizeVal{Value::fromDouble(size)};
    env.get().asObject<ArrayHeader>()->setElem(rtHeap(), 2, sizeVal);

    Rooted<Value> sink{getSlot(ctrl, WsCtrlSlot::UnderlyingSink)};
    Rooted<Value> res{Value::fromUndefined()};
    Value caught;
    bool threw = false;
    if (kind == 0.0) {
        Rooted<Value> writeFn{getSlot(ctrl, WsCtrlSlot::WriteFn)};
        if (rtIsCallableValue(writeFn.get())) {
            threw = rtTryCatch([&] {
                RootedBlock cargs(2);
                cargs.set(0, chunk.get());
                cargs.set(1, ctrl.get());
                res.set(Value(bronze_dynamic_call(writeFn.get().rawBits(), sink.get().rawBits(), 2,
                                                  cargs.data())));
            }, caught);
        }
    } else {
        Rooted<Value> closeFn{getSlot(ctrl, WsCtrlSlot::CloseFn)};
        if (rtIsCallableValue(closeFn.get())) {
            threw = rtTryCatch([&] {
                res.set(Value(bronze_dynamic_call(closeFn.get().rawBits(), sink.get().rawBits(), 0,
                                                  nullptr)));
            }, caught);
        }
    }
    if (threw) {
        Rooted<Value> reason{caught};
        setSlot(ctrl, WsCtrlSlot::InFlight, Value::fromBool(false));
        rtRejectPromise(prom, reason);
        wsErrorStream(stream, reason);
        return;
    }
    Rooted<Value> stepProm{rtPromiseResolveValue(res)};
    Rooted<Value> onFul{rtMakeNativeClosure(
        kind == 0.0 ? onWsWriteFulfilled : onWsCloseFulfilled, env, 1)};
    Rooted<Value> onRej{rtMakeNativeClosure(onWsWriteRejected, env, 1)};
    Rooted<Value> noCap{Value::fromUndefined()};
    rtPerformPromiseThen(stepProm, onFul, onRej, noCap);
}

uint64_t onWsStartFulfilled(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> ctrl{Value(envBits)};
    setSlot(ctrl, WsCtrlSlot::Started, Value::fromBool(true));
    wsAdvanceQueue(ctrl);
    return Value::fromUndefined().rawBits();
}

uint64_t onWsStartRejected(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> ctrl{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> reason{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> stream{getSlot(ctrl, WsCtrlSlot::Stream)};
    wsErrorStream(stream, reason);
    return Value::fromUndefined().rawBits();
}

Value wsAbortInternal(Rooted<Value>& stream, Rooted<Value>& reason) {
    const double st = getNum(stream, WsSlot::State);
    if (st == kWsClosed) return makeResolvedUndef();
    if (st == kWsErrored) {
        Rooted<Value> err{getSlot(stream, WsSlot::StoredError)};
        return makeRejected(err);
    }
    Rooted<Value> ctrl{getSlot(stream, WsSlot::Controller)};
    Rooted<Value> ac{getSlot(ctrl, WsCtrlSlot::AbortController)};
    if (ac.get().isObject()) {
        Value ignored;
        rtTryCatch([&] { callMethod1(ac, "abort", reason); }, ignored);
    }
    Rooted<Value> abortFn{getSlot(ctrl, WsCtrlSlot::AbortFn)};
    Rooted<Value> sink{getSlot(ctrl, WsCtrlSlot::UnderlyingSink)};
    wsErrorStream(stream, reason);
    if (!rtIsCallableValue(abortFn.get())) return makeResolvedUndef();
    Value caught;
    Rooted<Value> res{Value::fromUndefined()};
    if (rtTryCatch([&] {
            RootedBlock cargs(1);
            cargs.set(0, reason.get());
            res.set(Value(bronze_dynamic_call(abortFn.get().rawBits(), sink.get().rawBits(), 1,
                                              cargs.data())));
        }, caught)) {
        Rooted<Value> err{caught};
        return makeRejected(err);
    }
    Rooted<Value> p{rtPromiseResolveValue(res)};
    Rooted<Value> cap{rtNewPromiseCapabilityForIntrinsic()};
    Rooted<Value> env{Value::fromUndefined()};
    Rooted<Value> onFul{rtMakeNativeClosure(
        [](uint64_t, uint64_t, uint32_t, const uint64_t*) -> uint64_t {
            return Value::fromUndefined().rawBits();
        },
        env, 1)};
    Rooted<Value> noRej{Value::fromUndefined()};
    rtPerformPromiseThen(p, onFul, noRej, cap);
    return rtCapabilityPromise(cap.get());
}

// ---- WritableStreamDefaultController methods --------------------------------

uint64_t wsCtrlCtorImpl(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return webIllegalConstructor("WritableStreamDefaultController");
}

uint64_t wsCtrlGetSignal(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> ctrl{Value(thisBits)};
    if (!isWsCtrl(ctrl.get())) {
        return rtThrowTypeError("WritableStreamDefaultController.signal: incompatible receiver")
            .rawBits();
    }
    return getSlot(ctrl, WsCtrlSlot::Signal).rawBits();
}

uint64_t wsCtrlError(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> ctrl{Value(thisBits)};
    if (!isWsCtrl(ctrl.get())) {
        return rtThrowTypeError("WritableStreamDefaultController.error: incompatible receiver")
            .rawBits();
    }
    RootedArgs args{argc, argv};
    Rooted<Value> reason{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> stream{getSlot(ctrl, WsCtrlSlot::Stream)};
    wsErrorStream(stream, reason);
    return Value::fromUndefined().rawBits();
}

// ---- WritableStreamDefaultWriter methods ------------------------------------

Value acquireWsWriter(Rooted<Value>& stream) {
    if (!isWs(stream.get())) {
        return rtThrowTypeError("WritableStreamDefaultWriter requires a WritableStream");
    }
    if (isWsWriter(getSlot(stream, WsSlot::Writer))) {
        return rtThrowTypeError("WritableStream is already locked to a writer");
    }
    ObjectHeader* wObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(),
        rtRootShapeForPrototype(webBuiltins().writableStreamDefaultWriterProto),
        WsWriterSlot::kCount);
    wObj->header.flags = HeapKind::Plain;
    Rooted<Value> writer{Value::fromObject(wObj)};
    setSlot(writer, WsWriterSlot::Brand, Value::fromDouble(kBrandWsWriter));
    setSlot(writer, WsWriterSlot::Stream, stream.get());

    const double st = getNum(stream, WsSlot::State);
    if (st == kWsWritable) {
        Rooted<Value> closed{rtNewPromise()};
        setSlot(writer, WsWriterSlot::ClosedProm, closed.get());
        Rooted<Value> ctrl{getSlot(stream, WsSlot::Controller)};
        const double ds = getNum(ctrl, WsCtrlSlot::HighWaterMark) -
                          getNum(ctrl, WsCtrlSlot::QueueTotalSize);
        if (ds <= 0.0) {
            Rooted<Value> ready{rtNewPromise()};
            setSlot(writer, WsWriterSlot::ReadyProm, ready.get());
        } else {
            Rooted<Value> ready{makeResolvedUndef()};
            setSlot(writer, WsWriterSlot::ReadyProm, ready.get());
        }
    } else if (st == kWsClosed) {
        Rooted<Value> closed{makeResolvedUndef()};
        Rooted<Value> ready{makeResolvedUndef()};
        setSlot(writer, WsWriterSlot::ClosedProm, closed.get());
        setSlot(writer, WsWriterSlot::ReadyProm, ready.get());
    } else {
        Rooted<Value> err{getSlot(stream, WsSlot::StoredError)};
        Rooted<Value> closed{makeRejected(err, /*handled=*/true)};
        Rooted<Value> ready{makeRejected(err, /*handled=*/true)};
        setSlot(writer, WsWriterSlot::ClosedProm, closed.get());
        setSlot(writer, WsWriterSlot::ReadyProm, ready.get());
    }
    setSlot(stream, WsSlot::Writer, writer.get());
    return writer.get();
}

uint64_t wsWriterCtorImpl(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> stream{argc > 0 ? args[0] : Value::fromUndefined()};
    return acquireWsWriter(stream).rawBits();
}

uint64_t wsWriterGetClosed(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> w{Value(thisBits)};
    if (!isWsWriter(w.get())) {
        return makeRejectedTypeError("WritableStreamDefaultWriter.closed: incompatible receiver")
            .rawBits();
    }
    return getSlot(w, WsWriterSlot::ClosedProm).rawBits();
}

uint64_t wsWriterGetReady(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> w{Value(thisBits)};
    if (!isWsWriter(w.get())) {
        return makeRejectedTypeError("WritableStreamDefaultWriter.ready: incompatible receiver")
            .rawBits();
    }
    return getSlot(w, WsWriterSlot::ReadyProm).rawBits();
}

uint64_t wsWriterGetDesiredSize(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> w{Value(thisBits)};
    if (!isWsWriter(w.get())) {
        return rtThrowTypeError("WritableStreamDefaultWriter.desiredSize: incompatible receiver")
            .rawBits();
    }
    Rooted<Value> stream{getSlot(w, WsWriterSlot::Stream)};
    if (!isWs(stream.get())) {
        return rtThrowTypeError("Cannot get desiredSize of released writer").rawBits();
    }
    const double st = getNum(stream, WsSlot::State);
    if (st == kWsErrored) return Value::fromNull().rawBits();
    if (st == kWsClosed) return Value::fromDouble(0.0).rawBits();
    Rooted<Value> ctrl{getSlot(stream, WsSlot::Controller)};
    const double ds =
        getNum(ctrl, WsCtrlSlot::HighWaterMark) - getNum(ctrl, WsCtrlSlot::QueueTotalSize);
    return Value::fromDouble(ds).rawBits();
}

uint64_t wsWriterWrite(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> w{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isWsWriter(w.get())) {
        return makeRejectedTypeError("WritableStreamDefaultWriter.write: incompatible receiver")
            .rawBits();
    }
    Rooted<Value> stream{getSlot(w, WsWriterSlot::Stream)};
    if (!isWs(stream.get())) {
        return makeRejectedTypeError("Cannot write to a released WritableStreamDefaultWriter")
            .rawBits();
    }
    const double st = getNum(stream, WsSlot::State);
    if (st == kWsErrored) {
        Rooted<Value> err{getSlot(stream, WsSlot::StoredError)};
        return makeRejected(err).rawBits();
    }
    if (st == kWsClosed || getBool(stream, WsSlot::CloseRequested)) {
        return makeRejectedTypeError("Cannot write to a closed or closing WritableStream")
            .rawBits();
    }
    Rooted<Value> ctrl{getSlot(stream, WsSlot::Controller)};
    Rooted<Value> chunk{argc > 0 ? args[0] : Value::fromUndefined()};
    double size = 1.0;
    Rooted<Value> sizeFn{getSlot(ctrl, WsCtrlSlot::SizeFn)};
    if (rtIsCallableValue(sizeFn.get())) {
        Value caught;
        if (rtTryCatch([&] {
                RootedBlock cargs(1);
                cargs.set(0, chunk.get());
                Value sv(bronze_dynamic_call(sizeFn.get().rawBits(), Value::fromUndefined().rawBits(),
                                             1, cargs.data()));
                size = rtToNumber(sv);
                if (!std::isfinite(size) || size < 0.0) {
                    rtThrowRangeError("WritableStream strategy.size must be finite >= 0");
                }
            }, caught)) {
            Rooted<Value> err{caught};
            wsErrorStream(stream, err);
            return makeRejected(err).rawBits();
        }
    }
    Rooted<Value> prom{rtNewPromise()};
    wsQueuePush(ctrl, 0.0, chunk, size, prom);
    wsUpdateReadyPromise(stream, ctrl);
    wsAdvanceQueue(ctrl);
    return prom.get().rawBits();
}

uint64_t wsWriterClose(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> w{Value(thisBits)};
    if (!isWsWriter(w.get())) {
        return makeRejectedTypeError("WritableStreamDefaultWriter.close: incompatible receiver")
            .rawBits();
    }
    Rooted<Value> stream{getSlot(w, WsWriterSlot::Stream)};
    if (!isWs(stream.get())) {
        return makeRejectedTypeError("Cannot close a released WritableStreamDefaultWriter")
            .rawBits();
    }
    const double st = getNum(stream, WsSlot::State);
    if (st == kWsErrored) {
        Rooted<Value> err{getSlot(stream, WsSlot::StoredError)};
        return makeRejected(err).rawBits();
    }
    if (st == kWsClosed || getBool(stream, WsSlot::CloseRequested)) {
        return makeRejectedTypeError("Cannot close an already closed or closing WritableStream")
            .rawBits();
    }
    setSlot(stream, WsSlot::CloseRequested, Value::fromBool(true));
    Rooted<Value> ctrl{getSlot(stream, WsSlot::Controller)};
    Rooted<Value> prom{rtNewPromise()};
    Rooted<Value> undef{Value::fromUndefined()};
    wsQueuePush(ctrl, 1.0, undef, 0.0, prom);
    wsAdvanceQueue(ctrl);
    return prom.get().rawBits();
}

uint64_t wsWriterAbort(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> w{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isWsWriter(w.get())) {
        return makeRejectedTypeError("WritableStreamDefaultWriter.abort: incompatible receiver")
            .rawBits();
    }
    Rooted<Value> stream{getSlot(w, WsWriterSlot::Stream)};
    if (!isWs(stream.get())) {
        return makeRejectedTypeError("Cannot abort a released WritableStreamDefaultWriter")
            .rawBits();
    }
    Rooted<Value> reason{argc > 0 ? args[0] : Value::fromUndefined()};
    return wsAbortInternal(stream, reason).rawBits();
}

uint64_t wsWriterReleaseLock(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> w{Value(thisBits)};
    if (!isWsWriter(w.get())) {
        return rtThrowTypeError("WritableStreamDefaultWriter.releaseLock: incompatible receiver")
            .rawBits();
    }
    Rooted<Value> stream{getSlot(w, WsWriterSlot::Stream)};
    if (!isWs(stream.get())) return Value::fromUndefined().rawBits();
    Rooted<Value> relErr{rtNewErrorValue(ErrorKind::TypeError, "Writer lock was released")};
    Rooted<Value> closed{getSlot(w, WsWriterSlot::ClosedProm)};
    if (rtPromiseStateOf(closed.get()) == PromiseState::Pending) {
        markHandled(closed.get());
        rtRejectPromise(closed, relErr);
    } else {
        Rooted<Value> rej{makeRejected(relErr, /*handled=*/true)};
        setSlot(w, WsWriterSlot::ClosedProm, rej.get());
    }
    Rooted<Value> ready{getSlot(w, WsWriterSlot::ReadyProm)};
    if (rtPromiseStateOf(ready.get()) == PromiseState::Pending) {
        markHandled(ready.get());
        rtRejectPromise(ready, relErr);
    } else {
        Rooted<Value> rej{makeRejected(relErr, /*handled=*/true)};
        setSlot(w, WsWriterSlot::ReadyProm, rej.get());
    }
    setSlot(stream, WsSlot::Writer, Value::fromUndefined());
    setSlot(w, WsWriterSlot::Stream, Value::fromUndefined());
    return Value::fromUndefined().rawBits();
}

// ---- WritableStream methods & ctor ------------------------------------------

uint64_t wsGetLocked(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(thisBits)};
    if (!isWs(s.get())) {
        return rtThrowTypeError("WritableStream.prototype.locked: incompatible receiver").rawBits();
    }
    return Value::fromBool(isWsWriter(getSlot(s, WsSlot::Writer))).rawBits();
}

uint64_t wsGetWriter(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(thisBits)};
    return acquireWsWriter(s).rawBits();
}

uint64_t wsAbort(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isWs(s.get())) {
        return makeRejectedTypeError("WritableStream.prototype.abort: incompatible receiver")
            .rawBits();
    }
    if (isWsWriter(getSlot(s, WsSlot::Writer))) {
        return makeRejectedTypeError("Cannot abort a locked WritableStream").rawBits();
    }
    Rooted<Value> reason{argc > 0 ? args[0] : Value::fromUndefined()};
    return wsAbortInternal(s, reason).rawBits();
}

uint64_t wsClose(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(thisBits)};
    if (!isWs(s.get())) {
        return makeRejectedTypeError("WritableStream.prototype.close: incompatible receiver")
            .rawBits();
    }
    if (isWsWriter(getSlot(s, WsSlot::Writer))) {
        return makeRejectedTypeError("Cannot close a locked WritableStream").rawBits();
    }
    if (getBool(s, WsSlot::CloseRequested) || getNum(s, WsSlot::State) == kWsClosed) {
        return makeRejectedTypeError("Cannot close an already closed WritableStream").rawBits();
    }
    Rooted<Value> w{acquireWsWriter(s)};
    Rooted<Value> p{Value(wsWriterClose(0, w.get().rawBits(), 0, nullptr))};
    wsWriterReleaseLock(0, w.get().rawBits(), 0, nullptr);
    return p.get().rawBits();
}

uint64_t wsCtorImpl(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> sink{argc > 0 && !args[0].isUndefined() ? args[0] : Value(bronze_create_object())};
    if (!sink.get().isObject()) {
        return rtThrowTypeError("WritableStream underlyingSink must be an object").rawBits();
    }
    double hwm = 1.0;
    Rooted<Value> sizeFn{Value::fromUndefined()};
    if (argc > 1 && !args[1].isUndefined()) {
        if (!args[1].isObject()) {
            return rtThrowTypeError("WritableStream strategy must be an object").rawBits();
        }
        Rooted<Value> strat{args[1]};
        Rooted<Value> hk{rtMakeString("highWaterMark")};
        Rooted<Value> hv{Value(bronze_elem_get(strat.get().rawBits(), hk.get().rawBits()))};
        if (!hv.get().isUndefined()) {
            hwm = rtToNumber(hv.get());
            if (std::isnan(hwm) || hwm < 0.0) {
                return rtThrowRangeError("WritableStream highWaterMark must be >= 0").rawBits();
            }
        }
        Rooted<Value> sk{rtMakeString("size")};
        Rooted<Value> sv{Value(bronze_elem_get(strat.get().rawBits(), sk.get().rawBits()))};
        if (!sv.get().isUndefined()) {
            if (!rtIsCallableValue(sv.get())) {
                return rtThrowTypeError("WritableStream strategy.size must be callable").rawBits();
            }
            sizeFn.set(sv.get());
        }
    }
    auto getOptFn = [&](const char* name) -> Value {
        Rooted<Value> k{rtMakeString(name)};
        Value v(bronze_elem_get(sink.get().rawBits(), k.get().rawBits()));
        if (!v.isUndefined() && !rtIsCallableValue(v)) {
            rtThrowTypeError("WritableStream sink callback must be callable");
        }
        return v;
    };
    Rooted<Value> startFn{getOptFn("start")};
    Rooted<Value> writeFn{getOptFn("write")};
    Rooted<Value> closeFn{getOptFn("close")};
    Rooted<Value> abortFn{getOptFn("abort")};

    ObjectHeader* sObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtRootShapeForPrototype(webBuiltins().writableStreamProto),
        WsSlot::kCount);
    sObj->header.flags = HeapKind::Plain;
    Rooted<Value> stream{Value::fromObject(sObj)};

    ObjectHeader* cObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(),
        rtRootShapeForPrototype(webBuiltins().writableStreamDefaultControllerProto),
        WsCtrlSlot::kCount);
    cObj->header.flags = HeapKind::Plain;
    Rooted<Value> ctrl{Value::fromObject(cObj)};

    Rooted<Value> ac{Value(bronze_construct(webBuiltins().abortControllerCtor.rawBits(), 0, nullptr))};
    Rooted<Value> sigKey{rtMakeString("signal")};
    Rooted<Value> sig{Value(bronze_elem_get(ac.get().rawBits(), sigKey.get().rawBits()))};
    Rooted<Value> qArr{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};

    setSlot(stream, WsSlot::Brand, Value::fromDouble(kBrandWs));
    setSlot(stream, WsSlot::State, Value::fromDouble(kWsWritable));
    setSlot(stream, WsSlot::Writer, Value::fromUndefined());
    setSlot(stream, WsSlot::StoredError, Value::fromUndefined());
    setSlot(stream, WsSlot::Controller, ctrl.get());
    setSlot(stream, WsSlot::CloseRequested, Value::fromBool(false));

    setSlot(ctrl, WsCtrlSlot::Brand, Value::fromDouble(kBrandWsCtrl));
    setSlot(ctrl, WsCtrlSlot::Stream, stream.get());
    setSlot(ctrl, WsCtrlSlot::UnderlyingSink, sink.get());
    setSlot(ctrl, WsCtrlSlot::WriteFn, writeFn.get());
    setSlot(ctrl, WsCtrlSlot::CloseFn, closeFn.get());
    setSlot(ctrl, WsCtrlSlot::AbortFn, abortFn.get());
    setSlot(ctrl, WsCtrlSlot::Queue, qArr.get());
    setSlot(ctrl, WsCtrlSlot::QueueHead, Value::fromDouble(0.0));
    setSlot(ctrl, WsCtrlSlot::QueueTotalSize, Value::fromDouble(0.0));
    setSlot(ctrl, WsCtrlSlot::HighWaterMark, Value::fromDouble(hwm));
    setSlot(ctrl, WsCtrlSlot::SizeFn, sizeFn.get());
    setSlot(ctrl, WsCtrlSlot::Started, Value::fromBool(false));
    setSlot(ctrl, WsCtrlSlot::InFlight, Value::fromBool(false));
    setSlot(ctrl, WsCtrlSlot::AbortController, ac.get());
    setSlot(ctrl, WsCtrlSlot::Signal, sig.get());

    Rooted<Value> startRes{Value::fromUndefined()};
    if (rtIsCallableValue(startFn.get())) {
        RootedBlock cargs(1);
        cargs.set(0, ctrl.get());
        startRes.set(Value(bronze_dynamic_call(startFn.get().rawBits(), sink.get().rawBits(), 1,
                                               cargs.data())));
    }
    Rooted<Value> startProm{rtPromiseResolveValue(startRes)};
    Rooted<Value> onFul{rtMakeNativeClosure(onWsStartFulfilled, ctrl, 1)};
    Rooted<Value> onRej{rtMakeNativeClosure(onWsStartRejected, ctrl, 1)};
    Rooted<Value> noCap{Value::fromUndefined()};
    rtPerformPromiseThen(startProm, onFul, onRej, noCap);
    return stream.get().rawBits();
}


}  // namespace

bool isWritableStreamValue(Value v) noexcept { return isWs(v); }

void initWritableBuiltins() {
    auto& w = webBuiltins();
    buildWebClass("WritableStreamDefaultController", wsCtrlCtorImpl, 0,
                  w.writableStreamDefaultControllerCtor, w.writableStreamDefaultControllerProto);
    {
        Rooted<Value> proto{w.writableStreamDefaultControllerProto};
        setProtoGetter(proto, "signal", wsCtrlGetSignal);
        setProtoMethod(proto, "error", wsCtrlError, 1, 0);
        w.writableStreamDefaultControllerProto = proto.get();
    }

    buildWebClass("WritableStreamDefaultWriter", wsWriterCtorImpl, 1,
                  w.writableStreamDefaultWriterCtor, w.writableStreamDefaultWriterProto);
    {
        Rooted<Value> proto{w.writableStreamDefaultWriterProto};
        setProtoGetter(proto, "closed", wsWriterGetClosed);
        setProtoGetter(proto, "desiredSize", wsWriterGetDesiredSize);
        setProtoGetter(proto, "ready", wsWriterGetReady);
        setProtoMethod(proto, "abort", wsWriterAbort, 1, 0);
        setProtoMethod(proto, "close", wsWriterClose, 0, 0);
        setProtoMethod(proto, "releaseLock", wsWriterReleaseLock, 0, 0);
        setProtoMethod(proto, "write", wsWriterWrite, 1, 0);
        w.writableStreamDefaultWriterProto = proto.get();
    }

    buildWebClass("WritableStream", webSubclassable<wsCtorImpl, &WebBuiltins::writableStreamCtor>, 0,
                  w.writableStreamCtor, w.writableStreamProto);
    {
        Rooted<Value> proto{w.writableStreamProto};
        setProtoGetter(proto, "locked", wsGetLocked);
        setProtoMethod(proto, "abort", wsAbort, 1, 0);
        setProtoMethod(proto, "close", wsClose, 0, 0);
        setProtoMethod(proto, "getWriter", wsGetWriter, 0, 0);
        w.writableStreamProto = proto.get();
    }

}

}  // namespace bronze::runtime::web_detail
