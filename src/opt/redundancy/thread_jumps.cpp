// Known-branch jump threading on CFG join blocks.
//
// Short-circuit expressions (`a && b`, `a || b`, conditional expressions) lower
// to join blocks that take the branch value as a parameter:
//   Form A: `blk(%p: bool, ...): br %p, T(args), E(args)`
//   Form B: `blk(%p: dynamic, ...): %q = unbox.bool %p; br %q, T(args), E(args)`
//
// When an incoming edge passes a condition value whose truthiness is already
// known statically on that edge (a constant, a `box.bool`/`box.i32`/`box.f64`/
// nullish literal, or the condition/negation of the predecessor's own `br`),
// retargeting the edge directly to T or E eliminates the redundant join test
// and lets dominating guards reach loop latches (enabling LICM ParamGuard and
// scalar loop-parameter unboxing).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "opt/core/cfg.h"
#include "opt/core/cfg_edit.h"
#include "opt/core/clone.h"
#include "opt/core/uses.h"
#include "opt/redundancy/jobs.h"

namespace bronze::opt::redundancy {

namespace {

using il::Op;
using il::Type;

constexpr uint32_t kMaxRounds = 16;
constexpr int kMaxNegationDepth = 4;

struct BranchJoin {
    uint32_t condParamIdx = 0;
    bool unboxBool = false;
    ValueId unboxResult = kNoValue;
};

std::optional<uint32_t> findParamIndex(const il::Block& blk, ValueId id, Type expectedType) {
    for (uint32_t i = 0; i < blk.params.size(); ++i) {
        if (blk.params[i].id == id && blk.params[i].type == expectedType) return i;
    }
    return std::nullopt;
}

bool matchBranchJoin(const il::Block& blk, BranchJoin& out) {
    if (blk.instructions.size() == 1) {
        const il::Instruction& term = blk.instructions[0];
        if (term.op != Op::Branch || term.operands.empty()) return false;
        const std::optional<uint32_t> idx = findParamIndex(blk, term.operands[0], Type::Bool);
        if (!idx) return false;
        out = {*idx, false, kNoValue};
        return true;
    }
    if (blk.instructions.size() == 2) {
        const il::Instruction& unbox = blk.instructions[0];
        const il::Instruction& term = blk.instructions[1];
        if (unbox.op != Op::Unbox || unbox.type != Type::Bool || unbox.operands.size() != 1 ||
            unbox.result == kNoValue) {
            return false;
        }
        if (term.op != Op::Branch || term.operands.empty() || term.operands[0] != unbox.result) {
            return false;
        }
        const std::optional<uint32_t> idx = findParamIndex(blk, unbox.operands[0], Type::Dynamic);
        if (!idx) return false;
        out = {*idx, true, unbox.result};
        return true;
    }
    return false;
}

// Strips `cmp.eq %x, <const bool k>` / `cmp.ne %x, <const bool k>` wrappers
// around a Bool value, returning `{base, invert}` where `base` equals `v ^ invert`.
std::pair<ValueId, bool> unwrapBoolNegation(const il::Function& fn, const DefUse& defs, ValueId v) {
    bool invert = false;
    for (int depth = 0; depth < kMaxNegationDepth; ++depth) {
        const il::Instruction* d = defs.defInst(fn, v);
        if (d == nullptr || (d->op != Op::CmpEq && d->op != Op::CmpNe) || d->operands.size() != 2) break;
        bool matched = false;
        for (int flip = 0; flip < 2; ++flip) {
            const ValueId constId = d->operands[flip ? 0 : 1];
            const ValueId other = d->operands[flip ? 1 : 0];
            const il::Instruction* k = defs.defInstIs(fn, constId, Op::ConstBool);
            if (k == nullptr || defs.type(other) != Type::Bool) continue;
            const bool kVal = k->immI32 != 0;
            const bool sameTruth = (d->op == Op::CmpEq) ? kVal : !kVal;
            if (!sameTruth) invert = !invert;
            v = other;
            matched = true;
            break;
        }
        if (!matched) break;
    }
    return {v, invert};
}

std::optional<bool> knownBoolOnEdge(const il::Function& fn, const DefUse& defs, const Edge& e,
                                    ValueId val, bool unboxBool) {
    if (unboxBool) {
        if (const il::Instruction* d = defs.defInst(fn, val)) {
            if (d->op == Op::ConstUndefined || d->op == Op::ConstNull) return false;
            if (d->op == Op::Box && d->operands.size() == 1) {
                if (d->boxType == Type::Bool) {
                    val = d->operands[0];
                    unboxBool = false;
                } else if (d->boxType == Type::I32) {
                    if (const il::Instruction* c = defs.defInstIs(fn, d->operands[0], Op::ConstI32)) {
                        return c->immI32 != 0;
                    }
                } else if (d->boxType == Type::F64) {
                    if (const il::Instruction* c = defs.defInstIs(fn, d->operands[0], Op::ConstF64)) {
                        return !(std::isnan(c->immF64) || c->immF64 == 0.0);
                    }
                }
            }
        }
    }

    if (unboxBool) {
        if (e.kind != EdgeKind::BranchThen && e.kind != EdgeKind::BranchElse) return std::nullopt;
        const il::Instruction& pTerm = fn.blocks[e.from].instructions.back();
        if (pTerm.operands.empty()) return std::nullopt;
        const bool edgeVal = (e.kind == EdgeKind::BranchThen);
        const auto [condBase, condInvert] = unwrapBoolNegation(fn, defs, pTerm.operands[0]);
        if (const il::Instruction* cd = defs.defInst(fn, condBase);
            cd != nullptr && cd->op == Op::Unbox && cd->type == Type::Bool && cd->operands.size() == 1 &&
            cd->operands[0] == val) {
            return edgeVal ^ condInvert;
        }
        return std::nullopt;
    }

    const auto [valBase, valInvert] = unwrapBoolNegation(fn, defs, val);
    if (const il::Instruction* k = defs.defInstIs(fn, valBase, Op::ConstBool)) {
        return (k->immI32 != 0) ^ valInvert;
    }
    if (e.kind == EdgeKind::BranchThen || e.kind == EdgeKind::BranchElse) {
        const il::Instruction& pTerm = fn.blocks[e.from].instructions.back();
        if (pTerm.operands.empty()) return std::nullopt;
        const bool edgeVal = (e.kind == EdgeKind::BranchThen);
        const auto [condBase, condInvert] = unwrapBoolNegation(fn, defs, pTerm.operands[0]);
        if (valBase == condBase) return edgeVal ^ condInvert ^ valInvert;
    }
    return std::nullopt;
}

// Whether any block marked in `useBlocks` is reachable from `dst` without
// passing through `m` (normal and throw edges via `cfg.succs`).
bool paramUseReachableFrom(const Cfg& cfg, BlockId m, BlockId dst,
                           const std::vector<uint8_t>& useBlocks) {
    if (dst >= useBlocks.size()) return false;
    std::vector<uint8_t> seen(useBlocks.size(), 0);
    std::vector<BlockId> work;
    seen[dst] = 1;
    work.push_back(dst);
    while (!work.empty()) {
        const BlockId cur = work.back();
        work.pop_back();
        if (useBlocks[cur]) return true;
        for (BlockId succ : cfg.succs(cur)) {
            if (succ == m || succ >= seen.size() || seen[succ]) continue;
            seen[succ] = 1;
            work.push_back(succ);
        }
    }
    return false;
}

// A block that ends in a `leave` and takes no parameters.
bool isExit(const il::Block& blk) {
    return blk.params.empty() && blk.instructions.back().op == Op::Leave;
}

bool threadOneRound(JobContext& ctx) {
    il::Function& fn = ctx.fn;
    const size_t blockCount = fn.blocks.size();
    const Cfg cfg(fn);
    const DomTree dom(cfg);
    const DefUse defs(fn);

    std::vector<uint8_t> isHandler(blockCount, 0);
    for (const il::Block& blk : fn.blocks) {
        if (blk.handler != kNoBlock && blk.handler < isHandler.size()) isHandler[blk.handler] = 1;
    }
    std::vector<uint8_t> editedPred(blockCount, 0);
    std::vector<uint8_t> threadedThrough(blockCount, 0);
    bool roundChanged = false;

    for (BlockId m = 1; m < blockCount; ++m) {
        if (!cfg.reachable(m) || isHandler[m] || editedPred[m]) continue;
        BranchJoin join;
        if (!matchBranchJoin(fn.blocks[m], join)) continue;
        if (join.unboxBool && defs.uses(join.unboxResult).size() != 1) continue;

        bool isLoopHeader = false;
        for (const Edge& e : cfg.inEdges(m)) {
            if (dom.dominates(m, e.from)) {
                isLoopHeader = true;
                break;
            }
        }
        if (isLoopHeader) continue;

        std::vector<uint8_t> outsideUseBlocks;
        bool paramsUsedOutsideM = false;
        for (const il::BlockParam& p : fn.blocks[m].params) {
            for (const UseSite& u : defs.uses(p.id)) {
                if (u.block != m) {
                    if (!paramsUsedOutsideM) {
                        outsideUseBlocks.assign(blockCount, 0);
                        paramsUsedOutsideM = true;
                    }
                    outsideUseBlocks[u.block] = 1;
                }
            }
        }
        int8_t reachThen = -1;
        int8_t reachElse = -1;

        const il::Instruction mTerm = fn.blocks[m].instructions.back();
        const std::vector<il::BlockParam> mParams = fn.blocks[m].params;

        for (const Edge& e : cfg.inEdges(m)) {
            if (e.kind == EdgeKind::Throw || e.from == m || editedPred[e.from] || threadedThrough[e.from]) {
                continue;
            }
            const std::vector<ValueId>& incoming = edgeArgs(fn, e);
            if (incoming.size() != mParams.size()) continue;

            const std::optional<bool> known =
                knownBoolOnEdge(fn, defs, e, incoming[join.condParamIdx], join.unboxBool);
            if (!known) continue;

            const il::BlockTarget& chosen = *known ? mTerm.target : mTerm.elseTarget;
            const BlockId dst = chosen.block;
            if (dst == m) continue;
            if (paramsUsedOutsideM && dom.dominates(m, dst)) {
                int8_t& cached = *known ? reachThen : reachElse;
                if (cached < 0) cached = paramUseReachableFrom(cfg, m, dst, outsideUseBlocks) ? 1 : 0;
                if (cached != 0) {
                    // An exit takes a copy of its own, which names what this
                    // edge passes: the parameters need not reach it.
                    if (!isExit(fn.blocks[dst])) continue;
                    CloneMap map;
                    for (size_t j = 0; j < mParams.size(); ++j) map.mapValue(mParams[j].id, incoming[j]);
                    cloneBlocks(fn, {dst}, fn, map);
                    retargetEdge(fn, e, map.block(dst), {});
                    editedPred[e.from] = 1;
                    threadedThrough[m] = 1;
                    roundChanged = true;
                    continue;
                }
            }

            std::vector<ValueId> newArgs;
            newArgs.reserve(chosen.args.size());
            for (ValueId a : chosen.args) {
                ValueId substituted = a;
                for (size_t j = 0; j < mParams.size(); ++j) {
                    if (mParams[j].id == a) {
                        substituted = incoming[j];
                        break;
                    }
                }
                newArgs.push_back(substituted);
            }

            if (e.kind == EdgeKind::BranchThen || e.kind == EdgeKind::BranchElse) {
                il::Instruction& pTerm = fn.blocks[e.from].instructions.back();
                const il::BlockTarget& other =
                    (e.kind == EdgeKind::BranchThen) ? pTerm.elseTarget : pTerm.target;
                if (other.block == dst) {
                    if (other.args == newArgs) {
                        pTerm.op = Op::Jump;
                        pTerm.operands.clear();
                        pTerm.target.block = dst;
                        pTerm.target.args = std::move(newArgs);
                        pTerm.elseTarget = {};
                        ++ctx.stats.branchesFolded;
                        editedPred[e.from] = 1;
                        threadedThrough[m] = 1;
                        roundChanged = true;
                    }
                    continue;
                }
            }

            retargetEdge(fn, e, dst, std::move(newArgs));
            editedPred[e.from] = 1;
            threadedThrough[m] = 1;
            roundChanged = true;
        }
    }
    return roundChanged;
}

}  // namespace

bool runJumpThreading(JobContext& ctx) {
    const il::Function& fn = ctx.fn;
    // Generic (non-speculated) functions carry type-feedback harvest probes:
    // bypassing a profiled `unbox.bool` on a nullish/constant arm hides those
    // inputs from harvest and causes PGO speculation to emit failing guards
    // before redundancy runs. Keep jump threading to speculated functions.
    if (!fn.isSpeculated()) return false;
    bool hasJoin = false;
    BranchJoin unused;
    for (size_t b = 1; b < fn.blocks.size(); ++b) {
        if (matchBranchJoin(fn.blocks[b], unused)) {
            hasJoin = true;
            break;
        }
    }
    if (!hasJoin) return false;

    bool anyChanged = false;
    for (uint32_t round = 0; round < kMaxRounds; ++round) {
        if (!threadOneRound(ctx)) break;
        anyChanged = true;
        ctx.stats.blocksRemoved += removeUnreachableBlocks(ctx.fn);
    }
    return anyChanged;
}

}  // namespace bronze::opt::redundancy
