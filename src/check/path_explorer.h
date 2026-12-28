#pragma once

#include <brass/verify/bv_solver.hpp>

#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace bronze::check {

// Runs C++ code on symbolic values, along every path it can take.
//
// The code is written over a SymBool where it would have a bool. Each time it
// branches on one, the explorer asks the solver which ways are possible under
// the path so far; when both are, it takes one and runs the code again from
// the start for the other. A way is left out only on a certificate (an UNSAT
// with a checked proof), so an undecided query costs an extra path, never a
// missed one: what holds at the end of every path explored holds for every
// input the assumption admits.
//
// The code must be deterministic in its decisions: the same answers lead to the
// same next question.
class PathExplorer {
public:
    using Node = brass::verify::BVNodeId;

    // Thrown to end a path that fails: the code reached a state it must not.
    struct PathFailure : std::runtime_error {
        using std::runtime_error::runtime_error;
    };

    struct Stats {
        uint32_t paths = 0;
        uint32_t queries = 0;
        uint32_t ruledOut = 0;    // ways not taken, each with a checked proof
        uint32_t undecided = 0;   // queries the solver's budget ended
        uint64_t proofSteps = 0;  // LRAT steps checked for them
    };

    PathExplorer(brass::verify::BVContext& ctx, Node assumption, uint32_t maxConflicts = 50000);

    // Runs `body` once per path. `body` may call `decide`, `assume` and
    // `pathCondition`; a path whose assumptions contradict is dropped.
    // False when more than `maxPaths` were needed.
    bool explore(const std::function<void()>& body, uint32_t maxPaths = 4096);

    bool decide(Node cond);
    // Adds a fact to the rest of this path.
    void assume(Node fact);
    Node pathCondition();
    // Only what this path chose where it could have gone either way: with the
    // assumptions and facts, as much as the path condition. Code that asks the
    // same questions of the same terms gets the same term here.
    Node pathChoices();

    // No input makes `cond` true: certified, or false.
    bool impossible(Node cond);

    brass::verify::BVContext& context() const noexcept { return ctx_; }
    // Whether a question is first put to question_form.h.
    void askForms(bool ask) { byForm_ = ask; }
    const Stats& stats() const noexcept { return stats_; }

private:
    struct DeadPath {};

    Node both(Node a, Node b);
    Node negated(Node a);
    void addFacts(Node conjunction, std::vector<Node>& to) const;
    const std::vector<uint32_t>& variablesOf(Node n);
    // Whether this path rules `cond` out, asked of only some of its facts: the
    // ones about no variable but `cond`'s Own, or all those Joined to it by
    // shared variables. Fewer facts can only make a way look possible, and the
    // same small question comes back on path after path, so its answer is kept.
    enum class Reach { Own, Joined };
    bool pathRulesOut(Node cond, Reach reach);

    brass::verify::BVContext& ctx_;
    std::vector<Node> assumption_;
    std::vector<Node> facts_;  // the path condition's conjuncts, in order
    uint32_t maxConflicts_;
    bool byForm_ = true;
    std::unordered_map<Node, bool> answers_;
    std::unordered_map<Node, std::vector<uint32_t>> variables_;
    struct Choice {
        bool taken;
        bool forced;  // the other way is ruled out
    };
    std::vector<Choice> choices_;  // this path's answers so far
    size_t next_ = 0;
    std::vector<std::vector<Choice>> pending_;
    std::vector<Node> free_;  // the conditions of those not forced
    Stats stats_;
};

// A symbolic truth value; using it as a bool is the branch.
struct SymBool {
    PathExplorer* explorer = nullptr;
    PathExplorer::Node node = 0;
    operator bool() const { return explorer->decide(node); }
};

}  // namespace bronze::check
