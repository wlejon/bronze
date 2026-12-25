#include "wasm/compile/lower.h"

#include <cstring>
#include <stdexcept>
#include <string>

// v128 memory, lanes, comparisons, bitwise operations and float lanes. Integer
// arithmetic is lower_simd_int.cpp's.

namespace bronze::wasm {

namespace {

constexpr uint32_t code(Op op) { return static_cast<uint32_t>(op); }

brass::Opcode intRelation(uint32_t relation) {
    switch (relation) {
        case 0: return brass::Opcode::vcmp_eq;
        case 1: return brass::Opcode::vcmp_ne;
        case 2: return brass::Opcode::vcmp_lt;
        case 3: return brass::Opcode::vcmp_gt;
        case 4: return brass::Opcode::vcmp_le;
        default: return brass::Opcode::vcmp_ge;
    }
}

}  // namespace

void FunctionLowering::lowerSimd(const Instr& in) {
    if (opInfo(in.op).accessesMemory()) {
        if (lowerSimdMemory(in)) return;
    } else if (lowerSimdLanes(in) || lowerSimdCompare(in) || lowerSimdFloat(in) || lowerSimdInteger(in)) {
        return;
    }
    throw std::logic_error(std::string("no lowering for ") + opName(in.op));
}

// ---------------------------------------------------------------- Lanes

Ir* FunctionLowering::extractInt(Ir* v, uint32_t laneBytes, uint32_t lane, bool isSigned) {
    if (laneBytes == 8) return b_.build_vextract_lane(as(IrType::i64x2(), v), lane);
    if (laneBytes == 4) return b_.build_vextract_lane(as(IrType::i32x4(), v), lane);
    const uint32_t byte = lane * laneBytes;
    const auto at = static_cast<int32_t>(byte % 4 * 8);
    const auto bits = static_cast<int32_t>(laneBytes * 8);
    Ir* word = b_.build_vextract_lane(as(IrType::i32x4(), v), byte / 4);
    if (isSigned) return b_.build_ashr(b_.build_shl(word, i32(32 - bits - at)), i32(32 - bits));
    return b_.build_and(b_.build_lshr(word, i32(at)), i32((int32_t{1} << bits) - 1));
}

Ir* FunctionLowering::insertInt(Ir* v, uint32_t laneBytes, uint32_t lane, Ir* value) {
    if (laneBytes == 8) return b_.build_vinsert_lane(as(IrType::i64x2(), v), value, lane);
    Ir* words = as(IrType::i32x4(), v);
    if (laneBytes == 4) return b_.build_vinsert_lane(words, value, lane);
    const uint32_t byte = lane * laneBytes;
    const uint32_t at = byte % 4 * 8;
    const uint32_t mask = (1u << (laneBytes * 8)) - 1;
    Ir* word = b_.build_and(b_.build_vextract_lane(words, byte / 4), i32(static_cast<int32_t>(~(mask << at))));
    Ir* placed = b_.build_shl(b_.build_and(value, i32(static_cast<int32_t>(mask))), i32(static_cast<int32_t>(at)));
    return b_.build_vinsert_lane(words, b_.build_or(word, placed), byte / 4);
}

bool FunctionLowering::lowerSimdMemory(const Instr& in) {
    const uint32_t bytes = opInfo(in.op).accessBytes();
    const uint32_t op = code(in.op);
    const IrType wide = IrType::i64x2();
    // An integer lane from memory, narrow ones zero-extended to i32.
    const auto load = [&](const Address& at) {
        return bytes == 8   ? loadMemory(IrType::i64(), at)
               : bytes == 4 ? loadMemory(IrType::i32(), at)
                            : loadNarrow(at, bytes, false, false);
    };
    if (op >= code(Op::V128Load8x8S) && op <= code(Op::V128Load32x2U)) {
        static constexpr IrType kFrom[3] = {IrType::i8x16(), IrType::i16x8(), IrType::i32x4()};
        const uint32_t which = op - code(Op::V128Load8x8S);
        Ir* half = b_.build_vbroadcast(wide, load(operandAddress(in)));
        push(extendHalf(kFrom[which / 2], half, false, (which & 1) == 0));
        return true;
    }
    if (op >= code(Op::V128Load8Lane) && op <= code(Op::V128Load64Lane)) {
        Ir* v = pop();
        Ir* lane = load(operandAddress(in));
        push(insertInt(v, bytes, in.lane, lane));
        return true;
    }
    if (op >= code(Op::V128Store8Lane) && op <= code(Op::V128Store64Lane)) {
        Ir* lane = extractInt(pop(), bytes, in.lane, false);
        const IrType type = bytes == 1   ? IrType::i8()
                            : bytes == 2 ? IrType::i16()
                                         : lane->type();
        storeMemory(type, operandAddress(in), lane);
        return true;
    }
    switch (in.op) {
        case Op::V128Load: push(loadMemory(IrType::i32x4(), operandAddress(in))); return true;
        case Op::V128Store: {
            Ir* v = pop();
            storeMemory(v->type(), operandAddress(in), v);
            return true;
        }
        case Op::V128Load8Splat: push(splatInt(IrType::i8x16(), load(operandAddress(in)))); return true;
        case Op::V128Load16Splat: push(splatInt(IrType::i16x8(), load(operandAddress(in)))); return true;
        case Op::V128Load32Splat: push(splatInt(IrType::i32x4(), load(operandAddress(in)))); return true;
        case Op::V128Load64Splat: push(splatInt(wide, load(operandAddress(in)))); return true;
        case Op::V128Load32Zero:
        case Op::V128Load64Zero: push(insertInt(b_.build_vzero(wide), bytes, 0, load(operandAddress(in)))); return true;
        default: return false;
    }
}

bool FunctionLowering::lowerSimdLanes(const Instr& in) {
    switch (in.op) {
        case Op::V128Const: {
            uint64_t half[2];
            std::memcpy(half, body_->v128s[in.index].data(), 16);
            Ir* v = splatBits(half[0]);
            push(half[0] == half[1] ? v : b_.build_vinsert_lane(v, u64(half[1]), 1));
            return true;
        }
        case Op::I8x16Shuffle: lowerShuffle(body_->v128s[in.index]); return true;
        case Op::I8x16Swizzle: {
            Ir* lanes = canonical(pop());
            b_.build_vstore(IrType::i32x4(), scratch_, 0, canonical(pop()));
            b_.build_vstore(IrType::i32x4(), scratch_, 16, lanes);
            helper("vectorSwizzle", IrType::void_type(), {scratch_});
            push(b_.build_vload(IrType::i32x4(), scratch_, 0));
            return true;
        }
        case Op::I8x16Splat: push(splatInt(IrType::i8x16(), pop())); return true;
        case Op::I16x8Splat: push(splatInt(IrType::i16x8(), pop())); return true;
        case Op::I32x4Splat: push(splatInt(IrType::i32x4(), pop())); return true;
        case Op::I64x2Splat: push(splatInt(IrType::i64x2(), pop())); return true;
        case Op::F32x4Splat: push(b_.build_vbroadcast(IrType::f32x4(), pop())); return true;
        case Op::F64x2Splat: push(b_.build_vbroadcast(IrType::f64x2(), pop())); return true;

        case Op::I8x16ExtractLaneS:
        case Op::I8x16ExtractLaneU: push(extractInt(pop(), 1, in.lane, in.op == Op::I8x16ExtractLaneS)); return true;
        case Op::I16x8ExtractLaneS:
        case Op::I16x8ExtractLaneU: push(extractInt(pop(), 2, in.lane, in.op == Op::I16x8ExtractLaneS)); return true;
        case Op::I32x4ExtractLane: push(extractInt(pop(), 4, in.lane, false)); return true;
        case Op::I64x2ExtractLane: push(extractInt(pop(), 8, in.lane, false)); return true;
        case Op::F32x4ExtractLane: push(b_.build_vextract_lane(as(IrType::f32x4(), pop()), in.lane)); return true;
        case Op::F64x2ExtractLane: push(b_.build_vextract_lane(as(IrType::f64x2(), pop()), in.lane)); return true;

        case Op::I8x16ReplaceLane:
        case Op::I16x8ReplaceLane:
        case Op::I32x4ReplaceLane:
        case Op::I64x2ReplaceLane: {
            const uint32_t bytes = in.op == Op::I8x16ReplaceLane   ? 1u
                                   : in.op == Op::I16x8ReplaceLane ? 2u
                                   : in.op == Op::I32x4ReplaceLane ? 4u
                                                                   : 8u;
            Ir* value = pop();
            push(insertInt(pop(), bytes, in.lane, value));
            return true;
        }
        case Op::F32x4ReplaceLane:
        case Op::F64x2ReplaceLane: {
            Ir* value = pop();
            const IrType shape = in.op == Op::F32x4ReplaceLane ? IrType::f32x4() : IrType::f64x2();
            push(b_.build_vinsert_lane(as(shape, pop()), value, in.lane));
            return true;
        }

        case Op::V128Not: push(b_.build_vnot(canonical(pop()))); return true;
        case Op::V128AnyTrue: {
            Ir* low = nullptr;
            Ir* high = nullptr;
            split(pop(), low, high);
            push(b_.build_ne(b_.build_or(low, high), i64(0)));
            return true;
        }
        case Op::V128And:
        case Op::V128AndNot:
        case Op::V128Or:
        case Op::V128Xor: {
            Ir* b = canonical(pop());
            Ir* a = canonical(pop());
            push(in.op == Op::V128And      ? b_.build_vand(a, b)
                 : in.op == Op::V128AndNot ? b_.build_vand(a, b_.build_vnot(b))
                 : in.op == Op::V128Or     ? b_.build_vor(a, b)
                                           : b_.build_vxor(a, b));
            return true;
        }
        case Op::V128Bitselect: {
            Ir* mask = canonical(pop());
            Ir* b = canonical(pop());
            Ir* a = canonical(pop());
            push(b_.build_vxor(b, b_.build_vand(b_.build_vxor(a, b), mask)));
            return true;
        }
        default: return false;
    }
}

// ---------------------------------------------------------------- Shuffles

// Shuffles of whole 32-bit lanes.
bool FunctionLowering::shuffleWords(const V128& lanes, Ir* a, Ir* b) {
    uint32_t word[4];
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t first = lanes[i * 4];
        if (first % 4 != 0) return false;
        for (uint32_t j = 1; j < 4; ++j) {
            if (lanes[i * 4 + j] != first + j) return false;
        }
        word[i] = first / 4;
    }
    a = canonical(a);
    b = canonical(b);
    const auto source = [&](uint32_t w) { return w < 4 ? a : b; };
    // Two lanes of one vector, then two of one.
    const auto pick = [&](uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
        const uint32_t mask = (w0 & 3) | (w1 & 3) << 2 | (w2 & 3) << 4 | (w3 & 3) << 6;
        return b_.build_vshuffle(source(w0), source(w2), mask);
    };
    const bool low = word[0] / 4 == word[1] / 4;
    const bool high = word[2] / 4 == word[3] / 4;
    if (low && high) {
        const bool same = word[0] % 4 == 0 && word[1] % 4 == 1 && word[2] == word[0] + 2 && word[3] == word[0] + 3;
        push(same ? source(word[0]) : pick(word[0], word[1], word[2], word[3]));
        return true;
    }
    // Each pair's lanes to places 0 and 2 of a vector, then those together.
    Ir* first = pick(word[0], word[0], word[1], word[1]);
    push(b_.build_vshuffle(first, pick(word[2], word[2], word[3], word[3]), 0x88));
    return true;
}

// The shuffles compilers make of narrower lanes: two halves interleaved, and
// sixteen bytes from anywhere in the pair of vectors.
bool FunctionLowering::shuffleBytes(const V128& lanes, Ir* a, Ir* b) {
    for (uint32_t width = 1; width <= 2; ++width) {
        const uint32_t count = 16 / width;
        // The byte lane `i` of `width` starts with, if its bytes are in order.
        const auto laneOf = [&](uint32_t i) {
            const uint32_t first = lanes[i * width];
            const bool whole = first % width == 0 && (width == 1 || lanes[i * width + 1] == first + 1);
            return whole ? first / width : 0xFFu;
        };
        const uint32_t x = laneOf(0);
        const uint32_t y = laneOf(1);
        const uint32_t half = count / 2;
        if (x == 0xFF || y == 0xFF || x % half != 0 || y % count != x % count) continue;
        bool matches = true;
        for (uint32_t i = 0; i < half && matches; ++i) {
            matches = laneOf(2 * i) == x + i && laneOf(2 * i + 1) == y + i;
        }
        if (!matches) continue;
        const IrType from = width == 1 ? IrType::i8x16() : IrType::i16x8();
        const bool high = x % count != 0;
        const IrType words = IrType::i32x4();
        Ir* even = as(words, extendHalf(from, x < count ? a : b, high, false));
        Ir* odd = as(words, extendHalf(from, y < count ? a : b, high, false));
        push(b_.build_vor(even, shiftVector(words, odd, i32(static_cast<int32_t>(width * 8)), Shift::Left)));
        return true;
    }

    // A run of bytes going on from a into b, or round within one of them.
    const uint32_t start = lanes[0];
    const bool within = lanes[15] / 16u == start / 16 && start % 16 != 0;
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t expected = within ? start / 16 * 16 + (start + i) % 16 : (start + i) % 32;
        if (lanes[i] != expected) return false;
    }
    const IrType wide = IrType::i64x2();
    const auto half = [&](uint32_t index) {
        // Of the four 64-bit halves of a and b.
        return within ? start / 16 * 2 + index % 2 : index % 4;
    };
    const auto pair = [&](uint32_t index) {
        const uint32_t p = half(index);
        const uint32_t q = half(index + 1);
        return b_.build_vshuffle(as(wide, p < 2 ? a : b), as(wide, q < 2 ? a : b), (p & 1) | (q & 1) << 1);
    };
    const uint32_t first = within ? start % 16 / 8 : start / 8;
    const auto bits = static_cast<int32_t>(start % 8 * 8);
    if (bits == 0) {
        push(pair(first));
        return true;
    }
    Ir* below = shiftVector(wide, pair(first), i32(bits), Shift::Logical);
    push(b_.build_vor(below, shiftVector(wide, pair(first + 1), i32(64 - bits), Shift::Left)));
    return true;
}

void FunctionLowering::lowerShuffle(const V128& lanes) {
    Ir* b = pop();
    Ir* a = pop();
    if (shuffleWords(lanes, a, b) || shuffleBytes(lanes, a, b)) return;
    uint64_t half[2];
    std::memcpy(half, lanes.data(), 16);
    b_.build_vstore(IrType::i32x4(), scratch_, 0, canonical(a));
    b_.build_vstore(IrType::i32x4(), scratch_, 16, canonical(b));
    helper("vectorShuffle", IrType::void_type(), {scratch_, u64(half[0]), u64(half[1])});
    push(b_.build_vload(IrType::i32x4(), scratch_, 0));
}

// ---------------------------------------------------------------- Comparisons

bool FunctionLowering::lowerSimdCompare(const Instr& in) {
    const uint32_t op = code(in.op);
    IrType shape = IrType::i64x2();
    uint32_t relation = 0;
    bool isUnsigned = false;
    if (op >= code(Op::I8x16Eq) && op <= code(Op::I32x4GeU)) {
        static constexpr IrType kShapes[3] = {IrType::i8x16(), IrType::i16x8(), IrType::i32x4()};
        const uint32_t at = op - code(Op::I8x16Eq);
        shape = kShapes[at / 10];
        // eq, ne, then each of lt gt le ge signed and unsigned.
        const uint32_t which = at % 10;
        relation = which < 2 ? which : 2 + (which - 2) / 2;
        isUnsigned = which >= 2 && (which & 1) != 0;
    } else if (op >= code(Op::F32x4Eq) && op <= code(Op::F64x2Ge)) {
        const uint32_t at = op - code(Op::F32x4Eq);
        shape = at < 6 ? IrType::f32x4() : IrType::f64x2();
        relation = at % 6;
    } else if (op >= code(Op::I64x2Eq) && op <= code(Op::I64x2GeS)) {
        relation = op - code(Op::I64x2Eq);
    } else {
        return false;
    }
    Ir* b = as(shape, pop());
    Ir* a = as(shape, pop());
    if (isUnsigned) {
        Ir* bias = signBias(shape);
        a = b_.build_vxor(a, bias);
        b = b_.build_vxor(b, bias);
    }
    push(b_.build_vcmp(intRelation(relation), a, b));
    return true;
}

// ---------------------------------------------------------------- Floats

// As floatMinMax, lane by lane.
Ir* FunctionLowering::floatLaneMinMax(IrType shape, Ir* a, Ir* b, bool isMax) {
    Ir* zeros = isMax ? b_.build_vand(canonical(a), canonical(b)) : b_.build_vor(canonical(a), canonical(b));
    Ir* rest = b_.build_vselect(b_.build_vcmp(brass::Opcode::vcmp_eq, a, b), as(shape, zeros), b_.build_vadd(a, b));
    Ir* below = b_.build_vcmp(brass::Opcode::vcmp_lt, a, b);
    Ir* above = b_.build_vcmp(brass::Opcode::vcmp_gt, a, b);
    return isMax ? b_.build_vselect(above, a, b_.build_vselect(below, b, rest))
                 : b_.build_vselect(below, a, b_.build_vselect(above, b, rest));
}

// i32x4.trunc_sat_f32x4: NaN gives 0. A conversion out of range answers the
// least integer.
Ir* FunctionLowering::truncateLanes(Ir* v, bool isSigned) {
    const IrType shape = IrType::f32x4();
    const IrType words = IrType::i32x4();
    v = as(shape, v);
    const auto lanes = [&](float x) { return b_.build_vbroadcast(shape, b_.build_fconst_f32(x)); };
    Ir* half = lanes(0x1p31f);
    Ir* large = b_.build_vcmp(brass::Opcode::vcmp_ge, v, half);
    Ir* converted = b_.build_vconvert(words, v);
    if (isSigned) {
        Ir* most = b_.build_vbroadcast(words, i32(0x7FFFFFFF));
        Ir* ordered = b_.build_vcmp(brass::Opcode::vcmp_eq, v, v);
        return b_.build_vand(b_.build_vselect(large, most, converted), ordered);
    }
    Ir* upper = b_.build_vxor(b_.build_vconvert(words, b_.build_vsub(v, half)), signBias(words));
    Ir* result = b_.build_vselect(large, upper, converted);
    result = b_.build_vor(result, b_.build_vcmp(brass::Opcode::vcmp_ge, v, lanes(0x1p32f)));
    return b_.build_vand(result, b_.build_vcmp(brass::Opcode::vcmp_gt, v, lanes(0.0f)));
}

bool FunctionLowering::lowerSimdFloat(const Instr& in) {
    const uint32_t op = code(in.op);
    const IrType single = IrType::f32x4();
    const IrType both = IrType::f64x2();
    const IrType words = IrType::i32x4();

    // f32x4 and f64x2 have the same operations twelve apart.
    if (op >= code(Op::F32x4Abs) && op <= code(Op::F64x2Pmax)) {
        const bool isSingle = op < code(Op::F64x2Abs);
        const IrType shape = isSingle ? single : both;
        const auto which = static_cast<Op>(isSingle ? op : op - (code(Op::F64x2Abs) - code(Op::F32x4Abs)));
        if (which == Op::F32x4Abs || which == Op::F32x4Neg) {
            const uint64_t sign = isSingle ? 0x8000000080000000ull : 0x8000000000000000ull;
            Ir* v = as(IrType::i64x2(), pop());
            push(which == Op::F32x4Abs ? b_.build_vand(v, splatBits(~sign)) : b_.build_vxor(v, splatBits(sign)));
            return true;
        }
        if (which == Op::F32x4Sqrt) {
            push(b_.build_vsqrt(as(shape, pop())));
            return true;
        }
        Ir* b = as(shape, pop());
        Ir* a = as(shape, pop());
        switch (which) {
            case Op::F32x4Add: push(b_.build_vadd(a, b)); return true;
            case Op::F32x4Sub: push(b_.build_vsub(a, b)); return true;
            case Op::F32x4Mul: push(b_.build_vmul(a, b)); return true;
            case Op::F32x4Div: push(b_.build_vdiv(a, b)); return true;
            case Op::F32x4Min: push(floatLaneMinMax(shape, a, b, false)); return true;
            case Op::F32x4Max: push(floatLaneMinMax(shape, a, b, true)); return true;
            case Op::F32x4Pmin: push(b_.build_vselect(b_.build_vcmp(brass::Opcode::vcmp_lt, b, a), b, a)); return true;
            default: push(b_.build_vselect(b_.build_vcmp(brass::Opcode::vcmp_lt, a, b), b, a)); return true;
        }
    }

    switch (in.op) {
        case Op::F32x4Ceil: push(b_.build_vceil(as(single, pop()))); return true;
        case Op::F64x2Ceil: push(b_.build_vceil(as(both, pop()))); return true;
        case Op::F32x4Floor: push(b_.build_vfloor(as(single, pop()))); return true;
        case Op::F64x2Floor: push(b_.build_vfloor(as(both, pop()))); return true;
        case Op::F32x4Trunc: push(b_.build_vtrunc(as(single, pop()))); return true;
        case Op::F64x2Trunc: push(b_.build_vtrunc(as(both, pop()))); return true;
        case Op::F32x4Nearest: push(b_.build_vround(as(single, pop()))); return true;
        case Op::F64x2Nearest: push(b_.build_vround(as(both, pop()))); return true;

        case Op::I32x4TruncSatF32x4S: push(truncateLanes(pop(), true)); return true;
        case Op::I32x4TruncSatF32x4U: push(truncateLanes(pop(), false)); return true;
        case Op::F32x4ConvertI32x4S: push(b_.build_vconvert(single, as(words, pop()))); return true;
        case Op::F32x4ConvertI32x4U: {
            // Both 16-bit halves convert exactly, so only their sum rounds.
            Ir* v = as(words, pop());
            Ir* high = b_.build_vconvert(single, shiftVector(words, v, i32(16), Shift::Logical));
            Ir* low = b_.build_vconvert(single, b_.build_vand(v, b_.build_vbroadcast(words, i32(0xFFFF))));
            Ir* scale = b_.build_vbroadcast(single, b_.build_fconst_f32(65536.0f));
            push(b_.build_vadd(b_.build_vmul(high, scale), low));
            return true;
        }

        // Between lane widths: one lane at a time.
        case Op::I32x4TruncSatF64x2SZero:
        case Op::I32x4TruncSatF64x2UZero: {
            Ir* v = as(both, pop());
            Ir* out = b_.build_vzero(words);
            for (uint32_t i = 0; i < 2; ++i) {
                Ir* lane = truncateFloat(b_.build_vextract_lane(v, i), false, in.op == Op::I32x4TruncSatF64x2SZero, true);
                out = b_.build_vinsert_lane(out, lane, i);
            }
            push(out);
            return true;
        }
        case Op::F32x4DemoteF64x2Zero: {
            Ir* v = as(both, pop());
            Ir* out = b_.build_vzero(single);
            for (uint32_t i = 0; i < 2; ++i) {
                out = b_.build_vinsert_lane(out, b_.build_fptrunc_f32_f64(b_.build_vextract_lane(v, i)), i);
            }
            push(out);
            return true;
        }
        case Op::F64x2PromoteLowF32x4: {
            Ir* v = as(single, pop());
            Ir* first = b_.build_fpext_f64_f32(b_.build_vextract_lane(v, 0));
            Ir* second = b_.build_fpext_f64_f32(b_.build_vextract_lane(v, 1));
            push(b_.build_vinsert_lane(b_.build_vbroadcast(both, first), second, 1));
            return true;
        }
        case Op::F64x2ConvertLowI32x4S:
        case Op::F64x2ConvertLowI32x4U: {
            Ir* v = as(words, pop());
            const auto lane = [&](uint32_t i) {
                Ir* x = b_.build_vextract_lane(v, i);
                return in.op == Op::F64x2ConvertLowI32x4S ? b_.build_sitofp_f64_i32(x)
                                                          : b_.build_sitofp_f64_i64(b_.build_zext_i64(x));
            };
            Ir* first = lane(0);
            push(b_.build_vinsert_lane(b_.build_vbroadcast(both, first), lane(1), 1));
            return true;
        }
        default: return false;
    }
}

}  // namespace bronze::wasm
