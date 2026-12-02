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

bool isReadableStream(Rooted<Value>& v) {
    return bronze_truthy(getHiddenProp(v, "__bronze_rs").rawBits()) != 0;
}

bool isStreamController(Rooted<Value>& v) {
    return bronze_truthy(getHiddenProp(v, "__bronze_rsc").rawBits()) != 0;
}

bool isStreamReader(Rooted<Value>& v) {
    return bronze_truthy(getHiddenProp(v, "__bronze_rsr").rawBits()) != 0;
}

double getNumProp(Rooted<Value>& obj, const char* name) {
    Value v = getHiddenProp(obj, name);
    return v.isNumber() ? v.asNumber() : 0.0;
}

bool getBoolProp(Rooted<Value>& obj, const char* name) {
    return bronze_truthy(getHiddenProp(obj, name).rawBits()) != 0;
}

void setNumProp(Rooted<Value>& obj, const char* name, double d) {
    Rooted<Value> v{Value::fromDouble(d)};
    setOwnProp(obj, name, v, /*enumerable=*/false);
}

void setBoolProp(Rooted<Value>& obj, const char* name, bool b) {
    Rooted<Value> v{Value::fromBool(b)};
    setOwnProp(obj, name, v, /*enumerable=*/false);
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

bool queueEmpty(Rooted<Value>& ctrl) {
    Rooted<Value> q{getHiddenProp(ctrl, "__queue")};
    const uint32_t head = static_cast<uint32_t>(getNumProp(ctrl, "__queueHead"));
    return head >= q.get().asObject<ArrayHeader>()->length;
}

void queueReset(Rooted<Value>& ctrl) {
    Rooted<Value> empty{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    setOwnProp(ctrl, "__queue", empty, /*enumerable=*/false);
    setNumProp(ctrl, "__queueHead", 0.0);
    setNumProp(ctrl, "__queueTotalSize", 0.0);
}

void queuePush(Rooted<Value>& ctrl, Rooted<Value>& chunk, double size) {
    Rooted<Value> q{getHiddenProp(ctrl, "__queue")};
    const uint32_t idx = q.get().asObject<ArrayHeader>()->length;
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, chunk);
    Rooted<Value> szVal{Value::fromDouble(size)};
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx + 1, szVal);
    setNumProp(ctrl, "__queueTotalSize", getNumProp(ctrl, "__queueTotalSize") + size);
}

Value queuePop(Rooted<Value>& ctrl) {
    Rooted<Value> q{getHiddenProp(ctrl, "__queue")};
    const uint32_t head = static_cast<uint32_t>(getNumProp(ctrl, "__queueHead"));
    Rooted<Value> chunk{q.get().asObject<ArrayHeader>()->getElem(head)};
    const double sz = q.get().asObject<ArrayHeader>()->getElem(head + 1).asNumber();
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), head, Value::fromUndefined());
    q.get().asObject<ArrayHeader>()->setElem(rtHeap(), head + 1, Value::fromUndefined());
    const uint32_t newHead = head + 2;
    const uint32_t len = q.get().asObject<ArrayHeader>()->length;
    if (newHead >= len) {
        queueReset(ctrl);
    } else {
        setNumProp(ctrl, "__queueHead", static_cast<double>(newHead));
        double total = getNumProp(ctrl, "__queueTotalSize") - sz;
        if (total < 0.0) total = 0.0;
        setNumProp(ctrl, "__queueTotalSize", total);
        if (newHead >= 128 && newHead * 2 >= len) {
            const uint32_t rem = len - newHead;
            Rooted<Value> compact{Value::fromObject(ArrayHeader::create(rtHeap(), rem))};
            for (uint32_t i = 0; i < rem; ++i) {
                Rooted<Value> el{q.get().asObject<ArrayHeader>()->getElem(newHead + i)};
                compact.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, el);
            }
            setOwnProp(ctrl, "__queue", compact, /*enumerable=*/false);
            setNumProp(ctrl, "__queueHead", 0.0);
        }
    }
    return chunk.get();
}

bool readerHasRequests(Rooted<Value>& reader) {
    if (!isStreamReader(reader)) return false;
    Rooted<Value> reqs{getHiddenProp(reader, "__readRequests")};
    const uint32_t head = static_cast<uint32_t>(getNumProp(reader, "__reqHead"));
    return head < reqs.get().asObject<ArrayHeader>()->length;
}

Value readerPopRequest(Rooted<Value>& reader) {
    Rooted<Value> reqs{getHiddenProp(reader, "__readRequests")};
    const uint32_t head = static_cast<uint32_t>(getNumProp(reader, "__reqHead"));
    Rooted<Value> cap{reqs.get().asObject<ArrayHeader>()->getElem(head)};
    reqs.get().asObject<ArrayHeader>()->setElem(rtHeap(), head, Value::fromUndefined());
    const uint32_t nextHead = head + 1;
    const uint32_t len = reqs.get().asObject<ArrayHeader>()->length;
    if (nextHead >= len) {
        Rooted<Value> empty{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
        setOwnProp(reader, "__readRequests", empty, /*enumerable=*/false);
        setNumProp(reader, "__reqHead", 0.0);
    } else {
        setNumProp(reader, "__reqHead", static_cast<double>(nextHead));
    }
    return cap.get();
}

void readerPushRequest(Rooted<Value>& reader, Rooted<Value>& cap) {
    Rooted<Value> reqs{getHiddenProp(reader, "__readRequests")};
    const uint32_t idx = reqs.get().asObject<ArrayHeader>()->length;
    reqs.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, cap);
}

void controllerError(Rooted<Value>& ctrl, Rooted<Value>& err);
void callPullIfNeeded(Rooted<Value>& ctrl);

void streamClose(Rooted<Value>& stream) {
    if (getNumProp(stream, "__state") != kStreamReadable) return;
    setNumProp(stream, "__state", kStreamClosed);
    Rooted<Value> reader{getHiddenProp(stream, "__reader")};
    if (!isStreamReader(reader)) return;
    while (readerHasRequests(reader)) {
        Rooted<Value> cap{readerPopRequest(reader)};
        Rooted<Value> undef{Value::fromUndefined()};
        Rooted<Value> res{makeIterResult(undef, /*done=*/true)};
        rtSettleCapability(cap, res, /*reject=*/false);
    }
    Rooted<Value> closedCap{getHiddenProp(reader, "__closedCap")};
    Rooted<Value> undef{Value::fromUndefined()};
    rtSettleCapability(closedCap, undef, /*reject=*/false);
}

void controllerError(Rooted<Value>& ctrl, Rooted<Value>& err) {
    Rooted<Value> stream{getHiddenProp(ctrl, "__stream")};
    if (getNumProp(stream, "__state") != kStreamReadable) return;
    queueReset(ctrl);
    setNumProp(stream, "__state", kStreamErrored);
    setOwnProp(stream, "__storedError", err, /*enumerable=*/false);
    Rooted<Value> reader{getHiddenProp(stream, "__reader")};
    if (!isStreamReader(reader)) return;
    while (readerHasRequests(reader)) {
        Rooted<Value> cap{readerPopRequest(reader)};
        rtSettleCapability(cap, err, /*reject=*/true);
    }
    Rooted<Value> closedCap{getHiddenProp(reader, "__closedCap")};
    markPromiseHandled(rtCapabilityPromise(closedCap.get()));
    rtSettleCapability(closedCap, err, /*reject=*/true);
}

Value controllerDesiredSizeValue(Rooted<Value>& ctrl) {
    Rooted<Value> stream{getHiddenProp(ctrl, "__stream")};
    const double st = getNumProp(stream, "__state");
    if (st == kStreamErrored) return Value::fromNull();
    if (st == kStreamClosed) return Value::fromDouble(0.0);
    return Value::fromDouble(getNumProp(ctrl, "__highWaterMark") -
                             getNumProp(ctrl, "__queueTotalSize"));
}

bool shouldCallPull(Rooted<Value>& ctrl) {
    Rooted<Value> stream{getHiddenProp(ctrl, "__stream")};
    if (getNumProp(stream, "__state") != kStreamReadable) return false;
    if (getBoolProp(ctrl, "__closeRequested")) return false;
    if (!getBoolProp(ctrl, "__started")) return false;
    Rooted<Value> reader{getHiddenProp(stream, "__reader")};
    if (readerHasRequests(reader)) return true;
    const double ds =
        getNumProp(ctrl, "__highWaterMark") - getNumProp(ctrl, "__queueTotalSize");
    return ds > 0.0;
}

uint64_t onPullFulfilled(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> ctrl{Value(envBits)};
    setBoolProp(ctrl, "__pulling", false);
    if (getBoolProp(ctrl, "__pullAgain")) {
        setBoolProp(ctrl, "__pullAgain", false);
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
    setBoolProp(ctrl, "__started", true);
    callPullIfNeeded(ctrl);
    return Value::fromUndefined().rawBits();
}

void callPullIfNeeded(Rooted<Value>& ctrl) {
    if (!shouldCallPull(ctrl)) return;
    if (getBoolProp(ctrl, "__pulling")) {
        setBoolProp(ctrl, "__pullAgain", true);
        return;
    }
    Rooted<Value> pullFn{getHiddenProp(ctrl, "__pullFn")};
    if (!rtIsCallableValue(pullFn.get())) return;
    setBoolProp(ctrl, "__pulling", true);
    Rooted<Value> source{getHiddenProp(ctrl, "__underlyingSource")};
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
    setBoolProp(stream, "__disturbed", true);
    const double st = getNumProp(stream, "__state");
    if (st == kStreamClosed) {
        Rooted<Value> undef{Value::fromUndefined()};
        return rtPromiseResolveValue(undef);
    }
    if (st == kStreamErrored) {
        Rooted<Value> err{getHiddenProp(stream, "__storedError")};
        return makeRejectedPromise(err);
    }
    Rooted<Value> ctrl{getHiddenProp(stream, "__controller")};
    queueReset(ctrl);
    streamClose(stream);

    Rooted<Value> cancelFn{getHiddenProp(ctrl, "__cancelFn")};
    if (!rtIsCallableValue(cancelFn.get())) {
        Rooted<Value> undef{Value::fromUndefined()};
        return rtPromiseResolveValue(undef);
    }
    Rooted<Value> source{getHiddenProp(ctrl, "__underlyingSource")};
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
    Rooted<Value> stream{getHiddenProp(ctrl, "__stream")};
    if (getBoolProp(ctrl, "__closeRequested") || getNumProp(stream, "__state") != kStreamReadable) {
        return rtThrowTypeError("Cannot enqueue a chunk into a closed or errored ReadableStream")
            .rawBits();
    }
    Rooted<Value> chunk{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> reader{getHiddenProp(stream, "__reader")};
    if (readerHasRequests(reader)) {
        Rooted<Value> cap{readerPopRequest(reader)};
        Rooted<Value> res{makeIterResult(chunk, /*done=*/false)};
        rtSettleCapability(cap, res, /*reject=*/false);
    } else {
        double chunkSize = 1.0;
        Rooted<Value> sizeFn{getHiddenProp(ctrl, "__sizeFn")};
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
    Rooted<Value> stream{getHiddenProp(ctrl, "__stream")};
    if (getBoolProp(ctrl, "__closeRequested") || getNumProp(stream, "__state") != kStreamReadable) {
        return rtThrowTypeError("Cannot close a closed or errored ReadableStream").rawBits();
    }
    setBoolProp(ctrl, "__closeRequested", true);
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
    Rooted<Value> closedCap{getHiddenProp(reader, "__closedCap")};
    return rtCapabilityPromise(closedCap.get()).rawBits();
}

uint64_t readerRead(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> reader{Value(thisBits)};
    if (!isStreamReader(reader)) {
        Rooted<Value> te{rtNewErrorValue(ErrorKind::TypeError, "read called on incompatible receiver")};
        return makeRejectedPromise(te).rawBits();
    }
    Rooted<Value> stream{getHiddenProp(reader, "__stream")};
    if (!isReadableStream(stream)) {
        Rooted<Value> te{rtNewErrorValue(ErrorKind::TypeError,
                                         "Cannot read from a released ReadableStreamDefaultReader")};
        return makeRejectedPromise(te).rawBits();
    }
    setBoolProp(stream, "__disturbed", true);
    const double st = getNumProp(stream, "__state");
    if (st == kStreamClosed) {
        Rooted<Value> undef{Value::fromUndefined()};
        Rooted<Value> res{makeIterResult(undef, /*done=*/true)};
        return rtPromiseResolveValue(res).rawBits();
    }
    if (st == kStreamErrored) {
        Rooted<Value> err{getHiddenProp(stream, "__storedError")};
        return makeRejectedPromise(err).rawBits();
    }
    Rooted<Value> ctrl{getHiddenProp(stream, "__controller")};
    if (!queueEmpty(ctrl)) {
        Rooted<Value> chunk{queuePop(ctrl)};
        if (getBoolProp(ctrl, "__closeRequested") && queueEmpty(ctrl)) {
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
    Rooted<Value> stream{getHiddenProp(reader, "__stream")};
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
    Rooted<Value> stream{getHiddenProp(reader, "__stream")};
    if (!isReadableStream(stream)) return Value::fromUndefined().rawBits();
    Rooted<Value> relErr{rtNewErrorValue(ErrorKind::TypeError, "Reader was released")};
    while (readerHasRequests(reader)) {
        Rooted<Value> cap{readerPopRequest(reader)};
        rtSettleCapability(cap, relErr, /*reject=*/true);
    }
    Rooted<Value> closedCap{getHiddenProp(reader, "__closedCap")};
    if (rtPromiseStateOf(rtCapabilityPromise(closedCap.get())) == PromiseState::Pending) {
        markPromiseHandled(rtCapabilityPromise(closedCap.get()));
        rtSettleCapability(closedCap, relErr, /*reject=*/true);
    } else {
        Rooted<Value> newCap{rtNewPromiseCapabilityForIntrinsic()};
        markPromiseHandled(rtCapabilityPromise(newCap.get()));
        rtSettleCapability(newCap, relErr, /*reject=*/true);
        setOwnProp(reader, "__closedCap", newCap, /*enumerable=*/false);
    }
    Rooted<Value> undef{Value::fromUndefined()};
    setOwnProp(stream, "__reader", undef, /*enumerable=*/false);
    setOwnProp(reader, "__stream", undef, /*enumerable=*/false);
    return Value::fromUndefined().rawBits();
}

Value acquireDefaultReader(Rooted<Value>& stream) {
    if (getHiddenProp(stream, "__reader").isObject()) {
        return rtThrowTypeError("ReadableStream is locked to a reader");
    }
    ObjectHeader* rObj = ObjectHeader::create(
        rtHeap(), rtArena(),
        rtRootShapeForPrototype(webBuiltins().readableStreamDefaultReaderProto));
    rObj->header.flags = HeapKind::Plain;
    Rooted<Value> reader{Value::fromObject(rObj)};
    Rooted<Value> tVal{Value::fromBool(true)};
    Rooted<Value> reqs{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    Rooted<Value> closedCap{rtNewPromiseCapabilityForIntrinsic()};
    setOwnProp(reader, "__bronze_rsr", tVal, /*enumerable=*/false);
    setOwnProp(reader, "__stream", stream, /*enumerable=*/false);
    setOwnProp(reader, "__readRequests", reqs, /*enumerable=*/false);
    setNumProp(reader, "__reqHead", 0.0);
    setOwnProp(reader, "__closedCap", closedCap, /*enumerable=*/false);
    setOwnProp(stream, "__reader", reader, /*enumerable=*/false);

    const double st = getNumProp(stream, "__state");
    if (st == kStreamClosed) {
        Rooted<Value> undef{Value::fromUndefined()};
        rtSettleCapability(closedCap, undef, /*reject=*/false);
    } else if (st == kStreamErrored) {
        Rooted<Value> err{getHiddenProp(stream, "__storedError")};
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
    Rooted<Value> reader{getHiddenProp(it, "__reader")};
    if (!isStreamReader(reader) || !getHiddenProp(reader, "__stream").isObject()) {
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
    Rooted<Value> reader{getHiddenProp(it, "__reader")};
    const bool preventCancel = getBoolProp(it, "__preventCancel");
    if (isStreamReader(reader) && getHiddenProp(reader, "__stream").isObject()) {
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
    return Value::fromBool(getHiddenProp(stream, "__reader").isObject()).rawBits();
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
    if (getHiddenProp(stream, "__reader").isObject()) {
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
    Rooted<Value> iter{Value(bronze_create_object())};
    setOwnProp(iter, "__reader", reader, /*enumerable=*/false);
    setBoolProp(iter, "__preventCancel", preventCancel);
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
    if (!self.get().isObject() ||
        self.get().asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
        ObjectHeader* inst = ObjectHeader::create(
            rtHeap(), rtArena(),
            webBuiltins().readableStreamCtor.asObject<FunctionHeader>()->instance_shape);
        inst->header.flags = HeapKind::Plain;
        self.set(Value::fromObject(inst));
    }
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

    ObjectHeader* ctrlObj = ObjectHeader::create(
        rtHeap(), rtArena(),
        rtRootShapeForPrototype(webBuiltins().readableStreamDefaultControllerProto));
    ctrlObj->header.flags = HeapKind::Plain;
    Rooted<Value> ctrl{Value::fromObject(ctrlObj)};
    Rooted<Value> undef{Value::fromUndefined()};
    Rooted<Value> qArr{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};

    setBoolProp(self, "__bronze_rs", true);
    setNumProp(self, "__state", kStreamReadable);
    setBoolProp(self, "__disturbed", false);
    setOwnProp(self, "__reader", undef, /*enumerable=*/false);
    setOwnProp(self, "__storedError", undef, /*enumerable=*/false);
    setOwnProp(self, "__controller", ctrl, /*enumerable=*/false);

    setBoolProp(ctrl, "__bronze_rsc", true);
    setOwnProp(ctrl, "__stream", self, /*enumerable=*/false);
    setOwnProp(ctrl, "__queue", qArr, /*enumerable=*/false);
    setNumProp(ctrl, "__queueHead", 0.0);
    setNumProp(ctrl, "__queueTotalSize", 0.0);
    setNumProp(ctrl, "__highWaterMark", highWaterMark);
    setOwnProp(ctrl, "__sizeFn", sizeFn, /*enumerable=*/false);
    setOwnProp(ctrl, "__pullFn", pullFn, /*enumerable=*/false);
    setOwnProp(ctrl, "__cancelFn", cancelFn, /*enumerable=*/false);
    setOwnProp(ctrl, "__underlyingSource", source, /*enumerable=*/false);
    setBoolProp(ctrl, "__started", false);
    setBoolProp(ctrl, "__closeRequested", false);
    setBoolProp(ctrl, "__pulling", false);
    setBoolProp(ctrl, "__pullAgain", false);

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
