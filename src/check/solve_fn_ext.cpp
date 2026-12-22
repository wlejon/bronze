#include "check/solve_fn.h"
#include "check/certified_solve_helper.h"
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

using brass::verify::BVContext;
using brass::verify::BVIncrementalSolver;
using brass::verify::BVNodeId;
using brass::verify::BVOp;
using brass::verify::MaxSmtResult;
using brass::verify::ProofCertificateKind;
using brass::verify::SoftConstraint;
using brass::verify::SolveOutcome;

namespace {

bool coneHasArraysOrUf(const BVContext& ctx, BVNodeId root) {
    const auto& nodes = ctx.nodes();
    if (root >= nodes.size()) return false;
    std::vector<uint8_t> vis(nodes.size(), 0);
    std::vector<BVNodeId> stack = {root};
    vis[root] = 1;
    while (!stack.empty()) {
        const BVNodeId id = stack.back();
        stack.pop_back();
        const auto& n = nodes[id];
        if (n.op == BVOp::ArrayVar || n.op == BVOp::Select || n.op == BVOp::Store || n.op == BVOp::UF) {
            return true;
        }
        for (BVNodeId child : {n.a, n.b, n.c}) {
            if (child < nodes.size() && !vis[child]) {
                vis[child] = 1;
                stack.push_back(child);
            }
        }
    }
    return false;
}

}  // namespace

SolveResult solveJsFunctionExtended(std::string_view fnSource, const SolveOptions& opts) {
    auto t0 = std::chrono::steady_clock::now();
    SolveResult result;

    const bool hasObjective = !opts.minimizeExprSource.empty() || !opts.maximizeExprSource.empty();
    const bool usesNonCertifiedMode = opts.floatParams || !opts.softConstraints.empty() || hasObjective;
    if (opts.requireCertifiedProof && usesNonCertifiedMode) {
        result.status = SolveStatus::Unknown;
        result.proofCertified = false;
        result.error = "certified proof mode is not supported for float/MaxSMT/objective solver paths";
        return result;
    }
    if (opts.requireCertifiedProof && opts.timeoutMs > 0) {
        result.status = SolveStatus::Unknown;
        result.proofCertified = false;
        result.error = "certified proof mode does not support wall-clock timeoutMs";
        return result;
    }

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

    // Lower named hard constraints FIRST so any loop-unroll exceededBoundNode
    // in a named constraint is accumulated into `prep.exceededBoundNode` before
    // building the guarded main goal!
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
    hardTracked[0].first = effectiveGoalWithLoopGuard(prep, prep.goalCond);

    // Lower optional custom objective expression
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
        populateSolverResultModels(prep, mres.model, result);
        if (hasObjective) {
            result.hasObjectiveValue = true;
            result.objectiveValue = static_cast<int64_t>(prep.ctx.eval_concrete(objNode, mres.model));
        }
        return result;
    }

    // 3. Tracked hard constraints and/or custom objective optimization
    BVNodeId combinedHard = hardTracked[0].first;
    for (size_t i = 1; i < hardTracked.size(); ++i) {
        combinedHard = prep.ctx.make_binary(BVOp::And, combinedHard, hardTracked[i].first, 1);
    }

    BVIncrementalSolver inc(prep.ctx);
    std::vector<uint32_t> activeTags;
    activeTags.reserve(hardTracked.size());
    for (const auto& [hc, tag] : hardTracked) {
        inc.add_tracked_assertion(hc, tag);
        activeTags.push_back(tag);
    }

    auto trackedRes = inc.solve_tracked(activeTags, opts.maxConflicts, opts.timeoutMs);
    if (trackedRes.status == SolveOutcome::Unsat) {
        bool domCert = false;
        if (isLoopUnrollDomainExhausted(prep, opts, &domCert)) {
            auto t1 = std::chrono::steady_clock::now();
            result.solveTimeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
            result.status = SolveStatus::Unknown;
            result.error = "loop unroll bound exceeded on domain";
            return result;
        }

        // Honor wall-clock timeoutMs: only invoke untimed certified prover when timeoutMs == 0.
        bool fullyCertified = false;
        std::string certTag = certKindTag(ProofCertificateKind::HeuristicUnchecked);
        uint64_t stepsChecked = 0;

        if (opts.timeoutMs == 0) {
            CertifiedSolveSummary csum = solveNonzeroCertifiedFirst(
                prep.ctx, combinedHard, opts.maxConflicts, opts.requireCertifiedProof);
            if (csum.outcome.status == SolveOutcome::Sat) {
                auto t1 = std::chrono::steady_clock::now();
                result.solveTimeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
                result.status = SolveStatus::Unknown;
                result.proofCertified = false;
                result.error = "incremental/certified solver disagreement on tracked hard constraints";
                return result;
            }
            const bool boundCheckCertified = !prep.hitLoopUnrollBound || domCert;
            fullyCertified =
                (csum.outcome.status == SolveOutcome::Unsat) && csum.certified && boundCheckCertified;
            if (fullyCertified) {
                certTag = certKindTag(csum.certKind);
                stepsChecked = csum.proofStepsChecked;
            }
        }

        auto t1 = std::chrono::steady_clock::now();
        result.solveTimeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

        if (opts.requireCertifiedProof && !fullyCertified) {
            result.status = SolveStatus::Unknown;
            result.proofCertified = false;
            result.error = "certified UNSAT proof required but solver could not produce a checked certificate";
            return result;
        }

        result.status = SolveStatus::Unsat;
        result.proofCertified = fullyCertified;
        result.proofCertKind = std::move(certTag);
        result.proofStepsChecked = stepsChecked;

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
    if (model.size() < prep.ctx.vars().size()) model.resize(prep.ctx.vars().size(), 0);
    if (!hasObjective) {
        // Never trust eval_concrete on Array/UF nodes (eval_concrete maps them to 0);
        // match brass::verify::solve_nonzero_certified's cone_has_arrays_or_uf guard.
        const bool hasTheory = coneHasArraysOrUf(prep.ctx, combinedHard);
        const bool verifiedSat = !hasTheory && (prep.ctx.eval_concrete(combinedHard, model) != 0);
        if (!verifiedSat && opts.requireCertifiedProof) {
            result.status = SolveStatus::Unknown;
            result.proofCertified = false;
            result.error = hasTheory
                ? "certified SAT replay not supported when named constraints use arrays or uninterpreted functions"
                : "SAT model failed concrete replay verification under certified mode";
            return result;
        }
        result.proofCertified = verifiedSat;
        result.proofCertKind = certKindTag(
            verifiedSat ? ProofCertificateKind::SatModelVerified
                        : ProofCertificateKind::HeuristicUnchecked);
    }
    result.status = SolveStatus::Sat;
    populateSolverResultModels(prep, model, result);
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
