// The runtime's operators against the standard: prove_operators.h's first proof.

#include "check/prove_operators.h"

#include "runtime/loose_eq.h"

#include <cstdio>

namespace bronze::check {

using namespace brass::verify;
using Node = PathExplorer::Node;

void OperatorProof::add(const PathExplorer::Stats& s) {
    stats.paths += s.paths;
    stats.queries += s.queries;
    stats.ruledOut += s.ruledOut;
    stats.undecided += s.undecided;
    stats.proofSteps += s.proofSteps;
}

namespace {

enum class Outcome { False, True, Raises };

const char* name(Outcome o) {
    return o == Outcome::Raises ? "raises" : o == Outcome::True ? "is true" : "is false";
}

template <class Run>
Outcome outcomeOf(const Run& run) {
    try {
        return run() ? Outcome::True : Outcome::False;
    } catch (const OperatorWorld::Raised&) {
        return Outcome::Raises;
    }
}

// One pair of shapes.
void proveShapes(const OperatorBody& body, const OperatorMeaning& meaning, bool raw, size_t shapeA, size_t shapeB,
                 OperatorProof& proof) {
    BVContext ctx(raw);
    Node givenA = 0;
    Node givenB = 0;
    const Node a = OperatorWorld::ofShape(ctx, shapeA, "a", givenA);
    const Node b = OperatorWorld::ofShape(ctx, shapeB, "b", givenB);
    PathExplorer explorer(ctx, ctx.make_binary(BVOp::And, givenA, givenB, 1));

    const auto fail = [&](const std::string& what) {
        if (!proof.failure.empty()) return;
        const SolveOutcome shown = solve_nonzero(ctx, explorer.pathCondition(), 50000);
        char operands[96] = "";
        if (shown.status == SolveOutcome::Sat && shown.model.size() >= ctx.vars().size()) {
            std::snprintf(operands, sizeof operands, ": %016llx, %016llx",
                          static_cast<unsigned long long>(ctx.eval_concrete(a, shown.model)),
                          static_cast<unsigned long long>(ctx.eval_concrete(b, shown.model)));
        }
        proof.failure = what + " (" + OperatorWorld::shapeName(shapeA) + ", " + OperatorWorld::shapeName(shapeB) +
                        operands + ")";
    };
    const bool all = explorer.explore([&] {
        try {
            OperatorWorld ours(explorer);
            OperatorWorld standards(explorer);
            const Outcome got = outcomeOf([&] { return body(ours, ours.value(a), ours.value(b)); });
            const Outcome want =
                outcomeOf([&] { return meaning(standards, {standards.value(a), standards.value(b)}); });
            if (got != want) fail(std::string(name(got)) + " where the standard's " + name(want));
            if (ours.conversions() != standards.conversions()) fail("other objects are converted");
        } catch (const PathExplorer::PathFailure& e) {
            fail(e.what());
        }
    });
    if (!all && proof.failure.empty()) proof.failure = "too many paths";
    proof.add(explorer.stats());
}

}  // namespace

OperatorProof proveOperator(const OperatorBody& body, const OperatorMeaning& meaning, bool raw) {
    OperatorProof proof;
    constexpr size_t kShapes = OperatorWorld::kShapes;
    for (size_t pair = 0; pair < kShapes * kShapes && proof.failure.empty(); ++pair) {
        proveShapes(body, meaning, raw, pair / kShapes, pair % kShapes, proof);
    }
    proof.proven = proof.failure.empty();
    return proof;
}

bool runtimeLooselyEqual(OperatorWorld& w, SymValue a, SymValue b) {
    OperatorWorld::Slot x{a};
    OperatorWorld::Slot y{b};
    return runtime::looselyEqual(w, x, y);
}

bool runtimeRelational(runtime::RelOp op, OperatorWorld& w, SymValue a, SymValue b) {
    using runtime::RelOp;
    switch (op) {
        case RelOp::Less: return runtime::relational<RelOp::Less>(w, a, b);
        case RelOp::Greater: return runtime::relational<RelOp::Greater>(w, a, b);
        case RelOp::LessEqual: return runtime::relational<RelOp::LessEqual>(w, a, b);
        case RelOp::GreaterEqual: return runtime::relational<RelOp::GreaterEqual>(w, a, b);
    }
    return false;
}

}  // namespace bronze::check
