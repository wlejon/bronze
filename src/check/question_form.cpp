#include "check/question_form.h"

#include <algorithm>
#include <map>
#include <string>
#include <utility>

namespace bronze::check {

using namespace brass::verify;
using Node = PathExplorer::Node;

namespace {

class Form {
public:
    explicit Form(BVContext& ctx) : c_(ctx), plain_(false) {}

    bool impossible(Node cond, PathExplorer::Stats& stats) {
        const Node form = of(cond);
        PathExplorer solver(plain_, plain_.make_const(1, 1), 1000);
        solver.askForms(false);
        if (!solver.impossible(form)) return false;
        const PathExplorer::Stats& s = solver.stats();
        stats.queries += s.queries;
        stats.proofSteps += s.proofSteps;
        return true;
    }

private:
    const BVNode* constant(Node n) const {
        const BVNode& x = c_.nodes()[n];
        return x.op == BVOp::Const && x.width <= 64 ? &x : nullptr;
    }
    // Is `n`, of any width, nothing but 0 or 1?
    bool isTruth(Node n) const {
        const auto& x = c_.nodes()[n];
        switch (x.op) {
            case BVOp::Const: return x.width <= 64 && x.imm <= 1;
            case BVOp::ZExt: return isTruth(x.a);
            case BVOp::And:
            case BVOp::Or:
            case BVOp::Xor: return x.width == 1 || (isTruth(x.a) && isTruth(x.b));
            case BVOp::Ite: return x.width == 1 || (isTruth(x.b) && isTruth(x.c));
            default: return x.width == 1;
        }
    }
    // `a == b`, the one way it is written.
    Node equality(Node a, Node b) {
        if (constant(a)) std::swap(a, b);
        while (c_.nodes()[a].op == BVOp::ZExt && constant(b)) {
            const Node inner = c_.nodes()[a].a;
            const uint64_t k = constant(b)->imm;
            if (c_.width(inner) >= 64 || k >> c_.width(inner) != 0) break;
            a = inner;
            b = c_.make_const(k, c_.width(inner));
        }
        if (!constant(b) && b < a) std::swap(a, b);
        return c_.make_binary(BVOp::Eq, a, b, 1);
    }
    Node no(Node a) { return plain_.make_unary(BVOp::Not, a, 1); }
    Node of(Node n) {
        if (const auto it = seen_.find(n); it != seen_.end()) return it->second;
        const BVNode x = c_.nodes()[n];
        Node form = 0;
        if (x.op == BVOp::Const) {
            form = plain_.make_const(x.imm, 1);
        } else if (x.op == BVOp::ZExt) {
            form = of(x.a);
        } else if (x.op == BVOp::Not) {
            form = no(of(x.a));
        } else if (x.op == BVOp::And || x.op == BVOp::Or || x.op == BVOp::Xor) {
            const Node a = of(x.a);
            form = plain_.make_binary(x.op, a, of(x.b), 1);
        } else if (x.op == BVOp::Ite) {
            const Node when = of(x.a), then = of(x.b);
            form = plain_.make_ite(when, then, of(x.c));
        } else if (x.op == BVOp::Extract && x.width == 1 && x.extra == 0 && isTruth(x.a)) {
            form = of(x.a);
        } else if ((x.op == BVOp::Eq || x.op == BVOp::Ne) && isTruth(x.a) && isTruth(x.b)) {
            const Node a = of(x.a);
            form = plain_.make_binary(BVOp::Xor, a, of(x.b), 1);
            if (x.op == BVOp::Eq) form = no(form);
        } else {
            const bool compares = x.op == BVOp::Eq || x.op == BVOp::Ne;
            const Node test = compares ? equality(x.a, x.b) : n;
            const auto [at, added] = tests_.try_emplace(test, 0);
            if (added) at->second = plain_.make_var("t" + std::to_string(test), 1);
            form = x.op == BVOp::Ne ? no(at->second) : at->second;
        }
        return seen_[n] = form;
    }

    BVContext& c_;
    BVContext plain_;
    std::map<Node, Node> seen_;
    std::map<Node, Node> tests_;
};

}  // namespace

bool impossibleByForm(BVContext& ctx, Node cond, PathExplorer::Stats& stats) { return Form(ctx).impossible(cond, stats); }

}  // namespace bronze::check
