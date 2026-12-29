#pragma once

#include <cmath>
#include <cstdint>

#include "abi/bronze_abi.h"
#include "runtime/arithmetic.h"
#include "runtime/bigint.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_state.h"
#include "runtime/value.h"
#include "support/number_world.h"

namespace bronze::runtime {

constexpr BigIntOp bigIntOpOf(ArithOp op) { return static_cast<BigIntOp>(op); }
static_assert(bigIntOpOf(ArithOp::Add) == BigIntOp::Add && bigIntOpOf(ArithOp::Sub) == BigIntOp::Sub &&
              bigIntOpOf(ArithOp::Mul) == BigIntOp::Mul && bigIntOpOf(ArithOp::Div) == BigIntOp::Div &&
              bigIntOpOf(ArithOp::Mod) == BigIntOp::Mod && bigIntOpOf(ArithOp::Pow) == BigIntOp::Pow &&
              bigIntOpOf(ArithOp::BitAnd) == BigIntOp::BitAnd && bigIntOpOf(ArithOp::BitOr) == BigIntOp::BitOr &&
              bigIntOpOf(ArithOp::BitXor) == BigIntOp::BitXor && bigIntOpOf(ArithOp::Shl) == BigIntOp::Shl &&
              bigIntOpOf(ArithOp::Shr) == BigIntOp::Shr && bigIntOpOf(ArithOp::UShr) == BigIntOp::UShr);

// What arithmetic.h runs over in the runtime: Values in roots, and the
// conversions and operations their own files define. `concat` is each user's of
// `add`: a plain `+` makes a string, a chain of them extends one.
struct ArithmeticWorld {
    using Value = bronze::Value;
    using Slot = Rooted<Value>;
    using Number = double;

    static double numberOf(Value v) { return v.asNumber(); }
    static double toNumber(Value v) { return rtToNumber(v); }
    static Value box(double d) { return Value::fromDouble(d); }
    static void toPrimitive(Slot& slot) { slot.set(rtToPrimitive(slot, ToPrimitiveHint::Default)); }
    static void toPrimitiveNumber(Slot& slot) { slot.set(rtToPrimitive(slot, ToPrimitiveHint::Number)); }

    template <ArithOp Op>
    static double numberBinary(double a, double b) {
        if constexpr (Op == ArithOp::Add) return a + b;
        else if constexpr (Op == ArithOp::Sub) return a - b;
        else if constexpr (Op == ArithOp::Mul) return a * b;
        else if constexpr (Op == ArithOp::Div) return a / b;
        // The result takes the DIVIDEND's sign.
        else if constexpr (Op == ArithOp::Mod) return numberRemainder(a, b);
        // The one exponentiation algorithm, shared with `Math.pow`: C's pow
        // disagrees with the language at `pow(1, NaN)` and `pow(-1, inf)`.
        else if constexpr (Op == ArithOp::Pow) return rtExponentiate(a, b);
        else return bitwise<Op>(bronze_to_int32_f64(a), bronze_to_int32_f64(b));
    }
    // ToInt32 of both operands (ToUint32 for the shift count's low five bits,
    // which are the same bits), and the Number the int32 result is.
    template <ArithOp Op>
    static double bitwise(int32_t a, int32_t b) {
        const uint32_t count = static_cast<uint32_t>(b) & 31u;
        if constexpr (Op == ArithOp::BitAnd) return a & b;
        else if constexpr (Op == ArithOp::BitOr) return a | b;
        else if constexpr (Op == ArithOp::BitXor) return a ^ b;
        // Through uint32_t: a left shift that overflows a signed int32 is
        // undefined in C++ and defined (modulo 2^32) in the language.
        else if constexpr (Op == ArithOp::Shl) return static_cast<int32_t>(static_cast<uint32_t>(a) << count);
        else if constexpr (Op == ArithOp::Shr) return a >> count;
        // The one whose result is ToUint32: `-1 >>> 0` is 4294967295.
        else return static_cast<uint32_t>(a) >> count;
    }
    static double negated(double d) { return -d; }
    static double complement(double d) { return ~bronze_to_int32_f64(d); }
    static double stepped(double d, bool up) { return d + (up ? 1.0 : -1.0); }

    template <ArithOp Op>
    static Value bigIntBinary(Value a, Value b) {
        if constexpr (Op == ArithOp::Add) return rtBigIntAdd(a, b);
        else if constexpr (Op == ArithOp::Sub) return rtBigIntSub(a, b);
        else if constexpr (Op == ArithOp::Mul) return rtBigIntMul(a, b);
        else if constexpr (Op == ArithOp::Mod) return rtBigIntMod(a, b);
        else {
            Value out = Value::fromUndefined();
            rtBigIntBinary(bigIntOpOf(Op), a, b, out);
            return out;
        }
    }
    static Value bigIntNegated(Value v) {
        Value out = Value::fromUndefined();
        rtBigIntNegate(v, out);
        return out;
    }
    static Value bigIntComplement(Value v) {
        Value out = Value::fromUndefined();
        rtBigIntBitNot(v, out);
        return out;
    }
    static Value bigIntStepped(Value v, bool up) {
        // The 1n allocates and can therefore collect.
        Rooted<Value> operand{v};
        const Value one = rtMakeBigIntFromInt64(1);
        return up ? rtBigIntAdd(operand.get(), one) : rtBigIntSub(operand.get(), one);
    }

    [[noreturn]] static void refuseSymbol() { rtThrowTypeError("Cannot convert a Symbol value to a number"); }
    // One BigInt and one that is none, for the TypeError that names the operator.
    template <ArithOp Op>
    static void refuseMixed(Value a, Value b) {
        Value none = Value::fromUndefined();
        rtBigIntBinary(bigIntOpOf(Op), a, b, none);
    }
};

}  // namespace bronze::runtime
