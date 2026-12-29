#pragma once

#include <cstdint>

#include "support/number_world.h"

namespace bronze {

// The Number nearest an integer written in radix 2, 4, 8, 16 or 32, however
// long: one rounding, ties to even, where adding digit by digit into a double
// rounds once for each digit past the 53rd bit.
class PowerRadixValue {
public:
    explicit PowerRadixValue(uint32_t bitsPerDigit) noexcept : bits_(static_cast<int>(bitsPerDigit)) {}

    void digit(uint32_t d) noexcept {
        MachineNumbers w;
        takeDigit(w, held_, uint64_t{d}, bits_);
    }

    double value() const noexcept {
        if (held_.kept == 0) return 0.0;
        // Past 2^1024 the answer is Infinity whatever the count is.
        return nearestDouble(held_.kept, held_.more, held_.dropped > 2000 ? 2000 : held_.dropped);
    }

private:
    LeadingBits<MachineNumbers, bool> held_{0, 0, false};
    int bits_;
};

}  // namespace bronze
