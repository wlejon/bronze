#pragma once

#include <cstdint>

#include <verify/bv_solver.hpp>

namespace bronze::check {

inline const char* certKindTag(brass::verify::ProofCertificateKind kind) noexcept {
    using K = brass::verify::ProofCertificateKind;
    switch (kind) {
        case K::None: return "none";
        case K::ConstantFalse: return "constant_false";
        case K::SatModelVerified: return "sat_model_verified";
        case K::SimplexFarkasProof: return "simplex_farkas";
        case K::LratSatProof: return "lrat_sat";
        case K::HeuristicUnchecked: return "heuristic_unchecked";
    }
    return "none";
}

struct CertifiedSolveSummary {
    brass::verify::SolveOutcome outcome;
    bool certified = false;
    brass::verify::ProofCertificateKind certKind = brass::verify::ProofCertificateKind::None;
    uint64_t proofStepsChecked = 0;
    bool usedTheoryLowering = false;
};

// Runs `brass::verify::solve_nonzero_certified` first so every UNSAT verdict
// receives an independently checked LRAT/Farkas/ConstantFalse certificate and
// every pure-BV SAT model is concrete-replayed. When `requireCertified` is
// false and certified solving returns Unknown (e.g. unmodeled nonlinear float
// ICP), falls back to `solve_nonzero` and honestly marks `certified = false`.
inline CertifiedSolveSummary solveNonzeroCertifiedFirst(
    const brass::verify::BVContext& ctx,
    brass::verify::BVNodeId cond,
    uint32_t maxConflicts = 10000,
    bool requireCertified = false
) {
    using namespace brass::verify;
    CertifiedSolveSummary sum;
    CertifiedSolveOptions copts;
    copts.max_sat_conflicts = maxConflicts;
    copts.require_checked_proof = true;
    copts.retain_sat_proof = false;

    CertifiedSolveOutcome cso = solve_nonzero_certified(ctx, cond, copts);
    if (cso.status == SolveOutcome::Unsat && cso.independently_verified) {
        sum.outcome.status = SolveOutcome::Unsat;
        sum.certified = true;
        sum.certKind = cso.cert_kind;
        sum.proofStepsChecked = cso.proof_steps_checked;
        sum.usedTheoryLowering = cso.used_theory_lowering;
        return sum;
    }
    if (cso.status == SolveOutcome::Sat) {
        sum.outcome.status = SolveOutcome::Sat;
        sum.outcome.model = std::move(cso.model);
        sum.certified = cso.independently_verified;
        sum.certKind = cso.cert_kind;
        sum.usedTheoryLowering = cso.used_theory_lowering;
        return sum;
    }
    if (!requireCertified) {
        sum.outcome = solve_nonzero(ctx, cond, maxConflicts);
        sum.certified = false;
        sum.certKind = (sum.outcome.status == SolveOutcome::Unknown)
                           ? ProofCertificateKind::None
                           : ProofCertificateKind::HeuristicUnchecked;
        return sum;
    }
    sum.outcome.status = SolveOutcome::Unknown;
    sum.certified = false;
    sum.certKind = ProofCertificateKind::None;
    return sum;
}

}  // namespace bronze::check
