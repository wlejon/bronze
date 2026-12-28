// The arithmetic, bitwise and shift operators over boxed operands, minus `+`:
// what runtime/arithmetic.h says of each, over the runtime's world.
//
// `+` is rt_convert.cpp's `bronze_dynamic_add`, beside the joining of strings
// that it needs.
//
// The number/number case is inlined at the call site (il2mir's
// il_lowering_ops.cpp), so a call into this file means an operand was a string,
// an object, a BigInt or a Symbol. Nothing a typed numeric path emits reaches
// here.

#include <cstdint>

#include "abi/bronze_abi.h"
#include "runtime/arithmetic_world.h"
#include "runtime/bigint.h"
#include "runtime/fatal.h"
#include "runtime/rt_state.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

template <ArithOp Op>
uint64_t binary(uint64_t l, uint64_t r) {
    ArithmeticWorld world;
    return arithmetic<Op>(world, Value(l), Value(r)).rawBits();
}

}  // namespace

extern "C" {

uint64_t bronze_dynamic_sub(uint64_t l, uint64_t r) { return binary<ArithOp::Sub>(l, r); }
uint64_t bronze_dynamic_mul(uint64_t l, uint64_t r) { return binary<ArithOp::Mul>(l, r); }
uint64_t bronze_dynamic_div(uint64_t l, uint64_t r) { return binary<ArithOp::Div>(l, r); }
uint64_t bronze_dynamic_mod(uint64_t l, uint64_t r) { return binary<ArithOp::Mod>(l, r); }
uint64_t bronze_dynamic_pow(uint64_t l, uint64_t r) { return binary<ArithOp::Pow>(l, r); }

uint64_t bronze_dynamic_bitand(uint64_t l, uint64_t r) { return binary<ArithOp::BitAnd>(l, r); }
uint64_t bronze_dynamic_bitor(uint64_t l, uint64_t r) { return binary<ArithOp::BitOr>(l, r); }
uint64_t bronze_dynamic_bitxor(uint64_t l, uint64_t r) { return binary<ArithOp::BitXor>(l, r); }
uint64_t bronze_dynamic_shl(uint64_t l, uint64_t r) { return binary<ArithOp::Shl>(l, r); }
uint64_t bronze_dynamic_shr(uint64_t l, uint64_t r) { return binary<ArithOp::Shr>(l, r); }
uint64_t bronze_dynamic_ushr(uint64_t l, uint64_t r) { return binary<ArithOp::UShr>(l, r); }

uint64_t bronze_dynamic_neg(uint64_t bits) {
    ArithmeticWorld world;
    return negate(world, Value(bits)).rawBits();
}

uint64_t bronze_dynamic_bitnot(uint64_t bits) {
    ArithmeticWorld world;
    return bitwiseNot(world, Value(bits)).rawBits();
}

// 7.1.3 ToNumeric on its own, which a postfix update needs because 13.4.3.1
// yields the COERCED old value: `let s = "5"; s++` evaluates to the number 5,
// not to the string.
uint64_t bronze_to_numeric(uint64_t bits) {
    ArithmeticWorld world;
    return toNumeric(world, Value(bits)).rawBits();
}

// The operand has already been through ToNumeric at the call site, so it is a
// Number or a BigInt and nothing else.
uint64_t bronze_numeric_step(uint64_t bits, bool increment) {
    ArithmeticWorld world;
    return numericStep(world, Value(bits), increment).rawBits();
}

// A BigInt literal, from the key-pool index of its source text. Parsed rather
// than stored as bits because a literal has no width bound; a fresh object per
// evaluation is unobservable, since a BigInt is immutable and `===` compares
// its VALUE.
uint64_t bronze_bigint_literal(uint32_t keyIndex) {
    BigNum value;
    if (!rtStringToBigInt(rtKeyString(keyIndex), value)) {
        // The parser has already validated every digit, so this is a drift
        // between it and StringToBigInt rather than anything a program did.
        fatal("internal: a BigInt literal's text did not parse");
    }
    return rtMakeBigInt(value).rawBits();
}

}  // extern "C"

}  // namespace bronze::runtime
