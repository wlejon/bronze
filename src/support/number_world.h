#pragma once

#include <bit>
#include <cstdint>

#include "support/number_bits.h"

namespace bronze {

// What number_bits.h runs over in the runtime.
struct MachineNumbers {
    using Word = uint64_t;
    static Word word(uint64_t c) noexcept { return c; }
    static int leadingZeros(Word a) noexcept { return std::countl_zero(a); }
    static bool either(bool a, bool b) noexcept { return a || b; }
    static int64_t count(Word a) noexcept { return static_cast<int64_t>(a); }
    static Word rest(Word a, Word m) noexcept { return a % m; }
    static Word shiftedRest(Word r, int k, Word m) noexcept { return (r << k) % m; }
};

inline double numberRemainder(double n, double d) noexcept {
    MachineNumbers w;
    return std::bit_cast<double>(remainderOf(w, std::bit_cast<uint64_t>(n), std::bit_cast<uint64_t>(d)));
}

// The Number nearest (value + d) * 2^scale (nearestNumber).
inline double nearestDouble(uint64_t value, bool more, int64_t scale) noexcept {
    MachineNumbers w;
    return std::bit_cast<double>(nearestNumber(w, value, more, scale));
}

}  // namespace bronze
