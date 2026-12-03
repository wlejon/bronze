#include "runtime/builtin_web_internal.h"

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

constexpr double kBrandTs = 9007199254740943.0;
constexpr double kBrandTsCtrl = 9007199254740944.0;

namespace TsSlot {
enum : uint32_t { Brand, Readable, Writable, Controller, kCount };
}

namespace TsCtrlSlot {
enum : uint32_t {
    Brand,
    TransformStream,
    ReadableCtrl,
    WritableCtrl,
    Transformer,
    TransformFn,
    FlushFn,
    CancelFn,
    kCount,
};
}

bool hasBrand(Value v, uint32_t slots, double brand) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == slots &&
           o->internalSlot(0).rawBits() == Value::fromDouble(brand).rawBits();
}


bool isTs(Value v) noexcept { return hasBrand(v, TsSlot::kCount, kBrandTs); }
bool isTsCtrl(Value v) noexcept { return hasBrand(v, TsCtrlSlot::kCount, kBrandTsCtrl); }

inline Value getSlot(Rooted<Value>& o, uint32_t s) noexcept {
    return o.get().asObject<ObjectHeader>()->internalSlot(s);
}
inline void setSlot(Rooted<Value>& o, uint32_t s, Value v) noexcept {
    o.get().asObject<ObjectHeader>()->setInternalSlot(s, v);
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

Value callMethod0(Rooted<Value>& obj, const char* name) {
    Rooted<Value> k{rtMakeString(name)};
    Rooted<Value> fn{Value(bronze_elem_get(obj.get().rawBits(), k.get().rawBits()))};
    return Value(bronze_dynamic_call(fn.get().rawBits(), obj.get().rawBits(), 0, nullptr));
}

Value callMethod1(Rooted<Value>& obj, const char* name, Rooted<Value>& a0) {
    Rooted<Value> k{rtMakeString(name)};
    Rooted<Value> fn{Value(bronze_elem_get(obj.get().rawBits(), k.get().rawBits()))};
    RootedBlock args(1);
    args.set(0, a0.get());
    return Value(bronze_dynamic_call(fn.get().rawBits(), obj.get().rawBits(), 1, args.data()));
}


// ---- TransformStream & TransformStreamDefaultController ---------------------

uint64_t tsCtrlCtorImpl(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return webIllegalConstructor("TransformStreamDefaultController");
}

uint64_t tsCtrlGetDesiredSize(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> tc{Value(thisBits)};
    if (!isTsCtrl(tc.get())) {
        return rtThrowTypeError("TransformStreamDefaultController.desiredSize: incompatible receiver")
            .rawBits();
    }
    Rooted<Value> rc{getSlot(tc, TsCtrlSlot::ReadableCtrl)};
    Rooted<Value> dk{rtMakeString("desiredSize")};
    return bronze_elem_get(rc.get().rawBits(), dk.get().rawBits());
}

uint64_t tsCtrlEnqueue(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> tc{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isTsCtrl(tc.get())) {
        return rtThrowTypeError("TransformStreamDefaultController.enqueue: incompatible receiver")
            .rawBits();
    }
    Rooted<Value> rc{getSlot(tc, TsCtrlSlot::ReadableCtrl)};
    Rooted<Value> chunk{argc > 0 ? args[0] : Value::fromUndefined()};
    callMethod1(rc, "enqueue", chunk);
    return Value::fromUndefined().rawBits();
}

uint64_t tsCtrlError(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> tc{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isTsCtrl(tc.get())) {
        return rtThrowTypeError("TransformStreamDefaultController.error: incompatible receiver")
            .rawBits();
    }
    Rooted<Value> reason{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> rc{getSlot(tc, TsCtrlSlot::ReadableCtrl)};
    Rooted<Value> wc{getSlot(tc, TsCtrlSlot::WritableCtrl)};
    if (rc.get().isObject()) callMethod1(rc, "error", reason);
    if (wc.get().isObject()) callMethod1(wc, "error", reason);
    return Value::fromUndefined().rawBits();
}

uint64_t tsCtrlTerminate(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> tc{Value(thisBits)};
    if (!isTsCtrl(tc.get())) {
        return rtThrowTypeError("TransformStreamDefaultController.terminate: incompatible receiver")
            .rawBits();
    }
    Rooted<Value> rc{getSlot(tc, TsCtrlSlot::ReadableCtrl)};
    Rooted<Value> wc{getSlot(tc, TsCtrlSlot::WritableCtrl)};
    Value ignored;
    if (rc.get().isObject()) rtTryCatch([&] { callMethod0(rc, "close"); }, ignored);
    if (wc.get().isObject()) {
        Rooted<Value> err{rtNewErrorValue(ErrorKind::TypeError,
                                          "The transform stream has been terminated")};
        callMethod1(wc, "error", err);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t tsCaptureReadableCtrl(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> tc{Value(envBits)};
    RootedArgs args{argc, argv};
    if (argc > 0) setSlot(tc, TsCtrlSlot::ReadableCtrl, args[0]);
    return Value::fromUndefined().rawBits();
}

uint64_t tsReadableCancel(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> tc{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> reason{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> cancelFn{getSlot(tc, TsCtrlSlot::CancelFn)};
    Rooted<Value> tf{getSlot(tc, TsCtrlSlot::Transformer)};
    Rooted<Value> wc{getSlot(tc, TsCtrlSlot::WritableCtrl)};
    if (wc.get().isObject()) callMethod1(wc, "error", reason);
    if (rtIsCallableValue(cancelFn.get())) {
        RootedBlock cargs(1);
        cargs.set(0, reason.get());
        return bronze_dynamic_call(cancelFn.get().rawBits(), tf.get().rawBits(), 1, cargs.data());
    }
    return Value::fromUndefined().rawBits();
}

uint64_t tsCaptureWritableCtrl(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> env{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> tc{env.get().asObject<ArrayHeader>()->getElem(0)};
    Rooted<Value> startProm{env.get().asObject<ArrayHeader>()->getElem(1)};
    if (argc > 0) setSlot(tc, TsCtrlSlot::WritableCtrl, args[0]);
    return startProm.get().rawBits();
}

uint64_t tsSinkWrite(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> tc{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> chunk{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> tfFn{getSlot(tc, TsCtrlSlot::TransformFn)};
    if (!rtIsCallableValue(tfFn.get())) {
        Rooted<Value> rc{getSlot(tc, TsCtrlSlot::ReadableCtrl)};
        callMethod1(rc, "enqueue", chunk);
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> tf{getSlot(tc, TsCtrlSlot::Transformer)};
    RootedBlock cargs(2);
    cargs.set(0, chunk.get());
    cargs.set(1, tc.get());
    Value res;
    Value caught;
    if (rtTryCatch([&] {
            res = Value(bronze_dynamic_call(tfFn.get().rawBits(), tf.get().rawBits(), 2,
                                            cargs.data()));
        }, caught)) {
        Rooted<Value> err{caught};
        Rooted<Value> rc{getSlot(tc, TsCtrlSlot::ReadableCtrl)};
        if (rc.get().isObject()) callMethod1(rc, "error", err);
        rtThrow(err.get());
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> resRoot{res};
    Rooted<Value> p{rtPromiseResolveValue(resRoot)};
    Rooted<Value> cap{rtNewPromiseCapabilityForIntrinsic()};
    Rooted<Value> noFul{Value::fromUndefined()};
    Rooted<Value> onRej{rtMakeNativeClosure(
        [](uint64_t tcBits, uint64_t, uint32_t ac, const uint64_t* av) -> uint64_t {
            Rooted<Value> tcVal{Value(tcBits)};
            RootedArgs a{ac, av};
            Rooted<Value> err{ac > 0 ? a[0] : Value::fromUndefined()};
            Rooted<Value> rc{getSlot(tcVal, TsCtrlSlot::ReadableCtrl)};
            if (rc.get().isObject()) callMethod1(rc, "error", err);
            rtThrow(err.get());
            return Value::fromUndefined().rawBits();
        },
        tc, 1)};
    rtPerformPromiseThen(p, noFul, onRej, cap);
    return rtCapabilityPromise(cap.get()).rawBits();
}

uint64_t tsSinkClose(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> tc{Value(envBits)};
    Rooted<Value> flushFn{getSlot(tc, TsCtrlSlot::FlushFn)};
    Rooted<Value> tf{getSlot(tc, TsCtrlSlot::Transformer)};
    Rooted<Value> res{Value::fromUndefined()};
    if (rtIsCallableValue(flushFn.get())) {
        Value caught;
        if (rtTryCatch([&] {
                RootedBlock cargs(1);
                cargs.set(0, tc.get());
                res.set(Value(bronze_dynamic_call(flushFn.get().rawBits(), tf.get().rawBits(), 1,
                                                  cargs.data())));
            }, caught)) {
            Rooted<Value> err{caught};
            Rooted<Value> rc{getSlot(tc, TsCtrlSlot::ReadableCtrl)};
            if (rc.get().isObject()) callMethod1(rc, "error", err);
            rtThrow(err.get());
            return Value::fromUndefined().rawBits();
        }
    }
    Rooted<Value> p{rtPromiseResolveValue(res)};
    Rooted<Value> cap{rtNewPromiseCapabilityForIntrinsic()};
    Rooted<Value> onFul{rtMakeNativeClosure(
        [](uint64_t tcBits, uint64_t, uint32_t, const uint64_t*) -> uint64_t {
            Rooted<Value> tcVal{Value(tcBits)};
            Rooted<Value> rc{getSlot(tcVal, TsCtrlSlot::ReadableCtrl)};
            Value ignored;
            if (rc.get().isObject()) rtTryCatch([&] { callMethod0(rc, "close"); }, ignored);
            return Value::fromUndefined().rawBits();
        },
        tc, 1)};
    Rooted<Value> onRej{rtMakeNativeClosure(
        [](uint64_t tcBits, uint64_t, uint32_t ac, const uint64_t* av) -> uint64_t {
            Rooted<Value> tcVal{Value(tcBits)};
            RootedArgs a{ac, av};
            Rooted<Value> err{ac > 0 ? a[0] : Value::fromUndefined()};
            Rooted<Value> rc{getSlot(tcVal, TsCtrlSlot::ReadableCtrl)};
            if (rc.get().isObject()) callMethod1(rc, "error", err);
            rtThrow(err.get());
            return Value::fromUndefined().rawBits();
        },
        tc, 1)};
    rtPerformPromiseThen(p, onFul, onRej, cap);
    return rtCapabilityPromise(cap.get()).rawBits();
}

uint64_t tsSinkAbort(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> tc{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> reason{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> cancelFn{getSlot(tc, TsCtrlSlot::CancelFn)};
    Rooted<Value> tf{getSlot(tc, TsCtrlSlot::Transformer)};
    Rooted<Value> rc{getSlot(tc, TsCtrlSlot::ReadableCtrl)};
    if (rc.get().isObject()) callMethod1(rc, "error", reason);
    if (rtIsCallableValue(cancelFn.get())) {
        RootedBlock cargs(1);
        cargs.set(0, reason.get());
        return bronze_dynamic_call(cancelFn.get().rawBits(), tf.get().rawBits(), 1, cargs.data());
    }
    return Value::fromUndefined().rawBits();
}

uint64_t tsGetReadable(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> ts{Value(thisBits)};
    if (!isTs(ts.get())) {
        return rtThrowTypeError("TransformStream.prototype.readable: incompatible receiver")
            .rawBits();
    }
    return getSlot(ts, TsSlot::Readable).rawBits();
}

uint64_t tsGetWritable(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> ts{Value(thisBits)};
    if (!isTs(ts.get())) {
        return rtThrowTypeError("TransformStream.prototype.writable: incompatible receiver")
            .rawBits();
    }
    return getSlot(ts, TsSlot::Writable).rawBits();
}

uint64_t tsCtorImpl(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> tf{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> ws{argc > 1 ? args[1] : Value::fromUndefined()};
    Rooted<Value> rs{argc > 2 ? args[2] : Value::fromUndefined()};
    return createTransformStreamInstance(tf, ws, rs).rawBits();
}

// ---- pipeTo state machine ---------------------------------------------------

namespace PipeSlot {
enum : uint32_t {
    Reader,
    Writer,
    OutProm,
    PreventClose,
    PreventAbort,
    PreventCancel,
    Finished,
    kCount,
};
}

void pipeFinish(Rooted<Value>& st, bool reject, Rooted<Value>& val) {
    if (getBool(st, PipeSlot::Finished)) return;
    setSlot(st, PipeSlot::Finished, Value::fromBool(true));
    Rooted<Value> reader{getSlot(st, PipeSlot::Reader)};
    Rooted<Value> writer{getSlot(st, PipeSlot::Writer)};
    Value ignored;
    if (reader.get().isObject()) rtTryCatch([&] { callMethod0(reader, "releaseLock"); }, ignored);
    if (writer.get().isObject()) rtTryCatch([&] { callMethod0(writer, "releaseLock"); }, ignored);
    Rooted<Value> out{getSlot(st, PipeSlot::OutProm)};
    if (reject) rtRejectPromise(out, val);
    else rtResolvePromise(out, val);
}

void pipeStep(Rooted<Value>& st);

uint64_t pipeOnWriteDone(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> st{Value(envBits)};
    pipeStep(st);
    return Value::fromUndefined().rawBits();
}

uint64_t pipeOnWriteErr(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> err{argc > 0 ? args[0] : Value::fromUndefined()};
    if (!getBool(st, PipeSlot::PreventCancel)) {
        Rooted<Value> reader{getSlot(st, PipeSlot::Reader)};
        Value ignored;
        rtTryCatch([&] {
            Value p = callMethod1(reader, "cancel", err);
            markHandled(p);
        }, ignored);
    }
    pipeFinish(st, /*reject=*/true, err);
    return Value::fromUndefined().rawBits();
}

uint64_t pipeOnCloseDone(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> st{Value(envBits)};
    Rooted<Value> u{Value::fromUndefined()};
    pipeFinish(st, /*reject=*/false, u);
    return Value::fromUndefined().rawBits();
}

uint64_t pipeOnCloseErr(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> err{argc > 0 ? args[0] : Value::fromUndefined()};
    pipeFinish(st, /*reject=*/true, err);
    return Value::fromUndefined().rawBits();
}

uint64_t pipeOnReadFul(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    if (getBool(st, PipeSlot::Finished)) return Value::fromUndefined().rawBits();
    Rooted<Value> res{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> dk{rtMakeString("done")};
    const bool done = bronze_truthy(bronze_elem_get(res.get().rawBits(), dk.get().rawBits())) != 0;
    Rooted<Value> writer{getSlot(st, PipeSlot::Writer)};
    if (done) {
        if (getBool(st, PipeSlot::PreventClose)) {
            Rooted<Value> u{Value::fromUndefined()};
            pipeFinish(st, /*reject=*/false, u);
            return Value::fromUndefined().rawBits();
        }
        Rooted<Value> cp{callMethod0(writer, "close")};
        Rooted<Value> onFul{rtMakeNativeClosure(pipeOnCloseDone, st, 1)};
        Rooted<Value> onRej{rtMakeNativeClosure(pipeOnCloseErr, st, 1)};
        Rooted<Value> noCap{Value::fromUndefined()};
        rtPerformPromiseThen(cp, onFul, onRej, noCap);
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> vk{rtMakeString("value")};
    Rooted<Value> chunk{Value(bronze_elem_get(res.get().rawBits(), vk.get().rawBits()))};
    Rooted<Value> wp{callMethod1(writer, "write", chunk)};
    Rooted<Value> onFul{rtMakeNativeClosure(pipeOnWriteDone, st, 1)};
    Rooted<Value> onRej{rtMakeNativeClosure(pipeOnWriteErr, st, 1)};
    Rooted<Value> noCap{Value::fromUndefined()};
    rtPerformPromiseThen(wp, onFul, onRej, noCap);
    return Value::fromUndefined().rawBits();
}

uint64_t pipeOnReadErr(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> err{argc > 0 ? args[0] : Value::fromUndefined()};
    if (!getBool(st, PipeSlot::PreventAbort)) {
        Rooted<Value> writer{getSlot(st, PipeSlot::Writer)};
        Value ignored;
        rtTryCatch([&] {
            Value p = callMethod1(writer, "abort", err);
            markHandled(p);
        }, ignored);
    }
    pipeFinish(st, /*reject=*/true, err);
    return Value::fromUndefined().rawBits();
}

uint64_t pipeOnReadyFul(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> st{Value(envBits)};
    if (getBool(st, PipeSlot::Finished)) return Value::fromUndefined().rawBits();
    Rooted<Value> reader{getSlot(st, PipeSlot::Reader)};
    Rooted<Value> rp{callMethod0(reader, "read")};
    Rooted<Value> onFul{rtMakeNativeClosure(pipeOnReadFul, st, 1)};
    Rooted<Value> onRej{rtMakeNativeClosure(pipeOnReadErr, st, 1)};
    Rooted<Value> noCap{Value::fromUndefined()};
    rtPerformPromiseThen(rp, onFul, onRej, noCap);
    return Value::fromUndefined().rawBits();
}

void pipeStep(Rooted<Value>& st) {
    if (getBool(st, PipeSlot::Finished)) return;
    Rooted<Value> writer{getSlot(st, PipeSlot::Writer)};
    Rooted<Value> rk{rtMakeString("ready")};
    Rooted<Value> readyP{Value(bronze_elem_get(writer.get().rawBits(), rk.get().rawBits()))};
    Rooted<Value> onFul{rtMakeNativeClosure(pipeOnReadyFul, st, 1)};
    Rooted<Value> onRej{rtMakeNativeClosure(pipeOnWriteErr, st, 1)};
    Rooted<Value> noCap{Value::fromUndefined()};
    rtPerformPromiseThen(readyP, onFul, onRej, noCap);
}

}  // namespace

Value createTransformStreamInstance(Rooted<Value>& transformerArg, Rooted<Value>& writableStrategy,
                                    Rooted<Value>& readableStrategy) {
    Rooted<Value> tf{transformerArg.get().isUndefined() ? Value(bronze_create_object())
                                                        : transformerArg.get()};
    if (!tf.get().isObject()) {
        return rtThrowTypeError("TransformStream transformer must be an object");
    }
    auto checkTypeAbsent = [&](const char* k) {
        Rooted<Value> key{rtMakeString(k)};
        Value v(bronze_elem_get(tf.get().rawBits(), key.get().rawBits()));
        if (!v.isUndefined()) rtThrowTypeError("TransformStream: unsupported stream type");
    };
    checkTypeAbsent("readableType");
    checkTypeAbsent("writableType");
    auto getOptFn = [&](const char* name) -> Value {
        Rooted<Value> k{rtMakeString(name)};
        Value v(bronze_elem_get(tf.get().rawBits(), k.get().rawBits()));
        if (!v.isUndefined() && !rtIsCallableValue(v)) {
            rtThrowTypeError("TransformStream callback must be callable");
        }
        return v;
    };
    Rooted<Value> startFn{getOptFn("start")};
    Rooted<Value> transformFn{getOptFn("transform")};
    Rooted<Value> flushFn{getOptFn("flush")};
    Rooted<Value> cancelFn{getOptFn("cancel")};

    ObjectHeader* tsObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtRootShapeForPrototype(webBuiltins().transformStreamProto),
        TsSlot::kCount);
    tsObj->header.flags = HeapKind::Plain;
    Rooted<Value> ts{Value::fromObject(tsObj)};

    ObjectHeader* tcObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(),
        rtRootShapeForPrototype(webBuiltins().transformStreamDefaultControllerProto),
        TsCtrlSlot::kCount);
    tcObj->header.flags = HeapKind::Plain;
    Rooted<Value> tc{Value::fromObject(tcObj)};

    setSlot(ts, TsSlot::Brand, Value::fromDouble(kBrandTs));
    setSlot(ts, TsSlot::Controller, tc.get());

    setSlot(tc, TsCtrlSlot::Brand, Value::fromDouble(kBrandTsCtrl));
    setSlot(tc, TsCtrlSlot::TransformStream, ts.get());
    setSlot(tc, TsCtrlSlot::Transformer, tf.get());
    setSlot(tc, TsCtrlSlot::TransformFn, transformFn.get());
    setSlot(tc, TsCtrlSlot::FlushFn, flushFn.get());
    setSlot(tc, TsCtrlSlot::CancelFn, cancelFn.get());

    // Build ReadableStream first to capture ReadableStreamDefaultController synchronously.
    Rooted<Value> rSrc{Value(bronze_create_object())};
    Rooted<Value> rStart{rtMakeNativeClosure(tsCaptureReadableCtrl, tc, 1)};
    Rooted<Value> rCancel{rtMakeNativeClosure(tsReadableCancel, tc, 1)};
    setOwnProp(rSrc, "start", rStart, /*enumerable=*/true);
    setOwnProp(rSrc, "cancel", rCancel, /*enumerable=*/true);
    RootedBlock rsArgs(2);
    rsArgs.set(0, rSrc.get());
    rsArgs.set(1, readableStrategy.get());
    Rooted<Value> readable{
        Value(bronze_construct(webBuiltins().readableStreamCtor.rawBits(), 2, rsArgs.data()))};
    setSlot(ts, TsSlot::Readable, readable.get());

    // Invoke transformer.start(controller) before wiring writable start promise.
    Rooted<Value> startRes{Value::fromUndefined()};
    if (rtIsCallableValue(startFn.get())) {
        RootedBlock sargs(1);
        sargs.set(0, tc.get());
        startRes.set(Value(bronze_dynamic_call(startFn.get().rawBits(), tf.get().rawBits(), 1,
                                               sargs.data())));
    }
    Rooted<Value> startProm{rtPromiseResolveValue(startRes)};

    Rooted<Value> wStartEnv{Value::fromObject(ArrayHeader::create(rtHeap(), 2))};
    wStartEnv.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, tc);
    wStartEnv.get().asObject<ArrayHeader>()->setElem(rtHeap(), 1, startProm);

    Rooted<Value> wSink{Value(bronze_create_object())};
    Rooted<Value> wStart{rtMakeNativeClosure(tsCaptureWritableCtrl, wStartEnv, 1)};
    Rooted<Value> wWrite{rtMakeNativeClosure(tsSinkWrite, tc, 2)};
    Rooted<Value> wClose{rtMakeNativeClosure(tsSinkClose, tc, 0)};
    Rooted<Value> wAbort{rtMakeNativeClosure(tsSinkAbort, tc, 1)};
    setOwnProp(wSink, "start", wStart, /*enumerable=*/true);
    setOwnProp(wSink, "write", wWrite, /*enumerable=*/true);
    setOwnProp(wSink, "close", wClose, /*enumerable=*/true);
    setOwnProp(wSink, "abort", wAbort, /*enumerable=*/true);
    RootedBlock wsArgs(2);
    wsArgs.set(0, wSink.get());
    wsArgs.set(1, writableStrategy.get());
    Rooted<Value> writable{
        Value(bronze_construct(webBuiltins().writableStreamCtor.rawBits(), 2, wsArgs.data()))};
    setSlot(ts, TsSlot::Writable, writable.get());
    return ts.get();
}

Value makeSingleChunkReadableStream(const uint8_t* data, size_t len) {
    Rooted<Value> chunk{makeUint8Array(data, len)};
    Rooted<Value> startFn{rtMakeNativeClosure(
        [](uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) -> uint64_t {
            Rooted<Value> bytesVal{Value(envBits)};
            RootedArgs args{argc, argv};
            if (argc > 0 && args[0].isObject()) {
                Rooted<Value> ctrl{args[0]};
                if (bytesVal.get().isObject() &&
                    bytesVal.get().asObject<TypedArrayHeader>()->byteLength() > 0) {
                    callMethod1(ctrl, "enqueue", bytesVal);
                }
                callMethod0(ctrl, "close");
            }
            return Value::fromUndefined().rawBits();
        },
        chunk, 1)};
    Rooted<Value> src{Value(bronze_create_object())};
    setOwnProp(src, "start", startFn, /*enumerable=*/true);
    RootedBlock cargs(1);
    cargs.set(0, src.get());
    return Value(bronze_construct(webBuiltins().readableStreamCtor.rawBits(), 1, cargs.data()));
}

uint64_t rsPipeTo(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> src{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isReadableStreamValue(src.get())) {
        return makeRejectedTypeError("ReadableStream.prototype.pipeTo: incompatible receiver")
            .rawBits();
    }
    Rooted<Value> dest{argc > 0 ? args[0] : Value::fromUndefined()};
    if (!isWritableStreamValue(dest.get())) {
        return makeRejectedTypeError("pipeTo destination must be a WritableStream").rawBits();
    }
    bool preventClose = false;
    bool preventAbort = false;
    bool preventCancel = false;
    if (argc > 1 && args[1].isObject()) {
        Rooted<Value> opts{args[1]};
        auto readOpt = [&](const char* k) -> bool {
            Rooted<Value> key{rtMakeString(k)};
            return bronze_truthy(bronze_elem_get(opts.get().rawBits(), key.get().rawBits())) != 0;
        };
        preventClose = readOpt("preventClose");
        preventAbort = readOpt("preventAbort");
        preventCancel = readOpt("preventCancel");
    }
    Rooted<Value> reader{Value::fromUndefined()};
    Rooted<Value> writer{Value::fromUndefined()};
    Value caught;
    if (rtTryCatch([&] {
            reader.set(callMethod0(src, "getReader"));
            writer.set(callMethod0(dest, "getWriter"));
        }, caught)) {
        Value ignored;
        if (reader.get().isObject()) rtTryCatch([&] { callMethod0(reader, "releaseLock"); }, ignored);
        Rooted<Value> err{caught};
        return makeRejected(err).rawBits();
    }
    ObjectHeader* stObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtNewRootShape(Value::fromNull()), PipeSlot::kCount);
    stObj->header.flags = HeapKind::Plain;
    Rooted<Value> st{Value::fromObject(stObj)};
    Rooted<Value> outProm{rtNewPromise()};
    setSlot(st, PipeSlot::Reader, reader.get());
    setSlot(st, PipeSlot::Writer, writer.get());
    setSlot(st, PipeSlot::OutProm, outProm.get());
    setSlot(st, PipeSlot::PreventClose, Value::fromBool(preventClose));
    setSlot(st, PipeSlot::PreventAbort, Value::fromBool(preventAbort));
    setSlot(st, PipeSlot::PreventCancel, Value::fromBool(preventCancel));
    setSlot(st, PipeSlot::Finished, Value::fromBool(false));
    pipeStep(st);
    return outProm.get().rawBits();
}

uint64_t rsPipeThrough(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> src{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isReadableStreamValue(src.get())) {
        return rtThrowTypeError("ReadableStream.prototype.pipeThrough: incompatible receiver")
            .rawBits();
    }
    if (argc < 1 || !args[0].isObject()) {
        return rtThrowTypeError("pipeThrough requires a transform object").rawBits();
    }
    Rooted<Value> transform{args[0]};
    Rooted<Value> rk{rtMakeString("readable")};
    Rooted<Value> wk{rtMakeString("writable")};
    Rooted<Value> readable{Value(bronze_elem_get(transform.get().rawBits(), rk.get().rawBits()))};
    Rooted<Value> writable{Value(bronze_elem_get(transform.get().rawBits(), wk.get().rawBits()))};
    if (!isReadableStreamValue(readable.get())) {
        return rtThrowTypeError("pipeThrough transform.readable must be a ReadableStream").rawBits();
    }
    if (!isWritableStreamValue(writable.get())) {
        return rtThrowTypeError("pipeThrough transform.writable must be a WritableStream").rawBits();
    }
    Rooted<Value> lk{rtMakeString("locked")};
    if (bronze_truthy(bronze_elem_get(src.get().rawBits(), lk.get().rawBits())) != 0) {
        return rtThrowTypeError("Cannot pipeThrough a locked ReadableStream").rawBits();
    }
    if (bronze_truthy(bronze_elem_get(writable.get().rawBits(), lk.get().rawBits())) != 0) {
        return rtThrowTypeError("Cannot pipeThrough to a locked WritableStream").rawBits();
    }
    RootedBlock pargs(2);
    pargs.set(0, writable.get());
    pargs.set(1, argc > 1 ? args[1] : Value::fromUndefined());
    Value pipeProm(rsPipeTo(0, src.get().rawBits(), 2, pargs.data()));
    markHandled(pipeProm);
    return readable.get().rawBits();
}


void initTransformBuiltins() {
    auto& w = webBuiltins();
    buildWebClass("TransformStreamDefaultController", tsCtrlCtorImpl, 0,
                  w.transformStreamDefaultControllerCtor, w.transformStreamDefaultControllerProto);
    {
        Rooted<Value> proto{w.transformStreamDefaultControllerProto};
        setProtoGetter(proto, "desiredSize", tsCtrlGetDesiredSize);
        setProtoMethod(proto, "enqueue", tsCtrlEnqueue, 1, 0);
        setProtoMethod(proto, "error", tsCtrlError, 1, 0);
        setProtoMethod(proto, "terminate", tsCtrlTerminate, 0, 0);
        w.transformStreamDefaultControllerProto = proto.get();
    }

    buildWebClass("TransformStream", webSubclassable<tsCtorImpl, &WebBuiltins::transformStreamCtor>,
                  0, w.transformStreamCtor, w.transformStreamProto);
    {
        Rooted<Value> proto{w.transformStreamProto};
        setProtoGetter(proto, "readable", tsGetReadable);
        setProtoGetter(proto, "writable", tsGetWritable);
        w.transformStreamProto = proto.get();
    }
}

}  // namespace bronze::runtime::web_detail
