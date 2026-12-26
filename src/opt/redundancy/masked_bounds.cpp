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
#include "opt/redundancy/index_facts.h"
#include "opt/redundancy/tests.h"

namespace bronze::opt::redundancy {

namespace {

using il::Op;

constexpr int32_t kMaxHoistedMaskBound = 65535;
constexpr size_t kMaxAffineGuardsPerLoop = 8;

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
    unprotectLeave(fn, exit);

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

struct AffineKey {
    ValueId base = kNoValue;
    ValueId inv = kNoValue;
    ValueId limit = kNoValue;
    ValueId len = kNoValue;
    auto operator<=>(const AffineKey&) const = default;
};

struct AffineCandidate {
    ValueId base = kNoValue;
    ValueId inv = kNoValue;
    ValueId limit = kNoValue;
    ValueId len = kNoValue;
    bool optimistic = false;
};

ValueId emitBinOp(il::Function& fn, BlockId b, Op op, ValueId a, ValueId rhs, il::Type ty) {
    const ValueId res = newValue(fn);
    il::Instruction inst;
    inst.op = op;
    inst.type = ty;
    inst.result = res;
    inst.operands = {a, rhs};
    fn.blocks[b].instructions.push_back(std::move(inst));
    return res;
}

BlockId splitWithBranch(il::Function& fn, BlockId cur, ValueId cond, BlockId onTrue, BlockId onFalse) {
    il::Instruction br;
    br.op = Op::Branch;
    br.operands = {cond};
    br.target.block = onTrue;
    br.elseTarget.block = onFalse;
    fn.blocks[cur].instructions.push_back(std::move(br));
    return onTrue != kNoBlock ? onTrue : onFalse;
}

BlockId emitAffineGuard(il::Function& fn, BlockId tail, const AffineCandidate& cand, const LeaveTarget& target) {
    const BlockId handler = fn.blocks[tail].handler;
    const bool cold = fn.blocks[tail].cold;
    il::Instruction jump = std::move(fn.blocks[tail].instructions.back());
    fn.blocks[tail].instructions.pop_back();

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
    unprotectLeave(fn, exit);

    auto makeCont = [&]() {
        const BlockId c = newBlock(fn).id;
        fn.blocks[c].handler = handler;
        fn.blocks[c].cold = cold;
        return c;
    };

    BlockId cur = tail;
    ValueId effBase = cand.base;
    if (cand.inv != kNoValue) {
        const ValueId ovf = emitBinOp(fn, cur, Op::SubWouldOvf, cand.base, cand.inv, il::Type::Bool);
        const BlockId cont0 = makeCont();
        splitWithBranch(fn, cur, ovf, exit, cont0);
        cur = cont0;
        effBase = emitBinOp(fn, cur, Op::Sub, cand.base, cand.inv, il::Type::I32);
    }

    const ValueId zero = newValue(fn);
    il::Instruction cInst;
    cInst.op = Op::ConstI32;
    cInst.type = il::Type::I32;
    cInst.result = zero;
    cInst.immI32 = 0;
    fn.blocks[cur].instructions.push_back(std::move(cInst));

    const ValueId g1 = emitBinOp(fn, cur, Op::CmpGe, effBase, zero, il::Type::Bool);
    const BlockId cont1 = makeCont();
    splitWithBranch(fn, cur, g1, cont1, exit);

    const ValueId g2 = emitBinOp(fn, cont1, Op::CmpLe, effBase, cand.len, il::Type::Bool);
    const BlockId cont2 = makeCont();
    splitWithBranch(fn, cont1, g2, cont2, exit);

    const ValueId avail = emitBinOp(fn, cont2, Op::Sub, cand.len, effBase, il::Type::I32);
    const ValueId g3 = emitBinOp(fn, cont2, Op::CmpLe, cand.limit, avail, il::Type::Bool);
    const BlockId cont3 = makeCont();
    splitWithBranch(fn, cont2, g3, cont3, exit);

    fn.blocks[cont3].instructions.push_back(std::move(jump));
    return cont3;
}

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
    const IndexFacts indexFacts(fn, cfg, dom, defs);
    auto defOf = [&](ValueId v) { return values.def(v); };
    std::map<ValueId, HoistCandidate> candidates;
    std::map<AffineKey, bool> affineCandidates;

    auto recordAffine = [&](ValueId base, ValueId inv, ValueId limit, ValueId len, bool opt) {
        if (!isInvariantAtPreheader(loop, dom, defs, base, preheader) ||
            !isInvariantAtPreheader(loop, dom, defs, limit, preheader) ||
            defs.type(limit) != il::Type::I32) {
            return false;
        }
        if (inv != kNoValue && !isInvariantAtPreheader(loop, dom, defs, inv, preheader)) return false;
        if (inv == kNoValue && limit == len) {
            if (const il::Instruction* kb = defOf(base); kb != nullptr && kb->op == Op::ConstI32 && kb->immI32 >= 0) {
                return false;
            }
        }
        const AffineKey key{base, inv, limit, len};
        affineCandidates[key] |= opt;
        return true;
    };

    FactEnv env;
    std::vector<Fact> atPreheaderEnd;
    bool havePreheaderFacts = false;
    walkWithFacts(fn, cfg, dom, defs, env, [&](BlockId b, FactEnv& facts) {
        for (Fact f : indexFacts.onEntry(b)) facts.add(f);
        const auto& insts = fn.blocks[b].instructions;
        for (size_t i = 0; i + 1 < insts.size(); ++i) facts.stepOver(insts[i]);

        if (loops.innermost(b) == loopIndex && !insts.empty()) {
            const il::Instruction& term = insts.back();
            if (term.op == Op::Branch && term.operands.size() == 1) {
                const BlockId thenBlock = term.target.block;
                const BlockId elseBlock = term.elseTarget.block;
                const il::Instruction* ib = defs.defInstIs(fn, term.operands[0], Op::InBounds);
                if (thenBlock != elseBlock && !endsInLeave(fn.blocks[thenBlock]) && endsInLeave(fn.blocks[elseBlock]) &&
                    !hasCacheFill(fn.blocks[elseBlock]) && ib != nullptr && ib->operands.size() == 2 &&
                    ib->immI32 >= 0 && isInvariantAtPreheader(loop, dom, defs, ib->operands[1], preheader)) {
                    const ValueId idx = ib->operands[0];
                    const ValueId len = ib->operands[1];
                    const bool opt = fn.blocks[elseBlock].instructions.back().keyIndex == il::kResumeOptimistic;
                    std::optional<int32_t> upper = constNonNegUpperBound(values, idx);
                    if (!upper) {
                        for (ValueId lim : indexFacts.limitsAt(b, idx)) {
                            if (const il::Instruction* k = defOf(lim);
                                k != nullptr && k->op == Op::ConstI32 && k->immI32 > 0) {
                                const int32_t bound = k->immI32 - 1;
                                if (!upper || bound < *upper) upper = bound;
                            }
                        }
                    }
                    if (upper) {
                        const int64_t need = static_cast<int64_t>(*upper) + ib->immI32;
                        if (need >= 0 && need <= kMaxHoistedMaskBound && !knownLengthAtMost(values, len, need)) {
                            auto& entry = candidates[len];
                            entry.maxBound = std::max(entry.maxBound, static_cast<int32_t>(need));
                            entry.optimistic = entry.optimistic || opt;
                        }
                    } else if (ib->immI32 == 0) {
                        const il::Instruction* d = values.def(idx);
                        if (d != nullptr && d->op == Op::Add && d->type == il::Type::I32 && d->operands.size() == 2) {
                            for (int side = 0; side < 2; ++side) {
                                const ValueId i = d->operands[side];
                                const ValueId base = d->operands[1 - side];
                                bool recorded = false;
                                for (ValueId limit : indexFacts.limitsAt(b, i)) {
                                    if (recordAffine(base, kNoValue, limit, len, opt)) {
                                        recorded = true;
                                        break;
                                    }
                                }
                                if (recorded) break;
                            }
                        } else if (d != nullptr && d->op == Op::Sub && d->type == il::Type::I32 &&
                                   d->operands.size() == 2) {
                            const ValueId inv = d->operands[1];
                            const il::Instruction* dt = values.def(d->operands[0]);
                            if (dt != nullptr && dt->op == Op::Add && dt->type == il::Type::I32 &&
                                dt->operands.size() == 2) {
                                for (int side = 0; side < 2; ++side) {
                                    const ValueId i = dt->operands[side];
                                    const ValueId base = dt->operands[1 - side];
                                    bool recorded = false;
                                    for (ValueId limit : indexFacts.limitsAt(b, i)) {
                                        if (recordAffine(base, inv, limit, len, opt)) {
                                            recorded = true;
                                            break;
                                        }
                                    }
                                    if (recorded) break;
                                }
                            }
                        }
                    }
                }
            }
        }
        if (!insts.empty()) facts.stepOver(insts.back());
        if (b == preheader) {
            atPreheaderEnd = facts.live();
            havePreheaderFacts = true;
        }
    });
    if ((candidates.empty() && affineCandidates.empty()) || !havePreheaderFacts) return false;

    FactEnv preheaderFacts;
    preheaderFacts.push();
    preheaderFacts.addAll(atPreheaderEnd);
    for (auto it = candidates.begin(); it != candidates.end();) {
        if (preheaderFacts.constInBounds(it->first, it->second.maxBound)) {
            it = candidates.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = affineCandidates.begin(); it != affineCandidates.end();) {
        const AffineKey& k = it->first;
        const bool alreadyProven = k.inv == kNoValue
                                       ? preheaderFacts.affineSpanFits(k.base, k.limit, k.len, defOf)
                                       : preheaderFacts.affineSubSpanFits(k.base, k.inv, k.limit, k.len, defOf);
        if (alreadyProven) {
            it = affineCandidates.erase(it);
        } else {
            ++it;
        }
    }
    if (candidates.empty() && affineCandidates.empty()) return false;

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
    size_t affineEmitted = 0;
    for (const auto& [key, opt] : affineCandidates) {
        if (affineEmitted >= kMaxAffineGuardsPerLoop) break;
        const std::optional<LeaveTarget>& target = getTarget(opt);
        if (!target) continue;
        tail = emitAffineGuard(fn, tail, AffineCandidate{key.base, key.inv, key.limit, key.len, opt}, *target);
        ++ctx.stats.guardsHoisted;
        ++affineEmitted;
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
