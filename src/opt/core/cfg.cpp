#include "opt/core/cfg.h"

#include <algorithm>

#include "il/effects.h"

namespace bronze::opt {

bool blockCanThrow(const il::Block& block) {
    for (const il::Instruction& inst : block.instructions) {
        if (il::effectsOf(inst).throws) return true;
    }
    return false;
}

const std::vector<ValueId>& edgeArgs(const il::Function& fn, const Edge& edge) {
    static const std::vector<ValueId> kNone;
    if (edge.kind == EdgeKind::Throw) return kNone;
    const il::Instruction& term = fn.blocks[edge.from].instructions.back();
    return edge.kind == EdgeKind::BranchElse ? term.elseTarget.args : term.target.args;
}

il::BlockTarget* edgeTarget(il::Function& fn, const Edge& edge) {
    if (edge.kind == EdgeKind::Throw) return nullptr;
    il::Instruction& term = fn.blocks[edge.from].instructions.back();
    return edge.kind == EdgeKind::BranchElse ? &term.elseTarget : &term.target;
}

bool Cfg::throwReaches(BlockId from, BlockId b) const {
    const BlockId handler = throwSucc_[from];
    if (handler == kNoBlock) return false;
    if (throwShadow_.empty()) throwShadow_.resize(size());
    std::vector<uint8_t>& shadow = throwShadow_[from];
    if (shadow.empty()) {
        // Everything the handler reaches without passing `from`.
        shadow.assign(size(), 0);
        std::vector<BlockId> work;
        if (handler != from) {
            shadow[handler] = 1;
            work.push_back(handler);
        }
        while (!work.empty()) {
            const BlockId at = work.back();
            work.pop_back();
            for (BlockId s : succs_[at]) {
                if (s == from || shadow[s]) continue;
                shadow[s] = 1;
                work.push_back(s);
            }
        }
    }
    return shadow[b] != 0;
}

Cfg::Cfg(const il::Function& fn) {
    const size_t n = fn.blocks.size();
    succs_.reset(n);
    preds_.reset(n);
    out_.reset(n);
    in_.reset(n);
    throwSucc_.assign(n, kNoBlock);
    rpoIndex_.assign(n, kUnreached);

    // Every edge, by block; `isNew` is unset for a second edge between the
    // same two blocks, which adds no successor and no predecessor.
    struct Listed {
        Edge edge;
        bool isNew;
    };
    std::vector<Listed> edges;
    edges.reserve(2 * n);
    auto addEdge = [&](BlockId from, BlockId to, EdgeKind kind) {
        if (to == kNoBlock || to >= n) return;
        bool isNew = true;
        for (size_t i = edges.size(); i > 0 && edges[i - 1].edge.from == from; --i) {
            isNew &= edges[i - 1].edge.to != to;
        }
        edges.push_back({Edge{from, to, kind}, isNew});
    };

    for (size_t b = 0; b < n; ++b) {
        const il::Block& block = fn.blocks[b];
        const BlockId id = static_cast<BlockId>(b);
        if (!block.instructions.empty()) {
            const il::Instruction& term = block.instructions.back();
            if (term.op == il::Op::Jump) {
                addEdge(id, term.target.block, EdgeKind::Jump);
            } else if (term.op == il::Op::Branch) {
                addEdge(id, term.target.block, EdgeKind::BranchThen);
                addEdge(id, term.elseTarget.block, EdgeKind::BranchElse);
            }
        }
        if (block.handler != kNoBlock && block.handler < n) {
            throwSucc_[b] = block.handler;
            addEdge(id, block.handler, EdgeKind::Throw);
        }
    }
    for (const auto& [e, isNew] : edges) {
        out_.count(e.from);
        in_.count(e.to);
        if (!isNew) continue;
        succs_.count(e.from);
        preds_.count(e.to);
    }
    out_.place();
    in_.place();
    succs_.place();
    preds_.place();
    for (const auto& [e, isNew] : edges) {
        out_.add(e.from, e);
        in_.add(e.to, e);
        if (!isNew) continue;
        succs_.add(e.from, e.to);
        preds_.add(e.to, e.from);
    }

    if (n == 0) return;
    // Iterative DFS; successors in their fixed order so the numbering is a
    // function of the IL alone.
    std::vector<uint8_t> seen(n, 0);
    std::vector<BlockId> post;
    post.reserve(n);
    std::vector<std::pair<BlockId, size_t>> stack;
    seen[0] = 1;
    stack.push_back({0, 0});
    while (!stack.empty()) {
        auto& [b, next] = stack.back();
        if (next < succs_[b].size()) {
            const BlockId s = succs_[b][next++];
            if (!seen[s]) {
                seen[s] = 1;
                stack.push_back({s, 0});
            }
            continue;
        }
        post.push_back(b);
        stack.pop_back();
    }
    rpo_.assign(post.rbegin(), post.rend());
    for (uint32_t i = 0; i < rpo_.size(); ++i) rpoIndex_[rpo_[i]] = i;
}

std::optional<Edge> Cfg::uniqueInEdge(BlockId b) const {
    if (in_[b].size() != 1) return std::nullopt;
    return in_[b].front();
}

DomTree::DomTree(const Cfg& cfg) : DomTree(cfg, {}) {}

DomTree::DomTree(const Cfg& cfg, const std::vector<BlockId>& extraEntries) {
    const size_t n = cfg.size();
    idom_.assign(n, kNoBlock);
    children_.reset(n);
    depth_.assign(n, 0);
    pre_.assign(n, 0);
    post_.assign(n, 0);
    reachable_.assign(n, 0);
    if (n == 0) return;
    for (BlockId b : cfg.rpo()) reachable_[b] = 1;

    // Cooper-Harvey-Kennedy over the graph with a VIRTUAL ROOT whose edges go
    // to the entry and to every extra entry; it is its own idom during the
    // iteration so `intersect` terminates there. Its position is before the
    // entry in the order: the reverse postorder from the entry still orders
    // every dominator before what it dominates, since an extra entry only
    // removes dominators.
    const BlockId virt = static_cast<BlockId>(n);
    std::vector<BlockId> idom(n + 1, kNoBlock);
    std::vector<uint8_t> isRoot(n, 0);
    isRoot[0] = 1;
    for (BlockId e : extraEntries) {
        if (e < n && reachable_[e]) isRoot[e] = 1;
    }
    auto order = [&](BlockId b) -> uint64_t { return b == virt ? 0 : uint64_t{cfg.rpoIndex(b)} + 1; };
    idom[virt] = virt;
    for (size_t b = 0; b < n; ++b) {
        if (isRoot[b]) idom[b] = virt;
    }
    auto intersect = [&](BlockId a, BlockId b) {
        while (a != b) {
            while (order(a) > order(b)) a = idom[a];
            while (order(b) > order(a)) b = idom[b];
        }
        return a;
    };
    const auto& rpo = cfg.rpo();
    bool changed = true;
    while (changed) {
        changed = false;
        for (BlockId b : rpo) {
            if (isRoot[b]) continue;
            BlockId next = kNoBlock;
            for (BlockId p : cfg.preds(b)) {
                if (!cfg.reachable(p) || idom[p] == kNoBlock) continue;
                next = next == kNoBlock ? p : intersect(next, p);
            }
            if (next != kNoBlock && idom[b] != next) {
                idom[b] = next;
                changed = true;
            }
        }
    }
    std::vector<BlockId> roots;
    for (size_t b = 0; b < n; ++b) {
        if (idom[b] == virt) {
            roots.push_back(static_cast<BlockId>(b));
        } else if (idom[b] != kNoBlock) {
            idom_[b] = idom[b];
            children_.count(idom[b]);
        }
    }
    children_.place();
    for (size_t b = 0; b < n; ++b) {
        if (idom_[b] != kNoBlock) children_.add(idom_[b], static_cast<BlockId>(b));
    }
    // Children are added in ascending order already; the preorder walk below
    // visits them in that order, the entry's tree first, then each extra
    // entry's.
    uint32_t clock = 0;
    std::vector<std::pair<BlockId, size_t>> stack;
    for (BlockId root : roots) {
        stack.push_back({root, 0});
        pre_[root] = clock++;
        preorder_.push_back(root);
        while (!stack.empty()) {
            auto& [b, next] = stack.back();
            if (next < children_[b].size()) {
                const BlockId c = children_[b][next++];
                depth_[c] = depth_[b] + 1;
                pre_[c] = clock++;
                preorder_.push_back(c);
                stack.push_back({c, 0});
                continue;
            }
            post_[b] = clock++;
            stack.pop_back();
        }
    }
    roots_ = std::move(roots);
}

bool DomTree::dominates(BlockId a, BlockId b) const {
    if (a == b) return true;
    if (!reachable_[b]) return true;
    if (!reachable_[a]) return false;
    return pre_[a] <= pre_[b] && post_[b] <= post_[a];
}

BlockId DomTree::commonDominator(BlockId a, BlockId b) const {
    while (a != b) {
        if (depth_[a] > depth_[b]) {
            a = idom_[a];
        } else if (depth_[b] > depth_[a]) {
            b = idom_[b];
        } else {
            a = idom_[a];
            b = idom_[b];
        }
        if (a == kNoBlock || b == kNoBlock) return 0;
    }
    return a;
}

}  // namespace bronze::opt
