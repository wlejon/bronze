#include "codegen-brass/js_autodiff.h"
#include "ast/ast.h"
#include "codegen-brass/js_autodiff_internal.h"

#include "lex/lexer.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/source.h"

#include <brass/mir/autodiff.hpp>
#include <brass/mir/builder.hpp>
#include <brass/verify/autodiff_verify.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace bronze::autodiff {

namespace {

using namespace bronze::ast;
using namespace bronze::autodiff::detail;

void registerLibmSymbols(brass::codegen::KernelJit& jit) {
    using F1 = double (*)(double);
    using F2 = double (*)(double, double);
    jit.register_external_symbol("sin", reinterpret_cast<void*>(static_cast<F1>(&std::sin)));
    jit.register_external_symbol("cos", reinterpret_cast<void*>(static_cast<F1>(&std::cos)));
    jit.register_external_symbol("tan", reinterpret_cast<void*>(static_cast<F1>(&std::tan)));
    jit.register_external_symbol("asin", reinterpret_cast<void*>(static_cast<F1>(&std::asin)));
    jit.register_external_symbol("acos", reinterpret_cast<void*>(static_cast<F1>(&std::acos)));
    jit.register_external_symbol("atan", reinterpret_cast<void*>(static_cast<F1>(&std::atan)));
    jit.register_external_symbol("atan2", reinterpret_cast<void*>(static_cast<F2>(&std::atan2)));
    jit.register_external_symbol("sinh", reinterpret_cast<void*>(static_cast<F1>(&std::sinh)));
    jit.register_external_symbol("cosh", reinterpret_cast<void*>(static_cast<F1>(&std::cosh)));
    jit.register_external_symbol("tanh", reinterpret_cast<void*>(static_cast<F1>(&std::tanh)));
    jit.register_external_symbol("exp", reinterpret_cast<void*>(static_cast<F1>(&std::exp)));
    jit.register_external_symbol("exp2", reinterpret_cast<void*>(static_cast<F1>(&std::exp2)));
    jit.register_external_symbol("log", reinterpret_cast<void*>(static_cast<F1>(&std::log)));
    jit.register_external_symbol("log2", reinterpret_cast<void*>(static_cast<F1>(&std::log2)));
    jit.register_external_symbol("pow", reinterpret_cast<void*>(static_cast<F2>(&std::pow)));
    jit.register_external_symbol("sqrt", reinterpret_cast<void*>(static_cast<F1>(&std::sqrt)));
    jit.register_external_symbol("fabs", reinterpret_cast<void*>(static_cast<F1>(&std::fabs)));
}

std::vector<brass::Value*> unpackCoreArgs(brass::Builder& b, brass::Value* argsPtr, brass::Value* lensPtr,
                                          const std::vector<JsParamKind>& kinds) {
    std::vector<brass::Value*> out;
    for (size_t i = 0; i < kinds.size(); ++i) {
        const int32_t off = static_cast<int32_t>(i * 8);
        if (kinds[i] == JsParamKind::ScalarF64) {
            out.push_back(b.build_load(brass::Type::f64(), argsPtr, off));
        } else if (kinds[i] == JsParamKind::Int32) {
            out.push_back(b.build_load(brass::Type::i32(), argsPtr, off));
        } else {
            out.push_back(b.build_load(brass::Type::ptr(), argsPtr, off));
            out.push_back(b.build_load(brass::Type::i32(), lensPtr, static_cast<int32_t>(i * 4)));
        }
    }
    return out;
}

size_t computeActiveDims(const CompiledJsAd& ad, const int32_t* lens, std::vector<size_t>& dimPerActive) {
    dimPerActive.clear();
    dimPerActive.reserve(ad.activeParamIndices.size());
    size_t total = 0;
    for (size_t pi : ad.activeParamIndices) {
        size_t d = 1;
        if (ad.paramKinds[pi] == JsParamKind::Float64Array || ad.paramKinds[pi] == JsParamKind::Float32Array) {
            d = static_cast<size_t>(std::max<int32_t>(lens[pi], 0));
        }
        dimPerActive.push_back(d);
        total += d;
    }
    return total;
}

}  // namespace

double CompiledJsAd::evalPrimal(const uint64_t* args, const int32_t* lens) const {
    return primalThunk.as<double (*)(const uint64_t*, const int32_t*)>()(args, lens);
}

double CompiledJsAd::evalJvp(const uint64_t* args, const int32_t* lens, const uint64_t* tangents) const {
    return jvpThunk.as<double (*)(const uint64_t*, const int32_t*, const uint64_t*)>()(args, lens, tangents);
}

void CompiledJsAd::evalVjp(const uint64_t* args, const int32_t* lens, double seed, void* const* gradPtrs) const {
    vjpThunk.as<void (*)(const uint64_t*, const int32_t*, double, void* const*)>()(args, lens, seed, gradPtrs);
}

void CompiledJsAd::evalHvp(const uint64_t* args, const int32_t* lens, const uint64_t* tangents,
                           void* const* gradPtrs, void* const* hvpPtrs) const {
    hvpThunk.as<void (*)(const uint64_t*, const int32_t*, const uint64_t*, void* const*, void* const*)>()(
        args, lens, tangents, gradPtrs, hvpPtrs);
}

void CompiledJsAd::evalPrimalVec(const uint64_t* args, const int32_t* lens, double* outBuf) const {
    primalThunk.as<void (*)(const uint64_t*, const int32_t*, double*)>()(args, lens, outBuf);
}

void CompiledJsAd::evalJvpVec(const uint64_t* args, const int32_t* lens, const uint64_t* tangents,
                              double* dOutBuf) const {
    jvpThunk.as<void (*)(const uint64_t*, const int32_t*, const uint64_t*, double*)>()(args, lens, tangents, dOutBuf);
}

void CompiledJsAd::evalVjpVec(const uint64_t* args, const int32_t* lens, const double* cotangentOut,
                              void* const* gradPtrs) const {
    vjpThunk.as<void (*)(const uint64_t*, const int32_t*, const double*, void* const*)>()(
        args, lens, cotangentOut, gradPtrs);
}

void CompiledJsAd::evalJacobian(const uint64_t* args, const int32_t* lens, size_t outDim,
                                std::vector<double>& outVal, std::vector<double>& jacOut) const {
    std::vector<size_t> activeDims;
    const size_t inDim = computeActiveDims(*this, lens, activeDims);
    const size_t M = isVectorOutput ? (fixedOutputDim > 0 ? fixedOutputDim : outDim) : 1;
    outVal.assign(M, 0.0);
    jacOut.assign(M * inDim, 0.0);

    if (!isVectorOutput) {
        outVal[0] = evalPrimal(args, lens);
        if (inDim == 0) return;
        std::vector<double> scalarG(activeParamIndices.size(), 0.0);
        std::vector<std::vector<double>> f64G(activeParamIndices.size());
        std::vector<std::vector<float>> f32G(activeParamIndices.size());
        std::vector<void*> ptrs(activeParamIndices.size(), nullptr);
        for (size_t k = 0; k < activeParamIndices.size(); ++k) {
            const JsParamKind kind = paramKinds[activeParamIndices[k]];
            if (kind == JsParamKind::ScalarF64) ptrs[k] = &scalarG[k];
            else if (kind == JsParamKind::Float64Array) { f64G[k].assign(activeDims[k], 0.0); ptrs[k] = f64G[k].data(); }
            else if (kind == JsParamKind::Float32Array) { f32G[k].assign(activeDims[k], 0.0f); ptrs[k] = f32G[k].data(); }
        }
        evalVjp(args, lens, 1.0, ptrs.data());
        size_t col = 0;
        for (size_t k = 0; k < activeParamIndices.size(); ++k) {
            const JsParamKind kind = paramKinds[activeParamIndices[k]];
            if (kind == JsParamKind::ScalarF64) jacOut[col++] = scalarG[k];
            else if (kind == JsParamKind::Float64Array) { for (double g : f64G[k]) jacOut[col++] = g; }
            else if (kind == JsParamKind::Float32Array) { for (float g : f32G[k]) jacOut[col++] = static_cast<double>(g); }
        }
        return;
    }

    evalPrimalVec(args, lens, outVal.data());
    if (inDim == 0 || M == 0) return;

    if (inDim <= M) {
        // Forward-mode JVP: one pass per active input column j
        std::vector<uint64_t> tanSlots(activeParamIndices.size(), 0);
        std::vector<std::vector<double>> f64Tan(activeParamIndices.size());
        std::vector<std::vector<float>> f32Tan(activeParamIndices.size());
        for (size_t k = 0; k < activeParamIndices.size(); ++k) {
            const JsParamKind kind = paramKinds[activeParamIndices[k]];
            if (kind == JsParamKind::Float64Array) {
                f64Tan[k].assign(activeDims[k], 0.0);
                tanSlots[k] = reinterpret_cast<uint64_t>(f64Tan[k].data());
            } else if (kind == JsParamKind::Float32Array) {
                f32Tan[k].assign(activeDims[k], 0.0f);
                tanSlots[k] = reinterpret_cast<uint64_t>(f32Tan[k].data());
            }
        }
        std::vector<double> dOut(M, 0.0);
        size_t col = 0;
        for (size_t k = 0; k < activeParamIndices.size(); ++k) {
            const JsParamKind kind = paramKinds[activeParamIndices[k]];
            for (size_t j = 0; j < activeDims[k]; ++j, ++col) {
                if (kind == JsParamKind::ScalarF64) tanSlots[k] = std::bit_cast<uint64_t>(1.0);
                else if (kind == JsParamKind::Float64Array) f64Tan[k][j] = 1.0;
                else if (kind == JsParamKind::Float32Array) f32Tan[k][j] = 1.0f;

                std::fill(dOut.begin(), dOut.end(), 0.0);
                evalJvpVec(args, lens, tanSlots.data(), dOut.data());
                for (size_t r = 0; r < M; ++r) jacOut[r * inDim + col] = dOut[r];

                if (kind == JsParamKind::ScalarF64) tanSlots[k] = 0;
                else if (kind == JsParamKind::Float64Array) f64Tan[k][j] = 0.0;
                else if (kind == JsParamKind::Float32Array) f32Tan[k][j] = 0.0f;
            }
        }
    } else {
        // Reverse-mode VJP: one pass per output row r
        std::vector<double> cot(M, 0.0);
        std::vector<double> scalarG(activeParamIndices.size(), 0.0);
        std::vector<std::vector<double>> f64G(activeParamIndices.size());
        std::vector<std::vector<float>> f32G(activeParamIndices.size());
        std::vector<void*> ptrs(activeParamIndices.size(), nullptr);
        for (size_t k = 0; k < activeParamIndices.size(); ++k) {
            const JsParamKind kind = paramKinds[activeParamIndices[k]];
            if (kind == JsParamKind::ScalarF64) ptrs[k] = &scalarG[k];
            else if (kind == JsParamKind::Float64Array) { f64G[k].assign(activeDims[k], 0.0); ptrs[k] = f64G[k].data(); }
            else if (kind == JsParamKind::Float32Array) { f32G[k].assign(activeDims[k], 0.0f); ptrs[k] = f32G[k].data(); }
        }
        for (size_t r = 0; r < M; ++r) {
            cot[r] = 1.0;
            std::fill(scalarG.begin(), scalarG.end(), 0.0);
            for (auto& v : f64G) std::fill(v.begin(), v.end(), 0.0);
            for (auto& v : f32G) std::fill(v.begin(), v.end(), 0.0f);
            evalVjpVec(args, lens, cot.data(), ptrs.data());
            size_t col = 0;
            for (size_t k = 0; k < activeParamIndices.size(); ++k) {
                const JsParamKind kind = paramKinds[activeParamIndices[k]];
                if (kind == JsParamKind::ScalarF64) jacOut[r * inDim + col++] = scalarG[k];
                else if (kind == JsParamKind::Float64Array) { for (double g : f64G[k]) jacOut[r * inDim + col++] = g; }
                else if (kind == JsParamKind::Float32Array) { for (float g : f32G[k]) jacOut[r * inDim + col++] = static_cast<double>(g); }
            }
            cot[r] = 0.0;
        }
    }
}

double CompiledJsAd::evalHessian(const uint64_t* args, const int32_t* lens,
                                 std::vector<double>& gradOut, std::vector<double>& hessOut) const {
    const double val = evalPrimal(args, lens);
    std::vector<size_t> activeDims;
    const size_t D = computeActiveDims(*this, lens, activeDims);
    gradOut.assign(D, 0.0);
    hessOut.assign(D * D, 0.0);
    if (D == 0 || !hvpThunk.is_valid()) return val;

    std::vector<uint64_t> tanSlots(activeParamIndices.size(), 0);
    std::vector<std::vector<double>> f64Tan(activeParamIndices.size());
    std::vector<std::vector<float>> f32Tan(activeParamIndices.size());
    std::vector<double> scalarG(activeParamIndices.size(), 0.0), scalarH(activeParamIndices.size(), 0.0);
    std::vector<std::vector<double>> f64G(activeParamIndices.size()), f64H(activeParamIndices.size());
    std::vector<std::vector<float>> f32G(activeParamIndices.size()), f32H(activeParamIndices.size());
    std::vector<void*> gPtrs(activeParamIndices.size(), nullptr), hPtrs(activeParamIndices.size(), nullptr);
    for (size_t k = 0; k < activeParamIndices.size(); ++k) {
        const JsParamKind kind = paramKinds[activeParamIndices[k]];
        if (kind == JsParamKind::ScalarF64) {
            gPtrs[k] = &scalarG[k];
            hPtrs[k] = &scalarH[k];
        } else if (kind == JsParamKind::Float64Array) {
            f64Tan[k].assign(activeDims[k], 0.0);
            tanSlots[k] = reinterpret_cast<uint64_t>(f64Tan[k].data());
            f64G[k].assign(activeDims[k], 0.0);
            f64H[k].assign(activeDims[k], 0.0);
            gPtrs[k] = f64G[k].data();
            hPtrs[k] = f64H[k].data();
        } else if (kind == JsParamKind::Float32Array) {
            f32Tan[k].assign(activeDims[k], 0.0f);
            tanSlots[k] = reinterpret_cast<uint64_t>(f32Tan[k].data());
            f32G[k].assign(activeDims[k], 0.0f);
            f32H[k].assign(activeDims[k], 0.0f);
            gPtrs[k] = f32G[k].data();
            hPtrs[k] = f32H[k].data();
        }
    }

    // Compute exact gradient once via evalVjp (covers single-scalar hvpCore return case too)
    evalVjp(args, lens, 1.0, gPtrs.data());
    {
        size_t idx = 0;
        for (size_t k = 0; k < activeParamIndices.size(); ++k) {
            const JsParamKind kind = paramKinds[activeParamIndices[k]];
            if (kind == JsParamKind::ScalarF64) gradOut[idx++] = scalarG[k];
            else if (kind == JsParamKind::Float64Array) { for (double g : f64G[k]) gradOut[idx++] = g; }
            else if (kind == JsParamKind::Float32Array) { for (float g : f32G[k]) gradOut[idx++] = static_cast<double>(g); }
        }
    }

    size_t col = 0;
    for (size_t k = 0; k < activeParamIndices.size(); ++k) {
        const JsParamKind kind = paramKinds[activeParamIndices[k]];
        for (size_t j = 0; j < activeDims[k]; ++j, ++col) {
            if (kind == JsParamKind::ScalarF64) tanSlots[k] = std::bit_cast<uint64_t>(1.0);
            else if (kind == JsParamKind::Float64Array) f64Tan[k][j] = 1.0;
            else if (kind == JsParamKind::Float32Array) f32Tan[k][j] = 1.0f;

            std::fill(scalarG.begin(), scalarG.end(), 0.0);
            std::fill(scalarH.begin(), scalarH.end(), 0.0);
            for (auto& v : f64G) std::fill(v.begin(), v.end(), 0.0);
            for (auto& v : f64H) std::fill(v.begin(), v.end(), 0.0);
            for (auto& v : f32G) std::fill(v.begin(), v.end(), 0.0f);
            for (auto& v : f32H) std::fill(v.begin(), v.end(), 0.0f);

            evalHvp(args, lens, tanSlots.data(), gPtrs.data(), hPtrs.data());
            size_t row = 0;
            for (size_t rk = 0; rk < activeParamIndices.size(); ++rk) {
                const JsParamKind rkind = paramKinds[activeParamIndices[rk]];
                if (rkind == JsParamKind::ScalarF64) hessOut[row++ * D + col] = scalarH[rk];
                else if (rkind == JsParamKind::Float64Array) { for (double h : f64H[rk]) hessOut[row++ * D + col] = h; }
                else if (rkind == JsParamKind::Float32Array) { for (float h : f32H[rk]) hessOut[row++ * D + col] = static_cast<double>(h); }
            }

            if (kind == JsParamKind::ScalarF64) tanSlots[k] = 0;
            else if (kind == JsParamKind::Float64Array) f64Tan[k][j] = 0.0;
            else if (kind == JsParamKind::Float32Array) f32Tan[k][j] = 0.0f;
        }
    }
    return val;
}

void CompiledJsAd::evalBatchF64Array(const double* inputsFlat, size_t batchSize, size_t dim,
                                     double* valuesOut, double* gradsOut) const {
    auto pFn = primalThunk.as<double (*)(const uint64_t*, const int32_t*)>();
    auto vFn = vjpThunk.as<void (*)(const uint64_t*, const int32_t*, double, void* const*)>();
    const int32_t len = static_cast<int32_t>(dim);
    std::memset(gradsOut, 0, batchSize * dim * sizeof(double));
    for (size_t b = 0; b < batchSize; ++b) {
        const uint64_t argSlot = reinterpret_cast<uint64_t>(inputsFlat + b * dim);
        void* gPtr = gradsOut + b * dim;
        valuesOut[b] = pFn(&argSlot, &len);
        vFn(&argSlot, &len, 1.0, &gPtr);
    }
}

std::shared_ptr<CompiledJsAd> compileJsAutodiff(std::string_view jsSource, const JsAdOptions& opts) {
    auto res = std::make_shared<CompiledJsAd>();

    const std::string wrapped = "const __ad_fn = (" + std::string(jsSource) + ");";
    SourceBuffer buf("<bro.ad>", wrapped);
    DiagnosticSink diags;
    Lexer lexer(buf, diags);
    auto tokens = lexer.lex();
    if (diags.hasErrors()) {
        res->error = "bro.ad: lex error in JS function source";
        return res;
    }
    Parser parser(std::move(tokens), diags);
    auto astMod = parser.parseModule("<bro.ad>", true);
    if (!astMod || diags.hasErrors() || astMod->body.empty()) {
        res->error = "bro.ad: parse error in JS function source";
        return res;
    }

    const FunctionExpr* fnExpr = nullptr;
    if (auto* vd = ast::exactAs<const VarDecl*>(astMod->body[0].get())) {
        fnExpr = ast::exactAs<const FunctionExpr*>(vd->init.get());
    }
    if (!fnExpr) {
        res->error = "bro.ad: expected a JavaScript function or arrow function";
        return res;
    }

    std::string retErr;
    const size_t arrayRetDim = detectArrayLiteralReturnDim(fnExpr->body, retErr);
    if (!retErr.empty()) {
        res->error = retErr;
        return res;
    }

    const size_t nParams = fnExpr->params.size();
    res->paramNames.reserve(nParams);
    res->paramKinds.reserve(nParams);
    for (size_t i = 0; i < nParams; ++i) {
        if (fnExpr->params[i].name.empty()) {
            res->error = "bro.ad: destructuring parameters are not supported";
            return res;
        }
        res->paramNames.push_back(fnExpr->params[i].name);
        const JsParamKind pk = i < opts.paramKinds.size() ? opts.paramKinds[i] : JsParamKind::ScalarF64;
        res->paramKinds.push_back(pk);
        if (pk == JsParamKind::OutFloat64Array) {
            if (res->outParamIndex != static_cast<size_t>(-1)) {
                res->error = "bro.ad: at most one 'out:f64[]' parameter is supported";
                return res;
            }
            res->outParamIndex = i;
        }
    }

    if (arrayRetDim > 0 && res->outParamIndex != static_cast<size_t>(-1)) {
        res->error = "bro.ad: cannot combine array-literal return with 'out:f64[]' parameter";
        return res;
    }
    res->fixedOutputDim = arrayRetDim;
    res->isVectorOutput = (arrayRetDim > 0 || res->outParamIndex != static_cast<size_t>(-1));

    res->module = std::make_unique<brass::Module>("bronze_js_ad");
    brass::Module& mod = *res->module;

    std::vector<brass::Type> coreParamTypes;
    std::vector<size_t> activeCoreIndices;
    std::vector<size_t> outputCoreIndices;
    for (size_t i = 0; i < nParams; ++i) {
        const size_t coreIdx = coreParamTypes.size();
        if (res->paramKinds[i] == JsParamKind::ScalarF64) {
            coreParamTypes.push_back(brass::Type::f64());
            activeCoreIndices.push_back(coreIdx);
            res->activeParamIndices.push_back(i);
        } else if (res->paramKinds[i] == JsParamKind::Int32) {
            coreParamTypes.push_back(brass::Type::i32());
        } else if (res->paramKinds[i] == JsParamKind::OutFloat64Array) {
            coreParamTypes.push_back(brass::Type::ptr());
            coreParamTypes.push_back(brass::Type::i32());
            outputCoreIndices.push_back(coreIdx);
        } else {
            coreParamTypes.push_back(brass::Type::ptr());
            coreParamTypes.push_back(brass::Type::i32());
            activeCoreIndices.push_back(coreIdx);
            res->activeParamIndices.push_back(i);
        }
    }
    const bool hasHiddenOut = (arrayRetDim > 0);
    if (hasHiddenOut) {
        outputCoreIndices.push_back(coreParamTypes.size());
        coreParamTypes.push_back(brass::Type::ptr());
    }

    const brass::Type retType = res->isVectorOutput ? brass::Type::void_type() : brass::Type::f64();
    brass::Function* primalFn = mod.create_function("js_primal", retType, coreParamTypes);
    JsMirLowerer lowerer(mod);
    lowerer.b.set_function(primalFn);
    brass::BasicBlock* entry = lowerer.b.append_block("entry");
    for (size_t i = 0; i < nParams; ++i) {
        const std::string& nm = res->paramNames[i];
        if (res->paramKinds[i] == JsParamKind::ScalarF64) {
            lowerer.env[nm] = lowerer.b.add_block_param(entry, brass::Type::f64());
        } else if (res->paramKinds[i] == JsParamKind::Int32) {
            lowerer.env[nm] = lowerer.b.add_block_param(entry, brass::Type::i32());
        } else {
            lowerer.env[nm] = lowerer.b.add_block_param(entry, brass::Type::ptr());
            lowerer.arrayLens[nm] = lowerer.b.add_block_param(entry, brass::Type::i32());
            lowerer.arrayKinds[nm] = res->paramKinds[i];
        }
    }
    if (hasHiddenOut) {
        lowerer.hiddenOutPtr = lowerer.b.add_block_param(entry, brass::Type::ptr());
        lowerer.expectedVecOutDim = arrayRetDim;
    }
    lowerer.b.position_at_end(entry);
    lowerer.lowerStmts(fnExpr->body);
    if (!lowerer.error.empty()) {
        res->error = lowerer.error;
        return res;
    }
    if (!lowerer.terminated) {
        if (res->isVectorOutput) lowerer.b.build_ret_void();
        else lowerer.b.build_ret(lowerer.b.build_fconst_f64(0.0));
    }
    primalFn->rebuild_cfg_predecessors();

    brass::AdConfig adCfg;
    adCfg.active_params = activeCoreIndices;
    adCfg.output_ptr_params = outputCoreIndices;
    adCfg.max_loop_tape_iters = std::max<uint32_t>(opts.maxLoopIters, 1u);
    adCfg.checkpoint_slots = opts.checkpointSlots;
    adCfg.checkpoint_segment_len = std::max<uint32_t>(opts.checkpointSegLen, 1u);
    adCfg.nan_safe_guards = opts.nanSafe;
    adCfg.return_single_grad = false;
    adCfg.prune_dead_primal = true;

    brass::AdResult jvpRes = brass::build_jvp(mod, *primalFn, adCfg);
    if (!jvpRes.ok) {
        res->error = "bro.ad JVP failed: " + jvpRes.diagnostic;
        return res;
    }
    brass::AdResult vjpRes = brass::build_vjp(mod, *primalFn, adCfg);
    if (!vjpRes.ok) {
        res->error = "bro.ad VJP failed: " + vjpRes.diagnostic;
        return res;
    }

    res->loopCount = vjpRes.loop_count;
    res->revolveLoopsCheckpointed = vjpRes.revolve_loops_checkpointed;
    res->tapeAllocaBytes = vjpRes.tape_alloca_bytes;
    res->prunedDeadInsts = vjpRes.pruned_dead_insts + jvpRes.pruned_dead_insts;

    if (opts.verify && !res->isVectorOutput) {
        brass::verify::AdVerifyOptions vopts;
        vopts.export_smt2 = opts.exportSmt2;
        auto cert = brass::verify::verify_autodiff(*primalFn, jvpRes.diff_fn, vjpRes.diff_fn, adCfg, vopts);
        res->certificate.ok = cert.all_proven() && !cert.has_counterexample();
        res->certificate.dualityProven = (cert.duality == brass::verify::AdCheckStatus::Proven);
        res->certificate.nanSafe = (cert.nan_safe == brass::verify::AdCheckStatus::Proven);
        res->certificate.raceFree = (cert.race_free == brass::verify::AdCheckStatus::Proven);
        res->certificate.queriesProven = cert.queries_proven;
        res->certificate.dualityMethod = cert.duality_method;
        res->certificate.nanMethod = cert.nan_method;
        res->certificate.smt2 = cert.smt2_duality;
        if (!cert.counterexamples.empty()) {
            res->certificate.diagnostic = cert.counterexamples[0].property + ": " + cert.counterexamples[0].detail;
        }
    }

    brass::Function* hvpCore = nullptr;
    if (opts.compileHvp && !res->isVectorOutput) {
        brass::AdConfig hvpCfg = adCfg;
        hvpCfg.return_single_grad = false;
        brass::AdResult hvpRes = brass::build_hvp(mod, *primalFn, hvpCfg);
        if (!hvpRes.ok) {
            res->error = "bro.ad HVP failed: " + hvpRes.diagnostic;
            return res;
        }
        hvpCore = hvpRes.diff_fn;
    }

    // Synthesize uniform C-ABI thunks.
    brass::Builder tb(mod);
    if (!res->isVectorOutput) {
        brass::Function* pThunk = mod.create_function("__ad_primal_thunk", brass::Type::f64(),
                                                      {brass::Type::ptr(), brass::Type::ptr()});
        tb.set_function(pThunk);
        {
            brass::BasicBlock* e = tb.append_block("entry");
            brass::Value* aPtr = tb.add_block_param(e, brass::Type::ptr());
            brass::Value* lPtr = tb.add_block_param(e, brass::Type::ptr());
            tb.position_at_end(e);
            auto cargs = unpackCoreArgs(tb, aPtr, lPtr, res->paramKinds);
            tb.build_ret(tb.build_call(primalFn->name(), brass::Type::f64(), cargs));
        }
        pThunk->rebuild_cfg_predecessors();

        brass::Function* jThunk = mod.create_function("__ad_jvp_thunk", brass::Type::f64(),
                                                      {brass::Type::ptr(), brass::Type::ptr(), brass::Type::ptr()});
        tb.set_function(jThunk);
        {
            brass::BasicBlock* e = tb.append_block("entry");
            brass::Value* aPtr = tb.add_block_param(e, brass::Type::ptr());
            brass::Value* lPtr = tb.add_block_param(e, brass::Type::ptr());
            brass::Value* tPtr = tb.add_block_param(e, brass::Type::ptr());
            tb.position_at_end(e);
            auto cargs = unpackCoreArgs(tb, aPtr, lPtr, res->paramKinds);
            for (size_t k = 0; k < res->activeParamIndices.size(); ++k) {
                const size_t pi = res->activeParamIndices[k];
                const int32_t off = static_cast<int32_t>(k * 8);
                cargs.push_back(res->paramKinds[pi] == JsParamKind::ScalarF64
                                    ? tb.build_load(brass::Type::f64(), tPtr, off)
                                    : tb.build_load(brass::Type::ptr(), tPtr, off));
            }
            tb.build_ret(tb.build_call(jvpRes.diff_fn->name(), brass::Type::f64(), cargs));
        }
        jThunk->rebuild_cfg_predecessors();

        brass::Function* vThunk = mod.create_function(
            "__ad_vjp_thunk", brass::Type::void_type(),
            {brass::Type::ptr(), brass::Type::ptr(), brass::Type::f64(), brass::Type::ptr()});
        tb.set_function(vThunk);
        {
            brass::BasicBlock* e = tb.append_block("entry");
            brass::Value* aPtr = tb.add_block_param(e, brass::Type::ptr());
            brass::Value* lPtr = tb.add_block_param(e, brass::Type::ptr());
            brass::Value* seed = tb.add_block_param(e, brass::Type::f64());
            brass::Value* gPtrs = tb.add_block_param(e, brass::Type::ptr());
            tb.position_at_end(e);
            auto cargs = unpackCoreArgs(tb, aPtr, lPtr, res->paramKinds);
            cargs.push_back(seed);
            for (size_t k = 0; k < res->activeParamIndices.size(); ++k) {
                cargs.push_back(tb.build_load(brass::Type::ptr(), gPtrs, static_cast<int32_t>(k * 8)));
            }
            tb.build_call(vjpRes.diff_fn->name(), brass::Type::void_type(), cargs);
            tb.build_ret_void();
        }
        vThunk->rebuild_cfg_predecessors();
    } else {
        // Vector-output thunks:
        // 1. __ad_primal_thunk(ptr args, ptr lens, ptr outBuf) -> void
        brass::Function* pThunk = mod.create_function("__ad_primal_thunk", brass::Type::void_type(),
                                                      {brass::Type::ptr(), brass::Type::ptr(), brass::Type::ptr()});
        tb.set_function(pThunk);
        {
            brass::BasicBlock* e = tb.append_block("entry");
            brass::Value* aPtr = tb.add_block_param(e, brass::Type::ptr());
            brass::Value* lPtr = tb.add_block_param(e, brass::Type::ptr());
            brass::Value* outBuf = tb.add_block_param(e, brass::Type::ptr());
            tb.position_at_end(e);
            auto cargs = unpackCoreArgs(tb, aPtr, lPtr, res->paramKinds);
            if (hasHiddenOut) cargs.push_back(outBuf);
            tb.build_call(primalFn->name(), brass::Type::void_type(), cargs);
            tb.build_ret_void();
        }
        pThunk->rebuild_cfg_predecessors();

        // 2. __ad_jvp_thunk(ptr args, ptr lens, ptr tangents, ptr dOutBuf) -> void
        brass::Function* jThunk = mod.create_function(
            "__ad_jvp_thunk", brass::Type::void_type(),
            {brass::Type::ptr(), brass::Type::ptr(), brass::Type::ptr(), brass::Type::ptr()});
        tb.set_function(jThunk);
        {
            brass::BasicBlock* e = tb.append_block("entry");
            brass::Value* aPtr = tb.add_block_param(e, brass::Type::ptr());
            brass::Value* lPtr = tb.add_block_param(e, brass::Type::ptr());
            brass::Value* tPtr = tb.add_block_param(e, brass::Type::ptr());
            brass::Value* dOutBuf = tb.add_block_param(e, brass::Type::ptr());
            tb.position_at_end(e);
            auto cargs = unpackCoreArgs(tb, aPtr, lPtr, res->paramKinds);
            if (hasHiddenOut) {
                brass::Value* scratchOut = tb.build_alloca(static_cast<uint32_t>(arrayRetDim * 8), 8);
                cargs.push_back(scratchOut);
            }
            // Tangent args for active_params, then tangent arg for output_ptr_param
            for (size_t k = 0; k < res->activeParamIndices.size(); ++k) {
                const size_t pi = res->activeParamIndices[k];
                const int32_t off = static_cast<int32_t>(k * 8);
                cargs.push_back(res->paramKinds[pi] == JsParamKind::ScalarF64
                                    ? tb.build_load(brass::Type::f64(), tPtr, off)
                                    : tb.build_load(brass::Type::ptr(), tPtr, off));
            }
            cargs.push_back(dOutBuf);
            tb.build_call(jvpRes.diff_fn->name(), brass::Type::void_type(), cargs);
            tb.build_ret_void();
        }
        jThunk->rebuild_cfg_predecessors();

        // 3. __ad_vjp_thunk(ptr args, ptr lens, ptr cotOutBuf, ptr gradPtrs) -> void
        brass::Function* vThunk = mod.create_function(
            "__ad_vjp_thunk", brass::Type::void_type(),
            {brass::Type::ptr(), brass::Type::ptr(), brass::Type::ptr(), brass::Type::ptr()});
        tb.set_function(vThunk);
        {
            brass::BasicBlock* e = tb.append_block("entry");
            brass::Value* aPtr = tb.add_block_param(e, brass::Type::ptr());
            brass::Value* lPtr = tb.add_block_param(e, brass::Type::ptr());
            brass::Value* cotOut = tb.add_block_param(e, brass::Type::ptr());
            brass::Value* gPtrs = tb.add_block_param(e, brass::Type::ptr());
            tb.position_at_end(e);
            auto cargs = unpackCoreArgs(tb, aPtr, lPtr, res->paramKinds);
            if (hasHiddenOut) {
                // Scratch stack buffer for primal __out writes during forward pass inside VJP
                brass::Value* scratchOut = tb.build_alloca(static_cast<uint32_t>(arrayRetDim * 8), 8);
                cargs.push_back(scratchOut);
            }
            for (size_t k = 0; k < res->activeParamIndices.size(); ++k) {
                cargs.push_back(tb.build_load(brass::Type::ptr(), gPtrs, static_cast<int32_t>(k * 8)));
            }
            cargs.push_back(cotOut);
            tb.build_call(vjpRes.diff_fn->name(), brass::Type::void_type(), cargs);
            tb.build_ret_void();
        }
        vThunk->rebuild_cfg_predecessors();
    }

    brass::Function* hThunk = nullptr;
    if (hvpCore) {
        hThunk = mod.create_function(
            "__ad_hvp_thunk", brass::Type::void_type(),
            {brass::Type::ptr(), brass::Type::ptr(), brass::Type::ptr(), brass::Type::ptr(), brass::Type::ptr()});
        tb.set_function(hThunk);
        brass::BasicBlock* e = tb.append_block("entry");
        brass::Value* aPtr = tb.add_block_param(e, brass::Type::ptr());
        brass::Value* lPtr = tb.add_block_param(e, brass::Type::ptr());
        brass::Value* tPtr = tb.add_block_param(e, brass::Type::ptr());
        brass::Value* gPtrs = tb.add_block_param(e, brass::Type::ptr());
        brass::Value* hPtrs = tb.add_block_param(e, brass::Type::ptr());
        tb.position_at_end(e);
        auto cargs = unpackCoreArgs(tb, aPtr, lPtr, res->paramKinds);
        cargs.push_back(tb.build_fconst_f64(1.0));
        if (hvpCore->return_type() == brass::Type::f64()) {
            cargs.push_back(tb.build_load(brass::Type::f64(), tPtr, 0));
            brass::Value* hv = tb.build_call(hvpCore->name(), brass::Type::f64(), cargs);
            brass::Value* hp0 = tb.build_load(brass::Type::ptr(), hPtrs, 0);
            tb.build_store(brass::Type::f64(), hp0, 0, hv);
        } else {
            for (size_t k = 0; k < res->activeParamIndices.size(); ++k) {
                cargs.push_back(tb.build_load(brass::Type::ptr(), gPtrs, static_cast<int32_t>(k * 8)));
            }
            for (size_t k = 0; k < res->activeParamIndices.size(); ++k) {
                const size_t pi = res->activeParamIndices[k];
                const int32_t off = static_cast<int32_t>(k * 8);
                cargs.push_back(res->paramKinds[pi] == JsParamKind::ScalarF64
                                    ? tb.build_load(brass::Type::f64(), tPtr, off)
                                    : tb.build_load(brass::Type::ptr(), tPtr, off));
            }
            for (size_t k = 0; k < res->activeParamIndices.size(); ++k) {
                cargs.push_back(tb.build_load(brass::Type::ptr(), hPtrs, static_cast<int32_t>(k * 8)));
            }
            tb.build_call(hvpCore->name(), brass::Type::void_type(), cargs);
        }
        tb.build_ret_void();
        hThunk->rebuild_cfg_predecessors();
    }

    res->jit = std::make_unique<brass::codegen::KernelJit>();
    registerLibmSymbols(*res->jit);
    res->primalThunk = res->jit->compile(mod, "__ad_primal_thunk");
    res->jvpThunk = res->jit->compile(mod, "__ad_jvp_thunk");
    res->vjpThunk = res->jit->compile(mod, "__ad_vjp_thunk");
    if (hThunk) res->hvpThunk = res->jit->compile(mod, "__ad_hvp_thunk");

    if (!res->primalThunk.is_valid() || !res->jvpThunk.is_valid() || !res->vjpThunk.is_valid() ||
        (hThunk && !res->hvpThunk.is_valid())) {
        res->error = "bro.ad: KernelJit compilation failed";
        return res;
    }

    res->ok = true;
    return res;
}

}  // namespace bronze::autodiff
