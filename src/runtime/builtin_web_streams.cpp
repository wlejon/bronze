#include "runtime/builtin_web_internal.h"

#include <algorithm>
#include <cmath>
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

constexpr double kStreamReadable = 0.0;
constexpr double kStreamClosed = 1.0;
constexpr double kStreamErrored = 2.0;

constexpr double kBrandStream = 9007199254740901.0;
constexpr double kBrandController = 9007199254740902.0;
constexpr double kBrandReader = 9007199254740903.0;
constexpr double kBrandAsyncIter = 9007199254740904.0;

namespace StreamSlot {
enum : uint32_t { Brand, State, Disturbed, Reader, StoredError, Controller, kCount };
}

namespace CtrlSlot {
enum : uint32_t {
    Brand,
    Stream,
    Queue,
    QueueHead,
    QueueTotalSize,
    HighWaterMark,
    SizeFn,
    PullFn,
    CancelFn,
    UnderlyingSource,
    Started,
    CloseRequested,
    Pulling,
    PullAgain,
    kCount,
};
}

namespace ReaderSlot {
enum : uint32_t { Brand, Stream, ReadRequests, ReqHead, ClosedCap, kCount };
}

namespace AsyncIterSlot {
enum : uint32_t { Brand, Reader, PreventCancel, kCount };
}

bool hasSlotBrand(Value v, uint32_t expectedSlots, double brand) noexcept {
    if (!v.isObject()) return false;
    const auto* hdr = v.asObject<HeapObjectHeader>();
    if (hdr->flags != HeapKind::Plain) return false;
    const auto* obj = reinterpret_cast<const ObjectHeader*>(hdr);
    return obj->internalSlotCount() == expectedSlots &&
           obj->internalSlot(0).rawBits() == Value::fromDouble(brand).rawBits();
}

bool isReadableStream(Value v) noexcept {
    return hasSlotBrand(v, StreamSlot::kCount, kBrandStream);
}

bool isReadableStream(Rooted<Value>& v) noexcept { return isReadableStream(v.get()); }

bool isStreamController(Value v) noexcept {
    return hasSlotBrand(v, CtrlSlot::kCount, kBrandController);
}

bool isStreamController(Rooted<Value>& v) noexcept { return isStreamController(v.get()); }

bool isStreamReader(Value v) noexcept {
    return hasSlotBrand(v, ReaderSlot::kCount, kBrandReader);
}

bool isStreamReader(Rooted<Value>& v) noexcept { return isStreamReader(v.get()); }

bool isStreamAsyncIter(Rooted<Value>& v) noexcept {
    return hasSlotBrand(v.get(), AsyncIterSlot::kCount, kBrandAsyncIter);
}

inline Value getSlotVal(Rooted<Value>& obj, uint32_t slot) noexcept {
    return obj.get().asObject<ObjectHeader>()->internalSlot(slot);
}

inline void setSlotVal(Rooted<Value>& obj, uint32_t slot, Value v) noexcept {
    obj.get().asObject<ObjectHeader>()->setInternalSlot(slot, v);
}

inline double getNumSlot(Rooted<Value>& obj, uint32_t slot) noexcept {
    const Value v = getSlotVal(obj, slot);
    return v.isNumber() ? v.asNumber() : 0.0;
}

inline bool getBoolSlot(Rooted<Value>& obj, uint32_t slot) noexcept {
    return bronze_truthy(getSlotVal(obj, slot).rawBits()) != 0;
}

inline void setNumSlot(Rooted<Value>& obj, uint32_t slot, double d) noexcept {
    setSlotVal(obj, slot, Value::fromDouble(d));
}

inline void setBoolSlot(Rooted<Value>& obj, uint32_t slot, bool b) noexcept {
    setSlotVal(obj, slot, Value::fromBool(b));
}

void markPromiseHandled(Value p) {
    if (!rtIsPromiseObject(p)) return;
    p.asObject<ObjectHeader>()->setInternalSlot(PromiseSlot::IsHandled, Value::fromBool(true));
}

Value makeIterResult(Rooted<Value>& value, bool done) {
    Rooted<Value> obj{Value(bronze_create_object())};
    Rooted<Value> doneVal{Value::fromBool(done)};
    setOwnProp(obj, "value", value, /*enumerable=*/true);
    setOwnProp(obj, "done", doneVal, /*enumerable=*/true);
    return obj.get();
}

Value makeRejectedPromise(Rooted<Value>& reason, bool markHandled = false) {
    Rooted<Value> p{rtNewPromise()};
    if (markHandled) markPromiseHandled(p.get());
    rtRejectPromise(p, reason);
    return p.get();
}

bool queueEmpty(Rooted<Value>& ctrl) noexcept {
    const Value q = getSlotVal(ctrl, CtrlSlot::Queue);
    const uint32_t head = static_cast<uint32_t>(getNumSlot(ctrl, CtrlSlot::QueueHead));
    return head >= q.asObject<ArrayHeader>()->length;
}

void queueReset(Rooted<Value>& ctrl) {
    Rooted<Value> empty{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    setSlotVal(ctrl, CtrlSlot::Queue, empty.get());
    setNumSlot(ctrl, CtrlSlot::QueueHead, 0.0);
    setNumSlot(ctrl, CtrlSlot::QueueTotalSize, 0.0);
}

void queuePush(Rooted<Value>& ctrl, Rooted<Value>& chunk, double size) {
    Rooted<Value> q{getSlotVal(ctrl, CtrlSlot::Queue)};
    const uint32_t idx = q.get().asObject<ArrayHeader>()->length;
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, chunk);
    Rooted<Value> szVal{Value::fromDouble(size)};
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx + 1, szVal);
    setNumSlot(ctrl, CtrlSlot::QueueTotalSize,
               getNumSlot(ctrl, CtrlSlot::QueueTotalSize) + size);
}

Value queuePop(Rooted<Value>& ctrl) {
    Rooted<Value> q{getSlotVal(ctrl, CtrlSlot::Queue)};
    const uint32_t head = static_cast<uint32_t>(getNumSlot(ctrl, CtrlSlot::QueueHead));
    Rooted<Value> chunk{q.get().asObject<ArrayHeader>()->getElem(head)};
    const double sz = q.get().asObject<ArrayHeader>()->getElem(head + 1).asNumber();
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), head, Value::fromUndefined());
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), head + 1, Value::fromUndefined());
    const uint32_t newHead = head + 2;
    const uint32_t len = q.get().asObject<ArrayHeader>()->length;
    if (newHead >= len) {
        queueReset(ctrl);
    } else {
        setNumSlot(ctrl, CtrlSlot::QueueHead, static_cast<double>(newHead));
        double total = getNumSlot(ctrl, CtrlSlot::QueueTotalSize) - sz;
        if (total < 0.0) total = 0.0;
        setNumSlot(ctrl, CtrlSlot::QueueTotalSize, total);
        if (newHead >= 128 && newHead * 2 >= len) {
            const uint32_t rem = len - newHead;
            Rooted<Value> compact{Value::fromObject(ArrayHeader::create(rtHeap(), rem))};
            for (uint32_t i = 0; i < rem; ++i) {
                Rooted<Value> el{q.get().asObject<ArrayHeader>()->getElem(newHead + i)};
                compact.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, el);
            }
            setSlotVal(ctrl, CtrlSlot::Queue, compact.get());
            setNumSlot(ctrl, CtrlSlot::QueueHead, 0.0);
        }
    }
    return chunk.get();
}

bool readerHasRequests(Rooted<Value>& reader) noexcept {
    if (!isStreamReader(reader)) return false;
    const Value reqs = getSlotVal(reader, ReaderSlot::ReadRequests);
    const uint32_t head = static_cast<uint32_t>(getNumSlot(reader, ReaderSlot::ReqHead));
    return head < reqs.asObject<ArrayHeader>()->length;
}

Value readerPopRequest(Rooted<Value>& reader) {
    Rooted<Value> reqs{getSlotVal(reader, ReaderSlot::ReadRequests)};
    const uint32_t head = static_cast<uint32_t>(getNumSlot(reader, ReaderSlot::ReqHead));
    Rooted<Value> cap{reqs.get().asObject<ArrayHeader>()->getElem(head)};
    reqs.get().asObject<ArrayHeader>()->setElem(rtHeap(), head, Value::fromUndefined());
    const uint32_t nextHead = head + 1;
    const uint32_t len = reqs.get().asObject<ArrayHeader>()->length;
    if (nextHead >= len) {
        Rooted<Value> empty{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
        setSlotVal(reader, ReaderSlot::ReadRequests, empty.get());
        setNumSlot(reader, ReaderSlot::ReqHead, 0.0);
    } else {
        setNumSlot(reader, ReaderSlot::ReqHead, static_cast<double>(nextHead));
    }
    return cap.get();
}

void readerPushRequest(Rooted<Value>& reader, Rooted<Value>& cap) {
    Rooted<Value> reqs{getSlotVal(reader, ReaderSlot::ReadRequests)};
    const uint32_t idx = reqs.get().asObject<ArrayHeader>()->length;
    reqs.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, cap);
}

void controllerError(Rooted<Value>& ctrl, Rooted<Value>& err);
void callPullIfNeeded(Rooted<Value>& ctrl);

void streamClose(Rooted<Value>& stream) {
    if (getNumSlot(stream, StreamSlot::State) != kStreamReadable) return;
    setNumSlot(stream, StreamSlot::State, kStreamClosed);
    Rooted<Value> reader{getSlotVal(stream, StreamSlot::Reader)};
    if (!isStreamReader(reader)) return;
    while (readerHasRequests(reader)) {
        Rooted<Value> cap{readerPopRequest(reader)};
        Rooted<Value> undef{Value::fromUndefined()};
        Rooted<Value> res{makeIterResult(undef, /*done=*/true)};
        rtSettleCapability(cap, res, /*reject=*/false);
    }
    Rooted<Value> closedCap{getSlotVal(reader, ReaderSlot::ClosedCap)};
    Rooted<Value> undef{Value::fromUndefined()};
    rtSettleCapability(closedCap, undef, /*reject=*/false);
}

void controllerError(Rooted<Value>& ctrl, Rooted<Value>& err) {
    Rooted<Value> stream{getSlotVal(ctrl, CtrlSlot::Stream)};
    if (getNumSlot(stream, StreamSlot::State) != kStreamReadable) return;
    queueReset(ctrl);
    setNumSlot(stream, StreamSlot::State, kStreamErrored);
    setSlotVal(stream, StreamSlot::StoredError, err.get());
    Rooted<Value> reader{getSlotVal(stream, StreamSlot::Reader)};
    if (!isStreamReader(reader)) return;
    while (readerHasRequests(reader)) {
        Rooted<Value> cap{readerPopRequest(reader)};
        rtSettleCapability(cap, err, /*reject=*/true);
    }
    Rooted<Value> closedCap{getSlotVal(reader, ReaderSlot::ClosedCap)};
    markPromiseHandled(rtCapabilityPromise(closedCap.get()));
    rtSettleCapability(closedCap, err, /*reject=*/true);
}

Value controllerDesiredSizeValue(Rooted<Value>& ctrl) noexcept {
    const Value streamVal = getSlotVal(ctrl, CtrlSlot::Stream);
    const Value stVal = streamVal.asObject<ObjectHeader>()->internalSlot(StreamSlot::State);
    const double st = stVal.isNumber() ? stVal.asNumber() : 0.0;
    if (st == kStreamErrored) return Value::fromNull();
    if (st == kStreamClosed) return Value::fromDouble(0.0);
    return Value::fromDouble(getNumSlot(ctrl, CtrlSlot::HighWaterMark) -
                             getNumSlot(ctrl, CtrlSlot::QueueTotalSize));
}

bool shouldCallPull(Rooted<Value>& ctrl) noexcept {
    Rooted<Value> stream{getSlotVal(ctrl, CtrlSlot::Stream)};
    if (getNumSlot(stream, StreamSlot::State) != kStreamReadable) return false;
    if (getBoolSlot(ctrl, CtrlSlot::CloseRequested)) return false;
    if (!getBoolSlot(ctrl, CtrlSlot::Started)) return false;
    Rooted<Value> reader{getSlotVal(stream, StreamSlot::Reader)};
    if (readerHasRequests(reader)) return true;
    const double ds =
        getNumSlot(ctrl, CtrlSlot::HighWaterMark) - getNumSlot(ctrl, CtrlSlot::QueueTotalSize);
    return ds > 0.0;
}

uint64_t onPullFulfilled(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> ctrl{Value(envBits)};
    setBoolSlot(ctrl, CtrlSlot::Pulling, false);
    if (getBoolSlot(ctrl, CtrlSlot::PullAgain)) {
        setBoolSlot(ctrl, CtrlSlot::PullAgain, false);
        callPullIfNeeded(ctrl);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t onControllerRejected(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> ctrl{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> reason{argc > 0 ? args[0] : Value::fromUndefined()};
    controllerError(ctrl, reason);
    return Value::fromUndefined().rawBits();
}

uint64_t onStartFulfilled(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> ctrl{Value(envBits)};
    setBoolSlot(ctrl, CtrlSlot::Started, true);
    callPullIfNeeded(ctrl);
    return Value::fromUndefined().rawBits();
}

void callPullIfNeeded(Rooted<Value>& ctrl) {
    if (!shouldCallPull(ctrl)) return;
    if (getBoolSlot(ctrl, CtrlSlot::Pulling)) {
        setBoolSlot(ctrl, CtrlSlot::PullAgain, true);
        return;
    }
    Rooted<Value> pullFn{getSlotVal(ctrl, CtrlSlot::PullFn)};
    if (!rtIsCallableValue(pullFn.get())) return;
    setBoolSlot(ctrl, CtrlSlot::Pulling, true);
    Rooted<Value> source{getSlotVal(ctrl, CtrlSlot::UnderlyingSource)};
    Rooted<Value> res{Value::fromUndefined()};
    Value caught;
    if (rtTryCatch(
            [&] {
                RootedBlock callArgs(1);
                callArgs.set(0, ctrl.get());
                res.set(Value(bronze_dynamic_call(pullFn.get().rawBits(), source.get().rawBits(), 1,
                                                  callArgs.data())));
            },
            caught)) {
        Rooted<Value> err{caught};
        controllerError(ctrl, err);
        return;
    }
    Rooted<Value> prom{rtPromiseResolveValue(res)};
    Rooted<Value> onFul{rtMakeNativeClosure(onPullFulfilled, ctrl, 1)};
    Rooted<Value> onRej{rtMakeNativeClosure(onControllerRejected, ctrl, 1)};
    Rooted<Value> noCap{Value::fromUndefined()};
    rtPerformPromiseThen(prom, onFul, onRej, noCap);
}

uint64_t returnUndefinedFn(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return Value::fromUndefined().rawBits();
}

Value streamCancel(Rooted<Value>& stream, Rooted<Value>& reason) {
    setBoolSlot(stream, StreamSlot::Disturbed, true);
    const double st = getNumSlot(stream, StreamSlot::State);
    if (st == kStreamClosed) {
        Rooted<Value> undef{Value::fromUndefined()};
        return rtPromiseResolveValue(undef);
    }
    if (st == kStreamErrored) {
        Rooted<Value> err{getSlotVal(stream, StreamSlot::StoredError)};
        return makeRejectedPromise(err);
    }
    Rooted<Value> ctrl{getSlotVal(stream, StreamSlot::Controller)};
    queueReset(ctrl);
    streamClose(stream);

    Rooted<Value> cancelFn{getSlotVal(ctrl, CtrlSlot::CancelFn)};
    if (!rtIsCallableValue(cancelFn.get())) {
        Rooted<Value> undef{Value::fromUndefined()};
        return rtPromiseResolveValue(undef);
    }
    Rooted<Value> source{getSlotVal(ctrl, CtrlSlot::UnderlyingSource)};
    Rooted<Value> res{Value::fromUndefined()};
    Value caught;
    if (rtTryCatch(
            [&] {
                RootedBlock callArgs(1);
                callArgs.set(0, reason.get());
                res.set(Value(bronze_dynamic_call(cancelFn.get().rawBits(), source.get().rawBits(),
                                                  1, callArgs.data())));
            },
            caught)) {
        Rooted<Value> err{caught};
        return makeRejectedPromise(err);
    }
    Rooted<Value> prom{rtPromiseResolveValue(res)};
    Rooted<Value> cap{rtNewPromiseCapabilityForIntrinsic()};
    Rooted<Value> onFul{rtNativeFunction(returnUndefinedFn, 0)};
    Rooted<Value> onRej{Value::fromUndefined()};
    rtPerformPromiseThen(prom, onFul, onRej, cap);
    return rtCapabilityPromise(cap.get());
}

// ---- Controller methods ----------------------------------------------------

uint64_t ctrlGetDesiredSize(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> ctrl{Value(thisBits)};
    if (!isStreamController(ctrl)) {
        return rtThrowTypeError("desiredSize called on incompatible receiver").rawBits();
    }
    return controllerDesiredSizeValue(ctrl).rawBits();
}

uint64_t ctrlEnqueue(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> ctrl{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isStreamController(ctrl)) {
        return rtThrowTypeError("enqueue called on incompatible receiver").rawBits();
    }
    Rooted<Value> stream{getSlotVal(ctrl, CtrlSlot::Stream)};
    if (getBoolSlot(ctrl, CtrlSlot::CloseRequested) ||
        getNumSlot(stream, StreamSlot::State) != kStreamReadable) {
        return rtThrowTypeError("Cannot enqueue a chunk into a closed or errored ReadableStream")
            .rawBits();
    }
    Rooted<Value> chunk{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> reader{getSlotVal(stream, StreamSlot::Reader)};
    if (readerHasRequests(reader)) {
        Rooted<Value> cap{readerPopRequest(reader)};
        Rooted<Value> res{makeIterResult(chunk, /*done=*/false)};
        rtSettleCapability(cap, res, /*reject=*/false);
    } else {
        double chunkSize = 1.0;
        Rooted<Value> sizeFn{getSlotVal(ctrl, CtrlSlot::SizeFn)};
        if (rtIsCallableValue(sizeFn.get())) {
            Value caught;
            Rooted<Value> sv{Value::fromUndefined()};
            if (rtTryCatch(
                    [&] {
                        RootedBlock callArgs(1);
                        callArgs.set(0, chunk.get());
                        sv.set(Value(bronze_dynamic_call(sizeFn.get().rawBits(),
                                                         Value::fromUndefined().rawBits(), 1,
                                                         callArgs.data())));
                    },
                    caught)) {
                Rooted<Value> err{caught};
                controllerError(ctrl, err);
                rtThrow(err.get());
            }
            chunkSize = rtToNumber(sv.get());
            if (std::isnan(chunkSize) || chunkSize < 0.0 || std::isinf(chunkSize)) {
                Rooted<Value> re{rtNewErrorValue(ErrorKind::RangeError,
                                                 "ReadableStream strategy size must be finite >= 0")};
                controllerError(ctrl, re);
                rtThrow(re.get());
            }
        }
        queuePush(ctrl, chunk, chunkSize);
    }
    callPullIfNeeded(ctrl);
    return Value::fromUndefined().rawBits();
}

uint64_t ctrlClose(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> ctrl{Value(thisBits)};
    if (!isStreamController(ctrl)) {
        return rtThrowTypeError("close called on incompatible receiver").rawBits();
    }
    Rooted<Value> stream{getSlotVal(ctrl, CtrlSlot::Stream)};
    if (getBoolSlot(ctrl, CtrlSlot::CloseRequested) ||
        getNumSlot(stream, StreamSlot::State) != kStreamReadable) {
        return rtThrowTypeError("Cannot close a closed or errored ReadableStream").rawBits();
    }
    setBoolSlot(ctrl, CtrlSlot::CloseRequested, true);
    if (queueEmpty(ctrl)) streamClose(stream);
    return Value::fromUndefined().rawBits();
}

uint64_t ctrlError(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> ctrl{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isStreamController(ctrl)) {
        return rtThrowTypeError("error called on incompatible receiver").rawBits();
    }
    Rooted<Value> err{argc > 0 ? args[0] : Value::fromUndefined()};
    controllerError(ctrl, err);
    return Value::fromUndefined().rawBits();
}

// ---- Reader methods --------------------------------------------------------

uint64_t readerGetClosed(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> reader{Value(thisBits)};
    if (!isStreamReader(reader)) {
        return rtThrowTypeError("closed called on incompatible receiver").rawBits();
    }
    Rooted<Value> closedCap{getSlotVal(reader, ReaderSlot::ClosedCap)};
    return rtCapabilityPromise(closedCap.get()).rawBits();
}

uint64_t readerRead(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> reader{Value(thisBits)};
    if (!isStreamReader(reader)) {
        Rooted<Value> te{rtNewErrorValue(ErrorKind::TypeError, "read called on incompatible receiver")};
        return makeRejectedPromise(te).rawBits();
    }
    Rooted<Value> stream{getSlotVal(reader, ReaderSlot::Stream)};
    if (!isReadableStream(stream)) {
        Rooted<Value> te{rtNewErrorValue(ErrorKind::TypeError,
                                         "Cannot read from a released ReadableStreamDefaultReader")};
        return makeRejectedPromise(te).rawBits();
    }
    setBoolSlot(stream, StreamSlot::Disturbed, true);
    const double st = getNumSlot(stream, StreamSlot::State);
    if (st == kStreamClosed) {
        Rooted<Value> undef{Value::fromUndefined()};
        Rooted<Value> res{makeIterResult(undef, /*done=*/true)};
        return rtPromiseResolveValue(res).rawBits();
    }
    if (st == kStreamErrored) {
        Rooted<Value> err{getSlotVal(stream, StreamSlot::StoredError)};
        return makeRejectedPromise(err).rawBits();
    }
    Rooted<Value> ctrl{getSlotVal(stream, StreamSlot::Controller)};
    if (!queueEmpty(ctrl)) {
        Rooted<Value> chunk{queuePop(ctrl)};
        if (getBoolSlot(ctrl, CtrlSlot::CloseRequested) && queueEmpty(ctrl)) {
            streamClose(stream);
        } else {
            callPullIfNeeded(ctrl);
        }
        Rooted<Value> res{makeIterResult(chunk, /*done=*/false)};
        return rtPromiseResolveValue(res).rawBits();
    }
    Rooted<Value> cap{rtNewPromiseCapabilityForIntrinsic()};
    readerPushRequest(reader, cap);
    callPullIfNeeded(ctrl);
    return rtCapabilityPromise(cap.get()).rawBits();
}

uint64_t readerCancel(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> reader{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isStreamReader(reader)) {
        Rooted<Value> te{
            rtNewErrorValue(ErrorKind::TypeError, "cancel called on incompatible receiver")};
        return makeRejectedPromise(te).rawBits();
    }
    Rooted<Value> stream{getSlotVal(reader, ReaderSlot::Stream)};
    if (!isReadableStream(stream)) {
        Rooted<Value> te{rtNewErrorValue(ErrorKind::TypeError,
                                         "Cannot cancel a released ReadableStreamDefaultReader")};
        return makeRejectedPromise(te).rawBits();
    }
    Rooted<Value> reason{argc > 0 ? args[0] : Value::fromUndefined()};
    return streamCancel(stream, reason).rawBits();
}

uint64_t readerReleaseLock(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> reader{Value(thisBits)};
    if (!isStreamReader(reader)) {
        return rtThrowTypeError("releaseLock called on incompatible receiver").rawBits();
    }
    Rooted<Value> stream{getSlotVal(reader, ReaderSlot::Stream)};
    if (!isReadableStream(stream)) return Value::fromUndefined().rawBits();
    Rooted<Value> relErr{rtNewErrorValue(ErrorKind::TypeError, "Reader was released")};
    while (readerHasRequests(reader)) {
        Rooted<Value> cap{readerPopRequest(reader)};
        rtSettleCapability(cap, relErr, /*reject=*/true);
    }
    Rooted<Value> closedCap{getSlotVal(reader, ReaderSlot::ClosedCap)};
    if (rtPromiseStateOf(rtCapabilityPromise(closedCap.get())) == PromiseState::Pending) {
        markPromiseHandled(rtCapabilityPromise(closedCap.get()));
        rtSettleCapability(closedCap, relErr, /*reject=*/true);
    } else {
        Rooted<Value> newCap{rtNewPromiseCapabilityForIntrinsic()};
        markPromiseHandled(rtCapabilityPromise(newCap.get()));
        rtSettleCapability(newCap, relErr, /*reject=*/true);
        setSlotVal(reader, ReaderSlot::ClosedCap, newCap.get());
    }
    setSlotVal(stream, StreamSlot::Reader, Value::fromUndefined());
    setSlotVal(reader, ReaderSlot::Stream, Value::fromUndefined());
    return Value::fromUndefined().rawBits();
}

Value acquireDefaultReader(Rooted<Value>& stream) {
    if (getSlotVal(stream, StreamSlot::Reader).isObject()) {
        return rtThrowTypeError("ReadableStream is locked to a reader");
    }
    ObjectHeader* rObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(),
        rtRootShapeForPrototype(webBuiltins().readableStreamDefaultReaderProto),
        ReaderSlot::kCount);
    rObj->header.flags = HeapKind::Plain;
    Rooted<Value> reader{Value::fromObject(rObj)};
    Rooted<Value> reqs{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    Rooted<Value> closedCap{rtNewPromiseCapabilityForIntrinsic()};
    setNumSlot(reader, ReaderSlot::Brand, kBrandReader);
    setSlotVal(reader, ReaderSlot::Stream, stream.get());
    setSlotVal(reader, ReaderSlot::ReadRequests, reqs.get());
    setNumSlot(reader, ReaderSlot::ReqHead, 0.0);
    setSlotVal(reader, ReaderSlot::ClosedCap, closedCap.get());
    setSlotVal(stream, StreamSlot::Reader, reader.get());

    const double st = getNumSlot(stream, StreamSlot::State);
    if (st == kStreamClosed) {
        Rooted<Value> undef{Value::fromUndefined()};
        rtSettleCapability(closedCap, undef, /*reject=*/false);
    } else if (st == kStreamErrored) {
        Rooted<Value> err{getSlotVal(stream, StreamSlot::StoredError)};
        markPromiseHandled(rtCapabilityPromise(closedCap.get()));
        rtSettleCapability(closedCap, err, /*reject=*/true);
    }
    return reader.get();
}

// ---- ReadableStream async iterator -----------------------------------------

uint64_t asyncIterNextDoneCheck(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> reader{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> res{argc > 0 ? args[0] : Value::fromUndefined()};
    if (res.get().isObject()) {
        Rooted<Value> dk{rtMakeString("done")};
        Value dv = Value(bronze_elem_get(res.get().rawBits(), dk.get().rawBits()));
        if (bronze_truthy(dv.rawBits()) != 0) {
            readerReleaseLock(0, reader.get().rawBits(), 0, nullptr);
        }
    }
    return res.get().rawBits();
}

uint64_t asyncIterNext(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> it{Value(thisBits)};
    Rooted<Value> reader{isStreamAsyncIter(it) ? getSlotVal(it, AsyncIterSlot::Reader)
                                               : Value::fromUndefined()};
    if (!isStreamReader(reader) || !getSlotVal(reader, ReaderSlot::Stream).isObject()) {
        Rooted<Value> undef{Value::fromUndefined()};
        Rooted<Value> res{makeIterResult(undef, /*done=*/true)};
        return rtPromiseResolveValue(res).rawBits();
    }
    Rooted<Value> readProm{Value(readerRead(0, reader.get().rawBits(), 0, nullptr))};
    Rooted<Value> cap{rtNewPromiseCapabilityForIntrinsic()};
    Rooted<Value> onFul{rtMakeNativeClosure(asyncIterNextDoneCheck, reader, 1)};
    Rooted<Value> onRej{Value::fromUndefined()};
    rtPerformPromiseThen(readProm, onFul, onRej, cap);
    return rtCapabilityPromise(cap.get()).rawBits();
}

uint64_t asyncIterReturn(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> it{Value(thisBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> val{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> reader{isStreamAsyncIter(it) ? getSlotVal(it, AsyncIterSlot::Reader)
                                               : Value::fromUndefined()};
    const bool preventCancel =
        isStreamAsyncIter(it) ? getBoolSlot(it, AsyncIterSlot::PreventCancel) : false;
    if (isStreamReader(reader) && getSlotVal(reader, ReaderSlot::Stream).isObject()) {
        if (!preventCancel) {
            RootedBlock cargs(1);
            cargs.set(0, val.get());
            (void)readerCancel(0, reader.get().rawBits(), 1, cargs.data());
        }
        readerReleaseLock(0, reader.get().rawBits(), 0, nullptr);
    }
    Rooted<Value> res{makeIterResult(val, /*done=*/true)};
    return rtPromiseResolveValue(res).rawBits();
}

uint64_t asyncIterSelf(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    return thisBits;
}

// ---- ReadableStream methods & ctor -----------------------------------------

uint64_t rsGetLocked(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> stream{Value(thisBits)};
    if (!isReadableStream(stream)) {
        return rtThrowTypeError("ReadableStream.prototype.locked called on incompatible receiver")
            .rawBits();
    }
    return Value::fromBool(getSlotVal(stream, StreamSlot::Reader).isObject()).rawBits();
}

uint64_t rsGetReader(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> stream{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isReadableStream(stream)) {
        return rtThrowTypeError(
                   "ReadableStream.prototype.getReader called on incompatible receiver")
            .rawBits();
    }
    if (argc > 0 && !args[0].isUndefined() && args[0].isObject()) {
        Rooted<Value> opts{args[0]};
        Rooted<Value> mk{rtMakeString("mode")};
        Value mv = Value(bronze_elem_get(opts.get().rawBits(), mk.get().rawBits()));
        if (!mv.isUndefined()) {
            return rtThrowTypeError("ReadableStreamBYOBReader is not supported").rawBits();
        }
    }
    return acquireDefaultReader(stream).rawBits();
}

uint64_t rsCancel(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> stream{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isReadableStream(stream)) {
        Rooted<Value> te{rtNewErrorValue(
            ErrorKind::TypeError, "ReadableStream.prototype.cancel called on incompatible receiver")};
        return makeRejectedPromise(te).rawBits();
    }
    if (getSlotVal(stream, StreamSlot::Reader).isObject()) {
        Rooted<Value> te{
            rtNewErrorValue(ErrorKind::TypeError, "Cannot cancel a locked ReadableStream")};
        return makeRejectedPromise(te).rawBits();
    }
    Rooted<Value> reason{argc > 0 ? args[0] : Value::fromUndefined()};
    return streamCancel(stream, reason).rawBits();
}

uint64_t rsValues(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> stream{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isReadableStream(stream)) {
        return rtThrowTypeError("ReadableStream.prototype.values called on incompatible receiver")
            .rawBits();
    }
    bool preventCancel = false;
    if (argc > 0 && args[0].isObject()) {
        Rooted<Value> opts{args[0]};
        Rooted<Value> pk{rtMakeString("preventCancel")};
        Value pv = Value(bronze_elem_get(opts.get().rawBits(), pk.get().rawBits()));
        preventCancel = bronze_truthy(pv.rawBits()) != 0;
    }
    Rooted<Value> reader{acquireDefaultReader(stream)};
    ObjectHeader* itObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtRootShapeForPrototype(rtObjectPrototype()), AsyncIterSlot::kCount);
    itObj->header.flags = HeapKind::Plain;
    Rooted<Value> iter{Value::fromObject(itObj)};
    setNumSlot(iter, AsyncIterSlot::Brand, kBrandAsyncIter);
    setSlotVal(iter, AsyncIterSlot::Reader, reader.get());
    setBoolSlot(iter, AsyncIterSlot::PreventCancel, preventCancel);
    setProtoMethod(iter, "next", asyncIterNext, 0, 0);
    setProtoMethod(iter, "return", asyncIterReturn, 1, 0);
    Rooted<Value> symKey{Value::fromSymbol(rtSymbolAsyncIterator())};
    Rooted<Value> selfFn{rtNativeFunction(asyncIterSelf, 0, "[Symbol.asyncIterator]", 0)};
    iter.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), symKey, selfFn,
                                                 /*ic=*/nullptr, /*enumerable=*/false,
                                                 /*defineOwn=*/true);
    return iter.get().rawBits();
}

uint64_t readableStreamCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    Shape* instShape = webBuiltins().readableStreamCtor.asObject<FunctionHeader>()->instance_shape;
    if (self.get().isObject() &&
        self.get().asObject<HeapObjectHeader>()->flags == HeapKind::Plain &&
        self.get().asObject<ObjectHeader>()->shape != nullptr &&
        self.get().asObject<ObjectHeader>()->shape->root != nullptr) {
        instShape = rtRootShapeForPrototype(
            self.get().asObject<ObjectHeader>()->shape->root->prototype);
    }
    ObjectHeader* inst = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), instShape, StreamSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    self.set(Value::fromObject(inst));

    RootedArgs args{argc, argv};
    Rooted<Value> source{Value::fromUndefined()};
    if (argc > 0 && !args[0].isUndefined()) {
        if (!args[0].isObject()) {
            return rtThrowTypeError("ReadableStream underlyingSource must be an object").rawBits();
        }
        source.set(args[0]);
    } else {
        source.set(Value(bronze_create_object()));
    }

    double highWaterMark = 1.0;
    Rooted<Value> sizeFn{Value::fromUndefined()};
    if (argc > 1 && !args[1].isUndefined()) {
        if (!args[1].isObject()) {
            return rtThrowTypeError("ReadableStream strategy must be an object").rawBits();
        }
        Rooted<Value> strat{args[1]};
        Rooted<Value> hk{rtMakeString("highWaterMark")};
        Value hv = Value(bronze_elem_get(strat.get().rawBits(), hk.get().rawBits()));
        if (!hv.isUndefined()) {
            highWaterMark = rtToNumber(hv);
            if (std::isnan(highWaterMark) || highWaterMark < 0.0) {
                return rtThrowRangeError("ReadableStream highWaterMark must be >= 0").rawBits();
            }
        }
        Rooted<Value> sk{rtMakeString("size")};
        Rooted<Value> sv{Value(bronze_elem_get(strat.get().rawBits(), sk.get().rawBits()))};
        if (!sv.get().isUndefined()) {
            if (!rtIsCallableValue(sv.get())) {
                return rtThrowTypeError("ReadableStream strategy.size must be callable").rawBits();
            }
            sizeFn.set(sv.get());
        }
    }

    Rooted<Value> startKey{rtMakeString("start")};
    Rooted<Value> startFn{Value(bronze_elem_get(source.get().rawBits(), startKey.get().rawBits()))};
    if (!startFn.get().isUndefined() && !rtIsCallableValue(startFn.get())) {
        return rtThrowTypeError("ReadableStream start must be callable").rawBits();
    }
    Rooted<Value> pullKey{rtMakeString("pull")};
    Rooted<Value> pullFn{Value(bronze_elem_get(source.get().rawBits(), pullKey.get().rawBits()))};
    if (!pullFn.get().isUndefined() && !rtIsCallableValue(pullFn.get())) {
        return rtThrowTypeError("ReadableStream pull must be callable").rawBits();
    }
    Rooted<Value> cancelKey{rtMakeString("cancel")};
    Rooted<Value> cancelFn{
        Value(bronze_elem_get(source.get().rawBits(), cancelKey.get().rawBits()))};
    if (!cancelFn.get().isUndefined() && !rtIsCallableValue(cancelFn.get())) {
        return rtThrowTypeError("ReadableStream cancel must be callable").rawBits();
    }

    ObjectHeader* ctrlObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(),
        rtRootShapeForPrototype(webBuiltins().readableStreamDefaultControllerProto),
        CtrlSlot::kCount);
    ctrlObj->header.flags = HeapKind::Plain;
    Rooted<Value> ctrl{Value::fromObject(ctrlObj)};
    Rooted<Value> qArr{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};

    setNumSlot(self, StreamSlot::Brand, kBrandStream);
    setNumSlot(self, StreamSlot::State, kStreamReadable);
    setBoolSlot(self, StreamSlot::Disturbed, false);
    setSlotVal(self, StreamSlot::Reader, Value::fromUndefined());
    setSlotVal(self, StreamSlot::StoredError, Value::fromUndefined());
    setSlotVal(self, StreamSlot::Controller, ctrl.get());

    setNumSlot(ctrl, CtrlSlot::Brand, kBrandController);
    setSlotVal(ctrl, CtrlSlot::Stream, self.get());
    setSlotVal(ctrl, CtrlSlot::Queue, qArr.get());
    setNumSlot(ctrl, CtrlSlot::QueueHead, 0.0);
    setNumSlot(ctrl, CtrlSlot::QueueTotalSize, 0.0);
    setNumSlot(ctrl, CtrlSlot::HighWaterMark, highWaterMark);
    setSlotVal(ctrl, CtrlSlot::SizeFn, sizeFn.get());
    setSlotVal(ctrl, CtrlSlot::PullFn, pullFn.get());
    setSlotVal(ctrl, CtrlSlot::CancelFn, cancelFn.get());
    setSlotVal(ctrl, CtrlSlot::UnderlyingSource, source.get());
    setBoolSlot(ctrl, CtrlSlot::Started, false);
    setBoolSlot(ctrl, CtrlSlot::CloseRequested, false);
    setBoolSlot(ctrl, CtrlSlot::Pulling, false);
    setBoolSlot(ctrl, CtrlSlot::PullAgain, false);

    Rooted<Value> startRes{Value::fromUndefined()};
    if (rtIsCallableValue(startFn.get())) {
        RootedBlock callArgs(1);
        callArgs.set(0, ctrl.get());
        startRes.set(Value(bronze_dynamic_call(startFn.get().rawBits(), source.get().rawBits(), 1,
                                               callArgs.data())));
    }
    Rooted<Value> startProm{rtPromiseResolveValue(startRes)};
    Rooted<Value> onFul{rtMakeNativeClosure(onStartFulfilled, ctrl, 1)};
    Rooted<Value> onRej{rtMakeNativeClosure(onControllerRejected, ctrl, 1)};
    Rooted<Value> noCap{Value::fromUndefined()};
    rtPerformPromiseThen(startProm, onFul, onRej, noCap);
    return self.get().rawBits();
}

}  // namespace

bool isReadableStreamValue(Value v) noexcept { return isReadableStream(v); }

Value createStreamReaderForStream(Rooted<Value>& stream) {
    if (!isReadableStream(stream)) {
        return rtThrowTypeError("ReadableStreamDefaultReader requires a ReadableStream");
    }
    return acquireDefaultReader(stream);
}

void initStreamsBuiltins() {
    auto& w = webBuiltins();
    {
        ObjectHeader* cp = ObjectHeader::create(
            rtHeap(), rtArena(), rtNewRootShape(rtObjectPrototype()));
        cp->header.flags = HeapKind::Plain;
        Rooted<Value> proto{Value::fromObject(cp)};
        rtDefineToStringTag(proto, "ReadableStreamDefaultController");
        setProtoGetter(proto, "desiredSize", ctrlGetDesiredSize);
        setProtoMethod(proto, "enqueue", ctrlEnqueue, 1, 0);
        setProtoMethod(proto, "close", ctrlClose, 0, 0);
        setProtoMethod(proto, "error", ctrlError, 1, 0);
        w.readableStreamDefaultControllerProto = proto.get();
    }
    {
        ObjectHeader* rp = ObjectHeader::create(
            rtHeap(), rtArena(), rtNewRootShape(rtObjectPrototype()));
        rp->header.flags = HeapKind::Plain;
        Rooted<Value> proto{Value::fromObject(rp)};
        rtDefineToStringTag(proto, "ReadableStreamDefaultReader");
        setProtoGetter(proto, "closed", readerGetClosed);
        setProtoMethod(proto, "read", readerRead, 0, 0);
        setProtoMethod(proto, "cancel", readerCancel, 1, 0);
        setProtoMethod(proto, "releaseLock", readerReleaseLock, 0, 0);
        w.readableStreamDefaultReaderProto = proto.get();
    }

    buildWebClass("ReadableStream", readableStreamCtorImpl, 0, w.readableStreamCtor,
                  w.readableStreamProto);
    {
        Rooted<Value> proto{w.readableStreamProto};
        setProtoGetter(proto, "locked", rsGetLocked);
        setProtoMethod(proto, "getReader", rsGetReader, 1, 0);
        setProtoMethod(proto, "cancel", rsCancel, 1, 0);
        setProtoMethod(proto, "pipeTo", rsPipeTo, 2, 1);
        setProtoMethod(proto, "pipeThrough", rsPipeThrough, 2, 1);
        setProtoMethod(proto, "values", rsValues, 1, 0);
        Rooted<Value> symKey{Value::fromSymbol(rtSymbolAsyncIterator())};
        Rooted<Value> valuesFn{rtNativeFunction(rsValues, 1, "values", 0)};
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), symKey, valuesFn,
                                                      /*ic=*/nullptr, /*enumerable=*/false,
                                                      /*defineOwn=*/true);
        w.readableStreamProto = proto.get();
    }
}

}  // namespace bronze::runtime::web_detail
