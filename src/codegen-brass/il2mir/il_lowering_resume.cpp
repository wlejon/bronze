// Leaving a speculated function (il_op.h `resume.point` / `leave`).
//
// A generic function G with resume points gets a RESUME TWIN, brass's
// `G__twin(i32 id, ptr state)` (brass/mir/resume_twin.hpp): G's code with
// each point as an entry, which reads the point's state from `state`, eight
// bytes a value in state order, and runs G from there to its return. A
// speculated function S leaves by calling it: its `leave @G, id, ...` stores
// the state into a buffer of its frame and returns what the twin returns.
// An INLINED speculated body (opt/inline) finishes its call the same way with
// `resume.call @G, id, ...`, which stores the same state into the same buffer
// and calls the same twin, but takes its return value as a value and goes on.
// Nothing of this is in G itself: lowered, each point is a guard that never
// fails (brass's site form, which is what build_resume_twin reads) in front
// of a block of its own, and once the twin is cut from G the guards and their
// resume table go, leaving G a straight branch where each point was.
//
// THE STATE is the point's IL operands, in order, and then the HIDDEN VALUE:
// the module delta (TranslatorOptions::per_thread_module_data), which G's
// lowering computes once at its entry and every per-thread table address
// adds, which the IL does not see. The twin reads only what the state holds,
// so it has to be there on both sides. The argv block (the function's alloca.tagged a call stages its arguments
// in) is not one: it is scratch (fresh_in_twin), so the twin makes its own
// and S's is only as wide as S's calls need.
// Nothing else crosses a resume point: the IC table's address is computed
// per use (il_lowering_hoist.cpp), every look-through of the lowering's
// peepholes stops at the current block (ensure_type, unbox_tagged, the Box
// and Unbox of il_lowering_inst.cpp, lower_to_int32), the 0/1 values noted
// for branch negation are forgotten at each point, a module env read loads
// afresh, the pinned TLS block is a register, and the coroutine frame and a
// handler's exception never meet a point (il/resume_rules.h). brass's verifier
// checks the rest where it runs: a resume target's live-ins must all be in
// its guard's state (verify_guard_resume_state).
//
// The buffer S fills is an alloca.tagged: between S's stores and the twin's
// loads the twin's prologue may service an interrupt and collect, and the
// buffer's dynamic words must move with what they name. So every word is a
// valid Value: a dynamic value's bits, an i32 or a boolean zero-extended (a
// small double to the collector), a double canonicalized (box_f64_bits: any
// NaN reads back as the NaN it is), a raw word (a shape's address, below
// 2^48) as itself.

#include "il_abi.h"
#include "il_lowering.h"
#include "il_lowering_calls.h"
#include "il_lowering_ops.h"

#include <brass/core/parallel_for.hpp>
#include <brass/mir/resume_twin.hpp>

#include <optional>
#include <string>
#include <vector>

namespace il2mir {

const std::unordered_map<uint32_t, BronzeType>& IlLowering::il_types() {
    if (il_types_built_) return il_types_;
    il_types_built_ = true;
    il_types_.clear();
    const BronzeFunction* fn_ast = current_fn_ast();
    if (!fn_ast) return il_types_;
    for (const auto& [id, t] : fn_ast->params) il_types_.emplace(id, t);
    for (const BronzeBlock& blk : fn_ast->blocks) {
        for (const auto& [id, t] : blk.params) il_types_.emplace(id, t);
        for (const BronzeInstruction& inst : blk.instructions) {
            if (inst.result_id != UINT32_MAX) il_types_.emplace(inst.result_id, inst.result_type);
        }
    }
    return il_types_;
}

namespace {

// A thread per this many blocks of the twins finished: below it, starting a
// thread costs more than it saves (brass's own pipeline uses the same).
constexpr size_t kMinTwinBlocksPerThread = 2000;

// Whether `t`, a resume point's state value of IL type `il`, has the MIR type
// a leave's word (store_state_word) reads back as.
bool state_type_matches(BronzeType il, Type t) {
    switch (il) {
        case BronzeType::Dynamic:
        // Tagged, or the raw word of one the lowering knows is a primitive
        // (a box of a number or boolean: no root to keep), which the leave's
        // word holds bit for bit.
        case BronzeType::Unknown: return t.is_tagged() || t == Type::i64();
        case BronzeType::F64: return t == Type::f64();
        case BronzeType::I32: return t == Type::i32();
        case BronzeType::Bool: return t == Type::i32() || t == Type::i8();
        case BronzeType::Ptr: return t == Type::i64();
        case BronzeType::Str: return t == Type::ptr() || t == Type::i64();
        case BronzeType::Void: return false;
    }
    return false;
}

}  // namespace

bool IlLowering::inst_error(const BronzeInstruction& inst, const std::string& what) {
    has_error_ = true;
    if (diag_) diag_->error(SourceLocation("", inst.line, inst.column), "il2mir: " + what);
    return false;
}

bool IlLowering::lower_resume_point(const BronzeInstruction& inst, Builder& b, Function* fn,
                                    const std::unordered_map<uint32_t, Value*>& val_map) {
    const BronzeFunction* fn_ast = current_fn_ast();
    if (fn_ast == nullptr || fn_ast->is_coroutine_body() || coro_frame_val_ != nullptr) {
        return inst_error(inst, "resume.point in a coroutine body");
    }
    const auto id = static_cast<uint32_t>(inst.imm_i64);
    if (fn->get_resume_target(id) != nullptr) {
        return inst_error(inst, "resume.point " + std::to_string(id) + " twice in one function");
    }
    const auto& types = il_types();
    std::vector<Value*> state;
    state.reserve(inst.operands.size() + 2);
    for (uint32_t opd : inst.operands) {
        // The value as held, not read: a dynamic value stays tagged (a root),
        // and the region reads it under this very name.
        const auto it = val_map.find(opd);
        const auto ty = types.find(opd);
        if (it == val_map.end() || it->second == nullptr || ty == types.end()) {
            return inst_error(inst, "resume.point state value %" + std::to_string(opd) + " is not defined here");
        }
        if (!state_type_matches(ty->second, it->second->type())) {
            return inst_error(inst, "resume.point state value %" + std::to_string(opd) +
                                          " is held in a representation a leave does not write");
        }
        state.push_back(it->second);
    }
    // THE HIDDEN VALUE (above).
    if (options_.per_thread_module_data) {
        if (current_module_delta_ == nullptr) return inst_error(inst, "resume.point before the module delta");
        state.push_back(current_module_delta_);
    }

    BasicBlock* cur = b.current_block();
    BasicBlock* cont = b.append_block("resume" + std::to_string(id));
    if (cur->is_cold()) cont->set_cold();
    b.position_at_end(cur);
    Instruction* guard = b.build_guard(b.build_iconst_i32(1), "brass.spec",
                                       Span<Value* const>(state.data(), state.size()));
    guard->set_resume_id(id);
    fn->add_resume_point(id, cont);
    b.build_br(cont);
    b.position_at_end(cont);
    // A 0/1 value noted before the point is not in its state.
    boolean_values_.clear();
    interned_string_values_.clear();
    current_slot_keys_.clear();
    return true;
}

Function* IlLowering::stage_twin_state(const BronzeInstruction& inst, Builder& b, Function* fn,
                                       std::unordered_map<uint32_t, Value*>& val_map) {
    const char* what = inst.op == BronzeOp::Leave ? "leave" : "resume.call";
    if (current_ast_ == nullptr || inst.index >= current_ast_->functions.size() ||
        inst.index >= resolved_names_.size() || resolved_names_[inst.index].empty()) {
        inst_error(inst, std::string(what) + " names no function of the module");
        return nullptr;
    }
    Function* g = fn->parent()->get_function(resolved_names_[inst.index]);
    if (g == nullptr) {
        inst_error(inst, std::string(what) + " names a function with no body");
        return nullptr;
    }
    const size_t words = inst.operands.size() + (options_.per_thread_module_data ? 1 : 0);
    // lower_function sized the buffer for every leave and resume.call.
    if (words > 0 && (leave_state_ == nullptr || words > leave_state_words_)) {
        inst_error(inst, std::string(what) + "'s state does not fit its buffer");
        return nullptr;
    }

    const auto& types = il_types();
    int32_t at = 0;
    auto store_word = [&](Value* word) {
        b.build_store(Type::i64(), leave_state_, at, word);
        at += 8;
    };
    for (uint32_t opd : inst.operands) {
        Value* v = get_val_by_id(opd, b, val_map);
        const auto ty = types.find(opd);
        if (v == nullptr || ty == types.end()) {
            inst_error(inst, std::string(what) + " state value %" + std::to_string(opd) + " is not defined here");
            return nullptr;
        }
        switch (ty->second) {
            case BronzeType::F64:
                store_word(box_f64_bits(b, ensure_type(v, Type::f64(), b)));
                break;
            case BronzeType::I32:
                store_word(b.build_zext_i64(ensure_type(v, Type::i32(), b)));
                break;
            case BronzeType::Bool:
                store_word(b.build_zext_i64(b.build_and(ensure_type(v, Type::i32(), b), b.build_iconst_i32(1))));
                break;
            default:
                store_word(ensure_type(v, Type::i64(), b));
                break;
        }
    }
    if (options_.per_thread_module_data) store_word(module_delta(b));
    return g;
}

// A leave whose G returns another type than S (lower_leave): the state
// stored into the leave buffer, the twin called, its result returned.
bool IlLowering::lower_leave_call(const BronzeInstruction& inst, Builder& b, Function* fn,
                                  std::unordered_map<uint32_t, Value*>& val_map) {
    Function* g = stage_twin_state(inst, b, fn, val_map);
    if (g == nullptr) return false;
    Value* state_ptr = leave_state_ ? leave_state_ : b.build_iconst_i64(0);
    Value* r = b.build_call(brass::resume_twin_name(g->name()), g->return_type(),
                            {b.build_iconst_i32(static_cast<int32_t>(inst.imm_i64)), state_ptr});
    if (fn->return_type().is_void()) {
        b.build_ret_void();
    } else {
        b.build_ret(ensure_type(r, fn->return_type(), b));
    }
    return true;
}

// `resume.call @G, id, state...` (il_op.h): the same twin call a leave makes,
// with the same state words, but its result is an ordinary value of this
// function and control goes on. It sits in an exit block of an inlined body
// (opt/inline), which the leave after it marks cold. A throw out of the twin
// propagates as from any call: to the block's handler, the one the inlined
// call was under, or out of this function when it has none.
bool IlLowering::lower_resume_call(const BronzeInstruction& inst, Builder& b, Function* fn,
                                   std::unordered_map<uint32_t, Value*>& val_map) {
    Function* g = stage_twin_state(inst, b, fn, val_map);
    if (g == nullptr) return false;
    Value* state_ptr = leave_state_ ? leave_state_ : b.build_iconst_i64(0);
    Value* r = b.build_call(brass::resume_twin_name(g->name()), g->return_type(),
                            {b.build_iconst_i32(static_cast<int32_t>(inst.imm_i64)), state_ptr});
    if (inst.result_id != UINT32_MAX) {
        if (g->return_type().is_void()) return inst_error(inst, "resume.call has a result where G returns void");
        set_inst_result(inst.result_id, r, b, val_map);
    }
    return true;
}

// RETIRING S: AOT cannot re-profile, so a speculated function whose guards
// keep failing stops being entered. Its G's twin counts every exit into G's
// retire word (build_resume_twins); once the word has reached
// TranslatorOptions::deopt_retire_after, the twin stores S's retired entry
// (a function of S's signature that calls G and returns what G does) into
// S's entry cell, which every direct call of S and S's wrapper call through
// (`call @S via @cell`, one `call [rip + cell]` as the direct call was). So
// S's own code tests nothing. Copies of S inlined into other functions are
// not covered and keep counting through their resume.calls.
//
// RETIRING S+ TO S (opt/speculate optimistic.h): an exit at an optimistic
// point counts into G's optimistic word instead; once that reaches
// TranslatorOptions::deopt_optimistic_after, the twin copies S's entry cell
// into S+'s, so S+'s calls run S (or G, when S has retired already). G's
// retirement stores the retired entry into both cells.
//
// A cold companion (cold_companion.h) calls S directly: its code is compiled
// in process, out of `call [rip + cell]`'s reach of the image's cells, and S
// computes what the cell's entry computes, as its guards leave to G. Its
// calls of a retired S then run S's code and exits, not the retired entry.
void IlLowering::through_entry_cell(Builder& b, const std::string& callee) {
    if (options_.companion || options_.in_process || options_.deopt_speculated.count(callee) == 0) return;
    Instruction* call = b.current_block()->tail();
    if (call == nullptr || !call->is_call()) return;
    call->set_extra_symbol(b.current_block()->parent()->parent()->string_pool().intern(module_sym(entry_cell_name(callee))));
}

void IlLowering::build_retired_entries(Module& mod) {
    for (const auto& [s_name, g_name] : options_.deopt_speculated) {
        Function* s = mod.get_function(s_name);
        Function* g = mod.get_function(g_name);
        if (s == nullptr || g == nullptr) continue;
        Function* r = mod.create_function(retired_entry_name(s_name), s->return_type(),
                                          Span<const Type>(s->param_types().data(), s->param_types().size()));
        Builder b(mod);
        b.set_function(r);
        BasicBlock* entry = b.append_block("entry");
        std::vector<Value*> params;
        for (const Type& t : s->param_types()) params.push_back(b.add_block_param(entry, t));
        b.position_at_end(entry);
        Value* v = b.build_call(g_name, g->return_type(), Span<Value* const>(params.data(), params.size()));
        if (r->return_type().is_void()) {
            b.build_ret_void();
        } else {
            b.build_ret(ensure_type(v, r->return_type(), b));
        }
    }
}

bool IlLowering::build_resume_twins(Module& mod) {
    build_retired_entries(mod);
    std::vector<Function*> generic;
    for (Function* fn : mod.functions()) {
        if (fn && !fn->resume_points().empty() && !fn->has_coro_frame_layout()) generic.push_back(fn);
    }
    // Nothing of the last lowered function's entry is in a twin: the deopt
    // counters' address loads the delta afresh.
    current_module_delta_ = nullptr;
    current_module_env_addr_ = nullptr;
    current_module_env_block_ = nullptr;
    // Each twin is drafted here, one at a time (a draft adds to the module),
    // and finished below, the twins in parallel (a finish touches only its
    // own twin: brass resume_twin.hpp).
    std::vector<brass::ResumeTwinDraft> drafts;
    std::vector<const Function*> drafted_from;
    for (Function* fn : generic) {
        if (options_.cancelled()) return false;
        std::string why;
        // THE DEOPT COUNTERS (TranslatorOptions::deopt_generic): each entry a
        // failed guard reaches bumps its point's counter and the function's
        // retire word. In the twin only, so S's fast path pays nothing.
        brass::ResumeTwinOptions twin_options;
        const auto meta = options_.deopt_generic.find(std::string(fn->name()));
        if (meta != options_.deopt_generic.end()) {
            const TranslatorOptions::DeoptFunctionMeta& m = meta->second;
            std::vector<std::string> retiring;  // G's speculated functions with a retired entry
            for (const auto& [s_name, g_name] : options_.deopt_speculated) {
                if (g_name == fn->name() && mod.get_function(retired_entry_name(s_name)) != nullptr) {
                    retiring.push_back(s_name);
                }
            }
            std::vector<std::pair<std::string, std::string>> fallbacks;  // (S+, S) of G
            for (const std::string& s : retiring) {
                const auto fb = options_.deopt_fallback.find(s);
                if (fb != options_.deopt_fallback.end()) fallbacks.emplace_back(s, fb->second);
            }
            twin_options.on_exit = [this, &m, retiring, fallbacks](Builder& b, uint32_t id) {
                const auto slot = m.slots.find(id);
                if (slot == m.slots.end()) return;
                Value* base = module_data_addr(b, "__bronze_deopt_counts");
                auto bump = [&](uint32_t word) {
                    const auto at = static_cast<int32_t>(word * 8);
                    Value* n = b.build_add(b.build_load(Type::i64(), base, at), b.build_iconst_i64(1));
                    b.build_store(Type::i64(), base, at, n);
                    return n;
                };
                const bool optimistic = m.optimistic.count(id) != 0;
                Value* exits =
                    bump(optimistic ? options_.deopt_generic_count + options_.deopt_site_count + m.rank : m.rank);
                bump(options_.deopt_generic_count + slot->second);
                if (optimistic ? fallbacks.empty() : retiring.empty()) return;
                // At the limit, retire: a branch, so a thread whose count is
                // below never puts S back.
                const uint64_t limit = optimistic ? options_.deopt_optimistic_after : options_.deopt_retire_after;
                Value* retired = b.build_uge(exits, b.build_iconst_i64(static_cast<int64_t>(limit)));
                BasicBlock* here = b.current_block();
                BasicBlock* retire = b.append_block("retire");
                retire->set_cold();
                BasicBlock* counted = b.append_block("counted");
                b.position_at_end(here);
                b.build_br_if(retired, retire, counted);
                b.position_at_end(retire);
                if (optimistic) {
                    for (const auto& [plus, s] : fallbacks) {
                        Value* to = b.build_load(Type::ptr(), b.build_func_addr(module_sym(entry_cell_name(s))), 0);
                        b.build_store(Type::ptr(), b.build_func_addr(module_sym(entry_cell_name(plus))), 0, to);
                    }
                    b.build_br(counted);
                    b.position_at_end(counted);
                    return;
                }
                for (const std::string& s : retiring) {
                    b.build_store(Type::ptr(), b.build_func_addr(module_sym(entry_cell_name(s))), 0,
                                  b.build_func_addr(retired_entry_name(s)));
                }
                b.build_br(counted);
                b.position_at_end(counted);
            };
        }
        if (!options_.left.empty()) {
            twin_options.on_exit = [this](Builder& b, uint32_t id) {
                b.build_call(options_.left, Type::void_type(),
                             {b.build_func_addr(options_.left_data), b.build_iconst_i32(static_cast<int32_t>(id))});
            };
        }
        std::optional<brass::ResumeTwinDraft> draft =
            brass::draft_resume_twin(*fn, mod, brass::resume_twin_name(fn->name()), twin_options, &why);
        if (!draft) {
            has_error_ = true;
            if (diag_) {
                diag_->error(SourceLocation("", 0, 0),
                             "il2mir: no resume twin for " + std::string(fn->name()) + ": " + why);
            }
            return false;
        }
        // The twin is cut: G's own points are guards that never fail, and go.
        for (BasicBlock* bb : fn->blocks()) {
            if (!bb) continue;
            std::vector<Instruction*> guards;
            for (Instruction* inst : *bb) {
                if (inst && inst->opcode() == Opcode::guard && fn->get_resume_target(inst->resume_id()) != nullptr) {
                    guards.push_back(inst);
                }
            }
            for (Instruction* g : guards) bb->remove_instruction(g);
        }
        std::vector<uint32_t> ids;
        for (const auto& [id, target] : fn->resume_points()) ids.push_back(id);
        for (uint32_t id : ids) fn->remove_resume_point(id);
        drafts.push_back(*draft);
        drafted_from.push_back(fn);
    }
    std::vector<size_t> weights(drafts.size());
    size_t total = 0;
    for (size_t i = 0; i < drafts.size(); ++i) total += weights[i] = drafts[i].twin->block_count() + 1;
    std::vector<std::string> failed(drafts.size());
    std::vector<uint8_t> ok(drafts.size(), 0);
    brass::parallel_for_each(brass::heaviest_first(weights),
                             brass::threads_for_work(options_.build_threads, drafts.size(), total, kMinTwinBlocksPerThread),
                             [&](size_t i) { ok[i] = brass::finish_resume_twin(drafts[i], &failed[i]) ? 1 : 0; });
    for (size_t i = 0; i < drafts.size(); ++i) {
        if (ok[i]) {
            if (drafted_from[i]->is_cold() || aot_fast_compile_enabled()) drafts[i].twin->set_cold(true);
            continue;
        }
        has_error_ = true;
        if (diag_) {
            diag_->error(SourceLocation("", 0, 0),
                         "il2mir: no resume twin for " + std::string(drafted_from[i]->name()) + ": " + failed[i]);
        }
        return false;
    }
    return match_twin_state_types(mod);
}

}  // namespace il2mir
