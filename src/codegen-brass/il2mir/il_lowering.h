#pragma once

#include "abi/bronze_abi.h"
#include "il_ast.h"
#include "il_translator.h"
#include "il_property.h"
#include "il_alloc_lowering.h"
#include <brass/mir/builder.hpp>
#include <brass/core/diagnostics.hpp>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace il2mir {

// The type a Bronze value of type `t` is computed in: a dynamic value's
// bits are an i64.
Type lower_type(BronzeType t);
// The type a Bronze value of type `t` is held in across instructions (SSA
// results, block and function parameters, returns): a dynamic value is
// tagged, the MIR type every tier's stack maps report to the collector.
Type lower_abi_type(BronzeType t);
class IlLowering;

// The operations with a shared form (il_lowering_shared.cpp).
enum class SharedOp : uint8_t {
    PropGet, LengthGet, PropSet, ElemGet, ElemSet, ElemDefine, Add, Sub, Mul, Div, Mod,
    BitAnd, BitOr, BitXor, Shl, Shr, UShr, RelLt, RelLe, RelGt, RelGe, Truthy, StrictEq,
    In, InstanceOf, CallDynamic, MethodCall, Construct, ObjectLiteral, Count
};

// What a shared operation's site gives it beside its operands, of what the
// operation takes (il_lowering_shared.cpp SharedSpec).
struct SharedArgs {
    uint32_t ic_index = UINT32_MAX;
    uint32_t key_index = 0;
    uint32_t mode = 0;  // a write's
    struct {
        Value* argv = nullptr;  // staged
        uint32_t argc = 0;
    } args;
};

// Whether `op` is one of the speculated function's low-level forms
// (il_lowering_spec.cpp).
bool is_spec_il_op(BronzeOp op);
// Whether `op` is a literal or construction form (il_lowering_literal.cpp).
bool is_literal_il_op(BronzeOp op);

class IlLowering {
public:
    IlLowering(TranslatorOptions options, DiagnosticReporter* diag = nullptr);

    std::unique_ptr<Module> lower_module(const BronzeModuleAST& ast);
    // Lazy bodies (TranslatorOptions::lazy_bodies): builds the body of `fn`,
    // a function lower_module left lazy, from the AST it was given (which
    // must outlive this object, as must this object the module). The
    // module's body provider; run one at a time.
    bool lower_lazy_body(Function& fn);
    // The AST lower_module will be given, writable: its deferred bodies
    // (BronzeFunction::body_deferred) are filled in there when first lowered.
    void set_deferred_ast(BronzeModuleAST* ast) { deferred_ast_ = ast; }
    // The AST lower_module will be given when the caller discards it once
    // lowering finishes: its function vector is cleared right after bodies are
    // lowered so it does not overlap with verification, optimization, or twins.
    void set_consumable_ast(BronzeModuleAST* ast) { consumable_ast_ = ast; }
    Value* ensure_type(Value* val, Type target_type, Builder& b);
    std::string resolve_callee(const std::string& callee_name) const;
    std::string resolve_create_func_callee(const std::string& callee_name);
    Value* get_key_id(Builder& b, uint32_t key_idx);
    uint32_t find_key_constant(const std::string& name) const;
    // A bare-name read of the global whose key id is `key` (an i32): through
    // the current realm's inline cell (bronze_abi_tls.h) while it is valid,
    // else bronze_resolve_name. `soft` (typeof) answers undefined for a name
    // that resolves to nothing.
    Value* lower_global_name_read(Builder& b, Value* key, bool soft);
    // A bare-name write (lower/lower_unresolved.cpp emitUnresolvedPut's call
    // of bronze_put_unresolved): stored through the inline cell's `write`
    // slot while the cell is valid and has one. Leaves the builder in the
    // miss block, where the caller lowers the call as written, and returns
    // the block both join in.
    BasicBlock* lower_global_name_write(Builder& b, Value* key, Value* val);
    // Per function: the results of `Box` of a key string constant, by id, to
    // the key, which is how a bare-name write's call names its global.
    std::unordered_map<uint32_t, uint32_t> key_boxes_;
    // Lowering the miss of a bare-name write: the call itself.
    bool in_global_write_ = false;
    // The thread's TLS block address: the pinned register, or a call.
    Value* thread_tls_block(Builder& b);

    Value* get_val_by_id(uint32_t id, Builder& b, const std::unordered_map<uint32_t, Value*>& val_map);
    void set_inst_result(uint32_t result_id, Value* res_val, Builder& b, std::unordered_map<uint32_t, Value*>& val_map);
    // The bits of a tagged value, read at this point.
    Value* unbox_tagged(Value* tagged, Builder& b);
    // Stores `args` into the function's argv block (an alloca.tagged that
    // lower_function sizes for its widest argv call) and returns its
    // address, or 0 for no arguments.
    Value* stage_argv(Builder& b, const std::vector<Value*>& args);
    PropertyLoweringHelper& prop_lowering() { return prop_lowering_; }
    // The instruction being lowered as a call of its shared form, or null
    // where it is to be lowered inline (a write, which has no result, answers
    // its first operand).
    Value* call_shared(Builder& b, SharedOp op, std::initializer_list<Value*> operands, const SharedArgs& site = {});
    // Whether this module has shared operations (JIT or AOT).
    bool jit_shares_operations() const;
    bool aot_shares_operations() const;
    bool shares_operations() const;
    bool can_share_op(SharedOp op) const;
    // Whether the current site/block should emit calls to shared operations.
    bool use_shared_ops() const noexcept { return jit_shares_operations() || use_shared_ops_; }
    void set_use_shared_ops(bool on) noexcept { use_shared_ops_ = on; }
    bool aot_fast_compile_enabled() const;
    bool aot_shared_eligible_for(const BronzeFunction& fn_ast) const;
    bool aot_shared_loop_free(const BronzeFunction& fn_ast) const;
    // Whether `fn_ast` should be lowered compactly and marked cold in MIR.
    bool is_cold_function(const BronzeFunction& fn_ast) const noexcept {
        return fn_ast.cold || (fn_ast.superseded_generic && !options_.count_slow_sites &&
                               !options_.in_process && !options_.companion);
    }
    // An object literal of these values (their bits) as a call of the shared
    // one, or null, and that one's body.
    Value* shared_object_literal(Builder& b, const BronzeInstruction& inst, uint32_t inline_slots,
                                 const std::vector<Value*>& values);
    Value* shared_object_literal_body(Builder& b, Value* literal, Value* inline_slots, Value* numbers, Value* argv,
                                      Value* count);
    // Whether a slow site is one of the module's pretenured ones, and a key
    // constant one it made eligible for a double slot.
    bool has_pretenure_site(uint32_t site) const;
    bool is_number_slot_key(uint32_t key) const;
    // `+ - * /` on two Values, shared or inline.
    Value* dynamic_arith(Builder& b, BronzeOp op, Value* lhs, Value* rhs);
    // `%` on two Values, shared (AOT) or inline.
    Value* dynamic_mod(Builder& b, Value* lhs, Value* rhs);
    // `& | ^ << >> >>>` on two Values, shared (AOT) or inline.
    Value* dynamic_bitwise(Builder& b, BronzeOp op, Value* lhs, Value* rhs);
    // `< <= > >=` on two Values, shared (AOT) or inline.
    Value* dynamic_relational(Builder& b, BronzeOp op, Value* lhs, Value* rhs);
    // `obj[index]`, shared or inline.
    Value* elem_get(Builder& b, Value* obj, Value* index);
    // `obj[index] = val`, computed property define, `in`, `instanceof`, and `===`.
    void elem_set(Builder& b, Value* obj, Value* index, Value* val, uint32_t mode);
    void elem_define(Builder& b, Value* obj, Value* index, Value* val);
    Value* dynamic_in(Builder& b, Value* obj, Value* key);
    Value* dynamic_instanceof(Builder& b, Value* obj, Value* ctor);
    Value* dynamic_strict_eq(Builder& b, Value* lhs, Value* rhs);
    // Whether the instruction being lowered is in a block with a handler,
    // where a call must be one route_exception_edges can make an invoke of.
    bool in_protected_block() const { return in_protected_block_; }
    bool cur_fn_has_resume_points() const { return cur_fn_has_resume_points_; }
    AllocLoweringHelper& alloc_lowering() { return alloc_lowering_; }
    // Makes `inst`'s slow site the one the slow arms lowered next belong to.
    void set_slow_site_of(const BronzeInstruction& inst) {
        std::vector<uint32_t> sites;
        if (inst.slow_site != BronzeInstruction::kNoSlowSite) sites.push_back(inst.slow_site);
        prop_lowering_.set_slow_sites(std::move(sites));
    }
    const TranslatorOptions& options() const { return options_; }
    const BronzeModuleAST* current_ast() const { return current_ast_; }
    const BronzeFunction* current_fn_ast() const {
        return (current_ast_ && current_fn_idx_ < current_ast_->functions.size())
                   ? &current_ast_->functions[current_fn_idx_]
                   : nullptr;
    }
    DiagnosticReporter* diag() const { return diag_; }
    void set_diag(DiagnosticReporter* diag) { diag_ = diag; }
    void set_has_error(bool e) { has_error_ = e; }
    std::string module_sym(const std::string& base) const {
        if (options_.entry_symbol.empty() || options_.entry_symbol == "main" || options_.entry_symbol == "bronze_main") {
            return base;
        }
        return base + "_" + options_.entry_symbol;
    }
    // The calling thread's address of one of the module's WRITABLE tables
    // (`base` unsuffixed): the symbol itself, or — with per-thread module
    // data — the symbol plus this thread's delta
    // (TranslatorOptions::per_thread_module_data).
    Value* module_data_addr(Builder& b, const std::string& base);
    Value* module_env_addr(Builder& b);
    // ALLOCATION MEMENTOS (docs/type-feedback.md, "Pretenuring"): in a build
    // made to be harvested (TranslatorOptions::cache_evidence: a memento is
    // two words more of eden per object, which a build that may only be
    // harvested does not pay), one more in slow site `site`'s allocation count
    // (kAllocCountArm) and the address of its tenured count
    // (kAllocTenuredArm), which bump_plain_object puts in the memento behind
    // its object for the collector to add to. The image's own words, not
    // this thread's copy: the home instance, which the harvest folds and
    // which lives as long as the image, where a thread's or a realm's copy
    // may be freed before the collector reads a memento. Null in any other
    // build or for no site. In a shared operation's body the site is the
    // one it is called for.
    Value* alloc_memento(Builder& b, uint32_t site);
    // A PRETENURED site's record (il_abi.h kPretenureSitesSymbol, the image's
    // own), whose address bump_plain_object passes the allocation; null for a
    // site not pretenured (TranslatorOptions::pretenure_sites) or no site.
    Value* pretenure_site(Builder& b, uint32_t site);
    // This thread's delta for the module being lowered: the value the
    // function computed once at entry, or a fresh load where it has none.
    Value* module_delta(Builder& b);
    // In a coroutine body: its frame (the leading parameter), and the brass
    // state id of its next suspension, which carries the BRONZE_ABI_SUSPEND_*
    // kind in its low two bits (bronze_abi.h).
    Value* coro_frame() const { return coro_frame_val_; }
    uint32_t next_coro_state_id(uint32_t kind) {
        return (++coro_suspend_count_ << 2) | (kind & BRONZE_ABI_SUSPEND_KIND_MASK);
    }
    // Whether `id` is statically guaranteed to be a primitive value (never a
    // heap reference), so storing it requires no GC write barrier.
    bool is_primitive_value(uint32_t id) const { return primitive_value_ids_.count(id) != 0; }
    // Environment record access, inline (il_env_lowering.cpp): `depth`
    // parent hops from `env`, then slot `index`. The TDZ read calls
    // bronze_env_get_tdz only for the uninitialized marker, which throws.
    Value* lower_env_get(Builder& b, Value* env, uint32_t depth, uint32_t index);
    Value* lower_env_get_tdz(Builder& b, Value* env, uint32_t depth, uint32_t index, uint32_t key_idx);
    void lower_env_set(Builder& b, Value* env, uint32_t depth, uint32_t index, Value* val, bool val_is_primitive);

    // 0/1 values (il_lowering_bool.cpp): a result the dynamic compare and
    // ToBoolean lowerings merge from comparisons, noted where it is made, so
    // a branch on its negation can branch on it with its targets swapped.
    void note_boolean(Value* v) { if (v) boolean_values_.insert(v); }
    bool is_zero_one(const Value* v) const;
    void note_interned_string(Value* v) { if (v) interned_string_values_.insert(v); }
    bool is_interned_string(const Value* v) const;
    // An edge's argument for the target's parameter `param`, converted to
    // its type; 0 or 1 for a Boolean parameter.
    Value* edge_arg(Value* v, const Value* param, Builder& b);
    // c when `cond` is `eq c, 0` of a 0/1 value c made in block `here`, else null.
    Value* negated_boolean(Value* cond, const BasicBlock* here) const;

private:
    // The function's primitive and dynamic values (il_lowering_hoist.cpp).
    void analyze_function(const BronzeFunction& fn_ast);
    // Speculation (il_lowering_resume.cpp): a generic function's resume
    // point, a speculated function's leave, and the resume twins of the
    // module's generic functions, cut once every body is lowered.
    bool lower_resume_point(const BronzeInstruction& inst, Builder& b, Function* fn,
                            const std::unordered_map<uint32_t, Value*>& val_map);
    bool lower_leave(const BronzeInstruction& inst, Builder& b, Function* fn,
                     std::unordered_map<uint32_t, Value*>& val_map);
    // An inlined body's failed guard finishing the callee's call: G's twin
    // from a point, its return value the instruction's result.
    bool lower_resume_call(const BronzeInstruction& inst, Builder& b, Function* fn,
                           std::unordered_map<uint32_t, Value*>& val_map);
    // What a leave and a resume.call share: G's twin for `inst` (its
    // `index`), with the state, hidden value included, stored into the leave
    // buffer. Null after reporting when G or the buffer is missing.
    Function* stage_twin_state(const BronzeInstruction& inst, Builder& b, Function* fn,
                               std::unordered_map<uint32_t, Value*>& val_map);
    bool build_resume_twins(Module& mod);
    // A leave as a guard that always fails into G's twin (il_lowering_exit.cpp),
    // when G returns S's type: leave_target answers that G, else null.
    const Function* leave_target(const BronzeInstruction& inst, const Function& fn) const;
    bool lower_leave_call(const BronzeInstruction& inst, Builder& b, Function* fn,
                          std::unordered_map<uint32_t, Value*>& val_map);
    // Once the twins exist: each guard into one passes every state value as
    // the twin reads it (a tagged value's bits, a double boxed), converted
    // just ahead of the guard.
    bool match_function_twin_state_types(Function& fn);
    bool match_twin_state_types(Module& mod);
    // The call just built (the tail of b's block) goes through `callee`'s
    // entry cell when `callee` can retire (il_abi.h entry_cell_name).
    void through_entry_cell(Builder& b, const std::string& callee);
    // Each retirable S's retired entry: S's signature, calls G.
    void build_retired_entries(Module& mod);
    // Reports `what` at `inst` and fails the lowering (false).
    bool inst_error(const BronzeInstruction& inst, const std::string& what);
    bool lower_literal_instruction(const BronzeInstruction& inst, Builder& b,
                                   std::unordered_map<uint32_t, Value*>& val_map, Value*& res_val);
    // The speculated function's low-level forms (il_lowering_spec.cpp & il_lowering_spec_shape.cpp).
    bool lower_spec_instruction(const BronzeInstruction& inst, Builder& b,
                                std::unordered_map<uint32_t, Value*>& val_map, Value*& res_val);
    Value* load_shape_slot_keys_table(Builder& b, Value* shape, const char* tag);
    bool lower_shape_has_own(const BronzeInstruction& inst, Builder& b, Value* shape, Value*& res_val);
    bool lower_shape_lacks(const BronzeInstruction& inst, Builder& b, Value* obj, Value* shape, Value*& res_val);
    bool lower_math_fn(const BronzeInstruction& inst, Builder& b, const std::vector<Value*>& opd,
                       Value*& res_val);
    // The IL type of each of the current function's values, built on first
    // ask (a resume point's and a leave's state words follow it).
    const std::unordered_map<uint32_t, BronzeType>& il_types();
    std::unordered_map<uint32_t, BronzeType> il_types_;
    bool il_types_built_ = false;
    // A speculated function's leave buffer (an alloca.tagged in its entry,
    // as wide as its widest leave's state), or null.
    Value* leave_state_ = nullptr;
    uint32_t leave_state_words_ = 0;
    std::unordered_set<uint32_t> primitive_value_ids_;
    Value* coro_frame_val_ = nullptr;
    uint32_t coro_suspend_count_ = 0;
    // AST function `i`'s body, and its `__wrapper_` (a no-op for a function
    // that has none).
    // `target`, when given, is the Function to build into: the entry is
    // renamed after the module is lowered (BrassBackend), so a body built
    // again cannot find it by its lowering name.
    bool lower_body(size_t i, Module& mod, Function* target = nullptr);
    bool lower_wrapper(size_t i, Module& mod);
    // An image's interpreted cold function (TranslatorOptions::interpreted):
    // its stub, in place of its body (il_lowering_cold.cpp).
    bool build_interpreted_stub(size_t i, Module& mod);
    // Whether AST function `i` is built up front even with lazy bodies.
    bool must_lower_eagerly(size_t i) const;
    // The bodies the module's provider builds (the lazy functions, and an
    // entry built up front in its own arena): AST index, whether it is the
    // wrapper, and what its first build took. brass may release a body once
    // its code exists and ask for it again (Module::release_bodies), and
    // the body built again must be the first one.
    // BRONZE_MIR_REBUILD_CHECK=1 keeps each first build's text and fails a
    // build again that differs from it.
    struct LazyBody {
        size_t index = 0;
        bool wrapper = false;
        // Set: the body of a shared operation, and neither of the above.
        SharedOp shared = SharedOp::Count;
        bool built = false;
        std::string first_text;
    };
    std::unordered_map<const Function*, LazyBody> lazy_bodies_;
    // Builds `fn`'s body (entry `lazy` of lazy_bodies_), first or again.
    bool build_provided_body(Function& fn, LazyBody& lazy);
    // Shared operations (il_lowering_shared.cpp): their functions made lazy
    // ones, and one's body.
    void declare_shared_ops(Module& mod);
    bool build_shared_body(Function& fn, SharedOp op);
    // Returns per-block loop class: 0 = not in a loop, 1 = in a large loop
    // SCC (outline with SharedOps), 2 = in a small loop SCC (keep inline).
    std::vector<uint8_t> compute_blocks_in_loop(const BronzeFunction& fn_ast) const;
    // The address of slow-site word `index`, a shared operation's its own.
    // `armed` tells the harvest that the word is counted.
    Value* slow_word(Builder& b, uint32_t index, bool armed);
    // Whether the entry can live in its own arena and be released: one
    // starting or suspending no coroutine (brass lowers those once, over the
    // module as it starts).
    bool entry_rebuildable(size_t i) const;
    // Per AST function: its MIR name, empty for a duplicate not defined.
    std::vector<std::string> resolved_names_;
    // What each wrapper's arity and closure-ness come from (CreateFunc
    // sites anywhere in the module).
    std::unordered_map<std::string, uint32_t> callee_param_counts_;
    std::unordered_set<std::string> closure_functions_;
    bool lower_function(const BronzeFunction& fn_ast, Module& mod, const std::string& fn_name,
                        Function* target = nullptr);
    bool emit_wrapper(const BronzeFunction& fn_ast, Module& mod, const std::string& fn_name, uint32_t declared_param_count, bool is_closure = false);
    bool lower_instruction(const BronzeInstruction& inst_ast, Builder& b, Function* fn,
                           std::unordered_map<uint32_t, Value*>& val_map,
                           const std::unordered_map<uint32_t, BasicBlock*>& block_map,
                           uint32_t handler_id = UINT32_MAX,
                           uint32_t block_id = 0,
                           uint32_t* cont_counter = nullptr);

    // Exception edges (il_lowering_eh.cpp). A handler block is entered with
    // the thrown value as its one parameter, which its `exc.take` reads.
    // Every call a protected block makes becomes an `invoke` whose unwind
    // edge goes to a pad (`landing_pad` then a branch to the handler); a
    // call anywhere else is a plain call, and a throw it raises leaves the
    // function through the unwinder, so the path that does not throw
    // carries nothing.
    void add_handler_params(const BronzeFunction& fn_ast, Builder& b,
                            const std::unordered_map<uint32_t, BasicBlock*>& block_map);
    // The MIR blocks lowered from IL block `handler_id`'s protected region
    // since `first_new_block` (the index into fn->blocks() before the IL
    // block was lowered), with the IL block's own MIR block.
    void note_protected_blocks(Function* fn, BasicBlock* il_bb, size_t first_new_block, uint32_t handler_id);
    // Rewrites the noted blocks' calls into invokes; run once per function
    // after every block is lowered.
    void route_exception_edges(Builder& b, const std::unordered_map<uint32_t, BasicBlock*>& block_map);
    // The handler block's exception parameter, or null for a block that is
    // no handler.
    Value* handler_exception(uint32_t block_id) const;
    std::unordered_map<uint32_t, Value*> handler_exc_;
    std::vector<std::pair<BasicBlock*, uint32_t>> protected_blocks_;
    bool in_protected_block_ = false;
    bool cur_fn_has_resume_points_ = false;

    TranslatorOptions options_;
    DiagnosticReporter* diag_ = nullptr;
    PropertyLoweringHelper prop_lowering_;
    AllocLoweringHelper alloc_lowering_;
    uint32_t current_file_id_ = 0;
    // The debug-context file id of each BronzeModuleAST::source_files entry.
    std::vector<uint32_t> source_file_ids_;
    // The function's inline scopes (BronzeFunction::inline_scopes) as the
    // module's debug context numbers them: what an instruction's debug
    // location carries as its inlined-at id (il_lowering_loc.cpp).
    std::vector<uint32_t> inline_scope_ids_;
    std::vector<std::vector<uint32_t>> precomputed_inline_scopes_;
    bool lower_functions_parallel(const BronzeModuleAST& ast, Module& mod,
                                  const std::vector<size_t>* subset = nullptr);
    void init_worker_from(const IlLowering& parent, const BronzeModuleAST& ast);
    void record_inline_scopes(const BronzeFunction& fn_ast, Module& mod);
    // Sets `b`'s location to the instruction's: its own line in its own file.
    void apply_inst_loc(Builder& b, const BronzeInstruction& inst);
    bool has_error_ = false;
    const BronzeModuleAST* current_ast_ = nullptr;
    // The same AST, writable, when its deferred bodies are filled in on
    // first need (TranslatorOptions::deferred_body; translate_bronze_ast_lazy).
    BronzeModuleAST* deferred_ast_ = nullptr;
    BronzeModuleAST* consumable_ast_ = nullptr;
    size_t current_fn_idx_ = 0;
    std::unordered_map<size_t, std::unordered_map<std::string, std::string>> caller_to_callee_map_;
    std::unordered_map<size_t, std::unordered_map<std::string, std::vector<std::string>>> caller_create_func_targets_;
    std::unordered_map<std::string, size_t> create_func_counter_;
    std::unordered_set<uint32_t> module_env_regs_;
    // The IL ids of the current function's dynamic values (held tagged).
    std::unordered_set<uint32_t> current_fn_dynamic_ids_;
    // Current IL block's cache of lazy-initialized shape->slot_keys tables
    // (inherited along the IL dominator tree, excluding exception handlers).
    std::unordered_map<Value*, Value*> current_slot_keys_;
    Value* argv_block_ = nullptr;
    uint32_t argv_block_words_ = 0;
    // The function's per-thread module-data delta, computed at its entry;
    // null before the entry computed it.
    Value* current_module_delta_ = nullptr;
    Value* current_module_env_addr_ = nullptr;
    BasicBlock* current_module_env_block_ = nullptr;
    Value* load_module_delta(Builder& b);
    // The stack-limit check the function was given at entry (pinned-register
    // mode), kept so a body that turned out to call nothing can drop it.
    BasicBlock* stack_check_entry_bb_ = nullptr;
    BasicBlock* stack_check_overflow_bb_ = nullptr;
    BasicBlock* stack_check_body_bb_ = nullptr;
    Instruction* stack_check_first_inst_ = nullptr;
    struct ExternalSig {
        Type return_type = Type::void_type();
        std::vector<Type> param_types;
    };
    std::unordered_map<std::string, ExternalSig> external_signatures_;
    std::unordered_set<const Value*> boolean_values_;
    std::unordered_set<const Value*> interned_string_values_;
    // The function's Boolean block parameters: i32 words every edge passes a
    // 0 or 1 (edge_arg), so a branch on one tests it as it is.
    std::unordered_set<const Value*> zero_one_params_;
    bool use_shared_ops_ = false;
};

} // namespace il2mir
