#include "runtime/bignum.h"
#include "runtime/bigint_steps.h"
#include "runtime/signed_limbs.h"
#include "support/number_world.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace bronze::runtime {

namespace {

using limbs::Machine;

void dropZeros(BigLimbs& a) noexcept {
    Machine w;
    a.resize(limbs::trimmed(w, a.data(), a.size()));
}

// The bit index of the highest set bit of a nonzero limb, plus one.
inline uint32_t limbBits(uint64_t v) noexcept {
    return v ? static_cast<uint32_t>(64 - std::countl_zero(v)) : 0u;
}

int digitValue(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return -1;
}

// magnitude = magnitude * multiplier + addend, in place.
void mulAddSmall(BigLimbs& mag, uint64_t multiplier, uint64_t addend) {
    Machine w;
    const uint64_t carry = limbs::multiplyAdd(w, mag.data(), mag.size(), multiplier, addend);
    if (carry) mag.push_back(carry);
}

// magnitude /= divisor, returning the remainder. Short division, most
// significant limb first.
uint64_t divModSmall(BigLimbs& mag, uint64_t divisor) {
    Machine w;
    const uint64_t rem = limbs::divideByLimb(w, mag.data(), mag.size(), divisor, mag.data());
    dropZeros(mag);
    return rem;
}

// The largest power of `radix` that fits in a uint64_t, and its exponent (e.g.
// 10^19 for decimal), halving the chunk count over 32-bit limbs.
struct RadixChunk {
    uint64_t power;
    uint32_t digits;
};

RadixChunk radixChunk(int radix) noexcept {
    RadixChunk chunk{static_cast<uint64_t>(radix), 1};
    const uint64_t r = static_cast<uint64_t>(radix);
    while (chunk.power <= UINT64_MAX / r) {
        chunk.power *= r;
        ++chunk.digits;
    }
    return chunk;
}

// What bigint_steps.h runs over here.
struct BigIntSteps {
    using Integer = BigLimbs;
    using Small = uint64_t;
    static Integer nothing() { return {}; }
    static Small noSmall() noexcept { return 0; }
    static bool isZero(const Integer& a) noexcept { return a.empty(); }
    static bool isNothing(Small s) noexcept { return s == 0; }
    static Small quotient(Integer& a, Small d) { return divModSmall(a, d); }
    static void timesPlus(Integer& a, Small m, Small s) { mulAddSmall(a, m, s); }
    static Small smallTimes(Small s, Small r, Small d) noexcept { return s * r + d; }
    static Small smallRest(Small& s, Small r) noexcept {
        const Small rest = s % r;
        s /= r;
        return rest;
    }
};

struct SignedSteps {
    using Integer = BigNum;
    static bool isZero(const BigNum& a) noexcept { return a.isZero(); }
    static bool isLess(const BigNum& a, const BigNum& b) noexcept { return BigNum::compare(a, b) < 0; }
    static BigNum product(const BigNum& a, const BigNum& b) { return BigNum::mul(a, b); }
    static BigNum difference(const BigNum& a, const BigNum& b) { return BigNum::sub(a, b); }
};

}  // namespace

void BigNum::trim() noexcept {
    while (!mag_.empty() && mag_.back() == 0) mag_.pop_back();
    // There is one zero, and it is not negative: `0n === -0n` is true, so a
    // negative zero here would make two values that must be identical compare
    // unequal on the sign word alone.
    if (mag_.empty()) negative_ = false;
}

BigNum BigNum::fromUint64(uint64_t v) {
    BigNum out;
    if (v != 0) out.mag_.push_back(v);
    return out;
}

BigNum BigNum::fromInt64(int64_t v) {
    // Through the unsigned magnitude, because negating INT64_MIN is undefined
    // behaviour and it is exactly the value a 64-bit round-trip must carry.
    const uint64_t magnitude =
        v < 0 ? (~static_cast<uint64_t>(v) + 1ULL) : static_cast<uint64_t>(v);
    BigNum out = fromUint64(magnitude);
    out.negative_ = v < 0 && !out.mag_.empty();
    return out;
}

BigNum BigNum::fromLimbs(const uint64_t* data, size_t count, bool negative) {
    BigNum out;
    out.mag_.assign(data, data + count);
    out.negative_ = negative;
    out.trim();
    return out;
}

bool BigNum::fromDoubleExact(double d, BigNum& out) {
    MachineNumbers w;
    const uint64_t bits = std::bit_cast<uint64_t>(d), magnitude = bits & ~kNumberSign;
    if (magnitude >= kNumberInfinity) return false;
    out = BigNum();
    if (magnitude == 0) return true;
    // The value is a shift of a uint64, and no digit is ever approximated.
    const WholeNumber<MachineNumbers> n = wholeOf(w, magnitude);
    if (!n.whole) return false;
    out.mag_ = shiftLeftBits(fromUint64(n.mantissa).mag_, static_cast<uint64_t>(n.shift));
    out.negative_ = (bits & kNumberSign) != 0;
    return true;
}

uint64_t BigNum::bitLength() const noexcept {
    if (mag_.empty()) return 0;
    return static_cast<uint64_t>(mag_.size() - 1) * 64 + limbBits(mag_.back());
}

int BigNum::compareMagnitude(const BigLimbs& a, const BigLimbs& b) noexcept {
    Machine w;
    return limbs::compare(w, a.data(), a.size(), b.data(), b.size());
}

int BigNum::compare(const BigNum& a, const BigNum& b) noexcept {
    if (a.negative_ != b.negative_) return a.negative_ ? -1 : 1;
    const int magnitudeOrder = compareMagnitude(a.mag_, b.mag_);
    return a.negative_ ? -magnitudeOrder : magnitudeOrder;
}

BigLimbs BigNum::mulMagnitude(const BigLimbs& a, const BigLimbs& b) {
    if (a.empty() || b.empty()) return {};
    BigLimbs out(a.size() + b.size());
    Machine w;
    limbs::multiply(w, a.data(), a.size(), b.data(), b.size(), out.data());
    dropZeros(out);
    return out;
}

BigNum BigNum::add(const BigNum& a, const BigNum& b) {
    BigNum out;
    out.mag_.resize(std::max(a.mag_.size(), b.mag_.size()) + 1);
    Machine w;
    out.mag_.resize(limbs::addSigned(w, a.mag_.data(), a.mag_.size(), a.negative_, b.mag_.data(), b.mag_.size(),
                                     b.negative_, out.mag_.data(), out.negative_));
    out.trim();
    return out;
}

BigNum BigNum::negate(const BigNum& a) {
    BigNum out = a;
    out.negative_ = !out.negative_;
    out.trim();
    return out;
}

BigNum BigNum::sub(const BigNum& a, const BigNum& b) { return add(a, negate(b)); }

BigNum BigNum::mul(const BigNum& a, const BigNum& b) {
    BigNum out;
    out.mag_ = mulMagnitude(a.mag_, b.mag_);
    out.negative_ = a.negative_ != b.negative_;
    out.trim();
    return out;
}

void BigNum::divmodMagnitude(const BigLimbs& a, const BigLimbs& b,
                             BigLimbs* quotient, BigLimbs* remainder) {
    if (quotient) quotient->clear();
    if (remainder) remainder->clear();
    if (compareMagnitude(a, b) < 0) {
        if (remainder) *remainder = a;
        return;
    }
    if (b.size() == 1) {
        BigLimbs work = a;
        const uint64_t rem = divModSmall(work, b[0]);
        if (quotient) *quotient = std::move(work);
        if (remainder && rem != 0) remainder->push_back(rem);
        return;
    }

    BigLimbs u(a.size() + 1), v(b.size() + 1), q(a.size() + 1 - b.size());
    Machine w;
    limbs::longDivide(w, a.data(), a.size(), b.data(), b.size(), u.data(), v.data(), q.data());
    if (quotient) {
        dropZeros(q);
        *quotient = std::move(q);
    }
    if (remainder) {
        u.resize(b.size());
        dropZeros(u);
        *remainder = std::move(u);
    }
}

bool BigNum::divmod(const BigNum& a, const BigNum& b, BigNum* quotient, BigNum* remainder) {
    if (b.isZero()) return false;
    BigLimbs q;
    BigLimbs r;
    divmodMagnitude(a.mag_, b.mag_, quotient ? &q : nullptr, remainder ? &r : nullptr);
    if (quotient) {
        *quotient = BigNum();
        quotient->mag_ = std::move(q);
        // Truncation toward zero: the quotient's sign is the operands' XOR and the
        // remainder keeps the DIVIDEND's, which together satisfy
        // a = (a / b) * b + a % b for every pair of signs.
        quotient->negative_ = a.negative_ != b.negative_;
        quotient->trim();
    }
    if (remainder) {
        *remainder = BigNum();
        remainder->mag_ = std::move(r);
        remainder->negative_ = a.negative_;
        remainder->trim();
    }
    return true;
}

bool BigNum::divmod(const BigNum& a, const BigNum& b, BigNum& quotient, BigNum& remainder) {
    return divmod(a, b, &quotient, &remainder);
}

BigNum BigNum::pow(const BigNum& base, const BigNum& exponent, BigNumError& err) {
    err = BigNumError::None;
    if (exponent.isNegative()) {
        err = BigNumError::NegativeExponent;
        return BigNum();
    }
    uint64_t e = 0;
    if (!exponent.magnitudeToUint64(e)) {
        err = BigNumError::TooLarge;
        return BigNum();
    }
    if (e == 0) return fromUint64(1);
    if (base.isZero()) return BigNum();
    // The result's size is known before a single limb is multiplied, so an
    // exponent that would overflow the cap is named here rather than found
    // partway through the squaring.
    const uint64_t bits = base.bitLength();
    if (bits > 1 && e > kMaxBits / bits) {
        err = BigNumError::TooLarge;
        return BigNum();
    }
    if (bits == 1 && e > kMaxBits) {
        // |base| is 1: the magnitude never grows, only the sign alternates.
        BigNum out = base;
        out.negative_ = base.negative_ && (e % 2 == 1);
        return out;
    }

    SignedSteps w;
    return wholePower(w, base, e);
}

BigLimbs BigNum::shiftLeftBits(const BigLimbs& a, uint64_t bits) {
    if (a.empty()) return {};
    const size_t whole = static_cast<size_t>(bits / 64);
    const uint32_t k = static_cast<uint32_t>(bits % 64);
    BigLimbs out(whole + a.size() + 1);
    Machine w;
    out.resize(limbs::shiftLeft(w, a.data(), a.size(), whole, k ? &k : nullptr, out.data()));
    dropZeros(out);
    return out;
}

BigNum BigNum::shiftRightBits(const BigNum& a, uint64_t bits) {
    BigNum out;
    // Everything is shifted out, and a negative number's floor is -1.
    if (bits / 64 >= a.mag_.size()) return a.negative_ ? fromInt64(-1) : out;
    const size_t whole = static_cast<size_t>(bits / 64);
    const uint32_t k = static_cast<uint32_t>(bits % 64);
    out.mag_.resize(a.mag_.size() - whole + 1);
    Machine w;
    out.mag_.resize(limbs::shiftRight(w, a.mag_.data(), a.mag_.size(), a.negative_, whole, k ? &k : nullptr,
                                      out.mag_.data()));
    out.negative_ = a.negative_;
    out.trim();
    return out;
}

BigNum BigNum::shiftLeft(const BigNum& a, const BigNum& count, BigNumError& err) {
    err = BigNumError::None;
    if (count.isNegative()) return shiftRight(a, negate(count), err);
    if (a.isZero()) return BigNum();
    uint64_t bits = 0;
    if (!count.magnitudeToUint64(bits) || a.bitLength() + bits > kMaxBits) {
        err = BigNumError::TooLarge;
        return BigNum();
    }
    BigNum out;
    out.mag_ = shiftLeftBits(a.mag_, bits);
    out.negative_ = a.negative_;
    out.trim();
    return out;
}

BigNum BigNum::shiftRight(const BigNum& a, const BigNum& count, BigNumError& err) {
    err = BigNumError::None;
    if (count.isNegative()) return shiftLeft(a, negate(count), err);
    if (a.isZero()) return BigNum();
    uint64_t bits = 0;
    if (!count.magnitudeToUint64(bits)) bits = UINT64_MAX;
    return shiftRightBits(a, bits);
}

BigNum BigNum::bitwise(limbs::BitOp op, const BigNum& a, const BigNum& b) {
    BigNum out;
    out.mag_.resize(std::max(a.mag_.size(), b.mag_.size()) + 1);
    Machine w;
    out.mag_.resize(limbs::bitwise(w, op, a.mag_.data(), a.mag_.size(), a.negative_, b.mag_.data(), b.mag_.size(),
                                   b.negative_, out.mag_.data(), out.negative_));
    out.trim();
    return out;
}

BigNum BigNum::bitAnd(const BigNum& a, const BigNum& b) { return bitwise(limbs::BitOp::And, a, b); }
BigNum BigNum::bitOr(const BigNum& a, const BigNum& b) { return bitwise(limbs::BitOp::Or, a, b); }
BigNum BigNum::bitXor(const BigNum& a, const BigNum& b) { return bitwise(limbs::BitOp::Xor, a, b); }

BigNum BigNum::bitNot(const BigNum& a) { return sub(fromInt64(-1), a); }

BigNum BigNum::magnitudeBelow(const BigNum& a, uint64_t bits) {
    BigNum low;
    const size_t limbs = static_cast<size_t>((bits + 63) / 64);
    low.mag_ = a.mag_;
    if (limbs < low.mag_.size()) low.mag_.resize(limbs);
    if (bits % 64 != 0 && low.mag_.size() == limbs) low.mag_.back() &= (uint64_t{1} << (bits % 64)) - 1;
    low.trim();
    return low;
}

BigNum BigNum::powerOfTwo(uint64_t bits) {
    BigNum power;
    power.mag_ = shiftLeftBits(fromUint64(1).mag_, bits);
    return power;
}

BigNum BigNum::asUintN(uint64_t bits, const BigNum& a, BigNumError& err) {
    err = BigNumError::None;
    // As many bits as there are leave a number as it is, however many are asked
    // for; a negative one becomes a number of just so many.
    if (!a.negative_ && a.bitLength() <= bits) return a;
    if (bits > kMaxBits) {
        err = BigNumError::TooLarge;
        return BigNum();
    }
    SignedSteps w;
    return wrapUnsigned(w, a.negative_, magnitudeBelow(a, bits), powerOfTwo(bits));
}

BigNum BigNum::asIntN(uint64_t bits, const BigNum& a) {
    if (a.bitLength() < bits) return a;
    if (bits == 0) return BigNum();
    SignedSteps w;
    bool below = false;
    const BigNum wrapped = wrapSigned(w, a.negative_, magnitudeBelow(a, bits), powerOfTwo(bits - 1), powerOfTwo(bits), below);
    return below ? negate(wrapped) : wrapped;
}

bool BigNum::magnitudeToUint64(uint64_t& out) const noexcept {
    if (mag_.size() > 1) return false;
    out = mag_.empty() ? 0ULL : mag_[0];
    return true;
}

int BigNum::compareWithDouble(const BigNum& a, double d) noexcept {
    return compareWithDouble(a.mag_.data(), a.mag_.size(), a.negative_, d);
}

int BigNum::compareWithDouble(const uint64_t* limbs, size_t count, bool negative, double d) noexcept {
    MachineNumbers w;
    return orderWithNumber(w, static_cast<uint32_t>(count), count ? limbs[0] : 0, negative, std::bit_cast<uint64_t>(d), [&] {
        BigNum number;
        fromDoubleExact(std::fabs(d), number);
        return compareMagnitude(fromLimbs(limbs, count, false).mag_, number.mag_);
    });
}

double BigNum::toDouble() const noexcept {
    if (mag_.empty()) return 0.0;
    // The top 64 bits, and whether anything is below them.
    const uint64_t bits = bitLength(), drop = bits > 64 ? bits - 64 : 0;
    uint64_t top = mag_[0];
    bool more = false;
    if (drop > 0) {
        BigNum magnitude = *this;
        magnitude.negative_ = false;
        magnitude = shiftRightBits(magnitude, drop);
        top = magnitude.mag_[0];
        more = compareMagnitude(shiftLeftBits(magnitude.mag_, drop), mag_) != 0;
    }
    const double nearest = nearestDouble(top, more, static_cast<int64_t>(drop));
    return negative_ ? -nearest : nearest;
}

bool BigNum::parse(std::string_view digits, int radix, bool allowSign, BigNum& out) {
    out = BigNum();
    if (radix < 2 || radix > 36) return false;
    size_t at = 0;
    bool negative = false;
    if (allowSign && at < digits.size() && (digits[at] == '+' || digits[at] == '-')) {
        negative = digits[at] == '-';
        ++at;
    }
    if (at >= digits.size()) return false;
    for (size_t i = at; i < digits.size(); ++i) {
        const int value = digitValue(digits[i]);
        if (value < 0 || value >= radix) return false;
    }
    BigIntSteps w;
    out.mag_ = readDigits(w, [&](size_t i) { return static_cast<uint64_t>(digitValue(digits[at + i])); },
                          digits.size() - at, static_cast<uint64_t>(radix), radixChunk(radix).digits);
    out.negative_ = negative;
    out.trim();
    return true;
}

std::string BigNum::toString(int radix) const {
    if (radix < 2 || radix > 36) radix = 10;
    if (mag_.empty()) return "0";
    static const char kDigits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    const RadixChunk chunk = radixChunk(radix);
    std::string reversed;
    BigIntSteps w;
    writeDigits(w, mag_, static_cast<uint64_t>(radix), chunk.power, chunk.digits,
                [&](uint64_t digit) { reversed.push_back(kDigits[digit]); });
    std::string out;
    if (negative_) out.push_back('-');
    out.append(reversed.rbegin(), reversed.rend());
    return out;
}

}  // namespace bronze::runtime
