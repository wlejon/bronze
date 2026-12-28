#pragma once

#include <cmath>
#include <cstdint>

namespace bronze {

// The Number nearest an integer written in radix 2, 4, 8, 16 or 32, however
// long: one rounding, ties to even, where adding digit by digit into a double
// rounds once for each digit past the 53rd bit.
//
// The leading bits are kept exactly in 64. Once another digit would not fit,
// digits are only counted, and whether any was not zero is kept in the lowest
// bit: at least 59 bits are held by then, so that bit is below the one that
// decides the rounding and stands for "a little more than this".
class PowerRadixValue {
public:
    explicit PowerRadixValue(uint32_t bitsPerDigit) noexcept : bits_(bitsPerDigit) {}

    void digit(uint32_t d) noexcept {
        if (dropped_ == 0 && (kept_ >> (64 - bits_)) == 0) {
            kept_ = kept_ << bits_ | d;
        } else {
            dropped_ += bits_;
            more_ |= d != 0;
        }
    }

    double value() const noexcept {
        // Past 2^1024 the answer is Infinity whatever the count is.
        const int scale = dropped_ > 2000 ? 2000 : static_cast<int>(dropped_);
        return std::ldexp(static_cast<double>(kept_ | (more_ ? 1u : 0u)), scale);
    }

private:
    uint64_t kept_ = 0;
    uint64_t dropped_ = 0;  // bits
    uint32_t bits_;
    bool more_ = false;
};

}  // namespace bronze
