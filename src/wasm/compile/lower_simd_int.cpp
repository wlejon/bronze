#include "wasm/compile/lower.h"

// Integer lanes. brass has wrapping arithmetic, signed comparisons and signed
// minimum and maximum on them; the rest is composed from those. What works on
// 8 and 16-bit lanes in place shifts whole words and masks what crosses a lane.

namespace bronze::wasm {

namespace {

constexpr uint32_t code(Op op) { return static_cast<uint32_t>(op); }

uint32_t laneBits(IrType shape) { return static_cast<uint32_t>(shape.element_type().size_in_bytes()) * 8; }

IrType widened(IrType from) {
    return from == IrType::i8x16()   ? IrType::i16x8()
           : from == IrType::i16x8() ? IrType::i32x4()
                                     : IrType::i64x2();
}

// `value` in every lane of `bits` width.
constexpr uint64_t repeated(uint64_t value, uint32_t bits) {
    uint64_t out = 0;
    for (uint32_t at = 0; at < 64; at += bits) out |= value << at;
    return out;
}

constexpr uint64_t lowMask(uint32_t bits) { return bits == 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1; }

}  // namespace

Ir* FunctionLowering::splatBits(uint64_t bits) {
    return bits == 0 ? b_.build_vzero(IrType::i64x2()) : b_.build_vbroadcast(IrType::i64x2(), u64(bits));
}

Ir* FunctionLowering::splatInt(IrType shape, Ir* value) {
    if (shape == IrType::i8x16()) {
        value = b_.build_mul(b_.build_and(value, i32(0xFF)), i32(0x01010101));
    } else if (shape == IrType::i16x8()) {
        value = b_.build_mul(b_.build_and(value, i32(0xFFFF)), i32(0x00010001));
    } else {
        return b_.build_vbroadcast(shape, value);
    }
    return as(shape, b_.build_vbroadcast(IrType::i32x4(), value));
}

Ir* FunctionLowering::signBias(IrType shape) {
    const uint32_t bits = laneBits(shape);
    return as(shape, splatBits(repeated(uint64_t{1} << (bits - 1), bits)));
}

Ir* FunctionLowering::shiftVector(IrType shape, Ir* v, Ir* amount, Shift kind) {
    const uint32_t bits = laneBits(shape);
    int64_t known = 0;
    const bool constant = isConstant(amount, known);
    known &= bits - 1;
    amount = constant ? i32(static_cast<int32_t>(known))
                      : b_.build_and(amount, i32(static_cast<int32_t>(bits - 1)));
    const auto shift = [&](IrType lanes, Ir* value, Ir* by, Shift how) {
        value = as(lanes, value);
        Ir* each = b_.build_vbroadcast(lanes, by);
        return how == Shift::Left      ? b_.build_vshl(value, each)
               : how == Shift::Logical ? b_.build_vlshr(value, each)
                                       : b_.build_vashr(value, each);
    };
    if (bits == 64) return shift(shape, v, constant ? i64(known) : b_.build_zext_i64(amount), kind);
    if (bits == 32) return shift(shape, v, amount, kind);

    const auto lane = static_cast<int32_t>(lowMask(bits));
    const IrType words = IrType::i32x4();
    if (kind == Shift::Left) {
        Ir* kept = splatInt(shape, b_.build_shl(i32(lane), amount));
        return as(shape, b_.build_vand(shift(words, v, amount, Shift::Left), as(words, kept)));
    }
    Ir* kept = splatInt(shape, b_.build_lshr(i32(lane), amount));
    Ir* shifted = as(shape, b_.build_vand(shift(words, v, amount, Shift::Logical), as(words, kept)));
    if (kind == Shift::Logical) return shifted;
    // Extends the sign bit from where the shift left it.
    Ir* sign = splatInt(shape, b_.build_lshr(i32(int32_t{1} << (bits - 1)), amount));
    return b_.build_vsub(b_.build_vxor(shifted, sign), sign);
}

Ir* FunctionLowering::extendHalf(IrType from, Ir* v, bool high, bool isSigned) {
    const IrType words = IrType::i32x4();
    // The half's two words, each twice.
    Ir* doubled = as(words, v);
    doubled = b_.build_vshuffle(doubled, doubled, high ? 0xFA : 0x50);
    const Shift kind = isSigned ? Shift::Arithmetic : Shift::Logical;
    if (from == IrType::i32x4()) return shiftVector(IrType::i64x2(), doubled, i32(32), kind);
    if (from == IrType::i16x8()) {
        // Each lane's 16 bits to the top of its word, then down.
        Ir* top = b_.build_vshl(doubled, as(words, splatBits(16)));
        return shiftVector(words, top, i32(16), kind);
    }
    Ir* pairs = b_.build_vand(b_.build_vlshr(doubled, as(words, splatBits(uint64_t{16} << 32))),
                              as(words, splatBits(repeated(0xFFFF, 32))));
    Ir* apart = b_.build_vor(pairs, shiftVector(words, pairs, i32(8), Shift::Left));
    Ir* lanes = as(IrType::i16x8(), b_.build_vand(apart, as(words, splatBits(repeated(0x00FF, 16)))));
    if (!isSigned) return lanes;
    Ir* sign = as(IrType::i16x8(), splatBits(repeated(0x0080, 16)));
    return b_.build_vsub(b_.build_vxor(lanes, sign), sign);
}

Ir* FunctionLowering::extendAlternate(IrType from, Ir* v, bool odd, bool isSigned) {
    const uint32_t bits = laneBits(from);
    const IrType to = widened(from);
    const IrType whole = bits == 32 ? IrType::i64x2() : IrType::i32x4();
    Ir* lanes = as(whole, v);
    if (odd) lanes = shiftVector(whole, lanes, i32(static_cast<int32_t>(bits)), Shift::Logical);
    // A shift of whole lanes by half their width leaves nothing to mask.
    if (!odd || bits == 8) lanes = b_.build_vand(lanes, as(whole, splatBits(repeated(lowMask(bits), bits * 2))));
    lanes = as(to, lanes);
    if (!isSigned) return lanes;
    Ir* sign = as(to, splatBits(repeated(uint64_t{1} << (bits - 1), bits * 2)));
    return b_.build_vsub(b_.build_vxor(lanes, sign), sign);
}

Ir* FunctionLowering::narrowPair(IrType from, Ir* a, Ir* b, bool toSigned) {
    const uint32_t bits = laneBits(from);
    const uint32_t half = bits / 2;
    const uint64_t most = toSigned ? lowMask(half - 1) : lowMask(half);
    const uint64_t least = toSigned ? (~most & lowMask(bits)) : 0;
    const IrType wide = IrType::i64x2();
    const auto pack = [&](Ir* v) {
        Ir* lanes = b_.build_vmax(as(from, v), as(from, splatBits(repeated(least, bits))));
        lanes = b_.build_vmin(lanes, as(from, splatBits(repeated(most, bits))));
        lanes = b_.build_vand(as(wide, lanes), splatBits(repeated(lowMask(half), bits)));
        if (bits == 16) {
            lanes = b_.build_vor(lanes, shiftVector(wide, lanes, i32(8), Shift::Logical));
            lanes = b_.build_vand(lanes, splatBits(repeated(0xFFFF, 32)));
        }
        return as(IrType::i32x4(), b_.build_vor(lanes, shiftVector(wide, lanes, i32(16), Shift::Logical)));
    };
    // Each packed half is in the low word of a 64-bit lane.
    Ir* low = pack(a);
    return b_.build_vshuffle(low, pack(b), 0x88);
}

Ir* FunctionLowering::laneMinMax(IrType shape, Ir* a, Ir* b, bool isMax, bool isSigned) {
    a = as(shape, a);
    b = as(shape, b);
    if (isSigned) return isMax ? b_.build_vmax(a, b) : b_.build_vmin(a, b);
    Ir* bias = signBias(shape);
    a = b_.build_vxor(a, bias);
    b = b_.build_vxor(b, bias);
    return b_.build_vxor(isMax ? b_.build_vmax(a, b) : b_.build_vmin(a, b), bias);
}

Ir* FunctionLowering::saturate(IrType shape, Ir* a, Ir* b, bool subtract, bool isSigned) {
    a = as(shape, a);
    b = as(shape, b);
    if (!isSigned) {
        // Takes away no more than there is, and adds no more than there is room for.
        if (subtract) return b_.build_vsub(a, laneMinMax(shape, a, b, false, false));
        return b_.build_vadd(a, laneMinMax(shape, b, b_.build_vnot(a), false, false));
    }
    const uint32_t bits = laneBits(shape);
    Ir* zero = b_.build_vzero(shape);
    Ir* result = subtract ? b_.build_vsub(a, b) : b_.build_vadd(a, b);
    // Overflowed where the result's sign is neither operand's that it should be.
    Ir* differs = b_.build_vxor(result, a);
    Ir* overflow = b_.build_vand(differs, subtract ? b_.build_vxor(a, b) : b_.build_vxor(result, b));
    Ir* limit = b_.build_vxor(b_.build_vcmp(brass::Opcode::vcmp_lt, a, zero),
                              as(shape, splatBits(repeated(lowMask(bits - 1), bits))));
    return b_.build_vselect(b_.build_vcmp(brass::Opcode::vcmp_lt, overflow, zero), limit, result);
}

Ir* FunctionLowering::bitmask(uint32_t laneBytes, Ir* v) {
    Ir* low = nullptr;
    Ir* high = nullptr;
    split(v, low, high);
    // The sign bits of 64 bits' lanes, gathered in the low bits.
    const auto gather = [&](Ir* half) {
        switch (laneBytes) {
            case 1:
            case 2: {
                const bool bytes = laneBytes == 1;
                Ir* bits = b_.build_and(b_.build_lshr(half, i64(bytes ? 7 : 15)),
                                        u64(bytes ? 0x0101010101010101ull : 0x0001000100010001ull));
                // Each bit k of the factor's product lands in place k of the top.
                Ir* top = b_.build_mul(bits, u64(bytes ? 0x0102040810204080ull : 0x1000200040008000ull));
                return b_.build_lshr(top, i64(bytes ? 56 : 60));
            }
            case 4:
                return b_.build_or(b_.build_and(b_.build_lshr(half, i64(31)), i64(1)),
                                   b_.build_and(b_.build_lshr(half, i64(62)), i64(2)));
            default: return b_.build_lshr(half, i64(63));
        }
    };
    const auto lanes = static_cast<int64_t>(8 / laneBytes);
    Ir* first = gather(low);
    return b_.build_trunc_i32(b_.build_or(first, b_.build_shl(gather(high), i64(lanes))));
}

Ir* FunctionLowering::popcountBytes(Ir* v) {
    const IrType words = IrType::i32x4();
    const auto masked = [&](Ir* x, uint64_t byte) {
        return b_.build_vand(as(words, x), as(words, splatBits(repeated(byte, 8))));
    };
    const auto down = [&](Ir* x, int32_t by) { return shiftVector(words, x, i32(by), Shift::Logical); };
    const IrType bytes = IrType::i8x16();
    Ir* pairs = b_.build_vsub(as(bytes, v), as(bytes, masked(down(v, 1), 0x55)));
    Ir* fours = b_.build_vadd(masked(pairs, 0x33), masked(down(pairs, 2), 0x33));
    return masked(b_.build_vadd(fours, down(fours, 4)), 0x0F);
}

// ---------------------------------------------------------------- Dispatch

// The operations each shape has at the same distance, `offset`, from its `abs`.
bool FunctionLowering::lowerSimdShape(IrType shape, uint32_t offset) {
    const uint32_t bits = laneBits(shape);
    const bool narrow = bits <= 16;
    switch (offset) {
        case 0x00: {  // abs
            Ir* v = as(shape, pop());
            Ir* negated = b_.build_vsub(b_.build_vzero(shape), v);
            if (bits == 64) {
                push(b_.build_vselect(b_.build_vcmp(brass::Opcode::vcmp_lt, v, b_.build_vzero(shape)), negated, v));
            } else {
                push(b_.build_vmax(v, negated));
            }
            return true;
        }
        case 0x01: push(b_.build_vsub(b_.build_vzero(shape), as(shape, pop()))); return true;
        case 0x03: {  // all_true
            Ir* zeros = b_.build_vcmp(brass::Opcode::vcmp_eq, as(shape, pop()), b_.build_vzero(shape));
            push(b_.build_eq(b_.build_vany(zeros), i32(0)));
            return true;
        }
        case 0x04: push(bitmask(bits / 8, pop())); return true;
        case 0x0B:
        case 0x0C:
        case 0x0D: {
            Ir* amount = pop();
            push(shiftVector(shape, pop(), amount,
                             offset == 0x0B   ? Shift::Left
                             : offset == 0x0C ? Shift::Arithmetic
                                              : Shift::Logical));
            return true;
        }
        default: break;
    }
    const bool saturating = narrow && (offset == 0x0F || offset == 0x10 || offset == 0x12 || offset == 0x13);
    const bool minMax = bits != 64 && offset >= 0x16 && offset <= 0x19;
    const bool average = narrow && offset == 0x1B;
    const bool multiplies = offset == 0x15 && bits != 8;
    if (offset != 0x0E && offset != 0x11 && !saturating && !minMax && !average && !multiplies) return false;
    Ir* b = as(shape, pop());
    Ir* a = as(shape, pop());
    if (offset == 0x0E) {
        push(b_.build_vadd(a, b));
    } else if (offset == 0x11) {
        push(b_.build_vsub(a, b));
    } else if (saturating) {
        push(saturate(shape, a, b, offset >= 0x12, offset == 0x0F || offset == 0x12));
    } else if (minMax) {
        push(laneMinMax(shape, a, b, offset >= 0x18, (offset & 1) == 0));
    } else if (multiplies) {
        push(b_.build_vmul(a, b));
    } else {
        // Half the sum, rounded up, without the carry out of the lane.
        Ir* half = shiftVector(shape, b_.build_vxor(a, b), i32(1), Shift::Logical);
        push(b_.build_vsub(b_.build_vor(a, b), half));
    }
    return true;
}

// The operations between lane widths.
bool FunctionLowering::lowerSimdWiden(const Instr& in) {
    const uint32_t op = code(in.op);
    const IrType bytes = IrType::i8x16();
    const IrType shorts = IrType::i16x8();
    const IrType words = IrType::i32x4();

    // Four in a row: low_s, high_s, low_u, high_u.
    const auto extend = [&](Op first, IrType from) {
        const uint32_t which = op - code(first);
        if (which >= 4) return false;
        push(extendHalf(from, pop(), (which & 1) != 0, which < 2));
        return true;
    };
    const auto multiply = [&](Op first, IrType from) {
        const uint32_t which = op - code(first);
        if (which >= 4) return false;
        Ir* b = pop();
        Ir* a = pop();
        Ir* left = extendHalf(from, a, (which & 1) != 0, which < 2);
        push(b_.build_vmul(left, extendHalf(from, b, (which & 1) != 0, which < 2)));
        return true;
    };
    if (extend(Op::I16x8ExtendLowI8x16S, bytes) || extend(Op::I32x4ExtendLowI16x8S, shorts) ||
        extend(Op::I64x2ExtendLowI32x4S, words) || multiply(Op::I16x8ExtmulLowI8x16S, bytes) ||
        multiply(Op::I32x4ExtmulLowI16x8S, shorts) || multiply(Op::I64x2ExtmulLowI32x4S, words)) {
        return true;
    }

    switch (in.op) {
        case Op::I16x8ExtaddPairwiseI8x16S:
        case Op::I16x8ExtaddPairwiseI8x16U:
        case Op::I32x4ExtaddPairwiseI16x8S:
        case Op::I32x4ExtaddPairwiseI16x8U: {
            const IrType from = op <= code(Op::I16x8ExtaddPairwiseI8x16U) ? bytes : shorts;
            const bool isSigned = in.op == Op::I16x8ExtaddPairwiseI8x16S || in.op == Op::I32x4ExtaddPairwiseI16x8S;
            Ir* v = pop();
            Ir* even = extendAlternate(from, v, false, isSigned);
            push(b_.build_vadd(even, extendAlternate(from, v, true, isSigned)));
            return true;
        }
        case Op::I8x16NarrowI16x8S:
        case Op::I8x16NarrowI16x8U:
        case Op::I16x8NarrowI32x4S:
        case Op::I16x8NarrowI32x4U: {
            Ir* b = pop();
            Ir* a = pop();
            const IrType from = op <= code(Op::I8x16NarrowI16x8U) ? shorts : words;
            push(narrowPair(from, a, b, in.op == Op::I8x16NarrowI16x8S || in.op == Op::I16x8NarrowI32x4S));
            return true;
        }
        case Op::I32x4DotI16x8S:
        case Op::I16x8Q15mulrSatS: {
            Ir* b = pop();
            Ir* a = pop();
            const auto product = [&](bool odd) {
                Ir* left = extendAlternate(shorts, a, odd, true);
                return b_.build_vmul(left, extendAlternate(shorts, b, odd, true));
            };
            Ir* even = product(false);
            Ir* odd = product(true);
            if (in.op == Op::I32x4DotI16x8S) {
                push(b_.build_vadd(even, odd));
                return true;
            }
            const auto rounded = [&](Ir* v) {
                v = b_.build_vadd(v, b_.build_vbroadcast(words, i32(0x4000)));
                v = shiftVector(words, v, i32(15), Shift::Arithmetic);
                // Only -1 times -1 is out of range.
                return b_.build_vmin(v, b_.build_vbroadcast(words, i32(0x7FFF)));
            };
            Ir* low = b_.build_vand(rounded(even), b_.build_vbroadcast(words, i32(0xFFFF)));
            push(b_.build_vor(low, shiftVector(words, rounded(odd), i32(16), Shift::Left)));
            return true;
        }
        default: return false;
    }
}

void FunctionLowering::lowerRelaxed(const Instr& in) {
    Ir* c = pop();
    Ir* b = pop();
    if (in.op == Op::I16x8RelaxedDotI8x16I7x16S || in.op == Op::I32x4RelaxedDotI8x16I7x16AddS) {
        const bool adds = in.op == Op::I32x4RelaxedDotI8x16I7x16AddS;
        Ir* left = adds ? pop() : b;
        Ir* right = adds ? b : c;
        const IrType bytes = IrType::i8x16();
        const IrType shorts = IrType::i16x8();
        const auto product = [&](bool odd) {
            Ir* x = extendAlternate(bytes, left, odd, true);
            return b_.build_vmul(x, extendAlternate(bytes, right, odd, true));
        };
        Ir* even = product(false);
        Ir* sum = b_.build_vadd(even, product(true));
        if (!adds) return push(sum);
        Ir* low = extendAlternate(shorts, sum, false, true);
        Ir* pairs = b_.build_vadd(low, extendAlternate(shorts, sum, true, true));
        return push(b_.build_vadd(pairs, as(IrType::i32x4(), c)));
    }
    // Multiply and add, rounding twice.
    const bool isSingle = in.op == Op::F32x4RelaxedMadd || in.op == Op::F32x4RelaxedNmadd;
    const bool negated = in.op == Op::F32x4RelaxedNmadd || in.op == Op::F64x2RelaxedNmadd;
    const IrType shape = isSingle ? IrType::f32x4() : IrType::f64x2();
    Ir* product = b_.build_vmul(as(shape, pop()), as(shape, b));
    c = as(shape, c);
    push(negated ? b_.build_vsub(c, product) : b_.build_vadd(product, c));
}

bool FunctionLowering::lowerSimdInteger(const Instr& in) {
    if (lowerSimdWiden(in)) return true;
    if (in.op == Op::I8x16Popcnt) {
        push(popcountBytes(pop()));
        return true;
    }
    const uint32_t op = code(in.op);
    if (op < code(Op::I8x16Abs) || op >= code(Op::F32x4Abs)) return false;
    static constexpr IrType kShapes[4] = {IrType::i8x16(), IrType::i16x8(), IrType::i32x4(), IrType::i64x2()};
    const uint32_t from = op - code(Op::I8x16Abs);
    return lowerSimdShape(kShapes[from / 32], from % 32);
}

}  // namespace bronze::wasm
