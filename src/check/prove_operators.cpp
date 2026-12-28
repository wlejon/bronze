// The runtime's operators against the standard: prove_operators.h's first proof.

#include "check/prove_operators.h"

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"
#include "runtime/loose_eq.h"

#include <cstdio>
#include <optional>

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

Node OperatorAnswer::bits(BVContext& ctx) const {
    return isValue ? value.bits : ctx.make_const(truth ? BRONZE_ABI_TRUE_BITS : BRONZE_ABI_FALSE_BITS, 64);
}

namespace {

// An answer, or the kind of error.
struct Outcome {
    std::optional<Node> answer;
    OperatorWorld::Error error{};

    const char* spelled() const {
        static constexpr const char* kErrors[] = {"raises a TypeError", "raises a RangeError",
                                                  "passes on what a conversion threw"};
        return answer ? "answers" : kErrors[static_cast<size_t>(error)];
    }
};

template <class Run>
Outcome outcomeOf(BVContext& ctx, OperatorWorld& world, const Run& run) {
    try {
        const OperatorAnswer answer = run();
        if (answer.isValue) world.held(answer.value);
        return {answer.bits(ctx), {}};
    } catch (const OperatorWorld::Raised& e) {
        return {std::nullopt, e.error};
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
            ours.watchRoots();
            const Outcome got = outcomeOf(ctx, ours, [&] { return body(ours, ours.value(a), ours.value(b)); });
            const Outcome want =
                outcomeOf(ctx, standards, [&] { return meaning(standards, {standards.value(a), standards.value(b)}); });
            for (const OperatorWorld* w : {&ours, &standards}) {
                for (const Node fact : w->contentFacts()) explorer.assume(fact);
            }
            if (got.answer.has_value() != want.answer.has_value() || (!got.answer && got.error != want.error)) {
                fail(std::string(got.spelled()) + " where the standard's " + want.spelled());
            } else if (got.answer && !ours.truth(OperatorWorld::sameAnswer(ctx, *got.answer, *want.answer))) {
                fail("answers something else than the standard's");
            }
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

SymValue runtimeArithmetic(runtime::ArithOp op, OperatorWorld& w, SymValue a, SymValue b) {
    using runtime::ArithOp;
    switch (op) {
        case ArithOp::Add: return runtime::add(w, a, b);
        case ArithOp::Sub: return runtime::arithmetic<ArithOp::Sub>(w, a, b);
        case ArithOp::Mul: return runtime::arithmetic<ArithOp::Mul>(w, a, b);
        case ArithOp::Div: return runtime::arithmetic<ArithOp::Div>(w, a, b);
        case ArithOp::Mod: return runtime::arithmetic<ArithOp::Mod>(w, a, b);
        case ArithOp::Pow: return runtime::arithmetic<ArithOp::Pow>(w, a, b);
        case ArithOp::BitAnd: return runtime::arithmetic<ArithOp::BitAnd>(w, a, b);
        case ArithOp::BitOr: return runtime::arithmetic<ArithOp::BitOr>(w, a, b);
        case ArithOp::BitXor: return runtime::arithmetic<ArithOp::BitXor>(w, a, b);
        case ArithOp::Shl: return runtime::arithmetic<ArithOp::Shl>(w, a, b);
        case ArithOp::Shr: return runtime::arithmetic<ArithOp::Shr>(w, a, b);
        case ArithOp::UShr: return runtime::arithmetic<ArithOp::UShr>(w, a, b);
    }
    return a;
}

}  // namespace bronze::check
