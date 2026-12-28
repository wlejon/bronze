// The BigInt value and ECMA-262 6.1.6.2's operators over it.
//
// The rule that shapes this file is 13.15.3's, and it is a rule about what
// bronze must NOT do: a BigInt and a Number are two numeric types that do not
// convert into one another. `1n + 1` is a TypeError, not 2 and not "11" — so
// every arithmetic operator asks "is exactly one operand a BigInt?" BEFORE it
// asks anything else, and answers with the mixing error when it is. Only the
// comparisons cross the line, because 7.2.13 and 7.2.14 compare MATHEMATICAL
// values rather than converting either side (bignum.h's compareWithDouble is
// what makes that exact rather than approximate).

#include "runtime/bigint.h"
#include "runtime/bigint_internal.h"

#include <cctype>
#include <cmath>
#include <cstring>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/numeric_text.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"

namespace bronze::runtime {

static_assert(offsetof(BigIntHeader, limbCount) == BRONZE_ABI_BIGINT_LIMB_COUNT_OFFSET);
static_assert(offsetof(BigIntHeader, negative) == BRONZE_ABI_BIGINT_NEGATIVE_OFFSET);
static_assert(sizeof(BigIntHeader) == BRONZE_ABI_BIGINT_LIMBS_OFFSET);

namespace bigint_detail {

Value rtMakeBigIntFromLimbs(const uint64_t* limbs, size_t n, bool negative) {
    while (n > 0 && limbs[n - 1] == 0) --n;
    if (n == 0) negative = false;
    const size_t payload = sizeof(uint32_t) * 2 + n * sizeof(uint64_t);
    HeapObjectHeader* raw = rtHeap().allocateLeafUninitialized(payload, Tag::BigInt);
    auto* big = reinterpret_cast<BigIntHeader*>(raw);
    big->limbCount = static_cast<uint32_t>(n);
    big->negative = negative ? 1u : 0u;
    uint64_t* dst = big->limbs();
    switch (n) {
        case 8: dst[7] = limbs[7]; [[fallthrough]];
        case 7: dst[6] = limbs[6]; [[fallthrough]];
        case 6: dst[5] = limbs[5]; [[fallthrough]];
        case 5: dst[4] = limbs[4]; [[fallthrough]];
        case 4: dst[3] = limbs[3]; [[fallthrough]];
        case 3: dst[2] = limbs[2]; [[fallthrough]];
        case 2: dst[1] = limbs[1]; [[fallthrough]];
        case 1: dst[0] = limbs[0]; break;
        case 0: break;
        default: std::memcpy(dst, limbs, n * sizeof(uint64_t)); break;
    }
    return Value::fromBigInt(big);
}

BRONZE_BIGINT_NOINLINE Value rtMakeBigIntFromLimbs1(uint64_t l0, bool negative) {
    return rtMakeBigIntFromLimbs(&l0, 1, negative);
}

BRONZE_BIGINT_NOINLINE Value rtMakeBigIntFromLimbs4(uint64_t l0, uint64_t l1, uint64_t l2, uint64_t l3,
                                                    bool negative) {
    const uint64_t limbs[4] = {l0, l1, l2, l3};
    return rtMakeBigIntFromLimbs(limbs, 4, negative);
}

BRONZE_BIGINT_NOINLINE Value rtMakeBigIntFromLimbs5(uint64_t l0, uint64_t l1, uint64_t l2, uint64_t l3,
                                                    uint64_t l4, bool negative) {
    const uint64_t limbs[5] = {l0, l1, l2, l3, l4};
    return rtMakeBigIntFromLimbs(limbs, 5, negative);
}

BRONZE_BIGINT_NOINLINE Value rtMakeBigIntFromLimbs8(uint64_t l0, uint64_t l1, uint64_t l2, uint64_t l3,
                                                    uint64_t l4, uint64_t l5, uint64_t l6, uint64_t l7,
                                                    bool negative) {
    const uint64_t limbs[8] = {l0, l1, l2, l3, l4, l5, l6, l7};
    return rtMakeBigIntFromLimbs(limbs, 8, negative);
}

}  // namespace bigint_detail

namespace {

using bigint_detail::fastDivModSmall;
using bigint_detail::kFastLimbs;
using bigint_detail::makeBigInt4;
using bigint_detail::makeBigInt5;
using bigint_detail::makeBigInt8;
using bigint_detail::makeBigIntZero;
using bigint_detail::rtMakeBigIntFromLimbs;
using limbs::Machine;

// The message every mixing failure shares. One string, because a program that
// catches one of these catches all of them and the text is what it reads.
constexpr const char* kMixed = "Cannot mix BigInt and other types, use explicit conversions";

#if defined(__GNUC__) || defined(__clang__)
#define BRONZE_NOINLINE [[gnu::noinline]]
#else
#define BRONZE_NOINLINE
#endif

// a[0..an) of up to four limbs, with zeros above them.
struct Four {
    uint64_t limb[4];
    Four(const uint64_t* a, size_t an) noexcept
        : limb{an > 0 ? a[0] : 0, an > 1 ? a[1] : 0, an > 2 ? a[2] : 0, an > 3 ? a[3] : 0} {}
};

limbs::BitOp bitOpOf(BigIntOp op) noexcept {
    return op == BigIntOp::BitAnd ? limbs::BitOp::And : op == BigIntOp::BitOr ? limbs::BitOp::Or : limbs::BitOp::Xor;
}

BRONZE_NOINLINE bool tryFastBigIntBinary(BigIntOp op, Value left, Value right, Value& out) {
    const auto* ab = left.asBigInt<BigIntHeader>();
    const auto* bb = right.asBigInt<BigIntHeader>();
    const uint64_t* a = ab->limbs();
    const uint64_t* b = bb->limbs();
    const size_t an = ab->limbCount;
    const size_t bn = bb->limbCount;
    const bool aneg = ab->negative != 0;
    const bool bneg = bb->negative != 0;

    switch (op) {
        case BigIntOp::Add:
        case BigIntOp::Sub: {
            const bool effBneg = (op == BigIntOp::Sub) ? !bneg : bneg;
            if (bn == 0) {
                out = left;
                return true;
            }
            if (an == 0 && op == BigIntOp::Add) {
                out = right;
                return true;
            }
            if (an > kFastLimbs || bn > kFastLimbs) return false;
            Machine w;
            uint64_t buf[kFastLimbs + 1];
            bool neg;
            const size_t n = limbs::addSigned(w, a, an, aneg, b, bn, effBneg, buf, neg);
            out = rtMakeBigIntFromLimbs(buf, n, neg);
            return true;
        }
        case BigIntOp::Mul: {
            if (an == 0 || bn == 0) {
                out = rtMakeBigIntFromLimbs(nullptr, 0, false);
                return true;
            }
            if (an + bn > kFastLimbs) return false;
            uint64_t prod[kFastLimbs];
            Machine w;
            limbs::multiply(w, a, an, b, bn, prod);
            out = rtMakeBigIntFromLimbs(prod, an + bn, aneg != bneg);
            return true;
        }
        case BigIntOp::Div:
        case BigIntOp::Mod: {
            if (bn == 0) {
                rtThrowRangeError("Division by zero");
                return true;
            }
            if (an > kFastLimbs || bn > kFastLimbs) return false;
            if (Machine::compare(a, an, b, bn) < 0) {
                out = (op == BigIntOp::Div) ? rtMakeBigIntFromLimbs(nullptr, 0, false) : left;
                return true;
            }
            out = fastDivModSmall(op == BigIntOp::Div, a, an, aneg, b, bn, bneg);
            return true;
        }
        case BigIntOp::BitAnd:
        case BigIntOp::BitOr:
        case BigIntOp::BitXor: {
            if (an == 0 || bn == 0) {
                out = op == BigIntOp::BitAnd ? makeBigIntZero() : an == 0 ? right : left;
                return true;
            }
            if (an > kFastLimbs || bn > kFastLimbs) return false;
            uint64_t buf[kFastLimbs + 1];
            Machine w;
            bool neg;
            const size_t n = limbs::bitwise(w, bitOpOf(op), a, an, aneg, b, bn, bneg, buf, neg);
            out = rtMakeBigIntFromLimbs(buf, n, neg);
            return true;
        }
        case BigIntOp::Shr:
        case BigIntOp::Shl: {
            if (an == 0 || bn == 0) {
                out = left;
                return true;
            }
            if (bneg || an > kFastLimbs || bn != 1) return false;
            const uint64_t s = b[0];
            const uint32_t k = static_cast<uint32_t>(s % 64);
            uint64_t buf[kFastLimbs + 2];
            Machine w;
            if (op == BigIntOp::Shr) {
                if (s >= an * 64ULL) {
                    const uint64_t one = 1;
                    out = aneg ? rtMakeBigIntFromLimbs(&one, 1, true) : makeBigIntZero();
                    return true;
                }
                const size_t n = limbs::shiftRight(w, a, an, aneg, static_cast<size_t>(s / 64), k ? &k : nullptr, buf);
                out = rtMakeBigIntFromLimbs(buf, n, aneg);
                return true;
            }
            if (s / 64 + an > kFastLimbs + 1) return false;
            const size_t n = limbs::shiftLeft(w, a, an, static_cast<size_t>(s / 64), k ? &k : nullptr, buf);
            out = rtMakeBigIntFromLimbs(buf, n, aneg);
            return true;
        }
        default:
            return false;
    }
}

}  // namespace

Value rtMakeBigInt(const BigNum& value) {
    const BigLimbs& limbs = value.limbs();
    const size_t payload = sizeof(uint32_t) * 2 + limbs.size() * sizeof(uint64_t);
    HeapObjectHeader* raw = rtHeap().allocateLeafUninitialized(payload, Tag::BigInt);
    auto* big = reinterpret_cast<BigIntHeader*>(raw);
    big->limbCount = static_cast<uint32_t>(limbs.size());
    big->negative = value.isNegative() ? 1u : 0u;
    if (!limbs.empty()) {
        std::memcpy(big->limbs(), limbs.data(), limbs.size() * sizeof(uint64_t));
    }
    return Value::fromBigInt(big);
}

Value rtMakeBigIntFromInt64(int64_t value) {
    if (value == 0) return bigint_detail::rtMakeBigIntFromLimbs(nullptr, 0, false);
    const bool neg = value < 0;
    const uint64_t mag = neg ? (uint64_t{0} - static_cast<uint64_t>(value)) : static_cast<uint64_t>(value);
    return bigint_detail::rtMakeBigIntFromLimbs(&mag, 1, neg);
}

bool rtIsBigInt(Value v) noexcept { return v.isBigInt(); }

BigNum rtBigIntValue(Value v) {
    if (!v.isBigInt()) fatal("internal: rtBigIntValue on a value that is not a BigInt");
    const auto* big = v.asBigInt<BigIntHeader>();
    return BigNum::fromLimbs(big->limbs(), big->limbCount, big->negative != 0);
}

double rtBigIntToNumber(Value v) noexcept {
    if (!v.isBigInt()) fatal("internal: rtBigIntToNumber on a value that is not a BigInt");
    const auto* big = v.asBigInt<BigIntHeader>();
    if (big->limbCount == 0) return 0.0;
    if (big->limbCount == 1) {
        const double mag = static_cast<double>(big->limbs()[0]);
        return big->negative ? -mag : mag;
    }
    return rtBigIntValue(v).toDouble();
}

std::string rtBigIntToString(Value v, int radix) { return rtBigIntValue(v).toString(radix); }

bool rtStringToBigInt(std::string_view text, BigNum& out) {
    return integerTextValue(reinterpret_cast<const unsigned char*>(text.data()), text.size(), out);
}

int rtCompareBigIntWithNumber(Value bigintVal, double number) noexcept {
    if (std::isnan(number)) return BigNum::kUnordered;
    if (std::isinf(number)) return number > 0.0 ? -1 : 1;
    const auto* big = bigintVal.asBigInt<BigIntHeader>();
    const uint32_t n = big->limbCount;
    if (n == 0) return number == 0.0 ? 0 : (number > 0.0 ? -1 : 1);
    if (number == 0.0) return big->negative ? -1 : 1;
    const bool neg = big->negative != 0;
    if (neg != (number < 0.0)) return neg ? -1 : 1;
    const double absNum = std::abs(number);
    constexpr double kTwoPow64 = 18446744073709551616.0;
    if (absNum < kTwoPow64) {
        if (n >= 2) return neg ? -1 : 1;
        const uint64_t limb = big->limbs()[0];
        const uint64_t trunc = static_cast<uint64_t>(absNum);
        int order = 0;
        if (limb != trunc) order = limb < trunc ? -1 : 1;
        else if (absNum > static_cast<double>(trunc)) order = -1;
        return neg ? -order : order;
    }
    return BigNum::compareWithDouble(rtBigIntValue(bigintVal), number);
}

namespace {

// The operator's own name, for the mixing diagnostic. It says WHICH operator
// refused, because `a + b * c` with one stray Number in it otherwise reports a
// failure the reader has to bisect for.
const char* opSpelling(BigIntOp op) noexcept {
    switch (op) {
        case BigIntOp::Add: return "+";
        case BigIntOp::Sub: return "-";
        case BigIntOp::Mul: return "*";
        case BigIntOp::Div: return "/";
        case BigIntOp::Mod: return "%";
        case BigIntOp::Pow: return "**";
        case BigIntOp::BitAnd: return "&";
        case BigIntOp::BitOr: return "|";
        case BigIntOp::BitXor: return "^";
        case BigIntOp::Shl: return "<<";
        case BigIntOp::Shr: return ">>";
        case BigIntOp::UShr: return ">>>";
    }
    return "?";
}

// The RangeError text for the two sizes this core refuses. Not a language
// limit — 6.1.6.2 has none — so it says what it is rather than pretending to
// quote a clause.
Value throwTooLarge() {
    return rtThrowRangeError("Maximum BigInt size exceeded");
}

bool applyError(BigNumError err) {
    switch (err) {
        case BigNumError::None: return false;
        case BigNumError::NegativeExponent:
            rtThrowRangeError("Exponent must be non-negative");
            return true;
        case BigNumError::TooLarge:
            throwTooLarge();
            return true;
        case BigNumError::DivideByZero:
            rtThrowRangeError("Division by zero");
            return true;
        case BigNumError::BadDigits:
            rtThrowError(ErrorKind::SyntaxError, "Cannot convert this string to a BigInt");
            return true;
    }
    return false;
}

BRONZE_NOINLINE bool rtBigIntBinarySlow(BigIntOp op, Value left, Value right, Value& out) {
    const BigNum a = rtBigIntValue(left);
    const BigNum b = rtBigIntValue(right);
    BigNumError err = BigNumError::None;
    BigNum result;
    switch (op) {
        case BigIntOp::Add: result = BigNum::add(a, b); break;
        case BigIntOp::Sub: result = BigNum::sub(a, b); break;
        case BigIntOp::Mul: result = BigNum::mul(a, b); break;
        case BigIntOp::Div:
            if (!BigNum::divmod(a, b, &result, nullptr)) {
                rtThrowRangeError("Division by zero");
                return true;
            }
            break;
        case BigIntOp::Mod:
            if (!BigNum::divmod(a, b, nullptr, &result)) {
                rtThrowRangeError("Division by zero");
                return true;
            }
            break;
        case BigIntOp::Pow: result = BigNum::pow(a, b, err); break;
        case BigIntOp::BitAnd: result = BigNum::bitAnd(a, b); break;
        case BigIntOp::BitOr: result = BigNum::bitOr(a, b); break;
        case BigIntOp::BitXor: result = BigNum::bitXor(a, b); break;
        case BigIntOp::Shl: result = BigNum::shiftLeft(a, b, err); break;
        case BigIntOp::Shr: result = BigNum::shiftRight(a, b, err); break;
        case BigIntOp::UShr: break;
    }
    if (applyError(err)) return true;
    out = rtMakeBigInt(result);
    return true;
}

BRONZE_NOINLINE Value rtBigIntBinaryFallback(BigIntOp op, Value left, Value right) {
    Value out = Value::fromUndefined();
    if (tryFastBigIntBinary(op, left, right, out)) return out;
    rtBigIntBinarySlow(op, left, right, out);
    return out;
}

inline Value bigIntAddSubFast(Value left, Value right, bool negateRight) {
    const auto* ab = left.asBigInt<BigIntHeader>();
    const auto* bb = right.asBigInt<BigIntHeader>();
    const size_t an = ab->limbCount;
    const size_t bn = bb->limbCount;
    if (bn == 0) return left;
    if (an <= 4 && bn <= 4) {
        const Four a(ab->limbs(), an), b(bb->limbs(), bn);
        const bool aneg = ab->negative != 0, bneg = (bb->negative != 0) != negateRight;
        Machine w;
        uint64_t r[5];
        bool neg;
        if (limbs::addSigned(w, a.limb, 4, aneg, b.limb, 4, bneg, r, neg) == 4) r[4] = 0;
        return makeBigInt5(r[0], r[1], r[2], r[3], r[4], neg);
    }
    if (an == 0 && !negateRight) return right;
    return rtBigIntBinaryFallback(negateRight ? BigIntOp::Sub : BigIntOp::Add, left, right);
}

}  // namespace

Value rtBigIntAdd(Value left, Value right) { return bigIntAddSubFast(left, right, false); }

Value rtBigIntSub(Value left, Value right) { return bigIntAddSubFast(left, right, true); }

Value rtBigIntMul(Value left, Value right) {
    const auto* ab = left.asBigInt<BigIntHeader>();
    const auto* bb = right.asBigInt<BigIntHeader>();
    const size_t an = ab->limbCount;
    const size_t bn = bb->limbCount;
    if (an == 0 || bn == 0) return makeBigIntZero();
    if (an <= 4 && bn <= 4) {
        const Four a(ab->limbs(), an), b(bb->limbs(), bn);
        const bool neg = ab->negative != bb->negative;
        Machine w;
        if (an == 1 || bn == 1) {
            uint64_t r[5];
            limbs::multiply(w, an == 1 ? a.limb : b.limb, 1, an == 1 ? b.limb : a.limb, 4, r);
            return makeBigInt5(r[0], r[1], r[2], r[3], r[4], neg);
        }
        uint64_t r[8];
        limbs::multiply(w, a.limb, 4, b.limb, 4, r);
        return makeBigInt8(r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], neg);
    }
    return rtBigIntBinaryFallback(BigIntOp::Mul, left, right);
}

BRONZE_NOINLINE Value throwBigIntDivByZero() {
    rtThrowRangeError("Division by zero");
    return Value::fromUndefined();
}

Value rtBigIntMod(Value left, Value right) {
    const auto* ab = left.asBigInt<BigIntHeader>();
    const auto* bb = right.asBigInt<BigIntHeader>();
    const size_t an = ab->limbCount;
    const size_t bn = bb->limbCount;
    if (bn == 0) return throwBigIntDivByZero();
    if (an <= kFastLimbs && bn <= kFastLimbs) {
        const uint64_t* a = ab->limbs();
        const uint64_t* b = bb->limbs();
        if (Machine::compare(a, an, b, bn) < 0) return left;
        return fastDivModSmall(false, a, an, ab->negative != 0, b, bn, bb->negative != 0);
    }
    return rtBigIntBinaryFallback(BigIntOp::Mod, left, right);
}

bool rtBigIntBinary(BigIntOp op, Value left, Value right, Value& out) {
    const bool leftBig = left.isBigInt();
    const bool rightBig = right.isBigInt();
    if (!leftBig && !rightBig) return false;
    out = Value::fromUndefined();
    if (leftBig != rightBig) {
        rtThrowTypeError(std::string(kMixed) + " (the '" + opSpelling(op) +
                         "' operator needs two BigInts or two Numbers)");
        return true;
    }
    if (op == BigIntOp::UShr) {
        rtThrowTypeError("BigInts have no unsigned right shift, use >> instead");
        return true;
    }
    switch (op) {
        case BigIntOp::Add: out = rtBigIntAdd(left, right); return true;
        case BigIntOp::Sub: out = rtBigIntSub(left, right); return true;
        case BigIntOp::Mul: out = rtBigIntMul(left, right); return true;
        case BigIntOp::Mod: out = rtBigIntMod(left, right); return true;
        default: break;
    }
    if (tryFastBigIntBinary(op, left, right, out)) return true;
    return rtBigIntBinarySlow(op, left, right, out);
}

bool rtBigIntNegate(Value operand, Value& out) {
    if (!operand.isBigInt()) return false;
    out = rtMakeBigInt(BigNum::negate(rtBigIntValue(operand)));
    return true;
}

bool rtBigIntBitNot(Value operand, Value& out) {
    if (!operand.isBigInt()) return false;
    out = rtMakeBigInt(BigNum::bitNot(rtBigIntValue(operand)));
    return true;
}

std::string rtBigIntDecimalOfRawBits64(uint64_t bits, bool isSigned) {
    // Sixty-four bits fit a machine integer, so no BigNum is needed and none is
    // built: the two-s complement reinterpretation is well defined in C++20 and
    // is exactly what 25.3.1.6 says the bytes mean.
    if (!isSigned) return std::to_string(bits);
    return std::to_string(static_cast<int64_t>(bits));
}

Value rtBigIntFromRawBits64(uint64_t bits, bool isSigned) {
    if (!isSigned) return rtMakeBigInt(BigNum::fromUint64(bits));
    // Through the unsigned MAGNITUDE, because negating INT64_MIN is undefined
    // behaviour and it is exactly the value the sign edge tests.
    if ((bits >> 63) == 0) return rtMakeBigInt(BigNum::fromUint64(bits));
    const uint64_t magnitude = ~bits + 1ULL;
    return rtMakeBigInt(BigNum::negate(BigNum::fromUint64(magnitude)));
}

bool rtBigIntToRawBits64(Value v, uint64_t& out) {
    BigNum converted;
    // 7.1.13, whose table has no Number row: `a[0] = 1` on a BigInt64Array is a
    // TypeError, and that is the whole reason these two views are a separate
    // element KIND rather than two more widths.
    if (!rtToBigInt(v, converted)) return false;
    BigNumError err = BigNumError::None;
    const BigNum wrapped = BigNum::asUintN(64, converted, err);
    if (err != BigNumError::None) {
        rtThrowRangeError("Maximum BigInt size exceeded");
        return false;
    }
    out = 0;
    wrapped.magnitudeToUint64(out);
    // Signed and unsigned store the SAME eight bytes; only the read direction
    // has to know which it is.
    return true;
}

}  // namespace bronze::runtime
