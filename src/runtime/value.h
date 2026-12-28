#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <type_traits>

namespace bronze {

enum class Tag : uint16_t {
    Object    = 0xFFF9,
    String    = 0xFFFA,
    Symbol    = 0xFFFB,
    BigInt    = 0xFFFC,
    Int32     = 0xFFFD,
    // Heap-header-only tag (never appears in a Value): payload is raw bytes
    // the GC must not scan as Values (ArrayBuffer data, Map buckets).
    RawBytes  = 0xFFFE,
    // Immediate singletons (false, true, null, undefined, hole, uninitialized)
    // live under top 16 bits 0xFFFF.
    Immediate = 0xFFFF,
};

constexpr uint64_t kCanonicalNaNBits    = 0x7FF8000000000000ULL;
constexpr uint64_t kNumberMaxBits       = 0xFFF8FFFFFFFFFFFFULL;
constexpr uint64_t kPayloadMask         = 0x0000FFFFFFFFFFFFULL;
constexpr uint32_t kTagShift            = 48;
constexpr uint64_t kFalseBits           = 0xFFFF000000000000ULL;
constexpr uint64_t kTrueBits            = 0xFFFF000000000001ULL;
constexpr uint64_t kNullBits            = 0xFFFF000000000002ULL;
constexpr uint64_t kUndefinedBits       = 0xFFFF000000000003ULL;
constexpr uint64_t kHoleBits            = 0xFFFF000000000007ULL;
constexpr uint64_t kUninitializedBits   = 0xFFFF000000000008ULL;

class Value {
public:
    constexpr Value() noexcept : bits_(kUndefinedBits) {}
    constexpr explicit Value(uint64_t bits) noexcept : bits_(bits) {}

    static Value fromDouble(double d) noexcept {
        if (d != d) {  // isnan, which is a call into the C library on Windows
            return Value(kCanonicalNaNBits);
        }
        return Value(std::bit_cast<uint64_t>(d));
    }

    static constexpr Value fromBool(bool b) noexcept {
        return Value(b ? kTrueBits : kFalseBits);
    }

    static constexpr Value fromNull() noexcept {
        return Value(kNullBits);
    }

    static constexpr Value fromUndefined() noexcept {
        return Value(kUndefinedBits);
    }

    static constexpr Value fromHole() noexcept {
        return Value(kHoleBits);
    }

    static constexpr Value fromUninitialized() noexcept {
        return Value(kUninitializedBits);
    }

    static Value fromObject(const void* ptr) noexcept {
        auto addr = reinterpret_cast<uintptr_t>(ptr);
        return Value((static_cast<uint64_t>(Tag::Object) << kTagShift) | (addr & kPayloadMask));
    }

    static Value fromString(const void* ptr) noexcept {
        auto addr = reinterpret_cast<uintptr_t>(ptr);
        return Value((static_cast<uint64_t>(Tag::String) << kTagShift) | (addr & kPayloadMask));
    }

    static Value fromBigInt(const void* ptr) noexcept {
        auto addr = reinterpret_cast<uintptr_t>(ptr);
        return Value((static_cast<uint64_t>(Tag::BigInt) << kTagShift) | (addr & kPayloadMask));
    }

    static Value fromSymbol(const void* ptr) noexcept {
        auto addr = reinterpret_cast<uintptr_t>(ptr);
        return Value((static_cast<uint64_t>(Tag::Symbol) << kTagShift) | (addr & kPayloadMask));
    }

    static constexpr Value fromTagAndPayload(uint16_t tag, uint64_t payload) noexcept {
        return Value((static_cast<uint64_t>(tag) << kTagShift) | (payload & kPayloadMask));
    }

    static constexpr Value fromRawBits(uint64_t bits) noexcept {
        return Value(bits);
    }

    constexpr uint64_t rawBits() const noexcept { return bits_; }

    constexpr uint16_t tag() const noexcept {
        return static_cast<uint16_t>(bits_ >> kTagShift);
    }

    constexpr uint64_t payload() const noexcept {
        return bits_ & kPayloadMask;
    }

    constexpr bool isNumber() const noexcept {
        return bits_ <= kNumberMaxBits;
    }

    double asNumber() const noexcept {
        return std::bit_cast<double>(bits_);
    }

    constexpr bool isBool() const noexcept {
        return (bits_ & ~1ULL) == kFalseBits;
    }

    constexpr bool asBool() const noexcept {
        return (bits_ & 1ULL) != 0;
    }

    constexpr bool isNull() const noexcept {
        return bits_ == kNullBits;
    }

    constexpr bool isUndefined() const noexcept {
        return bits_ == kUndefinedBits;
    }

    constexpr bool isHole() const noexcept {
        return bits_ == kHoleBits;
    }

    constexpr bool isUninitialized() const noexcept {
        return bits_ == kUninitializedBits;
    }

    constexpr bool isObject() const noexcept {
        return tag() == static_cast<uint16_t>(Tag::Object);
    }

    template <typename T = void>
    T* asObject() const noexcept {
        return reinterpret_cast<T*>(static_cast<uintptr_t>(payload()));
    }

    constexpr bool isString() const noexcept {
        return tag() == static_cast<uint16_t>(Tag::String);
    }

    template <typename T = void>
    T* asString() const noexcept {
        return reinterpret_cast<T*>(static_cast<uintptr_t>(payload()));
    }

    constexpr bool isSymbol() const noexcept {
        return tag() == static_cast<uint16_t>(Tag::Symbol);
    }

    template <typename T = void>
    T* asSymbol() const noexcept {
        return reinterpret_cast<T*>(static_cast<uintptr_t>(payload()));
    }

    // All JS numbers in Bronze are stored as IEEE-754 doubles <= kNumberMaxBits.
    constexpr bool isInt32() const noexcept { return false; }

    constexpr bool isBigInt() const noexcept {
        return tag() == static_cast<uint16_t>(Tag::BigInt);
    }

    template <typename T = void>
    T* asBigInt() const noexcept {
        return reinterpret_cast<T*>(static_cast<uintptr_t>(payload()));
    }

    // Every tag whose payload is a HEAP ADDRESS the collector must forward. A
    // BigInt is one of them: it moves like a string, and it is only its
    // PAYLOAD that the collector must not read as Values.
    constexpr bool isPointer() const noexcept {
        return isObject() || isString() || isSymbol() || isBigInt();
    }

    constexpr bool operator==(const Value& other) const noexcept = default;

private:
    uint64_t bits_;
};

static_assert(sizeof(Value) == 8, "Value must be 64-bit");

}  // namespace bronze
