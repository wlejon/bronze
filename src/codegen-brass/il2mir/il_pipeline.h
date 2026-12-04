#pragma once

#include "il_translator.h"
#include <brass/mir/pass_pipeline.hpp>

namespace il2mir {

// The optimization pipeline configuration a translation with `options` runs.
PassPipelineOptions pass_pipeline_options(const TranslatorOptions& options);

// Builds the full Bronze MIR optimization pipeline: brass's pass pipeline for
// `options`, with write-barrier elimination last.
brass::Pipeline bronze_optimization_pipeline(const TranslatorOptions& options);

// Runs only the module-scoped pre-pass (`sroa` + leaf `inline_calls`) on `mod`
// and marks the module loop-optimized when deferred post-inline function passes
// will run inside ModuleCompiler.
bool run_bronze_module_prepass(
    brass::Module& mod,
    const TranslatorOptions& options,
    const brass::PassPipelineHooks& hooks = {});

// Builds the function-scoped post-inline MIR pipeline (`sroa 2` through `fp_load`
// plus `wbe`) for ModuleCompiler::set_mir_pipeline, and optionally returns a
// deterministic option tag for per-function cache keying.
brass::Pipeline bronze_post_inline_function_pipeline(
    const TranslatorOptions& options,
    std::string* out_tag = nullptr);

// Runs bronze_optimization_pipeline(options) on `mod`.
bool run_bronze_optimization_pipeline(
    brass::Module& mod,
    const TranslatorOptions& options,
    const brass::PassPipelineHooks& hooks = {});

} // namespace il2mir
