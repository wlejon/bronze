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

using bigint_detail::cmpMag;
using bigint_detail::fastDivModSmall;
using bigint_detail::kFastLimbs;
using bigint_detail::makeBigInt4;
using bigint_detail::makeBigInt5;
using bigint_detail::makeBigInt8;
using bigint_detail::makeBigIntZero;
using bigint_detail::mul64;
using bigint_detail::rtMakeBigIntFromLimbs;
using bigint_detail::shiftLeftSmall;
using bigint_detail::shiftRightSmall;
using bigint_detail::subMag;

// The message every mixing failure shares. One string, because a program that
// catches one of these catches all of them and the text is what it reads.
constexpr const char* kMixed = "Cannot mix BigInt and other types, use explicit conversions";

#if defined(__GNUC__) || defined(__clang__)
#define BRONZE_NOINLINE [[gnu::noinline]]
#else
#define BRONZE_NOINLINE
#endif

inline size_t addMag(const uint64_t* a, size_t an, const uint64_t* b, size_t bn, uint64_t* out) noexcept {
    const size_t maxLen = std::max(an, bn);
    uint64_t carry = 0;
    for (size_t i = 0; i < maxLen; ++i) {
        const uint64_t av = i < an ? a[i] : 0;
        const uint64_t bv = i < bn ? b[i] : 0;
#if defined(__SIZEOF_INT128__)
        const unsigned __int128 sum = static_cast<unsigned __int128>(av) + bv + carry;
        out[i] = static_cast<uint64_t>(sum);
        carry = static_cast<uint64_t>(sum >> 64);
#else
        const uint64_t s1 = av + bv;
        const uint64_t c1 = s1 < av ? 1ULL : 0ULL;
        const uint64_t s2 = s1 + carry;
        const uint64_t c2 = s2 < s1 ? 1ULL : 0ULL;
        out[i] = s2;
        carry = c1 | c2;
#endif
    }
    if (carry) {
        out[maxLen] = carry;
        return maxLen + 1;
    }
    return maxLen;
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
#if defined(__SIZEOF_INT128__)
            if (an == 4 && bn == 4) {
                if (aneg == effBneg) {
                    uint64_t buf[5];
                    unsigned __int128 s = static_cast<unsigned __int128>(a[0]) + b[0];
                    buf[0] = static_cast<uint64_t>(s);
                    s = static_cast<unsigned __int128>(a[1]) + b[1] + (s >> 64);
                    buf[1] = static_cast<uint64_t>(s);
                    s = static_cast<unsigned __int128>(a[2]) + b[2] + (s >> 64);
                    buf[2] = static_cast<uint64_t>(s);
                    s = static_cast<unsigned __int128>(a[3]) + b[3] + (s >> 64);
                    buf[3] = static_cast<uint64_t>(s);
                    buf[4] = static_cast<uint64_t>(s >> 64);
                    out = rtMakeBigIntFromLimbs(buf, buf[4] ? 5 : 4, aneg);
                    return true;
                }
                const int c = cmpMag(a, 4, b, 4);
                if (c == 0) {
                    out = rtMakeBigIntFromLimbs(nullptr, 0, false);
                    return true;
                }
                const uint64_t* hi = (c > 0) ? a : b;
                const uint64_t* lo = (c > 0) ? b : a;
                uint64_t buf[4];
                unsigned __int128 d = static_cast<unsigned __int128>(hi[0]) - lo[0];
                buf[0] = static_cast<uint64_t>(d);
                d = static_cast<unsigned __int128>(hi[1]) - lo[1] - (d >> 127);
                buf[1] = static_cast<uint64_t>(d);
                d = static_cast<unsigned __int128>(hi[2]) - lo[2] - (d >> 127);
                buf[2] = static_cast<uint64_t>(d);
                buf[3] = hi[3] - lo[3] - static_cast<uint64_t>(d >> 127);
                out = rtMakeBigIntFromLimbs(buf, 4, c > 0 ? aneg : effBneg);
                return true;
            }
#endif
            if (an > kFastLimbs || bn > kFastLimbs) return false;
            uint64_t buf[kFastLimbs + 1];
            if (aneg == effBneg) {
                const size_t n = addMag(a, an, b, bn, buf);
                out = rtMakeBigIntFromLimbs(buf, n, aneg);
            } else {
                const int c = cmpMag(a, an, b, bn);
                if (c == 0) {
                    out = rtMakeBigIntFromLimbs(nullptr, 0, false);
                } else if (c > 0) {
                    const size_t n = subMag(a, an, b, bn, buf);
                    out = rtMakeBigIntFromLimbs(buf, n, aneg);
                } else {
                    const size_t n = subMag(b, bn, a, an, buf);
                    out = rtMakeBigIntFromLimbs(buf, n, effBneg);
                }
            }
            return true;
        }
        case BigIntOp::Mul: {
            if (an == 0 || bn == 0) {
                out = rtMakeBigIntFromLimbs(nullptr, 0, false);
                return true;
            }
            if (an == 4 && bn == 4) {
#if defined(__SIZEOF_INT128__)
                uint64_t prod[8];
                {
                    const unsigned __int128 a0 = a[0];
                    unsigned __int128 carry = a0 * b[0];
                    prod[0] = static_cast<uint64_t>(carry);
                    carry = a0 * b[1] + (carry >> 64);
                    prod[1] = static_cast<uint64_t>(carry);
                    carry = a0 * b[2] + (carry >> 64);
                    prod[2] = static_cast<uint64_t>(carry);
                    carry = a0 * b[3] + (carry >> 64);
                    prod[3] = static_cast<uint64_t>(carry);
                    prod[4] = static_cast<uint64_t>(carry >> 64);
                }
                for (size_t i = 1; i < 4; ++i) {
                    const unsigned __int128 ai = a[i];
                    unsigned __int128 carry = ai * b[0] + prod[i];
                    prod[i] = static_cast<uint64_t>(carry);
                    carry = ai * b[1] + prod[i + 1] + (carry >> 64);
                    prod[i + 1] = static_cast<uint64_t>(carry);
                    carry = ai * b[2] + prod[i + 2] + (carry >> 64);
                    prod[i + 2] = static_cast<uint64_t>(carry);
                    carry = ai * b[3] + prod[i + 3] + (carry >> 64);
                    prod[i + 3] = static_cast<uint64_t>(carry);
                    prod[i + 4] = static_cast<uint64_t>(carry >> 64);
                }
                out = rtMakeBigIntFromLimbs(prod, 8, aneg != bneg);
                return true;
#endif
            }
            if (an + bn > kFastLimbs) return false;
            uint64_t prod[kFastLimbs];
            {
                uint64_t carry = 0;
                const uint64_t a0 = a[0];
                for (size_t j = 0; j < bn; ++j) {
                    uint64_t hi = 0, lo = 0;
                    mul64(a0, b[j], hi, lo);
#if defined(__SIZEOF_INT128__)
                    const unsigned __int128 sum = static_cast<unsigned __int128>(lo) + carry;
                    prod[j] = static_cast<uint64_t>(sum);
                    carry = hi + static_cast<uint64_t>(sum >> 64);
#else
                    const uint64_t s = lo + carry;
                    prod[j] = s;
                    carry = hi + (s < lo ? 1ULL : 0ULL);
#endif
                }
                prod[bn] = carry;
            }
            for (size_t i = 1; i < an; ++i) {
                uint64_t carry = 0;
                const uint64_t ai = a[i];
                for (size_t j = 0; j < bn; ++j) {
                    uint64_t hi = 0, lo = 0;
                    mul64(ai, b[j], hi, lo);
#if defined(__SIZEOF_INT128__)
                    const unsigned __int128 sum = static_cast<unsigned __int128>(prod[i + j]) + lo + carry;
                    prod[i + j] = static_cast<uint64_t>(sum);
                    carry = hi + static_cast<uint64_t>(sum >> 64);
#else
                    const uint64_t s1 = prod[i + j] + lo;
                    const uint64_t c1 = s1 < prod[i + j] ? 1ULL : 0ULL;
                    const uint64_t s2 = s1 + carry;
                    const uint64_t c2 = s2 < s1 ? 1ULL : 0ULL;
                    prod[i + j] = s2;
                    carry = hi + c1 + c2;
#endif
                }
                prod[i + bn] = carry;
            }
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
            if (cmpMag(a, an, b, bn) < 0) {
                out = (op == BigIntOp::Div) ? rtMakeBigIntFromLimbs(nullptr, 0, false) : left;
                return true;
            }
            out = fastDivModSmall(op == BigIntOp::Div, a, an, aneg, b, bn, bneg);
            return true;
        }
        case BigIntOp::BitAnd: {
            if (an == 0 || bn == 0) {
                out = rtMakeBigIntFromLimbs(nullptr, 0, false);
                return true;
            }
            if (aneg || bneg || an > kFastLimbs || bn > kFastLimbs) return false;
            const size_t minLen = std::min(an, bn);
            uint64_t buf[kFastLimbs];
            for (size_t i = 0; i < minLen; ++i) buf[i] = a[i] & b[i];
            out = rtMakeBigIntFromLimbs(buf, minLen, false);
            return true;
        }
        case BigIntOp::BitOr: {
            if (bn == 0) {
                out = left;
                return true;
            }
            if (an == 0) {
                out = right;
                return true;
            }
            if (aneg || bneg || an > kFastLimbs || bn > kFastLimbs) return false;
            const size_t maxLen = std::max(an, bn);
            uint64_t buf[kFastLimbs];
            for (size_t i = 0; i < maxLen; ++i) {
                buf[i] = (i < an ? a[i] : 0ULL) | (i < bn ? b[i] : 0ULL);
            }
            out = rtMakeBigIntFromLimbs(buf, maxLen, false);
            return true;
        }
        case BigIntOp::BitXor: {
            if (bn == 0) {
                out = left;
                return true;
            }
            if (an == 0) {
                out = right;
                return true;
            }
            if (aneg || bneg || an > kFastLimbs || bn > kFastLimbs) return false;
            const size_t maxLen = std::max(an, bn);
            uint64_t buf[kFastLimbs];
            for (size_t i = 0; i < maxLen; ++i) {
                buf[i] = (i < an ? a[i] : 0ULL) ^ (i < bn ? b[i] : 0ULL);
            }
            out = rtMakeBigIntFromLimbs(buf, maxLen, false);
            return true;
        }
        case BigIntOp::Shr:
        case BigIntOp::Shl: {
            if (an == 0 || bn == 0) {
                out = left;
                return true;
            }
            if (aneg || bneg || an > kFastLimbs || bn != 1) return false;
            const uint64_t s = b[0];
            if (op == BigIntOp::Shr) {
                if (s >= an * 64ULL) {
                    out = rtMakeBigIntFromLimbs(nullptr, 0, false);
                    return true;
                }
                uint64_t buf[kFastLimbs];
                const size_t n = shiftRightSmall(a, an, static_cast<uint32_t>(s), buf);
                out = rtMakeBigIntFromLimbs(buf, n, false);
                return true;
            }
            const size_t outLimbs = an + static_cast<size_t>((s + 63) / 64);
            if (s > 1024 || outLimbs > kFastLimbs + 1) return false;
            uint64_t buf[kFastLimbs + 2];
            const size_t n = shiftLeftSmall(a, an, static_cast<uint32_t>(s), buf);
            out = rtMakeBigIntFromLimbs(buf, n, false);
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

// 7.1.14 StringToBigInt. The grammar is StringIntegerLiteral: optional
// whitespace, an optional sign on a DECIMAL form only, digits, optional
// whitespace. `0x`/`0o`/`0b` are accepted WITHOUT a sign (a NonDecimalIntegerLiteral
// has none), a legacy octal is not a form at all, and — the case programs
// actually notice — the EMPTY string is 0n, which is what makes `0n == ""` true.
bool rtStringToBigInt(std::string_view text, BigNum& out) {
    static constexpr std::string_view kSpace = " \t\n\r\f\v";
    const size_t begin = text.find_first_not_of(kSpace);
    if (begin == std::string_view::npos) {
        out = BigNum();
        return true;
    }
    const size_t end = text.find_last_not_of(kSpace) + 1;
    std::string_view body = text.substr(begin, end - begin);
    if (body.size() >= 2 && body[0] == '0') {
        int radix = 0;
        switch (body[1]) {
            case 'x': case 'X': radix = 16; break;
            case 'o': case 'O': radix = 8; break;
            case 'b': case 'B': radix = 2; break;
            default: break;
        }
        if (radix != 0) {
            return BigNum::parse(body.substr(2), radix, /*allowSign=*/false, out);
        }
    }
    return BigNum::parse(body, 10, /*allowSign=*/true, out);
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
#if defined(__SIZEOF_INT128__)
    if (an <= 4 && bn <= 4) {
        const uint64_t* b = bb->limbs();
        const bool bneg = bb->negative != 0;
        const bool effBneg = negateRight ? !bneg : bneg;
        const uint64_t b0 = b[0];
        const uint64_t b1 = bn > 1 ? b[1] : 0;
        const uint64_t b2 = bn > 2 ? b[2] : 0;
        const uint64_t b3 = bn > 3 ? b[3] : 0;
        if (an == 0) {
            return negateRight ? makeBigInt4(b0, b1, b2, b3, effBneg) : right;
        }
        const uint64_t* a = ab->limbs();
        const bool aneg = ab->negative != 0;
        const uint64_t a0 = a[0];
        const uint64_t a1 = an > 1 ? a[1] : 0;
        const uint64_t a2 = an > 2 ? a[2] : 0;
        const uint64_t a3 = an > 3 ? a[3] : 0;
        if (aneg == effBneg) {
            unsigned __int128 s = static_cast<unsigned __int128>(a0) + b0;
            const uint64_t r0 = static_cast<uint64_t>(s);
            s = static_cast<unsigned __int128>(a1) + b1 + (s >> 64);
            const uint64_t r1 = static_cast<uint64_t>(s);
            s = static_cast<unsigned __int128>(a2) + b2 + (s >> 64);
            const uint64_t r2 = static_cast<uint64_t>(s);
            s = static_cast<unsigned __int128>(a3) + b3 + (s >> 64);
            const uint64_t r3 = static_cast<uint64_t>(s);
            const uint64_t r4 = static_cast<uint64_t>(s >> 64);
            return makeBigInt5(r0, r1, r2, r3, r4, aneg);
        }
        int c = 0;
        if (a3 != b3) c = a3 > b3 ? 1 : -1;
        else if (a2 != b2) c = a2 > b2 ? 1 : -1;
        else if (a1 != b1) c = a1 > b1 ? 1 : -1;
        else if (a0 != b0) c = a0 > b0 ? 1 : -1;
        if (c == 0) return makeBigIntZero();
        const uint64_t hi0 = c > 0 ? a0 : b0;
        const uint64_t hi1 = c > 0 ? a1 : b1;
        const uint64_t hi2 = c > 0 ? a2 : b2;
        const uint64_t hi3 = c > 0 ? a3 : b3;
        const uint64_t lo0 = c > 0 ? b0 : a0;
        const uint64_t lo1 = c > 0 ? b1 : a1;
        const uint64_t lo2 = c > 0 ? b2 : a2;
        const uint64_t lo3 = c > 0 ? b3 : a3;
        unsigned __int128 d = static_cast<unsigned __int128>(hi0) - lo0;
        const uint64_t r0 = static_cast<uint64_t>(d);
        d = static_cast<unsigned __int128>(hi1) - lo1 - (d >> 127);
        const uint64_t r1 = static_cast<uint64_t>(d);
        d = static_cast<unsigned __int128>(hi2) - lo2 - (d >> 127);
        const uint64_t r2 = static_cast<uint64_t>(d);
        const uint64_t r3 = hi3 - lo3 - static_cast<uint64_t>(d >> 127);
        return makeBigInt4(r0, r1, r2, r3, c > 0 ? aneg : effBneg);
    }
#endif
    if (an == 0 && !negateRight) return right;
    return rtBigIntBinaryFallback(negateRight ? BigIntOp::Sub : BigIntOp::Add, left, right);
}

#if defined(__SIZEOF_INT128__)
inline Value mul1x4Scalar(uint64_t k, const uint64_t* v, size_t n, bool neg) {
    const unsigned __int128 kf = k;
    unsigned __int128 c = kf * v[0];
    const uint64_t r0 = static_cast<uint64_t>(c);
    c = (n > 1 ? kf * v[1] : 0) + (c >> 64);
    const uint64_t r1 = static_cast<uint64_t>(c);
    c = (n > 2 ? kf * v[2] : 0) + (c >> 64);
    const uint64_t r2 = static_cast<uint64_t>(c);
    c = (n > 3 ? kf * v[3] : 0) + (c >> 64);
    const uint64_t r3 = static_cast<uint64_t>(c);
    return makeBigInt5(r0, r1, r2, r3, static_cast<uint64_t>(c >> 64), neg);
}
#endif

}  // namespace

Value rtBigIntAdd(Value left, Value right) { return bigIntAddSubFast(left, right, false); }

Value rtBigIntSub(Value left, Value right) { return bigIntAddSubFast(left, right, true); }

Value rtBigIntMul(Value left, Value right) {
    const auto* ab = left.asBigInt<BigIntHeader>();
    const auto* bb = right.asBigInt<BigIntHeader>();
    const size_t an = ab->limbCount;
    const size_t bn = bb->limbCount;
    if (an == 0 || bn == 0) return makeBigIntZero();
#if defined(__SIZEOF_INT128__)
    if (an <= 4 && bn <= 4) {
        const uint64_t* a = ab->limbs();
        const uint64_t* b = bb->limbs();
        const bool neg = ab->negative != bb->negative;
        if (an == 1) return mul1x4Scalar(a[0], b, bn, neg);
        if (bn == 1) return mul1x4Scalar(b[0], a, an, neg);
        const uint64_t b0 = b[0];
        const uint64_t b1 = b[1];
        const uint64_t b2 = bn > 2 ? b[2] : 0;
        const uint64_t b3 = bn > 3 ? b[3] : 0;

        const unsigned __int128 a0 = a[0];
        unsigned __int128 c = a0 * b0;
        const uint64_t p0 = static_cast<uint64_t>(c);
        c = a0 * b1 + (c >> 64);
        uint64_t p1 = static_cast<uint64_t>(c);
        c = a0 * b2 + (c >> 64);
        uint64_t p2 = static_cast<uint64_t>(c);
        c = a0 * b3 + (c >> 64);
        uint64_t p3 = static_cast<uint64_t>(c);
        uint64_t p4 = static_cast<uint64_t>(c >> 64);

        const unsigned __int128 a1 = a[1];
        c = a1 * b0 + p1;
        p1 = static_cast<uint64_t>(c);
        c = a1 * b1 + p2 + (c >> 64);
        p2 = static_cast<uint64_t>(c);
        c = a1 * b2 + p3 + (c >> 64);
        p3 = static_cast<uint64_t>(c);
        c = a1 * b3 + p4 + (c >> 64);
        p4 = static_cast<uint64_t>(c);
        uint64_t p5 = static_cast<uint64_t>(c >> 64);

        const unsigned __int128 a2 = an > 2 ? a[2] : 0;
        c = a2 * b0 + p2;
        p2 = static_cast<uint64_t>(c);
        c = a2 * b1 + p3 + (c >> 64);
        p3 = static_cast<uint64_t>(c);
        c = a2 * b2 + p4 + (c >> 64);
        p4 = static_cast<uint64_t>(c);
        c = a2 * b3 + p5 + (c >> 64);
        p5 = static_cast<uint64_t>(c);
        uint64_t p6 = static_cast<uint64_t>(c >> 64);

        const unsigned __int128 a3 = an > 3 ? a[3] : 0;
        c = a3 * b0 + p3;
        p3 = static_cast<uint64_t>(c);
        c = a3 * b1 + p4 + (c >> 64);
        p4 = static_cast<uint64_t>(c);
        c = a3 * b2 + p5 + (c >> 64);
        p5 = static_cast<uint64_t>(c);
        c = a3 * b3 + p6 + (c >> 64);
        p6 = static_cast<uint64_t>(c);
        const uint64_t p7 = static_cast<uint64_t>(c >> 64);

        return makeBigInt8(p0, p1, p2, p3, p4, p5, p6, p7, neg);
    }
#endif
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
        if (cmpMag(a, an, b, bn) < 0) return left;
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
