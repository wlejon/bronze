// The dynamic (NaN-boxed) forms of the numeric ops: `+ - * / %`, unary `-`,
// `~`, `& | ^ << >> >>>`, `< <= > >=`, `==`, `++`/`--` (numeric.step) and
// ToNumeric. Each computes Numbers inline and hands everything else (a
// String, a BigInt, an object with valueOf, a non-finite operand of a bitwise
// op) to its runtime helper.
//
// EVIDENCE (il_abi.h kArithArm*, opt/speculate/evidence.cpp planArith): the
// helper's block is the instruction's slow arm, counted; in a build made to
// be harvested the inline arm marks kArithArmNumbers, kArithArmDouble0 /
// kArithArmDouble1 for an operand that was a Number but no int32 (a
// fraction, -0, NaN, an infinity or out of range), and, for the ops whose
// result can leave the int32 range, kArithArmResultDouble for a result that
// was no int32. A plain build marks none of them.

#include "il_lowering_dynamic.h"
#include "il_lowering.h"
#include "il_lowering_ops.h"
#include "il_abi.h"
#include "il_prop_stubs.h"
#include <bit>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <string>

namespace il2mir {

namespace {

Value* iconst64(Builder& b, uint64_t v) { return b.build_iconst_i64(static_cast<int64_t>(v)); }

// Recognizes a constant boxed double whose value is an exact int32 (not -0).
bool constant_exact_int32_bits(Value* v, int32_t& out) {
    if (!v || !v->is_instruction()) return false;
    const brass::Instruction* def = v->defining_instruction();
    if (!def || def->opcode() != brass::Opcode::iconst_i64) return false;
    const uint64_t bits = static_cast<uint64_t>(def->imm_i64());
    if (bits > kBronzeNumberMaxBits || bits == 0x8000000000000000ULL) return false;
    const double d = std::bit_cast<double>(bits);
    if (!std::isfinite(d) || d < -2147483648.0 || d > 2147483647.0) return false;
    const int32_t k = static_cast<int32_t>(d);
    if (static_cast<double>(k) != d) return false;
    out = k;
    return true;
}

// Whether the Number bits `bits` (an i64) are an int32's: in range, integral
// and not -0. An i32 0/1.
Value* is_int32_number(Builder& b, Value* bits) {
    Value* f = b.build_bitcast_f64_i64(bits);
    Value* exact = b.build_eq(b.build_sitofp_f64_i64(b.build_sext_i64(inline_to_int32(b, f))), f);
    Value* neg_zero = b.build_eq(bits, b.build_iconst_i64(INT64_MIN));
    return b.build_and(b.build_and(int32_convertible(b, bits), exact), b.build_xor(neg_zero, b.build_iconst_i32(1)));
}

// Marks `arm` on the way through when `is_int` (an i32) is false.
void mark_unless(PropertyLoweringHelper& prop, Builder& b, Value* is_int, uint32_t arm, const std::string& name) {
    BasicBlock* at = b.current_block();
    BasicBlock* mark = b.append_block(name + "_mark");
    BasicBlock* next = b.append_block(name + "_next");
    b.position_at_end(at);
    b.build_br_if(is_int, next, mark);
    b.position_at_end(mark);
    prop.arm_begin(b, arm);
    b.build_br(next);
    b.position_at_end(next);
}

// On the inline arm: kArithArmNumbers, and per operand (Number bits, in
// operand order) its double arm when it was no int32.
void mark_operand_kinds(PropertyLoweringHelper& prop, Builder& b, const std::string& prefix,
                        std::initializer_list<Value*> ops) {
    if (!prop.evidence_marked()) return;
    prop.arm_begin(b, kArithArmNumbers);
    uint32_t arm = kArithArmDouble0;
    for (Value* v : ops) {
        mark_unless(prop, b, is_int32_number(b, v), arm, prefix + "_k" + std::to_string(arm));
        ++arm;
    }
}

// kArithArmResultDouble when the f64 result `f` is no int32.
void mark_result_kind(PropertyLoweringHelper& prop, Builder& b, const std::string& prefix, Value* f) {
    if (!prop.evidence_marked()) return;
    mark_unless(prop, b, is_int32_number(b, box_f64_bits(b, f)), kArithArmResultDouble, prefix + "_r");
}

Value* both_numbers(Builder& b, Value* op0, Value* op1) {
    Value* max = iconst64(b, kBronzeNumberMaxBits);
    return b.build_and(b.build_ule(op0, max), b.build_ule(op1, max));
}

// The shape every form below shares: `fast` when `test`, else the helper's
// call as the slow arm; both join with an i64 (or `result_type`) result.
struct Arms {
    BasicBlock* fast;
    BasicBlock* merge;
    Value* result;
    std::string prefix;
};
Arms open_arms(PropertyLoweringHelper& prop, Builder& b, const char* tag, Value* test, const char* helper,
               std::initializer_list<Value*> args, Type result_type = Type::i64(), bool mask_bool = false) {
    BasicBlock* cur = b.current_block();
    Arms a;
    a.prefix = std::string(tag) + "_" + std::to_string(cur->parent()->next_block_id());
    a.fast = b.append_block(a.prefix + "_fast");
    BasicBlock* slow = b.append_block(a.prefix + "_slow");
    a.merge = b.append_block(a.prefix + "_merge");
    a.result = b.add_block_param(a.merge, result_type);
    b.position_at_end(cur);
    b.build_br_if(test, a.fast, slow);
    b.position_at_end(slow);
    prop.slow_arm(b);
    Value* called = b.build_call(helper, result_type, args);
    if (mask_bool) called = b.build_and(called, b.build_iconst_i32(1));
    b.build_br(a.merge, {called});
    b.position_at_end(a.fast);
    return a;
}

Value* close_arms(Builder& b, const Arms& a, Value* fast_result) {
    b.build_br(a.merge, {fast_result});
    b.position_at_end(a.merge);
    return a.result;
}

}  // namespace

// Whether the inline ToInt32 below applies to the Value (or f64) bits `bits`:
// a Number of magnitude below 2^63, whose truncation fptosi computes exactly
// and whose low 32 bits are then ToInt32. NaN, the infinities and every
// non-Number (a NaN-boxed tag, above 0x7FF0... once the sign is masked off)
// fail it.
Value* int32_convertible(Builder& b, Value* bits) {
    Value* abs_bits = b.build_and(bits, iconst64(b, 0x7FFFFFFFFFFFFFFFULL));
    return b.build_ult(abs_bits, iconst64(b, 0x43E0000000000000ULL));
}

// ToInt32 of the double `f`, where int32_convertible holds.
Value* inline_to_int32(Builder& b, Value* f) {
    return b.build_trunc_i32(b.build_fptosi_i64(f));
}

// `+ - * /` (`bronze_dynamic_*`): two Numbers compute as f64 and box the
// result, NaN canonicalized. For `+` in non-cold code, two Strings with an
// empty side return the other side inline (zero call, zero allocation), and
// two non-empty Strings call `bronze_string_concat` directly.
Value* lower_dynamic_arith(PropertyLoweringHelper& prop, Builder& b, BronzeOp op, Value* op0, Value* op1,
                           const char* helper, Value* helper1) {
    if (op == BronzeOp::Add && !prop.cold_code()) {
        BasicBlock* cur = b.current_block();
        const std::string prefix = "num_" + std::to_string(cur->parent()->next_block_id());
        BasicBlock* fast = b.append_block(prefix + "_fast");
        BasicBlock* slow = b.append_block(prefix + "_slow");
        BasicBlock* str_both = b.append_block(prefix + "_str");
        BasicBlock* str_chk1 = b.append_block(prefix + "_str1");
        BasicBlock* str_cat = b.append_block(prefix + "_cat");
        BasicBlock* generic_slow = b.append_block(prefix + "_gen");
        BasicBlock* merge = b.append_block(prefix + "_merge");
        Value* result = b.add_block_param(merge, Type::i64());
        slow->set_cold();
        str_both->set_cold();
        str_chk1->set_cold();
        str_cat->set_cold();
        generic_slow->set_cold();

        b.position_at_end(cur);
        b.build_br_if(both_numbers(b, op0, op1), fast, slow);

        b.position_at_end(slow);
        prop.slow_arm(b);
        constexpr uint64_t kStringTagBits = uint64_t{BRONZE_ABI_TAG_STRING} << 48;
        constexpr int64_t kPayloadLimit = int64_t{1} << 48;
        Value* s0 = b.build_xor(op0, iconst64(b, kStringTagBits));
        Value* s1 = b.build_xor(op1, iconst64(b, kStringTagBits));
        Value* both_str = b.build_and(b.build_ult(s0, iconst64(b, kPayloadLimit)),
                                      b.build_ult(s1, iconst64(b, kPayloadLimit)));
        b.build_br_if(both_str, str_both, generic_slow);

        b.position_at_end(str_both);
        Value* len0 = b.build_load(Type::i32(), s0, BRONZE_ABI_STRING_LENGTH_OFFSET);
        b.build_br_if(b.build_eq(len0, b.build_iconst_i32(0)), merge, {op1}, str_chk1, {});

        b.position_at_end(str_chk1);
        Value* len1 = b.build_load(Type::i32(), s1, BRONZE_ABI_STRING_LENGTH_OFFSET);
        b.build_br_if(b.build_eq(len1, b.build_iconst_i32(0)), merge, {op0}, str_cat, {});

        b.position_at_end(str_cat);
        b.build_br(merge, {b.build_call("bronze_string_concat", Type::i64(), {op0, op1})});

        b.position_at_end(generic_slow);
        b.build_br(merge, {b.build_call(helper, Type::i64(), {op0, op1})});

        b.position_at_end(fast);
        mark_operand_kinds(prop, b, prefix, {op0, op1});
        Value* f0 = b.build_bitcast_f64_i64(op0);
        Value* f1 = b.build_bitcast_f64_i64(op1);
        Value* f = b.build_add(f0, f1);
        mark_result_kind(prop, b, prefix, f);
        b.build_br(merge, {box_f64_bits(b, f)});
        b.position_at_end(merge);
        return result;
    }
    const Arms a = open_arms(prop, b, "num", both_numbers(b, op0, op1), helper, {op0, helper1 ? helper1 : op1});
    mark_operand_kinds(prop, b, a.prefix, {op0, op1});
    Value* f0 = b.build_bitcast_f64_i64(op0);
    Value* f1 = b.build_bitcast_f64_i64(op1);
    Value* f = op == BronzeOp::Add ? b.build_add(f0, f1)
             : op == BronzeOp::Sub ? b.build_sub(f0, f1)
             : op == BronzeOp::Mul ? b.build_mul(f0, f1)
                                   : b.build_sdiv(f0, f1);
    mark_result_kind(prop, b, a.prefix, f);
    return close_arms(b, a, box_f64_bits(b, f));
}

// `%`: two Numbers take either the inline int32 remainder (non-negative
// dividend, positive divisor: no -0, no NaN to make) or `bronze_f64_mod`
// (which Brass's float_rem_inline lowers inline for exact integer ranges such
// as uint32 dividends). Only non-Numbers take `bronze_dynamic_mod`.
Value* lower_dynamic_mod(PropertyLoweringHelper& prop, Builder& b, Value* op0, Value* op1) {
    BasicBlock* cur = b.current_block();
    const std::string prefix = "mod_" + std::to_string(cur->parent()->next_block_id());
    BasicBlock* nums = b.append_block(prefix + "_nums");
    BasicBlock* ints = b.append_block(prefix + "_ints");
    BasicBlock* fast = b.append_block(prefix + "_fast");
    BasicBlock* f64_arm = b.append_block(prefix + "_f64");
    BasicBlock* slow = b.append_block(prefix + "_slow");
    BasicBlock* merge = b.append_block(prefix + "_merge");
    Value* result = b.add_block_param(merge, Type::i64());
    slow->set_cold();

    int32_t const_div = 0;
    const bool has_const_pos_div = constant_exact_int32_bits(op1, const_div) && const_div > 0;

    b.position_at_end(cur);
    Value* nums_ok = has_const_pos_div ? b.build_ule(op0, iconst64(b, kBronzeNumberMaxBits))
                                       : both_numbers(b, op0, op1);
    b.build_br_if(nums_ok, nums, slow);

    b.position_at_end(nums);
    Value* conv_ok = has_const_pos_div ? int32_convertible(b, op0)
                                       : b.build_and(int32_convertible(b, op0), int32_convertible(b, op1));
    b.build_br_if(conv_ok, ints, f64_arm);

    b.position_at_end(ints);
    Value* f0 = b.build_bitcast_f64_i64(op0);
    Value* i0 = inline_to_int32(b, f0);
    Value* i1 = nullptr;
    Value* nonneg0 = b.build_ult(op0, iconst64(b, 0x8000000000000000ULL));
    Value* exact0 = b.build_eq(b.build_sitofp_f64_i64(b.build_sext_i64(i0)), f0);
    if (has_const_pos_div) {
        b.build_br_if(b.build_and(exact0, nonneg0), fast, f64_arm);
    } else {
        Value* f1 = b.build_bitcast_f64_i64(op1);
        i1 = inline_to_int32(b, f1);
        // Exact int32 values (the round trip), the dividend >= 0 and the divisor
        // > 0: the sign bit of the bits rules out -0 as well as the negatives.
        // Tested unsigned, as every compare of Value bits is: an operand the
        // optimizer folded to a constant non-Number (an inlined call's missing
        // argument, undefined) reaches this arm's code, though never its run.
        Value* exact = b.build_and(exact0, b.build_eq(b.build_sitofp_f64_i64(b.build_sext_i64(i1)), f1));
        Value* signs = b.build_and(nonneg0, b.build_sgt(i1, b.build_iconst_i32(0)));
        b.build_br_if(b.build_and(exact, signs), fast, f64_arm);
    }

    b.position_at_end(fast);
    if (prop.evidence_marked()) prop.arm_begin(b, kArithArmNumbers);
    // Both operands are proven non-negative int32 (and divisor > 0), so
    // unsigned remainder matches signed remainder and lets Brass emit
    // sign-fixup-free magic multiplication or a single bitmask for powers of 2.
    Value* r = b.build_umod(i0, has_const_pos_div ? b.build_iconst_i32(const_div) : i1);
    b.build_br(merge, {b.build_bitcast_i64_f64(b.build_sitofp_f64_i64(b.build_sext_i64(r)))});

    b.position_at_end(f64_arm);
    if (prop.evidence_marked()) {
        prop.arm_begin(b, kArithArmNumbers);
        prop.arm_begin(b, kArithArmDouble0);
    }
    Value* rem = b.build_call("bronze_f64_mod", Type::f64(),
                              {b.build_bitcast_f64_i64(op0), b.build_bitcast_f64_i64(op1)});
    b.build_br(merge, {box_f64_bits(b, rem)});

    b.position_at_end(slow);
    prop.slow_arm(b);
    b.build_br(merge, {b.build_call("bronze_dynamic_mod", Type::i64(), {op0, op1})});
    b.position_at_end(merge);
    return result;
}

// `**`: two Numbers go straight to the algorithm, past the conversions.
Value* lower_dynamic_pow(Builder& b, Value* op0, Value* op1) {
    BasicBlock* cur = b.current_block();
    const std::string prefix = "pow_" + std::to_string(cur->parent()->next_block_id());
    BasicBlock* nums = b.append_block(prefix + "_nums");
    BasicBlock* slow = b.append_block(prefix + "_slow");
    BasicBlock* merge = b.append_block(prefix + "_merge");
    Value* result = b.add_block_param(merge, Type::i64());
    slow->set_cold();
    b.position_at_end(cur);
    b.build_br_if(both_numbers(b, op0, op1), nums, slow);
    b.position_at_end(nums);
    Value* power = b.build_call("bronze_pow", Type::f64(), {b.build_bitcast_f64_i64(op0), b.build_bitcast_f64_i64(op1)});
    b.build_br(merge, {box_f64_bits(b, power)});
    b.position_at_end(slow);
    b.build_br(merge, {b.build_call("bronze_dynamic_pow", Type::i64(), {op0, op1})});
    b.position_at_end(merge);
    return result;
}

// `& | ^ << >> >>>`: two Numbers whose ToInt32 is inline compute on i32 and
// box the Number result; anything else (a BigInt, a string, a huge or
// non-finite Number) takes the helper. `>>>`'s uint32 result is the one that
// can be no int32.
Value* lower_dynamic_bitwise(PropertyLoweringHelper& prop, Builder& b, BronzeOp op, Value* op0, Value* op1,
                             const char* helper) {
    int32_t k0 = 0;
    int32_t k1 = 0;
    const bool c0 = !prop.evidence_marked() && constant_exact_int32_bits(op0, k0);
    const bool c1 = !prop.evidence_marked() && constant_exact_int32_bits(op1, k1);
    Value* guard = (c0 && c1) ? b.build_iconst_i32(1)
                 : c0         ? int32_convertible(b, op1)
                 : c1         ? int32_convertible(b, op0)
                              : b.build_and(int32_convertible(b, op0), int32_convertible(b, op1));
    const Arms a = open_arms(prop, b, "bit", guard, helper, {op0, op1});
    mark_operand_kinds(prop, b, a.prefix, {op0, op1});
    Value* l = c0 ? b.build_iconst_i32(k0) : inline_to_int32(b, b.build_bitcast_f64_i64(op0));
    Value* r = c1 ? b.build_iconst_i32(k1) : inline_to_int32(b, b.build_bitcast_f64_i64(op1));
    Value* v = nullptr;
    switch (op) {
        case BronzeOp::BitAnd: v = b.build_and(l, r); break;
        case BronzeOp::BitOr: v = b.build_or(l, r); break;
        case BronzeOp::BitXor: v = b.build_xor(l, r); break;
        case BronzeOp::Shl: v = b.build_shl(l, b.build_and(r, b.build_iconst_i32(31))); break;
        case BronzeOp::Shr: v = b.build_ashr(l, b.build_and(r, b.build_iconst_i32(31))); break;
        default: v = b.build_lshr(l, b.build_and(r, b.build_iconst_i32(31))); break;
    }
    Value* f = op == BronzeOp::UShr ? b.build_sitofp_f64_i64(b.build_zext_i64(v)) : b.build_sitofp_f64_i32(v);
    if (op == BronzeOp::UShr) mark_result_kind(prop, b, a.prefix, f);
    return close_arms(b, a, b.build_bitcast_i64_f64(f));
}

// `~x`: a Number whose ToInt32 is inline is `ToInt32(x) ^ -1`; a BigInt and
// everything else is bronze_dynamic_bitnot.
Value* lower_dynamic_bitnot(PropertyLoweringHelper& prop, Builder& b, Value* op0) {
    const Arms a = open_arms(prop, b, "bnot", int32_convertible(b, op0), "bronze_dynamic_bitnot", {op0});
    mark_operand_kinds(prop, b, a.prefix, {op0});
    Value* v = b.build_xor(inline_to_int32(b, b.build_bitcast_f64_i64(op0)), b.build_iconst_i32(-1));
    return close_arms(b, a, b.build_bitcast_i64_f64(b.build_sitofp_f64_i32(v)));
}

// Unary `-`: a Number's sign flipped (-0 for 0); a BigInt and everything else
// is bronze_dynamic_neg.
Value* lower_dynamic_neg(PropertyLoweringHelper& prop, Builder& b, Value* op0) {
    const Arms a = open_arms(prop, b, "neg", b.build_ule(op0, iconst64(b, kBronzeNumberMaxBits)),
                             "bronze_dynamic_neg", {op0});
    mark_operand_kinds(prop, b, a.prefix, {op0});
    Value* f = b.build_neg(b.build_bitcast_f64_i64(op0));
    mark_result_kind(prop, b, a.prefix, f);
    return close_arms(b, a, box_f64_bits(b, f));
}

// Outlined non-Number slow path for `< <= > >=`: handles BigInt pairs and
// flat non-empty Latin-1 string pairs in JIT code, falling back to `helper`.
void build_rel_cmp_stub(Function* fn, BronzeOp op, const char* helper, const std::string& bigint_cmp_sym) {
    Builder b(*fn->parent());
    b.set_function(fn);
    auto cmp_signed = [&](Value* l, Value* r) {
        return op == BronzeOp::RelLt ? b.build_slt(l, r)
             : op == BronzeOp::RelLe ? b.build_sle(l, r)
             : op == BronzeOp::RelGt ? b.build_sgt(l, r)
                                     : b.build_sge(l, r);
    };
    auto cmp_u32 = [&](Value* l, Value* r) {
        return op == BronzeOp::RelLt ? b.build_ult(l, r)
             : op == BronzeOp::RelLe ? b.build_ule(l, r)
             : op == BronzeOp::RelGt ? b.build_ugt(l, r)
                                     : b.build_uge(l, r);
    };

    BasicBlock* entry = b.append_block("entry");
    Value* op0 = b.add_block_param(entry, Type::i64());
    Value* op1 = b.add_block_param(entry, Type::i64());
    BasicBlock* big = b.append_block("big");
    BasicBlock* big_zero = b.append_block("big0");
    BasicBlock* big_call = b.append_block("bigcall");
    BasicBlock* str_test = b.append_block("strtest");
    BasicBlock* str_chk = b.append_block("strchk");
    BasicBlock* str_cmp = b.append_block("strcmp");
    BasicBlock* str_diff = b.append_block("strdiff");
    BasicBlock* str_eq1 = b.append_block("streq1");
    BasicBlock* str_len_ret = b.append_block("strlenret");
    BasicBlock* slow = b.append_block("slow");
    slow->set_cold();

    b.position_at_end(entry);
    constexpr uint64_t kBigIntTagBits = uint64_t{BRONZE_ABI_TAG_BIGINT} << 48;
    constexpr int64_t kPayloadLimit = int64_t{1} << 48;
    Value* ap = b.build_xor(op0, iconst64(b, kBigIntTagBits));
    Value* bp = b.build_xor(op1, iconst64(b, kBigIntTagBits));
    Value* both_big = b.build_ult(b.build_or(ap, bp), iconst64(b, static_cast<uint64_t>(kPayloadLimit)));
    b.build_br_if(both_big, big, str_test);

    b.position_at_end(big);
    Value* zero32_big = b.build_iconst_i32(0);
    Value* nb = b.build_load(Type::i32(), bp, BRONZE_ABI_BIGINT_LIMB_COUNT_OFFSET);
    b.build_br_if(b.build_eq(nb, zero32_big), big_zero, big_call);

    b.position_at_end(big_zero);
    Value* na = b.build_load(Type::i32(), ap, BRONZE_ABI_BIGINT_LIMB_COUNT_OFFSET);
    Value* aneg = b.build_load(Type::i32(), ap, BRONZE_ABI_BIGINT_NEGATIVE_OFFSET);
    Value* nz_cmp = b.build_select(b.build_ne(aneg, zero32_big), b.build_iconst_i32(-1), b.build_iconst_i32(1));
    Value* cmp0 = b.build_select(b.build_eq(na, zero32_big), zero32_big, nz_cmp);
    b.build_ret(cmp_signed(cmp0, zero32_big));

    b.position_at_end(big_call);
    Value* cmp = b.build_call(bigint_cmp_sym, Type::i32(), {ap, bp});
    b.build_ret(cmp_signed(cmp, zero32_big));

    b.position_at_end(str_test);
    constexpr uint64_t kStrTagBits = uint64_t{BRONZE_ABI_TAG_STRING} << BRONZE_ABI_VALUE_TAG_SHIFT;
    Value* sa = b.build_xor(op0, iconst64(b, kStrTagBits));
    Value* sb = b.build_xor(op1, iconst64(b, kStrTagBits));
    Value* both_str = b.build_ult(b.build_or(sa, sb), iconst64(b, static_cast<uint64_t>(kPayloadLimit)));
    b.build_br_if(both_str, str_chk, slow);

    b.position_at_end(str_chk);
    Value* h0 = b.build_load(Type::i32(), sa, 0);
    Value* h1 = b.build_load(Type::i32(), sb, 0);
    Value* view_mask = b.build_iconst_i32(static_cast<int32_t>(BRONZE_ABI_STRING_VIEW_BIT << 16));
    Value* zero32 = b.build_iconst_i32(0);
    Value* no_view = b.build_eq(b.build_and(b.build_or(h0, h1), view_mask), zero32);
    Value* f0 = b.build_load(Type::i32(), sa, BRONZE_ABI_STRING_FLAGS_OFFSET);
    Value* f1 = b.build_load(Type::i32(), sb, BRONZE_ABI_STRING_FLAGS_OFFSET);
    Value* latin1 = b.build_eq(b.build_and(b.build_or(f0, f1), b.build_iconst_i32(BRONZE_ABI_STRING_UTF16_BIT)),
                               zero32);
    Value* la = b.build_load(Type::i32(), sa, BRONZE_ABI_STRING_LENGTH_OFFSET);
    Value* lb = b.build_load(Type::i32(), sb, BRONZE_ABI_STRING_LENGTH_OFFSET);
    Value* non_empty = b.build_and(b.build_ne(la, zero32), b.build_ne(lb, zero32));
    b.build_br_if(b.build_and(b.build_and(no_view, latin1), non_empty), str_cmp, slow);

    b.position_at_end(str_cmp);
    Value* c0 = b.build_zext_i64(b.build_load(Type::i8(), sa, BRONZE_ABI_STRING_DATA_OFFSET));
    Value* c1 = b.build_zext_i64(b.build_load(Type::i8(), sb, BRONZE_ABI_STRING_DATA_OFFSET));
    b.build_br_if(b.build_ne(c0, c1), str_diff, str_eq1);

    b.position_at_end(str_diff);
    b.build_ret(cmp_u32(c0, c1));

    b.position_at_end(str_eq1);
    Value* one32 = b.build_iconst_i32(1);
    Value* one_len1 = b.build_or(b.build_eq(la, one32), b.build_eq(lb, one32));
    b.build_br_if(one_len1, str_len_ret, slow);

    b.position_at_end(str_len_ret);
    b.build_ret(cmp_u32(la, lb));

    b.position_at_end(slow);
    Value* slow_res = b.build_and(b.build_call(helper, Type::i32(), {op0, op1}), b.build_iconst_i32(1));
    b.build_ret(slow_res);
    fn->rebuild_cfg_predecessors();
}

// Outlined non-Number slow path for `==`: handles bit-identity, nullish pairs,
// distinct Objects/Booleans, and non-equal Strings in JIT code before calling
// `bronze_loose_eq`.
void build_loose_eq_stub(Function* fn) {
    Builder b(*fn->parent());
    b.set_function(fn);
    BasicBlock* entry = b.append_block("entry");
    Value* op0 = b.add_block_param(entry, Type::i64());
    Value* op1 = b.add_block_param(entry, Type::i64());
    BasicBlock* ret_true = b.append_block("ret_true");
    BasicBlock* ret_false = b.append_block("ret_false");
    BasicBlock* diff = b.append_block("diff");
    BasicBlock* ret_null = b.append_block("ret_null");
    BasicBlock* non_null = b.append_block("nonnull");
    BasicBlock* not_objs = b.append_block("notobjs");
    BasicBlock* not_bools = b.append_block("notbools");
    BasicBlock* strings = b.append_block("strings");
    BasicBlock* slow = b.append_block("slow");
    slow->set_cold();

    b.position_at_end(entry);
    b.build_br_if(b.build_eq(op0, op1), ret_true, diff);

    b.position_at_end(ret_true);
    b.build_ret(b.build_iconst_i32(1));

    b.position_at_end(ret_false);
    b.build_ret(b.build_iconst_i32(0));

    b.position_at_end(diff);
    Value* k_null = iconst64(b, kNullTag);
    Value* k_undef = iconst64(b, kUndefinedTag);
    Value* is_null0 = b.build_or(b.build_eq(op0, k_null), b.build_eq(op0, k_undef));
    Value* is_null1 = b.build_or(b.build_eq(op1, k_null), b.build_eq(op1, k_undef));
    b.build_br_if(b.build_or(is_null0, is_null1), ret_null, non_null);

    b.position_at_end(ret_null);
    b.build_ret(b.build_and(is_null0, is_null1));

    b.position_at_end(non_null);
    Value* max = iconst64(b, kBronzeNumberMaxBits);
    Value* text_bits = iconst64(b, uint64_t{BRONZE_ABI_TAG_STRING} << BRONZE_ABI_VALUE_TAG_SHIFT);
    Value* obj0 = b.build_and(b.build_ugt(op0, max), b.build_ult(op0, text_bits));
    Value* obj1 = b.build_and(b.build_ugt(op1, max), b.build_ult(op1, text_bits));
    b.build_br_if(b.build_and(obj0, obj1), ret_false, not_objs);

    b.position_at_end(not_objs);
    Value* bool_mask = iconst64(b, ~uint64_t{1});
    Value* k_false = iconst64(b, kBoolTag);
    Value* both_bool = b.build_and(b.build_eq(b.build_and(op0, bool_mask), k_false),
                                   b.build_eq(b.build_and(op1, bool_mask), k_false));
    b.build_br_if(both_bool, ret_false, not_bools);

    b.position_at_end(not_bools);
    Value* shift = b.build_iconst_i64(BRONZE_ABI_VALUE_TAG_SHIFT);
    Value* tag0 = b.build_lshr(op0, shift);
    Value* tag1 = b.build_lshr(op1, shift);
    Value* k_str_tag = b.build_iconst_i64(BRONZE_ABI_TAG_STRING);
    Value* both_str = b.build_and(b.build_eq(tag0, k_str_tag), b.build_eq(tag1, k_str_tag));
    b.build_br_if(both_str, strings, slow);

    b.position_at_end(strings);
    Value* mask = iconst64(b, BRONZE_ABI_VALUE_PAYLOAD_MASK);
    Value* s0 = b.build_and(op0, mask);
    Value* s1 = b.build_and(op1, mask);
    Value* differ = build_strings_differ(b, s0, s1);
    b.build_br_if(differ, ret_false, slow);

    b.position_at_end(slow);
    Value* called = b.build_and(b.build_call("bronze_loose_eq", Type::i32(), {op0, op1}), b.build_iconst_i32(1));
    b.build_ret(called);
    fn->rebuild_cfg_predecessors();
}

// `< <= > >=`: two Numbers compare inline as doubles (the ordered compare,
// false at NaN, as IsLessThan answers); everything else calls the per-module
// MIR stub (BigInt & flat Latin-1 string fast paths + runtime helper fallback).
Value* lower_dynamic_relational(PropertyLoweringHelper& prop, Builder& b, BronzeOp op, Value* op0, Value* op1,
                                const char* helper) {
    auto cmp_f64 = [&](Value* l, Value* r) {
        return op == BronzeOp::RelLt ? b.build_slt(l, r)
             : op == BronzeOp::RelLe ? b.build_sle(l, r)
             : op == BronzeOp::RelGt ? b.build_sgt(l, r)
                                     : b.build_sge(l, r);
    };
    if (prop.arms_marked()) {
        const Arms a = open_arms(prop, b, "rel", both_numbers(b, op0, op1), helper, {op0, op1}, Type::i32(), true);
        mark_operand_kinds(prop, b, a.prefix, {op0, op1});
        Value* l = b.build_bitcast_f64_i64(op0);
        Value* r = b.build_bitcast_f64_i64(op1);
        return close_arms(b, a, cmp_f64(l, r));
    }
    const char* stub_base = op == BronzeOp::RelLt ? kRelLtStub
                          : op == BronzeOp::RelLe ? kRelLeStub
                          : op == BronzeOp::RelGt ? kRelGtStub
                                                  : kRelGeStub;
    BasicBlock* cur = b.current_block();
    const std::string prefix = "rel_" + std::to_string(cur->parent()->next_block_id());
    BasicBlock* num = b.append_block(prefix + "_num");
    BasicBlock* slow = b.append_block(prefix + "_slow");
    slow->set_cold();
    BasicBlock* merge = b.append_block(prefix + "_merge");
    Value* result = b.add_block_param(merge, Type::i32());

    b.position_at_end(cur);
    b.build_br_if(both_numbers(b, op0, op1), num, slow);

    b.position_at_end(num);
    Value* l = b.build_bitcast_f64_i64(op0);
    Value* r = b.build_bitcast_f64_i64(op1);
    b.build_br(merge, {cmp_f64(l, r)});

    b.position_at_end(slow);
    Value* slow_res = b.build_call(prop.stub_sym(stub_base), Type::i32(), {op0, op1});
    b.build_br(merge, {slow_res});

    b.position_at_end(merge);
    return result;
}

// `==`: two Numbers are equal as doubles (+0 == -0, NaN unequal); in normal
// builds, non-Number bit identity, nullish checks, and distinct Object pairs
// are also resolved inline before falling back to bronze_loose_eq.
Value* lower_dynamic_loose_eq(PropertyLoweringHelper& prop, Builder& b, Value* op0, Value* op1) {
    if (prop.arms_marked()) {
        BasicBlock* cur = b.current_block();
        const std::string prefix = "leqh_" + std::to_string(cur->parent()->next_block_id());
        BasicBlock* num = b.append_block(prefix + "_num");
        BasicBlock* non_num = b.append_block(prefix + "_nonnum");
        BasicBlock* bools = b.append_block(prefix + "_bools");
        BasicBlock* not_bools = b.append_block(prefix + "_notbools");
        BasicBlock* strs = b.append_block(prefix + "_strs");
        BasicBlock* not_strs = b.append_block(prefix + "_notstrs");
        BasicBlock* objs = b.append_block(prefix + "_objs");
        BasicBlock* slow = b.append_block(prefix + "_slow");
        slow->set_cold();
        BasicBlock* merge = b.append_block(prefix + "_merge");
        Value* result = b.add_block_param(merge, Type::i32());

        b.position_at_end(cur);
        b.build_br_if(both_numbers(b, op0, op1), num, non_num);

        b.position_at_end(num);
        prop.arm_begin(b, kArithArmNumbers);
        mark_operand_kinds(prop, b, prefix, {op0, op1});
        b.build_br(merge, {b.build_eq(b.build_bitcast_f64_i64(op0), b.build_bitcast_f64_i64(op1))});

        b.position_at_end(non_num);
        Value* bool_mask = iconst64(b, ~uint64_t{1});
        Value* k_false = iconst64(b, kBoolTag);
        Value* both_bool = b.build_and(b.build_eq(b.build_and(op0, bool_mask), k_false),
                                       b.build_eq(b.build_and(op1, bool_mask), k_false));
        b.build_br_if(both_bool, bools, not_bools);

        b.position_at_end(bools);
        prop.arm_begin(b, kLooseEqArmBools);
        b.build_br(merge, {b.build_eq(op0, op1)});

        b.position_at_end(not_bools);
        Value* shift = b.build_iconst_i64(BRONZE_ABI_VALUE_TAG_SHIFT);
        Value* tag0 = b.build_lshr(op0, shift);
        Value* tag1 = b.build_lshr(op1, shift);
        Value* k_str_tag = b.build_iconst_i64(BRONZE_ABI_TAG_STRING);
        Value* both_str = b.build_and(b.build_eq(tag0, k_str_tag), b.build_eq(tag1, k_str_tag));
        b.build_br_if(both_str, strs, not_strs);

        b.position_at_end(strs);
        prop.arm_begin(b, kLooseEqArmStrings);
        b.build_br(merge, {lower_dynamic_strict_eq(b, op0, op1)});

        b.position_at_end(not_strs);
        Value* max = iconst64(b, kBronzeNumberMaxBits);
        Value* text_bits = iconst64(b, uint64_t{BRONZE_ABI_TAG_STRING} << BRONZE_ABI_VALUE_TAG_SHIFT);
        Value* obj0 = b.build_and(b.build_ugt(op0, max), b.build_ult(op0, text_bits));
        Value* obj1 = b.build_and(b.build_ugt(op1, max), b.build_ult(op1, text_bits));
        b.build_br_if(b.build_and(obj0, obj1), objs, slow);

        b.position_at_end(objs);
        prop.arm_begin(b, kLooseEqArmObjects);
        b.build_br(merge, {b.build_eq(op0, op1)});

        b.position_at_end(slow);
        prop.slow_arm(b);
        Value* called = b.build_and(b.build_call("bronze_loose_eq", Type::i32(), {op0, op1}), b.build_iconst_i32(1));
        b.build_br(merge, {called});

        b.position_at_end(merge);
        return result;
    }
    BasicBlock* cur = b.current_block();
    const std::string prefix = "leq_" + std::to_string(cur->parent()->next_block_id());
    BasicBlock* num = b.append_block(prefix + "_num");
    BasicBlock* slow = b.append_block(prefix + "_slow");
    slow->set_cold();
    BasicBlock* merge = b.append_block(prefix + "_merge");
    Value* result = b.add_block_param(merge, Type::i32());

    b.position_at_end(cur);
    b.build_br_if(both_numbers(b, op0, op1), num, slow);

    b.position_at_end(num);
    b.build_br(merge, {b.build_eq(b.build_bitcast_f64_i64(op0), b.build_bitcast_f64_i64(op1))});

    b.position_at_end(slow);
    Value* called = b.build_call(prop.stub_sym(kLooseEqStub), Type::i32(), {op0, op1});
    b.build_br(merge, {called});

    b.position_at_end(merge);
    return result;
}

// `++` / `--` (numeric.step, `delta` +1 or -1): a Number plus the delta; a
// BigInt and anything else is bronze_numeric_step.
Value* lower_numeric_step(PropertyLoweringHelper& prop, Builder& b, Value* op0, int delta) {
    const Arms a = open_arms(prop, b, "numstep", b.build_ule(op0, iconst64(b, kBronzeNumberMaxBits)),
                             "bronze_numeric_step", {op0, b.build_iconst_i32(delta >= 0 ? 1 : 0)});
    mark_operand_kinds(prop, b, a.prefix, {op0});
    Value* sum = b.build_fadd(b.build_bitcast_f64_i64(op0), b.build_fconst_f64(delta >= 0 ? 1.0 : -1.0));
    mark_result_kind(prop, b, a.prefix, sum);
    return close_arms(b, a, box_f64_bits(b, sum));
}

// ToNumeric: a Number is itself; anything else is bronze_to_numeric.
Value* lower_dynamic_to_numeric(PropertyLoweringHelper& prop, Builder& b, Value* op0) {
    const Arms a = open_arms(prop, b, "tonum", b.build_ule(op0, iconst64(b, kBronzeNumberMaxBits)),
                             "bronze_to_numeric", {op0});
    mark_operand_kinds(prop, b, a.prefix, {op0});
    return close_arms(b, a, op0);
}

// to.property_key: a key that is no object is itself.
Value* lower_reference_key(PropertyLoweringHelper& prop, Builder& b, Value* base, Value* key) {
    Value* primitive = b.build_uge(object_address(b, key), iconst64(b, int64_t{1} << 48));
    return close_arms(b, open_arms(prop, b, "refkey", primitive, "bronze_reference_key", {base, key}), key);
}

}  // namespace il2mir
