#include "check/solve_fn.h"
#include "check/solve_fn_internal.h"

#include <chrono>
#include <cstring>
#include <string>
#include <vector>

#include <brass/verify/bv_icp_float.hpp>
#include <brass/verify/bv_incremental.hpp>
#include <brass/verify/bv_maxsmt.hpp>
#include <verify/bv_solver.hpp>

namespace bronze::check {

namespace {

using brass::verify::BVIncrementalSolver;
using brass::verify::BVNodeId;
using brass::verify::BVOp;
using brass::verify::MaxSmtResult;
using brass::verify::SoftConstraint;
using brass::verify::SolveOutcome;

void populateSolvedArgs(const PreparedSolverContext& prep,
                        const std::vector<uint64_t>& model,
                        SolveResult& result) {
    auto readScalar = [&](uint32_t vi) -> int64_t {
        uint64_t raw = (vi < model.size()) ? model[vi] : 0ULL;
        if (prep.use64Bit) return static_cast<int64_t>(raw);
        return static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(raw)));
    };
    result.args.resize(prep.numParams, 0);
    for (uint32_t i = 0; i < prep.numParams; ++i) {
        uint32_t vi = prep.scalarVarIdx[i];
        if (vi != UINT32_MAX) {
            result.args[i] = readScalar(vi);
            result.modelMap[prep.paramNames[i]] = result.args[i];
        } else {
            auto it = prep.arrayVarIndices.find(prep.paramNames[i]);
            if (it != prep.arrayVarIndices.end()) {
                std::vector<int64_t> arrVals;
                arrVals.reserve(it->second.size());
                for (uint32_t evi : it->second) arrVals.push_back(readScalar(evi));
                result.arrayModels[prep.paramNames[i]] = std::move(arrVals);
            }
        }
    }
    result.returnValue = static_cast<int64_t>(prep.ctx.eval_concrete(prep.retNode, model));
}

}  // namespace

SolveResult solveJsFunctionExtended(std::string_view fnSource, const SolveOptions& opts) {
    auto t0 = std::chrono::steady_clock::now();
    SolveResult result;

    PreparedSolverContext prep;
    std::string errMsg;
    if (!prepareSolverContext(fnSource, opts, prep, errMsg)) {
        result.status = SolveStatus::Error;
        result.error = std::move(errMsg);
        return result;
    }
    result.paramNames = prep.paramNames;

    // 1. Continuous float mode (via Float ICP)
    if (opts.floatParams) {
        brass::verify::FloatIcpOptions fopts;
        fopts.default_lo = opts.floatMin;
        fopts.default_hi = opts.floatMax;
        fopts.timeout_ms = opts.timeoutMs;
        SolveOutcome fpRes = brass::verify::solve_fp_icp(prep.ctx, prep.goalCond, fopts);
        auto t1 = std::chrono::steady_clock::now();
        result.solveTimeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

        if (fpRes.status == SolveOutcome::Unsat) {
            result.status = SolveStatus::Unsat;
            return result;
        }
        if (fpRes.status != SolveOutcome::Sat) {
            result.status = SolveStatus::Unknown;
            result.error = "Float ICP solver returned UNKNOWN";
            return result;
        }

        result.status = SolveStatus::Sat;
        result.hasFloatArgs = true;
        result.floatArgs.resize(prep.numParams, 0.0);
        for (uint32_t i = 0; i < prep.numParams; ++i) {
            uint32_t vi = prep.scalarVarIdx[i];
            if (vi != UINT32_MAX && vi < fpRes.model.size()) {
                double d = 0.0;
                std::memcpy(&d, &fpRes.model[vi], sizeof(d));
                result.floatArgs[i] = d;
            }
        }
        uint64_t retBits = prep.ctx.eval_concrete(prep.retNode, fpRes.model);
        if (prep.ctx.width(prep.retNode) == 1) {
            result.floatReturnValue = (retBits != 0) ? 1.0 : 0.0;
        } else {
            std::memcpy(&result.floatReturnValue, &retBits, sizeof(result.floatReturnValue));
        }
        return result;
    }

    BVNodeId zero64 = prep.ctx.make_const(0, 64);

    // Lower named hard constraints (for unsat-core reporting)
    std::vector<std::pair<BVNodeId, uint32_t>> hardTracked;
    std::vector<std::string> hardLabels;
    hardTracked.push_back({prep.goalCond, 0u});
    hardLabels.push_back("__main__");

    for (size_t i = 0; i < opts.namedConstraints.size(); ++i) {
        const auto& [label, src] = opts.namedConstraints[i];
        BVNodeId cRet = 0;
        if (!lowerExtraPredicate(prep, src, "named_constraint.js", cRet, errMsg)) {
            result.status = SolveStatus::Error;
            result.error = std::move(errMsg);
            return result;
        }
        BVNodeId cCond = prep.ctx.make_binary(BVOp::Ne, cRet, zero64, 1);
        uint32_t tag = static_cast<uint32_t>(hardTracked.size());
        hardTracked.push_back({cCond, tag});
        hardLabels.push_back(label.empty() ? ("constraint_" + std::to_string(i)) : label);
    }

    // Lower optional custom objective expression
    bool hasObjective = !opts.minimizeExprSource.empty() || !opts.maximizeExprSource.empty();
    bool minimizeObj = !opts.minimizeExprSource.empty();
    BVNodeId objNode = 0;
    if (hasObjective) {
        const std::string& objSrc = minimizeObj ? opts.minimizeExprSource : opts.maximizeExprSource;
        if (!lowerExtraPredicate(prep, objSrc, "objective_expr.js", objNode, errMsg)) {
            result.status = SolveStatus::Error;
            result.error = std::move(errMsg);
            return result;
        }
    }

    // 2. Weighted MaxSMT when soft constraints are provided
    if (!opts.softConstraints.empty()) {
        std::vector<SoftConstraint> softSpecs;
        std::vector<std::string> softLabels;
        softSpecs.reserve(opts.softConstraints.size());
        softLabels.reserve(opts.softConstraints.size());
        for (size_t i = 0; i < opts.softConstraints.size(); ++i) {
            const auto& sc = opts.softConstraints[i];
            BVNodeId sRet = 0;
            if (!lowerExtraPredicate(prep, sc.fnSource, "soft_constraint.js", sRet, errMsg)) {
                result.status = SolveStatus::Error;
                result.error = std::move(errMsg);
                return result;
            }
            BVNodeId sCond = prep.ctx.make_binary(BVOp::Ne, sRet, zero64, 1);
            softSpecs.push_back({sCond, sc.weight == 0 ? 1ULL : sc.weight, static_cast<uint32_t>(i)});
            softLabels.push_back(sc.label.empty() ? ("soft_" + std::to_string(i)) : sc.label);
        }

        MaxSmtResult mres = brass::verify::solve_maxsmt(
            prep.ctx, hardTracked, softSpecs, opts.maxConflicts, opts.timeoutMs);
        auto t1 = std::chrono::steady_clock::now();
        result.solveTimeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

        if (mres.status == SolveOutcome::Unsat) {
            result.status = SolveStatus::Unsat;
            bool mainNonTrivial = !(prep.ctx.nodes()[prep.goalCond].op == BVOp::Const &&
                                    prep.ctx.nodes()[prep.goalCond].imm == 1ULL);
            for (uint32_t tag : mres.hard_unsat_core) {
                if (tag < hardLabels.size() && (tag > 0 || mainNonTrivial)) {
                    result.unsatCore.push_back(hardLabels[tag]);
                }
            }
            return result;
        }
        if (mres.status != SolveOutcome::Sat) {
            result.status = SolveStatus::Unknown;
            result.error = "MaxSMT solver returned UNKNOWN";
            return result;
        }

        result.status = SolveStatus::Sat;
        result.optimal = mres.optimal;
        result.softCost = mres.total_cost;
        for (uint32_t t : mres.satisfied_tags) {
            if (t < softLabels.size()) result.satisfiedSoft.push_back(softLabels[t]);
        }
        for (uint32_t t : mres.violated_tags) {
            if (t < softLabels.size()) result.violatedSoft.push_back(softLabels[t]);
        }
        if (mres.model.size() < prep.ctx.vars().size()) mres.model.resize(prep.ctx.vars().size(), 0);
        populateSolvedArgs(prep, mres.model, result);
        if (hasObjective) {
            result.hasObjectiveValue = true;
            result.objectiveValue = static_cast<int64_t>(prep.ctx.eval_concrete(objNode, mres.model));
        }
        return result;
    }

    // 3. Tracked hard constraints and/or custom objective optimization
    BVIncrementalSolver inc(prep.ctx);
    std::vector<uint32_t> activeTags;
    activeTags.reserve(hardTracked.size());
    for (const auto& [hc, tag] : hardTracked) {
        inc.add_tracked_assertion(hc, tag);
        activeTags.push_back(tag);
    }

    auto trackedRes = inc.solve_tracked(activeTags, opts.maxConflicts, opts.timeoutMs);
    if (trackedRes.status == SolveOutcome::Unsat) {
        auto t1 = std::chrono::steady_clock::now();
        result.solveTimeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        result.status = SolveStatus::Unsat;
        bool mainNonTrivial = !(prep.ctx.nodes()[prep.goalCond].op == BVOp::Const &&
                                prep.ctx.nodes()[prep.goalCond].imm == 1ULL);
        for (uint32_t tag : trackedRes.unsat_core_tags) {
            if (tag < hardLabels.size() && (tag > 0 || mainNonTrivial)) {
                result.unsatCore.push_back(hardLabels[tag]);
            }
        }
        return result;
    }
    if (trackedRes.status != SolveOutcome::Sat) {
        auto t1 = std::chrono::steady_clock::now();
        result.solveTimeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        result.status = SolveStatus::Unknown;
        result.error = "SMT solver returned UNKNOWN";
        return result;
    }

    std::vector<uint64_t> model = std::move(trackedRes.model);
    if (hasObjective) {
        for (const auto& [hc, tag] : hardTracked) {
            (void)tag;
            inc.assert_true(hc);
        }
        int64_t optVal = 0;
        auto optRes = inc.optimize(
            objNode, minimizeObj, !opts.isUnsigned, opts.maxConflicts, opts.timeoutMs, &optVal);
        if (optRes.status == SolveOutcome::Sat) {
            model = std::move(optRes.model);
            result.hasObjectiveValue = true;
            result.objectiveValue = optVal;
            result.optimal = optRes.optimal;
        }
    }

    auto t1 = std::chrono::steady_clock::now();
    result.solveTimeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    result.status = SolveStatus::Sat;
    if (model.size() < prep.ctx.vars().size()) model.resize(prep.ctx.vars().size(), 0);
    populateSolvedArgs(prep, model, result);
    return result;
}

std::string exportJsFunctionSmt2(std::string_view fnSource,
                                 const SolveOptions& opts,
                                 std::string* errOut) {
    PreparedSolverContext prep;
    std::string errMsg;
    if (!prepareSolverContext(fnSource, opts, prep, errMsg)) {
        if (errOut) *errOut = errMsg;
        return {};
    }
    return prep.ctx.export_smt2(prep.goalCond, "bro.solve.toSmt2");
}

}  // namespace bronze::check
