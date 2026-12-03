#include "runtime/builtin_web_internal.h"

#include <cstdint>
#include <string>
#include <vector>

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
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

// ---- ReadableStreamDefaultReader / Controller constructors ------------------

uint64_t rsDefaultReaderCtorImpl(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc < 1) {
        return rtThrowTypeError("ReadableStreamDefaultReader requires a ReadableStream").rawBits();
    }
    Rooted<Value> stream{args[0]};
    return createStreamReaderForStream(stream).rawBits();
}

uint64_t rsDefaultControllerCtorImpl(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return rtThrowTypeError("Illegal constructor: ReadableStreamDefaultController").rawBits();
}

// ---- ReadableStream.prototype.tee() -----------------------------------------

namespace TeeSlot {
enum : uint32_t {
    Reader,
    Reading,
    ReadAgain,
    Canceled1,
    Canceled2,
    Reason1,
    Reason2,
    ClosedOrErrored,
    Branch1Ctrl,
    Branch2Ctrl,
    CancelProm,
    kCount,
};
}

inline Value teeGet(Rooted<Value>& st, uint32_t slot) noexcept {
    return st.get().asObject<ObjectHeader>()->internalSlot(slot);
}
inline void teeSet(Rooted<Value>& st, uint32_t slot, Value v) noexcept {
    st.get().asObject<ObjectHeader>()->setInternalSlot(slot, v);
}
inline bool teeBool(Rooted<Value>& st, uint32_t slot) noexcept {
    return bronze_truthy(teeGet(st, slot).rawBits()) != 0;
}

void teePullStep(Rooted<Value>& st);

void callCtrlMethod(Rooted<Value>& ctrl, const char* name, Value arg, bool hasArg) {
    if (!ctrl.get().isObject()) return;
    Rooted<Value> key{rtMakeString(name)};
    Rooted<Value> fn{Value(bronze_elem_get(ctrl.get().rawBits(), key.get().rawBits()))};
    if (!rtIsCallableValue(fn.get())) return;
    Value ignored;
    rtTryCatch(
        [&] {
            if (hasArg) {
                RootedBlock a(1);
                a.set(0, arg);
                bronze_dynamic_call(fn.get().rawBits(), ctrl.get().rawBits(), 1, a.data());
            } else {
                bronze_dynamic_call(fn.get().rawBits(), ctrl.get().rawBits(), 0, nullptr);
            }
        },
        ignored);
}

uint64_t teeOnReadFul(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    teeSet(st, TeeSlot::Reading, Value::fromBool(false));
    Rooted<Value> res{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> dk{rtMakeString("done")};
    const bool done = bronze_truthy(bronze_elem_get(res.get().rawBits(), dk.get().rawBits())) != 0;
    Rooted<Value> c1{teeGet(st, TeeSlot::Branch1Ctrl)};
    Rooted<Value> c2{teeGet(st, TeeSlot::Branch2Ctrl)};
    if (done) {
        teeSet(st, TeeSlot::ClosedOrErrored, Value::fromBool(true));
        if (!teeBool(st, TeeSlot::Canceled1)) callCtrlMethod(c1, "close", Value::fromUndefined(), false);
        if (!teeBool(st, TeeSlot::Canceled2)) callCtrlMethod(c2, "close", Value::fromUndefined(), false);
        Rooted<Value> cp{teeGet(st, TeeSlot::CancelProm)};
        Rooted<Value> undef{Value::fromUndefined()};
        if (rtIsPromiseObject(cp.get())) rtResolvePromise(cp, undef);
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> vk{rtMakeString("value")};
    Rooted<Value> val{Value(bronze_elem_get(res.get().rawBits(), vk.get().rawBits()))};
    teeSet(st, TeeSlot::ReadAgain, Value::fromBool(false));
    if (!teeBool(st, TeeSlot::Canceled1)) callCtrlMethod(c1, "enqueue", val.get(), true);
    if (!teeBool(st, TeeSlot::Canceled2)) callCtrlMethod(c2, "enqueue", val.get(), true);
    if (teeBool(st, TeeSlot::ReadAgain)) teePullStep(st);
    return Value::fromUndefined().rawBits();
}

uint64_t teeOnReadRej(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    teeSet(st, TeeSlot::Reading, Value::fromBool(false));
    teeSet(st, TeeSlot::ClosedOrErrored, Value::fromBool(true));
    Rooted<Value> err{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> c1{teeGet(st, TeeSlot::Branch1Ctrl)};
    Rooted<Value> c2{teeGet(st, TeeSlot::Branch2Ctrl)};
    if (!teeBool(st, TeeSlot::Canceled1)) callCtrlMethod(c1, "error", err.get(), true);
    if (!teeBool(st, TeeSlot::Canceled2)) callCtrlMethod(c2, "error", err.get(), true);
    return Value::fromUndefined().rawBits();
}

void teePullStep(Rooted<Value>& st) {
    if (teeBool(st, TeeSlot::ClosedOrErrored)) return;
    if (teeBool(st, TeeSlot::Reading)) {
        teeSet(st, TeeSlot::ReadAgain, Value::fromBool(true));
        return;
    }
    teeSet(st, TeeSlot::Reading, Value::fromBool(true));
    Rooted<Value> reader{teeGet(st, TeeSlot::Reader)};
    Rooted<Value> rk{rtMakeString("read")};
    Rooted<Value> rfn{Value(bronze_elem_get(reader.get().rawBits(), rk.get().rawBits()))};
    Rooted<Value> rp{
        Value(bronze_dynamic_call(rfn.get().rawBits(), reader.get().rawBits(), 0, nullptr))};
    Rooted<Value> onFul{rtMakeNativeClosure(teeOnReadFul, st, 1)};
    Rooted<Value> onRej{rtMakeNativeClosure(teeOnReadRej, st, 1)};
    Rooted<Value> noCap{Value::fromUndefined()};
    rtPerformPromiseThen(rp, onFul, onRej, noCap);
}

uint64_t teeStart1(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    if (argc > 0) teeSet(st, TeeSlot::Branch1Ctrl, args[0]);
    return Value::fromUndefined().rawBits();
}

uint64_t teeStart2(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    if (argc > 0) teeSet(st, TeeSlot::Branch2Ctrl, args[0]);
    return Value::fromUndefined().rawBits();
}

uint64_t teePullCb(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> st{Value(envBits)};
    teePullStep(st);
    return Value::fromUndefined().rawBits();
}

uint64_t teeHandleCancel(Rooted<Value>& st, bool first, Value reason) {
    if (first) {
        teeSet(st, TeeSlot::Canceled1, Value::fromBool(true));
        teeSet(st, TeeSlot::Reason1, reason);
    } else {
        teeSet(st, TeeSlot::Canceled2, Value::fromBool(true));
        teeSet(st, TeeSlot::Reason2, reason);
    }
    Rooted<Value> cancelProm{teeGet(st, TeeSlot::CancelProm)};
    if (teeBool(st, TeeSlot::Canceled1) && teeBool(st, TeeSlot::Canceled2)) {
        Rooted<Value> reasons{Value::fromObject(ArrayHeader::create(rtHeap(), 2))};
        Rooted<Value> r1{teeGet(st, TeeSlot::Reason1)};
        Rooted<Value> r2{teeGet(st, TeeSlot::Reason2)};
        reasons.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, r1);
        reasons.get().asObject<ArrayHeader>()->setElem(rtHeap(), 1, r2);
        Rooted<Value> reader{teeGet(st, TeeSlot::Reader)};
        Rooted<Value> ck{rtMakeString("cancel")};
        Rooted<Value> cfn{Value(bronze_elem_get(reader.get().rawBits(), ck.get().rawBits()))};
        RootedBlock cargs(1);
        cargs.set(0, reasons.get());
        Rooted<Value> cp{Value(bronze_dynamic_call(cfn.get().rawBits(), reader.get().rawBits(), 1,
                                                   cargs.data()))};
        rtResolvePromise(cancelProm, cp);
    }
    return cancelProm.get().rawBits();
}

uint64_t teeCancel1(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    return teeHandleCancel(st, true, argc > 0 ? args[0] : Value::fromUndefined());
}

uint64_t teeCancel2(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    return teeHandleCancel(st, false, argc > 0 ? args[0] : Value::fromUndefined());
}

uint64_t rsTee(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> stream{Value(thisBits)};
    if (!isReadableStreamValue(stream.get())) {
        return rtThrowTypeError("ReadableStream.prototype.tee called on incompatible receiver")
            .rawBits();
    }
    Rooted<Value> reader{createStreamReaderForStream(stream)};
    ObjectHeader* stObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtNewRootShape(Value::fromNull()), TeeSlot::kCount);
    stObj->header.flags = HeapKind::Plain;
    Rooted<Value> st{Value::fromObject(stObj)};
    Rooted<Value> cancelProm{rtNewPromise()};
    teeSet(st, TeeSlot::Reader, reader.get());
    teeSet(st, TeeSlot::Reading, Value::fromBool(false));
    teeSet(st, TeeSlot::ReadAgain, Value::fromBool(false));
    teeSet(st, TeeSlot::Canceled1, Value::fromBool(false));
    teeSet(st, TeeSlot::Canceled2, Value::fromBool(false));
    teeSet(st, TeeSlot::Reason1, Value::fromUndefined());
    teeSet(st, TeeSlot::Reason2, Value::fromUndefined());
    teeSet(st, TeeSlot::ClosedOrErrored, Value::fromBool(false));
    teeSet(st, TeeSlot::Branch1Ctrl, Value::fromUndefined());
    teeSet(st, TeeSlot::Branch2Ctrl, Value::fromUndefined());
    teeSet(st, TeeSlot::CancelProm, cancelProm.get());

    auto makeBranch = [&](bronze_fn_code startFn, bronze_fn_code cancelFn) -> Value {
        Rooted<Value> src{Value(bronze_create_object())};
        Rooted<Value> sf{rtMakeNativeClosure(startFn, st, 1)};
        Rooted<Value> pf{rtMakeNativeClosure(teePullCb, st, 1)};
        Rooted<Value> cf{rtMakeNativeClosure(cancelFn, st, 1)};
        setOwnProp(src, "start", sf, /*enumerable=*/true);
        setOwnProp(src, "pull", pf, /*enumerable=*/true);
        setOwnProp(src, "cancel", cf, /*enumerable=*/true);
        RootedBlock cargs(1);
        cargs.set(0, src.get());
        return Value(bronze_construct(webBuiltins().readableStreamCtor.rawBits(), 1, cargs.data()));
    };

    Rooted<Value> b1{makeBranch(teeStart1, teeCancel1)};
    Rooted<Value> b2{makeBranch(teeStart2, teeCancel2)};
    Rooted<Value> pair{Value::fromObject(ArrayHeader::create(rtHeap(), 2))};
    pair.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, b1);
    pair.get().asObject<ArrayHeader>()->setElem(rtHeap(), 1, b2);
    return pair.get().rawBits();
}

// ---- ReadableStream.from(iterable) ------------------------------------------

uint64_t rsFromStepFul(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> ctrl{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> res{argc > 0 ? args[0] : Value::fromUndefined()};
    if (!res.get().isObject()) {
        return rtThrowTypeError("ReadableStream.from: iterator result is not an object").rawBits();
    }
    Rooted<Value> dk{rtMakeString("done")};
    if (bronze_truthy(bronze_elem_get(res.get().rawBits(), dk.get().rawBits())) != 0) {
        callCtrlMethod(ctrl, "close", Value::fromUndefined(), false);
    } else {
        Rooted<Value> vk{rtMakeString("value")};
        Value val(bronze_elem_get(res.get().rawBits(), vk.get().rawBits()));
        callCtrlMethod(ctrl, "enqueue", val, true);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t rsFromPull(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> iter{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> ctrl{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> nk{rtMakeString("next")};
    Rooted<Value> nfn{Value(bronze_elem_get(iter.get().rawBits(), nk.get().rawBits()))};
    if (!rtIsCallableValue(nfn.get())) {
        return rtThrowTypeError("ReadableStream.from: iterator has no next method").rawBits();
    }
    Rooted<Value> nextRes{
        Value(bronze_dynamic_call(nfn.get().rawBits(), iter.get().rawBits(), 0, nullptr))};
    Rooted<Value> nextProm{rtPromiseResolveValue(nextRes)};
    Rooted<Value> onFul{rtMakeNativeClosure(rsFromStepFul, ctrl, 1)};
    Rooted<Value> cap{rtNewPromiseCapabilityForIntrinsic()};
    Rooted<Value> undef{Value::fromUndefined()};
    rtPerformPromiseThen(nextProm, onFul, undef, cap);
    return rtCapabilityPromise(cap.get()).rawBits();
}

uint64_t rsFromCancel(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> iter{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> rk{rtMakeString("return")};
    Rooted<Value> rfn{Value(bronze_elem_get(iter.get().rawBits(), rk.get().rawBits()))};
    if (!rtIsCallableValue(rfn.get())) {
        Rooted<Value> u{Value::fromUndefined()};
        return rtPromiseResolveValue(u).rawBits();
    }
    RootedBlock cargs(1);
    cargs.set(0, argc > 0 ? args[0] : Value::fromUndefined());
    Rooted<Value> res{
        Value(bronze_dynamic_call(rfn.get().rawBits(), iter.get().rawBits(), 1, cargs.data()))};
    return rtPromiseResolveValue(res).rawBits();
}

uint64_t rsStaticFrom(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc < 1 || args[0].isNull() || args[0].isUndefined()) {
        return rtThrowTypeError("ReadableStream.from requires an iterable").rawBits();
    }
    Rooted<Value> input{args[0]};
    Rooted<Value> asyncSym{Value::fromSymbol(rtSymbolAsyncIterator())};
    Rooted<Value> method{Value(bronze_elem_get(input.get().rawBits(), asyncSym.get().rawBits()))};
    if (method.get().isUndefined() || method.get().isNull()) {
        Rooted<Value> syncSym{Value::fromSymbol(rtSymbolIterator())};
        method.set(Value(bronze_elem_get(input.get().rawBits(), syncSym.get().rawBits())));
    }
    if (!rtIsCallableValue(method.get())) {
        return rtThrowTypeError("ReadableStream.from: argument is not iterable").rawBits();
    }
    Rooted<Value> iter{
        Value(bronze_dynamic_call(method.get().rawBits(), input.get().rawBits(), 0, nullptr))};
    if (!iter.get().isObject()) {
        return rtThrowTypeError("ReadableStream.from: iterator must be an object").rawBits();
    }
    Rooted<Value> src{Value(bronze_create_object())};
    Rooted<Value> pf{rtMakeNativeClosure(rsFromPull, iter, 1)};
    Rooted<Value> cf{rtMakeNativeClosure(rsFromCancel, iter, 1)};
    setOwnProp(src, "pull", pf, /*enumerable=*/true);
    setOwnProp(src, "cancel", cf, /*enumerable=*/true);
    RootedBlock cargs(1);
    cargs.set(0, src.get());
    return bronze_construct(webBuiltins().readableStreamCtor.rawBits(), 1, cargs.data());
}

// ---- TextEncoderStream ------------------------------------------------------

uint64_t tesTransform(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> chunk{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> ctrl{argc > 1 ? args[1] : Value::fromUndefined()};
    Rooted<Value> str{rtValueToString(chunk.get())};
    const std::vector<uint16_t> units = rtStringUnits(str.get().asString<StringHeader>());
    int32_t pending = static_cast<int32_t>(
        st.get().asObject<ObjectHeader>()->internalSlot(0).asNumber());
    std::vector<uint8_t> out;
    out.reserve(units.size() * 2);
    size_t i = 0;
    if (pending >= 0 && !units.empty()) {
        if (units[0] >= 0xDC00u && units[0] <= 0xDFFFu) {
            const uint32_t cp =
                0x10000u + ((static_cast<uint32_t>(pending - 0xD800) << 10) | (units[0] - 0xDC00u));
            encodeCodePointUtf8(cp, out);
            i = 1;
        } else {
            encodeCodePointUtf8(0xFFFDu, out);
        }
        pending = -1;
    }
    for (; i < units.size(); ++i) {
        const uint16_t u = units[i];
        if (u >= 0xD800u && u <= 0xDBFFu) {
            if (i + 1 < units.size()) {
                if (units[i + 1] >= 0xDC00u && units[i + 1] <= 0xDFFFu) {
                    const uint32_t cp = 0x10000u + ((static_cast<uint32_t>(u - 0xD800u) << 10) |
                                                    (units[i + 1] - 0xDC00u));
                    encodeCodePointUtf8(cp, out);
                    ++i;
                } else {
                    encodeCodePointUtf8(0xFFFDu, out);
                }
            } else {
                pending = static_cast<int32_t>(u);
            }
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            encodeCodePointUtf8(0xFFFDu, out);
        } else {
            encodeCodePointUtf8(u, out);
        }
    }
    st.get().asObject<ObjectHeader>()->setInternalSlot(0, Value::fromDouble(static_cast<double>(pending)));
    if (!out.empty()) {
        Rooted<Value> bytesVal{makeUint8Array(out.data(), out.size())};
        callCtrlMethod(ctrl, "enqueue", bytesVal.get(), true);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t tesFlush(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> ctrl{argc > 0 ? args[0] : Value::fromUndefined()};
    const int32_t pending = static_cast<int32_t>(
        st.get().asObject<ObjectHeader>()->internalSlot(0).asNumber());
    if (pending >= 0) {
        st.get().asObject<ObjectHeader>()->setInternalSlot(0, Value::fromDouble(-1.0));
        static constexpr uint8_t kRep[3] = {0xEFu, 0xBFu, 0xBDu};
        Rooted<Value> bytesVal{makeUint8Array(kRep, 3)};
        callCtrlMethod(ctrl, "enqueue", bytesVal.get(), true);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t textEncoderStreamCtorImpl(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    ObjectHeader* stObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtNewRootShape(Value::fromNull()), 1);
    stObj->header.flags = HeapKind::Plain;
    stObj->setInternalSlot(0, Value::fromDouble(-1.0));
    Rooted<Value> st{Value::fromObject(stObj)};

    Rooted<Value> xform{Value(bronze_create_object())};
    Rooted<Value> tf{rtMakeNativeClosure(tesTransform, st, 2)};
    Rooted<Value> ff{rtMakeNativeClosure(tesFlush, st, 1)};
    setOwnProp(xform, "transform", tf, /*enumerable=*/true);
    setOwnProp(xform, "flush", ff, /*enumerable=*/true);
    Rooted<Value> undef{Value::fromUndefined()};
    Rooted<Value> ts{createTransformStreamInstance(xform, undef, undef)};
    Rooted<Value> rk{rtMakeString("readable")};
    Rooted<Value> wk{rtMakeString("writable")};
    Rooted<Value> readable{Value(bronze_elem_get(ts.get().rawBits(), rk.get().rawBits()))};
    Rooted<Value> writable{Value(bronze_elem_get(ts.get().rawBits(), wk.get().rawBits()))};

    Shape* shape = subclassShapeOr(thisBits, webBuiltins().textEncoderStreamCtor);
    ObjectHeader* inst = ObjectHeader::create(rtHeap(), rtArena(), shape);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    Rooted<Value> enc{rtMakeString("utf-8")};
    setOwnProp(self, "encoding", enc, /*enumerable=*/true);
    setOwnProp(self, "readable", readable, /*enumerable=*/true);
    setOwnProp(self, "writable", writable, /*enumerable=*/true);
    return self.get().rawBits();
}

// ---- TextDecoderStream ------------------------------------------------------

namespace TdsSlot {
enum : uint32_t { PendingBytes, Fatal, IgnoreBom, BomSeen, kCount };
}

size_t utf8CompletePrefixLen(const uint8_t* p, size_t n, bool& hasInvalid) {
    hasInvalid = false;
    size_t i = 0;
    while (i < n) {
        const uint8_t c = p[i];
        if (c < 0x80u) {
            ++i;
        } else if (c >= 0xC2u && c <= 0xDFu) {
            if (i + 1 >= n) return i;
            if ((p[i + 1] & 0xC0u) != 0x80u) {
                hasInvalid = true;
                ++i;
            } else {
                i += 2;
            }
        } else if (c >= 0xE0u && c <= 0xEFu) {
            if (i + 1 >= n) return i;
            if ((p[i + 1] & 0xC0u) != 0x80u || (c == 0xE0u && p[i + 1] < 0xA0u) ||
                (c == 0xEDu && p[i + 1] >= 0xA0u)) {
                hasInvalid = true;
                ++i;
                continue;
            }
            if (i + 2 >= n) return i;
            if ((p[i + 2] & 0xC0u) != 0x80u) {
                hasInvalid = true;
                ++i;
            } else {
                i += 3;
            }
        } else if (c >= 0xF0u && c <= 0xF4u) {
            if (i + 1 >= n) return i;
            if ((p[i + 1] & 0xC0u) != 0x80u || (c == 0xF0u && p[i + 1] < 0x90u) ||
                (c == 0xF4u && p[i + 1] >= 0x90u)) {
                hasInvalid = true;
                ++i;
                continue;
            }
            if (i + 2 >= n) return i;
            if ((p[i + 2] & 0xC0u) != 0x80u) {
                hasInvalid = true;
                ++i;
                continue;
            }
            if (i + 3 >= n) return i;
            if ((p[i + 3] & 0xC0u) != 0x80u) {
                hasInvalid = true;
                ++i;
            } else {
                i += 4;
            }
        } else {
            hasInvalid = true;
            ++i;
        }
    }
    return n;
}

uint64_t tdsTransform(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> chunk{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> ctrl{argc > 1 ? args[1] : Value::fromUndefined()};
    std::vector<uint8_t> buf;
    appendBufferSource(st.get().asObject<ObjectHeader>()->internalSlot(TdsSlot::PendingBytes), buf);
    if (!appendBufferSource(chunk.get(), buf)) {
        return rtThrowTypeError("TextDecoderStream chunk must be a BufferSource").rawBits();
    }
    const bool fatal =
        bronze_truthy(st.get().asObject<ObjectHeader>()->internalSlot(TdsSlot::Fatal).rawBits()) != 0;
    const bool ignoreBom =
        bronze_truthy(st.get().asObject<ObjectHeader>()->internalSlot(TdsSlot::IgnoreBom).rawBits()) != 0;
    const bool bomSeen =
        bronze_truthy(st.get().asObject<ObjectHeader>()->internalSlot(TdsSlot::BomSeen).rawBits()) != 0;

    bool hasInvalid = false;
    const size_t completeLen = utf8CompletePrefixLen(buf.data(), buf.size(), hasInvalid);
    if (fatal && hasInvalid) {
        return rtThrowTypeError("The encoded data was not valid for encoding utf-8").rawBits();
    }
    const size_t remLen = buf.size() - completeLen;
    Rooted<Value> nextPending{makeUint8Array(buf.data() + completeLen, remLen)};
    st.get().asObject<ObjectHeader>()->setInternalSlot(TdsSlot::PendingBytes, nextPending.get());
    if (completeLen > 0) {
        const bool skipBom = !ignoreBom && !bomSeen;
        st.get().asObject<ObjectHeader>()->setInternalSlot(TdsSlot::BomSeen, Value::fromBool(true));
        Rooted<Value> decoded{decodeUtf8ToString(buf.data(), completeLen, fatal, !skipBom)};
        if (decoded.get().asString<StringHeader>()->length > 0) {
            callCtrlMethod(ctrl, "enqueue", decoded.get(), true);
        }
    }
    return Value::fromUndefined().rawBits();
}

uint64_t tdsFlush(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> ctrl{argc > 0 ? args[0] : Value::fromUndefined()};
    std::vector<uint8_t> rem;
    appendBufferSource(st.get().asObject<ObjectHeader>()->internalSlot(TdsSlot::PendingBytes), rem);
    Rooted<Value> empty{makeUint8Array(nullptr, 0)};
    st.get().asObject<ObjectHeader>()->setInternalSlot(TdsSlot::PendingBytes, empty.get());
    if (!rem.empty()) {
        const bool fatal =
            bronze_truthy(st.get().asObject<ObjectHeader>()->internalSlot(TdsSlot::Fatal).rawBits()) != 0;
        const bool ignoreBom =
            bronze_truthy(st.get().asObject<ObjectHeader>()->internalSlot(TdsSlot::IgnoreBom).rawBits()) != 0;
        const bool bomSeen =
            bronze_truthy(st.get().asObject<ObjectHeader>()->internalSlot(TdsSlot::BomSeen).rawBits()) != 0;
        Rooted<Value> decoded{decodeUtf8ToString(rem.data(), rem.size(), fatal, ignoreBom || bomSeen)};
        if (decoded.get().asString<StringHeader>()->length > 0) {
            callCtrlMethod(ctrl, "enqueue", decoded.get(), true);
        }
    }
    return Value::fromUndefined().rawBits();
}

uint64_t textDecoderStreamCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc,
                                   const uint64_t* argv) {
    RootedArgs args{argc, argv};
    std::string label = "utf-8";
    if (argc > 0 && !args[0].isUndefined()) {
        Rooted<Value> ls{rtValueToString(args[0])};
        label = rtUtf8Chars(ls.get().asString<StringHeader>());
        for (char& c : label) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        }
        if (label != "utf-8" && label != "utf8" && label != "unicode-1-1-utf-8") {
            return rtThrowRangeError("TextDecoderStream: unsupported encoding label").rawBits();
        }
    }
    bool fatal = false;
    bool ignoreBom = false;
    if (argc > 1 && args[1].isObject()) {
        Rooted<Value> opts{args[1]};
        Rooted<Value> fk{rtMakeString("fatal")};
        Rooted<Value> ik{rtMakeString("ignoreBOM")};
        fatal = bronze_truthy(bronze_elem_get(opts.get().rawBits(), fk.get().rawBits())) != 0;
        ignoreBom = bronze_truthy(bronze_elem_get(opts.get().rawBits(), ik.get().rawBits())) != 0;
    }

    ObjectHeader* stObj = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtNewRootShape(Value::fromNull()), TdsSlot::kCount);
    stObj->header.flags = HeapKind::Plain;
    Rooted<Value> st{Value::fromObject(stObj)};
    Rooted<Value> empty{makeUint8Array(nullptr, 0)};
    st.get().asObject<ObjectHeader>()->setInternalSlot(TdsSlot::PendingBytes, empty.get());
    st.get().asObject<ObjectHeader>()->setInternalSlot(TdsSlot::Fatal, Value::fromBool(fatal));
    st.get().asObject<ObjectHeader>()->setInternalSlot(TdsSlot::IgnoreBom, Value::fromBool(ignoreBom));
    st.get().asObject<ObjectHeader>()->setInternalSlot(TdsSlot::BomSeen, Value::fromBool(false));

    Rooted<Value> xform{Value(bronze_create_object())};
    Rooted<Value> tf{rtMakeNativeClosure(tdsTransform, st, 2)};
    Rooted<Value> ff{rtMakeNativeClosure(tdsFlush, st, 1)};
    setOwnProp(xform, "transform", tf, /*enumerable=*/true);
    setOwnProp(xform, "flush", ff, /*enumerable=*/true);
    Rooted<Value> undef{Value::fromUndefined()};
    Rooted<Value> ts{createTransformStreamInstance(xform, undef, undef)};
    Rooted<Value> rk{rtMakeString("readable")};
    Rooted<Value> wk{rtMakeString("writable")};
    Rooted<Value> readable{Value(bronze_elem_get(ts.get().rawBits(), rk.get().rawBits()))};
    Rooted<Value> writable{Value(bronze_elem_get(ts.get().rawBits(), wk.get().rawBits()))};

    Shape* shape = subclassShapeOr(thisBits, webBuiltins().textDecoderStreamCtor);
    ObjectHeader* inst = ObjectHeader::create(rtHeap(), rtArena(), shape);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    Rooted<Value> enc{rtMakeString("utf-8")};
    Rooted<Value> fv{Value::fromBool(fatal)};
    Rooted<Value> iv{Value::fromBool(ignoreBom)};
    setOwnProp(self, "encoding", enc, /*enumerable=*/true);
    setOwnProp(self, "fatal", fv, /*enumerable=*/true);
    setOwnProp(self, "ignoreBOM", iv, /*enumerable=*/true);
    setOwnProp(self, "readable", readable, /*enumerable=*/true);
    setOwnProp(self, "writable", writable, /*enumerable=*/true);
    return self.get().rawBits();
}

}  // namespace

void initStreamsExtBuiltins() {
    auto& w = webBuiltins();
    {
        Rooted<Value> readerCtor{
            rtNativeFunction(rsDefaultReaderCtorImpl, 1, "ReadableStreamDefaultReader", 1)};
        Rooted<Value> readerProto{w.readableStreamDefaultReaderProto};
        setOwnProp(readerProto, "constructor", readerCtor, /*enumerable=*/false);
        readerCtor.get().asObject<FunctionHeader>()->prototype = readerProto.get();
        readerCtor.get().asObject<FunctionHeader>()->instance_shape =
            rtNewRootShape(readerProto.get());
        w.readableStreamDefaultReaderCtor = readerCtor.get();
        w.readableStreamDefaultReaderProto = readerProto.get();
    }
    {
        Rooted<Value> ctrlCtor{
            rtNativeFunction(rsDefaultControllerCtorImpl, 0, "ReadableStreamDefaultController", 0)};
        Rooted<Value> ctrlProto{w.readableStreamDefaultControllerProto};
        setOwnProp(ctrlProto, "constructor", ctrlCtor, /*enumerable=*/false);
        ctrlCtor.get().asObject<FunctionHeader>()->prototype = ctrlProto.get();
        ctrlCtor.get().asObject<FunctionHeader>()->instance_shape = rtNewRootShape(ctrlProto.get());
        w.readableStreamDefaultControllerCtor = ctrlCtor.get();
        w.readableStreamDefaultControllerProto = ctrlProto.get();
    }
    {
        Rooted<Value> proto{w.readableStreamProto};
        setProtoMethod(proto, "tee", rsTee, 0, 0);
        w.readableStreamProto = proto.get();
        Rooted<Value> ctor{w.readableStreamCtor};
        setCtorStaticMethod(ctor, "from", rsStaticFrom, 1, 1);
        w.readableStreamCtor = ctor.get();
    }

    buildWebClass("TextEncoderStream", textEncoderStreamCtorImpl, 0, w.textEncoderStreamCtor,
                  w.textEncoderStreamProto);
    buildWebClass("TextDecoderStream", textDecoderStreamCtorImpl, 0, w.textDecoderStreamCtor,
                  w.textDecoderStreamProto);
}

}  // namespace bronze::runtime::web_detail
