// Typed arrays and ArrayBuffers across the host boundary: reading the
// program's bytes in place (the seam a GL binding uploads through) and
// building a view the host fills for the program to read.
//
// The READERS allocate nothing, root nothing and open no frame: each is a read
// of a header the caller's Value already names, and keeping them
// allocation-free is what makes the answered pointer usable at all. The
// pointer contract is embed.h's, repeated because it is the entire risk of
// this file: `data` points into the moving heap and dies at the NEXT
// allocation — the caller consumes it synchronously or copies it out, never
// stores it. fillTypedArray is a reader by that measure too: it copies INTO a
// pointer it derives and never lets anything allocate in between.

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "embed/embed.h"
#include "embed/embed_internal.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/external_store.h"
#include "runtime/fatal.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_state.h"
#include "runtime/shared_store.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::embed {

static_assert(kMaxArrayBufferBytes == kMaxByteLength, "the embed cap is the runtime's");

TypedArrayInfo typedArrayInfo(Value v) {
    if (!v.isObject()) return {};
    auto* hdr = v.asObject<HeapObjectHeader>();
    if (hdr->flags != HeapKind::TypedArray) return {};
    auto* view = reinterpret_cast<TypedArrayHeader*>(hdr);
    // bytes() recomputes the address from the buffer Value it holds, so this
    // is the buffer's CURRENT location — current, that is, until the caller
    // lets anything allocate.
    return TypedArrayInfo{view->bytes(), view->byteLength(), view->length,
                          view->bytesPerElement(), view->elementKind()};
}

ArrayBufferInfo arrayBufferInfo(Value v) {
    if (!v.isObject()) return {};
    auto* hdr = v.asObject<HeapObjectHeader>();
    if (hdr->flags != HeapKind::ArrayBuffer) return {};
    auto* buf = reinterpret_cast<ArrayBufferHeader*>(hdr);
    return ArrayBufferInfo{buf->data(), buf->byteLength};
}

Value createArrayBuffer(size_t byteLength) {
    if (byteLength > kMaxByteLength) {
        ShadowStackFrame frame;
        return runtime::rtThrowRangeError("ArrayBuffer: byte length exceeds maximum supported size");
    }
    ShadowStackFrame frame;
    return runtime::rtNewArrayBuffer(static_cast<uint32_t>(byteLength));
}

Value createArrayBuffer(std::span<const uint8_t> bytes) {
    if (bytes.size() > kMaxByteLength) {
        ShadowStackFrame frame;
        return runtime::rtThrowRangeError("ArrayBuffer: byte length exceeds maximum supported size");
    }
    ShadowStackFrame frame;
    Rooted<Value> buf{runtime::rtNewArrayBuffer(static_cast<uint32_t>(bytes.size()))};
    if (!bytes.empty()) {
        std::memcpy(buf.get().asObject<ArrayBufferHeader>()->data(), bytes.data(), bytes.size());
    }
    return buf.get();
}

// The kind constants embed.h spells for a host that includes only that header,
// against the enumeration that actually lives in every view's header. One
// assert per kind rather than a count, so the failure names the kind that moved.
static_assert(elements::Int8 == ElementKind::Int8);
static_assert(elements::Uint8 == ElementKind::Uint8);
static_assert(elements::Uint8Clamped == ElementKind::Uint8Clamped);
static_assert(elements::Int16 == ElementKind::Int16);
static_assert(elements::Uint16 == ElementKind::Uint16);
static_assert(elements::Int32 == ElementKind::Int32);
static_assert(elements::Uint32 == ElementKind::Uint32);
static_assert(elements::Float32 == ElementKind::Float32);
static_assert(elements::Float64 == ElementKind::Float64);
static_assert(elements::Float16 == ElementKind::Float16);
static_assert(elements::BigInt64 == ElementKind::BigInt64);
static_assert(elements::BigUint64 == ElementKind::BigUint64);

Value createTypedArray(ElementKind kind, uint32_t length) {
    ShadowStackFrame frame;
    if (static_cast<uint32_t>(kind) >= static_cast<uint32_t>(ElementKind::Count)) {
        return runtime::rtThrowRangeError("createTypedArray: unknown element kind");
    }
    // The constructor's own ladder, in the same order and with the same
    // messages: the byte size in 64 bits first (so the multiply cannot wrap
    // into a small request), then the per-buffer cap, then the heap's largest
    // object. A host asking for a gigabyte must get the RangeError the
    // program would, not a failed allocation.
    const uint64_t bpe = elementKindInfo(kind).bytesPerElement;
    const uint64_t byteLength = static_cast<uint64_t>(length) * bpe;
    if (byteLength > kMaxByteLength) {
        return runtime::rtThrowRangeError(
            "Array buffer allocation failed: " + std::to_string(byteLength) +
            " bytes does not fit in the heap");
    }
    return runtime::rtNewTypedArray(kind, length);
}

bool fillTypedArray(Value view, std::span<const uint8_t> bytes) {
    if (!view.isObject()) return false;
    auto* hdr = view.asObject<HeapObjectHeader>();
    if (hdr->flags != HeapKind::TypedArray) return false;
    auto* ta = reinterpret_cast<TypedArrayHeader*>(hdr);
    if (bytes.size() > ta->byteLength()) return false;
    if (bytes.empty()) return true;
    // bytes() is recomputed from the buffer Value here, at the last possible
    // moment, and nothing between it and the memcpy can allocate — which is
    // the only reason a raw destination pointer is safe to hold at all.
    std::memcpy(ta->bytes(), bytes.data(), bytes.size());
    return true;
}

bool isArrayBuffer(Value v) {
    return v.isObject() && v.asObject<HeapObjectHeader>()->flags == HeapKind::ArrayBuffer;
}

bool isTypedArray(Value v) {
    return v.isObject() && v.asObject<HeapObjectHeader>()->flags == HeapKind::TypedArray;
}

// ---- external buffer storage ------------------------------------------------
//
// embed.h carries the contract; runtime/external_store.cpp is the machinery,
// shared with the native call path (a `T[]`-returning native's transferred
// block becomes a buffer through the same registry). These are the host-facing
// spellings and nothing more.

namespace {

ArrayBufferHeader* bufferBehind(Value v) {
    if (!v.isObject()) return nullptr;
    auto* hdr = v.asObject<HeapObjectHeader>();
    if (hdr->flags == HeapKind::ArrayBuffer) return reinterpret_cast<ArrayBufferHeader*>(hdr);
    if (hdr->flags == HeapKind::TypedArray) {
        return reinterpret_cast<TypedArrayHeader*>(hdr)->buffer.asObject<ArrayBufferHeader>();
    }
    return nullptr;
}

}  // namespace

void retainExternalStore(void* store) { runtime::rtRetainExternalStore(store); }

void releaseExternalStore(void* store) { runtime::rtReleaseExternalStore(store); }

ExternalBytes externalizeArrayBuffer(Value bufferOrView) {
    const runtime::ExternalWindow w = runtime::rtExternalizeArrayBuffer(bufferOrView);
    return {w.bytes, w.byteLength, w.store};
}

Value createExternalArrayBuffer(uint8_t* bytes, uint32_t byteLength,
                                void (*deleter)(void* user, uint8_t* bytes), void* user) {
    return runtime::rtCreateExternalArrayBuffer(bytes, byteLength, deleter, user);
}

Value createTypedArrayView(ElementKind kind, Value buffer, uint32_t byteOffset,
                           uint32_t length) {
    ShadowStackFrame frame;
    if (static_cast<uint32_t>(kind) >= static_cast<uint32_t>(ElementKind::Count)) {
        return runtime::rtThrowRangeError("createTypedArrayView: unknown element kind");
    }
    if (!isArrayBuffer(buffer)) {
        return runtime::rtThrowTypeError("createTypedArrayView: not an ArrayBuffer");
    }
    auto* buf = buffer.asObject<ArrayBufferHeader>();
    const uint64_t bpe = elementKindInfo(kind).bytesPerElement;
    const uint64_t end = byteOffset + static_cast<uint64_t>(length) * bpe;
    // 23.2.5.1's ladder: element alignment, then the window against the
    // buffer's CURRENT byteLength.
    if (byteOffset % bpe != 0 || end > buf->byteLength) {
        return runtime::rtThrowRangeError(
            "createTypedArrayView: window does not fit the buffer");
    }
    Rooted<Value> root{buffer};
    return runtime::rtNewTypedArrayOverBuffer(kind, root, byteOffset, length, /*tracking=*/false);
}

Value typedArrayBuffer(Value view) {
    if (!isTypedArray(view)) return Value::fromUndefined();
    return reinterpret_cast<TypedArrayHeader*>(view.asObject<HeapObjectHeader>())->buffer;
}

uint32_t typedArrayByteOffset(Value view) {
    if (!isTypedArray(view)) return 0;
    return reinterpret_cast<TypedArrayHeader*>(view.asObject<HeapObjectHeader>())->byteOffset;
}

void detachArrayBuffer(Value v) {
    ShadowStackFrame frame;
    ArrayBufferHeader* buf = bufferBehind(v);
    if (buf && !buf->isShared()) {
        buf->setDetached();
        // The BUFFER, not `v`: `v` may be a view, and every view over its
        // buffer closes, `v` among them.
        Rooted<Value> root{Value::fromObject(buf)};
        closeOrReopenViews(runtime::rtHeap(), root);
    }
}

bool isDetachedArrayBuffer(Value v) {
    ArrayBufferHeader* buf = bufferBehind(v);
    return buf ? buf->isDetached() : false;
}

bool isSharedArrayBuffer(Value v) {
    return isArrayBuffer(v) && v.asObject<ArrayBufferHeader>()->isShared();
}

SharedBufferHandle retainSharedArrayBuffer(Value v) {
    if (!isSharedArrayBuffer(v)) return {};
    auto* buf = v.asObject<ArrayBufferHeader>();
    // rtFindSharedStore returns with refcount incremented by 1.
    auto* block = runtime::rtFindSharedStore(buf->externalPtrBits);
    if (!block) return {};
    return SharedBufferHandle{
        block,
        block->byteLength.load(std::memory_order_acquire),
        block->maxByteLength,
        block->growable,
    };
}

void releaseSharedArrayBuffer(void* store) {
    runtime::rtReleaseSharedStore(static_cast<runtime::SharedBufferBlock*>(store));
}

Value adoptSharedArrayBuffer(void* store) {
    if (!store) return undefined();
    ShadowStackFrame frame;
    return runtime::rtAdoptSharedStore(static_cast<runtime::SharedBufferBlock*>(store));
}

namespace {

inline int32_t jsDoubleToInt32(double d) noexcept {
    if (d > -9007199254740992.0 && d < 9007199254740992.0) {
        return static_cast<int32_t>(static_cast<uint32_t>(static_cast<int64_t>(d)));
    }
    if (!std::isfinite(d)) return 0;
    constexpr double kTwo32 = 4294967296.0;
    double m = std::fmod(std::trunc(d), kTwo32);
    if (m < 0.0) m += kTwo32;
    return static_cast<int32_t>(static_cast<uint32_t>(m));
}

inline uint32_t jsDoubleToUint32(double d) noexcept {
    return static_cast<uint32_t>(jsDoubleToInt32(d));
}

template <typename T, ElementKind ExactKind, typename ListT, typename ConvFn>
bool decodeNumericListSlowImpl(Value v, T* inlineBuf, size_t inlineCap,
                               std::vector<T>& overflow, ListT& out, ConvFn conv) {
    out = {};
    if (!v.isObject()) return false;
    auto* hdr = v.asObject<HeapObjectHeader>();
    if (hdr->flags == HeapKind::TypedArray) {
        auto* ta = reinterpret_cast<TypedArrayHeader*>(hdr);
        const uint8_t* ptr = ta->bytes();
        if (!ptr) return false;  // detached
        if (ta->elementKind() == ExactKind) {
            out = {reinterpret_cast<const T*>(ptr), static_cast<size_t>(ta->length)};
            return true;
        }
        if (isBigIntElementKind(ta->elementKind())) return false;
        const size_t n = static_cast<size_t>(ta->length);
        T* dst = inlineBuf;
        if (n > inlineCap) {
            overflow.resize(n);
            dst = overflow.data();
        }
        for (size_t i = 0; i < n; ++i) {
            dst[i] = conv(ta->get(static_cast<uint32_t>(i)));
        }
        out = {dst, n};
        return true;
    }
    if (hdr->flags == HeapKind::Array) {
        Persistent arr(v);
        const uint32_t n = reinterpret_cast<ArrayHeader*>(hdr)->length;
        T* dst = inlineBuf;
        if (n > inlineCap) {
            overflow.resize(n);
            dst = overflow.data();
        }
        for (uint32_t i = 0; i < n; ++i) {
            Value elem = getElement(arr.get(), i);
            dst[i] = conv(toDouble(elem));
        }
        out = {dst, static_cast<size_t>(n)};
        return true;
    }
    return false;
}

alignas(8) constexpr uint8_t kEmptyBufferSentinel = 0;

}  // namespace

bool decodeFloat32ListSlow(Value v, float* inlineBuf, size_t inlineCap,
                           std::vector<float>& overflow, Float32List& out) {
    return decodeNumericListSlowImpl<float, ElementKind::Float32>(
        v, inlineBuf, inlineCap, overflow, out, [](double d) noexcept { return static_cast<float>(d); });
}

bool decodeFloat64ListSlow(Value v, double* inlineBuf, size_t inlineCap,
                           std::vector<double>& overflow, Float64List& out) {
    return decodeNumericListSlowImpl<double, ElementKind::Float64>(
        v, inlineBuf, inlineCap, overflow, out, [](double d) noexcept { return d; });
}

bool decodeInt32ListSlow(Value v, int32_t* inlineBuf, size_t inlineCap,
                         std::vector<int32_t>& overflow, Int32List& out) {
    return decodeNumericListSlowImpl<int32_t, ElementKind::Int32>(
        v, inlineBuf, inlineCap, overflow, out, [](double d) noexcept { return jsDoubleToInt32(d); });
}

bool decodeUint32ListSlow(Value v, uint32_t* inlineBuf, size_t inlineCap,
                          std::vector<uint32_t>& overflow, Uint32List& out) {
    return decodeNumericListSlowImpl<uint32_t, ElementKind::Uint32>(
        v, inlineBuf, inlineCap, overflow, out, [](double d) noexcept { return jsDoubleToUint32(d); });
}

bool decodeUint8ListSlow(Value v, uint8_t* inlineBuf, size_t inlineCap,
                         std::vector<uint8_t>& overflow, Uint8List& out) {
    return decodeNumericListSlowImpl<uint8_t, ElementKind::Uint8>(
        v, inlineBuf, inlineCap, overflow, out,
        [](double d) noexcept { return static_cast<uint8_t>(jsDoubleToUint32(d) & 0xFFu); });
}

BufferView decodeBufferView(Value v) noexcept {
    if (!v.isObject()) return {};
    auto* hdr = v.asObject<HeapObjectHeader>();
    if (hdr->flags == HeapKind::TypedArray) {
        auto* ta = reinterpret_cast<TypedArrayHeader*>(hdr);
        const uint8_t* ptr = ta->bytes();
        if (!ptr) return {};
        return BufferView{ptr, static_cast<size_t>(ta->byteLength()), ta->bytesPerElement()};
    }
    if (hdr->flags == HeapKind::ArrayBuffer) {
        auto* buf = reinterpret_cast<ArrayBufferHeader*>(hdr);
        if (buf->isDetached()) return {};
        const uint8_t* ptr = buf->data();
        return BufferView{ptr ? ptr : &kEmptyBufferSentinel, static_cast<size_t>(buf->byteLength), 1u};
    }
    if (hdr->flags == HeapKind::DataView) {
        auto* view = reinterpret_cast<DataViewHeader*>(hdr);
        if (view->isOutOfBounds()) return {};
        const size_t length = view->trackedByteLength();
        return BufferView{length ? view->bytes() : &kEmptyBufferSentinel, length, 1u};
    }
    return {};
}

MutableBufferView decodeMutableBufferView(Value v) noexcept {
    BufferView ro = decodeBufferView(v);
    if (!ro) return {};
    return MutableBufferView{const_cast<uint8_t*>(ro.data), ro.byteLength, ro.bytesPerElement};
}

}  // namespace bronze::embed
