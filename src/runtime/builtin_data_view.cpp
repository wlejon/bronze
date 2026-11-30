// The JS surface of `DataView` (ECMA-262 25.3): the constructor and its
// validation ladder, the three slot accessors, and the sixteen accessors that
// read and write one number at a byte offset. The representation — the header
// and its GC rule — is in typed_array.{h,cpp}, beside the ArrayBuffer it
// windows.
//
// The seam that shapes this file, and the reason DataView is not a tenth
// ElementKind: a %TypedArray% access is `base + index * width`, with the width
// and the byte order both fixed by the view. Here the width is chosen by the
// METHOD and the byte order by an argument, so neither is a property of the
// object — `getFloat32(1, true)` is unaligned by design and little-endian by
// request, and nothing in 25.3 has an alignment requirement at all.
//
// The other rule this whole file turns on: `isLittleEndian` DEFAULTS TO FALSE.
// DataView is the one place in the language whose byte order is not the
// platform's, so the bytes are assembled by explicit shifting below and never
// by copying a native integer — a `memcpy` of a `uint16_t` would be right on
// this machine, wrong on the other kind, and identical to read either way.

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string>

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_tls.h"
#include "runtime/bigint.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/native_base.h"
#include "runtime/native_fast.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/tls_block.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

bool isBuffer(Value v) {
    return v.isObject() && v.asObject<HeapObjectHeader>()->flags == ArrayBufferHeader::kFlags;
}

bool isDataView(Value v) {
    return v.isObject() && v.asObject<HeapObjectHeader>()->flags == DataViewHeader::kFlags;
}

// ---- the byte order (25.3.1.3 GetValueFromBuffer / 25.3.1.4 SetValueInBuffer)
//
// The two functions the host's endianness must not reach. They index the bytes
// of the buffer explicitly and move them through an integer register one shift
// at a time, so the ONLY thing that decides which end goes first is the
// `littleEndian` argument. There is no `uint16_t*` and no `memcpy` of a native
// integer anywhere in this file, because both of those spell "whatever this
// machine does" and 25.3's default is big-endian regardless of the machine.

uint64_t readRawBytes(const uint8_t* p, uint32_t count, bool littleEndian) noexcept {
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && \
    (defined(__GNUC__) || defined(__clang__))
    if (count == 1) return p[0];
    if (count == 2) {
        uint16_t v;
        std::memcpy(&v, p, 2);
        return littleEndian ? v : __builtin_bswap16(v);
    }
    if (count == 4) {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return littleEndian ? v : __builtin_bswap32(v);
    }
    if (count == 8) {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return littleEndian ? v : __builtin_bswap64(v);
    }
#endif
    uint64_t bits = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t at = littleEndian ? count - 1 - i : i;
        bits = (bits << 8) | static_cast<uint64_t>(p[at]);
    }
    return bits;
}

void writeRawBytes(uint8_t* p, uint32_t count, bool littleEndian, uint64_t bits) noexcept {
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && \
    (defined(__GNUC__) || defined(__clang__))
    if (count == 1) {
        p[0] = static_cast<uint8_t>(bits);
        return;
    }
    if (count == 2) {
        uint16_t v = static_cast<uint16_t>(bits);
        if (!littleEndian) v = __builtin_bswap16(v);
        std::memcpy(p, &v, 2);
        return;
    }
    if (count == 4) {
        uint32_t v = static_cast<uint32_t>(bits);
        if (!littleEndian) v = __builtin_bswap32(v);
        std::memcpy(p, &v, 4);
        return;
    }
    if (count == 8) {
        uint64_t v = bits;
        if (!littleEndian) v = __builtin_bswap64(v);
        std::memcpy(p, &v, 8);
        return;
    }
#endif
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t at = littleEndian ? i : count - 1 - i;
        p[at] = static_cast<uint8_t>(bits & 0xFFu);
        bits >>= 8;
    }
}

// ---- 25.3.1.5 NumericToRawBytes / 25.3.1.6 RawBytesToNumeric -----------------
//
// The value <-> bit-pattern half, with no byte order in it at all: these two
// speak in an integer whose bit N means bit N of the IEEE-754 or two's
// -complement encoding, and the functions above are the only place that decides
// which byte of memory holds which eight of those bits.
//
// `bit_cast` is what carries a float to its encoding. It is not a byte-order
// decision: it names the object representation of the two types as one, and
// every platform that has IEEE-754 floats at all agrees on which bit is the
// sign. The byte order of that representation never escapes, because the value
// leaves here as an integer.

// The canonical quiet NaN of each width. 25.3.1.5 step 1 allows any NaN
// encoding ("an implementation-defined choice"), which is exactly the freedom
// the deterministic-output rule forbids bronze from taking twice: `(float)NaN`
// is a compiler's choice of payload, so the pattern is written here instead.
constexpr uint32_t kQuietNaN32 = 0x7FC00000u;
constexpr uint64_t kQuietNaN64 = 0x7FF8000000000000ull;

uint64_t numericToRawBits(ElementKind kind, double value) noexcept {
    // binary16 is typed_array.cpp's conversion — computed from the double,
    // round-half-to-even, NaN already canonical — so the two stores agree.
    if (kind == ElementKind::Float16) return doubleToFloat16Bits(value);
    if (kind == ElementKind::Float32) {
        const float narrowed = static_cast<float>(value);
        if (std::isnan(narrowed)) return kQuietNaN32;
        return std::bit_cast<uint32_t>(narrowed);
    }
    if (kind == ElementKind::Float64) {
        if (std::isnan(value)) return kQuietNaN64;
        return std::bit_cast<uint64_t>(value);
    }
    // Table 70's conversion operation for the integer types is ToInt8 ..
    // ToUint32, which is what a store to the matching typed array performs —
    // so it is the same function, and the two cannot disagree about what 1e40
    // narrows to.
    double integer = convertForStore(kind, value);
    const uint32_t bits = elementKindInfo(kind).bytesPerElement * 8;
    // A signed result arrives in [-2^(n-1), 2^(n-1)-1]; its two's-complement
    // pattern is the same number modulo 2^n.
    if (integer < 0.0) integer += std::ldexp(1.0, static_cast<int>(bits));
    return static_cast<uint64_t>(integer);
}

double rawBitsToNumeric(ElementKind kind, uint64_t bits) noexcept {
    switch (kind) {
        case ElementKind::Int8: return static_cast<int8_t>(static_cast<uint8_t>(bits));
        case ElementKind::Uint8: return static_cast<uint8_t>(bits);
        case ElementKind::Int16: return static_cast<int16_t>(static_cast<uint16_t>(bits));
        case ElementKind::Uint16: return static_cast<uint16_t>(bits);
        case ElementKind::Int32: return static_cast<int32_t>(static_cast<uint32_t>(bits));
        case ElementKind::Uint32: return static_cast<uint32_t>(bits);
        case ElementKind::Float16: return float16BitsToDouble(static_cast<uint16_t>(bits));
        case ElementKind::Float32:
            return static_cast<double>(std::bit_cast<float>(static_cast<uint32_t>(bits)));
        case ElementKind::Float64: return std::bit_cast<double>(bits);
        case ElementKind::Uint8Clamped:
        // The two BigInt kinds carry their value as a BigInt, not a double —
        // they have their own accessor bodies (dvGetBig/dvSetBig) and must
        // never reach this codec.
        case ElementKind::BigInt64:
        case ElementKind::BigUint64:
        case ElementKind::Count: break;
    }
    // Table 70 has no clamped entry: clamping is a rule about STORING to a
    // Uint8ClampedArray element, and no DataView accessor names it.
    fatal("internal: a DataView access with an element type outside table 70");
}

// ---- the validation ladder --------------------------------------------------

// 7.1.22 ToIndex, in the one spelling every clause of 25.3 that takes a byte
// position uses. It truncates rather than rejecting a fraction — `getUint8(1.9)`
// reads byte 1 — and it is a RangeError, never a TypeError, for a negative
// value or one past 2^53-1.
//
// The RangeError is thrown; it answers true when it returns.
bool toIndex(Value v, const char* what, uint32_t& out) {
    if (v.isUndefined()) {
        out = 0;
        return true;
    }
    const double n = rtToNumber(v);
    // ToIntegerOrInfinity: NaN and both zeroes become +0, everything finite
    // truncates towards zero, and the infinities pass through to be rejected.
    double integer = std::isnan(n) ? 0.0 : std::trunc(n);
    if (integer == 0.0) integer = 0.0;  // normalise -0
    if (integer < 0.0 || integer > 9007199254740991.0) {
        rtThrowRangeError(what);
        return false;
    }
    // Every buffer bronze will allocate is under kMaxByteLength (typed_array.h
    // says why the cap is not a comfort), so an index above it cannot be in
    // range for any view and the narrowing below would wrap. Reported as the
    // out-of-range it is rather than as an overflow.
    if (integer > static_cast<double>(kMaxByteLength)) {
        rtThrowRangeError(what);
        return false;
    }
    out = static_cast<uint32_t>(integer);
    return true;
}

// The message both index failures share. 25.3.1.1 step 3 (ToIndex) and step 9
// (the bounds test) are two RangeErrors about the same thing — a byte position
// this view does not have — and a program that catches one catches the other.
constexpr const char* kOutOfBounds = "Offset is outside the bounds of the DataView";

// 25.3.1.1 GetViewValue steps 1..2 / 25.3.1.2 SetViewValue steps 1..2:
// RequireInternalSlot([[DataView]]). A TypeError, so that a detached
// `const g = view.getUint16; g(0)` names what it is rather than reading whatever
// `this` happened to be.
bool requireDataView(Value v, const char* method) {
    // A view a derived constructor's body reached BEFORE its `super()` ran
    // has no buffer yet (runtime/native_base.h): the language makes `this`
    // a ReferenceError there, and a member read off it is refused here
    // rather than answered from a window that does not exist.
    if (isDataView(v) && v.asObject<DataViewHeader>()->buffer.isObject()) return true;
    rtThrowTypeError(std::string("DataView.prototype.") + method +
                     " called on a value that is not a DataView");
    return false;
}

// 25.3.1.1 GetViewValue.
Value getViewValue(Rooted<Value>& self, Value requestIndex, Value littleEndianArg,
                   ElementKind kind) {
    // Step 1's ToIndex is 7.1.4 under a different name, so `getInt32(obj)` runs
    // a user `valueOf` — which allocates and moves the OTHER argument. The
    // caller's `RootedArgs` roots its own slots, but the copies handed here are
    // ordinary locals the collector cannot see, so they get roots of their own.
    Rooted<Value> endianRoot{littleEndianArg};
    uint32_t getIndex = 0;
    if (!toIndex(requestIndex, kOutOfBounds, getIndex)) return Value::fromUndefined();
    // Step 4 is ToBoolean, not a strict test: `getUint16(0, 1)` is
    // little-endian, and an omitted argument is `undefined`, which is false —
    // which is the whole of "defaults to big-endian".
    const bool littleEndian = bronze_truthy(endianRoot.get().rawBits());
    const uint32_t elementSize = elementKindInfo(kind).bytesPerElement;

    // Derived after the last thing that could allocate, and used before the
    // next: `bytes()` names memory the collector moves.
    auto* view = self.get().asObject<DataViewHeader>();
    // 25.3.1.1 step 6, and it is a TypeError where the test below is a
    // RangeError: a window whose buffer was transferred or shrunk away has no
    // bytes AT ANY index, and reading its old ones would be the stale-read
    // bug. Asked after ToIndex, whose `valueOf` is exactly what can detach.
    if (view->isOutOfBounds()) {
        return rtThrowTypeError("DataView is out of bounds of its ArrayBuffer");
    }
    if (static_cast<uint64_t>(getIndex) + elementSize > view->trackedByteLength()) {
        return rtThrowRangeError(kOutOfBounds);
    }
    const uint64_t bits = readRawBytes(view->bytes() + getIndex, elementSize, littleEndian);
    return Value::fromDouble(rawBitsToNumeric(kind, bits));
}

// 25.3.1.2 SetViewValue.
Value setViewValue(Rooted<Value>& self, Value requestIndex, Value littleEndianArg, ElementKind kind,
                   Value value) {
    // Rooted for the reason getViewValue's are, and with one more operand at
    // risk: `setInt32(objA, objB)` runs two conversions, and the first can move
    // what the second is about to read.
    Rooted<Value> endianRoot{littleEndianArg};
    Rooted<Value> valueRoot{value};
    uint32_t getIndex = 0;
    if (!toIndex(requestIndex, kOutOfBounds, getIndex)) return Value::fromUndefined();
    // Step 4 runs ToNumber BEFORE the bounds test of step 11, so a `set` past
    // the end of the view still converts its value first — and a conversion
    // that throws is what such a call reports, not the RangeError.
    const double num = rtToNumber(valueRoot.get());
    const bool littleEndian = bronze_truthy(endianRoot.get().rawBits());
    const uint32_t elementSize = elementKindInfo(kind).bytesPerElement;

    auto* view = self.get().asObject<DataViewHeader>();
    // 25.3.1.2 step 6: after BOTH conversions — so a `valueOf` that transfers
    // the buffer turns this store into the TypeError, never a write into the
    // detached buffer's old bytes.
    if (view->isOutOfBounds()) {
        return rtThrowTypeError("DataView is out of bounds of its ArrayBuffer");
    }
    if (static_cast<uint64_t>(getIndex) + elementSize > view->trackedByteLength()) {
        return rtThrowRangeError(kOutOfBounds);
    }
    writeRawBytes(view->bytes() + getIndex, elementSize, littleEndian,
                  numericToRawBits(kind, num));
    return Value::fromUndefined();
}

// ---- the four 64-bit accessors (25.3.4.5, .6, .19, .20) ---------------------
//
// They are not `dvGet<K>`/`dvSet<K>` instantiations because their VALUE is a
// BigInt: `ElementKind` has no 64-bit integer member, and the number half of
// this file speaks in doubles, which cannot carry 2^63 - 1. What they share
// with the sixteen above is everything else — the same ToIndex, the same
// bounds test, the same explicit byte order.

Value getBigViewValue(Rooted<Value>& self, Value requestIndex, Value littleEndianArg,
                      bool isSigned) {
    Rooted<Value> endianRoot{littleEndianArg};
    uint32_t getIndex = 0;
    if (!toIndex(requestIndex, kOutOfBounds, getIndex)) return Value::fromUndefined();
    const bool littleEndian = bronze_truthy(endianRoot.get().rawBits());
    auto* view = self.get().asObject<DataViewHeader>();
    // getViewValue's TypeError, on the same terms (25.3.1.1 step 6).
    if (view->isOutOfBounds()) {
        return rtThrowTypeError("DataView is out of bounds of its ArrayBuffer");
    }
    if (static_cast<uint64_t>(getIndex) + 8 > view->trackedByteLength()) {
        return rtThrowRangeError(kOutOfBounds);
    }
    const uint64_t bits = readRawBytes(view->bytes() + getIndex, 8, littleEndian);
    // The read is finished before this allocates, which is what lets the raw
    // `view` pointer above be used and then dropped. The conversion is
    // bigint.h's, shared with the BigInt64Array element path so that the two
    // cannot disagree about a sign bit.
    return rtBigIntFromRawBits64(bits, isSigned);
}

Value setBigViewValue(Rooted<Value>& self, Value requestIndex, Value littleEndianArg,
                      Value value, bool isSigned) {
    Rooted<Value> endianRoot{littleEndianArg};
    Rooted<Value> valueRoot{value};
    uint32_t getIndex = 0;
    if (!toIndex(requestIndex, kOutOfBounds, getIndex)) return Value::fromUndefined();
    // Step 4 is ToBigInt and it runs BEFORE the bounds test, exactly as the
    // number accessors' ToNumber does — so a `set` past the end of the view
    // still refuses a Number argument first. The conversion and the modulo-2^64
    // wrap are bigint.h's, shared with the BigInt64Array element path.
    uint64_t bits = 0;
    if (!rtBigIntToRawBits64(valueRoot.get(), bits)) return Value::fromUndefined();
    (void)isSigned;  // the stored bits are the same 64 either way

    const bool littleEndian = bronze_truthy(endianRoot.get().rawBits());
    auto* view = self.get().asObject<DataViewHeader>();
    // setViewValue's TypeError, on the same terms: the ToBigInt above may
    // itself have transferred the buffer (25.3.1.2 step 6 runs after it).
    if (view->isOutOfBounds()) {
        return rtThrowTypeError("DataView is out of bounds of its ArrayBuffer");
    }
    if (static_cast<uint64_t>(getIndex) + 8 > view->trackedByteLength()) {
        return rtThrowRangeError(kOutOfBounds);
    }
    writeRawBytes(view->bytes() + getIndex, 8, littleEndian, bits);
    return Value::fromUndefined();
}

template <bool Signed>
uint64_t dvGetBig(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireDataView(self.get(), Signed ? "getBigInt64" : "getBigUint64")) {
        return Value::fromUndefined().rawBits();
    }
    return getBigViewValue(self, args[0], args[1], Signed).rawBits();
}

template <bool Signed>
uint64_t dvSetBig(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireDataView(self.get(), Signed ? "setBigInt64" : "setBigUint64")) {
        return Value::fromUndefined().rawBits();
    }
    return setBigViewValue(self, args[0], args[2], args[1], Signed).rawBits();
}

// ---- the accessors ----------------------------------------------------------
//
// The name each accessor answers to, derived from the element type rather than
// passed in, so a method cannot come to be named after a different width than
// the one it reads. Declared here and defined below because the templates that
// use it are the reason it exists.
const char* accessorName(ElementKind kind, bool isGet) noexcept;

//
// Sixteen instantiations, so sixteen distinct code pointers, so sixteen
// distinct interned function objects — `bronze_function_singleton` interns on
// the code pointer, so a single function taking the element type as data would
// make `view.getUint8 === view.getFloat64` true.

inline bool fastViewOffsetAndEndian(uint32_t argc, const uint64_t* argv, uint32_t endianIdx,
                                    uint32_t& outIndex, bool& outLittleEndian) noexcept {
    if (argc == 0) {
        outIndex = 0;
        outLittleEndian = false;
        return true;
    }
    const Value idxVal(argv[0]);
    if (idxVal.isInt32()) {
        const int32_t v = static_cast<int32_t>(static_cast<uint32_t>(idxVal.payload()));
        if (v < 0) return false;
        outIndex = static_cast<uint32_t>(v);
    } else if (idxVal.isNumber()) {
        const double d = idxVal.asNumber();
        if (!(d >= 0.0 && d <= static_cast<double>(kMaxByteLength))) return false;
        outIndex = static_cast<uint32_t>(d);
    } else if (idxVal.isUndefined()) {
        outIndex = 0;
    } else {
        return false;
    }
    if (argc <= endianIdx) {
        outLittleEndian = false;
        return true;
    }
    const Value leVal(argv[endianIdx]);
    if (leVal.isUndefined() || leVal.isNull()) {
        outLittleEndian = false;
        return true;
    }
    if (leVal.isBool()) {
        outLittleEndian = leVal.asBool();
        return true;
    }
    if (leVal.isInt32()) {
        outLittleEndian = static_cast<uint32_t>(leVal.payload()) != 0;
        return true;
    }
    if (leVal.isNumber()) {
        const double d = leVal.asNumber();
        outLittleEndian = (d != 0.0 && !std::isnan(d));
        return true;
    }
    return false;
}

template <ElementKind K>
uint64_t dvGet(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    if (isDataView(Value(thisBits))) {
        auto* view = Value(thisBits).asObject<DataViewHeader>();
        uint32_t getIndex = 0;
        bool littleEndian = false;
        if (view->buffer.isObject() && !view->isOutOfBounds() &&
            fastViewOffsetAndEndian(argc, argv, 1, getIndex, littleEndian)) {
            const uint32_t elementSize = elementKindInfo(K).bytesPerElement;
            if (static_cast<uint64_t>(getIndex) + elementSize <= view->trackedByteLength()) {
                const uint64_t bits = readRawBytes(view->bytes() + getIndex, elementSize, littleEndian);
                return Value::fromDouble(rawBitsToNumeric(K, bits)).rawBits();
            }
        }
    }
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireDataView(self.get(), accessorName(K, /*isGet=*/true))) {
        return Value::fromUndefined().rawBits();
    }
    return getViewValue(self, args[0], args[1], K).rawBits();
}

template <ElementKind K>
uint64_t dvSet(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    if (argc >= 2 && isDataView(Value(thisBits))) {
        const Value val(argv[1]);
        if (val.isNumber() || val.isInt32()) {
            auto* view = Value(thisBits).asObject<DataViewHeader>();
            uint32_t setIndex = 0;
            bool littleEndian = false;
            if (view->buffer.isObject() && !view->isOutOfBounds() &&
                fastViewOffsetAndEndian(argc, argv, 2, setIndex, littleEndian)) {
                const uint32_t elementSize = elementKindInfo(K).bytesPerElement;
                if (static_cast<uint64_t>(setIndex) + elementSize <= view->trackedByteLength()) {
                    const double num = val.isInt32()
                                           ? static_cast<double>(static_cast<int32_t>(static_cast<uint32_t>(val.payload())))
                                           : val.asNumber();
                    writeRawBytes(view->bytes() + setIndex, elementSize, littleEndian,
                                  numericToRawBits(K, num));
                    return Value::fromUndefined().rawBits();
                }
            }
        }
    }
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireDataView(self.get(), accessorName(K, /*isGet=*/false))) {
        return Value::fromUndefined().rawBits();
    }
    return setViewValue(self, args[0], args[2], K, args[1]).rawBits();
}

inline bool fastSingleOffset(uint64_t offsetBits, uint32_t& outIndex) noexcept {
    const Value idxVal(offsetBits);
    if (idxVal.isNumber()) {
        const double d = idxVal.asNumber();
        if (!(d >= 0.0 && d <= static_cast<double>(kMaxByteLength))) return false;
        outIndex = static_cast<uint32_t>(d);
        return true;
    }
    if (idxVal.isInt32()) {
        const int32_t v = static_cast<int32_t>(static_cast<uint32_t>(idxVal.payload()));
        if (v < 0) return false;
        outIndex = static_cast<uint32_t>(v);
        return true;
    }
    if (idxVal.isUndefined()) {
        outIndex = 0;
        return true;
    }
    return false;
}

inline bool fastSingleEndian(uint64_t endianBits, bool& outLittleEndian) noexcept {
    if (endianBits == BRONZE_ABI_UNDEFINED_BITS || endianBits == BRONZE_ABI_FALSE_BITS ||
        endianBits == BRONZE_ABI_NULL_BITS) {
        outLittleEndian = false;
        return true;
    }
    if (endianBits == BRONZE_ABI_TRUE_BITS) {
        outLittleEndian = true;
        return true;
    }
    const Value leVal(endianBits);
    if (leVal.isInt32()) {
        outLittleEndian = static_cast<uint32_t>(leVal.payload()) != 0;
        return true;
    }
    if (leVal.isNumber()) {
        const double d = leVal.asNumber();
        outLittleEndian = (d != 0.0 && !std::isnan(d));
        return true;
    }
    return false;
}

template <ElementKind K>
#if defined(__GNUC__) || defined(__clang__)
[[gnu::noinline]]
#endif
uint64_t dvGetFastSlow(uint64_t thisBits, uint64_t offsetBits, uint64_t endianBits) {
    const uint64_t argv[2] = {offsetBits, endianBits};
    return dvGet<K>(0, thisBits, 2, argv);
}

template <ElementKind K>
inline uint64_t dvGetFast(uint64_t thisBits, uint64_t offsetBits, uint64_t endianBits) {
    uint32_t idx = 0;
    bool littleEndian = false;
    auto* view = Value(thisBits).asObject<DataViewHeader>();
    if (view->buffer.isObject() && !view->isAutoLength() && fastSingleOffset(offsetBits, idx) &&
        fastSingleEndian(endianBits, littleEndian)) {
        const auto* buf = view->buffer.asObject<const ArrayBufferHeader>();
        const uint32_t elementSize = elementKindInfo(K).bytesPerElement;
        if (!buf->isDetached() &&
            static_cast<uint64_t>(view->byteOffset) + view->byteLength <= buf->byteLength &&
            static_cast<uint64_t>(idx) + elementSize <= view->byteLength) {
            const uint64_t bits =
                readRawBytes(buf->data() + view->byteOffset + idx, elementSize, littleEndian);
            return Value::fromDouble(rawBitsToNumeric(K, bits)).rawBits();
        }
    }
    return dvGetFastSlow<K>(thisBits, offsetBits, endianBits);
}

template <ElementKind K>
#if defined(__GNUC__) || defined(__clang__)
[[gnu::noinline]]
#endif
uint64_t dvSetFastSlow(uint64_t thisBits, uint64_t offsetBits, uint64_t valBits, uint64_t endianBits) {
    const uint64_t argv[3] = {offsetBits, valBits, endianBits};
    return dvSet<K>(0, thisBits, 3, argv);
}

template <ElementKind K>
inline uint64_t dvSetFast(uint64_t thisBits, uint64_t offsetBits, uint64_t valBits, uint64_t endianBits) {
    const Value val(valBits);
    uint32_t idx = 0;
    bool littleEndian = false;
    auto* view = Value(thisBits).asObject<DataViewHeader>();
    if ((val.isNumber() || val.isInt32()) && view->buffer.isObject() && !view->isAutoLength() &&
        fastSingleOffset(offsetBits, idx) && fastSingleEndian(endianBits, littleEndian)) {
        auto* buf = view->buffer.asObject<ArrayBufferHeader>();
        const uint32_t elementSize = elementKindInfo(K).bytesPerElement;
        if (!buf->isDetached() &&
            static_cast<uint64_t>(view->byteOffset) + view->byteLength <= buf->byteLength &&
            static_cast<uint64_t>(idx) + elementSize <= view->byteLength) {
            const double num = val.isInt32()
                                   ? static_cast<double>(static_cast<int32_t>(static_cast<uint32_t>(val.payload())))
                                   : val.asNumber();
            writeRawBytes(buf->data() + view->byteOffset + idx, elementSize, littleEndian,
                          numericToRawBits(K, num));
            return Value::fromUndefined().rawBits();
        }
    }
    return dvSetFastSlow<K>(thisBits, offsetBits, valBits, endianBits);
}

// ---- the constructor (25.3.2.1) ---------------------------------------------

// Step 1 is OrdinaryCreateFromConstructor over NewTarget, and bronze performs
// it at the one allocation site every construction goes through
// (runtime/native_base.h): `receiver` is ALREADY the DataView this body has to
// fill, uninitialized, with the [[Prototype]] 10.1.14 derived — whether the
// program wrote `new DataView(buf)` or `new (class extends DataView)(buf)`.
uint64_t dataViewCtor(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> receiver{Value(thisBits)};
    if (!rtIsNativeConstructReceiver(receiver.get()) || !isDataView(receiver.get()) ||
        receiver.get().asObject<DataViewHeader>()->buffer.isObject()) {
        return rtThrowTypeError("Constructor DataView requires 'new'").rawBits();
    }
    // Step 2, RequireInternalSlot(buffer, [[ArrayBufferData]]): a TypeError,
    // and the one rung of this ladder that is not a RangeError. The difference
    // is the spec's and it is the ordinary one — a wrong KIND of argument is a
    // TypeError, a wrong VALUE of the right kind is a RangeError.
    if (!isBuffer(args[0])) {
        return rtThrowTypeError("First argument to DataView constructor must be an ArrayBuffer")
            .rawBits();
    }
    Rooted<Value> buffer{args[0]};

    // Step 3, ToIndex(byteOffset): RangeError for a negative offset or one past
    // 2^53-1, and a truncation for a fraction.
    uint32_t offset = 0;
    if (!toIndex(args[1], "Invalid DataView byte offset", offset)) {
        return Value::fromUndefined().rawBits();
    }
    // Step 4: a detached buffer is a TypeError, not a zero-length window that
    // every accessor would then refuse one call later. Asked AFTER ToIndex,
    // whose `valueOf` is exactly what can detach — and re-derived through the
    // root, because that same `valueOf` can allocate.
    if (buffer.get().asObject<ArrayBufferHeader>()->isDetached()) {
        return rtThrowTypeError("Cannot construct a DataView over a detached ArrayBuffer")
            .rawBits();
    }
    const uint32_t bufferLength = buffer.get().asObject<ArrayBufferHeader>()->byteLength;
    // Step 6: an offset the buffer does not reach. RangeError, and separate
    // from the step above because `-1` and `9` fail for different reasons.
    if (offset > bufferLength) {
        return rtThrowRangeError("Start offset " + std::to_string(offset) +
                                 " is outside the bounds of the buffer")
            .rawBits();
    }

    uint32_t byteLength = 0;
    if (args[2].isUndefined()) {
        // Step 8: an omitted length spans the rest of the buffer. There is no
        // divisibility condition to fail here, which is the plainest sign that
        // this object has no element width — a Float32Array over the same six
        // remaining bytes is a RangeError. Over a RESIZABLE buffer "the rest"
        // is a moving target, so the view is auto-length (25.3.2.1 step 10):
        // the header stores the sentinel and every access measures the buffer
        // as it is then.
        if (buffer.get().asObject<ArrayBufferHeader>()->isResizable()) {
            byteLength = DataViewHeader::kAutoByteLength;
        } else {
            byteLength = bufferLength - offset;
        }
    } else {
        // Step 9: ToIndex again, then the window must fit. The detach test
        // repeats after it for the reason it ran after the first ToIndex —
        // 25.3.2.1 re-checks (its step 12) because this conversion too can
        // run user code.
        if (!toIndex(args[2], "Invalid DataView length", byteLength)) {
            return Value::fromUndefined().rawBits();
        }
        if (buffer.get().asObject<ArrayBufferHeader>()->isDetached()) {
            return rtThrowTypeError("Cannot construct a DataView over a detached ArrayBuffer")
                .rawBits();
        }
        // Re-read, not `bufferLength`: the same user code that could detach
        // can `resize` instead, and 25.3.2.1 step 13 measures the buffer as
        // it is NOW — a window the shrink no longer admits is a RangeError
        // here, not a view born out of bounds.
        if (static_cast<uint64_t>(offset) + byteLength >
            buffer.get().asObject<ArrayBufferHeader>()->byteLength) {
            return rtThrowRangeError("Invalid DataView length").rawBits();
        }
    }
    receiver.get().asObject<DataViewHeader>()->initialize(buffer, offset, byteLength);
    return receiver.get().rawBits();
}

// ---- the three getters (25.3.4.1, .3, .4) ------------------------------------

// The view's own slots and not the buffer's: a windowed view reports the
// window. The two size getters THROW for a window its buffer left behind
// (25.3.4.3 step 5, 25.3.4.4 step 5) — deliberately unlike a typed array's,
// which answer 0 (23.2.4.2–.4) — while `buffer` always answers: the identity
// outlives the window.
uint64_t dvBufferGetter(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    const Value self{Value(thisBits)};
    if (!requireDataView(self, "buffer")) return Value::fromUndefined().rawBits();
    return self.asObject<DataViewHeader>()->buffer.rawBits();
}

uint64_t dvByteLengthGetter(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    const Value self{Value(thisBits)};
    if (!requireDataView(self, "byteLength")) return Value::fromUndefined().rawBits();
    const auto* view = self.asObject<DataViewHeader>();
    if (view->isOutOfBounds()) {
        return rtThrowTypeError("DataView is out of bounds of its ArrayBuffer").rawBits();
    }
    return Value::fromDouble(view->trackedByteLength()).rawBits();
}

uint64_t dvByteOffsetGetter(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    const Value self{Value(thisBits)};
    if (!requireDataView(self, "byteOffset")) return Value::fromUndefined().rawBits();
    const auto* view = self.asObject<DataViewHeader>();
    if (view->isOutOfBounds()) {
        return rtThrowTypeError("DataView is out of bounds of its ArrayBuffer").rawBits();
    }
    return Value::fromDouble(view->byteOffset).rawBits();
}

// ---- the accessors, defined on `DataView.prototype` ------------------------

// The padding arity IS the `length` 25.3.4 gives each method here: a getter
// takes (byteOffset [, littleEndian]) and a setter (byteOffset, value [,
// littleEndian]), and the optional flag is read as absent-or-falsy either way.
using Accessor = NativeMethod;

const Accessor kAccessors[] = {
    {"getInt8", dvGet<ElementKind::Int8>, 1, 1},
    {"getUint8", dvGet<ElementKind::Uint8>, 1, 1},
    {"getInt16", dvGet<ElementKind::Int16>, 1, 1},
    {"getUint16", dvGet<ElementKind::Uint16>, 1, 1},
    {"getInt32", dvGet<ElementKind::Int32>, 1, 1},
    {"getUint32", dvGet<ElementKind::Uint32>, 1, 1},
    {"getFloat32", dvGet<ElementKind::Float32>, 1, 1},
    {"getFloat64", dvGet<ElementKind::Float64>, 1, 1},
    {"setInt8", dvSet<ElementKind::Int8>, 2, 2},
    {"setUint8", dvSet<ElementKind::Uint8>, 2, 2},
    {"setInt16", dvSet<ElementKind::Int16>, 2, 2},
    {"setUint16", dvSet<ElementKind::Uint16>, 2, 2},
    {"setInt32", dvSet<ElementKind::Int32>, 2, 2},
    {"setUint32", dvSet<ElementKind::Uint32>, 2, 2},
    {"setFloat32", dvSet<ElementKind::Float32>, 2, 2},
    {"setFloat64", dvSet<ElementKind::Float64>, 2, 2},
    {"getBigInt64", dvGetBig<true>, 1, 1},
    {"getBigUint64", dvGetBig<false>, 1, 1},
    {"setBigInt64", dvSetBig<true>, 2, 2},
    {"setBigUint64", dvSetBig<false>, 2, 2},
    {"getFloat16", dvGet<ElementKind::Float16>, 1, 1},
    {"setFloat16", dvSet<ElementKind::Float16>, 2, 2},
};

const char* accessorName(ElementKind kind, bool isGet) noexcept {
    switch (kind) {
        case ElementKind::Int8: return isGet ? "getInt8" : "setInt8";
        case ElementKind::Uint8: return isGet ? "getUint8" : "setUint8";
        case ElementKind::Int16: return isGet ? "getInt16" : "setInt16";
        case ElementKind::Uint16: return isGet ? "getUint16" : "setUint16";
        case ElementKind::Int32: return isGet ? "getInt32" : "setInt32";
        case ElementKind::Uint32: return isGet ? "getUint32" : "setUint32";
        case ElementKind::Float16: return isGet ? "getFloat16" : "setFloat16";
        case ElementKind::Float32: return isGet ? "getFloat32" : "setFloat32";
        case ElementKind::Float64: return isGet ? "getFloat64" : "setFloat64";
        case ElementKind::Uint8Clamped:
        // Named by their own bodies (dvGetBig/dvSetBig), not this table.
        case ElementKind::BigInt64:
        case ElementKind::BigUint64:
        case ElementKind::Count: break;
    }
    fatal("internal: a DataView accessor named for an element type outside table 70");
}

// The intrinsic: `DataView`, `DataView.prototype` (25.3.4) and the instance
// shape every construction allocates from. Permanent roots; built on first
// use.
struct DataViewIntrinsics {
    Value ctor = Value::fromUndefined();
    Value proto = Value::fromUndefined();
    Shape* instanceShape = nullptr;
};

thread_local DataViewIntrinsics g_dataView;

void defineDataViewGetter(Rooted<Value>& proto, const char* name, bronze_fn_code code,
                          const char* getterName) {
    Rooted<Value> key{rtMakeString(name)};
    Rooted<Value> getter{rtNativeFunction(code, 0, getterName, 0)};
    Rooted<Value> setter{Value::fromUndefined()};
    ObjectHeader::defineAccessor(rtHeap(), rtArena(), proto, key, getter, setter,
                                 /*enumerable=*/false);
}

void ensureDataViewIntrinsics() {
    if (g_dataView.proto.isObject()) return;

    Shape* protoShape = rtNewRootShape(rtObjectPrototype());
    protoShape->used_as_prototype = true;
    ObjectHeader* protoObj = ObjectHeader::create(rtHeap(), rtArena(), protoShape);
    protoObj->header.flags = HeapKind::Plain;
    Rooted<Value> proto{Value::fromObject(protoObj)};
    g_dataView.proto = proto.get();
    rtHeap().add_permanent_root(&g_dataView.proto);

    // Arity 0 for the reason the view constructors take it: a variadic native
    // must not be padded, or `new DataView(buffer)` would arrive with two
    // extra `undefined`s and take the explicit-length branch. `length` is
    // 25.3.2's 1.
    Rooted<Value> ctor{rtNativeFunction(dataViewCtor, 0, "DataView", 1)};
    g_dataView.ctor = ctor.get();
    rtHeap().add_permanent_root(&g_dataView.ctor);
    {
        // 25.3.4.5, a DEFINITION so it does not write through.
        Rooted<Value> key{rtMakeString("constructor")};
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, ctor, nullptr,
                                                      /*enumerable=*/false, /*defineOwn=*/true);
    }
    rtDefineMethods(proto, kAccessors, std::size(kAccessors));
    defineDataViewGetter(proto, "buffer", dvBufferGetter, "get buffer");
    defineDataViewGetter(proto, "byteLength", dvByteLengthGetter, "get byteLength");
    defineDataViewGetter(proto, "byteOffset", dvByteOffsetGetter, "get byteOffset");
    // 25.3.4.28: non-writable, configurable.
    rtDefineToStringTag(proto, "DataView");

    FunctionHeader* fn = ctor.get().asObject<FunctionHeader>();
    fn->prototype = proto.get();
    // 25.3.3.1: non-writable, non-enumerable, non-configurable.
    fn->prototype_readonly = true;
    fn->native_base = NativeBase::DataView;
    fn->instance_shape = rtNewRootShape(proto.get());
    g_dataView.instanceShape = fn->instance_shape;
    // What `is.collection` compares with (bronze_abi_tls.h collection_shapes).
    bronze_tls_block_addr()->collection_shapes[BRONZE_ABI_COLLECTION_DATAVIEW] =
        reinterpret_cast<uint64_t>(fn->instance_shape);
}

}  // namespace

Value rtDataViewConstructor(const std::string& name) {
    if (name != "DataView") return Value::fromUndefined();
    ensureDataViewIntrinsics();
    return g_dataView.ctor;
}

// By CODE POINTER: identifying an intrinsic must never build one.
const char* rtDataViewConstructorName(Value fn) {
    if (!fn.isObject() || fn.asObject<HeapObjectHeader>()->flags != HeapKind::Function) {
        return nullptr;
    }
    return fn.asObject<FunctionHeader>()->code == dataViewCtor ? "DataView" : nullptr;
}

Shape* rtDataViewInstanceShape() {
    ensureDataViewIntrinsics();
    return g_dataView.instanceShape;
}

Value rtNewDataView(Rooted<Value>& buffer, uint32_t byteOffset, uint32_t byteLength) {
    return Value::fromObject(DataViewHeader::create(rtHeap(), rtDataViewInstanceShape(), buffer,
                                                    byteOffset, byteLength));
}

extern "C" uint64_t bronze_fast_dv_get_u32(uint64_t thisBits, uint64_t offsetBits, uint64_t endianBits) {
    return dvGetFast<ElementKind::Uint32>(thisBits, offsetBits, endianBits);
}

extern "C" uint64_t bronze_fast_dv_get_i32(uint64_t thisBits, uint64_t offsetBits, uint64_t endianBits) {
    return dvGetFast<ElementKind::Int32>(thisBits, offsetBits, endianBits);
}

extern "C" uint64_t bronze_fast_dv_get_u16(uint64_t thisBits, uint64_t offsetBits, uint64_t endianBits) {
    return dvGetFast<ElementKind::Uint16>(thisBits, offsetBits, endianBits);
}

extern "C" uint64_t bronze_fast_dv_get_f64(uint64_t thisBits, uint64_t offsetBits, uint64_t endianBits) {
    return dvGetFast<ElementKind::Float64>(thisBits, offsetBits, endianBits);
}

extern "C" uint64_t bronze_fast_dv_get_f32(uint64_t thisBits, uint64_t offsetBits, uint64_t endianBits) {
    return dvGetFast<ElementKind::Float32>(thisBits, offsetBits, endianBits);
}

extern "C" uint64_t bronze_fast_dv_set_u32(uint64_t thisBits, uint64_t offsetBits, uint64_t valBits,
                                           uint64_t endianBits) {
    return dvSetFast<ElementKind::Uint32>(thisBits, offsetBits, valBits, endianBits);
}

}  // namespace bronze::runtime
