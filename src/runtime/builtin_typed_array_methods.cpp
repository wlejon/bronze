#include "runtime/bigint.h"
#include "runtime/builtin_typed_array_internal.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/tls_block.h"

namespace bronze::runtime {

namespace {

// A view every prototype method may use (requireTypedArray's tests), asked
// without raising: the fast path below declines what the general path throws
// for.
inline bool usableView(Value v) {
    if (!isTypedArray(v)) return false;
    const auto* view = v.asObject<TypedArrayHeader>();
    return view->buffer.isObject() && !view->buffer.asObject<ArrayBufferHeader>()->isDetached() &&
           !view->isOutOfBounds();
}

// Numbers from `elems` into a view of element type T, while they ARE numbers;
// returns how many it stored. One loop per destination kind rather than
// TypedArrayHeader::set per element, which re-dispatches on the kind and
// re-derives the element size each time.
template <typename T>
uint32_t storeNumbers(uint8_t* dst, const Value* elems, uint32_t count) {
    uint32_t i = 0;
    for (; i < count; ++i) {
        const Value e = elems[i];
        if (!e.isNumber()) break;
        const T v = static_cast<T>(e.asNumber());
        std::memcpy(dst + static_cast<size_t>(i) * sizeof(T), &v, sizeof v);
    }
    return i;
}

// 23.2.3.26 %TypedArray%.prototype.set when no step can allocate, run user
// code or throw: a usable view, a Number (or absent) offset, and a source that
// is a usable view of a compatible kind or an Array whose elements are all
// Numbers, fitting the target. three.js reaches this per draw (a matrix's
// `elements` into a uniform buffer), so it is answered from raw headers with
// no root opened. Anything else returns false having written nothing that the
// general path would not write identically, and the general path answers it.
inline bool setFast(Value self, uint32_t argc, const uint64_t* argv) {
    if (argc == 0 || !usableView(self)) return false;
    double offsetNum = 0.0;
    if (argc >= 2 && !Value(argv[1]).isUndefined()) {
        if (!Value(argv[1]).isNumber()) return false;
        offsetNum = toInteger(Value(argv[1]).asNumber());
    }
    auto* target = self.asObject<TypedArrayHeader>();
    if (offsetNum < 0 || offsetNum > target->length) return false;
    const auto offset = static_cast<uint32_t>(offsetNum);
    const Value source(argv[0]);
    const ElementKind dstKind = target->elementKind();

    if (isTypedArray(source)) {
        if (!usableView(source)) return false;
        auto* srcView = source.asObject<TypedArrayHeader>();
        const uint32_t srcLength = srcView->length;
        if (srcLength > target->length - offset) return false;
        if (isBigIntElementKind(srcView->elementKind()) != isBigIntElementKind(dstKind)) return false;
        if (sameRawTypedArrayEncoding(dstKind, srcView->elementKind())) {
            if (srcLength == 0) return true;
            const size_t bpe = target->bytesPerElement();
            uint8_t* dstPtr = target->bytes() + static_cast<size_t>(offset) * bpe;
            const uint8_t* srcPtr = srcView->bytes();
            const size_t byteLen = static_cast<size_t>(srcLength) * bpe;
            if (srcView->buffer.rawBits() != target->buffer.rawBits()) {
                std::memcpy(dstPtr, srcPtr, byteLen);
            } else {
                std::memmove(dstPtr, srcPtr, byteLen);
            }
            return true;
        }
        // One buffer and two encodings is the general path's staged copy.
        if (srcView->buffer.rawBits() == target->buffer.rawBits()) return false;
        copyTypedArrayElements(target->bytes() + static_cast<size_t>(offset) * target->bytesPerElement(),
                               dstKind, srcView->bytes(), srcView->elementKind(), srcLength);
        return true;
    }

    if (!isArray(source) || isBigIntElementKind(dstKind)) return false;
    const auto* srcArr = source.asObject<ArrayHeader>();
    const uint32_t srcLength = srcArr->length;
    if (srcLength > target->length - offset) return false;
    // Past the capacity an index is a hole with no storage behind it.
    if (srcLength > srcArr->capacity) return false;
    const Value* elems = srcArr->elementsData();
    if (srcLength != 0 && elems == nullptr) return false;
    uint8_t* dst = target->bytes();
    if (srcArr->elementsAreNumbers()) {
        if (dstKind == ElementKind::Float32) {
            uint8_t* out = dst + static_cast<size_t>(offset) * 4;
            for (uint32_t i = 0; i < srcLength; ++i) {
                const float v = static_cast<float>(elems[i].asNumber());
                std::memcpy(out + static_cast<size_t>(i) * 4, &v, 4);
            }
            return true;
        }
        if (dstKind == ElementKind::Float64) {
            if (srcLength != 0) {
                std::memcpy(dst + static_cast<size_t>(offset) * 8, elems,
                            static_cast<size_t>(srcLength) * 8);
            }
            return true;
        }
    }
    uint32_t stored;
    switch (dstKind) {
        case ElementKind::Float32:
            stored = storeNumbers<float>(dst + static_cast<size_t>(offset) * 4, elems, srcLength);
            break;
        case ElementKind::Float64:
            stored = storeNumbers<double>(dst + static_cast<size_t>(offset) * 8, elems, srcLength);
            break;
        default:
            stored = 0;
            for (; stored < srcLength; ++stored) {
                const Value e = elems[stored];
                if (!e.isNumber()) break;
                target->set(offset + stored, e.asNumber());
            }
            break;
    }
    // A non-Number element (a hole reads as one) needs ToNumber, which is the
    // general path's: it re-stores the Numbers before it, which are the same
    // bytes, and converts from there.
    return stored == srcLength;
}

// 23.2.3.26.2 SetTypedArrayFromArrayLike over a source that is neither a typed
// array nor an Array: step 1's ToObject, LengthOfArrayLike, then Get per index.
// A Proxy over a Uint8Array (brokit's Buffer, which the net module hands every
// socket read) is one; so is `{length: 2, 0: 1, 1: 2}`, and a string, whose
// indices are its characters. Every read and conversion can run user code, so
// the view is re-derived per store and its maintained length guards a window
// that shrank mid-loop, as in the Array loop below.
uint64_t setFromArrayLike(Rooted<Value>& self, Rooted<Value>& source, uint64_t offset,
                          uint32_t targetLength) {
    uint32_t srcLength = 0;
    if (source.get().isObject()) {
        srcLength = rtArrayLikeLength(source);
    } else if (source.get().isString()) {
        Rooted<Value> key{rtMakeString("length")};
        srcLength = static_cast<uint32_t>(
            rtToNumber(Value(bronze_elem_get(source.get().rawBits(), key.get().rawBits()))));
    }  // Any other primitive wraps to an object with no `length`: nothing to copy.
    if (offset + srcLength > targetLength) {
        return rtThrowRangeError("offset is out of bounds").rawBits();
    }
    const bool big = isBigIntView(self.get());
    for (uint32_t i = 0; i < srcLength; ++i) {
        Rooted<Value> elem{rtArrayLikeElement(source, i)};
        const uint32_t at = static_cast<uint32_t>(offset) + i;
        if (big) {
            uint64_t bits = 0;
            if (!rtBigIntToRawBits64(elem.get(), bits)) break;
            auto* live = self.get().asObject<TypedArrayHeader>();
            if (at < live->length) live->setRawBits64(at, bits);
        } else {
            const double v = rtToNumber(elem.get());
            auto* live = self.get().asObject<TypedArrayHeader>();
            if (at < live->length) live->set(at, v);
        }
    }
    return Value::fromUndefined().rawBits();
}

}  // namespace

uint64_t taSet(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    if (setFast(Value(thisBits), argc, argv)) return Value::fromUndefined().rawBits();
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireTypedArray(self.get(), "set")) return Value::fromUndefined().rawBits();
    Rooted<Value> source{args[0]};

    const double offsetNum = toInteger(args[1].isUndefined() ? 0.0 : rtToNumber(args[1]));
    if (offsetNum < 0) {
        return rtThrowRangeError("offset is out of bounds").rawBits();
    }
    if (!requireTypedArray(self.get(), "set")) return Value::fromUndefined().rawBits();
    const uint32_t targetLength = lengthOf(self.get());
    // Saturated past the end rather than cast: +Infinity has no uint64_t, and
    // any offset beyond targetLength fails the same bounds checks below, in
    // the spec's order (after the source's TypeErrors).
    const uint64_t offset =
        offsetNum > targetLength ? uint64_t{targetLength} + 1 : static_cast<uint64_t>(offsetNum);

    if (isTypedArray(source.get())) {
        if (!requireTypedArray(source.get(), "set")) return Value::fromUndefined().rawBits();
        const uint32_t srcLength = lengthOf(source.get());
        if (offset + srcLength > targetLength) {
            return rtThrowRangeError("offset is out of bounds").rawBits();
        }
        auto* srcView = source.get().asObject<TypedArrayHeader>();
        auto* targetView = self.get().asObject<TypedArrayHeader>();
        // 23.2.5.1.17 step 5: a BigInt side and a Number side never mix — a
        // TypeError, not a conversion. BOTH-BigInt is the memmove below even
        // across the two kinds: a store wraps modulo 2^64 and a signed and an
        // unsigned element with the same mathematical residue hold the same
        // eight bytes, so the bytes already are the converted answer.
        const bool srcBig = isBigIntElementKind(srcView->elementKind());
        const bool dstBig = isBigIntElementKind(targetView->elementKind());
        if (srcBig != dstBig) {
            return rtThrowTypeError("Cannot mix BigInt and other types, use explicit conversions")
                .rawBits();
        }
        if (sameRawTypedArrayEncoding(targetView->elementKind(), srcView->elementKind()) ||
            srcView->buffer.rawBits() != targetView->buffer.rawBits()) {
            const uint32_t bpe = targetView->bytesPerElement();
            copyTypedArrayElements(targetView->bytes() + static_cast<size_t>(offset) * bpe,
                                   targetView->elementKind(), srcView->bytes(),
                                   srcView->elementKind(), srcLength);
            return Value::fromUndefined().rawBits();
        }
        std::vector<double> staged(srcLength);
        for (uint32_t i = 0; i < srcLength; ++i) staged[i] = elemOf(source.get(), i);
        for (uint32_t i = 0; i < srcLength; ++i) {
            targetView->set(static_cast<uint32_t>(offset) + i, staged[i]);
        }
        return Value::fromUndefined().rawBits();
    }

    if (source.get().isUndefined() || source.get().isNull()) {
        return rtThrowTypeError("%TypedArray%.prototype.set: the source is " +
                                std::string(source.get().isNull() ? "null" : "undefined"))
            .rawBits();
    }
    if (!isArray(source.get())) return setFromArrayLike(self, source, offset, targetLength);
    const uint32_t srcLength = source.get().asObject<ArrayHeader>()->length;
    if (offset + srcLength > targetLength) {
        return rtThrowRangeError("offset is out of bounds").rawBits();
    }
    if (isBigIntView(self.get())) {
        // 23.2.5.1.18 over a BigInt target: each element through ToBigInt —
        // which can run user code, so the view is re-derived per store and the
        // maintained length guards a window that shrank mid-loop.
        for (uint32_t i = 0; i < srcLength; ++i) {
            Rooted<Value> elem{rtArrayIndexGet(source.get(), i)};
            uint64_t bits = 0;
            if (!rtBigIntToRawBits64(elem.get(), bits)) break;
            auto* live = self.get().asObject<TypedArrayHeader>();
            const uint32_t at = static_cast<uint32_t>(offset) + i;
            if (at < live->length) live->setRawBits64(at, bits);
        }
        return Value::fromUndefined().rawBits();
    }
    // The spec-shaped loop: setFast above took every source that is all
    // Numbers, so this one meets a conversion that can run user code, and
    // roots each element and re-derives the view around it. A hole is the
    // chain's Get (23.2.3.26.2 step 7.b), not `undefined`.
    for (uint32_t i = 0; i < srcLength; ++i) {
        Rooted<Value> elem{rtArrayIndexGet(source.get(), i)};
        const double v = rtToNumber(elem.get());
        auto* live = self.get().asObject<TypedArrayHeader>();
        const uint32_t at = static_cast<uint32_t>(offset) + i;
        if (at < live->length) live->set(at, v);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t taSubarray(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    // 23.2.3.30 is the one prototype method with NO ValidateTypedArray: a
    // detached or stranded source still answers — its length clamps to 0 (the
    // maintained field is already there) and the CONSTRUCTION at the end is
    // the validator, exactly as the specification's species-create is. So
    // only the brand is required here, and requireTypedArray's throws are
    // deliberately not.
    if (!isTypedArray(self.get())) {
        return rtThrowTypeError(
                   "%TypedArray%.prototype.subarray called on a value that is not a typed array")
            .rawBits();
    }

    const uint32_t len = lengthOf(self.get());
    // The result of `subarray(begin)` on a tracking source is itself
    // tracking (23.2.3.30 step 13: [[ArrayLength]] auto and end undefined
    // construct without a length). Decided before the conversions below,
    // which can run user code.
    const bool trackingResult =
        self.get().asObject<TypedArrayHeader>()->isTracking() && args[1].isUndefined();
    uint32_t begin = 0;
    uint32_t end = len;
    relativeArg(args[0], len, begin, 0);
    relativeArg(args[1], len, end, len);
    const uint32_t count = end > begin ? end - begin : 0;

    // Re-derived after relativeArg's ToNumber, whose `valueOf` can allocate —
    // and can also detach or resize the buffer, which is why the window is
    // validated below against the buffer as it is NOW, with the constructor's
    // errors: the specification reaches them through TypedArraySpeciesCreate.
    auto* view = self.get().asObject<TypedArrayHeader>();
    const uint32_t bpe = view->bytesPerElement();
    const uint32_t byteOffset = view->byteOffset + begin * bpe;
    Rooted<Value> buffer{view->buffer};
    auto* buf = buffer.get().asObject<ArrayBufferHeader>();
    if (buf->isDetached()) {
        return rtThrowTypeError("ArrayBuffer is detached").rawBits();
    }
    if (byteOffset > buf->byteLength) {
        return rtThrowRangeError("Start offset " + std::to_string(byteOffset) +
                                 " is outside the bounds of the buffer")
            .rawBits();
    }
    // Step 15: TypedArraySpeciesCreate over the same buffer — a subclass's
    // `subarray` is a subclass instance.
    if (trackingResult) {
        return rtTypedArraySpeciesCreateOverBuffer(self, buffer, byteOffset,
                                                   (buf->byteLength - byteOffset) / bpe,
                                                   /*tracking=*/true)
            .rawBits();
    }
    if (static_cast<uint64_t>(byteOffset) + static_cast<uint64_t>(count) * bpe >
        buf->byteLength) {
        return rtThrowRangeError("Invalid typed array length: " + std::to_string(count))
            .rawBits();
    }
    return rtTypedArraySpeciesCreateOverBuffer(self, buffer, byteOffset, count, /*tracking=*/false)
        .rawBits();
}

uint64_t taSlice(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireTypedArray(self.get(), "slice")) return Value::fromUndefined().rawBits();

    const uint32_t len = lengthOf(self.get());
    uint32_t begin = 0;
    uint32_t end = len;
    relativeArg(args[0], len, begin, 0);
    relativeArg(args[1], len, end, len);
    const uint32_t count = end > begin ? end - begin : 0;

    // Step 9: TypedArraySpeciesCreate, which can run a subclass constructor.
    Rooted<Value> out{rtTypedArraySpeciesCreate(self, count)};
    // Steps 14.a-c: the source is asked again, because relativeArg's ToNumber
    // and the species constructor can both run user code that shrank it. One
    // that is out of bounds now is a TypeError, and what is left of a shorter
    // one is copied, the tail staying the zero-fill the allocation gave it.
    if (count > 0 && !requireTypedArray(self.get(), "slice")) return Value::fromUndefined().rawBits();
    auto* src = self.get().asObject<TypedArrayHeader>();
    auto* dst = out.get().asObject<TypedArrayHeader>();
    const uint32_t copyable =
        src->length > begin ? std::min(count, src->length - begin) : 0;
    if (copyable == 0) return out.get().rawBits();
    if (src->elementKind() == dst->elementKind()) {
        // Step 14.a: same kind on both sides, so the elements move as BYTES —
        // which is also the only road a BigInt element has: a double cannot
        // carry it.
        const uint32_t bpe = src->bytesPerElement();
        const size_t bytes = static_cast<size_t>(copyable) * bpe;
        const uint8_t* const from = src->bytes() + static_cast<size_t>(begin) * bpe;
        uint8_t* const to = dst->bytes();
        // A species can answer a view of the source's own buffer. The step
        // list copies byte by byte upwards, so a target that starts inside the
        // source reads bytes this copy has already written.
        if (to > from && to < from + bytes) {
            for (size_t i = 0; i < bytes; ++i) to[i] = from[i];
        } else {
            std::memmove(to, from, bytes);
        }
        return out.get().rawBits();
    }
    // Step 14.b: a species of another kind (of the same content type, which
    // the create step checked) takes each element through its own store.
    for (uint32_t i = 0; i < copyable; ++i) {
        auto* liveSrc = self.get().asObject<TypedArrayHeader>();
        auto* liveDst = out.get().asObject<TypedArrayHeader>();
        if (isBigIntElementKind(liveSrc->elementKind())) {
            liveDst->setRawBits64(i, liveSrc->rawBits64(begin + i));
        } else {
            liveDst->set(i, liveSrc->get(begin + i));
        }
    }
    return out.get().rawBits();
}

namespace {

void fillConvertedSlice(TypedArrayHeader* view, uint32_t start, uint32_t end, bool big, uint64_t bits, double value) {
    if (start >= end || !view->buffer.isObject() || view->buffer.asObject<ArrayBufferHeader>()->isDetached() ||
        view->isOutOfBounds()) {
        return;
    }
    if (big) {
        view->setRawBits64(start, bits);
    } else {
        view->set(start, value);
    }
    const uint32_t count = end - start;
    if (count <= 1) return;
    uint8_t* const base = view->bytes();
    const uint32_t bpe = view->bytesPerElement();
    if (bpe == 1) {
        std::memset(base + start, base[start], count);
    } else if (bpe == 2) {
        uint16_t raw = 0;
        std::memcpy(&raw, base + static_cast<size_t>(start) * 2, 2);
        if ((raw & 0xFFu) == static_cast<unsigned>(raw >> 8)) {
            std::memset(base + static_cast<size_t>(start) * 2, static_cast<int>(raw & 0xFFu),
                        static_cast<size_t>(count) * 2);
        } else {
            uint8_t* p = base + static_cast<size_t>(start + 1) * 2;
            for (uint32_t i = 1; i < count; ++i, p += 2) std::memcpy(p, &raw, 2);
        }
    } else if (bpe == 4) {
        uint32_t raw = 0;
        std::memcpy(&raw, base + static_cast<size_t>(start) * 4, 4);
        if (raw == 0) {
            std::memset(base + static_cast<size_t>(start) * 4, 0, static_cast<size_t>(count) * 4);
        } else {
            uint8_t* p = base + static_cast<size_t>(start + 1) * 4;
            for (uint32_t i = 1; i < count; ++i, p += 4) std::memcpy(p, &raw, 4);
        }
    } else if (bpe == 8) {
        uint64_t raw = 0;
        std::memcpy(&raw, base + static_cast<size_t>(start) * 8, 8);
        if (raw == 0) {
            std::memset(base + static_cast<size_t>(start) * 8, 0, static_cast<size_t>(count) * 8);
        } else {
            uint8_t* p = base + static_cast<size_t>(start + 1) * 8;
            for (uint32_t i = 1; i < count; ++i, p += 8) std::memcpy(p, &raw, 8);
        }
    } else {
        for (uint32_t i = start + 1; i < end; ++i) {
            if (big) {
                view->setRawBits64(i, bits);
            } else {
                view->set(i, value);
            }
        }
    }
}

uint32_t clampRelativeNum(double rel, uint32_t len) noexcept {
    const double n = toInteger(rel);
    if (n < 0.0) return static_cast<uint32_t>(std::max(static_cast<double>(len) + n, 0.0));
    return static_cast<uint32_t>(std::min(n, static_cast<double>(len)));
}

}  // namespace

uint64_t taFill(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    const Value selfRaw(thisBits);
    if (usableView(selfRaw)) {
        auto* view = selfRaw.asObject<TypedArrayHeader>();
        if (!isBigIntElementKind(view->elementKind()) &&
            (argc == 0 || Value(argv[0]).isNumber()) &&
            (argc < 2 || Value(argv[1]).isUndefined() || Value(argv[1]).isNumber()) &&
            (argc < 3 || Value(argv[2]).isUndefined() || Value(argv[2]).isNumber())) {
            const double value = argc > 0 ? Value(argv[0]).asNumber() : std::numeric_limits<double>::quiet_NaN();
            const uint32_t len = view->length;
            const uint32_t start = (argc >= 2 && !Value(argv[1]).isUndefined())
                                       ? clampRelativeNum(Value(argv[1]).asNumber(), len)
                                       : 0u;
            const uint32_t end = (argc >= 3 && !Value(argv[2]).isUndefined())
                                     ? clampRelativeNum(Value(argv[2]).asNumber(), len)
                                     : len;
            fillConvertedSlice(view, start, end, /*big=*/false, 0, value);
            return thisBits;
        }
    }

    RootedArgs args(argc, argv);
    Rooted<Value> self{selfRaw};
    if (!requireTypedArray(self.get(), "fill")) return Value::fromUndefined().rawBits();

    // 23.2.3.8 step 2: the VALUE converts first — ToBigInt for a BigInt view
    // (a Number is the TypeError 7.1.13 names), ToNumber for the rest — and
    // start/end after it.
    const bool big = isBigIntView(self.get());
    const uint32_t len = lengthOf(self.get());  // step 3, before any conversion
    uint64_t bits = 0;
    double value = 0;
    if (big) {
        if (!rtBigIntToRawBits64(args[0], bits)) return Value::fromUndefined().rawBits();
    } else {
        value = rtToNumber(args[0]);
    }

    uint32_t start = 0;
    uint32_t end = len;
    relativeArg(args[1], len, start, 0);
    relativeArg(args[2], len, end, len);

    // Every conversion above can run user code that shrank the window;
    // 23.2.3.8 steps 9-12 validate the view again and re-read the length, and
    // the maintained field IS that re-read.
    if (!requireTypedArray(self.get(), "fill")) return Value::fromUndefined().rawBits();
    auto* view = self.get().asObject<TypedArrayHeader>();
    end = std::min(end, view->length);
    fillConvertedSlice(view, start, end, big, bits, value);
    return self.get().rawBits();
}

uint64_t taCopyWithin(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireTypedArray(self.get(), "copyWithin")) return Value::fromUndefined().rawBits();

    const uint32_t len = lengthOf(self.get());
    uint32_t to = 0;
    uint32_t from = 0;
    uint32_t final = len;
    relativeArg(args[0], len, to, 0);
    relativeArg(args[1], len, from, 0);
    relativeArg(args[2], len, final, len);

    uint32_t count = final > from ? std::min(final - from, len - to) : 0;
    if (count == 0) return self.get().rawBits();

    if (!requireTypedArray(self.get(), "copyWithin")) return Value::fromUndefined().rawBits();
    auto* view = self.get().asObject<TypedArrayHeader>();
    if (from >= view->length || to >= view->length) return self.get().rawBits();
    count = std::min({count, view->length - from, view->length - to});
    const size_t bpe = view->bytesPerElement();
    uint8_t* dst = view->bytes() + static_cast<size_t>(to) * bpe;
    const uint8_t* src = view->bytes() + static_cast<size_t>(from) * bpe;
    std::memmove(dst, src, count * bpe);
    return self.get().rawBits();
}

uint64_t taReverse(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!requireTypedArray(self.get(), "reverse")) return Value::fromUndefined().rawBits();

    const uint32_t len = lengthOf(self.get());
    auto* view = self.get().asObject<TypedArrayHeader>();
    if (isBigIntElementKind(view->elementKind())) {
        for (uint32_t i = 0, j = len; i + 1 < j; ++i, --j) {
            const uint64_t vi = view->rawBits64(i);
            view->setRawBits64(i, view->rawBits64(j - 1));
            view->setRawBits64(j - 1, vi);
        }
        return self.get().rawBits();
    }
    for (uint32_t i = 0, j = len; i + 1 < j; ++i, --j) {
        double vi = view->get(i);
        double vj = view->get(j - 1);
        view->set(i, vj);
        view->set(j - 1, vi);
    }
    return self.get().rawBits();
}

uint64_t taSort(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireTypedArray(self.get(), "sort")) return Value::fromUndefined().rawBits();
    Rooted<Value> compareFn{args[0]};
    if (!compareFn.get().isUndefined() && !isCallable(compareFn.get())) {
        return rtThrowTypeError("The comparison function must be either a function or undefined")
            .rawBits();
    }

    const uint32_t len = lengthOf(self.get());
    if (isBigIntView(self.get())) {
        // Staged as the stored eight bytes — plain C++ memory the comparator's
        // allocations cannot move — and materialised as BigInt VALUES only for
        // the comparator's arguments. 23.2.4.7 orders BigInt elements by
        // mathematical value: the signed reading for BigInt64, the unsigned
        // for BigUint64, and the same eight bytes sort differently under the
        // two, which is why the kind is consulted and not just the width.
        const bool isSigned = kindOf(self.get()) == ElementKind::BigInt64;
        std::vector<uint64_t> elements(len);
        for (uint32_t i = 0; i < len; ++i) elements[i] = bitsOf(self.get(), i);

        if (compareFn.get().isUndefined()) {
            if (isSigned) {
                std::sort(elements.begin(), elements.end(), [](uint64_t a, uint64_t b) {
                    return static_cast<int64_t>(a) < static_cast<int64_t>(b);
                });
            } else {
                std::sort(elements.begin(), elements.end());
            }
        } else {
            std::stable_sort(elements.begin(), elements.end(), [&](uint64_t a, uint64_t b) {
                Rooted<Value> av{rtBigIntFromRawBits64(a, isSigned)};
                Rooted<Value> bv{rtBigIntFromRawBits64(b, isSigned)};
                Value block[2] = {av.get(), bv.get()};
                Value res(bronze_dynamic_call(compareFn.get().rawBits(),
                                              BRONZE_ABI_UNDEFINED_BITS, 2,
                                              reinterpret_cast<const uint64_t*>(block)));
                const double v = rtToNumber(res);
                return !std::isnan(v) && v < 0;
            });
        }

        auto* view = self.get().asObject<TypedArrayHeader>();
        // The comparator can shrink the window; writes past the live length
        // are the discards 10.4.5.16 makes them.
        const uint32_t writable = std::min(len, view->length);
        for (uint32_t i = 0; i < writable; ++i) view->setRawBits64(i, elements[i]);
        return self.get().rawBits();
    }
    std::vector<double> elements(len);
    for (uint32_t i = 0; i < len; ++i) elements[i] = elemOf(self.get(), i);

    if (compareFn.get().isUndefined()) {
        std::sort(elements.begin(), elements.end(), [](double a, double b) {
            if (std::isnan(a)) return false;
            if (std::isnan(b)) return true;
            if (a == 0.0 && b == 0.0) {
                return std::signbit(a) && !std::signbit(b);
            }
            return a < b;
        });
    } else {
        // Stable sort with custom comparator
        std::stable_sort(elements.begin(), elements.end(), [&](double a, double b) {
            if (std::isnan(a) && std::isnan(b)) return false;
            if (std::isnan(a)) return false;
            if (std::isnan(b)) return true;
            Value block[2] = {Value::fromDouble(a), Value::fromDouble(b)};
            Value res(bronze_dynamic_call(compareFn.get().rawBits(), BRONZE_ABI_UNDEFINED_BITS, 2,
                                          reinterpret_cast<const uint64_t*>(block)));
            const double v = rtToNumber(res);
            return !std::isnan(v) && v < 0;
        });
    }

    auto* view = self.get().asObject<TypedArrayHeader>();
    const uint32_t writable = std::min(len, view->length);
    for (uint32_t i = 0; i < writable; ++i) view->set(i, elements[i]);
    return self.get().rawBits();
}

uint64_t taJoin(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireTypedArray(self.get(), "join")) return Value::fromUndefined().rawBits();

    const uint32_t len = lengthOf(self.get());
    std::string sep = ",";
    if (args.count() > 0 && !args[0].isUndefined()) {
        Rooted<Value> sepVal{rtValueToString(args[0])};
        sep = rtUtf8Chars(sepVal.get().asString<StringHeader>());
    }

    std::string out;
    char buf[64];
    // ToString of a BigInt element is its decimal digits with no `n` — and the
    // eight stored bytes fit a machine integer, so the digits come straight
    // from them with no BigInt value ever built.
    const bool big = isBigIntView(self.get());
    const bool isSigned = big && kindOf(self.get()) == ElementKind::BigInt64;
    for (uint32_t i = 0; i < len; ++i) {
        if (i > 0) out += sep;
        if (i >= lengthOf(self.get())) continue;
        if (big) {
            out += rtBigIntDecimalOfRawBits64(bitsOf(self.get(), i), isSigned);
        } else {
            size_t n = formatJsNumber(elemOf(self.get(), i), buf);
            out.append(buf, n);
        }
    }
    return rtMakeString(out).rawBits();
}

uint64_t taToReversed(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!requireTypedArray(self.get(), "toReversed")) return Value::fromUndefined().rawBits();

    const uint32_t len = lengthOf(self.get());
    Rooted<Value> out{newViewLike(self.get(), len)};
    // Element bytes move as bytes, kind-agnostic — the only road a BigInt
    // element has. Nothing between the allocation and the loop runs user code
    // or allocates, so the two raw pointers stay true.
    auto* src = self.get().asObject<TypedArrayHeader>();
    auto* dst = out.get().asObject<TypedArrayHeader>();
    const uint32_t bpe = src->bytesPerElement();
    for (uint32_t i = 0; i < len; ++i) {
        std::memcpy(dst->bytes() + static_cast<size_t>(i) * bpe,
                    src->bytes() + static_cast<size_t>(len - 1 - i) * bpe, bpe);
    }
    return out.get().rawBits();
}

uint64_t taToSorted(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireTypedArray(self.get(), "toSorted")) return Value::fromUndefined().rawBits();

    const uint32_t len = lengthOf(self.get());
    Rooted<Value> out{newViewLike(self.get(), len)};
    {
        auto* src = self.get().asObject<TypedArrayHeader>();
        auto* dst = out.get().asObject<TypedArrayHeader>();
        std::memcpy(dst->bytes(), src->bytes(),
                    static_cast<size_t>(len) * src->bytesPerElement());
    }
    uint64_t cmp = args[0].rawBits();
    taSort(env, out.get().rawBits(), 1, &cmp);
    return out.get().rawBits();
}

uint64_t taWith(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireTypedArray(self.get(), "with")) return Value::fromUndefined().rawBits();

    const uint32_t len = lengthOf(self.get());
    double rel = toInteger(rtToNumber(args[0]));
    double k = rel >= 0 ? rel : static_cast<double>(len) + rel;
    // 23.2.3.36 converts the VALUE (step 6) before it judges the index (step
    // 7), so a throwing conversion wins over the RangeError — ToBigInt for a
    // BigInt view, ToNumber for the rest.
    const bool big = isBigIntView(self.get());
    uint64_t bits = 0;
    double val = 0;
    if (big) {
        if (!rtBigIntToRawBits64(args[1], bits)) return Value::fromUndefined().rawBits();
    } else {
        val = rtToNumber(args[1]);
    }
    // Step 9, IsValidIntegerIndex: the view as the conversions left it.
    if (k < 0 || k >= static_cast<double>(lengthOf(self.get()))) {
        return rtThrowRangeError("Invalid index").rawBits();
    }
    if (big && lengthOf(self.get()) < len) {
        return rtThrowTypeError("Cannot convert undefined to a BigInt").rawBits();
    }

    Rooted<Value> out{newViewLike(self.get(), len)};
    auto* src = self.get().asObject<TypedArrayHeader>();
    auto* dst = out.get().asObject<TypedArrayHeader>();
    // The conversions can shrink the source's window: what is past its end now
    // reads as undefined, a NaN in a Number view. And they can grow it, when
    // the index can be one the copy does not have.
    const uint32_t copyable = std::min(len, src->length);
    std::memcpy(dst->bytes(), src->bytes(),
                static_cast<size_t>(copyable) * src->bytesPerElement());
    for (uint32_t i = copyable; i < len; ++i) dst->set(i, std::numeric_limits<double>::quiet_NaN());
    if (k >= static_cast<double>(len)) return out.get().rawBits();
    if (big) {
        dst->setRawBits64(static_cast<uint32_t>(k), bits);
    } else {
        dst->set(static_cast<uint32_t>(k), val);
    }
    return out.get().rawBits();
}

uint64_t taAt(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireTypedArray(self.get(), "at")) return Value::fromUndefined().rawBits();

    const uint32_t len = lengthOf(self.get());
    double rel = toInteger(rtToNumber(args[0]));
    double k = rel >= 0 ? rel : static_cast<double>(len) + rel;
    if (k < 0 || k >= static_cast<double>(len)) {
        return Value::fromUndefined().rawBits();
    }
    return rtTypedArrayElement(self.get(), static_cast<uint32_t>(k)).rawBits();
}

namespace {

// The padding arity and, beside it, 23.2.3's `length` for each member.
using Method = NativeMethod;

const Method kMethods[] = {
    {"at", taAt, 1, 1},
    {"copyWithin", taCopyWithin, 0, 2},
    {"entries", taEntries, 0, 0},
    {"every", taEvery, 1, 1},
    {"fill", taFill, 0, 1},
    {"filter", taFilter, 1, 1},
    {"find", taFind, 1, 1},
    {"findIndex", taFindIndex, 1, 1},
    {"findLast", taFindLast, 1, 1},
    {"findLastIndex", taFindLastIndex, 1, 1},
    {"forEach", taForEach, 1, 1},
    {"includes", taIncludes, 1, 1},
    {"indexOf", taIndexOf, 1, 1},
    {"join", taJoin, 0, 1},
    {"keys", taKeys, 0, 0},
    {"lastIndexOf", taLastIndexOf, 1, 1},
    {"map", taMap, 1, 1},
    {"reduce", taReduce, 0, 1},
    {"reduceRight", taReduceRight, 0, 1},
    {"reverse", taReverse, 0, 0},
    {"set", taSet, 0, 1},
    {"slice", taSlice, 0, 2},
    {"some", taSome, 1, 1},
    {"sort", taSort, 0, 1},
    {"subarray", taSubarray, 0, 2},
    {"toReversed", taToReversed, 0, 0},
    {"toSorted", taToSorted, 0, 1},
    // 23.2.3.32: the SAME function object as `Array.prototype.toString`,
    // which the code-pointer interning gives.
    {"toString", rtArrayToStringBuiltin, 0, 0},
    {"values", taValues, 0, 0},
    {"with", taWith, 2, 2},
};

}  // namespace

const NativeMethod* rtTypedArrayMethodTable(size_t& count) {
    count = std::size(kMethods);
    return kMethods;
}

}  // namespace bronze::runtime
