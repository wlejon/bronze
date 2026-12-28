// The operators whose meaning is an ALGORITHM rather than a machine
// instruction: ToInt32, exponentiation, the four relational comparisons,
// abstract (loose) equality, `typeof`, `instanceof` and `in`.
//
// Each of these is a numbered sequence of steps in ECMA-262 that no single
// target instruction implements. ToInt32 is the clearest case — `fptosi` is
// poison for a double outside the int32 range, while the language demands a
// wraparound modulo 2^32 — so the conversion is a call and the arithmetic
// around it is not.
//
// The comparisons are the ones that run USER CODE. 13.10.1 step 1 and 7.2.14
// steps 11-12 both call ToPrimitive, so `a < b` and `a == b` can collect and can
// throw — which is why both are written over rooted operands and why the `==`
// restart the spec spells as recursion is a loop over two root slots here.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <brass/runtime/fast_trig.hpp>


#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/bigint.h"
#include "runtime/env.h"
#include "runtime/intrinsic_additions.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/iterator.h"
#include "runtime/loose_eq.h"
#include "runtime/namespace.h"
#include "runtime/native_base.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/proxy.h"
#include "runtime/regexp.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/typed_array.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_state.h"
#include "runtime/tls_block.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime {
namespace {

// ECMA-262 7.1.6 ToInt32, spelled out because no cast does it: the double is
// truncated toward zero, reduced modulo 2^32, and the result reinterpreted as
// a signed 32-bit integer. NaN and both infinities have no integer part at
// all and convert to +0, which is what makes `NaN | 0` zero rather than
// undefined behaviour.
int32_t toInt32(double d) {
    // Below 2^63 in magnitude the truncation fits an int64_t, whose low 32
    // bits are the modulo-2^32 reduction: every double a program's integer
    // arithmetic makes, without fmod.
    if (std::fabs(d) < 9223372036854775808.0) {
        return static_cast<int32_t>(static_cast<uint32_t>(static_cast<int64_t>(d)));
    }
    if (!std::isfinite(d)) return 0;
    const double truncated = std::trunc(d);
    // std::fmod keeps the sign of the dividend, so the residue is in
    // (-2^32, 2^32); the cast to uint32_t is the modulo-2^32 reduction and
    // the cast back is the signed reinterpretation. Going through uint32_t
    // matters: a direct (int32_t) cast of an out-of-range double is UB.
    const double residue = std::fmod(truncated, 4294967296.0);
    return static_cast<int32_t>(static_cast<uint32_t>(
        static_cast<int64_t>(residue < 0 ? residue + 4294967296.0 : residue)));
}

// The strings `typeof` can produce, made once and rooted for the life of the
// program. A fresh heap string per evaluation would put an allocation — and so
// a possible collection — inside an operator that cannot fail.
constexpr int kTypeOfCount = 8;
thread_local Value g_typeofStrings[kTypeOfCount] = {};
thread_local bool g_typeofReady = false;

enum TypeOfKind { kUndefined, kObject, kBoolean, kNumber, kString, kFunction, kSymbol, kBigInt };

static_assert(sizeof(Value) == sizeof(uint64_t));

Value typeofString(TypeOfKind kind) {
    if (!g_typeofReady) {
        static const char* const kNames[kTypeOfCount] = {
            "undefined", "object", "boolean", "number", "string", "function", "symbol", "bigint"};
        for (int i = 0; i < kTypeOfCount; ++i) {
            const uint32_t keyIdx =
                bronze_register_key_string_len(kNames[i], std::strlen(kNames[i]));
            g_typeofStrings[i] = Value::fromString(rtKeyHeader(keyIdx));
        }
        g_typeofReady = true;
    }
    bronze_tls_block_addr()->typeof_strings = reinterpret_cast<uint64_t*>(g_typeofStrings);
    return g_typeofStrings[kind];
}

// ECMA-262 7.2.3 IsCallable, which `typeof`, `instanceof` and @@hasInstance
// all ask. A function object — or a Proxy whose target was callable when it
// was created, which 10.5.14 makes callable in exactly the same sense, and
// which is why the question lives beside the proxy (runtime/proxy.h).
bool isCallable(Value v) {
    return rtIsCallableValue(v);
}

// ECMA-262 13.10.1 IsLessThan, whose result is a Boolean **or undefined**.
// The third answer is the whole reason the four operators are not one compare
// and its negation: 13.10 maps undefined to false for every one of them, while
// `!` maps it to true for two of them.
enum class LessThan { False, True, Undefined };

// `x < y` in the spec's own terms.
//
// `leftFirst` is 13.10.1's own flag, and it is observable now that step 1 runs
// user code: `a > b` converts `a` before `b` even though it asks
// IsLessThan(b, a), so the operand order of the two `valueOf` calls follows the
// SOURCE and not the argument list. Both operands are rooted before either
// conversion runs, because the second call can collect and move what the first
// returned — the two-object comparison is where that shows up.
//
// Step 4 is ToNumeric rather than ToNumber, which is the seam a BigInt lands on:
// its else-branch compares a mathematical value, not a double, so the two
// conversions below become one numeric-kind dispatch rather than growing a case.
LessThan isLessThan(Rooted<Value>& x, Rooted<Value>& y, bool leftFirst) {
    // Two numbers convert to themselves, so the whole algorithm collapses to
    // the compare — and this is the shape inference-typed code that stayed
    // boxed arrives in.
    if (x.get().isNumber() && y.get().isNumber()) {
        const double nx = x.get().asNumber();
        const double ny = y.get().asNumber();
        if (std::isnan(nx) || std::isnan(ny)) return LessThan::Undefined;
        return nx < ny ? LessThan::True : LessThan::False;
    }
    Rooted<Value> px{Value::fromUndefined()};
    Rooted<Value> py{Value::fromUndefined()};
    if (leftFirst) {
        px.set(rtToPrimitive(x, ToPrimitiveHint::Number));
        py.set(rtToPrimitive(y, ToPrimitiveHint::Number));
    } else {
        py.set(rtToPrimitive(y, ToPrimitiveHint::Number));
        px.set(rtToPrimitive(x, ToPrimitiveHint::Number));
    }
    // Step 3: both Strings, compared by code unit with NOTHING converted. It
    // comes before ToNumeric, which is why `"2" < "10"` is true where
    // `2 < 10` is false — the digits are never read as digits.
    if (px.get().isString() && py.get().isString()) {
        return px.get().asString<StringHeader>()->lessThan(*py.get().asString<StringHeader>())
                   ? LessThan::True
                   : LessThan::False;
    }
    // Steps 3.c and 3.d: a BigInt against a STRING parses the string with
    // StringToBigInt rather than with ToNumber, and a string that is not a
    // StringIntegerLiteral makes the whole comparison *undefined* — so
    // `1n < "2"` is true and `1n < "2x"` is false for every one of the four
    // operators. These come before step 4 for the same reason step 3 does.
    if (px.get().isBigInt() && py.get().isString()) {
        BigNum rhs;
        if (!rtStringToBigInt(rtNumericChars(py.get().asString<StringHeader>()), rhs)) {
            return LessThan::Undefined;
        }
        return BigNum::compare(rtBigIntValue(px.get()), rhs) < 0 ? LessThan::True
                                                                 : LessThan::False;
    }
    if (px.get().isString() && py.get().isBigInt()) {
        BigNum lhs;
        if (!rtStringToBigInt(rtNumericChars(px.get().asString<StringHeader>()), lhs)) {
            return LessThan::Undefined;
        }
        return BigNum::compare(lhs, rtBigIntValue(py.get())) < 0 ? LessThan::True
                                                                 : LessThan::False;
    }
    if (px.get().isBigInt() && py.get().isBigInt()) {
        return rtCompareBigInts(px.get(), py.get()) < 0 ? LessThan::True : LessThan::False;
    }
    // Step 4's mixed BigInt/Number arm, which compares MATHEMATICAL values —
    // the one place the two numeric types meet without an error. It is exact by
    // construction: `9007199254740993n < 9007199254740992` is false and
    // `9007199254740993n > 9007199254740992` is true, which converting either
    // side to the other's type could not both give.
    if (px.get().isBigInt() || py.get().isBigInt()) {
        const bool leftIsBig = px.get().isBigInt();
        const double other = rtToNumber(leftIsBig ? py.get() : px.get());
        const int order = leftIsBig ? rtCompareBigIntWithNumber(px.get(), other)
                                    : -rtCompareBigIntWithNumber(py.get(), other);
        if (order == BigNum::kUnordered || order == -BigNum::kUnordered) {
            return LessThan::Undefined;
        }
        return order < 0 ? LessThan::True : LessThan::False;
    }
    // Step 4, the else-branch: ToNumeric on both, and step 4.c's undefined for
    // a NaN on either side — which includes the case where one operand is a
    // string that does not parse as a number. Both operands are primitive by
    // now, so neither conversion can allocate; a Symbol is the one that raises.
    const double nx = rtToNumber(px.get());
    const double ny = rtToNumber(py.get());
    if (std::isnan(nx) || std::isnan(ny)) return LessThan::Undefined;
    return nx < ny ? LessThan::True : LessThan::False;
}

// What `==` (runtime/loose_eq.h) runs over in the runtime: Values in roots, and
// the conversions and comparisons their own files define.
struct LooseEqWorld {
    using Slot = Rooted<Value>;
    using Integer = BigNum;

    static double toNumber(Value v) { return rtToNumber(v); }
    static Value number(double d) { return Value::fromDouble(d); }
    static bool sameText(Value a, Value b) {
        return a.asString<StringHeader>()->equals(*b.asString<StringHeader>());
    }
    static bool sameBits(Value a, Value b) { return a.rawBits() == b.rawBits(); }
    static bool sameBigInt(Value a, Value b) { return rtCompareBigInts(a, b) == 0; }
    static bool textToBigInt(Value v, BigNum& out) {
        return rtStringToBigInt(rtNumericChars(v.asString<StringHeader>()), out);
    }
    static bool bigIntIsInteger(Value v, const BigNum& i) {
        return BigNum::compare(rtBigIntValue(v), i) == 0;
    }
    static bool bigIntIsNumber(Value v, double n) { return rtCompareBigIntWithNumber(v, n) == 0; }
    static void toPrimitive(Slot& slot) { slot.set(rtToPrimitive(slot, ToPrimitiveHint::Default)); }
    [[noreturn]] static void noProgress() {
        fatal("internal: '==' failed to reach an answer (its restarts must strictly reduce "
              "what is left to convert, and one of them did not)");
    }
};

}  // namespace

double rtExponentiate(double base, double exponent) {
    // ECMA-262 Number::exponentiate is not C's pow. std::pow(1, NaN) is 1
    // and std::pow(-1, inf) is 1; the language says both are NaN, and a
    // program that branches on `x ** y` being NaN can tell the difference.
    if (std::isnan(exponent)) return std::numeric_limits<double>::quiet_NaN();
    if (std::abs(base) == 1.0 && std::isinf(exponent)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    // brass's pow, node's bits: the platform's differs from one platform to the
    // next in the last bit.
    return brass::math::pow_f64(base, exponent);
}

extern "C" {

int32_t bronze_to_int32_f64(double d) { return toInt32(d); }

int32_t bronze_to_uint8_clamp_f64(double d) {
    return static_cast<int32_t>(static_cast<uint8_t>(toUint8Clamp(d)));
}

int32_t bronze_to_int32(uint64_t bits) {
    // ToNumber first (7.1.6 step 1), which is where a string operand is parsed —
    // `"12" & 10` is 8, not NaN-and-therefore-0 — and where an object runs
    // ToPrimitive, so `({valueOf: () => 5}) | 0` is 5. Only the boxed form of
    // `to.int32` reaches here, and `il::canThrow` marks exactly that form.
    // A Number needs no ToNumber: natives (Math.imul) call this per operand.
    if (bits <= BRONZE_ABI_NUMBER_MAX_BITS) {
        double d;
        std::memcpy(&d, &bits, sizeof d);
        return toInt32(d);
    }
    return toInt32(rtToNumber(Value(bits)));
}

double bronze_pow(double base, double exponent) {
    recordHelperCall("bronze_pow");
    return rtExponentiate(base, exponent);
}

uint64_t bronze_typeof(uint64_t bits) {
    recordHelperCall("bronze_typeof");
    Value v(bits);
    // `null` first, and reported as "object": ECMA-262's oldest wart, kept
    // because every engine keeps it and programs test for it.
    if (v.isNull()) return typeofString(kObject).rawBits();
    if (v.isUndefined() || v.isHole()) return typeofString(kUndefined).rawBits();
    if (v.isBool()) return typeofString(kBoolean).rawBits();
    if (v.isNumber() || v.isInt32()) return typeofString(kNumber).rawBits();
    if (v.isString()) return typeofString(kString).rawBits();
    if (v.isSymbol()) return typeofString(kSymbol).rawBits();
    // 13.5.3's table gained a row with the type: "bigint", and it is the whole
    // reason a BigInt is its own TAG rather than a heap kind under Tag::Object
    // — this question has to be answerable from the bits.
    if (v.isBigInt()) return typeofString(kBigInt).rawBits();
    if (isCallable(v)) return typeofString(kFunction).rawBits();
    return typeofString(kObject).rawBits();
}

bool bronze_is_callable(uint64_t bits) {
    NoGcScope noGc;
    return rtIsCallableValue(Value(bits));
}

// The four relational operators of ECMA-262 13.10, each written as the
// standard writes it: one IsLessThan call, with the operands in the order that
// clause gives, and its undefined folded to false.
//
// The pairing is what matters. `a < b` and `a >= b` ask IsLessThan(a, b);
// `a > b` and `a <= b` ask IsLessThan(b, a). Within a pair the two operators
// differ only in which of the three answers they call true — and `<=` calls
// true exactly one of them, so the undefined a NaN produces lands on false
// where a negation of the boolean would have put it on true.
//
// The LeftFirst argument is what keeps the SWAPPED pair honest: `a > b` hands
// IsLessThan (b, a) and false, so the conversions still run on `a` first, which
// is the order a program with a `valueOf` on both sides can watch.
// The operands IsLessThan converts to Numbers with no user code and nothing
// allocated (7.1.1 ToPrimitive leaves a primitive alone, 7.1.4 ToNumber):
// a Number, undefined (NaN), null (+0) and a Boolean. A pair of them is
// compared here, without the roots and the conversions the general path
// opens; three.js compares an undefined field with 0 on every draw. The C++
// comparison of a NaN is false, which is each operator's answer for
// IsLessThan's undefined.
static inline bool plainRelNumber(Value v, double& out) {
    if (v.isNumber()) {
        out = v.asNumber();
        return true;
    }
    if (v.isUndefined()) {
        out = std::numeric_limits<double>::quiet_NaN();
        return true;
    }
    if (v.isNull()) {
        out = 0.0;
        return true;
    }
    if (v.isBool()) {
        out = v.asBool() ? 1.0 : 0.0;
        return true;
    }
    return false;
}

bool bronze_rel_lt(uint64_t aBits, uint64_t bBits) {
    recordHelperCall("bronze_rel_lt");
    double na, nb;
    if (plainRelNumber(Value(aBits), na) && plainRelNumber(Value(bBits), nb)) return na < nb;
    if (Value(aBits).isBigInt() && Value(bBits).isBigInt()) {
        return rtCompareBigInts(Value(aBits), Value(bBits)) < 0;
    }
    Rooted<Value> a{Value(aBits)};
    Rooted<Value> b{Value(bBits)};
    return isLessThan(a, b, /*leftFirst=*/true) == LessThan::True;
}

bool bronze_rel_gt(uint64_t aBits, uint64_t bBits) {
    recordHelperCall("bronze_rel_gt");
    double na, nb;
    if (plainRelNumber(Value(aBits), na) && plainRelNumber(Value(bBits), nb)) return na > nb;
    if (Value(aBits).isBigInt() && Value(bBits).isBigInt()) {
        return rtCompareBigInts(Value(aBits), Value(bBits)) > 0;
    }
    Rooted<Value> a{Value(aBits)};
    Rooted<Value> b{Value(bBits)};
    return isLessThan(b, a, /*leftFirst=*/false) == LessThan::True;
}

bool bronze_rel_le(uint64_t aBits, uint64_t bBits) {
    recordHelperCall("bronze_rel_le");
    double na, nb;
    if (plainRelNumber(Value(aBits), na) && plainRelNumber(Value(bBits), nb)) return na <= nb;
    if (Value(aBits).isBigInt() && Value(bBits).isBigInt()) {
        return rtCompareBigInts(Value(aBits), Value(bBits)) <= 0;
    }
    Rooted<Value> a{Value(aBits)};
    Rooted<Value> b{Value(bBits)};
    return isLessThan(b, a, /*leftFirst=*/false) == LessThan::False;
}

bool bronze_rel_ge(uint64_t aBits, uint64_t bBits) {
    recordHelperCall("bronze_rel_ge");
    double na, nb;
    if (plainRelNumber(Value(aBits), na) && plainRelNumber(Value(bBits), nb)) return na >= nb;
    if (Value(aBits).isBigInt() && Value(bBits).isBigInt()) {
        return rtCompareBigInts(Value(aBits), Value(bBits)) >= 0;
    }
    Rooted<Value> a{Value(aBits)};
    Rooted<Value> b{Value(bBits)};
    return isLessThan(a, b, /*leftFirst=*/true) == LessThan::False;
}

bool bronze_loose_eq(uint64_t aBits, uint64_t bBits) {
    recordHelperCall("bronze_loose_eq");
    Rooted<Value> a{Value(aBits)};
    Rooted<Value> b{Value(bBits)};
    LooseEqWorld world;
    return looselyEqual(world, a, b);
}

}  // extern "C"

}  // namespace bronze::runtime
