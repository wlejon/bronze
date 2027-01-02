#include "il_lowering_calls.h"
#include "il_lowering.h"
#include "il_abi.h"
#include "il_call_entry.h"
#include "il_prop_stubs.h"
#include <brass/mir/module.hpp>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>
#include <vector>

namespace il2mir {

bool is_call_il_op(BronzeOp op) {
    switch (op) {
        case BronzeOp::Construct:
        case BronzeOp::ConstructSpread:
        case BronzeOp::MethodCall:
        case BronzeOp::MethodCallSpread:
        case BronzeOp::ApplyArgs:
        case BronzeOp::SuperBase:
        case BronzeOp::SuperCall:
        case BronzeOp::SuperCallSpread:
        case BronzeOp::SuperGet:
        case BronzeOp::SuperSet:
        case BronzeOp::CallDynamic:
        case BronzeOp::DynamicCallSpread:
        case BronzeOp::FuncRef:
        case BronzeOp::CreateFunc:
            return true;
        default:
            return false;
    }
}

// One alloca.tagged of the widest call's arguments, so they stay rooted, and
// are updated, while the callee or the helper can collect: every call, method
// call and `new` stages its arguments (il_call_entry.cpp), and so does a
// super call past the fixed-arity helpers. Nested calls cannot overlap: an
// argument is a value already computed by the time its call stores it, and
// the stores happen right before the call.
uint32_t argv_block_words(const IlLowering* lowering, const BronzeFunction& fn_ast) {
    uint32_t widest = 0;
    const bool cold_fn = lowering->is_cold_function(fn_ast);
    for (const auto& blk : fn_ast.blocks) {
        for (const auto& inst : blk.instructions) {
            const bool stages = inst.op == BronzeOp::MethodCall || inst.op == BronzeOp::Construct ||
                                inst.op == BronzeOp::CallDynamic || inst.op == BronzeOp::SuperCall;
            if (stages && inst.param_count > widest) widest = inst.param_count;
            // apply.args stages its values, and on its helper path the
            // method call's two arguments.
            if (inst.op == BronzeOp::ApplyArgs) widest = std::max<uint32_t>(widest, std::max(inst.param_count, 2u));
            if (inst.op == BronzeOp::ConcatN) {
                widest = std::max<uint32_t>(widest, static_cast<uint32_t>(inst.operands.size()));
            }
            // object.literal's slow path stages its values and their keys.
            if (inst.op == BronzeOp::ObjectLiteral) {
                widest = std::max<uint32_t>(widest, static_cast<uint32_t>(2 * inst.operands.size()));
            }
            // The first tiers' array literal (and cold functions'/blocks') is a call (il_lowering_literal.cpp).
            if (inst.op == BronzeOp::ArrayLiteral &&
                (lowering->jit_shares_operations() || lowering->aot_shared_eligible_for(fn_ast) || cold_fn ||
                 (blk.cold && lowering->options().in_process && !lowering->options().count_slow_sites)) &&
                inst.operands.size() <= kStagedArrayLiteralMax) {
                widest = std::max<uint32_t>(widest, static_cast<uint32_t>(inst.operands.size()));
            }
            // multi-arg array.push stages its pushed values on the slow path.
            if (inst.op == BronzeOp::ArrayPush && inst.operands.size() > 2) {
                widest = std::max<uint32_t>(widest, static_cast<uint32_t>(inst.operands.size() - 1));
            }
        }
    }
    return widest;
}

bool lower_call_instruction(
    IlLowering* lowering,
    const BronzeInstruction& inst_ast,
    Builder& b,
    Function* /*fn*/,
    std::unordered_map<uint32_t, Value*>& val_map,
    Value*& res_val
) {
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

    auto ensure_type = [&](Value* val, Type target_type) -> Value* {
        return lowering ? lowering->ensure_type(val, target_type, b) : val;
    };

    switch (inst_ast.op) {
        case BronzeOp::Construct: {
            Value* ctor = ensure_type(get_opd(0), Type::i64());
            std::vector<Value*> args;
            for (uint32_t i = 0; i < inst_ast.param_count; ++i) args.push_back(get_opd(1 + i));
            res_val = lower_construct_inline(lowering, b, ctor, args, inst_ast.slow_site);
            break;
        }

        case BronzeOp::ConstructSpread: {
            Value* callee = ensure_type(get_opd(0), Type::i64());
            Value* args = ensure_type(get_opd(1), Type::i64());
            res_val = b.build_call("bronze_construct_spread", Type::i64(), {callee, args});
            break;
        }

        // The site's method cache inline (il_call_entry.cpp), or, with no
        // site, the method read and called.
        case BronzeOp::MethodCall: {
            Value* recv = ensure_type(get_opd(0), Type::i64());
            std::vector<Value*> args;
            for (size_t a = 0; a < inst_ast.param_count; ++a) args.push_back(get_opd(1 + a));
            Value* key_id = lowering->get_key_id(b, inst_ast.index);
            if (lowering->prop_lowering().ic_site_ref(b, inst_ast.ic_index)) {
                res_val = lower_method_call_inline(lowering, b, recv, key_id, inst_ast.index, args, inst_ast.ic_index);
            } else {
                Value* method = b.build_call("bronze_prop_get", Type::i64(), {recv, key_id, b.build_iconst_i64(0)});
                res_val = lower_call_dynamic_inline(lowering, b, method, ensure_type(get_opd(0), Type::i64()), args);
            }
            break;
        }

        case BronzeOp::ApplyArgs: {
            Value* recv = ensure_type(get_opd(0), Type::tagged());
            Value* this_val = ensure_type(get_opd(1), Type::tagged());
            Value* count = get_opd(2);
            std::vector<Value*> args;
            for (size_t a = 0; a < inst_ast.param_count; ++a) args.push_back(get_opd(3 + a));
            res_val = lower_apply_args_inline(lowering, b, recv, this_val, count,
                                              lowering->get_key_id(b, inst_ast.index), args, inst_ast.ic_index);
            break;
        }

        case BronzeOp::MethodCallSpread: {
            Value* this_val = ensure_type(get_opd(0), Type::i64());
            Value* args = ensure_type(get_opd(1), Type::i64());
            Value* key_id = lowering ? lowering->get_key_id(b, inst_ast.index) : b.build_iconst_i32(inst_ast.index);
            Value* site = lowering ? lowering->prop_lowering().ic_site(b, inst_ast.ic_index) : nullptr;
            Value* entry = site ? site : b.build_iconst_i64(0);
            res_val = b.build_call("bronze_call_method_spread", Type::i64(), {this_val, key_id, args, entry});
            break;
        }

        case BronzeOp::SuperBase: {
            // The class constructor's own binding: always a function object.
            Value* active_fn = ensure_type(get_opd(0), Type::i64());
            Value* ptr = b.build_xor(active_fn, b.build_iconst_i64(static_cast<int64_t>(uint64_t{BRONZE_ABI_TAG_OBJECT} << 48)));
            res_val = b.build_load(Type::i64(), ptr, BRONZE_ABI_FN_PARENT_OFFSET);
            break;
        }

        case BronzeOp::SuperCall: {
            Value* base = ensure_type(get_opd(0), Type::i64());
            Value* this_val = ensure_type(get_opd(1), Type::i64());
            std::vector<Value*> args;
            for (size_t a = 0; a < inst_ast.param_count; ++a) args.push_back(get_opd(2 + a));
            res_val = lower_super_call_inline(lowering, b, base, this_val, args);
            break;
        }

        case BronzeOp::SuperCallSpread: {
            Value* base = ensure_type(get_opd(0), Type::i64());
            Value* this_val = ensure_type(get_opd(1), Type::i64());
            Value* args = ensure_type(get_opd(2), Type::i64());
            res_val = b.build_call("bronze_super_call_spread", Type::i64(), {base, this_val, args});
            break;
        }

        case BronzeOp::SuperGet: {
            Value* proto = ensure_type(get_opd(0), Type::i64());
            Value* this_val = ensure_type(get_opd(1), Type::i64());
            Value* kidx = lowering ? lowering->get_key_id(b, inst_ast.index) : b.build_iconst_i32(inst_ast.index);
            Value* cell = lowering ? lowering->prop_lowering().elem_cell(b) : nullptr;
            res_val = lowering
                          ? b.build_call(lowering->prop_lowering().stub_sym(kSuperGetStub), Type::i64(),
                                         {proto, kidx, this_val, cell ? cell : b.build_iconst_i64(0)})
                          : b.build_call("bronze_super_get", Type::i64(), {proto, kidx, this_val});
            break;
        }

        case BronzeOp::SuperSet: {
            Value* proto = ensure_type(get_opd(0), Type::i64());
            Value* this_val = ensure_type(get_opd(1), Type::i64());
            Value* val = ensure_type(get_opd(2), Type::i64());
            Value* kidx = lowering ? lowering->get_key_id(b, inst_ast.index) : b.build_iconst_i32(inst_ast.index);
            Value* strict = b.build_iconst_i32(inst_ast.imm_i64 != 0 ? 1 : 0);
            b.build_call("bronze_super_set", Type::void_type(), {proto, kidx, this_val, val, strict});
            break;
        }

        case BronzeOp::CallDynamic: {
            Value* callee_val = ensure_type(get_opd(0), Type::i64());
            Value* this_val = ensure_type(get_opd(1), Type::i64());
            std::vector<Value*> args;
            for (size_t a = 0; a < inst_ast.param_count; ++a) args.push_back(get_opd(2 + a));
            res_val = lower_call_dynamic_inline(lowering, b, callee_val, this_val, args);
            break;
        }

        case BronzeOp::DynamicCallSpread: {
            Value* callee = ensure_type(get_opd(0), Type::i64());
            Value* this_val = ensure_type(get_opd(1), Type::i64());
            Value* args = ensure_type(get_opd(2), Type::i64());
            res_val = b.build_call("bronze_dynamic_call_spread", Type::i64(), {callee, this_val, args});
            break;
        }

        case BronzeOp::FuncRef: {
            std::string callee = inst_ast.callee_name;
            if (!callee.empty() && std::isdigit(static_cast<unsigned char>(callee[0]))) {
                uint32_t f_idx = static_cast<uint32_t>(std::stoul(callee));
                if (lowering && lowering->current_ast() && f_idx < lowering->current_ast()->functions.size()) {
                    callee = lowering->current_ast()->functions[f_idx].name;
                }
            }
            callee = lowering ? lowering->resolve_callee(callee) : callee;
            Value* code_addr = b.build_func_addr("__wrapper_" + callee);
            uint32_t arity = 0;
            uint32_t length = 0;
            uint32_t name_key_val = 0xFFFFFFFFu;
            uint32_t fn_flags_val = 0x03;
            if (lowering) {
                auto it_meta = lowering->options().function_meta.find(callee);
                if (it_meta != lowering->options().function_meta.end()) {
                    fn_flags_val = it_meta->second.fn_flags;
                    name_key_val = it_meta->second.name_key;
                    length = it_meta->second.required_args;
                    arity = it_meta->second.adapt_arity;
                } else if (lowering->current_ast()) {
                    for (const auto& f : lowering->current_ast()->functions) {
                        if (f.name == callee) {
                            length = static_cast<uint32_t>(f.params.size());
                            arity = length;
                            break;
                        }
                    }
                }
            }
            const auto it_slot = (lowering && !lowering->options().companion)
                                     ? lowering->options().fn_slot_indices.find(callee)
                                     : std::unordered_map<std::string, uint32_t>::const_iterator{};
            const bool has_slot = lowering && !lowering->options().companion &&
                                  it_slot != lowering->options().fn_slot_indices.end();
            auto build_slow_singleton = [&](Value* slot_cell) {
                Value* arity_val = b.build_iconst_i32(static_cast<int32_t>(arity));
                Value* length_val = b.build_iconst_i32(static_cast<int32_t>(length));
                Value* name_key = (name_key_val != 0xFFFFFFFFu && lowering)
                    ? lowering->get_key_id(b, name_key_val)
                    : b.build_iconst_i32(static_cast<int32_t>(0xFFFFFFFFu));
                Value* fn_flags = b.build_iconst_i32(static_cast<int32_t>(fn_flags_val));
                return b.build_call("bronze_function_singleton", Type::i64(), {
                    code_addr,
                    arity_val,
                    length_val,
                    name_key,
                    fn_flags,
                    slot_cell
                });
            };
            if (!has_slot) {
                res_val = build_slow_singleton(b.build_iconst_i64(0));
            } else {
                Value* slots_base = lowering->module_data_addr(b, std::string(kFnSlotsSymbol));
                Value* slot_ptr = b.build_add(
                    slots_base, b.build_iconst_i64(static_cast<int64_t>(it_slot->second) * BRONZE_ABI_FNSLOT_SIZE));
                BasicBlock* cur = b.current_block();
                Function* cur_fn = cur->parent();
                const std::string p = "fnslot_" + std::to_string(cur_fn->next_block_id());
                BasicBlock* hit = b.append_block(p + "_hit");
                BasicBlock* miss = b.append_block(p + "_miss");
                miss->set_cold();
                BasicBlock* merge = b.append_block(p + "_merge");
                Value* merged = b.add_block_param(merge, Type::i64());

                b.position_at_end(cur);
                Value* cached_code = with_alias_class(
                    b.build_load(Type::ptr(), slot_ptr, BRONZE_ABI_FNSLOT_CODE_OFFSET), kRuntimeWordAliasClass);
                b.build_br_if(b.build_eq(cached_code, code_addr), hit, miss);

                b.position_at_end(hit);
                Value* cached_val = with_alias_class(
                    b.build_load(Type::i64(), slot_ptr, BRONZE_ABI_FNSLOT_VALUE_OFFSET), kRuntimeWordAliasClass);
                b.build_br(merge, {cached_val});

                b.position_at_end(miss);
                Value* filled = build_slow_singleton(slot_ptr);
                b.build_br(merge, {filled});

                b.position_at_end(merge);
                res_val = merged;
            }
            break;
        }

        case BronzeOp::CreateFunc: {
            std::string callee = lowering ? lowering->resolve_create_func_callee(inst_ast.callee_name) : inst_ast.callee_name;
            Value* code_addr = b.build_func_addr("__wrapper_" + callee);
            Value* arity_val = b.build_iconst_i32(static_cast<int32_t>(inst_ast.param_count));
            Value* env_val = ensure_type(get_opd(0), Type::i64());
            uint32_t length = 0;
            uint32_t name_key_val = 0xFFFFFFFFu;
            uint32_t fn_flags_val = 0x03;
            if (lowering) {
                auto it_meta = lowering->options().function_meta.find(callee);
                if (it_meta != lowering->options().function_meta.end()) {
                    fn_flags_val = it_meta->second.fn_flags;
                    name_key_val = it_meta->second.name_key;
                    length = it_meta->second.required_args;
                }
            }
            Value* length_val = b.build_iconst_i32(static_cast<int32_t>(length));
            Value* name_key = (name_key_val != 0xFFFFFFFFu && lowering)
                ? lowering->get_key_id(b, name_key_val)
                : b.build_iconst_i32(static_cast<int32_t>(0xFFFFFFFFu));
            Value* fn_flags = b.build_iconst_i32(static_cast<int32_t>(fn_flags_val));
            const std::string cfn_sym = lowering
                ? lowering->prop_lowering().stub_sym(kCreateFunctionStub)
                : std::string("bronze_create_function");
            res_val = b.build_call(cfn_sym, Type::i64(), {
                code_addr,
                arity_val,
                length_val,
                name_key,
                fn_flags,
                env_val
            });
            break;
        }

        default:
            return false;
    }

    return true;
}

} // namespace il2mir
