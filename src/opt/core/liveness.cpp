#include "opt/core/liveness.h"

#include <algorithm>
#include <bit>
#include <cstddef>

#include "il/effects.h"
#include "opt/core/uses.h"

namespace bronze::opt {

namespace {

inline void setBit(uint64_t* set, ValueId v) { set[v >> 6] |= uint64_t{1} << (v & 63); }
inline void clearBit(uint64_t* set, ValueId v) { set[v >> 6] &= ~(uint64_t{1} << (v & 63)); }

bool isLiveRoot(const il::Instruction& inst) {
    return il::isTerminator(inst.op) || !il::effectsOf(inst).removableIfUnused;
}

std::vector<uint8_t> computeNeeded(const il::Function& fn, const Cfg& cfg, size_t bound) {
    struct Def {
        BlockId block = il::kNoBlock;
        uint32_t index = 0;
        bool param = false;
    };
    struct InEdge {
        BlockId from;
        bool isElse;
    };
    std::vector<Def> defs(bound);
    std::vector<std::vector<InEdge>> inEdges(fn.blocks.size());
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        const BlockId id = static_cast<BlockId>(b);
        const il::Block& block = fn.blocks[b];
        for (size_t k = 0; k < block.params.size(); ++k) {
            const ValueId pid = block.params[k].id;
            if (pid < bound) defs[pid] = {id, static_cast<uint32_t>(k), true};
        }
        for (size_t i = 0; i < block.instructions.size(); ++i) {
            const ValueId r = block.instructions[i].result;
            if (r < bound) defs[r] = {id, static_cast<uint32_t>(i), false};
        }
        if (block.instructions.empty()) continue;
        const il::Instruction& term = block.instructions.back();
        if ((term.op == il::Op::Jump || term.op == il::Op::Branch) &&
            term.target.block < inEdges.size()) {
            inEdges[term.target.block].push_back({id, false});
        }
        if (term.op == il::Op::Branch && term.elseTarget.block < inEdges.size()) {
            inEdges[term.elseTarget.block].push_back({id, true});
        }
    }

    std::vector<uint8_t> needed(bound, 0);
    std::vector<ValueId> work;
    auto markReachable = [&](ValueId v) {
        if (v < bound && !needed[v] &&
            (defs[v].block == il::kNoBlock || cfg.reachable(defs[v].block))) {
            needed[v] = 1;
            work.push_back(v);
        }
    };
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        if (!cfg.reachable(static_cast<BlockId>(b))) continue;
        for (const il::Instruction& inst : fn.blocks[b].instructions) {
            if (isLiveRoot(inst)) {
                for (ValueId v : inst.operands) markReachable(v);
            }
        }
    }
    while (!work.empty()) {
        const ValueId v = work.back();
        work.pop_back();
        const Def& d = defs[v];
        if (d.block == il::kNoBlock || !cfg.reachable(d.block)) continue;
        if (d.param) {
            for (const InEdge& e : inEdges[d.block]) {
                if (!cfg.reachable(e.from)) continue;
                const il::Instruction& term = fn.blocks[e.from].instructions.back();
                const auto& args = e.isElse ? term.elseTarget.args : term.target.args;
                if (d.index < args.size()) markReachable(args[d.index]);
            }
        } else {
            for (ValueId u : fn.blocks[d.block].instructions[d.index].operands) markReachable(u);
        }
    }

    // Also compute self-consistent `needed` bits for defs inside unreachable
    // blocks without perturbing defs in reachable blocks, so `liveBefore` on
    // unreachable blocks never leaves a pure instruction's result live before
    // its own definition.
    auto markUnreachable = [&](ValueId v) {
        if (v < bound && !needed[v] &&
            defs[v].block != il::kNoBlock && !cfg.reachable(defs[v].block)) {
            needed[v] = 1;
            work.push_back(v);
        }
    };
    auto markEdgeArgs = [&](const il::BlockTarget& target) {
        if (target.block >= fn.blocks.size()) return;
        const auto& params = fn.blocks[target.block].params;
        const size_t n = std::min(params.size(), target.args.size());
        for (size_t k = 0; k < n; ++k) {
            const ValueId pid = params[k].id;
            if (pid < bound && needed[pid]) markUnreachable(target.args[k]);
        }
    };
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        if (cfg.reachable(static_cast<BlockId>(b))) continue;
        for (const il::Instruction& inst : fn.blocks[b].instructions) {
            if (isLiveRoot(inst)) {
                for (ValueId v : inst.operands) markUnreachable(v);
                if (inst.op == il::Op::Jump || inst.op == il::Op::Branch) markEdgeArgs(inst.target);
                if (inst.op == il::Op::Branch) markEdgeArgs(inst.elseTarget);
            }
        }
    }
    while (!work.empty()) {
        const ValueId v = work.back();
        work.pop_back();
        const Def& d = defs[v];
        if (d.block == il::kNoBlock || cfg.reachable(d.block)) continue;
        if (d.param) {
            for (const InEdge& e : inEdges[d.block]) {
                if (cfg.reachable(e.from)) continue;
                const il::Instruction& term = fn.blocks[e.from].instructions.back();
                const auto& args = e.isElse ? term.elseTarget.args : term.target.args;
                if (d.index < args.size()) markUnreachable(args[d.index]);
            }
        } else {
            for (ValueId u : fn.blocks[d.block].instructions[d.index].operands) markUnreachable(u);
        }
    }
    return needed;
}

// The largest id the function names plus one, so a count that lags the ids
// still sizes the sets correctly.
size_t idBound(const il::Function& fn) {
    size_t n = fn.valueCount;
    if (fn.params.size() > n) n = fn.params.size();
    auto grow = [&](ValueId v) {
        if (v != kNoValue && v >= n) n = static_cast<size_t>(v) + 1;
    };
    for (const il::Block& block : fn.blocks) {
        for (const il::BlockParam& p : block.params) grow(p.id);
        for (const il::Instruction& inst : block.instructions) {
            grow(inst.result);
            forEachUse(inst, grow);
        }
    }
    return n;
}

// One instruction, backwards: its result dies, its uses come alive.
inline void stepBack(uint64_t* live, const il::Function& fn, const il::Instruction& inst,
                     const std::vector<uint8_t>& needed) {
    if (needed.empty()) {
        if (inst.result != kNoValue) clearBit(live, inst.result);
        forEachUse(inst, [&](ValueId v) {
            if (v != kNoValue) setBit(live, v);
        });
        return;
    }
    if (inst.result != kNoValue) clearBit(live, inst.result);
    if (!isLiveRoot(inst) &&
        (inst.result == kNoValue || inst.result >= needed.size() || !needed[inst.result])) {
        return;
    }
    for (ValueId v : inst.operands) {
        if (v != kNoValue) setBit(live, v);
    }
    auto markEdgeArgs = [&](const il::BlockTarget& target) {
        if (target.block >= fn.blocks.size()) return;
        const auto& params = fn.blocks[target.block].params;
        const size_t n = std::min(params.size(), target.args.size());
        for (size_t k = 0; k < n; ++k) {
            const ValueId pid = params[k].id;
            if (pid < needed.size() && needed[pid] && target.args[k] != kNoValue) {
                setBit(live, target.args[k]);
            }
        }
    };
    if (inst.op == il::Op::Jump || inst.op == il::Op::Branch) markEdgeArgs(inst.target);
    if (inst.op == il::Op::Branch) markEdgeArgs(inst.elseTarget);
}

}  // namespace

Liveness::Liveness(const il::Function& fn, const Cfg& cfg, bool pruneDead) {
    const size_t n = fn.blocks.size();
    const size_t bound = idBound(fn);
    words_ = (bound + 63) / 64;
    in_.assign(n * words_, 0);
    out_.assign(n * words_, 0);
    if (n == 0 || words_ == 0) return;
    if (pruneDead) needed_ = computeNeeded(fn, cfg, bound);

    // Per block: GEN (used before any definition in the block) and KILL
    // (defined in the block, parameters included).
    Bits gen(n * words_, 0);
    Bits kill(n * words_, 0);
    for (size_t b = 0; b < n; ++b) {
        const il::Block& block = fn.blocks[b];
        uint64_t* g = &gen[b * words_];
        uint64_t* k = &kill[b * words_];
        for (auto it = block.instructions.rbegin(); it != block.instructions.rend(); ++it) {
            stepBack(g, fn, *it, needed_);
            if (it->result != kNoValue) setBit(k, it->result);
        }
        for (const il::BlockParam& p : block.params) {
            if (p.id == kNoValue) continue;
            clearBit(g, p.id);
            setBit(k, p.id);
        }
    }

    // Postorder over the reachable blocks first (fast convergence), then the
    // unreachable ones, which nothing flows into but which still have sets.
    std::vector<BlockId> order = cfg.postorder();
    for (size_t b = 0; b < n; ++b) {
        if (!cfg.reachable(static_cast<BlockId>(b))) order.push_back(static_cast<BlockId>(b));
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (BlockId b : order) {
            uint64_t* out = &out_[b * words_];
            for (BlockId s : cfg.succs(b)) {
                const uint64_t* sin = &in_[s * words_];
                for (size_t w = 0; w < words_; ++w) out[w] |= sin[w];
            }
            const uint64_t* g = &gen[b * words_];
            const uint64_t* k = &kill[b * words_];
            uint64_t* in = &in_[b * words_];
            for (size_t w = 0; w < words_; ++w) {
                const uint64_t next = g[w] | (out[w] & ~k[w]);
                if (next != in[w]) {
                    in[w] = next;
                    changed = true;
                }
            }
        }
    }
}

std::vector<ValueId> Liveness::toVector(const Bits& bits, BlockId b) const {
    std::vector<ValueId> out;
    const uint64_t* set = &bits[b * words_];
    for (size_t w = 0; w < words_; ++w) {
        uint64_t word = set[w];
        while (word != 0) {
            const int bit = std::countr_zero(word);
            out.push_back(static_cast<ValueId>(w * 64 + static_cast<size_t>(bit)));
            word &= word - 1;
        }
    }
    return out;
}

bool Liveness::test(const Bits& bits, BlockId b, ValueId v) const {
    if (v == kNoValue || (v >> 6) >= words_) return false;
    return (bits[b * words_ + (v >> 6)] >> (v & 63)) & 1;
}

void Liveness::markBlock(const il::Function& fn, BlockId b) const {
    // At most this many sets are kept, whatever the block's length.
    constexpr size_t kMaxMarks = 128;
    const auto& insts = fn.blocks[b].instructions;
    marks_.block = b;
    marks_.count = insts.size();
    marks_.stride = std::max<size_t>(64, insts.size() / kMaxMarks + 1);
    marks_.sets.assign((insts.size() / marks_.stride + 1) * words_, 0);
    Bits live(out_.begin() + static_cast<std::ptrdiff_t>(b * words_),
              out_.begin() + static_cast<std::ptrdiff_t>((b + 1) * words_));
    for (size_t i = insts.size(); i > 0; --i) {
        if (i % marks_.stride == 0) {
            std::copy(live.begin(), live.end(),
                      marks_.sets.begin() + static_cast<std::ptrdiff_t>(i / marks_.stride * words_));
        }
        stepBack(live.data(), fn, insts[i - 1], needed_);
    }
}

std::vector<ValueId> Liveness::liveBefore(const il::Function& fn, BlockId b, size_t index) const {
    const auto& insts = fn.blocks[b].instructions;
    size_t from = insts.size();
    const uint64_t* set = out_.data() + b * words_;
    if (insts.size() - std::min(index, insts.size()) > 64) {
        if (marks_.block != b || marks_.count != insts.size()) markBlock(fn, b);
        // The first mark at or after `index`; mark 0 is never written.
        const size_t mark = std::max<size_t>(1, (index + marks_.stride - 1) / marks_.stride);
        if (mark * marks_.stride <= insts.size()) {
            from = mark * marks_.stride;
            set = marks_.sets.data() + mark * words_;
        }
    }
    Bits live(set, set + words_);
    for (size_t i = from; i > index; --i) stepBack(live.data(), fn, insts[i - 1], needed_);
    std::vector<ValueId> out;
    for (size_t w = 0; w < words_; ++w) {
        uint64_t word = live[w];
        while (word != 0) {
            const int bit = std::countr_zero(word);
            out.push_back(static_cast<ValueId>(w * 64 + static_cast<size_t>(bit)));
            word &= word - 1;
        }
    }
    return out;
}

std::vector<ValueId> liveBefore(const il::Function& fn, BlockId b, size_t index) {
    const Cfg cfg(fn);
    const Liveness live(fn, cfg);
    return live.liveBefore(fn, b, index);
}

}  // namespace bronze::opt
