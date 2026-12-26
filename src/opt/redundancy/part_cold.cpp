// Cold arms keep to a cold copy of the code they would rejoin.
//
// A speculated function that may not leave on a miss (speculate
// optimistic.h, the conservative copy) answers a failed test with a generic
// arm and rejoins its fast code. The join costs the fast code all it knew:
// the arm may have called anything, so past it a receiver's shape, a slot's
// value and an array's kind are asked for again, at every access of
//
//     q.y2 = q.y1; q.y1 = q.b * q.y1 + q.c * q.y2;
//
// though no access ever missed. So the arm goes on in a copy of what is left
// of the iteration, and the fast code is entered from fast code only: one
// test then licenses every access after it. The copy ends where the iteration
// does, at the loop's header, and the next iteration starts in the fast code
// again; it is what the code was before, so an arm taken every time costs what
// it did. A body outside every loop is treated as one iteration, to its return.
//
// The region copied is closed under normal edges up to the header, and holds
// no other loop's header, so the copies are acyclic: walking them in reverse
// postorder meets every predecessor first, and a value a copied block needs is
// the original where only arms reach the block, the copy where only copies do,
// and a new block parameter where both do.

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "opt/core/cfg.h"
#include "opt/core/cfg_edit.h"
#include "opt/core/clone.h"
#include "opt/core/liveness.h"
#include "opt/core/loops.h"
#include "opt/core/uses.h"
#include "opt/redundancy/jobs.h"

namespace bronze::opt::redundancy {

namespace {

using il::Op;

// The most one region may hold, and all regions of a function together: the
// copy is compiled too, in the background on a live program.
constexpr size_t kMaxRegionInstructions = 600;
constexpr size_t kMaxFunctionInstructions = 2400;

size_t instructionsOf(const il::Function& fn, const std::vector<BlockId>& blocks) {
    size_t n = 0;
    for (BlockId b : blocks) n += fn.blocks[b].instructions.size();
    return n;
}

// A question a generic arm makes the code after it ask again.
bool asksAgain(Op op) {
    return op == Op::LoadShape || op == Op::IsDenseArray || op == Op::IsPlainArray || op == Op::IsTypedArray;
}

struct Region {
    std::vector<BlockId> blocks;  // in reverse postorder
    std::vector<uint8_t> in;      // by block
    std::vector<Edge> entries;    // from a cold arm into the region's hot blocks
};

class Parting {
public:
    explicit Parting(il::Function& fn) : fn_(fn), cfg_(fn), dom_(cfg_), loops_(cfg_, dom_), live_(fn, cfg_) {}

    // Parts the first region worth it, by loop from the innermost, then the
    // code outside every loop. `tried` holds the headers (kNoBlock: no loop)
    // already looked at; false when none is left.
    bool one(std::vector<BlockId>& tried, size_t& budget, bool& changed) {
        std::vector<uint32_t> order;
        for (uint32_t l = 0; l < loops_.loops().size(); ++l) order.push_back(l);
        std::stable_sort(order.begin(), order.end(),
                         [&](uint32_t a, uint32_t b) { return loops_.loop(a).depth > loops_.loop(b).depth; });
        order.push_back(kNoLoop);
        for (uint32_t l : order) {
            const BlockId header = l == kNoLoop ? kNoBlock : loops_.loop(l).header;
            if (std::find(tried.begin(), tried.end(), header) != tried.end()) continue;
            tried.push_back(header);
            std::optional<Region> region = regionOf(l);
            if (!region) continue;
            const size_t size = instructionsOf(fn_, region->blocks);
            if (size > kMaxRegionInstructions || size > budget || !worthIt(l, *region) || !closed(*region)) continue;
            budget -= size;
            part(*region);
            changed = true;
            return true;
        }
        return false;
    }

private:
    bool hot(BlockId b) const { return !fn_.blocks[b].cold; }

    // What a path from `from` runs before its iteration of loop `l` is over;
    // nothing when that holds another loop's header.
    bool reach(BlockId from, uint32_t l, std::vector<uint8_t>& in) const {
        const BlockId header = l == kNoLoop ? kNoBlock : loops_.loop(l).header;
        std::vector<uint8_t> seen = in;
        std::vector<BlockId> work{from};
        seen[from] = 1;
        while (!work.empty()) {
            const BlockId b = work.back();
            work.pop_back();
            if (loops_.innermost(b) != l && !fn_.blocks[b].instructions.empty() && !leaves(b)) return false;
            for (const Edge& e : cfg_.outEdges(b)) {
                if (e.kind == EdgeKind::Throw || e.to == header || seen[e.to]) continue;
                if (loops_.innermost(e.to) != l && !leaves(e.to)) {
                    if (l != kNoLoop && !loops_.loop(l).contains(e.to)) continue;  // the loop's exit
                    return false;
                }
                seen[e.to] = 1;
                work.push_back(e.to);
            }
        }
        in = std::move(seen);
        return true;
    }

    // Goes nowhere by a normal edge.
    bool leaves(BlockId b) const {
        const Op op = fn_.blocks[b].instructions.back().op;
        return op != Op::Jump && op != Op::Branch;
    }

    std::optional<Region> regionOf(uint32_t l) const {
        Region r;
        r.in.assign(fn_.blocks.size(), 0);
        for (BlockId b : cfg_.rpo()) {
            if (hot(b) || loops_.innermost(b) != l) continue;
            for (const Edge& e : cfg_.outEdges(b)) {
                if (e.kind == EdgeKind::Throw || !hot(e.to) || loops_.innermost(e.to) != l) continue;
                if (l != kNoLoop && loops_.loop(l).header == e.to) continue;
                if (reach(e.to, l, r.in)) r.entries.push_back(e);
            }
        }
        if (r.entries.empty()) return std::nullopt;
        for (BlockId b : cfg_.rpo()) {
            if (!r.in[b]) continue;
            if (b == 0) return std::nullopt;
            r.blocks.push_back(b);
        }
        return r;
    }

    // Some hot block of the region asks what a hot block before it has asked.
    // (In reverse postorder, not by dominance: a path through an arm goes
    // round the block that asked first, which is what parting mends.)
    bool worthIt(uint32_t l, const Region& r) const {
        std::set<std::pair<Op, ValueId>> asked;
        for (BlockId b : cfg_.rpo()) {
            if (!hot(b) || loops_.innermost(b) != l) continue;
            for (const il::Instruction& inst : fn_.blocks[b].instructions) {
                if (!asksAgain(inst.op) || inst.operands.empty()) continue;
                if (!asked.emplace(inst.op, inst.operands[0]).second && r.in[b]) return true;
            }
        }
        return false;
    }

    // Nothing the region defines is used past it but as an edge's argument,
    // which the copy passes for itself.
    bool closed(const Region& r) const {
        std::vector<uint8_t> defined(fn_.valueCount, 0);
        for (BlockId b : r.blocks) {
            for (const il::BlockParam& p : fn_.blocks[b].params) defined[p.id] = 1;
            for (const il::Instruction& inst : fn_.blocks[b].instructions) {
                if (inst.result != kNoValue) defined[inst.result] = 1;
            }
        }
        std::vector<uint8_t> seen(fn_.blocks.size(), 0);
        for (BlockId b : r.blocks) {
            for (const Edge& e : cfg_.outEdges(b)) {
                if ((e.kind != EdgeKind::Throw && r.in[e.to]) || seen[e.to]) continue;
                seen[e.to] = 1;
                for (ValueId v : live_.liveIn(e.to)) {
                    if (v < defined.size() && defined[v]) return false;
                }
            }
        }
        return true;
    }

    void part(const Region& r) {
        const DefUse defs(fn_);
        CloneMap map;
        cloneBlocks(fn_, r.blocks, fn_, map);

        const size_t blockCount = cfg_.size();
        std::vector<std::vector<Edge>> entering(blockCount);
        for (const Edge& e : r.entries) entering[e.to].push_back(e);

        // now[b][v]: what stands for v, a value the region defines, at the
        // end of b's copy.
        std::vector<std::map<ValueId, ValueId>> now(blockCount);
        for (BlockId b : r.blocks) {
            il::Block& copy = fn_.blocks[map.block(b)];
            copy.cold = true;
            std::vector<ValueId> added;
            for (ValueId v : live_.liveIn(b)) {
                if (map.value(v) == kNoValue || !r.in[defs.def(v).block]) continue;
                ValueId same = kNoValue;
                bool several = false;
                const auto from = [&](ValueId w) {
                    several = several || (same != kNoValue && same != w);
                    same = w;
                };
                if (!entering[b].empty()) from(v);
                for (const Edge& e : cfg_.inEdges(b)) {
                    if (e.kind != EdgeKind::Throw && r.in[e.from]) from(now[e.from].at(v));
                }
                if (several) {
                    same = fn_.valueCount++;
                    copy.params.push_back({same, defs.type(v)});
                    added.push_back(v);
                }
                now[b][v] = same;
            }
            // The clone names the region's copies; here one may be the
            // original yet, or a parameter.
            std::map<ValueId, ValueId> rename;
            for (const auto& [v, w] : now[b]) {
                if (map.value(v) != w) rename.emplace(map.value(v), w);
            }
            if (!rename.empty()) {
                const auto apply = [&](std::vector<ValueId>& ids) {
                    for (ValueId& id : ids) {
                        if (const auto it = rename.find(id); it != rename.end()) id = it->second;
                    }
                };
                for (il::Instruction& inst : copy.instructions) {
                    apply(inst.operands);
                    apply(inst.target.args);
                    apply(inst.elseTarget.args);
                }
            }
            for (const il::BlockParam& p : fn_.blocks[b].params) now[b][p.id] = map.value(p.id);
            for (const il::Instruction& inst : fn_.blocks[b].instructions) {
                if (inst.result != kNoValue) now[b][inst.result] = map.value(inst.result);
            }

            for (const Edge& e : entering[b]) {
                il::BlockTarget& target = *edgeTarget(fn_, e);
                target.block = map.block(b);
                target.args.insert(target.args.end(), added.begin(), added.end());
            }
            if (added.empty()) continue;
            for (const Edge& e : cfg_.inEdges(b)) {
                if (e.kind == EdgeKind::Throw || !r.in[e.from]) continue;
                il::BlockTarget& target = *edgeTarget(fn_, {map.block(e.from), map.block(b), e.kind});
                for (ValueId v : added) target.args.push_back(now[e.from].at(v));
            }
        }
    }

    il::Function& fn_;
    const Cfg cfg_;
    const DomTree dom_;
    const LoopForest loops_;
    const Liveness live_;
};

}  // namespace

bool runColdParting(JobContext& ctx) {
    il::Function& fn = ctx.fn;
    if (!fn.isSpeculated()) return false;
    bool asks = false;
    for (const il::Block& b : fn.blocks) {
        for (const il::Instruction& inst : b.instructions) asks = asks || asksAgain(inst.op);
    }
    if (!asks) return false;
    bool changed = false;
    size_t budget = kMaxFunctionInstructions;
    std::vector<BlockId> tried;
    while (Parting(fn).one(tried, budget, changed)) ++ctx.stats.regionsParted;
    // Last, as it numbers the blocks anew and `tried` names them.
    if (changed) ctx.stats.blocksRemoved += removeUnreachableBlocks(fn);
    return changed;
}

}  // namespace bronze::opt::redundancy
