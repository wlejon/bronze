#pragma once

#include <brass/codegen/kernel_jit.hpp>
#include <brass/mir/module.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace bronze::autodiff {

enum class JsParamKind : uint8_t {
    ScalarF64,
    Float64Array,
    Float32Array,
    Int32,
};

struct JsAdOptions {
    /// Parameter kinds matching the JS function's formal parameters.
    /// When empty, every parameter defaults to ScalarF64.
    std::vector<JsParamKind> paramKinds;
    /// Maximum runtime loop iterations for flat VJP taping.
    uint32_t maxLoopIters = 1024;
    /// When >= 2, enables online Revolve binomial checkpointing for dynamic loops.
    uint32_t checkpointSlots = 0;
    /// Local replay segment length for Revolve checkpointing.
    uint32_t checkpointSegLen = 16;
    /// Guard singular derivative denominators (`sqrt`, `pow`, `abs`, `log`, `asin`, `acos`).
    bool nanSafe = true;
    /// Synthesize and JIT-compile exact 2nd-order HVP (`build_hvp`).
    bool compileHvp = false;
    /// Run Brass's formal symbolic + SMT verifier on the synthesized JVP/VJP pair.
    bool verify = false;
    /// Export SMT-LIB2 duality query when `verify` is true.
    bool exportSmt2 = false;
};

struct JsAdCertificate {
    bool ok = false;
    bool dualityProven = false;
    bool nanSafe = false;
    bool raceFree = false;
    uint32_t queriesProven = 0;
    std::string dualityMethod;
    std::string nanMethod;
    std::string smt2;
    std::string diagnostic;
};

/// Native-JIT compiled differentiable JavaScript function backed by Brass MIR AD.
/// Uniform ABI handles arbitrary parameter counts and any mix of scalar `number`,
/// `Float64Array`, `Float32Array`, and `Int32` arguments.
struct CompiledJsAd {
    bool ok = false;
    std::string error;

    std::vector<std::string> paramNames;
    std::vector<JsParamKind> paramKinds;
    std::vector<size_t> activeParamIndices;

    size_t loopCount = 0;
    size_t revolveLoopsCheckpointed = 0;
    size_t tapeAllocaBytes = 0;
    size_t prunedDeadInsts = 0;
    JsAdCertificate certificate;

    std::unique_ptr<brass::Module> module;
    std::unique_ptr<brass::codegen::KernelJit> jit;
    brass::codegen::KernelFunction primalThunk;
    brass::codegen::KernelFunction jvpThunk;
    brass::codegen::KernelFunction vjpThunk;
    brass::codegen::KernelFunction hvpThunk;

    /// Evaluates primal `f(args...) -> double`.
    /// `args`: raw uint64_t slot per param (bit_cast<uint64_t>(double), pointer, or int32).
    /// `lens`: element length for each param (used by TypedArray `.length`).
    double evalPrimal(const uint64_t* args, const int32_t* lens) const;

    /// Evaluates forward-mode tangent `J(args) * tangents -> double`.
    double evalJvp(const uint64_t* args, const int32_t* lens, const uint64_t* tangents) const;

    /// Evaluates reverse-mode `J^T(args) * seed`, accumulating into `gradPtrs[k]`
    /// (for active param `k`: `double*` for ScalarF64/Float64Array, `float*` for Float32Array).
    void evalVjp(const uint64_t* args, const int32_t* lens, double seed, void* const* gradPtrs) const;

    /// Evaluates exact 2nd-order `H(args) * tangents`, writing gradients into `gradPtrs`
    /// and Hessian-vector products into `hvpPtrs` (requires `opts.compileHvp = true`).
    void evalHvp(const uint64_t* args, const int32_t* lens, const uint64_t* tangents,
                 void* const* gradPtrs, void* const* hvpPtrs) const;
};

/// Parses a numeric JavaScript function (`fn.toString()` or JS source), lowers it
/// directly to unboxed `brass::Module` SSA MIR, synthesizes JVP/VJP/(HVP) via Brass
/// MIR AD, optionally verifies via Brass SMT/algebraic verifier, and JIT-compiles
/// native machine code via `KernelJit`.
std::shared_ptr<CompiledJsAd> compileJsAutodiff(std::string_view jsSource, const JsAdOptions& opts = {});

}  // namespace bronze::autodiff
