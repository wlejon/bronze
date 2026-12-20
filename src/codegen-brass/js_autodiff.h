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
    OutFloat64Array,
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
/// Supports both scalar-output (`f: R^n -> R`) and vector-output (`f: R^n -> R^m`
/// via array-literal return `[e0, e1, ...]` or `OutFloat64Array` buffer writes),
/// with arbitrary mixes of scalar `number`, `Float64Array`, `Float32Array`, and `Int32`.
struct CompiledJsAd {
    bool ok = false;
    std::string error;

    std::vector<std::string> paramNames;
    std::vector<JsParamKind> paramKinds;
    std::vector<size_t> activeParamIndices;

    /// True when the JS function returns a vector (`return [e0, ...]`) or writes
    /// an explicit `OutFloat64Array` parameter.
    bool isVectorOutput = false;
    /// Fixed output dimension for array-literal returns (0 for scalar or dynamic OutFloat64Array).
    size_t fixedOutputDim = 0;
    /// Index of the explicit `OutFloat64Array` parameter when used, else SIZE_MAX.
    size_t outParamIndex = static_cast<size_t>(-1);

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

    // ---- Scalar-output evaluation (`!isVectorOutput`) ----

    double evalPrimal(const uint64_t* args, const int32_t* lens) const;
    double evalJvp(const uint64_t* args, const int32_t* lens, const uint64_t* tangents) const;
    void evalVjp(const uint64_t* args, const int32_t* lens, double seed, void* const* gradPtrs) const;
    void evalHvp(const uint64_t* args, const int32_t* lens, const uint64_t* tangents,
                 void* const* gradPtrs, void* const* hvpPtrs) const;

    // ---- Vector-output evaluation (`isVectorOutput`) ----

    /// Evaluates primal `f(args...)`, writing `outDim` doubles into `outBuf`
    /// (for array-literal returns; for `OutFloat64Array`, writes into the passed output param).
    void evalPrimalVec(const uint64_t* args, const int32_t* lens, double* outBuf) const;

    /// Forward-mode vector JVP: writes `dOut = J(args) * tangents` into `dOutBuf`.
    void evalJvpVec(const uint64_t* args, const int32_t* lens, const uint64_t* tangents,
                    double* dOutBuf) const;

    /// Reverse-mode vector VJP: pulls back `cotangentOut` (`outDim` doubles) into `gradPtrs`.
    void evalVjpVec(const uint64_t* args, const int32_t* lens, const double* cotangentOut,
                    void* const* gradPtrs) const;

    // ---- High-level dense Jacobian, Hessian & Batched helpers ----

    /// Computes primal `outVal` (`outDim` doubles) and exact row-major dense Jacobian
    /// `jacOut` (`outDim * totalActiveDim` doubles), automatically choosing forward-mode
    /// JVP when `totalActiveDim <= outDim` and reverse-mode VJP when `outDim < totalActiveDim`.
    /// Works for both scalar (`outDim == 1`) and vector-valued functions.
    void evalJacobian(const uint64_t* args, const int32_t* lens, size_t outDim,
                      std::vector<double>& outVal, std::vector<double>& jacOut) const;

    /// Computes primal scalar value, exact gradient (`totalActiveDim`), and exact dense
    /// symmetric Hessian (`totalActiveDim * totalActiveDim`) via compiled `evalHvp`.
    /// Requires `!isVectorOutput && hvpThunk.is_valid()`.
    double evalHessian(const uint64_t* args, const int32_t* lens,
                       std::vector<double>& gradOut, std::vector<double>& hessOut) const;

    /// Tight zero-marshaling batched evaluation for a single-`Float64Array` scalar function:
    /// evaluates `batchSize` contiguous rows of length `dim` in `inputsFlat`, writing
    /// `valuesOut[batchSize]` and `gradsOut[batchSize * dim]`.
    void evalBatchF64Array(const double* inputsFlat, size_t batchSize, size_t dim,
                           double* valuesOut, double* gradsOut) const;
};

/// Parses a numeric JavaScript function (`fn.toString()` or JS source), lowers it
/// directly to unboxed `brass::Module` SSA MIR, synthesizes JVP/VJP/(HVP) via Brass
/// MIR AD, optionally verifies via Brass SMT/algebraic verifier, and JIT-compiles
/// native machine code via `KernelJit`.
std::shared_ptr<CompiledJsAd> compileJsAutodiff(std::string_view jsSource, const JsAdOptions& opts = {});

}  // namespace bronze::autodiff
