#include "runtime/builtin_web_internal.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/iterator.h"
#include "runtime/key_list.h"
#include "runtime/map.h"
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
#include "runtime/typed_array.h"
#include "runtime/value.h"
#include "runtime/wasm_hooks.h"

namespace bronze::runtime::web_detail {

namespace {

constexpr double kBrandAbortController = 9007199254740906.0;

// Slots 0..1 MUST match TargetSlot in builtin_web_events.cpp identically.
namespace SignalSlot {
enum : uint32_t {
    Brand = 0,
    Listeners = 1,
    Aborted = 2,
    Reason = 3,
    Dependents = 4,  // the AbortSignal.any() signals that follow this one
    Sources = 5,     // of an any() signal, the signals it follows; else undefined
    kCount = 6
};
}

namespace ControllerSlot {
enum : uint32_t { Brand, Signal, kCount };
}

bool hasSlotBrand(Value v, uint32_t expectedSlots, double brand) noexcept {
    if (!v.isObject()) return false;
    const auto* hdr = v.asObject<HeapObjectHeader>();
    if (hdr->flags != HeapKind::Plain) return false;
    const auto* obj = reinterpret_cast<const ObjectHeader*>(hdr);
    return obj->internalSlotCount() == expectedSlots &&
           obj->internalSlot(0).rawBits() == Value::fromDouble(brand).rawBits();
}

bool isAbortSignal(Value v) noexcept {
    return hasSlotBrand(v, SignalSlot::kCount, kBrandAbortSignal);
}

bool isAbortSignal(Rooted<Value>& v) noexcept { return isAbortSignal(v.get()); }

bool isAbortController(Rooted<Value>& v) noexcept {
    return hasSlotBrand(v.get(), ControllerSlot::kCount, kBrandAbortController);
}

inline Value getSlotVal(Rooted<Value>& obj, uint32_t slot) noexcept {
    return obj.get().asObject<ObjectHeader>()->internalSlot(slot);
}

inline void setSlotVal(Rooted<Value>& obj, uint32_t slot, Value v) noexcept {
    obj.get().asObject<ObjectHeader>()->setInternalSlot(slot, v);
}

Value createAbortSignal() {
    ObjectHeader* inst = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(),
        webBuiltins().abortSignalCtor.asObject<FunctionHeader>()->instance_shape,
        SignalSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> sig{Value::fromObject(inst)};
    Rooted<Value> nVal{Value::fromNull()};
    Rooted<Value> deps{Value::fromObject(ArrayHeader::create(rtHeap(), 2))};
    initEventTargetSlots(sig, kBrandAbortSignal);
    setSlotVal(sig, SignalSlot::Aborted, Value::fromBool(false));
    setSlotVal(sig, SignalSlot::Reason, Value::fromUndefined());
    setSlotVal(sig, SignalSlot::Dependents, deps.get());
    setSlotVal(sig, SignalSlot::Sources, Value::fromUndefined());
    setOwnProp(sig, "onabort", nVal, /*enumerable=*/true);
    return sig.get();
}

bool isAborted(Rooted<Value>& sig) noexcept {
    return bronze_truthy(getSlotVal(sig, SignalSlot::Aborted).rawBits()) != 0;
}

// Marks the signal aborted, with an AbortError when no reason was given; fires
// nothing.
void markAborted(Rooted<Value>& sig, Rooted<Value>& reason) {
    if (reason.get().isUndefined()) {
        reason.set(makeDomException("This operation was aborted", "AbortError"));
    }
    setSlotVal(sig, SignalSlot::Aborted, Value::fromBool(true));
    setSlotVal(sig, SignalSlot::Reason, reason.get());
}

void fireAbort(Rooted<Value>& sig) {
    Rooted<Value> noProto{Value::fromUndefined()};
    Rooted<Value> type{rtMakeString("abort")};
    Rooted<Value> ev{createEventInstance(noProto, type, kEventTrusted)};
    Rooted<Value> onabortKey{rtMakeString("onabort")};
    Rooted<Value> onabortFn{Value(bronze_elem_get(sig.get().rawBits(), onabortKey.get().rawBits()))};
    dispatchEventOnTarget(sig, ev, onabortFn.get());
}

// DOM "signal abort": the signal and every signal that follows it are marked
// before any event fires, so each listener sees all of them aborted with this
// reason, and an abort from within one finds nothing left to do.
void triggerAbort(Rooted<Value>& sig, Rooted<Value>& reasonIn) {
    if (!isAbortSignal(sig) || isAborted(sig)) return;
    Rooted<Value> reason{reasonIn.get()};
    markAborted(sig, reason);

    Rooted<Value> deps{getSlotVal(sig, SignalSlot::Dependents)};
    Rooted<Value> emptyDeps{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    setSlotVal(sig, SignalSlot::Dependents, emptyDeps.get());
    Rooted<Value> toFire{Value::fromObject(ArrayHeader::create(rtHeap(), 0))};
    const uint32_t len = deps.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i < len; ++i) {
        Rooted<Value> dep{deps.get().asObject<ArrayHeader>()->getElem(i)};
        if (!isAbortSignal(dep) || isAborted(dep)) continue;
        markAborted(dep, reason);
        const uint32_t n = toFire.get().asObject<ArrayHeader>()->length;
        toFire.get().asObject<ArrayHeader>()->setElem(rtHeap(), n, dep);
    }

    fireAbort(sig);
    const uint32_t count = toFire.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i < count; ++i) {
        Rooted<Value> dep{toFire.get().asObject<ArrayHeader>()->getElem(i)};
        fireAbort(dep);
    }
}

uint64_t abortSignalCtorImpl(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return webIllegalConstructor("AbortSignal");
}

uint64_t abortSignalGetAborted(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!isAbortSignal(self)) {
        return rtThrowTypeError("AbortSignal.prototype.aborted called on incompatible receiver")
            .rawBits();
    }
    return getSlotVal(self, SignalSlot::Aborted).rawBits();
}

uint64_t abortSignalGetReason(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!isAbortSignal(self)) {
        return rtThrowTypeError("AbortSignal.prototype.reason called on incompatible receiver")
            .rawBits();
    }
    return getSlotVal(self, SignalSlot::Reason).rawBits();
}

uint64_t abortSignalThrowIfAborted(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!isAbortSignal(self)) {
        return rtThrowTypeError(
                   "AbortSignal.prototype.throwIfAborted called on incompatible receiver")
            .rawBits();
    }
    if (bronze_truthy(getSlotVal(self, SignalSlot::Aborted).rawBits()) != 0) {
        rtThrow(getSlotVal(self, SignalSlot::Reason));
    }
    return Value::fromUndefined().rawBits();
}

uint64_t abortSignalStaticAbort(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> sig{createAbortSignal()};
    Rooted<Value> reason{args[0]};
    markAborted(sig, reason);
    return sig.get().rawBits();
}

// Makes `result` follow `source`, once.
void followSignal(Rooted<Value>& result, Rooted<Value>& source) {
    Rooted<Value> sources{getSlotVal(result, SignalSlot::Sources)};
    auto* arr = sources.get().asObject<ArrayHeader>();
    for (uint32_t i = 0; i < arr->length; ++i) {
        if (arr->getElem(i).rawBits() == source.get().rawBits()) return;
    }
    arr->setElem(rtHeap(), arr->length, source);
    Rooted<Value> deps{getSlotVal(source, SignalSlot::Dependents)};
    const uint32_t n = deps.get().asObject<ArrayHeader>()->length;
    deps.get().asObject<ArrayHeader>()->setElem(rtHeap(), n, result);
}

uint64_t abortSignalStaticAny(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc == 0) {
        return rtThrowTypeError("AbortSignal.any requires 1 argument").rawBits();
    }
    Rooted<Value> iterable{args[0]};
    Rooted<Value> inputs{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    Rooted<Value> rec{rtOpenIterator(iterable.get())};
    rtCloseIteratorOnThrow(rec, [&] {
        while (bronze_iter_step(rec.get().rawBits())) {
            Rooted<Value> item{Value(bronze_iter_value(rec.get().rawBits()))};
            if (!isAbortSignal(item)) {
                rtThrowTypeError("AbortSignal.any: element is not an AbortSignal");
            }
            const uint32_t idx = inputs.get().asObject<ArrayHeader>()->length;
            inputs.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, item);
        }
    });

    Rooted<Value> result{createAbortSignal()};
    const uint32_t count = inputs.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i < count; ++i) {
        Rooted<Value> src{inputs.get().asObject<ArrayHeader>()->getElem(i)};
        if (isAborted(src)) {
            Rooted<Value> reason{getSlotVal(src, SignalSlot::Reason)};
            markAborted(result, reason);
            return result.get().rawBits();
        }
    }
    // Followed signals are always plain ones: an any() signal among the inputs
    // stands for the signals it follows itself.
    Rooted<Value> followed{Value::fromObject(ArrayHeader::create(rtHeap(), 2))};
    setSlotVal(result, SignalSlot::Sources, followed.get());
    for (uint32_t i = 0; i < count; ++i) {
        Rooted<Value> src{inputs.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> via{getSlotVal(src, SignalSlot::Sources)};
        if (!via.get().isObject()) {
            followSignal(result, src);
            continue;
        }
        const uint32_t n = via.get().asObject<ArrayHeader>()->length;
        for (uint32_t k = 0; k < n; ++k) {
            Rooted<Value> plain{via.get().asObject<ArrayHeader>()->getElem(k)};
            followSignal(result, plain);
        }
    }
    return result.get().rawBits();
}

uint64_t abortControllerCtorImpl(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    Shape* instShape = subclassShapeOr(thisBits, webBuiltins().abortControllerCtor);
    ObjectHeader* inst = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), instShape, ControllerSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    self.set(Value::fromObject(inst));
    Rooted<Value> sig{createAbortSignal()};
    setSlotVal(self, ControllerSlot::Brand, Value::fromDouble(kBrandAbortController));
    setSlotVal(self, ControllerSlot::Signal, sig.get());
    return self.get().rawBits();
}

uint64_t abortControllerGetSignal(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!isAbortController(self)) {
        return rtThrowTypeError("AbortController.prototype.signal called on incompatible receiver")
            .rawBits();
    }
    const Value sig = getSlotVal(self, ControllerSlot::Signal);
    if (!isAbortSignal(sig)) {
        return rtThrowTypeError("AbortController.prototype.signal called on incompatible receiver")
            .rawBits();
    }
    return sig.rawBits();
}

uint64_t abortControllerAbort(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    RootedArgs args{argc, argv};
    if (!isAbortController(self)) {
        return rtThrowTypeError("AbortController.prototype.abort called on incompatible receiver")
            .rawBits();
    }
    Rooted<Value> sig{getSlotVal(self, ControllerSlot::Signal)};
    if (!isAbortSignal(sig)) {
        return rtThrowTypeError("AbortController.prototype.abort called on incompatible receiver")
            .rawBits();
    }
    Rooted<Value> reason{argc > 0 ? args[0] : Value::fromUndefined()};
    triggerAbort(sig, reason);
    return Value::fromUndefined().rawBits();
}

// ---- structuredClone -------------------------------------------------------

[[noreturn]] void throwDataCloneError(const char* msg) {
    Rooted<Value> ex{makeDomException(msg, "DataCloneError")};
    rtThrow(ex.get());
}

struct CloneContext {
    Rooted<Value>& seenOrig;
    Rooted<Value>& seenClone;
    std::unordered_map<uint64_t, uint32_t> indexByBits;
    uint64_t indexRelocEpoch = 0;
    // 0 = unknown, 1 = fast shape-preserving bare Plain clone, 2 = slow walk
    std::unordered_map<const Shape*, uint8_t> plainShapeFast;
};

constexpr uint32_t kLinearSeenCutoff = 16;

void rebuildSeenIndex(CloneContext& ctx) {
    const auto* origArr = ctx.seenOrig.get().asObject<ArrayHeader>();
    ctx.indexByBits.clear();
    ctx.indexByBits.reserve(origArr->length * 2);
    for (uint32_t i = 0; i < origArr->length; ++i) {
        ctx.indexByBits.emplace(origArr->getElem(i).rawBits(), i);
    }
    ctx.indexRelocEpoch = rtHeap().relocation_epoch();
}

bool findSeenClone(CloneContext& ctx, Value target, Value& out) {
    const auto* origArr = ctx.seenOrig.get().asObject<ArrayHeader>();
    const uint32_t len = origArr->length;
    const uint64_t bits = target.rawBits();
    if (len < kLinearSeenCutoff) {
        for (uint32_t i = 0; i < len; ++i) {
            if (origArr->getElem(i).rawBits() == bits) {
                out = ctx.seenClone.get().asObject<ArrayHeader>()->getElem(i);
                return true;
            }
        }
        return false;
    }
    const uint64_t epoch = rtHeap().relocation_epoch();
    if (ctx.indexByBits.empty() || ctx.indexRelocEpoch != epoch) {
        rebuildSeenIndex(ctx);
    }
    const auto it = ctx.indexByBits.find(bits);
    if (it == ctx.indexByBits.end()) return false;
    out = ctx.seenClone.get().asObject<ArrayHeader>()->getElem(it->second);
    return true;
}

void recordSeenClone(CloneContext& ctx, Rooted<Value>& orig, Rooted<Value>& clone) {
    const uint32_t idx = ctx.seenOrig.get().asObject<ArrayHeader>()->length;
    ctx.seenOrig.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, orig);
    ctx.seenClone.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, clone);
    if (!ctx.indexByBits.empty()) {
        if (ctx.indexRelocEpoch == rtHeap().relocation_epoch()) {
            ctx.indexByBits.emplace(orig.get().rawBits(), idx);
        } else {
            ctx.indexByBits.clear();
        }
    }
}

bool isFastPlainCloneShape(CloneContext& ctx, const Shape* sh) {
    if (sh == nullptr) return false;
    const auto it = ctx.plainShapeFast.find(sh);
    if (it != ctx.plainShapeFast.end()) return it->second == 1;

    bool fast = !sh->isDictionary() && !sh->used_as_prototype && !sh->has_symbol_keys &&
                sh->root != nullptr &&
                sh->root->prototype.rawBits() == rtObjectPrototype().rawBits();
    if (fast) {
        for (const Shape* cur = sh; cur != nullptr && cur->key.valid(); cur = cur->parent) {
            if (!cur->enumerable || cur->accessor || !cur->writable || !cur->configurable ||
                keyCouldBeArrayIndex(cur->key)) {
                fast = false;
                break;
            }
        }
    }
    ctx.plainShapeFast.emplace(sh, fast ? uint8_t{1} : uint8_t{2});
    return fast;
}

Value cloneErrorInstance(Rooted<Value>& src, CloneContext& ctx);

constinit std::atomic<HostClone> g_hostClone{nullptr};

// Whether a plain-kind object may be one of a host's classes: an object
// literal, or one with no prototype, is not.
bool mayBeHostObject(Value v) {
    const auto* obj = v.asObject<ObjectHeader>();
    if (obj->internalSlotCount() != 0) return true;
    if (obj->shape == nullptr) return false;
    const Value proto = obj->shape->prototypeValue();
    return proto.isObject() && proto.rawBits() != rtObjectPrototype().rawBits();
}

Value cloneValueRec(Rooted<Value>& v, CloneContext& ctx) {
    if (v.get().isSymbol()) throwDataCloneError("Symbol cannot be cloned");
    if (!v.get().isObject()) return v.get();
    rtCheckNativeStack();

    Value cached;
    if (findSeenClone(ctx, v.get(), cached)) return cached;

    const uint16_t kind = v.get().asObject<HeapObjectHeader>()->flags;
    if (kind == HeapKind::Function || kind == HeapKind::Proxy) {
        throwDataCloneError("Value cannot be cloned");
    }

    if (const WasmHooks* wasm = rtWasmHooks(); wasm && kind == HeapKind::Plain) {
        Rooted<Value> dst{Value::fromUndefined()};
        if (wasm->clone(v, dst)) {
            recordSeenClone(ctx, v, dst);
            return dst.get();
        }
    }

    if (kind == ArrayBufferHeader::kFlags) {
        const auto* buf = v.get().asObject<ArrayBufferHeader>();
        if (buf->isShared() || buf->isDetached()) {
            throwDataCloneError("Cannot clone detached or shared ArrayBuffer");
        }
        const uint32_t bl = buf->byteLength;
        Rooted<Value> dst{rtNewArrayBuffer(bl)};
        if (bl > 0) {
            std::memcpy(dst.get().asObject<ArrayBufferHeader>()->data(),
                        v.get().asObject<ArrayBufferHeader>()->data(), bl);
        }
        recordSeenClone(ctx, v, dst);
        return dst.get();
    }

    if (kind == TypedArrayHeader::kFlags) {
        const auto* ta = v.get().asObject<TypedArrayHeader>();
        if (ta->isOutOfBounds()) throwDataCloneError("Cannot clone out-of-bounds TypedArray");
        const ElementKind ek = ta->elementKind();
        const uint32_t byteOff = ta->byteOffset;
        const uint32_t len = ta->length;
        const bool tracking = ta->isTracking();
        Rooted<Value> origBuf{ta->buffer};
        if (origBuf.get().asObject<ArrayBufferHeader>()->isDetached()) {
            throwDataCloneError("Cannot clone TypedArray over detached ArrayBuffer");
        }
        Rooted<Value> clonedBuf{cloneValueRec(origBuf, ctx)};
        Rooted<Value> dst{rtNewTypedArrayOverBuffer(ek, clonedBuf, byteOff, len, tracking)};
        recordSeenClone(ctx, v, dst);
        return dst.get();
    }

    if (kind == DataViewHeader::kFlags) {
        const auto* dv = v.get().asObject<DataViewHeader>();
        if (dv->isOutOfBounds()) throwDataCloneError("Cannot clone out-of-bounds DataView");
        const uint32_t byteOff = dv->byteOffset;
        const uint32_t byteLen = dv->isAutoLength() ? DataViewHeader::kAutoByteLength
                                                    : dv->trackedByteLength();
        Rooted<Value> origBuf{dv->buffer};
        Rooted<Value> clonedBuf{cloneValueRec(origBuf, ctx)};
        Rooted<Value> dst{rtNewDataView(clonedBuf, byteOff, byteLen)};
        recordSeenClone(ctx, v, dst);
        return dst.get();
    }

    if (kind == HeapKind::Array) {
        const uint32_t len = v.get().asObject<ArrayHeader>()->length;
        Rooted<Value> dst{Value::fromObject(ArrayHeader::create(rtHeap(), len < 64 ? len : 64))};
        ArrayHeader::setLength(rtHeap(), dst, len);
        recordSeenClone(ctx, v, dst);
        for (uint32_t i = 0; i < len; ++i) {
            if (!v.get().asObject<ArrayHeader>()->hasElem(i)) continue;
            const Value elemRaw = v.get().asObject<ArrayHeader>()->getElem(i);
            if (elemRaw.isSymbol()) throwDataCloneError("Symbol cannot be cloned");
            if (!elemRaw.isObject()) {
                dst.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, elemRaw);
            } else {
                Rooted<Value> elem{elemRaw};
                Rooted<Value> clonedElem{cloneValueRec(elem, ctx)};
                dst.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, clonedElem);
            }
        }
        if (!v.get().asObject<ArrayHeader>()->isBare()) {
            StringKeyList extraKeys =
                rtOwnStringKeysOrdered(v.get().asObject<ArrayHeader>()->object(),
                                       /*enumerableOnly=*/true);
            for (StringHeader* keyHdr : extraKeys) {
                Rooted<Value> keyVal{rtKeyAsValue(keyHdr)};
                Rooted<Value> propVal{Value(bronze_elem_get(v.get().rawBits(),
                                                            keyVal.get().rawBits()))};
                Rooted<Value> clonedProp{cloneValueRec(propVal, ctx)};
                dst.get().asObject<ArrayHeader>()->object()->setProp(
                    rtHeap(), rtArena(), keyVal, clonedProp, /*ic=*/nullptr,
                    /*enumerable=*/true, /*defineOwn=*/true);
            }
        }
        return dst.get();
    }

    if (kind == HeapKind::RegExp) {
        Rooted<Value> sk{rtMakeString("source")};
        Rooted<Value> fk{rtMakeString("flags")};
        Rooted<Value> srcStr{Value(bronze_elem_get(v.get().rawBits(), sk.get().rawBits()))};
        Rooted<Value> flgVal{Value(bronze_elem_get(v.get().rawBits(), fk.get().rawBits()))};
        Rooted<Value> flgStr{rtValueToString(flgVal.get())};
        const std::string flagsUtf8 = rtUtf8Chars(flgStr.get().asString<StringHeader>());
        Rooted<Value> dst{rtRegExpFromParts(srcStr, flagsUtf8)};
        recordSeenClone(ctx, v, dst);
        return dst.get();
    }

    if (rtIsDateObject(v.get())) {
        RootedBlock cargs(1);
        cargs.set(0, v.get());
        Rooted<Value> dst{Value(bronze_construct(rtDateConstructor().rawBits(), 1, cargs.data()))};
        recordSeenClone(ctx, v, dst);
        return dst.get();
    }

    if (rtIsMapKind(v.get())) {
        Rooted<Value> dst{rtNewMap()};
        recordSeenClone(ctx, v, dst);
        Rooted<Value> snap{Value::fromObject(ArrayHeader::create(rtHeap(), 8))};
        {
            const uint32_t used = v.get().asObject<MapHeader>()->used();
            for (uint32_t i = 0; i < used; ++i) {
                if (!v.get().asObject<MapHeader>()->liveAt(i)) continue;
                Rooted<Value> mk{v.get().asObject<MapHeader>()->keyAt(i)};
                Rooted<Value> mv{v.get().asObject<MapHeader>()->valueAt(i)};
                const uint32_t base = snap.get().asObject<ArrayHeader>()->length;
                snap.get().asObject<ArrayHeader>()->setElem(rtHeap(), base, mk);
                snap.get().asObject<ArrayHeader>()->setElem(rtHeap(), base + 1, mv);
            }
        }
        const uint32_t slen = snap.get().asObject<ArrayHeader>()->length;
        for (uint32_t i = 0; i + 1 < slen; i += 2) {
            Rooted<Value> mk{snap.get().asObject<ArrayHeader>()->getElem(i)};
            Rooted<Value> mv{snap.get().asObject<ArrayHeader>()->getElem(i + 1)};
            Rooted<Value> ck{cloneValueRec(mk, ctx)};
            Rooted<Value> cv{cloneValueRec(mv, ctx)};
            MapHeader::set(rtHeap(), dst, ck, cv);
        }
        return dst.get();
    }

    if (rtIsSetKind(v.get())) {
        Rooted<Value> dst{rtNewSet()};
        recordSeenClone(ctx, v, dst);
        Rooted<Value> snap{Value::fromObject(ArrayHeader::create(rtHeap(), 8))};
        {
            const uint32_t used = v.get().asObject<MapHeader>()->used();
            for (uint32_t i = 0; i < used; ++i) {
                if (!v.get().asObject<MapHeader>()->liveAt(i)) continue;
                Rooted<Value> mk{v.get().asObject<MapHeader>()->keyAt(i)};
                const uint32_t idx = snap.get().asObject<ArrayHeader>()->length;
                snap.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, mk);
            }
        }
        const uint32_t slen = snap.get().asObject<ArrayHeader>()->length;
        for (uint32_t i = 0; i < slen; ++i) {
            Rooted<Value> mk{snap.get().asObject<ArrayHeader>()->getElem(i)};
            Rooted<Value> ck{cloneValueRec(mk, ctx)};
            MapHeader::set(rtHeap(), dst, ck, ck);
        }
        return dst.get();
    }

    if (rtIsWeakMapObject(v.get()) || rtIsWeakSetObject(v.get()) || rtIsPromiseObject(v.get())) {
        throwDataCloneError("WeakMap, WeakSet, or Promise cannot be cloned");
    }

    Value prim;
    if (rtBooleanWrapperData(v.get(), prim)) {
        Rooted<Value> dst{rtMakeBooleanWrapper(prim.asBool())};
        recordSeenClone(ctx, v, dst);
        return dst.get();
    }
    if (rtNumberWrapperData(v.get(), prim)) {
        Rooted<Value> dst{rtMakeNumberWrapper(prim.asNumber())};
        recordSeenClone(ctx, v, dst);
        return dst.get();
    }
    if (rtStringWrapperData(v.get(), prim)) {
        Rooted<Value> pRoot{prim};
        Rooted<Value> dst{rtMakeStringWrapper(pRoot)};
        recordSeenClone(ctx, v, dst);
        return dst.get();
    }
    if (rtBigIntWrapperData(v.get(), prim)) {
        Rooted<Value> pRoot{prim};
        Rooted<Value> dst{rtMakeBigIntWrapper(pRoot)};
        recordSeenClone(ctx, v, dst);
        return dst.get();
    }
    if (rtSymbolWrapperData(v.get(), prim)) {
        throwDataCloneError("Symbol object cannot be cloned");
    }

    if (rtIsErrorInstance(v.get())) {
        return cloneErrorInstance(v, ctx);
    }

    if (kind != HeapKind::Plain) {
        throwDataCloneError("Object cannot be cloned");
    }
    if (isMessagePortValue(v.get())) {
        throwDataCloneError("MessagePort cannot be cloned without being transferred");
    }
    if (const HostClone clone = g_hostClone.load(std::memory_order_acquire); clone && mayBeHostObject(v.get())) {
        Rooted<Value> dst{clone(v.get())};
        if (!dst.get().isUndefined()) {
            recordSeenClone(ctx, v, dst);
            return dst.get();
        }
    }

    // Fast path: bare Plain object on an ordinary Object.prototype transition
    // shape with all enumerable/writable/configurable non-index data properties.
    auto* srcObj = v.get().asObject<ObjectHeader>();
    Shape* sh = srcObj->shape;
    if (srcObj->isBarePlain() && isFastPlainCloneShape(ctx, sh)) {
        const uint32_t slotEnd = sh->slotEnd();
        const uint32_t inlineEnd = std::min<uint32_t>(slotEnd, sh->inline_slots);
        ObjectHeader* dstObj = ObjectHeader::create(rtHeap(), rtArena(), sh);
        dstObj->header.flags = HeapKind::Plain;
        Rooted<Value> dst{Value::fromObject(dstObj)};
        if (slotEnd > Shape::kOverflowSlot) {
            ObjectHeader::ensureSlots(rtHeap(), dst, slotEnd);
        }
        recordSeenClone(ctx, v, dst);

        auto copyPrims = [&](uint32_t lo, uint32_t hi) {
            auto* sObj = v.get().asObject<ObjectHeader>();
            auto* dObj = dst.get().asObject<ObjectHeader>();
            for (uint32_t s = lo; s < hi; ++s) {
                const Value sv = sObj->rawSlot(s);
                if (sv.isSymbol()) throwDataCloneError("Symbol cannot be cloned");
                if (!sv.isObject()) dObj->setSlot(s, sv);
            }
        };
        copyPrims(0, inlineEnd);
        if (slotEnd > Shape::kOverflowSlot) {
            copyPrims(Shape::kOverflowSlot, slotEnd);
        }

        auto cloneObjs = [&](uint32_t lo, uint32_t hi) {
            for (uint32_t s = lo; s < hi; ++s) {
                const Value sv = v.get().asObject<ObjectHeader>()->rawSlot(s);
                if (!sv.isObject()) continue;
                Rooted<Value> propVal{sv};
                Rooted<Value> clonedProp{cloneValueRec(propVal, ctx)};
                dst.get().asObject<ObjectHeader>()->setSlot(s, clonedProp.get());
            }
        };
        cloneObjs(0, inlineEnd);
        if (slotEnd > Shape::kOverflowSlot) {
            cloneObjs(Shape::kOverflowSlot, slotEnd);
        }
        return dst.get();
    }

    Rooted<Value> dst{Value(bronze_create_object())};
    recordSeenClone(ctx, v, dst);
    StringKeyList keys =
        rtOwnStringKeysOrdered(v.get().asObject<ObjectHeader>(), /*enumerableOnly=*/true);
    for (StringHeader* keyHdr : keys) {
        Rooted<Value> keyVal{rtKeyAsValue(keyHdr)};
        Rooted<Value> propVal{Value(bronze_elem_get(v.get().rawBits(), keyVal.get().rawBits()))};
        Rooted<Value> clonedProp{cloneValueRec(propVal, ctx)};
        dst.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), keyVal, clonedProp,
                                                    /*ic=*/nullptr, /*enumerable=*/true,
                                                    /*defineOwn=*/true);
    }
    return dst.get();
}

Value cloneErrorInstance(Rooted<Value>& src, CloneContext& ctx) {
    Rooted<Value> nk{rtMakeString("name")};
    Rooted<Value> mk{rtMakeString("message")};
    Rooted<Value> nv{Value(bronze_elem_get(src.get().rawBits(), nk.get().rawBits()))};
    Rooted<Value> mv{Value(bronze_elem_get(src.get().rawBits(), mk.get().rawBits()))};
    std::string nameUtf8 = "Error";
    if (!nv.get().isUndefined()) {
        Rooted<Value> ns{rtValueToString(nv.get())};
        nameUtf8 = rtUtf8Chars(ns.get().asString<StringHeader>());
    }
    std::string msgUtf8;
    if (!mv.get().isUndefined()) {
        Rooted<Value> ms{rtValueToString(mv.get())};
        msgUtf8 = rtUtf8Chars(ms.get().asString<StringHeader>());
    }

    Rooted<Value> dst{Value::fromUndefined()};
    if (bronze_instanceof(src.get().rawBits(), webBuiltins().domExceptionCtor.rawBits()) != 0) {
        dst.set(makeDomException(msgUtf8.c_str(), nameUtf8.c_str()));
    } else {
        ErrorKind ek = ErrorKind::Error;
        if (nameUtf8 == "TypeError") ek = ErrorKind::TypeError;
        else if (nameUtf8 == "RangeError") ek = ErrorKind::RangeError;
        else if (nameUtf8 == "SyntaxError") ek = ErrorKind::SyntaxError;
        else if (nameUtf8 == "ReferenceError") ek = ErrorKind::ReferenceError;
        else if (nameUtf8 == "URIError") ek = ErrorKind::URIError;
        else if (nameUtf8 == "EvalError") ek = ErrorKind::EvalError;
        dst.set(rtNewErrorValue(ek, msgUtf8));
    }
    recordSeenClone(ctx, src, dst);

    Rooted<Value> sk{rtMakeString("stack")};
    Rooted<Value> sv{Value(bronze_elem_get(src.get().rawBits(), sk.get().rawBits()))};
    if (sv.get().isString()) {
        setOwnProp(dst, "stack", sv, /*enumerable=*/false);
    }
    Rooted<Value> ck{rtMakeString("cause")};
    if (src.get().asObject<ObjectHeader>()->shape) {
        uint32_t slot = 0;
        if (src.get().asObject<ObjectHeader>()->shape->lookupProperty(
                PropertyKey::fromValue(ck.get()), slot)) {
            Rooted<Value> cv{Value(bronze_elem_get(src.get().rawBits(), ck.get().rawBits()))};
            Rooted<Value> clonedCause{cloneValueRec(cv, ctx)};
            setOwnProp(dst, "cause", clonedCause, /*enumerable=*/false);
        }
    }
    return dst.get();
}

uint64_t webStructuredClone(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> input{argc > 0 ? args[0] : Value::fromUndefined()};
    const bool hasOpts = argc > 1 && !args[1].isUndefined() && !args[1].isNull();
    if (!hasOpts && !input.get().isObject()) {
        if (input.get().isSymbol()) throwDataCloneError("Symbol cannot be cloned");
        return input.get().rawBits();
    }
    Rooted<Value> transferVal{Value::fromUndefined()};
    if (hasOpts) {
        if (!args[1].isObject()) {
            return rtThrowTypeError("structuredClone options must be an object").rawBits();
        }
        Rooted<Value> opts{args[1]};
        Rooted<Value> tk{rtMakeString("transfer")};
        transferVal.set(Value(bronze_elem_get(opts.get().rawBits(), tk.get().rawBits())));
    }
    Rooted<Value> outPorts{Value::fromUndefined()};
    return structuredCloneWithTransfer(input, transferVal, Value::fromUndefined(),
                                       Value::fromUndefined(), outPorts)
        .rawBits();
}

}  // namespace

void setHostClone(HostClone clone) noexcept { g_hostClone.store(clone, std::memory_order_release); }

Value structuredCloneWithTransfer(Rooted<Value>& input, Rooted<Value>& transferVal,
                                  Value forbidden1, Value forbidden2,
                                  Rooted<Value>& outTransferredPorts) {
    Rooted<Value> transferList{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    Rooted<Value> clonedTargets{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    Rooted<Value> seenOrig{Value::fromObject(ArrayHeader::create(rtHeap(), 8))};
    Rooted<Value> seenClone{Value::fromObject(ArrayHeader::create(rtHeap(), 8))};
    CloneContext ctx{seenOrig, seenClone, {}, 0, {}};

    if (!transferVal.get().isUndefined()) {
        Rooted<Value> rec{rtOpenIterator(transferVal.get())};
        rtCloseIteratorOnThrow(rec, [&] {
            while (bronze_iter_step(rec.get().rawBits())) {
                Rooted<Value> item{Value(bronze_iter_value(rec.get().rawBits()))};
                const bool isBuf = item.get().isObject() &&
                                   item.get().asObject<HeapObjectHeader>()->flags ==
                                       ArrayBufferHeader::kFlags;
                const bool isPort = isMessagePortValue(item.get());
                if (!isBuf && !isPort) {
                    throwDataCloneError("Transfer list contains non-transferable object");
                }
                if (isBuf) {
                    const auto* buf = item.get().asObject<ArrayBufferHeader>();
                    if (buf->isShared() || buf->isDetached()) {
                        throwDataCloneError("Cannot transfer detached or shared ArrayBuffer");
                    }
                    if (rtIsWasmMemoryBuffer(item.get())) {
                        throwDataCloneError("Cannot transfer the buffer of a WebAssembly.Memory");
                    }
                } else {
                    if (isMessagePortNeutered(item.get())) {
                        throwDataCloneError("Cannot transfer already neutered MessagePort");
                    }
                    if (item.get().rawBits() == forbidden1.rawBits() ||
                        item.get().rawBits() == forbidden2.rawBits()) {
                        throwDataCloneError("Cannot transfer source or target MessagePort");
                    }
                }
                const auto* tl = transferList.get().asObject<ArrayHeader>();
                for (uint32_t i = 0; i < tl->length; ++i) {
                    if (tl->getElem(i).rawBits() == item.get().rawBits()) {
                        throwDataCloneError("Duplicate object in transfer list");
                    }
                }
                const uint32_t idx = tl->length;
                transferList.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, item);
            }
        });
    }

    const uint32_t tCount = transferList.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i < tCount; ++i) {
        Rooted<Value> orig{transferList.get().asObject<ArrayHeader>()->getElem(i)};
        if (isMessagePortValue(orig.get())) {
            Rooted<Value> newPort{createDetachedMessagePort()};
            recordSeenClone(ctx, orig, newPort);
            clonedTargets.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, newPort);
        } else {
            const uint32_t bl = orig.get().asObject<ArrayBufferHeader>()->byteLength;
            Rooted<Value> newBuf{rtNewArrayBuffer(bl)};
            if (bl > 0) {
                std::memcpy(newBuf.get().asObject<ArrayBufferHeader>()->data(),
                            orig.get().asObject<ArrayBufferHeader>()->data(), bl);
            }
            recordSeenClone(ctx, orig, newBuf);
            clonedTargets.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, newBuf);
        }
    }

    Rooted<Value> result{cloneValueRec(input, ctx)};
    Rooted<Value> portsArr{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    for (uint32_t i = 0; i < tCount; ++i) {
        Rooted<Value> orig{transferList.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> dst{clonedTargets.get().asObject<ArrayHeader>()->getElem(i)};
        if (isMessagePortValue(orig.get())) {
            completeMessagePortTransfer(orig, dst);
            const uint32_t pi = portsArr.get().asObject<ArrayHeader>()->length;
            portsArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), pi, dst);
        } else {
            orig.get().asObject<ArrayBufferHeader>()->setDetached();
            closeOrReopenViews(rtHeap(), orig);
        }
    }
    outTransferredPorts.set(portsArr.get());
    return result.get();
}

Value createAbortSignalInstance() { return createAbortSignal(); }

void abortSignalTrigger(Rooted<Value>& sig, Rooted<Value>& reasonIn) {
    triggerAbort(sig, reasonIn);
}

bool isAbortSignalValue(Value v) noexcept { return isAbortSignal(v); }

void initAbortAndCloneBuiltins() {
    auto& w = webBuiltins();
    buildWebClass("AbortSignal", abortSignalCtorImpl, 0, w.abortSignalCtor, w.abortSignalProto,
                  w.eventTargetProto);
    {
        Rooted<Value> proto{w.abortSignalProto};
        setProtoGetter(proto, "aborted", abortSignalGetAborted);
        setProtoGetter(proto, "reason", abortSignalGetReason);
        setProtoMethod(proto, "throwIfAborted", abortSignalThrowIfAborted, 0, 0);
        w.abortSignalProto = proto.get();
    }
    {
        Rooted<Value> ctorRoot{w.abortSignalCtor};
        rtEnsureFunctionProperties(ctorRoot);
        Rooted<Value> abortKey{rtMakeString("abort")};
        Rooted<Value> abortFn{rtNativeFunction(abortSignalStaticAbort, 1, "abort", 0)};
        ctorRoot.get().asObject<ObjectHeader>()->setProp(
            rtHeap(), rtArena(), abortKey, abortFn, /*ic=*/nullptr, /*enumerable=*/false,
            /*defineOwn=*/true, /*receiver=*/nullptr, /*refused=*/nullptr, /*writable=*/true,
            /*configurable=*/true);
        Rooted<Value> anyKey{rtMakeString("any")};
        Rooted<Value> anyFn{rtNativeFunction(abortSignalStaticAny, 1, "any", 1)};
        ctorRoot.get().asObject<ObjectHeader>()->setProp(
            rtHeap(), rtArena(), anyKey, anyFn, /*ic=*/nullptr, /*enumerable=*/false,
            /*defineOwn=*/true, /*receiver=*/nullptr, /*refused=*/nullptr, /*writable=*/true,
            /*configurable=*/true);
        w.abortSignalCtor = ctorRoot.get();
    }

    buildWebClass("AbortController", abortControllerCtorImpl, 0, w.abortControllerCtor,
                  w.abortControllerProto);
    {
        Rooted<Value> proto{w.abortControllerProto};
        setProtoGetter(proto, "signal", abortControllerGetSignal);
        setProtoMethod(proto, "abort", abortControllerAbort, 1, 0);
        w.abortControllerProto = proto.get();
    }

    w.structuredCloneFn = rtNativeFunction(webStructuredClone, 2, "structuredClone", 1);
}

}  // namespace bronze::runtime::web_detail
