#include "il_lowering_ops.h"
#include "il_lowering_dynamic.h"
#include "il_lowering.h"
#include "il_abi.h"
#include "il_prop_stubs.h"
#include <cmath>
#include <cstdlib>
#include <limits>

namespace il2mir {

namespace {

// typeof.is (il_op.h): `typeof v === name` from v's bits. The tags answer
// every name but "object" and "function", which split the objects by whether
// they are callable: a function's header says so, a proxy's is asked of the
// runtime (its target decides), any other object is not.
Value* lower_typeof_is(Builder& b, Value* v, int64_t kind) {
    auto bits = [&](uint64_t x) { return b.build_iconst_i64(static_cast<int64_t>(x)); };
    auto tag_is = [&](uint64_t tag) { return tag_is_value(b, v, tag); };
    switch (kind) {
        case 0:  // undefined, and the hole a read of one becomes
            return b.build_eq(b.build_and(v, bits(~uint64_t{4})), bits(kUndefinedTag));
        case 2: return is_bool_value(b, v);
        case 3: return b.build_ule(v, bits(kBronzeNumberMaxBits));
        case 4: return tag_is(BRONZE_ABI_TAG_STRING);
        case 5: return tag_is(BRONZE_ABI_TAG_SYMBOL);
        case 6: return tag_is(BRONZE_ABI_TAG_BIGINT);
        case 1:
        case 7: break;
        default: return b.build_iconst_i32(0);
    }
    const bool function = kind == 7;
    constexpr uint64_t kObjectTagBits = uint64_t{BRONZE_ABI_TAG_OBJECT} << BRONZE_ABI_VALUE_TAG_SHIFT;
    constexpr int32_t kFunctionLow = (BRONZE_ABI_OBJ_FLAGS_FUNCTION << 16) | BRONZE_ABI_TAG_OBJECT;
    constexpr int32_t kProxyLow = (BRONZE_ABI_OBJ_FLAGS_PROXY << 16) | BRONZE_ABI_TAG_OBJECT;
    BasicBlock* cur = b.current_block();
    const std::string prefix = "typeofis_" + std::to_string(cur->parent()->next_block_id());
    BasicBlock* obj = b.append_block(prefix + "_obj");
    BasicBlock* proxy = b.append_block(prefix + "_proxy");
    BasicBlock* merge = b.append_block(prefix + "_merge");
    Value* result = b.add_block_param(merge, Type::i32());
    b.position_at_end(cur);
    Value* ptr = b.build_xor(v, bits(kObjectTagBits));
    // Not an object: "object" only for null, "function" never.
    Value* other = function ? b.build_iconst_i32(0) : b.build_eq(v, bits(kNullTag));
    b.build_br_if(b.build_ult(ptr, bits(uint64_t{1} << BRONZE_ABI_VALUE_TAG_SHIFT)), obj, {}, merge, {other});
    b.position_at_end(obj);
    Value* header = b.build_load(Type::i32(), ptr, 0);
    Value* is_fn = b.build_eq(header, b.build_iconst_i32(kFunctionLow));
    Value* answer = function ? is_fn : b.build_xor(is_fn, b.build_iconst_i32(1));
    b.build_br_if(b.build_eq(header, b.build_iconst_i32(kProxyLow)), proxy, {}, merge, {answer});
    b.position_at_end(proxy);
    Value* callable = b.build_and(b.build_call("bronze_is_callable", Type::i32(), {v}), b.build_iconst_i32(1));
    b.build_br(merge, {function ? callable : b.build_xor(callable, b.build_iconst_i32(1))});
    b.position_at_end(merge);
    return result;
}

// Which operand of a strict.eq is an f64, with the other a boxed Value or an
// f64: 0 or 1, else -1. An i32 is left out, since an IL bool is held in one
// too.
int strict_eq_number_side(Value* op0, Value* op1) {
    auto value = [](Value* v) { return v->type() == Type::i64() || v->type() == Type::f64(); };
    if (!value(op0) || !value(op1)) return -1;
    if (op1->type() == Type::f64()) return 1;
    if (op0->type() == Type::f64()) return 0;
    return -1;
}

inline bool is_exact_int32_fconst(double c) noexcept {
    return std::isfinite(c) && std::trunc(c) == c && c >= -2147483648.0 && c <= 4294967295.0;
}

bool can_lower_to_int32_exact(Value* v, BasicBlock* cur, bool allow_cross_block, int& terms_left) {
    if (!v || !v->is_instruction()) return false;
    const brass::Instruction* def = v->defining_instruction();
    if (!def || (!allow_cross_block && def->parent() != cur)) return false;
    if (def->opcode() == brass::Opcode::sitofp_f64_i32 && def->operand_count() == 1 &&
        def->operand(0)->type() == Type::i32()) {
        return terms_left-- > 0;
    }
    if (def->opcode() == brass::Opcode::sitofp_f64_i64 && def->operand_count() == 1) {
        Value* z = def->operand(0);
        if (z && z->is_instruction()) {
            const brass::Instruction* zdef = z->defining_instruction();
            if (zdef && (allow_cross_block || zdef->parent() == cur) &&
                zdef->opcode() == brass::Opcode::zext_i64 && zdef->operand_count() == 1 &&
                zdef->operand(0)->type() == Type::i32()) {
                return terms_left-- > 0;
            }
        }
    }
    if (def->opcode() == brass::Opcode::fconst_f64 && is_exact_int32_fconst(def->imm_f64())) {
        return terms_left-- > 0;
    }
    if ((def->opcode() == brass::Opcode::add || def->opcode() == brass::Opcode::sub) &&
        def->type() == Type::f64() && def->operand_count() == 2) {
        return can_lower_to_int32_exact(def->operand(0), cur, allow_cross_block, terms_left) &&
               can_lower_to_int32_exact(def->operand(1), cur, allow_cross_block, terms_left);
    }
    return false;
}

Value* emit_to_int32_exact(Builder& b, Value* v) {
    const brass::Instruction* def = v->defining_instruction();
    if (def->opcode() == brass::Opcode::sitofp_f64_i32) return def->operand(0);
    if (def->opcode() == brass::Opcode::sitofp_f64_i64) return def->operand(0)->defining_instruction()->operand(0);
    if (def->opcode() == brass::Opcode::fconst_f64) {
        return b.build_iconst_i32(static_cast<int32_t>(static_cast<int64_t>(def->imm_f64())));
    }
    Value* lhs = emit_to_int32_exact(b, def->operand(0));
    Value* rhs = emit_to_int32_exact(b, def->operand(1));
    return def->opcode() == brass::Opcode::add ? b.build_add(lhs, rhs) : b.build_sub(lhs, rhs);
}

bool match_pow2_div_shift(const brass::Instruction* def, bool allow_cross_block, BasicBlock* cur,
                          Value*& out_sum, uint32_t& out_shift) {
    if (!def || def->type() != Type::f64() || def->operand_count() != 2) return false;
    if (!allow_cross_block && def->parent() != cur) return false;
    auto pow2_k = [](double c, bool reciprocal, uint32_t& k_out) -> bool {
        if (!std::isfinite(c) || c <= 0.0) return false;
        int e = 0;
        if (std::frexp(c, &e) != 0.5) return false;
        const int k = reciprocal ? (1 - e) : (e - 1);
        if (k < 1 || k > 32) return false;
        const double check = std::ldexp(1.0, reciprocal ? -k : k);
        if (check != c) return false;
        k_out = static_cast<uint32_t>(k);
        return true;
    };
    auto as_fconst = [&](Value* v, double& out) -> bool {
        if (!v || !v->is_instruction()) return false;
        const brass::Instruction* cd = v->defining_instruction();
        if (!cd || (!allow_cross_block && cd->parent() != cur) ||
            cd->opcode() != brass::Opcode::fconst_f64 || cd->type() != Type::f64()) {
            return false;
        }
        out = cd->imm_f64();
        return true;
    };
    double c = 0.0;
    if (def->opcode() == brass::Opcode::sdiv && as_fconst(def->operand(1), c) && pow2_k(c, false, out_shift)) {
        out_sum = def->operand(0);
        return true;
    }
    if (def->opcode() == brass::Opcode::mul) {
        if (as_fconst(def->operand(1), c) && pow2_k(c, true, out_shift)) {
            out_sum = def->operand(0);
            return true;
        }
        if (as_fconst(def->operand(0), c) && pow2_k(c, true, out_shift)) {
            out_sum = def->operand(1);
            return true;
        }
    }
    return false;
}

// Pure non-negative uint32 addition tree (<= 16 terms -> max < 2^36, exact in
// both f64 and unsigned/signed i64). Used for `((a >>> 0) + (b >>> 0)) / 2**k | 0`.
bool can_lower_u32_sum_to_i64(Value* v, BasicBlock* cur, bool allow_cross_block, int& terms_left) {
    if (!v || !v->is_instruction()) return false;
    const brass::Instruction* def = v->defining_instruction();
    if (!def || (!allow_cross_block && def->parent() != cur)) return false;
    if (def->opcode() == brass::Opcode::sitofp_f64_i64 && def->operand_count() == 1) {
        Value* z = def->operand(0);
        if (z && z->is_instruction()) {
            const brass::Instruction* zdef = z->defining_instruction();
            if (zdef && (allow_cross_block || zdef->parent() == def->parent()) &&
                zdef->opcode() == brass::Opcode::zext_i64 && zdef->operand_count() == 1 &&
                zdef->operand(0)->type() == Type::i32()) {
                return terms_left-- > 0;
            }
        }
    }
    if (def->opcode() == brass::Opcode::fconst_f64) {
        const double c = def->imm_f64();
        if (std::isfinite(c) && std::trunc(c) == c && c >= 0.0 && c <= 4294967295.0) {
            return terms_left-- > 0;
        }
    }
    if (def->opcode() == brass::Opcode::add && def->type() == Type::f64() && def->operand_count() == 2) {
        return can_lower_u32_sum_to_i64(def->operand(0), cur, allow_cross_block, terms_left) &&
               can_lower_u32_sum_to_i64(def->operand(1), cur, allow_cross_block, terms_left);
    }
    return false;
}

Value* emit_u32_sum_to_i64(Builder& b, Value* v) {
    const brass::Instruction* def = v->defining_instruction();
    if (def->opcode() == brass::Opcode::sitofp_f64_i64) return def->operand(0);
    if (def->opcode() == brass::Opcode::fconst_f64) {
        return b.build_iconst_i64(static_cast<int64_t>(def->imm_f64()));
    }
    Value* lhs = emit_u32_sum_to_i64(b, def->operand(0));
    Value* rhs = emit_u32_sum_to_i64(b, def->operand(1));
    return b.build_add(lhs, rhs);
}

// ToInt32 of the Value or double `v` (`is_f64`): inline for a Number
// int32_convertible accepts, else inline bit-extraction for f64 (zero calls,
// so live XMM values in enclosing loops are never spilled across a call) or
// the helper for boxed values.
Value* lower_to_int32(Builder& b, Value* v, bool is_f64, bool allow_cross_block = false) {
    BasicBlock* cur = b.current_block();
    // Look-through returns a value of this block's making (or a dominating
    // block's when the function has no resume points, il_lowering_resume.cpp).
    if (is_f64 && v && v->is_instruction()) {
        const brass::Instruction* def = v->defining_instruction();
        if (def && (allow_cross_block || def->parent() == cur)) {
            if (def->opcode() == brass::Opcode::sitofp_f64_i32 && def->operand_count() == 1) {
                return def->operand(0);
            }
            if (def->opcode() == brass::Opcode::sitofp_f64_i64 && def->operand_count() == 1) {
                Value* z = def->operand(0);
                if (z && z->is_instruction()) {
                    const brass::Instruction* zdef = z->defining_instruction();
                    if (zdef && (allow_cross_block ? zdef->parent() == def->parent() : zdef->parent() == cur) &&
                        zdef->opcode() == brass::Opcode::zext_i64 &&
                        zdef->operand_count() == 1 && zdef->operand(0)->type() == Type::i32()) {
                        return zdef->operand(0);
                    }
                }
            }
            if (def->parent() == cur && def->opcode() == brass::Opcode::fconst_f64 && std::isfinite(def->imm_f64()) &&
                std::fabs(def->imm_f64()) <= 2147483647.0) {
                return b.build_iconst_i32(
                    static_cast<int32_t>(static_cast<int64_t>(def->imm_f64())));
            }
        }
    }
    const std::string prefix = "toi32_" + std::to_string(cur->parent()->next_block_id());
    BasicBlock* fast = b.append_block(prefix + "_fast");
    BasicBlock* slow = b.append_block(prefix + "_slow");
    BasicBlock* merge = b.append_block(prefix + "_merge");
    Value* result = b.add_block_param(merge, Type::i32());
    if (is_f64) slow->set_cold();

    // The conversion first: cvttsd2si answers INT64_MIN for NaN (every boxed
    // non-Number is a NaN as a double), the infinities and |v| >= 2^63, and
    // otherwise the truncation, whose low 32 bits are ToInt32. So one test of
    // its answer (`cmp i, 1; jo` in the backend) replaces the range test of
    // v's bits, and -2^63 itself, the one Number answered as INT64_MIN, takes
    // the slow path, which handles it.
    b.position_at_end(cur);
    Value* wide = b.build_fptosi_i64(is_f64 ? v : b.build_bitcast_f64_i64(v));
    b.build_br_if(b.build_eq(wide, b.build_iconst_i64(std::numeric_limits<int64_t>::min())), slow, fast);

    b.position_at_end(slow);
    Value* bits = is_f64 ? b.build_bitcast_i64_f64(v) : v;
    if (is_f64) {
        // ECMA-262 7.1.6 for |v| >= 2^63, NaN, or ±Inf:
        // For 2^63 <= |v| < 2^84 (0x43E0000000000000 <= abs_bits < 0x4530000000000000),
        // the low 32 bits of the integer magnitude are (mant << ((exp - 1075) & 63)).
        // For |v| >= 2^84, NaN, or ±Inf (abs_bits >= 0x4530000000000000), ToInt32 is 0.
        Value* abs_bits = b.build_and(bits, b.build_iconst_i64(0x7FFFFFFFFFFFFFFFULL));
        Value* in_range = b.build_ult(abs_bits, b.build_iconst_i64(0x4530000000000000ULL));
        Value* mant = b.build_or(b.build_and(abs_bits, b.build_iconst_i64(0x000FFFFFFFFFFFFFULL)),
                                 b.build_iconst_i64(0x0010000000000000ULL));
        Value* exp = b.build_lshr(abs_bits, b.build_iconst_i64(52));
        Value* shift = b.build_and(b.build_sub(exp, b.build_iconst_i64(1075)),
                                   b.build_iconst_i64(63));
        Value* mag = b.build_shl(mant, shift);
        Value* neg = b.build_sub(b.build_iconst_i64(0), mag);
        Value* is_neg = b.build_slt(v, b.build_fconst_f64(0.0));
        Value* signed_val = b.build_select(is_neg, neg, mag);
        Value* slow_i64 = b.build_select(in_range, signed_val, b.build_iconst_i64(0));
        b.build_br(merge, {b.build_trunc_i32(slow_i64)});
    } else {
        b.build_br(merge, {b.build_call("bronze_to_int32", Type::i32(), {v})});
    }

    b.position_at_end(fast);
    b.build_br(merge, {b.build_trunc_i32(wide)});

    b.position_at_end(merge);
    return result;
}

} // namespace

Value* box_f64_bits(Builder& b, Value* f) {
    Value* bits = b.build_bitcast_i64_f64(f);
    return b.build_select(b.build_ne(f, f), b.build_iconst_i64(static_cast<int64_t>(BRONZE_ABI_CANONICAL_NAN_BITS)),
                          bits);
}

Value* boxed_f64_source(Value* v, const BasicBlock* here) {
    const Instruction* def = v ? v->defining_instruction() : nullptr;
    if (def && def->opcode() == Opcode::bitcast_i64_tagged && def->operand_count() >= 1) {
        const Instruction* inner = def->operand(0)->defining_instruction();
        if (inner && inner->opcode() == Opcode::bitcast_tagged_i64 && inner->operand_count() >= 1) {
            def = inner->operand(0)->defining_instruction();
        }
    }
    if (def != nullptr && here != nullptr && def->parent() != here) return nullptr;
    // The box of an int32 (`box.i32`): the bits of its conversion, which is
    // never NaN and so needs no canonicalizing select.
    if (def && def->opcode() == Opcode::bitcast_i64_f64 && def->operand_count() >= 1) {
        const Instruction* conv = def->operand(0)->defining_instruction();
        if (conv && conv->opcode() == Opcode::sitofp_f64_i32) return def->operand(0);
        // A NUMBERS array's element or a double slot read as a double
        // (il_lowering_spec.cpp ElemLoad, SlotLoad): the stored box's bits,
        // canonical already. Only those two loads are f64 loads of their
        // alias classes.
        if (conv && (conv->opcode() == Opcode::load || conv->opcode() == Opcode::load_indexed) &&
            (conv->alias_class() == kBoxedElementAliasClass || conv->alias_class() == kObjectSlotAliasClass)) {
            return def->operand(0);
        }
        return nullptr;
    }
    if (!def || def->opcode() != Opcode::select || def->operand_count() < 3) return nullptr;
    const Instruction* nan = def->operand(1)->defining_instruction();
    if (!nan || nan->opcode() != Opcode::iconst_i64 ||
        static_cast<uint64_t>(nan->imm_i64()) != BRONZE_ABI_CANONICAL_NAN_BITS) {
        return nullptr;
    }
    const Instruction* bits = def->operand(2)->defining_instruction();
    if (!bits || bits->opcode() != Opcode::bitcast_i64_f64 || bits->operand(0)->type() != Type::f64()) return nullptr;
    return bits->operand(0);
}

bool is_ops_il_op(BronzeOp op) {
    switch (op) {
        case BronzeOp::ConstF64:
        case BronzeOp::ConstI32:
        case BronzeOp::ConstBool:
        case BronzeOp::ConstUndefined:
        case BronzeOp::ConstNull:
        case BronzeOp::GetNewTarget:
        case BronzeOp::Add:
        case BronzeOp::Sub:
        case BronzeOp::Mul:
        case BronzeOp::Div:
        case BronzeOp::Mod:
        case BronzeOp::Neg:
        case BronzeOp::BitAnd:
        case BronzeOp::BitOr:
        case BronzeOp::BitXor:
        case BronzeOp::Shl:
        case BronzeOp::Shr:
        case BronzeOp::UShr:
        case BronzeOp::BitNot:
        case BronzeOp::ToInt32:
        case BronzeOp::ToNumeric:
        case BronzeOp::NumericStep:
        case BronzeOp::ToPropertyKey:
        case BronzeOp::RelLt:
        case BronzeOp::RelLe:
        case BronzeOp::RelGt:
        case BronzeOp::RelGe:
        case BronzeOp::StrictEq:
        case BronzeOp::LooseEq:
        case BronzeOp::CmpLt:
        case BronzeOp::CmpLe:
        case BronzeOp::CmpGt:
        case BronzeOp::CmpGe:
        case BronzeOp::CmpEq:
        case BronzeOp::CmpNe:
        case BronzeOp::NumTruthy:
        case BronzeOp::IsNumber:
        case BronzeOp::IsDenseArray:
        case BronzeOp::IsTypedArray:
        case BronzeOp::IsPlainArray:
        case BronzeOp::IsPlainFunction:
        case BronzeOp::IsCollection:
        case BronzeOp::CollectionOp:
        case BronzeOp::StringInternProbe:
        case BronzeOp::IsNullish:
        case BronzeOp::TypeOf:
        case BronzeOp::TypeOfIs:
        case BronzeOp::ArrayPush:
        case BronzeOp::ArrayPop:
        case BronzeOp::InstanceOf:
        case BronzeOp::In:
        case BronzeOp::ClassExtend:
        case BronzeOp::PrivateNew:
        case BronzeOp::PrivateHas:
        case BronzeOp::PrivateGet:
        case BronzeOp::PrivateAdd:
        case BronzeOp::PrivateSet:
        case BronzeOp::PrivateMisuse:
            return true;
        default:
            return false;
    }
}

bool lower_ops_instruction(
    IlLowering* lowering,
    const BronzeInstruction& inst_ast,
    Builder& b,
    Function* /*fn*/,
    std::unordered_map<uint32_t, Value*>& val_map,
    Value*& res_val
) {
    Type res_type = lower_type(inst_ast.result_type);
    auto get_opd = [&](size_t idx) -> Value* {
        if (idx < inst_ast.operands.size()) {
            uint32_t id = inst_ast.operands[idx];
            if (lowering) {
                return lowering->get_val_by_id(id, b, val_map);
            }
            if (val_map.count(id)) return val_map[id];
        }
        return nullptr;
    };

    switch (inst_ast.op) {
        case BronzeOp::ConstF64:
            res_val = b.build_fconst_f64(inst_ast.imm_f64);
            return true;
        case BronzeOp::ConstI32:
            res_val = b.build_iconst_i32(static_cast<int32_t>(inst_ast.imm_i64));
            return true;
        case BronzeOp::ConstBool:
            res_val = b.build_iconst_i32(inst_ast.imm_bool ? 1 : 0);
            return true;
        case BronzeOp::ConstUndefined:
            res_val = b.build_iconst_i64(static_cast<int64_t>(kUndefinedTag));
            return true;
        case BronzeOp::ConstNull:
            res_val = b.build_iconst_i64(static_cast<int64_t>(kNullTag));
            return true;
        case BronzeOp::GetNewTarget: {
            res_val = b.build_call("bronze_get_new_target", Type::i64(), {});
            return true;
        }

        case BronzeOp::Add: {
            Value* op0 = get_opd(0);
            Value* op1 = get_opd(1);
            if (!op0 || !op1) return false;
            if (res_type == Type::f64()) {
                op0 = lowering->ensure_type(op0, Type::f64(), b);
                op1 = lowering->ensure_type(op1, Type::f64(), b);
                res_val = b.build_add(op0, op1);
            } else if (res_type == Type::i64()) {
                op0 = lowering->ensure_type(op0, Type::i64(), b);
                op1 = lowering->ensure_type(op1, Type::i64(), b);
                res_val = lowering->dynamic_arith(b, BronzeOp::Add, op0, op1);
            } else {
                op0 = lowering->ensure_type(op0, Type::i32(), b);
                op1 = lowering->ensure_type(op1, Type::i32(), b);
                res_val = b.build_add(op0, op1);
            }
            return true;
        }

        case BronzeOp::Sub:
        case BronzeOp::Mul:
        case BronzeOp::Div: {
            Value* op0 = get_opd(0);
            Value* op1 = get_opd(1);
            if (!op0 || !op1) return false;
            if (res_type == Type::i64()) {
                op0 = lowering->ensure_type(op0, Type::i64(), b);
                op1 = lowering->ensure_type(op1, Type::i64(), b);
                if (inst_ast.op == BronzeOp::Sub && inst_ast.imm_i64 != 0) {
                    // il::kSubConvertsPowBase: `x ** 1` is that conversion, with the errors of `**`.
                    res_val = lower_dynamic_arith(lowering->prop_lowering(), b, inst_ast.op, op0, op1,
                                                  "bronze_dynamic_pow", b.build_bitcast_i64_f64(b.build_fconst_f64(1.0)));
                    return true;
                }
                res_val = lowering->dynamic_arith(b, inst_ast.op, op0, op1);
            } else if (res_type == Type::f64()) {
                op0 = lowering->ensure_type(op0, Type::f64(), b);
                op1 = lowering->ensure_type(op1, Type::f64(), b);
                res_val = (inst_ast.op == BronzeOp::Sub) ? b.build_sub(op0, op1) :
                          (inst_ast.op == BronzeOp::Mul) ? b.build_mul(op0, op1) :
                                                           b.build_sdiv(op0, op1);
            } else {
                op0 = lowering->ensure_type(op0, Type::i32(), b);
                op1 = lowering->ensure_type(op1, Type::i32(), b);
                res_val = (inst_ast.op == BronzeOp::Sub) ? b.build_sub(op0, op1) :
                          (inst_ast.op == BronzeOp::Mul) ? b.build_mul(op0, op1) :
                                                           b.build_sdiv(op0, op1);
            }
            return true;
        }

        case BronzeOp::Mod: {
            Value* op0 = get_opd(0);
            Value* op1 = get_opd(1);
            if (!op0 || !op1) return false;
            if (res_type == Type::i64()) {
                op0 = lowering->ensure_type(op0, Type::i64(), b);
                op1 = lowering->ensure_type(op1, Type::i64(), b);
                res_val = lower_dynamic_mod(lowering->prop_lowering(), b, op0, op1);
            } else if (res_type == Type::f64()) {
                op0 = lowering->ensure_type(op0, Type::f64(), b);
                op1 = lowering->ensure_type(op1, Type::f64(), b);
                res_val = b.build_call("bronze_f64_mod", Type::f64(), {op0, op1});
            } else {
                op0 = lowering->ensure_type(op0, Type::i32(), b);
                op1 = lowering->ensure_type(op1, Type::i32(), b);
                res_val = b.build_smod(op0, op1);
            }
            return true;
        }

        case BronzeOp::Neg: {
            Value* op0 = get_opd(0);
            if (!op0) return false;
            if (res_type == Type::i64()) {
                op0 = lowering->ensure_type(op0, Type::i64(), b);
                res_val = lower_dynamic_neg(lowering->prop_lowering(), b, op0);
            } else if (res_type == Type::f64()) {
                op0 = lowering->ensure_type(op0, Type::f64(), b);
                res_val = b.build_neg(op0);
            } else {
                op0 = lowering->ensure_type(op0, Type::i32(), b);
                res_val = b.build_neg(op0);
            }
            return true;
        }

        case BronzeOp::BitAnd:
        case BronzeOp::BitOr:
        case BronzeOp::BitXor:
        case BronzeOp::Shl:
        case BronzeOp::Shr:
        case BronzeOp::UShr: {
            if (res_type == Type::i64()) {
                Value* op0 = lowering->ensure_type(get_opd(0), Type::i64(), b);
                Value* op1 = lowering->ensure_type(get_opd(1), Type::i64(), b);
                const char* helper =
                    inst_ast.op == BronzeOp::BitAnd ? "bronze_dynamic_bitand" :
                    inst_ast.op == BronzeOp::BitOr  ? "bronze_dynamic_bitor" :
                    inst_ast.op == BronzeOp::BitXor ? "bronze_dynamic_bitxor" :
                    inst_ast.op == BronzeOp::Shl    ? "bronze_dynamic_shl" :
                    inst_ast.op == BronzeOp::Shr    ? "bronze_dynamic_shr" :
                                                      "bronze_dynamic_ushr";
                res_val = lower_dynamic_bitwise(lowering->prop_lowering(), b, inst_ast.op, op0, op1, helper);
                return true;
            }
            Value* op0 = lowering->ensure_type(get_opd(0), Type::i32(), b);
            Value* op1 = lowering->ensure_type(get_opd(1), Type::i32(), b);
            Value* r = nullptr;
            switch (inst_ast.op) {
                case BronzeOp::BitAnd: r = b.build_and(op0, op1); break;
                case BronzeOp::BitOr:  r = b.build_or(op0, op1); break;
                case BronzeOp::BitXor: r = b.build_xor(op0, op1); break;
                case BronzeOp::Shl: {
                    Value* count = b.build_and(op1, b.build_iconst_i32(31));
                    r = b.build_shl(op0, count);
                    break;
                }
                case BronzeOp::Shr: {
                    Value* count = b.build_and(op1, b.build_iconst_i32(31));
                    r = b.build_ashr(op0, count);
                    break;
                }
                default: { // UShr
                    Value* count = b.build_and(op1, b.build_iconst_i32(31));
                    r = b.build_lshr(op0, count);
                    break;
                }
            }
            if (res_type == Type::f64()) {
                if (inst_ast.op == BronzeOp::UShr) {
                    Value* zext = b.build_zext_i64(r);
                    res_val = b.build_sitofp_f64_i64(zext);
                } else {
                    res_val = b.build_sitofp_f64_i32(r);
                }
            } else {
                res_val = r;
            }
            return true;
        }
        case BronzeOp::BitNot: {
            if (res_type == Type::i64()) {
                Value* op0 = lowering->ensure_type(get_opd(0), Type::i64(), b);
                res_val = lower_dynamic_bitnot(lowering->prop_lowering(), b, op0);
            } else {
                Value* op0 = lowering->ensure_type(get_opd(0), Type::i32(), b);
                Value* r = b.build_xor(op0, b.build_iconst_i32(-1));
                res_val = (res_type == Type::f64()) ? b.build_sitofp_f64_i32(r) : r;
            }
            return true;
        }

        case BronzeOp::ToInt32: {
            Value* op0 = get_opd(0);
            if (!op0) return false;
            const bool allow_cross_block = !lowering->cur_fn_has_resume_points();
            if (op0->type() == Type::i32()) {
                res_val = op0;
            } else if (op0->type() == Type::f64()) {
                int budget = 16;
                Value* sum_val = nullptr;
                uint32_t shift = 0;
                if (can_lower_to_int32_exact(op0, b.current_block(), allow_cross_block, budget)) {
                    res_val = emit_to_int32_exact(b, op0);
                } else if (op0->is_instruction() &&
                           match_pow2_div_shift(op0->defining_instruction(), allow_cross_block, b.current_block(),
                                                sum_val, shift) &&
                           can_lower_u32_sum_to_i64(sum_val, b.current_block(), allow_cross_block, (budget = 16))) {
                    Value* sum64 = emit_u32_sum_to_i64(b, sum_val);
                    res_val = b.build_trunc_i32(
                        b.build_lshr(sum64, b.build_iconst_i64(static_cast<int64_t>(shift))));
                } else {
                    res_val = lower_to_int32(b, op0, /*is_f64=*/true, allow_cross_block);
                }
            } else {
                Value* d = lowering->ensure_type(op0, Type::i64(), b);
                res_val = lower_to_int32(b, d, /*is_f64=*/false, allow_cross_block);
            }
            return true;
        }
        case BronzeOp::ToNumeric: {
            Value* op0 = get_opd(0);
            if (!op0) return false;
            if (res_type == Type::f64()) {
                res_val = lowering->ensure_type(op0, Type::f64(), b);
            } else {
                res_val = lower_dynamic_to_numeric(lowering->prop_lowering(), b,
                                                   lowering->ensure_type(op0, Type::i64(), b));
            }
            return true;
        }
        case BronzeOp::ToPropertyKey: {
            Value* base = get_opd(0);
            Value* key = get_opd(1);
            if (!base || !key) return false;
            res_val = lower_reference_key(lowering->prop_lowering(), b, lowering->ensure_type(base, Type::i64(), b),
                                          lowering->ensure_type(key, Type::i64(), b));
            return true;
        }
        case BronzeOp::NumericStep: {
            Value* op0 = get_opd(0);
            if (!op0) return false;
            res_val = lower_numeric_step(lowering->prop_lowering(), b, lowering->ensure_type(op0, Type::i64(), b),
                                         inst_ast.imm_i64 >= 0 ? 1 : -1);
            return true;
        }

        case BronzeOp::RelLt:
        case BronzeOp::RelLe:
        case BronzeOp::RelGt:
        case BronzeOp::RelGe: {
            Value* op0 = lowering->ensure_type(get_opd(0), Type::i64(), b);
            Value* op1 = lowering->ensure_type(get_opd(1), Type::i64(), b);
            const char* helper = (inst_ast.op == BronzeOp::RelLt) ? "bronze_rel_lt" :
                                 (inst_ast.op == BronzeOp::RelLe) ? "bronze_rel_le" :
                                 (inst_ast.op == BronzeOp::RelGt) ? "bronze_rel_gt" : "bronze_rel_ge";
            res_val = lower_dynamic_relational(lowering->prop_lowering(), b, inst_ast.op, op0, op1, helper);
            lowering->note_boolean(res_val);
            return true;
        }

        case BronzeOp::StrictEq: {
            Value* op0 = get_opd(0);
            Value* op1 = get_opd(1);
            if (op0->type() == Type::f64() && op1->type() == Type::f64()) {
                res_val = b.build_eq(op0, op1);
            } else if (op0->type() == Type::i32() && op1->type() == Type::i32()) {
                res_val = b.build_eq(op0, op1);
            } else if (const int known = strict_eq_number_side(op0, op1); known >= 0) {
                // One side a Number: the other is equal exactly when it is a
                // Number of the same value. Every other value's bits are a
                // NaN as a double (tags sit above the Number range), so one
                // f64 compare answers both, NaN and -0 as IsStrictlyEqual has
                // them.
                Value* num = lowering->ensure_type(known == 0 ? op0 : op1, Type::f64(), b);
                Value* other = lowering->ensure_type(known == 0 ? op1 : op0, Type::i64(), b);
                res_val = b.build_eq(b.build_bitcast_f64_i64(other), num);
            } else {
                const bool str0 = lowering && lowering->is_interned_string(op0);
                const bool str1 = lowering && lowering->is_interned_string(op1);
                op0 = lowering->ensure_type(op0, Type::i64(), b);
                op1 = lowering->ensure_type(op1, Type::i64(), b);
                // il.h kStrictEqIdentityDispatch (1): either answer for two
                // operands with different bits is a correct path, so the bits
                // decide; one compare in place of the String arm's loads.
                constexpr int64_t kIdentityDispatch = 1;
                constexpr int64_t kInternedOrUndefRhs = 2;
                if (inst_ast.imm_i64 == kIdentityDispatch) {
                    res_val = b.build_eq(op0, op1);
                } else if (inst_ast.imm_i64 == kInternedOrUndefRhs && lowering &&
                           !lowering->prop_lowering().arms_marked()) {
                    res_val = lower_interned_string_strict_eq(b, op0, op1, /*lit_is_string=*/false);
                } else if ((str0 || str1) && !lowering->prop_lowering().arms_marked()) {
                    if (str0 && str1) {
                        res_val = b.build_eq(op0, op1);
                    } else {
                        res_val = lower_interned_string_strict_eq(b, str0 ? op1 : op0, str0 ? op0 : op1);
                    }
                } else {
                    res_val = lowering->dynamic_strict_eq(b, op0, op1);
                }
            }
            if (lowering) lowering->note_boolean(res_val);
            return true;
        }

        case BronzeOp::LooseEq: {
            Value* op0 = get_opd(0);
            Value* op1 = get_opd(1);
            if (op0->type() == Type::f64() && op1->type() == Type::f64()) {
                res_val = b.build_eq(op0, op1);
            } else if (op0->type() == Type::i32() && op1->type() == Type::i32()) {
                res_val = b.build_eq(op0, op1);
            } else if (is_nullish_constant(op0) || is_nullish_constant(op1)) {
                Value* other = is_nullish_constant(op0) ? op1 : op0;
                if (other->type() == Type::f64() || other->type() == Type::i32()) {
                    res_val = b.build_iconst_i32(0);
                } else {
                    other = lowering->ensure_type(other, Type::i64(), b);
                    Value* k_null = b.build_iconst_i64(static_cast<int64_t>(kNullTag));
                    Value* k_undef = b.build_iconst_i64(static_cast<int64_t>(kUndefinedTag));
                    res_val = b.build_or(b.build_eq(other, k_null), b.build_eq(other, k_undef));
                }
            } else {
                op0 = lowering->ensure_type(op0, Type::i64(), b);
                op1 = lowering->ensure_type(op1, Type::i64(), b);
                res_val = lower_dynamic_loose_eq(lowering->prop_lowering(), b, op0, op1);
            }
            if (lowering) lowering->note_boolean(res_val);
            return true;
        }

        case BronzeOp::CmpLt:
        case BronzeOp::CmpLe:
        case BronzeOp::CmpGt:
        case BronzeOp::CmpGe:
        case BronzeOp::CmpEq:
        case BronzeOp::CmpNe: {
            Value* op0 = get_opd(0);
            Value* op1 = get_opd(1);
            if (op0->type() == Type::f64() || op1->type() == Type::f64()) {
                op0 = lowering->ensure_type(op0, Type::f64(), b);
                op1 = lowering->ensure_type(op1, Type::f64(), b);
            } else if (op0->type() == Type::i64() || op1->type() == Type::i64()) {
                op0 = lowering->ensure_type(op0, Type::i64(), b);
                op1 = lowering->ensure_type(op1, Type::i64(), b);
            } else {
                op0 = lowering->ensure_type(op0, Type::i32(), b);
                op1 = lowering->ensure_type(op1, Type::i32(), b);
            }
            if (inst_ast.op == BronzeOp::CmpLt) res_val = b.build_slt(op0, op1);
            else if (inst_ast.op == BronzeOp::CmpLe) res_val = b.build_sle(op0, op1);
            else if (inst_ast.op == BronzeOp::CmpGt) res_val = b.build_sgt(op0, op1);
            else if (inst_ast.op == BronzeOp::CmpGe) res_val = b.build_sge(op0, op1);
            else if (inst_ast.op == BronzeOp::CmpEq) res_val = b.build_eq(op0, op1);
            else res_val = b.build_ne(op0, op1);
            return true;
        }

        case BronzeOp::NumTruthy: {
            // brass's f64 `ne` is the UNORDERED compare (it is CmpNe's, where
            // `NaN !== NaN` must be true), so on its own it calls NaN truthy.
            // ToBoolean wants the ORDERED "not 0": also require x == x, the
            // ordered equality that is false exactly at NaN.
            Value* op0 = lowering->ensure_type(get_opd(0), Type::f64(), b);
            Value* zero = b.build_fconst_f64(0.0);
            Value* nonZero = b.build_ne(op0, zero);
            Value* notNaN = b.build_eq(op0, op0);
            res_val = b.build_and(nonZero, notNaN);
            return true;
        }

        case BronzeOp::IsNumber: {
            // A double, or a box of one made here (an array's header length,
            // a typed element), is a Number without a test.
            Value* opd = get_opd(0);
            if (opd != nullptr && (opd->type() == Type::f64() || boxed_f64_source(opd) != nullptr)) {
                res_val = b.build_iconst_i32(1);
                return true;
            }
            Value* src = lowering->ensure_type(opd, Type::i64(), b);
            Value* limit = b.build_iconst_i64(static_cast<int64_t>(kBronzeNumberMaxBits));
            res_val = b.build_ule(src, limit);
            return true;
        }

        case BronzeOp::IsDenseArray: {
            if (!lowering->prop_lowering().inline_sets()) {
                res_val = b.build_iconst_i32(0);
                return true;
            }
            Value* src = lowering->ensure_type(get_opd(0), Type::i64(), b);
            const auto max_index = static_cast<uint32_t>(inst_ast.imm_i64 & kDenseIndexMask);
            const bool numbers = (inst_ast.imm_i64 & kDenseNumbers) != 0;
            const bool dynamic = (inst_ast.imm_i64 & kDenseDynamic) != 0;
            res_val = lowering->prop_lowering().lower_is_dense_array(b, src, max_index, numbers, dynamic);
            return true;
        }

        case BronzeOp::IsTypedArray: {
            Value* src = lowering->ensure_type(get_opd(0), Type::i64(), b);
            res_val = lowering->prop_lowering().lower_is_typed_array(b, src, inst_ast.imm_i64);
            return true;
        }

        // array.push (il_op.h): the inline append where the element block has
        // room, the runtime's push past it.
        case BronzeOp::ArrayPush: {
            Value* arr = lowering->ensure_type(get_opd(0), Type::i64(), b);
            std::vector<Value*> vals;
            vals.reserve(inst_ast.operands.size() > 1 ? inst_ast.operands.size() - 1 : 0);
            for (size_t i = 1; i < inst_ast.operands.size(); ++i) {
                vals.push_back(lowering->ensure_type(get_opd(i), Type::i64(), b));
            }
            BasicBlock* cur = b.current_block();
            const std::string prefix = "arrpush_" + std::to_string(cur->parent()->next_block_id());
            BasicBlock* slow = b.append_block(prefix + "_slow");
            BasicBlock* merge = b.append_block(prefix + "_merge");
            slow->set_cold();
            Value* result = b.add_block_param(merge, Type::i64());
            b.position_at_end(cur);
            Value* ptr = b.build_lshr(b.build_shl(arr, b.build_iconst_i64(16)), b.build_iconst_i64(16));
            Value* fast = lowering->prop_lowering().lower_array_push_n(
                b, ptr, vals, slow, (inst_ast.imm_i64 & kStoreNumber) != 0, /*already_plain=*/true);
            b.build_br(merge, {fast});
            b.position_at_end(slow);
            if (vals.size() == 1) {
                b.build_br(merge, {b.build_call("bronze_array_push1", Type::i64(), {arr, vals[0]})});
            } else {
                Value* argv = lowering->stage_argv(b, vals);
                b.build_br(merge, {b.build_call("bronze_array_push", Type::i64(),
                                                {b.build_iconst_i64(0), arr,
                                                 b.build_iconst_i32(static_cast<int32_t>(vals.size())), argv})});
            }
            b.position_at_end(merge);
            res_val = result;
            return true;
        }

        case BronzeOp::ArrayPop: {
            Value* arr = lowering->ensure_type(get_opd(0), Type::i64(), b);
            BasicBlock* cur = b.current_block();
            const std::string prefix = "arrpop_" + std::to_string(cur->parent()->next_block_id());
            BasicBlock* slow = b.append_block(prefix + "_slow");
            BasicBlock* merge = b.append_block(prefix + "_merge");
            slow->set_cold();
            Value* result = b.add_block_param(merge, Type::i64());
            b.position_at_end(cur);
            Value* ptr = b.build_lshr(b.build_shl(arr, b.build_iconst_i64(16)), b.build_iconst_i64(16));
            Value* fast = lowering->prop_lowering().lower_array_pop(
                b, ptr, slow, /*already_plain=*/true, (inst_ast.imm_i64 & kStoreNumber) != 0);
            b.build_br(merge, {fast});
            b.position_at_end(slow);
            b.build_br(merge, {b.build_call("bronze_array_pop", Type::i64(),
                                            {b.build_iconst_i64(0), arr, b.build_iconst_i32(0), b.build_iconst_i64(0)})});
            b.position_at_end(merge);
            res_val = result;
            return true;
        }

        case BronzeOp::IsPlainArray: {
            res_val = lowering->prop_lowering().lower_is_plain_array(
                b, lowering->ensure_type(get_opd(0), Type::i64(), b));
            return true;
        }

        case BronzeOp::IsPlainFunction: {
            res_val = lowering->prop_lowering().lower_is_plain_function(
                b, lowering->ensure_type(get_opd(0), Type::i64(), b));
            return true;
        }

        case BronzeOp::StringInternProbe: {
            res_val = lower_string_intern_probe(b, lowering->ensure_type(get_opd(0), Type::i64(), b));
            return true;
        }

        case BronzeOp::IsCollection: {
            res_val = lowering->prop_lowering().lower_is_collection(
                b, lowering->ensure_type(get_opd(0), Type::i64(), b), static_cast<int32_t>(inst_ast.imm_i64));
            return true;
        }

        // collection.op (il_op.h): fast inline probe/set stubs (get/has/set/add).
        case BronzeOp::CollectionOp: {
            Value* recv = lowering->ensure_type(get_opd(0), Type::i64(), b);
            Value* key = lowering->ensure_type(get_opd(1), Type::i64(), b);
            if (inst_ast.imm_i64 >= BRONZE_ABI_COLLECTION_MAP_SET) {
                Value* val = inst_ast.operands.size() >= 3 ? lowering->ensure_type(get_opd(2), Type::i64(), b) : key;
                res_val = b.build_call(lowering->prop_lowering().stub_sym(kCollectionSetStub), Type::i64(),
                                       {recv, key, val, b.build_iconst_i32(static_cast<int32_t>(inst_ast.imm_i64))});
                return true;
            }
            const char* stub = inst_ast.imm_i64 >= BRONZE_ABI_COLLECTION_WEAKMAP_GET
                ? kWeakCollectionOpStub
                : kCollectionOpStub;
            res_val = b.build_call(lowering->prop_lowering().stub_sym(stub), Type::i64(),
                                   {recv, key, b.build_iconst_i32(static_cast<int32_t>(inst_ast.imm_i64))});
            return true;
        }

        case BronzeOp::IsNullish: {
            Value* op0 = lowering->ensure_type(get_opd(0), Type::i64(), b);
            Value* is_null = b.build_eq(op0, b.build_iconst_i64(static_cast<int64_t>(kNullTag)));
            Value* masked = b.build_and(op0, b.build_iconst_i64(~4LL));
            Value* is_undef_or_hole = b.build_eq(masked, b.build_iconst_i64(static_cast<int64_t>(kUndefinedTag)));
            res_val = b.build_or(is_null, is_undef_or_hole);
            if (lowering) lowering->note_boolean(res_val);
            return true;
        }

        case BronzeOp::TypeOf: {
            Value* op0 = get_opd(0);
            if (!op0) return false;
            Value* src = lowering->ensure_type(op0, Type::i64(), b);
            res_val = b.build_call(lowering->prop_lowering().stub_sym(kTypeOfStub), Type::i64(), {src});
            return true;
        }

        case BronzeOp::TypeOfIs: {
            Value* op0 = get_opd(0);
            if (!op0) return false;
            if (op0->type() == Type::f64()) {
                res_val = b.build_iconst_i32(inst_ast.imm_i64 == 3 ? 1 : 0);
            } else {
                res_val = lower_typeof_is(b, lowering->ensure_type(op0, Type::i64(), b), inst_ast.imm_i64);
            }
            if (lowering) lowering->note_boolean(res_val);
            return true;
        }

        case BronzeOp::InstanceOf: {
            Value* op0 = lowering->ensure_type(get_opd(0), Type::i64(), b);
            Value* op1 = lowering->ensure_type(get_opd(1), Type::i64(), b);
            res_val = lowering->prop_lowering().lower_instanceof(b, op0, op1);
            if (lowering) lowering->note_boolean(res_val);
            return true;
        }

        case BronzeOp::In: {
            Value* op1 = lowering->ensure_type(get_opd(1), Type::i64(), b);
            Value* op0 = get_opd(0);
            if (!op0) return false;
            res_val = lowering->prop_lowering().lower_has_elem(b, op1, op0);
            return true;
        }

        case BronzeOp::ClassExtend: {
            Value* sub = lowering->ensure_type(get_opd(0), Type::i64(), b);
            Value* sup = lowering->ensure_type(get_opd(1), Type::i64(), b);
            b.build_call("bronze_class_extends", Type::void_type(), {sub, sup});
            res_val = nullptr;
            return true;
        }

        case BronzeOp::PrivateNew: {
            res_val = b.build_call("bronze_private_new", Type::i64(), {});
            return true;
        }

        case BronzeOp::PrivateHas: {
            Value* table = lowering->ensure_type(get_opd(0), Type::i64(), b);
            Value* obj = lowering->ensure_type(get_opd(1), Type::i64(), b);
            uint32_t key_idx = inst_ast.string_literal.empty() ? inst_ast.index : lowering->find_key_constant(inst_ast.string_literal);
            Value* key_id = lowering->get_key_id(b, key_idx);
            res_val = b.build_call("bronze_private_has", Type::i32(), {table, obj, key_id});
            res_val = b.build_and(res_val, b.build_iconst_i32(1));
            return true;
        }

        case BronzeOp::PrivateGet: {
            Value* table = lowering->ensure_type(get_opd(0), Type::i64(), b);
            Value* obj = lowering->ensure_type(get_opd(1), Type::i64(), b);
            uint32_t key_idx = inst_ast.string_literal.empty() ? inst_ast.index : lowering->find_key_constant(inst_ast.string_literal);
            Value* key_id = lowering->get_key_id(b, key_idx);
            res_val = b.build_call(lowering->prop_lowering().stub_sym(kPrivateGetStub), Type::i64(), {table, obj, key_id});
            return true;
        }

        case BronzeOp::PrivateAdd: {
            Value* table = lowering->ensure_type(get_opd(0), Type::i64(), b);
            Value* obj = lowering->ensure_type(get_opd(1), Type::i64(), b);
            Value* val = lowering->ensure_type(get_opd(2), Type::i64(), b);
            b.build_call("bronze_private_add", Type::void_type(), {table, obj, val});
            res_val = nullptr;
            return true;
        }

        case BronzeOp::PrivateSet: {
            Value* table = lowering->ensure_type(get_opd(0), Type::i64(), b);
            Value* obj = lowering->ensure_type(get_opd(1), Type::i64(), b);
            Value* val = lowering->ensure_type(get_opd(2), Type::i64(), b);
            uint32_t key_idx = inst_ast.string_literal.empty() ? inst_ast.index : lowering->find_key_constant(inst_ast.string_literal);
            Value* key_id = lowering->get_key_id(b, key_idx);
            b.build_call(lowering->prop_lowering().stub_sym(kPrivateSetStub), Type::void_type(), {table, obj, val, key_id});
            res_val = nullptr;
            return true;
        }

        case BronzeOp::PrivateMisuse: {
            uint32_t key_idx = inst_ast.string_literal.empty() ? inst_ast.index : lowering->find_key_constant(inst_ast.string_literal);
            Value* key_id = lowering->get_key_id(b, key_idx);
            Value* code_val = b.build_iconst_i32(static_cast<int32_t>(inst_ast.imm_i64));
            res_val = b.build_call("bronze_private_misuse", Type::i64(), {key_id, code_val});
            return true;
        }

        default:
            return false;
    }
}

} // namespace il2mir
