// Parallel eager function body & wrapper lowering for IlLowering::lower_module.
//
// Each worker thread constructs a lightweight IlLowering sharing the module's
// read-only Phase-1 tables and lowers assigned functions inside
// brass::FunctionWorkScope (which directs mod.arena() and mod.string_pool() to
// each Function's own arena/pool). Debug inline scopes are pre-interned in
// module order before workers start so mod.debug_context() is never mutated
// concurrently.

#include "il_abi.h"
#include "il_lowering.h"

#include <brass/core/parallel_for.hpp>

#include <atomic>
#include <thread>
#include <vector>

namespace il2mir {

void IlLowering::init_worker_from(const IlLowering& parent, const BronzeModuleAST& ast) {
    current_ast_ = &ast;
    current_file_id_ = parent.current_file_id_;
    source_file_ids_ = parent.source_file_ids_;
    precomputed_inline_scopes_ = parent.precomputed_inline_scopes_;
    resolved_names_ = parent.resolved_names_;
    callee_param_counts_ = parent.callee_param_counts_;
    closure_functions_ = parent.closure_functions_;
    caller_to_callee_map_ = parent.caller_to_callee_map_;
    caller_create_func_targets_ = parent.caller_create_func_targets_;
    external_signatures_ = parent.external_signatures_;

    prop_lowering_.set_key_map_sym(module_sym("__bronze_key_map"));
    prop_lowering_.set_module_sym_fn([this](const char* base) { return module_sym(base); });
    prop_lowering_.set_ic_table(module_sym("__bronze_ic_table"), options_.ic_site_count);
    prop_lowering_.set_elem_cells(&options_.elem_cell_sites,
                                  [this](Builder& b) { return module_data_addr(b, std::string(kElemCellsSymbol)); });
    if (options_.per_thread_module_data) {
        prop_lowering_.set_module_delta_fn([this](Builder& b) { return module_delta(b); });
    }
}

bool IlLowering::lower_functions_parallel(const BronzeModuleAST& ast, Module& mod,
                                          const std::vector<size_t>* subset) {
    // 1. Pre-record inline scopes serially in deterministic module order so
    //    workers never mutate mod.debug_context().
    precomputed_inline_scopes_.clear();
    precomputed_inline_scopes_.resize(ast.functions.size());
    auto precompute_scope = [&](size_t i) {
        if (resolved_names_[i].empty()) return;
        const BronzeFunction& fn_ast = ast.functions[i];
        if (fn_ast.blocks.empty() && !fn_ast.body_deferred) return;
        if (options_.companion && !options_.is_interpreted(i)) return;
        if (!options_.companion && options_.is_interpreted(i)) return;
        if (fn_ast.inline_scopes.empty()) return;
        auto& ids = precomputed_inline_scopes_[i];
        ids.reserve(fn_ast.inline_scopes.size());
        for (const BronzeFunction::InlineScope& scope : fn_ast.inline_scopes) {
            const uint32_t parent =
                scope.parent != 0 && scope.parent <= ids.size() ? ids[scope.parent - 1] : 0;
            const uint32_t fileId =
                scope.file < source_file_ids_.size() ? source_file_ids_[scope.file] : current_file_id_;
            ids.push_back(mod.debug_context().record_inlined_scope(
                scope.callee, DebugLoc(fileId, scope.line, scope.column, parent), parent));
        }
    };
    if (subset) {
        for (size_t i : *subset) precompute_scope(i);
    } else {
        for (size_t i = 0; i < ast.functions.size(); ++i) precompute_scope(i);
    }

    // 2. Collect work items and block weights (heaviest-first scheduling).
    std::vector<size_t> fn_indices;
    std::vector<size_t> weights;
    size_t total_blocks = 0;
    auto add_item = [&](size_t i) {
        if (resolved_names_[i].empty()) return;
        if (ast.functions[i].blocks.empty() && !ast.functions[i].body_deferred) return;
        if (options_.companion && !options_.is_interpreted(i)) return;
        fn_indices.push_back(i);
        const size_t w = ast.functions[i].blocks.size() + 1;
        weights.push_back(w);
        total_blocks += w;
    };
    if (subset) {
        fn_indices.reserve(subset->size());
        weights.reserve(subset->size());
        for (size_t i : *subset) add_item(i);
    } else {
        fn_indices.reserve(ast.functions.size());
        weights.reserve(ast.functions.size());
        for (size_t i = 0; i < ast.functions.size(); ++i) add_item(i);
    }

    const size_t threads = brass::threads_for_work(options_.build_threads, fn_indices.size(), total_blocks, 256);
    if (threads <= 1) {
        for (size_t i : fn_indices) {
            if (!options_.companion && options_.is_interpreted(i)) {
                if (!build_interpreted_stub(i, mod) || !lower_wrapper(i, mod)) return false;
            } else {
                if (!lower_body(i, mod) || (!options_.companion && !lower_wrapper(i, mod))) return false;
            }
        }
        return true;
    }

    const std::vector<size_t> order = brass::heaviest_first(weights);
    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    std::vector<DiagnosticReporter> worker_diags(threads);

    auto run_worker = [&](size_t tid) {
        IlLowering worker(options_, &worker_diags[tid]);
        worker.init_worker_from(*this, ast);
        for (;;) {
            if (options_.cancelled()) failed.store(true, std::memory_order_relaxed);
            if (failed.load(std::memory_order_relaxed)) return;
            const size_t pos = next.fetch_add(1, std::memory_order_relaxed);
            if (pos >= order.size()) return;
            const size_t i = fn_indices[order[pos]];
            const std::string& fn_name = resolved_names_[i];
            Function* fn = mod.get_function(fn_name);
            if (!fn) {
                failed.store(true, std::memory_order_relaxed);
                return;
            }
            bool ok = true;
            if (!options_.companion && options_.is_interpreted(i)) {
                brass::FunctionWorkScope scope(*fn);
                ok = worker.build_interpreted_stub(i, mod);
            } else {
                brass::FunctionWorkScope scope(*fn);
                ok = worker.lower_body(i, mod, fn);
            }
            if (ok && !options_.companion) {
                if (Function* wfn = mod.get_function("__wrapper_" + fn_name)) {
                    brass::FunctionWorkScope wscope(*wfn);
                    ok = worker.lower_wrapper(i, mod);
                }
            }
            if (!ok || worker.has_error_) {
                failed.store(true, std::memory_order_relaxed);
                return;
            }
        }
    };

    std::vector<std::thread> pool;
    pool.reserve(threads - 1);
    for (size_t t = 1; t < threads; ++t) {
        pool.emplace_back([&, t, background = brass::thread_is_background()] {
            if (background) brass::make_thread_background();
            run_worker(t);
        });
    }
    run_worker(0);
    for (auto& th : pool) th.join();

    if (failed.load(std::memory_order_relaxed)) {
        if (diag_) {
            for (const auto& wd : worker_diags) {
                for (const auto& d : wd.diagnostics()) {
                    if (d.severity == DiagnosticSeverity::Error) diag_->error(d.message);
                    else if (d.severity == DiagnosticSeverity::Warning) diag_->warning(d.message);
                }
            }
        }
        has_error_ = true;
        return false;
    }
    return true;
}

}  // namespace il2mir
