#include "wasm/compile/jit.h"

#include "wasm/rt/helpers.h"

#include <brass/core/diagnostics.hpp>
#include <brass/mir/pass_pipeline.hpp>
#include <brass/mir/verifier.hpp>

#include <stdexcept>
#include <string>
#include <unordered_map>

namespace bronze::wasm {

namespace {

// The passes that pay for code already optimized by the compiler that wrote the
// module: common values across the bounds checks, invariants out of loops, and
// cleaning up. Nothing that copies code or changes a float result.
brass::PassPipelineOptions passes() {
    brass::PassPipelineOptions options;
    options.enable_loop_unswitch = false;
    options.enable_jump_threading = false;
    options.enable_wbe = false;
    options.enable_float_rem_inline = false;
    options.enable_topology_opt = false;
    options.enable_hotloop_opt = false;
    options.loop.enable_unroll = false;
    options.loop.enable_f64_demote = false;
    options.loop.enable_slp = false;
    options.loop.enable_vectorize = false;
    options.loop.enable_fp_reassociation = false;
    options.loop.enable_fma = false;
    return options;
}

void check(const brass::Module& ir) {
    brass::DiagnosticReporter reporter;
    if (!brass::verify_module(ir, &reporter)) throw std::runtime_error("invalid IR: " + reporter.format_all());
}

}  // namespace

std::unique_ptr<brass::codegen::JitExecutionEngine> loadIr(brass::Module& ir, bool verify) {
    static const brass::codegen::JitExecutionEngine::SharedSymbols symbols = [] {
        auto table = std::make_shared<std::unordered_map<std::string, void*>>();
        for (const Helper& helper : runtimeHelpers()) table->emplace(helper.name, helper.address);
        return table;
    }();
    if (verify) check(ir);
    brass::run_pass_pipeline(ir, passes());
    if (verify) check(ir);
    auto engine = std::make_unique<brass::codegen::JitExecutionEngine>();
    engine->set_shared_symbols(symbols);
    if (!engine->compile_and_load(ir)) throw std::runtime_error("code generation failed");
    return engine;
}

}  // namespace bronze::wasm
