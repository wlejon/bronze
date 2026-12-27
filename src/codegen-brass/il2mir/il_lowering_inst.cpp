#include "il_lowering_dynamic.h"
#include "il_lowering.h"
#include "il_lowering_calls.h"
#include "il_lowering_coro.h"
#include "il_lowering_ops.h"
#include "il_prop_stubs.h"
#include "il_property_lowering.h"
#include "il_abi.h"
#include <brass/mir/verifier.hpp>
#include <algorithm>
#include <iostream>
#include <string>
#include <vector>
#include <cctype>

namespace il2mir {

namespace {

// ToNumber of the Value bits `bits`. A Number's bits are its double, so that
// operand (nearly every one: `queue.length`, a field holding a double) is a
// compare and a bitcast; everything else is the helper's ToNumber, which may
// call user code (an object's ToPrimitive).
Value* lower_unbox_f64(IlLowering* lowering, Builder& b, Value* bits) {
    BasicBlock* cur = b.current_block();
    const std::string prefix = "unbox_" + std::to_string(cur->parent()->next_block_id());
    BasicBlock* fast = b.append_block(prefix + "_num");
    BasicBlock* slow = b.append_block(prefix + "_slow");
    BasicBlock* merge = b.append_block(prefix + "_merge");
    Value* result = b.add_block_param(merge, Type::f64());

    b.position_at_end(cur);
    PropertyLoweringHelper& prop = lowering->prop_lowering();
    Value* is_num = b.build_ule(bits, b.build_iconst_i64(static_cast<int64_t>(kBronzeNumberMaxBits)));
    b.build_br_if(is_num, fast, slow);
    b.position_at_end(slow);
    prop.slow_arm(b);
    b.build_br(merge, {b.build_call("bronze_unbox_f64", Type::f64(), {bits})});

    b.position_at_end(fast);
    b.build_br(merge, {b.build_bitcast_f64_i64(bits)});

    b.position_at_end(merge);
    return result;
}

// A read of a global through the module's cache (codegen::lowerToBrassAst
// names the thunk): the cell's load and hole test inline, the thunk only for
// a hole. The thunk is built after this pipeline has run (brass_backend.cpp),
// so the inliner never sees its body, and a `Math.sqrt(x)` in a loop paid a
// call for a load. Null when the module carries no slot table (an AST built
// by hand), and the caller emits the plain thunk call.
Value* lower_global_read(IlLowering* lowering, Builder& b, const BronzeInstruction& inst,
                         const std::string& thunk) {
    const BronzeModuleAST* ast = lowering->current_ast();
    if (!ast || ast->global_read_keys.empty()) return nullptr;
    const auto& keys = ast->global_read_keys;
    const auto it = std::lower_bound(keys.begin(), keys.end(), inst.index);
    if (it == keys.end() || *it != inst.index) {
        // The slot table is built from these very instructions, so a key
        // missing from it is a bug upstream, never a read to fall back on.
        lowering->set_has_error(true);
        if (lowering->diag()) {
            lowering->diag()->error(SourceLocation("", inst.line, inst.column),
                                    "il2mir: global read of key " + std::to_string(inst.index) +
                                        " has no slot in the module's global cache");
        }
        return nullptr;
    }
    const auto slot = static_cast<int32_t>(it - keys.begin());

    BasicBlock* cur = b.current_block();
    const std::string prefix = "gread_" + std::to_string(cur->parent()->next_block_id());
    BasicBlock* miss = b.append_block(prefix + "_miss_cold");
    BasicBlock* merge = b.append_block(prefix + "_merge");
    Value* result = b.add_block_param(merge, Type::i64());

    b.position_at_end(cur);
    Value* cells = lowering->module_data_addr(b, "__bronze_global_cache");
    Value* cached = b.build_load(Type::i64(), cells, slot * static_cast<int32_t>(sizeof(uint64_t)));
    Value* hole = b.build_eq(cached, b.build_iconst_i64(static_cast<int64_t>(BRONZE_ABI_HOLE_BITS)));
    b.build_br_if(hole, miss, {}, merge, {cached});

    b.position_at_end(miss);
    b.build_br(merge, {b.build_call(thunk, Type::i64(), {})});

    b.position_at_end(merge);
    return result;
}

// Whether ensure_type gives a call's argument of IL type `arg` to a parameter
// held as `param` with its value kept: a number is converted or boxed, a
// boolean is the same 0 or 1 in a narrower or wider word. An integer or a
// boolean widened to a Value's word is no Value, and a Value's word cut to a
// number is no number.
bool call_argument_fits(BronzeType arg, Type param) {
    const bool value_word = param.is_tagged() || param == Type::i64();
    switch (arg) {
        case BronzeType::Void: return false;
        case BronzeType::Bool: return param == Type::i8() || param == Type::i32();
        case BronzeType::I32: return param == Type::i32() || param == Type::f64();
        case BronzeType::F64: return param == Type::f64() || value_word;
        case BronzeType::Str: return param == Type::ptr() || param == Type::i64();
        case BronzeType::Ptr: return param == Type::i64();
        case BronzeType::Dynamic:
        case BronzeType::Unknown: return value_word;
    }
    return false;
}

} // namespace

bool IlLowering::lower_instruction(
    const BronzeInstruction& inst_ast,
    Builder& b,
    Function* fn,
    std::unordered_map<uint32_t, Value*>& val_map,
    const std::unordered_map<uint32_t, BasicBlock*>& block_map,
    uint32_t handler_id,
    uint32_t block_id,
    uint32_t* cont_counter
) {
    Value* res_val = nullptr;
    set_slow_site_of(inst_ast);
    in_protected_block_ = handler_exception(handler_id) != nullptr;
    // A call's count in a build made to be harvested (il/feedback_site.h
    // kCallCountArm): one load, add and store on its way in.
    if (!in_global_write_ &&
        (inst_ast.op == BronzeOp::Call || inst_ast.op == BronzeOp::CallDynamic ||
         inst_ast.op == BronzeOp::MethodCall || inst_ast.op == BronzeOp::Construct ||
         inst_ast.op == BronzeOp::IterStep) &&
        prop_lowering_.evidence_marked()) {
        prop_lowering_.arm_count(b, kCallCountArm);
    }

    auto get_val_by_id = [&](uint32_t id) -> Value* {
        return this->get_val_by_id(id, b, val_map);
    };

    auto get_opd = [&](size_t idx) -> Value* {
        if (idx < inst_ast.operands.size()) {
            return get_val_by_id(inst_ast.operands[idx]);
        }
        return nullptr;
    };

    // A throw from this block: straight to the handler with the value when
    // the block is protected, out of the function as a raise when it is not.
    auto raise = [&](Value* thrown) {
        if (Value* param = handler_exception(handler_id); param && block_map.count(handler_id)) {
            b.build_br(block_map.at(handler_id), {ensure_type(thrown, param->type(), b)});
        } else {
            b.build_throw(ensure_type(thrown, Type::i64(), b));
        }
    };

    if (inst_ast.op == BronzeOp::ExcTake) {
        res_val = handler_exception(block_id);
        if (!res_val) {
            has_error_ = true;
            if (diag_) diag_->error(SourceLocation("", inst_ast.line, inst_ast.column),
                                    "il2mir: exc.take outside a handler block");
            return false;
        }
        set_inst_result(inst_ast.result_id, res_val, b, val_map);
        return true;
    }

    // A bare-name write: the call emitUnresolvedPut makes, named by the key
    // string it boxed, goes through the global's inline cell first.
    if (inst_ast.op == BronzeOp::Box && inst_ast.box_type == BronzeType::Str && inst_ast.operands.empty()) {
        key_boxes_[inst_ast.result_id] = inst_ast.index;
    }
    if (!in_global_write_ && inst_ast.op == BronzeOp::Call && inst_ast.operands.size() == 3 &&
        inst_ast.callee_name == "bronze_put_unresolved") {
        if (auto it = key_boxes_.find(inst_ast.operands[0]); it != key_boxes_.end()) {
            Value* val = ensure_type(get_opd(1), Type::i64(), b);
            BasicBlock* done = lower_global_name_write(b, get_key_id(b, it->second), val);
            // The miss: the call, lowered as it would have been.
            in_global_write_ = true;
            const bool ok =
                lower_instruction(inst_ast, b, fn, val_map, block_map, handler_id, block_id, cont_counter);
            in_global_write_ = false;
            if (!ok) return false;
            if (!b.current_block()->terminator()) b.build_br(done, {});
            b.position_at_end(done);
            return true;
        }
    }

    // Speculation (il_lowering_resume.cpp, il_lowering_spec.cpp).
    if (inst_ast.op == BronzeOp::ResumePoint) return lower_resume_point(inst_ast, b, fn, val_map);
    if (inst_ast.op == BronzeOp::Leave) return lower_leave(inst_ast, b, fn, val_map);
    if (inst_ast.op == BronzeOp::ResumeCall) return lower_resume_call(inst_ast, b, fn, val_map);
    if (is_literal_il_op(inst_ast.op) || is_spec_il_op(inst_ast.op)) {
        const bool lowered = is_literal_il_op(inst_ast.op) ? lower_literal_instruction(inst_ast, b, val_map, res_val)
                                                           : lower_spec_instruction(inst_ast, b, val_map, res_val);
        if (!lowered) return false;
        set_inst_result(inst_ast.result_id, res_val, b, val_map);
        return true;
    }

    if (is_coro_il_op(inst_ast.op)) {
        if (!lower_coro_instruction(this, inst_ast, b, fn, val_map, res_val)) {
            return false;
        }
        set_inst_result(inst_ast.result_id, res_val, b, val_map);
        return true;
    }

    if (is_ops_il_op(inst_ast.op)) {
        if (!lower_ops_instruction(this, inst_ast, b, fn, val_map, res_val)) {
            return false;
        }
        set_inst_result(inst_ast.result_id, res_val, b, val_map);
        return true;
    }

    if (is_property_il_op(inst_ast.op)) {
        if (!lower_property_instruction(this, inst_ast, b, fn, val_map, res_val)) {
            return false;
        }
        set_inst_result(inst_ast.result_id, res_val, b, val_map);
        return true;
    }

    if (is_call_il_op(inst_ast.op)) {
        if (!lower_call_instruction(this, inst_ast, b, fn, val_map, res_val)) {
            return false;
        }
        set_inst_result(inst_ast.result_id, res_val, b, val_map);
        return true;
    }

    switch (inst_ast.op) {
        case BronzeOp::ConstBigInt: {
            uint32_t key_idx = 0;
            if (!inst_ast.string_literal.empty()) {
                for (size_t k = 0; k < options_.key_constants.size(); ++k) {
                    if (options_.key_constants[k] == inst_ast.string_literal) {
                        key_idx = static_cast<uint32_t>(k);
                        break;
                    }
                }
            } else {
                key_idx = inst_ast.index;
            }
            Value* key_id = get_key_id(b, key_idx);
            res_val = b.build_call("bronze_bigint_literal", Type::i64(), {key_id});
            break;
        }

        case BronzeOp::NameResolve: {
            if (inst_ast.string_literal == "print" || inst_ast.string_literal == "console.log") {
                res_val = b.build_iconst_i64(static_cast<int64_t>(kPrintTag));
            } else if (inst_ast.string_literal == "print.err") {
                res_val = b.build_iconst_i64(static_cast<int64_t>(kPrintErrTag));
            } else {
                uint32_t key_idx = 0;
                for (size_t k = 0; k < options_.key_constants.size(); ++k) {
                    if (options_.key_constants[k] == inst_ast.string_literal) {
                        key_idx = static_cast<uint32_t>(k);
                        break;
                    }
                }
                res_val = lower_global_name_read(b, get_key_id(b, key_idx), inst_ast.index != 0);
            }
            break;
        }

        case BronzeOp::GlobalGet: {
            uint32_t key_idx = 0;
            bool found = false;
            if (!inst_ast.string_literal.empty()) {
                for (size_t k = 0; k < options_.key_constants.size(); ++k) {
                    if (options_.key_constants[k] == inst_ast.string_literal) {
                        key_idx = static_cast<uint32_t>(k);
                        found = true;
                        break;
                    }
                }
            } else {
                key_idx = inst_ast.index;
                found = true;
            }
            if (found) {
                res_val = b.build_call("bronze_global_get", Type::i64(), {
                    get_key_id(b, key_idx),
                    b.build_iconst_i64(0)
                });
            } else {
                res_val = b.build_iconst_i64(static_cast<int64_t>(kUndefinedTag));
            }
            break;
        }

        case BronzeOp::ConcatBegin: {
            Value* lhs = ensure_type(get_opd(0), Type::i64(), b);
            Value* rhs = ensure_type(get_opd(1), Type::i64(), b);
            Value* rem = b.build_iconst_i32(static_cast<int32_t>(inst_ast.imm_i64));
            res_val = b.build_call("bronze_concat_begin", Type::i64(), {lhs, rhs, rem});
            break;
        }

        case BronzeOp::ConcatAppend: {
            Value* lhs = ensure_type(get_opd(0), Type::i64(), b);
            Value* rhs = ensure_type(get_opd(1), Type::i64(), b);
            res_val = b.build_call("bronze_concat_append", Type::i64(), {lhs, rhs});
            break;
        }

        case BronzeOp::ConcatEnd: {
            Value* val = ensure_type(get_opd(0), Type::i64(), b);
            res_val = b.build_call("bronze_concat_end", Type::i64(), {val});
            break;
        }

        case BronzeOp::ConcatN: {
            // The pieces in the argv block, which the collector scans, so the
            // helper may allocate with them in it.
            std::vector<Value*> pieces;
            for (size_t i = 0; i < inst_ast.operands.size(); ++i) pieces.push_back(get_opd(i));
            Value* argv = stage_argv(b, pieces);
            res_val = b.build_call("bronze_concat_template", Type::i64(),
                                   {argv, b.build_iconst_i32(static_cast<int32_t>(pieces.size()))});
            break;
        }

        case BronzeOp::ForInKeys: {
            Value* obj = ensure_type(get_opd(0), Type::i64(), b);
            if (inst_ast.imm_i64 != 0 && inst_ast.operands.size() >= 2) {
                Value* ctor = ensure_type(get_opd(1), Type::i64(), b);
                res_val = b.build_call("bronze_object_keys_for_of", Type::i64(), {obj, ctor});
            } else {
                res_val = b.build_call("bronze_for_in_keys", Type::i64(), {obj});
            }
            break;
        }

        // The TLS words of bronze_abi_tls.h (for_in_guard, for_in_epoch). They
        // hold a double's bits: the guard is an F64 so it is an ordinary value
        // wherever it lives (a resume point boxes it), and the per-key test
        // compares the bits as integers, one load and one compare.
        case BronzeOp::ForInGuard:
        case BronzeOp::ForInSame: {
            Module* mod = b.current_block()->parent()->parent();
            Value* tls = (mod && mod->pinned_tls_register())
                             ? b.build_pinned_tls_read()
                             : b.build_call("bronze_tls_block_addr", Type::i64(), {});
            if (inst_ast.op == BronzeOp::ForInGuard) {
                res_val = b.build_load(Type::f64(), tls, BRONZE_TLS_FOR_IN_GUARD_OFF);
            } else {
                Value* guard = b.build_bitcast_i64_f64(ensure_type(get_opd(0), Type::f64(), b));
                res_val = b.build_eq(b.build_load(Type::i64(), tls, BRONZE_TLS_FOR_IN_EPOCH_OFF), guard);
            }
            break;
        }

        case BronzeOp::ForInLive: {
            Value* obj = ensure_type(get_opd(0), Type::i64(), b);
            Value* key = ensure_type(get_opd(1), Type::i64(), b);
            res_val = b.build_and(b.build_call("bronze_for_in_live", Type::i32(), {obj, key}),
                                  b.build_iconst_i32(1));
            break;
        }

        case BronzeOp::EnvCreate: {
            Value* parent_val = ensure_type(get_opd(0), Type::i64(), b);
            Value* size_val = b.build_iconst_i32(static_cast<int32_t>(inst_ast.param_count));
            res_val = alloc_lowering_.lower_env_create(b, parent_val, size_val, inst_ast.param_count);
            break;
        }

        case BronzeOp::EnvGet: {
            res_val = lower_env_get(b, get_opd(0), inst_ast.depth, inst_ast.index);
            break;
        }

        case BronzeOp::EnvGetTdz: {
            uint32_t key_idx = 0;
            if (!inst_ast.string_literal.empty()) {
                for (size_t k = 0; k < options_.key_constants.size(); ++k) {
                    if (options_.key_constants[k] == inst_ast.string_literal) {
                        key_idx = static_cast<uint32_t>(k);
                        break;
                    }
                }
            } else {
                key_idx = inst_ast.index;
            }
            res_val = lower_env_get_tdz(b, get_opd(0), inst_ast.depth, inst_ast.index, key_idx);
            break;
        }

        case BronzeOp::EnvSet: {
            lower_env_set(b, get_opd(0), inst_ast.depth, inst_ast.index, get_opd(1),
                          inst_ast.operands.size() > 1 && is_primitive_value(inst_ast.operands[1]));
            break;
        }

        case BronzeOp::EnvInitTdz: {
            lower_env_set(b, get_opd(0), inst_ast.depth, inst_ast.index,
                          b.build_iconst_i64(static_cast<int64_t>(BRONZE_ABI_UNINITIALIZED_BITS)),
                          /*val_is_primitive=*/true);
            break;
        }

        case BronzeOp::ModuleEnvSet: {
            Value* env_val = ensure_type(get_opd(0), Type::i64(), b);
            Value* env_addr = module_env_addr(b);
            with_alias_class(b.build_store(Type::i64(), env_addr, 0, env_val), kModuleEnvAliasClass);
            if (!inst_ast.operands.empty()) {
                module_env_regs_.insert(inst_ast.operands[0]);
            }
            break;
        }

        case BronzeOp::ModuleEnvGet: {
            if (inst_ast.result_id != UINT32_MAX) {
                module_env_regs_.insert(inst_ast.result_id);
            }
            Value* env_addr = module_env_addr(b);
            Value* env = with_alias_class(b.build_load(Type::tagged(), env_addr, 0), kModuleEnvAliasClass);
            env->defining_instruction()->set_non_trapping_load(true);
            res_val = unbox_tagged(env, b);
            break;
        }

        case BronzeOp::ImportMeta: {
            uint32_t key_idx = 0;
            if (!inst_ast.string_literal.empty()) {
                for (size_t k = 0; k < options_.key_constants.size(); ++k) {
                    if (options_.key_constants[k] == inst_ast.string_literal) {
                        key_idx = static_cast<uint32_t>(k);
                        break;
                    }
                }
            } else {
                key_idx = inst_ast.index;
            }
            Value* key_val = get_key_id(b, key_idx);
            res_val = b.build_call("bronze_import_meta", Type::i64(), {key_val});
            break;
        }

        case BronzeOp::Pow: {
            Value* op0 = get_opd(0);
            Value* op1 = get_opd(1);
            if (!op0 || !op1) return false;
            if (inst_ast.result_type == BronzeType::Dynamic) {
                res_val = lower_dynamic_pow(b, ensure_type(op0, Type::i64(), b), ensure_type(op1, Type::i64(), b));
            } else {
                res_val = b.build_call("bronze_pow", Type::f64(), {ensure_type(op0, Type::f64(), b), ensure_type(op1, Type::f64(), b)});
            }
            break;
        }

        case BronzeOp::CreateArray: {
            Value* size_val = b.build_iconst_i32(static_cast<int32_t>(inst_ast.param_count));
            res_val = alloc_lowering_.lower_create_array(b, size_val, inst_ast.param_count);
            break;
        }

        case BronzeOp::CreateObject: {
            // imm_i64: the literal's predicted inline slots (lower_object.cpp).
            const uint32_t want = inst_ast.imm_i64 > 0 ? static_cast<uint32_t>(inst_ast.imm_i64) : 0u;
            res_val = alloc_lowering_.lower_create_object(b, want);
            break;
        }

        case BronzeOp::DynamicImport: {
            Value* spec = ensure_type(get_opd(0), Type::i64(), b);
            uint32_t key_idx = inst_ast.string_literal.empty() ? inst_ast.index : find_key_constant(inst_ast.string_literal);
            Value* kidx = get_key_id(b, key_idx);
            res_val = b.build_call("bronze_dynamic_import", Type::i64(), {spec, kidx});
            break;
        }

        case BronzeOp::PatternCheck: {
            Value* src = ensure_type(get_opd(0), Type::i64(), b);
            BasicBlock* cur_bb = b.current_block();
            uint32_t cid = cont_counter ? ++(*cont_counter) : 1;
            BasicBlock* bad_bb = b.append_block("b" + std::to_string(block_id) + "_pat_bad" + std::to_string(cid));
            BasicBlock* ok_bb = b.append_block("b" + std::to_string(block_id) + "_pat_ok" + std::to_string(cid));

            b.position_at_end(cur_bb);
            Value* is_null = b.build_eq(src, b.build_iconst_i64(static_cast<int64_t>(kNullTag)));
            Value* is_undef = b.build_eq(src, b.build_iconst_i64(static_cast<int64_t>(kUndefinedTag)));
            Value* is_nullish = b.build_or(is_null, is_undef);
            b.build_br_if(is_nullish, bad_bb, ok_bb);

            b.position_at_end(bad_bb);
            b.build_call("bronze_pattern_check", Type::i64(), {src, b.build_iconst_i32(static_cast<int32_t>(inst_ast.imm_i64))});
            b.build_unreachable();

            b.position_at_end(ok_bb);
            res_val = src;
            break;
        }

        case BronzeOp::ArrayAppend: {
            Value* arr = ensure_type(get_opd(0), Type::i64(), b);
            Value* val = ensure_type(get_opd(1), Type::i64(), b);
            b.build_call("bronze_array_append", Type::void_type(), {arr, val});
            break;
        }

        case BronzeOp::ArraySpread: {
            Value* arr = ensure_type(get_opd(0), Type::i64(), b);
            Value* val = ensure_type(get_opd(1), Type::i64(), b);
            b.build_call("bronze_array_spread", Type::void_type(), {arr, val});
            break;
        }

        case BronzeOp::ObjectSpread: {
            Value* obj = ensure_type(get_opd(0), Type::i64(), b);
            Value* val = ensure_type(get_opd(1), Type::i64(), b);
            b.build_call("bronze_object_spread", Type::void_type(), {obj, val});
            break;
        }

        case BronzeOp::ObjectLitProto: {
            Value* obj = ensure_type(get_opd(0), Type::i64(), b);
            Value* val = ensure_type(get_opd(1), Type::i64(), b);
            b.build_call("bronze_object_literal_proto", Type::void_type(), {obj, val});
            break;
        }

        // A computed key's definition: an open Array's element inline, as a
        // write's (lower_elem_set), else bronze_elem_define.
        case BronzeOp::ElemDefine: {
            Value* obj = ensure_type(get_opd(0), Type::i64(), b);
            Value* key = get_opd(1);
            if (!key) return false;
            Value* val = ensure_type(get_opd(2), Type::i64(), b);
            prop_lowering_.lower_elem_set(b, obj, key, val, kDefineWriteMode);
            break;
        }

        case BronzeOp::ObjectRest: {
            Value* src = ensure_type(get_opd(0), Type::i64(), b);
            Value* excl = ensure_type(get_opd(1), Type::i64(), b);
            res_val = b.build_call("bronze_object_rest", Type::i64(), {src, excl});
            break;
        }

        case BronzeOp::TemplateCached: {
            Value* base = module_data_addr(b, "__bronze_template_cells");
            res_val = b.build_load(Type::i64(), base, static_cast<int32_t>(inst_ast.imm_i64 * 8));
            break;
        }

        case BronzeOp::TemplateObject: {
            Value* cooked = ensure_type(get_opd(0), Type::i64(), b);
            Value* raw = ensure_type(get_opd(1), Type::i64(), b);
            Value* cell_ptr = module_data_addr(b, "__bronze_template_cells");
            if (inst_ast.imm_i64 > 0) {
                cell_ptr = b.build_add(cell_ptr, b.build_iconst_i64(inst_ast.imm_i64 * 8));
            }
            res_val = b.build_call("bronze_template_object", Type::i64(), {cooked, raw, cell_ptr});
            break;
        }

        case BronzeOp::ModuleNamespace: {
            Value* src = ensure_type(get_opd(0), Type::i64(), b);
            res_val = b.build_call("bronze_module_namespace", Type::i64(), {src});
            break;
        }

        case BronzeOp::ToStr: {
            Value* val = ensure_type(get_opd(0), Type::i64(), b);
            // A String is its own conversion (a template's substitution is
            // one most of the time); the helper has everything else.
            BasicBlock* cur = b.current_block();
            const std::string prefix = "tostr_" + std::to_string(cur->parent()->next_block_id());
            BasicBlock* slow = b.append_block(prefix + "_slow");
            BasicBlock* merge = b.append_block(prefix + "_merge");
            res_val = b.add_block_param(merge, Type::i64());
            b.position_at_end(cur);
            Value* is_str = tag_is_value(b, val, BRONZE_ABI_TAG_STRING);
            if ((inst_ast.imm_i64 & kToStrKeepNumber) != 0) {
                // A template piece: its concat.n converts a Number itself.
                Value* is_num = b.build_ule(val, b.build_iconst_i64(static_cast<int64_t>(kBronzeNumberMaxBits)));
                is_str = b.build_or(is_str, is_num);
            }
            b.build_br_if(is_str, merge, {val}, slow, {});
            b.position_at_end(slow);
            b.build_br(merge, {b.build_call("bronze_to_string", Type::i64(), {val})});
            b.position_at_end(merge);
            break;
        }

        case BronzeOp::Box: {
            if (inst_ast.box_type == BronzeType::Str && inst_ast.operands.empty()) {
                // Key constants are pre-interned into `key_header_tbl` at
                // module registration, so boxing a key constant is a branch-free
                // TLS table load + String tag OR.
                Value* key_id = b.build_zext_i64(get_key_id(b, inst_ast.index));
                Value* tls = thread_tls_block(b);
                Value* tbl = with_alias_class(b.build_load(Type::i64(), tls, BRONZE_TLS_KEY_HEADER_TBL_OFF),
                                              kRuntimeWordAliasClass);
                Value* hdr = with_alias_class(b.build_load_indexed(Type::i64(), tbl, key_id, 8, 0),
                                              kRuntimeWordAliasClass);
                res_val = b.build_or(hdr, b.build_iconst_i64(static_cast<int64_t>(
                                              uint64_t{BRONZE_ABI_TAG_STRING} << BRONZE_ABI_VALUE_TAG_SHIFT)));
                note_interned_string(res_val);
                break;
            }
            Value* op0 = get_opd(0);
            if (!op0) return false;
            if (inst_ast.box_type == BronzeType::F64) {
                if (op0->type() == Type::i64()) {
                    res_val = op0;
                } else if (op0->defining_instruction() &&
                           op0->defining_instruction()->opcode() == Opcode::bitcast_f64_i64 &&
                           op0->defining_instruction()->parent() == b.current_block() &&
                           op0->defining_instruction()->operand(0)->type() == Type::i64()) {
                    res_val = op0->defining_instruction()->operand(0);
                } else {
                    res_val = box_f64_bits(b, ensure_type(op0, Type::f64(), b));
                }
            } else if (inst_ast.box_type == BronzeType::I32) {
                // A Number has one box, the double's own bits (runtime/value.h
                // isNumber); an int32 is never NaN, so nothing to canonicalize.
                //   cvtsi2sd ; movq
                Value* i_val = ensure_type(op0, Type::i32(), b);
                res_val = b.build_bitcast_i64_f64(b.build_sitofp_f64_i32(i_val));
            } else if (inst_ast.box_type == BronzeType::Bool) {
                Value* b_val = ensure_type(op0, Type::i32(), b);
                b_val = b.build_and(b_val, b.build_iconst_i32(1));
                Value* zext = b.build_zext_i64(b_val);
                Value* tag = b.build_iconst_i64(static_cast<int64_t>(kBoolTag));
                res_val = b.build_or(zext, tag);
            } else if (inst_ast.box_type == BronzeType::Str) {
                Value* ptr_val = ensure_type(op0, Type::i64(), b);
                res_val = b.build_call("bronze_box_str", Type::i64(), {ptr_val});
            } else {
                res_val = ensure_type(op0, Type::i64(), b);
            }
            break;
        }

        case BronzeOp::Unbox: {
            Value* op0 = get_opd(0);
            if (!op0) return false;
            if (inst_ast.result_type == BronzeType::F64 && boxed_f64_source(op0, b.current_block()) != nullptr) {
                // A box made here of a double (an array's header length, a
                // typed element): that double, whichever unbox this is.
                res_val = boxed_f64_source(op0, b.current_block());
            } else if (inst_ast.result_type == BronzeType::F64) {
                res_val = lower_unbox_f64(this, b, ensure_type(op0, Type::i64(), b));
            } else if (inst_ast.result_type == BronzeType::I32) {
                // A Number's one box is the double's bits (Box, above).
                Value* number = b.build_bitcast_f64_i64(ensure_type(op0, Type::i64(), b));
                res_val = b.build_trunc_i32(b.build_fptosi_i64(number));
            } else if (inst_ast.result_type == BronzeType::Bool) {
                Value* bits = ensure_type(op0, Type::i64(), b);
                res_val = call_shared(b, SharedOp::Truthy, {bits});
                if (!res_val) res_val = lower_dynamic_truthy(b, bits, &prop_lowering_);
                note_boolean(res_val);
            } else if (inst_ast.result_type == BronzeType::Str) {
                Value* i_val = ensure_type(op0, Type::i64(), b);
                res_val = b.build_call("bronze_unbox_str", Type::i64(), {i_val});
            } else {
                res_val = op0;
            }
            break;
        }

        case BronzeOp::Call: {
            std::string callee_name = resolve_callee(inst_ast.callee_name);
            if (inst_ast.callee_name.rfind("__bronze_global_read_k", 0) == 0) {
                if ((res_val = lower_global_read(this, b, inst_ast, callee_name))) break;
            }
            if (!prop_lowering_.cold_code() &&
                (callee_name == "bronze_fast_dv_get_u32" || callee_name == "bronze_fast_dv_get_i32" ||
                 callee_name == "bronze_fast_dv_set_u32")) {
                const bool is_set = (callee_name == "bronze_fast_dv_set_u32");
                const size_t need = is_set ? 4 : 3;
                if (inst_ast.operands.size() >= need) {
                    Value* raw_self = get_opd(0);
                    Value* raw_pos = get_opd(1);
                    Value* raw_set = is_set ? get_opd(2) : nullptr;
                    Value* raw_le = get_opd(is_set ? 3 : 2);
                    Value* self_bits = ensure_type(raw_self, Type::i64(), b);
                    auto emit_slow_call = [&](Builder& sb) -> Value* {
                        Value* pos_bits = ensure_type(raw_pos, Type::i64(), sb);
                        Value* le_bits = ensure_type(raw_le, Type::i64(), sb);
                        if (is_set) {
                            Value* set_bits = ensure_type(raw_set, Type::i64(), sb);
                            return sb.build_call(callee_name, Type::i64(), {self_bits, pos_bits, set_bits, le_bits});
                        }
                        return sb.build_call(callee_name, Type::i64(), {self_bits, pos_bits, le_bits});
                    };
                    if (Value* inline_dv = lower_inline_dataview_fast(b, callee_name, self_bits, raw_pos, raw_le,
                                                                      raw_set, emit_slow_call)) {
                        res_val = inline_dv;
                        break;
                    }
                }
            }
            Function* callee = fn->parent()->get_function(callee_name);
            Type callee_ret = callee ? callee->return_type() : lower_type(inst_ast.result_type);
            const std::vector<Type>* expected_params = callee ? &callee->param_types() : nullptr;
            if (!expected_params) {
                auto it_ext = external_signatures_.find(callee_name);
                if (it_ext != external_signatures_.end()) {
                    expected_params = &it_ext->second.param_types;
                    callee_ret = it_ext->second.return_type;
                }
            }
            std::vector<Value*> args;
            for (size_t i = 0; i < inst_ast.operands.size(); ++i) {
                Value* arg = get_opd(i);
                if (i == 0 && inst_ast.env_hops != UINT32_MAX && inst_ast.env_hops > 0 && arg) {
                    Value* env_val = ensure_type(arg, Type::i64(), b);
                    Value* hops_val = b.build_iconst_i32(static_cast<int32_t>(inst_ast.env_hops));
                    arg = b.build_call("bronze_env_ancestor", Type::i64(), {env_val, hops_val});
                }
                if (expected_params && i < expected_params->size()) {
                    if (const Type want = (*expected_params)[i]; arg && arg->type() != want) {
                        const auto declared = il_types().find(inst_ast.operands[i]);
                        if (declared != il_types().end() && !call_argument_fits(declared->second, want)) {
                            return inst_error(inst_ast, "function '" + std::string(fn->name()) + "' passes argument " +
                                                            std::to_string(i) + " of '" + callee_name + "' as " +
                                                            bronze_type_name(declared->second) +
                                                            ", which is not the parameter's type");
                        }
                    }
                    arg = ensure_type(arg, (*expected_params)[i], b);
                }
                if (arg) args.push_back(arg);
            }
            res_val = b.build_call(callee_name, callee_ret, Span<Value* const>(args.data(), args.size()));
            if (callee && callee_name.rfind("__bronze_native_", 0) == 0 && !callee->blocks().empty()) {
                bool isFused = false;
                size_t hotInsts = 0;
                for (const BasicBlock* bb : callee->blocks()) {
                    if (!bb) continue;
                    if (bb->name() == "fused_entry") isFused = true;
                    if (!bb->is_cold()) hotInsts += bb->instruction_count();
                }
                if (isFused && hotInsts <= 600 && b.current_block()) {
                    if (Instruction* callInst = b.current_block()->tail();
                        callInst && callInst->opcode() == Opcode::call) {
                        callInst->set_inline_hint(true);
                    }
                }
            }
            through_entry_cell(b, callee_name);
            break;
        }

        case BronzeOp::Throw: {
            Value* op0 = get_opd(0);
            if (!op0) return false;
            raise(op0);
            break;
        }

        case BronzeOp::Print:
        case BronzeOp::PrintErr: {
            bool is_err = (inst_ast.op == BronzeOp::PrintErr);
            const char* space_fn = is_err ? "bronze_print_space_err" : "bronze_print_space";
            const char* f64_fn = is_err ? "bronze_print_f64_err" : "bronze_print_f64";
            const char* i32_fn = is_err ? "bronze_print_i32_err" : "bronze_print_i32";
            const char* dyn_fn = is_err ? "bronze_print_dynamic_err" : "bronze_print_dynamic";
            const char* nl_fn = is_err ? "bronze_print_newline_err" : "bronze_print_newline";
            for (size_t i = 0; i < inst_ast.operands.size(); ++i) {
                if (i > 0) b.build_call(space_fn, Type::void_type(), {});
                Value* arg = get_opd(i);
                if (!arg) continue;
                if (arg->type() == Type::f64()) b.build_call(f64_fn, Type::void_type(), {arg});
                else if (arg->type() == Type::i32()) b.build_call(i32_fn, Type::void_type(), {arg});
                else b.build_call(dyn_fn, Type::void_type(), {ensure_type(arg, Type::i64(), b)});
            }
            b.build_call(nl_fn, Type::void_type());
            break;
        }

        case BronzeOp::PrintSpread:
        case BronzeOp::PrintSpreadErr: {
            bool is_err = (inst_ast.op == BronzeOp::PrintSpreadErr);
            const char* fn_name = is_err ? "bronze_print_spread_err" : "bronze_print_spread";
            if (!inst_ast.operands.empty()) {
                Value* arg = get_opd(0);
                if (arg) {
                    b.build_call(fn_name, Type::void_type(), {ensure_type(arg, Type::i64(), b)});
                }
            }
            break;
        }

        case BronzeOp::KeepAlive: {
            // The tagged value itself, not an unbox of it: the use is what
            // keeps the value live, and so a root, at every GC point before
            // here. A value held unboxed (an f64, a module env load) has no
            // object to keep.
            for (uint32_t id : inst_ast.operands) {
                const auto it = val_map.find(id);
                if (it != val_map.end() && it->second && it->second->type().is_tagged()) {
                    b.build_keep_alive(it->second);
                }
            }
            break;
        }

        case BronzeOp::ImmutableAssign: {
            res_val = b.build_call("bronze_immutable_assign", Type::i64(), {});
            break;
        }

        case BronzeOp::Jump: {
            if (!block_map.count(inst_ast.target.block_id)) return false;
            BasicBlock* target_bb = block_map.at(inst_ast.target.block_id);
            std::vector<Value*> target_args;
            for (size_t i = 0; i < inst_ast.target.args.size(); ++i) {
                Value* aval = get_val_by_id(inst_ast.target.args[i]);
                if (i < target_bb->params().size() && aval) aval = edge_arg(aval, target_bb->params()[i], b);
                target_args.push_back(aval);
            }
            b.build_br(target_bb, target_args);
            break;
        }

        case BronzeOp::Branch: {
            Value* cond = get_opd(0);
            if (!cond || !block_map.count(inst_ast.target.block_id) || !block_map.count(inst_ast.else_target.block_id)) return false;
            cond = ensure_type(cond, Type::i32(), b);
            // `!c` of a 0/1 value (`cmp.eq %c, false`: `!==`, `!x`) is the
            // branch on c with its targets swapped: the test brass fuses is
            // c's own compare, and the side the front end named first stays
            // the likely one (`if (a !== b)`'s body is the rare side).
            bool swap = false;
            if (Value* inner = negated_boolean(cond, b.current_block())) {
                cond = inner;
                swap = true;
            }
            // Only bit 0 of a Boolean is its value (a helper's `bool` return
            // leaves the rest of the register as it was). A compare's result
            // is 0 or 1 already, and masking it put an `and` between the
            // compare and the branch that brass then could not fuse: every
            // `is.number` guard was a setcc, a zero extension, the mask and a
            // test.
            if (!is_zero_one(cond)) cond = b.build_and(cond, b.build_iconst_i32(1));
            BasicBlock* true_bb = block_map.at(inst_ast.target.block_id);
            BasicBlock* false_bb = block_map.at(inst_ast.else_target.block_id);
            auto get_args = [&](const auto& tgt, BasicBlock* bb) {
                std::vector<Value*> args;
                for (size_t i = 0; i < tgt.args.size(); ++i) {
                    Value* a = get_val_by_id(tgt.args[i]);
                    if (i < bb->params().size() && a) a = edge_arg(a, bb->params()[i], b);
                    args.push_back(a);
                }
                return args;
            };
            // The targets `cond` true and false go to, and which is the IL's
            // then-edge.
            BasicBlock* on_true = swap ? false_bb : true_bb;
            BasicBlock* on_false = swap ? true_bb : false_bb;
            std::vector<Value*> true_args = swap ? get_args(inst_ast.else_target, false_bb)
                                                 : get_args(inst_ast.target, true_bb);
            std::vector<Value*> false_args = swap ? get_args(inst_ast.target, true_bb)
                                                  : get_args(inst_ast.else_target, false_bb);
            // The branch's ARMS (il_property.h arm_begin): its two edges.
            enum : uint32_t { kArmThen = 1, kArmElse };
            // A build that may be harvested marks the edge taken, in a block
            // of the edge's own.
            if (prop_lowering_.arms_marked()) {
                BasicBlock* cur = b.current_block();
                const auto marked = [&](BasicBlock* to, const std::vector<Value*>& args, bool then_edge) {
                    BasicBlock* edge = b.append_block("edge_" + std::to_string(fn->next_block_id()));
                    b.position_at_end(edge);
                    prop_lowering_.arm_begin(b, then_edge ? kArmThen : kArmElse);
                    b.build_br(to, args);
                    return edge;
                };
                BasicBlock* true_edge = marked(on_true, true_args, !swap);
                BasicBlock* false_edge = marked(on_false, false_args, swap);
                b.position_at_end(cur);
                b.build_br_if(cond, true_edge, {}, false_edge, {});
                break;
            }
            b.build_br_if(cond, on_true, true_args, on_false, false_args);
            break;
        }

        case BronzeOp::Ret: {
            Value* ret_val = get_opd(0);
            if (ret_val && fn->return_type() != Type::void_type()) {
                ret_val = ensure_type(ret_val, fn->return_type(), b);
            }
            b.build_ret(ret_val);
            break;
        }

        default: {
            has_error_ = true;
            if (diag_) {
                diag_->error(SourceLocation("", inst_ast.line, inst_ast.column),
                             "Unhandled Bronze IL opcode: " + std::to_string(static_cast<int>(inst_ast.op)));
            }
            return false;
        }
    }

    set_inst_result(inst_ast.result_id, res_val, b, val_map);
    return true;
}

} // namespace il2mir
