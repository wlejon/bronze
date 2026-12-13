// Partial escape analysis (exit-only allocation sinking):
//
// An unescaped fresh allocation whose every use on hot paths is a private store
// (`slot.store`, `shape.store`, `elem.store` with operand 0 == the object) and
// whose remaining uses lie strictly inside exit-only (`leave`) blocks can be
// deleted from the hot path and materialized lazily inside each exit block.
// Each exit receives its own allocation clone replayed with the dominating
// private stores in dominance order before its first use in that exit block.

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <vector>

#include "il/effects.h"
#include "opt/core/cfg.h"
#include "opt/core/cfg_edit.h"
#include "opt/core/loops.h"
#include "opt/core/uses.h"
#include "opt/redundancy/location.h"
#include "opt/repr/phases.h"
#include "opt/repr/rewrite.h"

namespace bronze::opt::repr {

namespace {

using il::Op;

constexpr uint32_t kMaxAllocSinkRounds = 4;

std::vector<uint8_t> exitOnlyBlocks(const il::Function& fn, const Cfg& cfg) {
    std::vector<uint8_t> exit(fn.blocks.size(), 0);
    for (bool changed = true; changed;) {
        changed = false;
        const std::vector<BlockId>& rpo = cfg.rpo();
        for (auto it = rpo.rbegin(); it != rpo.rend(); ++it) {  // postorder, without a copy
            const BlockId b = *it;
            if (exit[b]) continue;
            const il::Block& block = fn.blocks[b];
            if (block.instructions.empty()) continue;
            const il::Instruction& term = block.instructions.back();
            bool now = term.op == Op::Leave && block.handler == il::kNoBlock;
            if (!now && block.cold && (term.op == Op::Jump || term.op == Op::Branch)) {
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

bool isSinkableAlloc(const il::Instruction& inst) {
    switch (inst.op) {
        case Op::CreateThis:
        case Op::CreateObject:
        case Op::ObjectLiteral:
        case Op::CreateArray:
        case Op::ArrayLiteral: {
            const il::Effects e = il::effectsOf(inst);
            return !e.throws && !e.callsUnknown && !e.observableOrder && !e.barrier && e.reads.empty();
        }
        default:
            return false;
    }
}

bool isPrivateStore(const il::Instruction& inst) {
    if (inst.op != Op::SlotStore && inst.op != Op::ShapeStore && inst.op != Op::ElemStore) return false;
    if (inst.operands.empty()) return false;
    const il::Effects e = il::effectsOf(inst);
    return !e.throws && !e.callsUnknown && !e.observableOrder && !e.barrier && !e.allocates && !e.collects;
}

bool reachableWithout(const Cfg& cfg, BlockId start, BlockId target, BlockId barrier) {
    if (start == target) return true;
    std::vector<uint8_t> visited(cfg.size(), 0);
    std::vector<BlockId> queue;
    if (start != barrier) {
        visited[start] = 1;
        queue.push_back(start);
    }
    for (size_t q = 0; q < queue.size(); ++q) {
        for (BlockId succ : cfg.succs(queue[q])) {
            if (succ == barrier) continue;
            if (succ == target) return true;
            if (!visited[succ]) {
                visited[succ] = 1;
                queue.push_back(succ);
            }
        }
    }
    return false;
}

struct StoreSite {
    BlockId block = kNoBlock;
    uint32_t inst = 0;
};

class AllocSinker {
public:
    explicit AllocSinker(PhaseContext& ctx)
        : fn_(ctx.fn), cfg_(ctx.fn), dom_(cfg_), loops_(cfg_, dom_), defs_(ctx.fn), alias_(ctx.fn, &dom_),
          exit_(exitOnlyBlocks(ctx.fn, cfg_)) {}

    bool run();

private:
    bool trySink(BlockId allocBlock, size_t allocIdx, const il::Instruction& allocInst);

    il::Function& fn_;
    const Cfg cfg_;
    const DomTree dom_;
    const LoopForest loops_;
    const DefUse defs_;
    const redundancy::AliasInfo alias_;
    const std::vector<uint8_t> exit_;
    std::vector<uint8_t> scheduled_;
    EditPlan edits_;
    std::vector<std::pair<UseSite, ValueId>> rewrites_;
};

bool AllocSinker::trySink(BlockId allocBlock, size_t allocIdx, const il::Instruction& allocInst) {
    const ValueId v = allocInst.result;
    if (v == kNoValue || v >= fn_.valueCount || !isSinkableAlloc(allocInst) || !alias_.isFreshUnescaped(v)) {
        return false;
    }
    if (scheduled_[v]) return false;

    const std::vector<UseSite>& uses = defs_.uses(v);
    if (uses.empty()) {
        scheduled_[v] = 1;
        edits_.remove(allocBlock, allocIdx);
        return true;
    }

    for (ValueId opd : allocInst.operands) {
        if (opd < scheduled_.size() && scheduled_[opd]) return false;
    }

    const uint32_t allocLoop = loops_.innermost(allocBlock);
    std::vector<StoreSite> stores;
    std::vector<BlockId> exitBlocks;
    for (const UseSite& u : uses) {
        if (!cfg_.reachable(u.block)) return false;
        if (exit_[u.block]) {
            if (!valueReaches(cfg_, dom_, allocBlock, u.block) || allocBlock == u.block) return false;
            if (std::find(exitBlocks.begin(), exitBlocks.end(), u.block) == exitBlocks.end()) {
                exitBlocks.push_back(u.block);
            }
            continue;
        }
        if (u.kind != UseSite::Kind::Operand || u.slot != 0) return false;
        const il::Instruction& sInst = fn_.blocks[u.block].instructions[u.inst];
        if (!isPrivateStore(sInst)) return false;
        if (!valueReaches(cfg_, dom_, allocBlock, u.block)) return false;
        if (u.block == allocBlock && u.inst <= allocIdx) return false;
        if (loops_.innermost(u.block) != allocLoop) return false;
        for (size_t k = 1; k < sInst.operands.size(); ++k) {
            const ValueId opd = sInst.operands[k];
            if (opd < scheduled_.size() && scheduled_[opd]) return false;
        }
        stores.push_back(StoreSite{u.block, u.inst});
    }

    std::sort(exitBlocks.begin(), exitBlocks.end());

    // Every non-exit store must either run on all paths from allocBlock to an
    // exit block or on no path to that exit block.
    for (const StoreSite& s : stores) {
        for (BlockId e : exitBlocks) {
            if (dom_.dominates(s.block, e)) {
                if (!valueReaches(cfg_, dom_, s.block, e)) return false;
                continue;
            }
            for (BlockId succ : cfg_.succs(s.block)) {
                if (reachableWithout(cfg_, succ, e, allocBlock)) return false;
            }
        }
    }

    scheduled_[v] = 1;
    for (BlockId e : exitBlocks) {
        uint32_t firstUseInst = UINT32_MAX;
        for (const UseSite& u : uses) {
            if (u.block == e && u.inst < firstUseInst) firstUseInst = u.inst;
        }
        assert(firstUseInst != UINT32_MAX);

        std::vector<StoreSite> domStores;
        for (const StoreSite& s : stores) {
            if (dom_.dominates(s.block, e)) domStores.push_back(s);
        }
        std::sort(domStores.begin(), domStores.end(), [&](const StoreSite& a, const StoreSite& b) {
            if (dom_.depth(a.block) != dom_.depth(b.block)) return dom_.depth(a.block) < dom_.depth(b.block);
            if (a.block != b.block) return a.block < b.block;
            return a.inst < b.inst;
        });

        const ValueId copyV = newValue(fn_);
        il::Instruction allocClone = allocInst;
        allocClone.result = copyV;
        edits_.insertBefore(e, firstUseInst, std::move(allocClone));

        for (const StoreSite& s : domStores) {
            il::Instruction storeClone = fn_.blocks[s.block].instructions[s.inst];
            storeClone.operands[0] = copyV;
            storeClone.result = kNoValue;
            edits_.insertBefore(e, firstUseInst, std::move(storeClone));
        }
        for (const UseSite& u : uses) {
            if (u.block == e) rewrites_.emplace_back(u, copyV);
        }
    }

    edits_.remove(allocBlock, allocIdx);
    for (const StoreSite& s : stores) edits_.remove(s.block, s.inst);
    return true;
}

bool AllocSinker::run() {
    scheduled_.assign(fn_.valueCount, 0);
    bool changed = false;
    for (BlockId b : cfg_.rpo()) {
        if (exit_[b]) continue;
        const auto& insts = fn_.blocks[b].instructions;
        for (size_t i = 0; i < insts.size(); ++i) {
            changed |= trySink(b, i, insts[i]);
        }
    }
    if (!changed) return false;
    for (const auto& [use, value] : rewrites_) useRef(fn_, use) = value;
    edits_.apply(fn_);
    return true;
}

bool isShapeTestOp(Op op) {
    return op == Op::PtrEq || op == Op::ShapeIn || op == Op::ShapeHasOwn;
}

bool isKnownNumberValue(const il::Function& fn, const DefUse& defs, const DomTree& dom, BlockId atBlock, ValueId v) {
    const il::Type t = defs.type(v);
    if (t == il::Type::F64 || t == il::Type::I32) return true;
    const DefSite d = defs.def(v);
    if (d.kind == DefSite::Kind::Instruction) {
        const il::Instruction& inst = fn.blocks[d.block].instructions[d.index];
        if (inst.op == Op::Box && (inst.boxType == il::Type::F64 || inst.boxType == il::Type::I32)) return true;
        if (inst.op == Op::ElemLoad && (inst.immI32 & il::kElemLoadNumber) != 0) return true;
        if (inst.op == Op::SlotLoad && inst.boxType == il::Type::F64) return true;
    }
    for (BlockId b = dom.idom(atBlock); b != kNoBlock && b != atBlock; b = dom.idom(b)) {
        const auto& insts = fn.blocks[b].instructions;
        if (insts.size() < 2) continue;
        const il::Instruction& term = insts.back();
        if (term.op != Op::Branch || term.operands.size() != 1) continue;
        if (!dom.dominates(term.target.block, atBlock) || term.target.block == term.elseTarget.block) continue;
        const ValueId cond = term.operands[0];
        for (const il::Instruction& inst : insts) {
            if (inst.result == cond && (inst.op == Op::IsNumber || inst.op == Op::IsI32) &&
                inst.operands.size() == 1 && inst.operands[0] == v) {
                return true;
            }
        }
    }
    return false;
}

// True when some dominating `is.dense_array` on a different receiver has
// already succeeded along all paths to `useBlock` (proving array_index_hazard == 0).
bool hasDominatingDenseProof(const il::Function& fn, const DomTree& dom, const std::vector<uint8_t>& exit,
                             BlockId useBlock, ValueId excludeArr) {
    for (BlockId b = dom.idom(useBlock); b != kNoBlock && b != useBlock; b = dom.idom(b)) {
        const auto& insts = fn.blocks[b].instructions;
        if (insts.size() < 2) continue;
        const il::Instruction& term = insts.back();
        if (term.op != Op::Branch || term.operands.size() != 1) continue;
        const bool thenOk = term.target.block < exit.size() && !exit[term.target.block] &&
                            dom.dominates(term.target.block, useBlock);
        const bool elseExit = term.elseTarget.block < exit.size() && exit[term.elseTarget.block] != 0;
        if (!thenOk || !elseExit) continue;
        const ValueId cond = term.operands[0];
        for (const il::Instruction& inst : insts) {
            if (inst.result == cond && inst.op == Op::IsDenseArray &&
                inst.operands.size() == 1 && inst.operands[0] != excludeArr) {
                return true;
            }
        }
    }
    return false;
}

bool elideUnescapedLiteralShapeGuards(il::Function& fn) {
    struct FoldBranch {
        BlockId block = kNoBlock;
        bool takeThen = false;
    };

    const Cfg cfg(fn);
    const DomTree dom(cfg);
    const DefUse defs(fn);
    const redundancy::AliasInfo alias(fn, &dom);
    const std::vector<uint8_t> exit = exitOnlyBlocks(fn, cfg);

    std::vector<FoldBranch> folds;
    std::vector<uint8_t> markBlock(fn.blocks.size(), 0);
    std::vector<ValueId> elemRepl(fn.valueCount, kNoValue);
    bool anyElemRepl = false;

    auto collectGuardBranches = [&](ValueId cond, std::vector<FoldBranch>& localFolds) -> bool {
        for (const UseSite& cu : defs.uses(cond)) {
            if (!cfg.reachable(cu.block)) continue;
            const auto& cInsts = fn.blocks[cu.block].instructions;
            if (exit[cu.block] || cu.kind != UseSite::Kind::Operand || cu.slot != 0 ||
                cu.inst + 1 != cInsts.size()) {
                return false;
            }
            const il::Instruction& br = cInsts[cu.inst];
            if (br.op != Op::Branch || br.operands.size() != 1 || br.operands[0] != cond) return false;
            const bool thenExit = br.target.block < exit.size() && exit[br.target.block] != 0;
            const bool elseExit = br.elseTarget.block < exit.size() && exit[br.elseTarget.block] != 0;
            if (thenExit == elseExit) return false;
            localFolds.push_back(FoldBranch{cu.block, !thenExit});
        }
        return true;
    };

    for (BlockId b : cfg.rpo()) {
        if (exit[b]) continue;
        for (const il::Instruction& allocInst : fn.blocks[b].instructions) {
            if (allocInst.op != Op::ObjectLiteral && allocInst.op != Op::ArrayLiteral) continue;
            const ValueId v = allocInst.result;
            if (v == kNoValue || v >= fn.valueCount || !alias.isFreshUnescaped(v)) continue;

            std::vector<FoldBranch> localFolds;
            std::vector<std::pair<ValueId, ValueId>> localElemRepl;
            bool ok = true;
            if (allocInst.op == Op::ArrayLiteral) {
                bool allNumberOperands = true;
                for (ValueId opd : allocInst.operands) {
                    if (!isKnownNumberValue(fn, defs, dom, b, opd)) {
                        allNumberOperands = false;
                        break;
                    }
                }
                bool allNumberStores = true;
                bool hasAnyStore = false;
                for (const UseSite& u : defs.uses(v)) {
                    if (!cfg.reachable(u.block) || exit[u.block]) continue;
                    const il::Instruction& uInst = fn.blocks[u.block].instructions[u.inst];
                    if (isPrivateStore(uInst)) hasAnyStore = true;
                    if (uInst.op == Op::ElemStore && (uInst.immI32 & il::kStoreNumber) == 0) {
                        if (uInst.operands.size() < 3 || !isKnownNumberValue(fn, defs, dom, u.block, uInst.operands[2])) {
                            allNumberStores = false;
                        }
                    }
                }
                for (const UseSite& u : defs.uses(v)) {
                    if (!cfg.reachable(u.block) || exit[u.block]) continue;
                    if (u.kind != UseSite::Kind::Operand || u.slot != 0) {
                        ok = false;
                        break;
                    }
                    const il::Instruction& uInst = fn.blocks[u.block].instructions[u.inst];
                    if (isPrivateStore(uInst)) continue;
                    if (!hasAnyStore && uInst.op == Op::ElemLoad && uInst.result != kNoValue &&
                        uInst.type == il::Type::Dynamic && uInst.operands.size() == 2) {
                        const DefSite idxDef = defs.def(uInst.operands[1]);
                        if (idxDef.kind == DefSite::Kind::Instruction) {
                            const il::Instruction& idxInst = fn.blocks[idxDef.block].instructions[idxDef.index];
                            if (idxInst.op == Op::ConstI32 && idxInst.immI32 >= 0 &&
                                static_cast<size_t>(idxInst.immI32) < allocInst.operands.size()) {
                                const ValueId elem = allocInst.operands[static_cast<size_t>(idxInst.immI32)];
                                const bool numsOk = (uInst.immI32 & il::kElemLoadNumber) == 0 ||
                                                    isKnownNumberValue(fn, defs, dom, u.block, elem);
                                if (numsOk && defs.type(elem) == il::Type::Dynamic &&
                                    valueReaches(cfg, dom, b, u.block)) {
                                    localElemRepl.emplace_back(uInst.result, elem);
                                    continue;
                                }
                            }
                        }
                    }
                    if ((uInst.op == Op::IsPlainArray || uInst.op == Op::IsArray) && uInst.result != kNoValue) {
                        if (!collectGuardBranches(uInst.result, localFolds)) {
                            ok = false;
                            break;
                        }
                        continue;
                    }
                    if (uInst.op == Op::IsDenseArray && uInst.result != kNoValue) {
                        const bool dyn = (uInst.immI32 & il::kDenseDynamic) != 0;
                        const int32_t maxIdx = uInst.immI32 & il::kDenseIndexMask;
                        const bool boundOk = dyn || maxIdx < static_cast<int32_t>(allocInst.operands.size());
                        const bool numsOk = (uInst.immI32 & il::kDenseNumbers) == 0 ||
                                            (allNumberOperands && allNumberStores);
                        if (!boundOk || !numsOk ||
                            ((hasAnyStore || dyn) && !hasDominatingDenseProof(fn, dom, exit, u.block, v)) ||
                            !collectGuardBranches(uInst.result, localFolds)) {
                            ok = false;
                            break;
                        }
                        continue;
                    }
                    ok = false;
                    break;
                }
            } else {
                const bool hasAnyObjStore = [&]() {
                    for (const UseSite& u : defs.uses(v)) {
                        if (!cfg.reachable(u.block) || exit[u.block]) continue;
                        const il::Instruction& uInst = fn.blocks[u.block].instructions[u.inst];
                        if (isPrivateStore(uInst)) return true;
                    }
                    return false;
                }();
                for (const UseSite& u : defs.uses(v)) {
                    if (!cfg.reachable(u.block) || exit[u.block]) continue;
                    if (u.kind != UseSite::Kind::Operand || u.slot != 0) {
                        ok = false;
                        break;
                    }
                    const il::Instruction& uInst = fn.blocks[u.block].instructions[u.inst];
                    if (isPrivateStore(uInst)) continue;
                    if (!hasAnyObjStore && uInst.op == Op::SlotLoad && uInst.result != kNoValue &&
                        uInst.type == il::Type::Dynamic && uInst.operands.size() == 1 &&
                        uInst.immI32 >= 0 && static_cast<size_t>(uInst.immI32) < allocInst.operands.size()) {
                        const ValueId fieldVal = allocInst.operands[static_cast<size_t>(uInst.immI32)];
                        const bool numsOk = uInst.boxType != il::Type::F64 ||
                                            isKnownNumberValue(fn, defs, dom, u.block, fieldVal);
                        if (numsOk && defs.type(fieldVal) == il::Type::Dynamic &&
                            valueReaches(cfg, dom, b, u.block)) {
                            localElemRepl.emplace_back(uInst.result, fieldVal);
                            continue;
                        }
                    }
                    if (uInst.op != Op::LoadShape || uInst.result == kNoValue) {
                        ok = false;
                        break;
                    }
                    const ValueId sh = uInst.result;
                    for (const UseSite& su : defs.uses(sh)) {
                        if (!cfg.reachable(su.block)) continue;
                        if (exit[su.block] || su.kind != UseSite::Kind::Operand) {
                            ok = false;
                            break;
                        }
                        const il::Instruction& suInst = fn.blocks[su.block].instructions[su.inst];
                        if (!isShapeTestOp(suInst.op) || suInst.result == kNoValue ||
                            (suInst.op != Op::PtrEq && su.slot != 0)) {
                            ok = false;
                            break;
                        }
                        if (!collectGuardBranches(suInst.result, localFolds)) {
                            ok = false;
                            break;
                        }
                    }
                    if (!ok) break;
                }
            }
            if (!ok || (localFolds.empty() && localElemRepl.empty())) continue;
            for (const FoldBranch& f : localFolds) {
                if (!markBlock[f.block]) {
                    markBlock[f.block] = 1;
                    folds.push_back(f);
                }
            }
            for (const auto& [fromV, toV] : localElemRepl) {
                if (fromV < elemRepl.size() && elemRepl[fromV] == kNoValue) {
                    elemRepl[fromV] = toV;
                    anyElemRepl = true;
                }
            }
        }
    }

    if (folds.empty() && !anyElemRepl) return false;
    if (anyElemRepl) {
        for (ValueId& r : elemRepl) {
            while (r != kNoValue && r < elemRepl.size() && elemRepl[r] != kNoValue) r = elemRepl[r];
        }
        replaceAllUses(fn, elemRepl);
    }
    for (const FoldBranch& f : folds) {
        il::Instruction& term = fn.blocks[f.block].instructions.back();
        assert(term.op == Op::Branch);
        il::BlockTarget chosen = f.takeThen ? std::move(term.target) : std::move(term.elseTarget);
        const Span span = term.span;
        term = il::Instruction{};
        term.op = Op::Jump;
        term.target = std::move(chosen);
        term.span = span;
    }
    removeUnreachableBlocks(fn);
    removeDeadInstructions(fn);
    return true;
}

}  // namespace

bool sinkAllocations(PhaseContext& ctx) {
    if (ctx.fn.blocks.empty()) return false;
    bool changed = false;
    for (uint32_t round = 0; round < kMaxAllocSinkRounds; ++round) {
        bool roundChanged = elideUnescapedLiteralShapeGuards(ctx.fn);
        AllocSinker sinker(ctx);
        roundChanged |= sinker.run();
        if (!roundChanged) break;
        changed = true;
    }
    return changed;
}

}  // namespace bronze::opt::repr
