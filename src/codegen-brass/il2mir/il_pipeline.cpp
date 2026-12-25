#include "il_pipeline.h"

#include <brass/mir/pass_catalog.hpp>

namespace il2mir {

PassPipelineOptions pass_pipeline_options(const TranslatorOptions& options) {
    PassPipelineOptions p;
    p.enable_sroa = options.enable_sroa;
    p.enable_inlining = options.enable_inlining;
    p.inliner.only_inline_leaf_functions = options.inline_leaf_only;
    p.enable_gvn = options.enable_gvn;
    p.enable_gvn_pre = options.enable_gvn_pre;
    p.enable_sccp = options.enable_sccp;
    p.enable_guard_elim = options.enable_guard_elim;
    p.enable_smt_guard_elim = options.enable_smt_guard_elim;
    p.enable_superopt = options.enable_superopt;
    p.superopt_max_sat_conflicts = options.superopt_max_sat_conflicts;
    p.superopt_max_func_insts = options.superopt_max_func_insts;
    p.smt_guard_max_func_insts = options.smt_guard_max_func_insts;
    p.enable_cfg_simplify = options.enable_cfg_simplify;
    p.enable_loop_unswitch = options.enable_loop_unswitch;
    p.enable_jump_threading = options.enable_jump_threading;
    p.enable_bce = options.enable_bce;
    p.enable_wbe = options.enable_wbe;
    p.dump_wbe_stats = options.dump_wbe_stats;
    p.dump_range_stats = options.dump_range_stats;
    p.pre_stats = options.pre_stats_collector;
    p.range_stats = options.range_stats_collector;

    LoopOptOptions& l = p.loop;
    l.enable_fp_reassociation = options.allow_fp_reassociation;
    l.enable_f64_demote = options.enable_f64_demote;
    l.enable_vectorize = options.enable_vectorize;
    l.enable_slp = options.enable_slp;
    l.enable_loop_tile = options.enable_loop_tile;
    l.tile_size_i = options.tile_size;
    l.tile_size_j = options.tile_size;
    l.enable_sroa = options.enable_sroa;
    l.enable_gvn = options.enable_gvn;
    l.enable_sccp = options.enable_sccp;
    l.enable_guard_elim = options.enable_guard_elim;
    l.enable_cfg_simplify = options.enable_cfg_simplify;
    l.enable_loop_unswitch = options.enable_loop_unswitch;
    l.enable_jump_threading = options.enable_jump_threading;
    l.enable_trace_layout = options.enable_trace_layout;
    l.enable_allocation_sinking = options.enable_allocation_sinking;
    l.enable_loop_fusion = options.enable_loop_fusion;
    l.enable_loop_distribution = options.enable_loop_distribution;
    l.enable_array_contraction = options.enable_array_contraction;
    l.dump_loop_transform_stats = options.dump_loop_transform_stats;
    l.stats = options.loop_transform_stats_collector;
    l.pea_stats = options.pea_stats_collector;
    l.demote_stats = options.demote_stats_collector;
    l.enable_avx2 = options.enable_avx2;
    l.enable_neon = options.enable_neon;
    l.enable_fma = options.enable_fma;
    l.vector_width = options.vector_width;
    l.dump_fma_stats = options.dump_fma_stats;
    l.fma_stats = options.fma_stats_collector;
    l.enable_parallel_loops = options.enable_parallel_loops;
    l.parallel_threshold = options.parallel_threshold;
    l.parallel_workers = options.parallel_workers;
    l.dump_parallel_stats = options.dump_parallel_stats;
    l.parallel_stats = options.parallel_stats_collector;
    l.enable_bce = options.enable_bce;
    l.dump_range_stats = options.dump_range_stats;
    l.range_stats = options.range_stats_collector;
    return p;
}

brass::Pipeline bronze_optimization_pipeline(const TranslatorOptions& options) {
    PassPipelineOptions base_opts = pass_pipeline_options(options);
    const bool enable_wbe = base_opts.enable_wbe;
    const bool dump_wbe = base_opts.dump_wbe_stats;
    base_opts.enable_wbe = false;

    brass::Pipeline base_pipeline = brass::pass_pipeline(base_opts);
    brass::Pipeline p;
    p.set_marks_loop_optimized(base_pipeline.marks_loop_optimized());
    for (const brass::PassStep& s : base_pipeline.steps()) p.add(s);
    if (enable_wbe) {
        p.add(brass::passes::write_barrier_elim(dump_wbe));
    }
    return p;
}

bool run_bronze_module_prepass(
    brass::Module& mod,
    const TranslatorOptions& options,
    const brass::PassPipelineHooks& hooks) {
    PassPipelineOptions base_opts = pass_pipeline_options(options);
    brass::Pipeline pre;
    if (base_opts.enable_sroa) pre.add(brass::passes::sroa());
    if (base_opts.enable_inlining) {
        if (base_opts.enable_speculative_inlining) pre.add(brass::passes::speculative_devirtualization());
        pre.add(brass::passes::inline_calls(base_opts.inliner));
    }
    brass::PipelineRunOptions run;
    run.threads = options.build_threads;
    run.cancel = options.cancel;
    const bool ok = pre.empty() ? true : brass::run_pipeline(mod, pre, hooks, run).completed;
    if (ok) mod.set_has_loop_optimizations(true);
    return ok;
}

brass::Pipeline bronze_post_inline_function_pipeline(
    const TranslatorOptions& options,
    std::string* out_tag) {
    PassPipelineOptions base_opts = pass_pipeline_options(options);
    const bool enable_wbe = base_opts.enable_wbe;
    const bool dump_wbe = base_opts.dump_wbe_stats;
    base_opts.enable_wbe = false;

    brass::Pipeline full = brass::pass_pipeline(base_opts);
    brass::Pipeline post;
    post.set_marks_loop_optimized(full.marks_loop_optimized());
    // Skip the pre-inline prefix (`sroa`, `speculative_devirt`, `inline`) already
    // executed at module scope by run_bronze_module_prepass.
    bool past_inline = !base_opts.enable_inlining;
    for (const brass::PassStep& s : full.steps()) {
        if (!past_inline) {
            if (s.scope == brass::PassScope::Module) {
                if (s.name == "inline") past_inline = true;
                continue;
            }
            if (s.name == "sroa") continue;
        } else if (s.name == "sroa") {
            continue;
        }
        if (s.scope == brass::PassScope::Module) continue;
        post.add(s);
    }
    if (enable_wbe) {
        post.add(brass::passes::write_barrier_elim(dump_wbe));
    }
    if (out_tag) {
        std::string tag = "bronze.mir.post.v1:";
        for (const brass::PassStep& s : post.steps()) {
            tag += s.name;
            tag.push_back(',');
        }
        tag += "|vw=" + std::to_string(options.vector_width);
        tag += "|avx2=" + std::to_string(options.enable_avx2 ? 1 : 0);
        tag += "|fma=" + std::to_string(options.enable_fma ? 1 : 0);
        tag += "|tile=" + std::to_string(options.tile_size);
        tag += "|sat=" + std::to_string(options.superopt_max_sat_conflicts);
        tag += "|smax=" + std::to_string(options.superopt_max_func_insts);
        tag += "|gmax=" + std::to_string(options.smt_guard_max_func_insts);
        tag += "|reassoc=" + std::to_string(options.allow_fp_reassociation ? 1 : 0);
        *out_tag = std::move(tag);
    }
    return post;
}

bool run_bronze_optimization_pipeline(
    brass::Module& mod,
    const TranslatorOptions& options,
    const brass::PassPipelineHooks& hooks) {
    brass::PipelineRunOptions run;
    run.threads = options.build_threads;
    run.cancel = options.cancel;
    return brass::run_pipeline(mod, bronze_optimization_pipeline(options), hooks, run).completed;
}

} // namespace il2mir
