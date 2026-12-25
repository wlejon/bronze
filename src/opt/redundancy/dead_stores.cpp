// Job 5: DEAD STORE ELIMINATION, block-local.
//
// A keyed store (`slot.store`, `elem.store`, `env.set`, `env.init.tdz`,
// `module.env.set`, `shape.store`) is dead when a later store in the same block writes the
// same place (location.h sameLocation: same base VALUE, same slot / index /
// depth) and nothing between the two can observe the first:
//   - no instruction whose read may overlap the place (mayOverlap, which
//     ignores immutability: the read of an immutable binding still sees the
//     store that initialized it);
//   - no instruction that can throw: the handler, or the caller the throw
//     reaches, may read the heap the first store left;
//   - no barrier (a resume point reads everything anyway);
//   - for a shape word, no collection point: the collector reads it;
//   - and the second store is in the same block, so no terminator lies
//     between them — a `leave`, a `ret` or a branch to an exit block is a way
//     out that would read everything (G resumes and reads the heap).
// `callsUnknown` reads everything, so the read test covers it.
//
// Deliberately no more than that: stores across blocks need post-dominance
// and the exits of S make almost every path observable.

#include <algorithm>
#include <bit>
#include <vector>

#include "il/effects.h"
#include "opt/core/cfg.h"
#include "opt/core/fact_env.h"
#include "opt/core/uses.h"
#include "opt/redundancy/jobs.h"
#include "opt/redundancy/location.h"

namespace bronze::opt::redundancy {

namespace {

struct FactScope {
    FactEnv& facts;
    explicit FactScope(FactEnv& f) : facts(f) { facts.push(); }
    ~FactScope() { facts.pop(); }
};

// Whether store `i` of `insts` is overwritten, unobserved, later in the block.
bool overwrittenBeforeRead(const std::vector<il::Instruction>& insts, size_t i, const Access& store,
                           const AliasInfo& alias, FactEnv& facts) {
    FactScope scope(facts);
    for (size_t j = i + 1; j < insts.size(); ++j) {
        const il::Instruction& next = insts[j];
        if (il::isTerminator(next.op)) return false;
        const il::Effects e = il::effectsOf(next);
        if (e.throws || e.barrier || e.callsUnknown) return false;
        // The collector reads an object's shape word to find its slots.
        if (e.collects && store.where.place == Place::Shape) return false;
        if (mayOverlap(store, readOf(next, e), alias, &facts)) return false;
        const Access write = writeOf(next, e);
        if (write.where.place != Place::None && sameLocation(write.where, store.where, alias)) return true;
        facts.stepOver(next);
    }
    return false;
}

// A store whose ONLY effect is a keyed write of one location class: what the
// walks below look at. One that also throws, calls or orders against output is
// kept whatever follows.
bool isPlainKeyedStore(const il::Instruction& inst) {
    const il::Effects e = il::effectsOf(inst);
    if (e.throws || e.callsUnknown || e.observableOrder || e.barrier || e.allocates || e.writes.empty()) return false;
    const Access store = writeOf(inst, e);
    return store.where.place != Place::None && std::popcount(store.locs.bits()) == 1;
}

bool isDeadRemovableAlloc(il::Op op) {
    return op == il::Op::CreateThis || op == il::Op::CreateObject || op == il::Op::CreateArray ||
           op == il::Op::ObjectLiteral || op == il::Op::ArrayLiteral;
}

bool isSelfPrivateStore(const il::Instruction& inst) {
    if (inst.op != il::Op::SlotStore && inst.op != il::Op::ShapeStore && inst.op != il::Op::ElemStore) {
        return false;
    }
    if (inst.operands.empty()) return false;
    const il::Effects e = il::effectsOf(inst);
    return !e.throws && !e.callsUnknown && !e.observableOrder && !e.barrier && !e.allocates && !e.collects;
}

bool eliminateDeadAllocations(JobContext& ctx, const AliasInfo& alias) {
    il::Function& fn = ctx.fn;
    const size_t n = fn.valueCount;
    if (n == 0) return false;
    std::vector<uint8_t> used(n, 0);
    auto mark = [&](ValueId v) {
        if (v != kNoValue && v < n) used[v] = 1;
    };
    for (const il::Block& block : fn.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            for (ValueId v : inst.target.args) mark(v);
            for (ValueId v : inst.elseTarget.args) mark(v);
            const bool selfPrivate = isSelfPrivateStore(inst);
            for (size_t i = 0; i < inst.operands.size(); ++i) {
                if (i == 0 && selfPrivate) continue;
                mark(inst.operands[i]);
            }
        }
    }

    std::vector<uint8_t> deadAlloc(n, 0);
    bool anyDead = false;
    for (const il::Block& block : fn.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            if (inst.result != kNoValue && inst.result < n && isDeadRemovableAlloc(inst.op) &&
                alias.isFreshUnescaped(inst.result) && !used[inst.result]) {
                deadAlloc[inst.result] = 1;
                anyDead = true;
            }
        }
    }
    if (!anyDead) return false;

    for (il::Block& block : fn.blocks) {
        auto& insts = block.instructions;
        std::vector<il::Instruction> kept;
        kept.reserve(insts.size());
        for (il::Instruction& inst : insts) {
            if (inst.result != kNoValue && inst.result < n && deadAlloc[inst.result]) {
                ++ctx.stats.deadInstructions;
                continue;
            }
            if (!inst.operands.empty() && inst.operands[0] != kNoValue && inst.operands[0] < n &&
                deadAlloc[inst.operands[0]] && isSelfPrivateStore(inst)) {
                ++ctx.stats.deadStores;
                continue;
            }
            kept.push_back(std::move(inst));
        }
        insts = std::move(kept);
    }
    return true;
}

std::vector<uint8_t> exitOnlyBlocks(const il::Function& fn, const Cfg& cfg) {
    std::vector<uint8_t> exit(fn.blocks.size(), 0);
    const std::vector<BlockId>& rpo = cfg.rpo();
    for (bool changed = true; changed;) {
        changed = false;
        for (auto it = rpo.rbegin(); it != rpo.rend(); ++it) {
            const BlockId b = *it;
            if (exit[b]) continue;
            const il::Block& block = fn.blocks[b];
            if (block.instructions.empty()) continue;
            const il::Instruction& term = block.instructions.back();
            bool now = term.op == il::Op::Leave;
            if (!now && block.cold && (term.op == il::Op::Jump || term.op == il::Op::Branch)) {
                const auto& s = cfg.succs(b);
                now = !s.empty() && std::all_of(s.begin(), s.end(), [&](BlockId succ) { return exit[succ] != 0; });
            }
            if (now) {
                exit[b] = 1;
                changed = true;
            }
        }
    }
    return exit;
}

// Guard-exit dead-store sinking for speculated functions: when a pure SlotStore
// `S` is overwritten by a later same-location store along a single-entry chain
// whose only side branches are single-predecessor exit-only (`Leave`) blocks,
// sink `S` into each crossed cold exit block and remove `S` from the hot path.
//
// The four analyses are of the function as it is now.
bool sinkGuardedOverwrittenSlotStores(JobContext& ctx, const Cfg& cfg, const DomTree& dom, const DefUse& defs,
                                      const AliasInfo& alias) {
    il::Function& fn = ctx.fn;
    const std::vector<uint8_t> exit = exitOnlyBlocks(fn, cfg);

    std::vector<std::vector<uint8_t>> removeStore(fn.blocks.size());
    std::vector<std::vector<il::Instruction>> prependToExit(fn.blocks.size());
    bool anySunk = false;
    FactEnv facts;

    walkWithFacts(fn, cfg, dom, defs, facts, [&](BlockId b0, FactEnv& env) {
        if (exit[b0]) return;
        const auto& insts0 = fn.blocks[b0].instructions;
        for (size_t i0 = 0; i0 < insts0.size(); ++i0) {
            const il::Instruction& sInst = insts0[i0];
            if (sInst.op == il::Op::SlotStore && sInst.result == kNoValue && sInst.operands.size() == 2) {
                const il::Effects se = il::effectsOf(sInst);
                if (!se.throws && !se.callsUnknown && !se.observableOrder && !se.barrier && !se.allocates &&
                    !se.collects) {
                    const Access store = writeOf(sInst, se);
                    if (store.where.place == Place::Slot && std::popcount(store.locs.bits()) == 1) {
                        FactScope lookahead(env);
                        env.stepOver(sInst);
                        BlockId curB = b0;
                        size_t startIdx = i0 + 1;
                        std::vector<BlockId> preBranchBlocks;
                        std::vector<BlockId> crossedExits;
                        bool sunk = false;
                        constexpr uint32_t kMaxHops = 12;
                        for (uint32_t hop = 0; hop <= kMaxHops; ++hop) {
                            const auto& curInsts = fn.blocks[curB].instructions;
                            bool aborted = false;
                            for (size_t j = startIdx; j < curInsts.size(); ++j) {
                                const il::Instruction& next = curInsts[j];
                                if (il::isTerminator(next.op)) break;
                                const il::Effects e = il::effectsOf(next);
                                if (e.throws || e.barrier || e.callsUnknown) {
                                    aborted = true;
                                    break;
                                }
                                if (mayOverlap(store, readOf(next, e), alias, &env)) {
                                    aborted = true;
                                    break;
                                }
                                const Access w = writeOf(next, e);
                                if (w.where.place != Place::None && sameLocation(w.where, store.where, alias)) {
                                    if (!crossedExits.empty()) {
                                        bool exitsClosed = true;
                                        for (BlockId ex : crossedExits) {
                                            if (!fn.blocks[ex].params.empty()) {
                                                exitsClosed = false;
                                                break;
                                            }
                                            for (BlockId pred : cfg.preds(ex)) {
                                                if (std::find(preBranchBlocks.begin(), preBranchBlocks.end(), pred) ==
                                                    preBranchBlocks.end()) {
                                                    exitsClosed = false;
                                                    break;
                                                }
                                            }
                                            if (!exitsClosed) break;
                                        }
                                        sunk = exitsClosed;
                                    }
                                    aborted = true;
                                    break;
                                }
                                if (!e.writes.empty() && mayOverlap(store, w, alias, &env)) {
                                    aborted = true;
                                    break;
                                }
                                env.stepOver(next);
                            }
                            if (aborted || hop == kMaxHops || curInsts.empty()) break;
                            const il::Instruction& term = curInsts.back();
                            if (term.op == il::Op::Jump) {
                                const BlockId nextB = term.target.block;
                                if (nextB == kNoBlock || nextB == b0 || nextB >= fn.blocks.size() || exit[nextB] ||
                                    cfg.inEdges(nextB).size() != 1) {
                                    break;
                                }
                                env.addAll(entryFacts(fn, cfg, defs, nextB));
                                curB = nextB;
                                startIdx = 0;
                            } else if (term.op == il::Op::Branch) {
                                const BlockId tB = term.target.block;
                                const BlockId fB = term.elseTarget.block;
                                if (tB == kNoBlock || fB == kNoBlock || tB == fB || tB >= fn.blocks.size() ||
                                    fB >= fn.blocks.size()) {
                                    break;
                                }
                                const bool tExit = exit[tB] != 0;
                                const bool fExit = exit[fB] != 0;
                                if (tExit == fExit) break;
                                const BlockId hotB = tExit ? fB : tB;
                                const BlockId coldB = tExit ? tB : fB;
                                if (hotB == b0 || cfg.inEdges(hotB).size() != 1) break;
                                preBranchBlocks.push_back(curB);
                                if (std::find(crossedExits.begin(), crossedExits.end(), coldB) == crossedExits.end()) {
                                    crossedExits.push_back(coldB);
                                }
                                env.addAll(entryFacts(fn, cfg, defs, hotB));
                                curB = hotB;
                                startIdx = 0;
                            } else {
                                break;
                            }
                        }
                        if (sunk) {
                            if (removeStore[b0].empty()) removeStore[b0].assign(insts0.size(), 0);
                            removeStore[b0][i0] = 1;
                            for (BlockId ex : crossedExits) prependToExit[ex].push_back(sInst);
                            anySunk = true;
                        }
                    }
                }
            }
            env.stepOver(sInst);
        }
    });

    if (!anySunk) return false;
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        if (!removeStore[b].empty()) {
            auto& insts = fn.blocks[b].instructions;
            std::vector<il::Instruction> kept;
            kept.reserve(insts.size());
            for (size_t i = 0; i < insts.size(); ++i) {
                if (removeStore[b][i]) {
                    ++ctx.stats.deadStores;
                } else {
                    kept.push_back(std::move(insts[i]));
                }
            }
            insts = std::move(kept);
        }
    }
    for (size_t ex = 0; ex < fn.blocks.size(); ++ex) {
        if (!prependToExit[ex].empty()) {
            auto& insts = fn.blocks[ex].instructions;
            std::vector<il::Instruction> merged;
            merged.reserve(prependToExit[ex].size() + insts.size());
            for (auto& s : prependToExit[ex]) merged.push_back(std::move(s));
            for (auto& inst : insts) merged.push_back(std::move(inst));
            insts = std::move(merged);
        }
    }
    return true;
}

}  // namespace

bool runDeadStores(JobContext& ctx) {
    il::Function& fn = ctx.fn;
    // Most functions have nothing here to remove: no analysis for those.
    bool anyStore = false;
    bool anySlotStore = false;
    bool anyLeave = false;
    bool anyAlloc = false;
    for (const il::Block& block : fn.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            anySlotStore |= inst.op == il::Op::SlotStore;
            anyLeave |= inst.op == il::Op::Leave;
            anyAlloc |= isDeadRemovableAlloc(inst.op);
            anyStore = anyStore || isPlainKeyedStore(inst);
        }
    }
    if (!anyStore && !anyAlloc) return false;
    const Cfg cfg(fn);
    const DomTree dom(cfg);
    const DefUse defs(fn);
    const AliasInfo alias(fn, &dom, ctx.moduleAlias);
    FactEnv facts;
    std::vector<std::vector<uint8_t>> dead(fn.blocks.size());
    bool anyBlocks = false;
    if (anyStore) walkWithFacts(fn, cfg, dom, defs, facts, [&](BlockId b, FactEnv& env) {
        const auto& insts = fn.blocks[b].instructions;
        for (size_t i = 0; i < insts.size(); ++i) {
            const il::Instruction& inst = insts[i];
            const il::Effects e = il::effectsOf(inst);
            // Only a store whose ONLY effect is its keyed write: one that also
            // throws, calls or orders against output is kept whatever follows.
            if (!e.throws && !e.callsUnknown && !e.observableOrder && !e.barrier && !e.allocates) {
                const Access store = writeOf(inst, e);
                // The place covers the whole write only when it is the write's one
                // location class; a store touching more is not this job's.
                if (store.where.place != Place::None && std::popcount(store.locs.bits()) == 1 &&
                    overwrittenBeforeRead(insts, i, store, alias, env)) {
                    if (dead[b].empty()) dead[b].assign(insts.size(), 0);
                    dead[b][i] = 1;
                    anyBlocks = true;
                }
            }
            env.stepOver(inst);
        }
    });
    bool changed = false;
    if (anyBlocks) {
        for (size_t b = 0; b < fn.blocks.size(); ++b) {
            if (dead[b].empty()) continue;
            auto& insts = fn.blocks[b].instructions;
            std::vector<il::Instruction> kept;
            kept.reserve(insts.size());
            for (size_t i = 0; i < insts.size(); ++i) {
                if (dead[b][i]) {
                    ++ctx.stats.deadStores;
                } else {
                    kept.push_back(std::move(insts[i]));
                }
            }
            insts = std::move(kept);
            changed = true;
        }
    }
    // A store is sunk into exits that leave, past a branch.
    bool sunk = false;
    if (fn.isSpeculated() && anySlotStore && anyLeave) {
        if (!anyBlocks) {
            sunk = sinkGuardedOverwrittenSlotStores(ctx, cfg, dom, defs, alias);
        } else {
            const DefUse freshDefs(fn);
            const AliasInfo freshAlias(fn, &dom, ctx.moduleAlias);
            sunk = sinkGuardedOverwrittenSlotStores(ctx, cfg, dom, freshDefs, freshAlias);
        }
    }
    changed |= sunk;
    if (sunk) {
        const AliasInfo freshAlias(fn, nullptr, ctx.moduleAlias);
        changed |= eliminateDeadAllocations(ctx, freshAlias);
    } else {
        changed |= eliminateDeadAllocations(ctx, alias);
    }
    return changed;
}

}  // namespace bronze::opt::redundancy
