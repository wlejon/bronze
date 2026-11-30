// Preheader hoisting of masked/upper-bounded `in.bounds` guards (Job 4b).
//
// Inside a loop over a fixed-size table or register file (`x[rs1]` where
// `rs1 = insn & 31`, or `win[p & 32767]`), each access emits `in.bounds x, n`
// against a loop-invariant length `n`. Unlike an affine induction index, `x`
// is arbitrary bit-twiddled data, so standard LICM cannot hoist the guard
// itself. Instead, when `x` has a small constant non-negative upper bound `M`
// (0 <= M <= 65535), testing `in.bounds (const.i32 M), n` once in the loop
// preheader (with `Leave` to the loop entry on failure) proves `ConstBound(n >= M)`
// throughout the loop so job 2 (`tests.cpp`) folds every in-loop bounds check.

#include "opt/redundancy/jobs.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <vector>

#include "il/effects.h"
#include "opt/core/cfg.h"
#include "opt/core/cfg_edit.h"
#include "opt/core/edge_facts.h"
#include "opt/core/fact_env.h"
#include "opt/core/loops.h"
#include "opt/core/uses.h"
#include "opt/redundancy/tests.h"

namespace bronze::opt::redundancy {

namespace {

using il::Op;

constexpr int32_t kMaxHoistedMaskBound = 65535;

bool endsInLeave(const il::Block& block) {
    return !block.instructions.empty() && block.instructions.back().op == Op::Leave;
}

bool hasCacheFill(const il::Block& block) {
    for (const il::Instruction& inst : block.instructions) {
        if (inst.op == Op::ProtoPublish || inst.op == Op::MemberPublish) return true;
    }
    return false;
}

bool loopHasBarrier(const il::Function& fn, const Loop& loop) {
    for (BlockId b : loop.blocks) {
        for (const il::Instruction& inst : fn.blocks[b].instructions) {
            if (il::effectsOf(inst).barrier) return true;
        }
    }
    return false;
}

void ensurePreheaders(il::Function& fn) {
    const size_t bound = fn.blocks.size() + 1;
    for (size_t round = 0; round < bound; ++round) {
        const Cfg cfg(fn);
        const DomTree dom(cfg);
        const LoopForest loops(cfg, dom);
        bool made = false;
        for (uint32_t i = 0; i < loops.loops().size() && !made; ++i) {
            if (loops.preheader(cfg, i) != kNoBlock) continue;
            made = ensurePreheader(fn, cfg, loops, i) != kNoBlock;
        }
        if (!made) return;
    }
}

bool isInvariantAtPreheader(const Loop& loop, const DomTree& dom, const DefUse& defs,
                            ValueId v, BlockId preheader) {
    const DefSite& d = defs.def(v);
    switch (d.kind) {
        case DefSite::Kind::Param:
            return true;
        case DefSite::Kind::BlockParam:
        case DefSite::Kind::Instruction:
            return !loop.contains(d.block) && (d.block == preheader || dom.dominates(d.block, preheader));
        case DefSite::Kind::None:
            return false;
    }
    return false;
}

uint32_t nextLoop(const LoopForest& loops, const std::vector<BlockId>& done) {
    uint32_t best = kNoLoop;
    for (uint32_t i = 0; i < loops.loops().size(); ++i) {
        const Loop& l = loops.loop(i);
        if (std::find(done.begin(), done.end(), l.header) != done.end()) continue;
        if (best == kNoLoop || l.depth > loops.loop(best).depth ||
            (l.depth == loops.loop(best).depth && l.header < loops.loop(best).header)) {
            best = i;
        }
    }
    return best;
}

// Replaces `tail`'s terminating jump with `in.bounds (const maxBound), length`:
// continuing to `cont` (carrying the original jump) or exiting via `exit` (`Leave`).
BlockId emitBoundGuard(il::Function& fn, BlockId tail, ValueId length, int32_t maxBound,
                       const LeaveTarget& target) {
    const BlockId handler = fn.blocks[tail].handler;
    const bool cold = fn.blocks[tail].cold;
    il::Instruction jump = std::move(fn.blocks[tail].instructions.back());
    fn.blocks[tail].instructions.pop_back();

    const ValueId boundVal = newValue(fn);
    il::Instruction cInst;
    cInst.op = Op::ConstI32;
    cInst.type = il::Type::I32;
    cInst.result = boundVal;
    cInst.immI32 = maxBound;
    fn.blocks[tail].instructions.push_back(std::move(cInst));

    const ValueId ok = newValue(fn);
    il::Instruction ibInst;
    ibInst.op = Op::InBounds;
    ibInst.type = il::Type::Bool;
    ibInst.result = ok;
    ibInst.operands = {boundVal, length};
    fn.blocks[tail].instructions.push_back(std::move(ibInst));

    // newBlock may reallocate fn.blocks: work with BlockIds only from here.
    const BlockId cont = newBlock(fn).id;
    fn.blocks[cont].handler = handler;
    fn.blocks[cont].cold = cold;
    fn.blocks[cont].instructions.push_back(std::move(jump));

    const BlockId exit = newBlock(fn).id;
    fn.blocks[exit].handler = handler;
    fn.blocks[exit].cold = true;
    std::vector<ValueId> state = target.buildState(fn, exit);
    il::Instruction leave;
    leave.op = Op::Leave;
    leave.calleeIndex = fn.speculatedFrom;
    leave.immI32 = static_cast<int32_t>(target.resumeId);
    leave.keyIndex = target.kind;
    leave.operands = std::move(state);
    fn.blocks[exit].instructions.push_back(std::move(leave));

    il::Instruction br;
    br.op = Op::Branch;
    br.operands = {ok};
    br.target.block = cont;
    br.elseTarget.block = exit;
    fn.blocks[tail].instructions.push_back(std::move(br));
    return cont;
}

struct HoistCandidate {
    int32_t maxBound = 0;
    bool optimistic = false;
};

std::optional<int64_t> constNonNegIntArg(const ValueView& values, ValueId v) {
    const il::Instruction* d = values.def(v);
    for (int depth = 0; depth < 4 && d != nullptr; ++depth) {
        if ((d->op == Op::Box || d->op == Op::I32ToF64) && d->operands.size() == 1) {
            d = values.def(d->operands[0]);
            continue;
        }
        break;
    }
    if (d == nullptr) return std::nullopt;
    if (d->op == Op::ConstI32 && d->immI32 >= 0) {
        return static_cast<int64_t>(d->immI32);
    }
    if (d->op == Op::ConstF64 && std::isfinite(d->immF64) && d->immF64 >= 0.0 &&
        d->immF64 <= static_cast<double>(std::numeric_limits<int32_t>::max()) &&
        std::trunc(d->immF64) == d->immF64) {
        return static_cast<int64_t>(d->immF64);
    }
    return std::nullopt;
}

bool knownLengthAtMost(const ValueView& values, ValueId len, int64_t need) {
    const il::Instruction* lenDef = values.def(len);
    if (lenDef == nullptr || lenDef->operands.size() != 1) return false;
    if (lenDef->op != Op::TypedLength && lenDef->op != Op::ArrayLength) return false;
    const il::Instruction* arrDef = values.def(lenDef->operands[0]);
    if (arrDef == nullptr) return false;
    if (arrDef->op == Op::Construct && arrDef->operands.size() == 2) {
        if (const std::optional<int64_t> n = constNonNegIntArg(values, arrDef->operands[1])) {
            return *n <= need;
        }
    } else if (arrDef->op == Op::CreateArray) {
        return arrDef->immI32 >= 0 && static_cast<int64_t>(arrDef->immI32) <= need;
    } else if (arrDef->op == Op::ArrayLiteral) {
        return static_cast<int64_t>(arrDef->operands.size()) <= need;
    }
    return false;
}

bool processLoop(JobContext& ctx, uint32_t loopIndex) {
    il::Function& fn = ctx.fn;
    const Cfg cfg(fn);
    const DomTree dom(cfg);
    const LoopForest loops(cfg, dom);
    if (loopIndex >= loops.loops().size()) return false;
    const Loop& loop = loops.loop(loopIndex);
    const BlockId preheader = loops.preheader(cfg, loopIndex);
    if (loop.header == 0 || preheader == kNoBlock || loopHasBarrier(fn, loop)) return false;

    const DefUse defs(fn);
    const ValueView values(fn, defs);
    std::map<ValueId, HoistCandidate> candidates;

    for (BlockId b : loop.blocks) {
        if (loops.innermost(b) != loopIndex) continue;
        const auto& insts = fn.blocks[b].instructions;
        if (insts.empty()) continue;
        const il::Instruction& term = insts.back();
        if (term.op != Op::Branch || term.operands.size() != 1) continue;
        const BlockId thenBlock = term.target.block;
        const BlockId elseBlock = term.elseTarget.block;
        if (thenBlock == elseBlock || endsInLeave(fn.blocks[thenBlock]) || !endsInLeave(fn.blocks[elseBlock])) {
            continue;
        }
        if (hasCacheFill(fn.blocks[elseBlock])) continue;
        const il::Instruction* ib = defs.defInstIs(fn, term.operands[0], Op::InBounds);
        if (ib == nullptr || ib->operands.size() != 2 || ib->immI32 < 0) continue;

        const ValueId idx = ib->operands[0];
        const ValueId len = ib->operands[1];
        if (!isInvariantAtPreheader(loop, dom, defs, len, preheader)) continue;
        const std::optional<int32_t> upper = constNonNegUpperBound(values, idx);
        if (!upper) continue;
        const int64_t need = static_cast<int64_t>(*upper) + ib->immI32;
        if (need < 0 || need > kMaxHoistedMaskBound) continue;
        if (knownLengthAtMost(values, len, need)) continue;

        const bool opt = fn.blocks[elseBlock].instructions.back().keyIndex == il::kResumeOptimistic;
        auto& entry = candidates[len];
        entry.maxBound = std::max(entry.maxBound, static_cast<int32_t>(need));
        entry.optimistic = entry.optimistic || opt;
    }
    if (candidates.empty()) return false;

    // Filter out bounds already proven on entry to (or at the end of) the preheader.
    FactEnv env;
    bool havePreheaderFacts = false;
    walkWithFacts(fn, cfg, dom, defs, env, [&](BlockId b, FactEnv& facts) {
        if (havePreheaderFacts) return;
        for (const il::Instruction& inst : fn.blocks[b].instructions) facts.stepOver(inst);
        if (b == preheader) {
            for (auto it = candidates.begin(); it != candidates.end();) {
                if (facts.constInBounds(it->first, it->second.maxBound)) {
                    it = candidates.erase(it);
                } else {
                    ++it;
                }
            }
            havePreheaderFacts = true;
        }
    });
    if (candidates.empty()) return false;

    std::optional<LeaveTarget> targets[2];
    bool asked[2] = {false, false};
    auto getTarget = [&](bool optimistic) -> const std::optional<LeaveTarget>& {
        const int k = optimistic ? 1 : 0;
        if (!asked[k]) {
            asked[k] = true;
            targets[k] = ctx.options.preheaderResume(fn, loop.header, preheader,
                                                     [&](ValueId v) { return ctx.current(v); }, optimistic);
            if (targets[k] && !targets[k]->buildState) targets[k].reset();
        }
        return targets[k];
    };

    BlockId tail = preheader;
    bool changed = false;
    for (const auto& [len, cand] : candidates) {
        const std::optional<LeaveTarget>& target = getTarget(cand.optimistic);
        if (!target) continue;
        tail = emitBoundGuard(fn, tail, len, cand.maxBound, *target);
        ++ctx.stats.guardsHoisted;
        changed = true;
    }
    return changed;
}

}  // namespace

bool runMaskedBoundsHoisting(JobContext& ctx) {
    il::Function& fn = ctx.fn;
    if (!fn.isSpeculated() || !ctx.options.preheaderResume || fn.blocks.empty()) return false;
    ensurePreheaders(fn);
    std::vector<BlockId> done;
    bool changed = false;
    const size_t bound = fn.blocks.size() + 1;
    for (size_t round = 0; round < bound; ++round) {
        const Cfg cfg(fn);
        const DomTree dom(cfg);
        const LoopForest loops(cfg, dom);
        const uint32_t next = nextLoop(loops, done);
        if (next == kNoLoop) break;
        done.push_back(loops.loop(next).header);
        changed |= processLoop(ctx, next);
    }
    return changed;
}

}  // namespace bronze::opt::redundancy
