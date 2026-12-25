#include "wasm/compile/lower.h"

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>

// Arithmetic, comparisons and conversions of i32, i64, f32 and f64.

namespace bronze::wasm {

namespace {

constexpr uint32_t code(Op op) { return static_cast<uint32_t>(op); }

// Whether `v` is the literal 1.0, which f32Bits and f64Bits make of its bits.
bool isOne(const Ir* v) {
    const brass::Instruction* cast = v->is_instruction() ? v->defining_instruction() : nullptr;
    if (!cast) return false;
    const bool single = cast->opcode() == brass::Opcode::bitcast_f32_i32;
    if (!single && cast->opcode() != brass::Opcode::bitcast_f64_i64) return false;
    const Ir* bits = cast->operand(0);
    const brass::Instruction* literal = bits->is_instruction() ? bits->defining_instruction() : nullptr;
    if (!literal) return false;
    return single ? literal->opcode() == brass::Opcode::iconst_i32 && literal->imm_i32() == 0x3F800000
                  : literal->opcode() == brass::Opcode::iconst_i64 && literal->imm_i64() == 0x3FF0000000000000;
}

}  // namespace

Ir* FunctionLowering::compareInts(uint32_t relation, Ir* a, Ir* b) {
    switch (relation) {
        case 0: return b_.build_eq(a, b);
        case 1: return b_.build_ne(a, b);
        case 2: return b_.build_slt(a, b);
        case 3: return b_.build_ult(a, b);
        case 4: return b_.build_sgt(a, b);
        case 5: return b_.build_ugt(a, b);
        case 6: return b_.build_sle(a, b);
        case 7: return b_.build_ule(a, b);
        case 8: return b_.build_sge(a, b);
        default: return b_.build_uge(a, b);
    }
}

Ir* FunctionLowering::compareFloats(uint32_t relation, Ir* a, Ir* b) {
    switch (relation) {
        case 0: return b_.build_eq(a, b);
        case 1: return b_.build_ne(a, b);
        case 2: return b_.build_slt(a, b);
        case 3: return b_.build_sgt(a, b);
        case 4: return b_.build_sle(a, b);
        default: return b_.build_sge(a, b);
    }
}

Ir* FunctionLowering::divide(uint32_t kind, Ir* a, Ir* b) {
    const bool wide = a->type() == IrType::i64();
    const auto constant = [&](int64_t v) { return wide ? i64(v) : i32(static_cast<int32_t>(v)); };
    int64_t divisor = 0;
    const bool known = isConstant(b, divisor);
    if (!known || divisor == 0) {
        trapIf(b_.build_eq(b, constant(0)), kind < 2 ? Trap::DivideByZero : Trap::RemainderByZero);
    }
    if (kind == 0 && (!known || divisor == -1)) {
        const int64_t lowest = wide ? std::numeric_limits<int64_t>::min() : std::numeric_limits<int32_t>::min();
        Ir* overflows = b_.build_and(b_.build_eq(b, constant(-1)), b_.build_eq(a, constant(lowest)));
        trapIf(overflows, Trap::DivideUnrepresentable);
    }
    switch (kind) {
        case 0: return b_.build_sdiv(a, b);
        case 1: return b_.build_udiv(a, b);
        case 2: return b_.build_smod(a, b);
        default: return b_.build_umod(a, b);
    }
}

Ir* FunctionLowering::rotate(Ir* v, Ir* amount, bool left) {
    const bool wide = v->type() == IrType::i64();
    const auto constant = [&](int32_t n) { return wide ? i64(n) : i32(n); };
    Ir* mask = constant(wide ? 63 : 31);
    Ir* by = b_.build_and(amount, mask);
    Ir* back = b_.build_and(b_.build_sub(constant(0), by), mask);
    return left ? b_.build_or(b_.build_shl(v, by), b_.build_lshr(v, back))
                : b_.build_or(b_.build_lshr(v, by), b_.build_shl(v, back));
}

Ir* FunctionLowering::signExtend(Ir* v, uint32_t bits) {
    if (v->type() == IrType::i64()) {
        if (bits == 32) return b_.build_sext_i64(b_.build_trunc_i32(v));
        Ir* by = i64(64 - static_cast<int64_t>(bits));
        return b_.build_ashr(b_.build_shl(v, by), by);
    }
    Ir* by = i32(32 - static_cast<int32_t>(bits));
    return b_.build_ashr(b_.build_shl(v, by), by);
}

// ---------------------------------------------------------------- Conversions

// In [0, 2^64).
Ir* FunctionLowering::toUnsigned64(Ir* v) {
    const bool single = v->type() == IrType::f32();
    const auto convert = [&](Ir* x) { return single ? b_.build_fptosi_i64_f32(x) : b_.build_fptosi_i64(x); };
    Ir* half = floatConst(v->type(), 0x1p63);
    Ir* low = convert(v);
    Ir* high = b_.build_xor(convert(b_.build_sub(v, half)), i64(std::numeric_limits<int64_t>::min()));
    return b_.build_select(b_.build_slt(v, half), low, high);
}

Ir* FunctionLowering::fromUnsigned64(Ir* v, bool toF32) {
    const auto convert = [&](Ir* x) { return toF32 ? b_.build_sitofp_f32_i64(x) : b_.build_sitofp_f64_i64(x); };
    // The lowest bit is kept so that rounding the half rounds the whole.
    Ir* half = b_.build_or(b_.build_lshr(v, i64(1)), b_.build_and(v, i64(1)));
    Ir* high = convert(half);
    return b_.build_select(b_.build_slt(v, i64(0)), b_.build_add(high, high), convert(v));
}

Ir* FunctionLowering::truncateFloat(Ir* v, bool toI64, bool isSigned, bool saturating) {
    const IrType from = v->type();
    const bool single = from == IrType::f32();
    const auto convert32 = [&](Ir* x) { return single ? b_.build_fptosi_i32_f32(x) : b_.build_fptosi_i32(x); };
    const auto convert64 = [&](Ir* x) { return single ? b_.build_fptosi_i64_f32(x) : b_.build_fptosi_i64(x); };
    const double end = isSigned ? (toI64 ? 0x1p63 : 0x1p31) : (toI64 ? 0x1p64 : 0x1p32);

    const auto convert = [&]() {
        if (isSigned) return toI64 ? convert64(v) : convert32(v);
        return toI64 ? toUnsigned64(v) : b_.build_trunc_i32(convert64(v));
    };

    if (!saturating) {
        Ir* aboveLow = nullptr;
        if (!isSigned) {
            aboveLow = b_.build_sgt(v, floatConst(from, -1.0));
        } else if (toI64 || single) {
            aboveLow = b_.build_sge(v, floatConst(from, -end));
        } else {
            aboveLow = b_.build_sgt(v, floatConst(from, -end - 1.0));
        }
        Ir* inRange = b_.build_and(aboveLow, b_.build_slt(v, floatConst(from, end)));
        trapIf(b_.build_eq(inRange, i32(0)), Trap::FloatUnrepresentable);
        return convert();
    }

    Ir* tooHigh = b_.build_sge(v, floatConst(from, end));
    Ir* result = convert();
    if (isSigned) {
        // Below the range the conversion answers the least integer already.
        Ir* most = toI64 ? i64(std::numeric_limits<int64_t>::max()) : i32(std::numeric_limits<int32_t>::max());
        result = b_.build_select(tooHigh, most, result);
        return b_.build_select(b_.build_eq(v, v), result, toI64 ? i64(0) : i32(0));
    }
    result = b_.build_select(tooHigh, toI64 ? i64(-1) : i32(-1), result);
    return b_.build_select(b_.build_sgt(v, floatConst(from, 0.0)), result, toI64 ? i64(0) : i32(0));
}

// ---------------------------------------------------------------- Floats

Ir* FunctionLowering::roundToZero(Ir* v) {
    Ir* up = b_.build_ceil(v);
    Ir* down = b_.build_floor(v);
    return b_.build_select(b_.build_slt(v, floatConst(v->type(), 0.0)), up, down);
}

// NaN if either is, and -0 below +0.
Ir* FunctionLowering::floatMinMax(Ir* a, Ir* b, bool isMax) {
    Ir* zeros = nullptr;
    if (a->type() == IrType::f32()) {
        Ir* x = b_.build_bitcast_i32_f32(a);
        Ir* y = b_.build_bitcast_i32_f32(b);
        zeros = b_.build_bitcast_f32_i32(isMax ? b_.build_and(x, y) : b_.build_or(x, y));
    } else {
        Ir* x = b_.build_bitcast_i64_f64(a);
        Ir* y = b_.build_bitcast_i64_f64(b);
        zeros = b_.build_bitcast_f64_i64(isMax ? b_.build_and(x, y) : b_.build_or(x, y));
    }
    // Equal values have equal bits, but for two zeros.
    Ir* rest = b_.build_select(b_.build_eq(a, b), zeros, b_.build_add(a, b));
    Ir* below = b_.build_slt(a, b);
    Ir* above = b_.build_sgt(a, b);
    return isMax ? b_.build_select(above, a, b_.build_select(below, b, rest))
                 : b_.build_select(below, a, b_.build_select(above, b, rest));
}

Ir* FunctionLowering::copySign(Ir* magnitude, Ir* sign) {
    if (magnitude->type() == IrType::f32()) {
        Ir* bits = b_.build_and(b_.build_bitcast_i32_f32(magnitude), i32(0x7FFFFFFF));
        Ir* top = b_.build_and(b_.build_bitcast_i32_f32(sign), i32(std::numeric_limits<int32_t>::min()));
        return b_.build_bitcast_f32_i32(b_.build_or(bits, top));
    }
    Ir* bits = b_.build_and(b_.build_bitcast_i64_f64(magnitude), i64(std::numeric_limits<int64_t>::max()));
    Ir* top = b_.build_and(b_.build_bitcast_i64_f64(sign), i64(std::numeric_limits<int64_t>::min()));
    return b_.build_bitcast_f64_i64(b_.build_or(bits, top));
}

// ---------------------------------------------------------------- Dispatch

void FunctionLowering::lowerSelect(const Instr& in) {
    Ir* cond = condition(pop());
    Ir* b = pop();
    Ir* a = pop();
    if (a == b) return push(a);
    if (in.type() == ValType::V128) {
        // The condition as a mask of all or no bits.
        Ir* bits = b_.build_sub(i32(0), cond);
        Ir* mask = b_.build_vbroadcast(IrType::i32x4(), bits);
        return push(b_.build_vselect(mask, as(IrType::i32x4(), a), as(IrType::i32x4(), b)));
    }
    push(b_.build_select(cond, a, b));
}

void FunctionLowering::lowerScalar(const Instr& in) {
    const uint32_t op = code(in.op);
    const OpInfo& info = opInfo(in.op);
    Ir* b = info.paramCount == 2 ? pop() : nullptr;
    Ir* a = pop();

    if (op >= code(Op::I32Eq) && op <= code(Op::I32GeU)) return push(compareInts(op - code(Op::I32Eq), a, b));
    if (op >= code(Op::I64Eq) && op <= code(Op::I64GeU)) return push(compareInts(op - code(Op::I64Eq), a, b));
    if (op >= code(Op::F32Eq) && op <= code(Op::F32Ge)) return push(compareFloats(op - code(Op::F32Eq), a, b));
    if (op >= code(Op::F64Eq) && op <= code(Op::F64Ge)) return push(compareFloats(op - code(Op::F64Eq), a, b));
    if (op >= code(Op::I32TruncSatF32S) && op <= code(Op::I64TruncSatF64U)) {
        const uint32_t n = op - code(Op::I32TruncSatF32S);
        return push(truncateFloat(a, n >= 4, (n & 1) == 0, true));
    }

    const auto shiftMask = [&]() { return b->type() == IrType::i64() ? i64(63) : i32(31); };
    switch (in.op) {
        case Op::I32Eqz: return push(b_.build_eq(a, i32(0)));
        case Op::I64Eqz: return push(b_.build_eq(a, i64(0)));

        case Op::I32Clz:
        case Op::I64Clz: return push(b_.build_clz(a));
        case Op::I32Ctz:
        case Op::I64Ctz: return push(b_.build_ctz(a));
        case Op::I32Popcnt:
        case Op::I64Popcnt: return push(b_.build_popcnt(a));
        case Op::I32Add:
        case Op::I64Add:
        case Op::F32Add:
        case Op::F64Add: return push(b_.build_add(a, b));
        case Op::I32Sub:
        case Op::I64Sub:
        case Op::F32Sub:
        case Op::F64Sub: return push(b_.build_sub(a, b));
        case Op::I32Mul:
        case Op::I64Mul: return push(b_.build_mul(a, b));
        case Op::F32Mul:
        case Op::F64Mul:
            // brass takes x * 1 and x / 1 for x, which would leave a signalling
            // NaN as it is. x - 0 is the same number and quiets one.
            if (isOne(b)) return push(b_.build_sub(a, floatConst(a->type(), 0.0)));
            if (isOne(a)) return push(b_.build_sub(b, floatConst(b->type(), 0.0)));
            return push(b_.build_mul(a, b));
        case Op::I32DivS:
        case Op::I32DivU:
        case Op::I32RemS:
        case Op::I32RemU: return push(divide(op - code(Op::I32DivS), a, b));
        case Op::I64DivS:
        case Op::I64DivU:
        case Op::I64RemS:
        case Op::I64RemU: return push(divide(op - code(Op::I64DivS), a, b));
        case Op::I32And:
        case Op::I64And: return push(b_.build_and(a, b));
        case Op::I32Or:
        case Op::I64Or: return push(b_.build_or(a, b));
        case Op::I32Xor:
        case Op::I64Xor: return push(b_.build_xor(a, b));
        case Op::I32Shl:
        case Op::I64Shl: return push(b_.build_shl(a, b_.build_and(b, shiftMask())));
        case Op::I32ShrS:
        case Op::I64ShrS: return push(b_.build_ashr(a, b_.build_and(b, shiftMask())));
        case Op::I32ShrU:
        case Op::I64ShrU: return push(b_.build_lshr(a, b_.build_and(b, shiftMask())));
        case Op::I32Rotl:
        case Op::I64Rotl: return push(rotate(a, b, true));
        case Op::I32Rotr:
        case Op::I64Rotr: return push(rotate(a, b, false));

        case Op::F32Abs:
        case Op::F64Abs: return push(b_.build_fabs(a));
        case Op::F32Neg:
        case Op::F64Neg: return push(b_.build_neg(a));
        case Op::F32Ceil:
        case Op::F64Ceil: return push(b_.build_ceil(a));
        case Op::F32Floor:
        case Op::F64Floor: return push(b_.build_floor(a));
        case Op::F32Trunc:
        case Op::F64Trunc: return push(roundToZero(a));
        case Op::F32Nearest:
        case Op::F64Nearest: return push(b_.build_round(a));
        case Op::F32Sqrt:
        case Op::F64Sqrt: return push(b_.build_sqrt(a));
        case Op::F32Div:
        case Op::F64Div:
            if (isOne(b)) return push(b_.build_sub(a, floatConst(a->type(), 0.0)));
            return push(b_.build_sdiv(a, b));
        case Op::F32Min:
        case Op::F64Min: return push(floatMinMax(a, b, false));
        case Op::F32Max:
        case Op::F64Max: return push(floatMinMax(a, b, true));
        case Op::F32Copysign:
        case Op::F64Copysign: return push(copySign(a, b));

        case Op::I32WrapI64: return push(b_.build_trunc_i32(a));
        case Op::I64ExtendI32S: return push(b_.build_sext_i64(a));
        case Op::I64ExtendI32U: return push(b_.build_zext_i64(a));
        case Op::I32TruncF32S:
        case Op::I32TruncF64S: return push(truncateFloat(a, false, true, false));
        case Op::I32TruncF32U:
        case Op::I32TruncF64U: return push(truncateFloat(a, false, false, false));
        case Op::I64TruncF32S:
        case Op::I64TruncF64S: return push(truncateFloat(a, true, true, false));
        case Op::I64TruncF32U:
        case Op::I64TruncF64U: return push(truncateFloat(a, true, false, false));
        case Op::F32ConvertI32S: return push(b_.build_sitofp_f32_i32(a));
        case Op::F32ConvertI32U: return push(b_.build_sitofp_f32_i64(b_.build_zext_i64(a)));
        case Op::F32ConvertI64S: return push(b_.build_sitofp_f32_i64(a));
        case Op::F32ConvertI64U: return push(fromUnsigned64(a, true));
        case Op::F64ConvertI32S: return push(b_.build_sitofp_f64_i32(a));
        case Op::F64ConvertI32U: return push(b_.build_sitofp_f64_i64(b_.build_zext_i64(a)));
        case Op::F64ConvertI64S: return push(b_.build_sitofp_f64_i64(a));
        case Op::F64ConvertI64U: return push(fromUnsigned64(a, false));
        case Op::F32DemoteF64: return push(b_.build_fptrunc_f32_f64(a));
        case Op::F64PromoteF32: return push(b_.build_fpext_f64_f32(a));
        case Op::I32ReinterpretF32: return push(b_.build_bitcast_i32_f32(a));
        case Op::I64ReinterpretF64: return push(b_.build_bitcast_i64_f64(a));
        case Op::F32ReinterpretI32: return push(b_.build_bitcast_f32_i32(a));
        case Op::F64ReinterpretI64: return push(b_.build_bitcast_f64_i64(a));
        case Op::I32Extend8S:
        case Op::I64Extend8S: return push(signExtend(a, 8));
        case Op::I32Extend16S:
        case Op::I64Extend16S: return push(signExtend(a, 16));
        case Op::I64Extend32S: return push(signExtend(a, 32));
        default: throw std::logic_error(std::string("no lowering for ") + info.name);
    }
}

}  // namespace bronze::wasm
