#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "runtime/bigint.h"
#include "runtime/heap.h"
#include "runtime/signed_limbs.h"
#include "runtime/rt_state.h"
#include "runtime/value.h"

namespace bronze::runtime::bigint_detail {

constexpr size_t kFastLimbs = 16;

#if defined(__GNUC__) || defined(__clang__)
#define BRONZE_BIGINT_NOINLINE [[gnu::noinline]]
#else
#define BRONZE_BIGINT_NOINLINE
#endif

Value rtMakeBigIntFromLimbs(const uint64_t* limbs, size_t n, bool negative);
BRONZE_BIGINT_NOINLINE Value rtMakeBigIntFromLimbs1(uint64_t l0, bool negative);
BRONZE_BIGINT_NOINLINE Value rtMakeBigIntFromLimbs4(uint64_t l0, uint64_t l1, uint64_t l2, uint64_t l3,
                                                    bool negative);
BRONZE_BIGINT_NOINLINE Value rtMakeBigIntFromLimbs5(uint64_t l0, uint64_t l1, uint64_t l2, uint64_t l3,
                                                    uint64_t l4, bool negative);
BRONZE_BIGINT_NOINLINE Value rtMakeBigIntFromLimbs8(uint64_t l0, uint64_t l1, uint64_t l2, uint64_t l3,
                                                    uint64_t l4, uint64_t l5, uint64_t l6, uint64_t l7,
                                                    bool negative);

// Scalar bump-pointer BigInt constructors keep hot call paths free of stack
// arrays so -fstack-protector-strong does not emit frame canaries on fast ops.
inline Value makeBigIntZero() {
    constexpr size_t payload = sizeof(uint32_t) * 2;
    if (HeapObjectHeader* raw = rtHeap().tryAllocateLeafUninitialized(payload, Tag::BigInt)) [[likely]] {
        auto* big = reinterpret_cast<BigIntHeader*>(raw);
        big->limbCount = 0;
        big->negative = 0;
        return Value::fromBigInt(big);
    }
    return rtMakeBigIntFromLimbs(nullptr, 0, false);
}

inline Value makeBigInt1(uint64_t l0, bool negative) {
    if (l0 == 0) return makeBigIntZero();
    constexpr size_t payload = sizeof(uint32_t) * 2 + sizeof(uint64_t);
    if (HeapObjectHeader* raw = rtHeap().tryAllocateLeafUninitialized(payload, Tag::BigInt)) [[likely]] {
        auto* big = reinterpret_cast<BigIntHeader*>(raw);
        big->limbCount = 1;
        big->negative = negative ? 1u : 0u;
        big->limbs()[0] = l0;
        return Value::fromBigInt(big);
    }
    return rtMakeBigIntFromLimbs1(l0, negative);
}

inline Value makeBigInt4(uint64_t l0, uint64_t l1, uint64_t l2, uint64_t l3, bool negative) {
    const size_t n = l3 ? 4 : (l2 ? 3 : (l1 ? 2 : (l0 ? 1 : 0)));
    if (n == 0) return makeBigIntZero();
    const size_t payload = sizeof(uint32_t) * 2 + n * sizeof(uint64_t);
    if (HeapObjectHeader* raw = rtHeap().tryAllocateLeafUninitialized(payload, Tag::BigInt)) [[likely]] {
        auto* big = reinterpret_cast<BigIntHeader*>(raw);
        big->limbCount = static_cast<uint32_t>(n);
        big->negative = negative ? 1u : 0u;
        uint64_t* dst = big->limbs();
        dst[0] = l0;
        if (n > 1) dst[1] = l1;
        if (n > 2) dst[2] = l2;
        if (n > 3) dst[3] = l3;
        return Value::fromBigInt(big);
    }
    return rtMakeBigIntFromLimbs4(l0, l1, l2, l3, negative);
}

inline Value makeBigInt5(uint64_t l0, uint64_t l1, uint64_t l2, uint64_t l3, uint64_t l4, bool negative) {
    if (l4 == 0) return makeBigInt4(l0, l1, l2, l3, negative);
    constexpr size_t payload = sizeof(uint32_t) * 2 + 5 * sizeof(uint64_t);
    if (HeapObjectHeader* raw = rtHeap().tryAllocateLeafUninitialized(payload, Tag::BigInt)) [[likely]] {
        auto* big = reinterpret_cast<BigIntHeader*>(raw);
        big->limbCount = 5;
        big->negative = negative ? 1u : 0u;
        uint64_t* dst = big->limbs();
        dst[0] = l0;
        dst[1] = l1;
        dst[2] = l2;
        dst[3] = l3;
        dst[4] = l4;
        return Value::fromBigInt(big);
    }
    return rtMakeBigIntFromLimbs5(l0, l1, l2, l3, l4, negative);
}

inline Value makeBigInt8(uint64_t l0, uint64_t l1, uint64_t l2, uint64_t l3,
                         uint64_t l4, uint64_t l5, uint64_t l6, uint64_t l7, bool negative) {
    const size_t n = l7 ? 8 : (l6 ? 7 : (l5 ? 6 : (l4 ? 5 : (l3 ? 4 : (l2 ? 3 : (l1 ? 2 : (l0 ? 1 : 0)))))));
    if (n == 0) return makeBigIntZero();
    const size_t payload = sizeof(uint32_t) * 2 + n * sizeof(uint64_t);
    if (HeapObjectHeader* raw = rtHeap().tryAllocateLeafUninitialized(payload, Tag::BigInt)) [[likely]] {
        auto* big = reinterpret_cast<BigIntHeader*>(raw);
        big->limbCount = static_cast<uint32_t>(n);
        big->negative = negative ? 1u : 0u;
        uint64_t* dst = big->limbs();
        switch (n) {
            case 8: dst[7] = l7; [[fallthrough]];
            case 7: dst[6] = l6; [[fallthrough]];
            case 6: dst[5] = l5; [[fallthrough]];
            case 5: dst[4] = l4; [[fallthrough]];
            case 4: dst[3] = l3; [[fallthrough]];
            case 3: dst[2] = l2; [[fallthrough]];
            case 2: dst[1] = l1; [[fallthrough]];
            case 1: dst[0] = l0; break;
        }
        return Value::fromBigInt(big);
    }
    return rtMakeBigIntFromLimbs8(l0, l1, l2, l3, l4, l5, l6, l7, negative);
}

// `a / b` or `a % b` of up to kFastLimbs limbs each, where |a| >= |b| > 0.
Value fastDivModSmall(bool wantDiv, const uint64_t* a, size_t an, bool aneg,
                      const uint64_t* b, size_t bn, bool bneg);

}  // namespace bronze::runtime::bigint_detail
