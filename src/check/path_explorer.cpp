#include "check/path_explorer.h"
#include "check/question_form.h"

#include <algorithm>
#include <utility>

namespace bronze::check {

using namespace brass::verify;

PathExplorer::PathExplorer(BVContext& ctx, Node assumption, uint32_t maxConflicts)
    : ctx_(ctx), maxConflicts_(maxConflicts) {
    addFacts(assumption, assumption_);
    facts_ = assumption_;
}

PathExplorer::Node PathExplorer::both(Node a, Node b) { return ctx_.make_binary(BVOp::And, a, b, 1); }
PathExplorer::Node PathExplorer::negated(Node a) { return ctx_.make_unary(BVOp::Not, a, 1); }

void PathExplorer::addFacts(Node conjunction, std::vector<Node>& to) const {
    const BVNode n = ctx_.nodes()[conjunction];
    if (n.op == BVOp::And && n.width == 1) {
        addFacts(n.a, to);
        addFacts(n.b, to);
    } else if (std::find(to.begin(), to.end(), conjunction) == to.end()) {
        to.push_back(conjunction);
    }
}

const std::vector<uint32_t>& PathExplorer::variablesOf(Node n) {
    const auto [at, added] = variables_.try_emplace(n);
    if (added) {
        std::vector<Node> cone;
        ctx_.compute_cone(n, cone, at->second);
    }
    return at->second;
}

bool PathExplorer::impossible(Node cond) {
    const BVNode& n = ctx_.nodes()[cond];
    if (n.op == BVOp::Const) return n.imm == 0;
    const auto [at, asked] = answers_.try_emplace(cond, false);
    if (!asked) return at->second;
    if (byForm_ && impossibleByForm(ctx_, cond, stats_)) return at->second = true;
    ++stats_.queries;
    CertifiedSolveOptions opts;
    opts.max_sat_conflicts = maxConflicts_;
    opts.require_checked_proof = true;
    opts.retain_sat_proof = false;
    const CertifiedSolveOutcome out = solve_nonzero_certified(ctx_, cond, opts);
    stats_.proofSteps += out.proof_steps_checked;
    if (out.status == SolveOutcome::Unsat && out.independently_verified) return at->second = true;
    if (out.status != SolveOutcome::Sat) ++stats_.undecided;
    return false;
}

bool PathExplorer::pathRulesOut(Node cond, Reach reach) {
    std::vector<uint32_t> reached = variablesOf(cond);
    const auto isReached = [&](uint32_t v) { return std::find(reached.begin(), reached.end(), v) != reached.end(); };
    std::vector<bool> bears(facts_.size(), false);
    if (reach == Reach::Own) {
        for (size_t i = 0; i < facts_.size(); ++i) {
            const std::vector<uint32_t>& vars = variablesOf(facts_[i]);
            bears[i] = std::all_of(vars.begin(), vars.end(), isReached);
        }
    }
    for (bool grew = reach == Reach::Joined; grew;) {
        grew = false;
        for (size_t i = 0; i < facts_.size(); ++i) {
            if (bears[i]) continue;
            const std::vector<uint32_t>& vars = variablesOf(facts_[i]);
            if (!std::any_of(vars.begin(), vars.end(), isReached)) continue;
            bears[i] = grew = true;
            for (const uint32_t v : vars) {
                if (!isReached(v)) reached.push_back(v);
            }
        }
    }
    Node query = cond;
    for (size_t i = 0; i < facts_.size(); ++i) {
        if (bears[i]) query = both(query, facts_[i]);
    }
    return impossible(query);
}

void PathExplorer::assume(Node fact) { addFacts(fact, facts_); }

PathExplorer::Node PathExplorer::pathCondition() {
    Node all = ctx_.make_const(1, 1);
    for (const Node f : facts_) all = both(all, f);
    return all;
}

PathExplorer::Node PathExplorer::pathChoices() {
    Node all = ctx_.make_const(1, 1);
    for (const Node f : free_) all = both(all, f);
    return all;
}

bool PathExplorer::decide(Node cond) {
    const BVNode& n = ctx_.nodes()[cond];
    if (n.op == BVOp::Const) return n.imm != 0;
    const Node no = negated(cond);
    Choice taken{};
    if (next_ < choices_.size()) {
        taken = choices_[next_];
    } else {
        // Some input takes this path, so with one way ruled out it takes the
        // other, and that needs no asking.
        bool noYes = pathRulesOut(cond, Reach::Own);
        bool noNo = !noYes && pathRulesOut(no, Reach::Own);
        if (!noYes && !noNo) {
            noYes = pathRulesOut(cond, Reach::Joined);
            noNo = pathRulesOut(no, Reach::Joined);
        }
        if (noYes && noNo) throw DeadPath{};
        stats_.ruledOut += (noYes || noNo) ? 1 : 0;
        taken = {!noYes, noYes || noNo};
        if (!taken.forced) {
            pending_.push_back(choices_);
            pending_.back().push_back({false, false});
        }
        choices_.push_back(taken);
    }
    ++next_;
    const Node held = taken.taken ? cond : no;
    if (!taken.forced) free_.push_back(held);
    addFacts(held, facts_);
    return taken.taken;
}

bool PathExplorer::explore(const std::function<void()>& body, uint32_t maxPaths) {
    pending_.assign(1, {});
    uint32_t run = 0;
    while (!pending_.empty()) {
        if (run++ == maxPaths) return false;
        choices_ = std::move(pending_.back());
        pending_.pop_back();
        next_ = 0;
        facts_ = assumption_;
        free_.clear();
        try {
            body();
            ++stats_.paths;
        } catch (const DeadPath&) {
        }
    }
    return true;
}

}  // namespace bronze::check
