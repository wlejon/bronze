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

#include "abi/bronze_abi_layout.h"
#include "il/effects.h"
#include "opt/core/cfg.h"
#include "opt/core/cfg_edit.h"
#include "opt/core/loops.h"
#include "opt/core/shape_key.h"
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

    std::span<const UseSite> uses = defs_.uses(v);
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

    // Partition exit-region uses by their dominating entry block(s) in
    // `exitBlocks`. A fresh clone may only be emitted at a root `r` that
    // dominates every exit use reachable from `r`; if one root can reach a use
    // belonging to a different root, cloning in both blocks would split object
    // identity and drop mutations along the cold exit chain.
    std::vector<BlockId> roots;
    for (BlockId e : exitBlocks) {
        bool dominatedByOther = false;
        for (BlockId other : exitBlocks) {
            if (other != e && dom_.dominates(other, e)) {
                dominatedByOther = true;
                break;
            }
        }
        if (!dominatedByOther) roots.push_back(e);
    }
    std::vector<BlockId> rootOf(fn_.blocks.size(), kNoBlock);
    for (BlockId e : exitBlocks) {
        BlockId chosen = kNoBlock;
        for (BlockId r : roots) {
            if (dom_.dominates(r, e)) {
                chosen = r;
                break;
            }
        }
        if (chosen == kNoBlock) return false;
        if (e != chosen && !valueReaches(cfg_, dom_, chosen, e)) return false;
        rootOf[e] = chosen;
    }
    for (BlockId r : roots) {
        for (BlockId e : exitBlocks) {
            if (rootOf[e] != r && reachableWithout(cfg_, r, e, allocBlock)) return false;
        }
    }

    // Every non-exit store must either run on all paths from allocBlock to an
    // exit root or on no path to that exit root.
    for (const StoreSite& s : stores) {
        for (BlockId r : roots) {
            if (dom_.dominates(s.block, r)) {
                if (!valueReaches(cfg_, dom_, s.block, r)) return false;
                continue;
            }
            for (BlockId succ : cfg_.succs(s.block)) {
                if (reachableWithout(cfg_, succ, r, allocBlock)) return false;
            }
        }
    }

    scheduled_[v] = 1;
    for (BlockId r : roots) {
        uint32_t firstUseInst = UINT32_MAX;
        for (const UseSite& u : uses) {
            if (u.block == r && u.inst < firstUseInst) firstUseInst = u.inst;
        }
        assert(firstUseInst != UINT32_MAX);

        std::vector<StoreSite> domStores;
        for (const StoreSite& s : stores) {
            if (dom_.dominates(s.block, r)) domStores.push_back(s);
        }
        std::sort(domStores.begin(), domStores.end(), [&](const StoreSite& a, const StoreSite& b) {
            if (dom_.depth(a.block) != dom_.depth(b.block)) return dom_.depth(a.block) < dom_.depth(b.block);
            if (a.block != b.block) return a.block < b.block;
            return a.inst < b.inst;
        });

        const ValueId copyV = newValue(fn_);
        il::Instruction allocClone = allocInst;
        allocClone.result = copyV;
        edits_.insertBefore(r, firstUseInst, std::move(allocClone));

        for (const StoreSite& s : domStores) {
            il::Instruction storeClone = fn_.blocks[s.block].instructions[s.inst];
            storeClone.operands[0] = copyV;
            storeClone.result = kNoValue;
            edits_.insertBefore(r, firstUseInst, std::move(storeClone));
        }
        for (const UseSite& u : uses) {
            if (u.block < rootOf.size() && rootOf[u.block] == r) rewrites_.emplace_back(u, copyV);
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

bool elideUnescapedLiteralShapeGuards(const il::Module& module, il::Function& fn) {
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
            if (thenExit || !elseExit) return false;
            localFolds.push_back(FoldBranch{cu.block, true});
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
                    if (isPrivateStore(uInst)) {
                        if (uInst.op != Op::ElemStore) {
                            ok = false;
                            break;
                        }
                        hasAnyStore = true;
                    }
                    if (uInst.op == Op::ElemStore && (uInst.immI32 & il::kStoreNumber) == 0) {
                        if (uInst.operands.size() < 3 || !isKnownNumberValue(fn, defs, dom, u.block, uInst.operands[2])) {
                            allNumberStores = false;
                        }
                    }
                }
                if (!ok) continue;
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
                if (allocInst.immI32 < 0 ||
                    static_cast<size_t>(allocInst.immI32) >= module.objectLiterals.size()) {
                    continue;
                }
                const il::Module::ObjectLiteral& lit =
                    module.objectLiterals[static_cast<size_t>(allocInst.immI32)];
                if (lit.keys.size() != allocInst.operands.size()) continue;
                bool keysValid = true;
                for (size_t i = 0; i < lit.keys.size(); ++i) {
                    const uint32_t k = lit.keys[i];
                    if (k >= module.keyConstants.size() || !isNamedKey(module.keyConstants[k])) {
                        keysValid = false;
                        break;
                    }
                    for (size_t j = 0; j < i; ++j) {
                        if (lit.keys[j] == k) {
                            keysValid = false;
                            break;
                        }
                    }
                    if (!keysValid) break;
                }
                if (!keysValid) continue;

                const uint32_t litCap =
                    lit.inlineSlots <= BRONZE_ABI_OBJ_INLINE_SLOTS
                        ? BRONZE_ABI_OBJ_INLINE_SLOTS
                        : std::min<uint32_t>(lit.inlineSlots, BRONZE_ABI_OBJ_OVERFLOW_SLOT);
                auto slotToLiteralIndex = [&](uint32_t slot) -> uint32_t {
                    if (slot < litCap) return slot < lit.keys.size() ? slot : UINT32_MAX;
                    if (slot >= BRONZE_ABI_OBJ_OVERFLOW_SLOT) {
                        const uint32_t idx = litCap + (slot - BRONZE_ABI_OBJ_OVERFLOW_SLOT);
                        return idx < lit.keys.size() ? idx : UINT32_MAX;
                    }
                    return UINT32_MAX;
                };

                bool hasAnyObjStore = false;
                std::vector<uint8_t> hasNonNumStoreAtSlot(lit.keys.size(), 0);
                for (const UseSite& u : defs.uses(v)) {
                    if (!cfg.reachable(u.block) || exit[u.block]) continue;
                    const il::Instruction& uInst = fn.blocks[u.block].instructions[u.inst];
                    if (!isPrivateStore(uInst)) continue;
                    if (uInst.op != Op::SlotStore || uInst.operands.size() < 2 || uInst.immI32 < 0) {
                        ok = false;
                        break;
                    }
                    const uint32_t fieldIdx = slotToLiteralIndex(static_cast<uint32_t>(uInst.immI32));
                    if (fieldIdx == UINT32_MAX) {
                        ok = false;
                        break;
                    }
                    hasAnyObjStore = true;
                    if (!isKnownNumberValue(fn, defs, dom, u.block, uInst.operands[1])) {
                        hasNonNumStoreAtSlot[fieldIdx] = 1;
                    }
                }
                if (!ok) continue;

                auto matchesShapeCell = [&](BlockId testBlock, uint32_t cellIdx) -> bool {
                    if (cellIdx >= module.shapeCells.size()) return false;
                    const std::optional<ShapeName> shape = parseShapeName(module.shapeCells[cellIdx].key);
                    if (!shape || shape->prototype != "Object" || shape->inlineSlots != litCap ||
                        shape->keys.size() != lit.keys.size()) {
                        return false;
                    }
                    for (size_t i = 0; i < lit.keys.size(); ++i) {
                        if (shape->accessor[i] || shape->readOnly[i]) return false;
                        if (shape->keys[i] != module.keyConstants[lit.keys[i]]) return false;
                        // A non-number SlotStore must not bypass a shape guard:
                        // either the cell requires a double slot (`%k`) or the
                        // runtime literal may have allocated a double slot.
                        if (hasNonNumStoreAtSlot[i]) return false;
                        if (shape->number[i] &&
                            !isKnownNumberValue(fn, defs, dom, testBlock, allocInst.operands[i])) {
                            return false;
                        }
                    }
                    return true;
                };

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
                        uInst.immI32 >= 0) {
                        const uint32_t fieldIdx = slotToLiteralIndex(static_cast<uint32_t>(uInst.immI32));
                        if (fieldIdx != UINT32_MAX) {
                            const ValueId fieldVal = allocInst.operands[fieldIdx];
                            const bool numsOk = uInst.boxType != il::Type::F64 ||
                                                isKnownNumberValue(fn, defs, dom, u.block, fieldVal);
                            if (numsOk && defs.type(fieldVal) == il::Type::Dynamic &&
                                valueReaches(cfg, dom, b, u.block)) {
                                localElemRepl.emplace_back(uInst.result, fieldVal);
                                continue;
                            }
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
                        bool testGuaranteedTrue = false;
                        if (suInst.op == Op::PtrEq && suInst.operands.size() == 2) {
                            const ValueId other = suInst.operands[0] == sh ? suInst.operands[1] : suInst.operands[0];
                            if (const il::Instruction* cell = defs.defInstIs(fn, other, Op::ShapeCell);
                                cell != nullptr && cell->immI32 >= 0) {
                                testGuaranteedTrue =
                                    matchesShapeCell(su.block, static_cast<uint32_t>(cell->immI32));
                            }
                        } else if (suInst.op == Op::ShapeIn && suInst.operands.size() >= 2 &&
                                   suInst.operands[0] == sh) {
                            for (size_t ci = 1; ci < suInst.operands.size(); ++ci) {
                                if (const il::Instruction* cell =
                                        defs.defInstIs(fn, suInst.operands[ci], Op::ShapeCell);
                                    cell != nullptr && cell->immI32 >= 0 &&
                                    matchesShapeCell(su.block, static_cast<uint32_t>(cell->immI32))) {
                                    testGuaranteedTrue = true;
                                    break;
                                }
                            }
                        } else if (suInst.op == Op::ShapeHasOwn && suInst.operands.size() == 1 &&
                                   suInst.operands[0] == sh) {
                            const uint32_t expectedSlot =
                                static_cast<uint32_t>(suInst.immI32 >> il::kHasOwnSlotShift);
                            const bool write = (suInst.immI32 & il::kHasOwnWrite) != 0;
                            const bool number = (suInst.immI32 & il::kHasOwnNumber) != 0;
                            const uint32_t fieldIdx = slotToLiteralIndex(expectedSlot);
                            if (fieldIdx != UINT32_MAX && lit.keys[fieldIdx] == suInst.keyIndex) {
                                if ((!write && !number) || (write && number)) {
                                    testGuaranteedTrue = true;
                                } else if (!write && number) {
                                    testGuaranteedTrue =
                                        !hasNonNumStoreAtSlot[fieldIdx] &&
                                        isKnownNumberValue(fn, defs, dom, su.block, allocInst.operands[fieldIdx]);
                                }
                            }
                        }
                        if (!testGuaranteedTrue || !collectGuardBranches(suInst.result, localFolds)) {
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
        const uint32_t inlineScope = term.inlineScope;
        term = il::Instruction{};
        term.op = Op::Jump;
        term.target = std::move(chosen);
        term.span = span;
        term.inlineScope = inlineScope;
    }
    removeUnreachableBlocks(fn);
    removeDeadInstructions(fn);
    return true;
}

}  // namespace

bool promoteLocalEnvSlots(PhaseContext& ctx) {
    il::Function& fn = ctx.fn;
    if (fn.blocks.empty()) return false;
    bool anyPromoted = false;
    for (uint32_t round = 0; round < 8; ++round) {
        const Cfg cfg(fn);
        const DomTree dom(cfg);
        const LoopForest loops(cfg, dom);
        if (loops.loops().empty()) break;
        const DefUse defs(fn);
        const std::vector<uint8_t> exit = exitOnlyBlocks(fn, cfg);

        bool roundChanged = false;
        for (BlockId envBlock = 0; envBlock < fn.blocks.size() && !roundChanged; ++envBlock) {
            if (!cfg.reachable(envBlock) || exit[envBlock]) continue;
            for (const il::Instruction& envInst : fn.blocks[envBlock].instructions) {
                if (envInst.op != Op::EnvCreate || envInst.result == kNoValue ||
                    envInst.immI32 <= 0 || envInst.immI32 > 16) {
                    continue;
                }
                const ValueId env = envInst.result;
                // Check that `env` never escapes on any reachable non-exit block:
                // only direct depth-0 EnvGet/EnvGetTdz/EnvSet, or CreateFunction
                // whose result is used solely inside exit-only blocks.
                bool escapesHot = false;
                uint32_t tdzSlotMask = 0;
                for (const UseSite& u : defs.uses(env)) {
                    if (!cfg.reachable(u.block) || exit[u.block]) continue;
                    if (u.kind != UseSite::Kind::Operand || u.slot != 0) {
                        escapesHot = true;
                        break;
                    }
                    const il::Instruction& uInst = fn.blocks[u.block].instructions[u.inst];
                    if ((uInst.op == Op::EnvGet || uInst.op == Op::EnvGetTdz || uInst.op == Op::EnvSet) &&
                        uInst.envDepth == 0) {
                        continue;
                    }
                    if (uInst.op == Op::EnvInitTdz && uInst.envDepth == 0) {
                        if (uInst.envIndex < 32) tdzSlotMask |= (1u << uInst.envIndex);
                        continue;
                    }
                    if (uInst.op == Op::CreateFunction && uInst.result != kNoValue) {
                        for (const UseSite& fu : defs.uses(uInst.result)) {
                            if (cfg.reachable(fu.block) && !exit[fu.block]) {
                                escapesHot = true;
                                break;
                            }
                        }
                        if (escapesHot) break;
                        continue;
                    }
                    escapesHot = true;
                    break;
                }
                if (escapesHot) continue;

                // Try promoting one (loop, slot) pair per round.
                for (const Loop& loop : loops.loops()) {
                    const BlockId header = loop.header;
                    if (!dom.dominates(envBlock, header)) continue;
                    // Reject loops with exception handlers inside.
                    bool hasHandler = false;
                    std::vector<uint8_t> inLoop(fn.blocks.size(), 0);
                    for (BlockId lb : loop.blocks) {
                        inLoop[lb] = 1;
                        if (fn.blocks[lb].handler != il::kNoBlock) hasHandler = true;
                    }
                    if (hasHandler) continue;

                    for (uint32_t slot = 0; slot < static_cast<uint32_t>(envInst.immI32); ++slot) {
                        if (slot < 32 && (tdzSlotMask & (1u << slot)) != 0) continue;
                        bool hasLoopGet = false;
                        bool hasLoopSet = false;
                        for (BlockId lb : loop.blocks) {
                            for (const il::Instruction& ins : fn.blocks[lb].instructions) {
                                if (ins.operands.empty() || ins.operands[0] != env ||
                                    ins.envDepth != 0 || ins.envIndex != slot) {
                                    continue;
                                }
                                if (ins.op == Op::EnvGet || ins.op == Op::EnvGetTdz) hasLoopGet = true;
                                else if (ins.op == Op::EnvSet) hasLoopSet = true;
                            }
                        }
                        if (!hasLoopGet || !hasLoopSet) continue;

                        // Find unique dominating initial `env.set env, 0, slot, initVal`
                        // outside the loop (and ensure no other outside env.set to this slot).
                        ValueId initVal = kNoValue;
                        BlockId initBlock = il::kNoBlock;
                        bool outsideOk = true;
                        for (const UseSite& u : defs.uses(env)) {
                            if (!cfg.reachable(u.block) || exit[u.block] || inLoop[u.block]) continue;
                            if (u.kind != UseSite::Kind::Operand || u.slot != 0) continue;
                            const il::Instruction& ins = fn.blocks[u.block].instructions[u.inst];
                            if (ins.op == Op::EnvSet && ins.envDepth == 0 && ins.envIndex == slot &&
                                ins.operands.size() == 2) {
                                if (!dom.dominates(u.block, header)) {
                                    outsideOk = false;
                                    break;
                                }
                                // Keep the closest dominating EnvSet to header.
                                if (initBlock == il::kNoBlock || dom.dominates(initBlock, u.block)) {
                                    initBlock = u.block;
                                    initVal = ins.operands[1];
                                }
                            }
                        }
                        if (!outsideOk || initVal == kNoValue) continue;
                        // Ensure every outside predecessor of header is dominated by initBlock
                        // and has no post-loop read needing a multi-pred exit materialization.
                        for (const Edge& e : cfg.inEdges(header)) {
                            if (!inLoop[e.from] && !dom.dominates(initBlock, e.from)) {
                                outsideOk = false;
                                break;
                            }
                        }
                        if (!outsideOk) continue;

                        // Abstractly walk loop blocks in RPO to compute the reaching
                        // slot value at every in-loop use, backedge, and loop-exit edge.
                        const ValueId phiVal = fn.valueCount;
                        std::vector<ValueId> blockOut(fn.blocks.size(), kNoValue);
                        std::vector<std::pair<ValueId, ValueId>> getRepl;
                        std::vector<std::pair<BlockId, size_t>> setsToErase;
                        struct ExitStore {
                            BlockId target;
                            ValueId val;
                        };
                        std::vector<ExitStore> exitStores;
                        struct BackArg {
                            BlockId from;
                            EdgeKind kind;
                            ValueId val;
                        };
                        std::vector<BackArg> backArgs;
                        bool walkOk = true;

                        for (BlockId b : cfg.rpo()) {
                            if (!inLoop[b]) continue;
                            ValueId cur = kNoValue;
                            if (b == header) {
                                cur = phiVal;
                            } else {
                                for (const Edge& pe : cfg.inEdges(b)) {
                                    if (!inLoop[pe.from]) {
                                        walkOk = false;
                                        break;
                                    }
                                    const ValueId pv = blockOut[pe.from];
                                    if (pv == kNoValue) {
                                        walkOk = false;
                                        break;
                                    }
                                    if (cur == kNoValue) cur = pv;
                                    else if (cur != pv) {
                                        walkOk = false;
                                        break;
                                    }
                                }
                            }
                            if (!walkOk || cur == kNoValue) {
                                walkOk = false;
                                break;
                            }
                            const auto& insts = fn.blocks[b].instructions;
                            for (size_t idx = 0; idx < insts.size(); ++idx) {
                                const il::Instruction& ins = insts[idx];
                                if (ins.operands.empty() || ins.operands[0] != env ||
                                    ins.envDepth != 0 || ins.envIndex != slot) {
                                    continue;
                                }
                                if ((ins.op == Op::EnvGet || ins.op == Op::EnvGetTdz) &&
                                    ins.result != kNoValue) {
                                    getRepl.emplace_back(ins.result, cur);
                                } else if (ins.op == Op::EnvSet && ins.operands.size() == 2) {
                                    cur = ins.operands[1];
                                    setsToErase.emplace_back(b, idx);
                                }
                            }
                            blockOut[b] = cur;
                            const il::Instruction& term = insts.back();
                            auto handleEdge = [&](const il::BlockTarget& tgt, EdgeKind kind) {
                                if (tgt.block == il::kNoBlock) return;
                                if (tgt.block == header) {
                                    backArgs.push_back({b, kind, cur});
                                } else if (!inLoop[tgt.block]) {
                                    // Materialize env.set at exit target only if single-pred.
                                    if (cfg.inEdges(tgt.block).size() != 1) {
                                        walkOk = false;
                                        return;
                                    }
                                    exitStores.push_back({tgt.block, cur});
                                }
                            };
                            if (term.op == Op::Jump) {
                                handleEdge(term.target, EdgeKind::Jump);
                            } else if (term.op == Op::Branch) {
                                handleEdge(term.target, EdgeKind::BranchThen);
                                handleEdge(term.elseTarget, EdgeKind::BranchElse);
                            } else if (term.op != Op::Ret && term.op != Op::Leave) {
                                walkOk = false;
                            }
                            if (!walkOk) break;
                        }
                        if (!walkOk || getRepl.empty() || backArgs.empty()) continue;

                        // Commit promotion: allocate header block param, wire entry & backedges,
                        // replace EnvGets, erase in-loop EnvSets, materialize exit EnvSets.
                        ++fn.valueCount;
                        fn.blocks[header].params.push_back(il::BlockParam{phiVal, il::Type::Dynamic});
                        for (const Edge& e : cfg.inEdges(header)) {
                            if (inLoop[e.from]) continue;
                            il::Instruction& term = fn.blocks[e.from].instructions.back();
                            if (e.kind == EdgeKind::BranchElse) term.elseTarget.args.push_back(initVal);
                            else term.target.args.push_back(initVal);
                        }
                        for (const BackArg& ba : backArgs) {
                            il::Instruction& term = fn.blocks[ba.from].instructions.back();
                            if (ba.kind == EdgeKind::BranchElse) term.elseTarget.args.push_back(ba.val);
                            else term.target.args.push_back(ba.val);
                        }
                        std::vector<ValueId> repl(fn.valueCount, kNoValue);
                        for (const auto& [fromV, toV] : getRepl) repl[fromV] = toV;
                        replaceAllUses(fn, repl);
                        // Erase in-loop EnvSets in reverse index order per block.
                        std::sort(setsToErase.begin(), setsToErase.end(),
                                  [](const auto& a, const auto& b) {
                                      return a.first != b.first ? a.first < b.first : a.second > b.second;
                                  });
                        for (const auto& [sb, sidx] : setsToErase) {
                            auto& bi = fn.blocks[sb].instructions;
                            bi.erase(bi.begin() + static_cast<ptrdiff_t>(sidx));
                        }
                        // Insert exit materialization `env.set env, 0, slot, val` at each loop exit.
                        for (const ExitStore& es : exitStores) {
                            il::Instruction st;
                            st.op = Op::EnvSet;
                            st.type = il::Type::Void;
                            st.envDepth = 0;
                            st.envIndex = slot;
                            st.operands = {env, es.val};
                            auto& bi = fn.blocks[es.target].instructions;
                            bi.insert(bi.begin(), std::move(st));
                        }
                        removeDeadInstructions(fn);
                        roundChanged = anyPromoted = true;
                        break;
                    }
                    if (roundChanged) break;
                }
            }
        }
        if (!roundChanged) break;
    }
    return anyPromoted;
}

bool sinkAllocations(PhaseContext& ctx) {
    if (ctx.fn.blocks.empty()) return false;
    bool changed = false;
    for (uint32_t round = 0; round < kMaxAllocSinkRounds; ++round) {
        bool roundChanged = elideUnescapedLiteralShapeGuards(ctx.module, ctx.fn);
        AllocSinker sinker(ctx);
        roundChanged |= sinker.run();
        if (!roundChanged) break;
        changed = true;
    }
    return changed;
}

}  // namespace bronze::opt::repr
