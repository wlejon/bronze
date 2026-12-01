#include "check/prove_equiv_sym.h"

#include <algorithm>
#include <unordered_map>

namespace bronze::check {

using brass::verify::BVNodeId;
using brass::verify::BVOp;

namespace {

bool isPureDiamondInstruction(const il::Instruction& inst) {
    using Op = il::Op;
    switch (inst.op) {
        case Op::ConstI32:
        case Op::ConstF64:
        case Op::ConstBool:
        case Op::ConstNull:
        case Op::ConstUndefined:
        case Op::IsNullish:
        case Op::ToInt32:
        case Op::NumTruthy:
        case Op::Box:
        case Op::Unbox:
        case Op::ToNumeric:
        case Op::Add:
        case Op::Sub:
        case Op::Mul:
        case Op::Neg:
        case Op::BitAnd:
        case Op::BitOr:
        case Op::BitXor:
        case Op::BitNot:
        case Op::Shl:
        case Op::Shr:
        case Op::UShr:
        case Op::CmpEq:
        case Op::StrictEq:
        case Op::LooseEq:
        case Op::CmpNe:
        case Op::CmpLt:
        case Op::RelLt:
        case Op::CmpLe:
        case Op::RelLe:
        case Op::CmpGt:
        case Op::RelGt:
        case Op::CmpGe:
        case Op::RelGe:
        case Op::NumericStep:
        case Op::Jump:
        case Op::Branch:
            return true;
        default:
            return false;
    }
}

bool reachesTargetPurely(const il::Function& fn,
                         il::BlockId start,
                         il::BlockId target,
                         uint32_t maxBlock,
                         std::unordered_map<il::BlockId, int8_t>& memo) {
    if (start == target) return true;
    if (start > target || start >= fn.blocks.size() || start >= maxBlock) return false;
    auto it = memo.find(start);
    if (it != memo.end()) return it->second == 1;
    memo[start] = -1; // guard against any unexpected cycle

    const il::Block& blk = fn.blocks[start];
    if (blk.instructions.empty()) return false;
    for (const auto& inst : blk.instructions) {
        if (!isPureDiamondInstruction(inst)) return false;
    }
    const auto& term = blk.instructions.back();
    bool ok = false;
    if (term.op == il::Op::Jump) {
        ok = term.target.block > start && reachesTargetPurely(fn, term.target.block, target, maxBlock, memo);
    } else if (term.op == il::Op::Branch) {
        ok = term.target.block > start && term.elseTarget.block > start &&
             reachesTargetPurely(fn, term.target.block, target, maxBlock, memo) &&
             reachesTargetPurely(fn, term.elseTarget.block, target, maxBlock, memo);
    }
    memo[start] = ok ? 1 : 0;
    return ok;
}

}  // namespace

bool SymbolicIlBuilder::tryMergeLocalDiamond(const il::Function& fn,
                                             il::BlockId curBlkId,
                                             const il::Instruction& branchInst,
                                             BVNodeId condNode,
                                             uint32_t steps,
                                             uint32_t inlineDepth,
                                             SymState& state,
                                             il::BlockId& outJoinBlk) {
    if (inModuleInit_) return false;
    const il::BlockId tBlk = branchInst.target.block;
    const il::BlockId fBlk = branchInst.elseTarget.block;
    if (tBlk <= curBlkId || fBlk <= curBlkId || tBlk >= fn.blocks.size() || fBlk >= fn.blocks.size()) {
        return false;
    }

    const uint32_t searchStart = std::min(tBlk, fBlk);
    const uint32_t searchLimit = std::min<uint32_t>(static_cast<uint32_t>(fn.blocks.size()), curBlkId + 24u);
    il::BlockId joinBlk = il::kNoBlock;
    for (uint32_t cand = searchStart; cand < searchLimit; ++cand) {
        std::unordered_map<il::BlockId, int8_t> memoT, memoF;
        if (reachesTargetPurely(fn, tBlk, cand, searchLimit, memoT) &&
            reachesTargetPurely(fn, fBlk, cand, searchLimit, memoF)) {
            joinBlk = cand;
            break;
        }
    }
    if (joinBlk == il::kNoBlock) return false;

    SymState tState = state;
    if (trackUndefUse_) tState.pathCond = conj(state.pathCond, condNode);
    tState.heap.unifyBranchAlias(heapTable_, branchInst.operands[0], condNode, true);
    applyEdgeArgsInPlace(fn, branchInst.target, tState);
    SymState tStop;
    auto tOut = evalBlockPath(fn, tBlk, std::move(tState), steps + 1, inlineDepth, joinBlk, &tStop);
    if (!tOut.supported || !tOut.hasReturn) return false;

    SymState fState = state;
    if (trackUndefUse_) fState.pathCond = conj(state.pathCond, ctx_.make_binary(BVOp::Xor, condNode, one1_, 1));
    fState.heap.unifyBranchAlias(heapTable_, branchInst.operands[0], condNode, false);
    applyEdgeArgsInPlace(fn, branchInst.elseTarget, fState);
    SymState fStop;
    auto fOut = evalBlockPath(fn, fBlk, std::move(fState), steps + 1, inlineDepth, joinBlk, &fStop);
    if (!fOut.supported || !fOut.hasReturn) return false;

    // A value that is a string on both sides is one held only as a value
    // after the join (the join keeps the heap from before the branch, so a
    // string's sequence is not read there). A string on one side only is
    // not merged: the paths are taken apart instead.
    auto isStr = [](const SymState& s, il::ValueId v) {
        return s.hashedStrings.count(v) > 0 || s.heap.isStringValue(v);
    };
    std::vector<il::ValueId> joinedStrings;
    for (const SymState* side : {&tStop, &fStop}) {
        for (const auto& [vid, unused] : side->values) {
            (void)unused;
            // A value one side alone made is not used past the join.
            if (!tStop.values.count(vid) || !fStop.values.count(vid)) continue;
            const bool ts = isStr(tStop, vid), fs = isStr(fStop, vid);
            if (ts != fs) return false;
            if (ts && !state.heap.isStringValue(vid)) joinedStrings.push_back(vid);
        }
    }
    for (il::ValueId vid : joinedStrings) state.hashedStrings.insert(vid);
    // Merge incoming values for joinBlk's block params and any updated SSA slots
    for (const auto& [vid, rawTv] : tStop.values) {
        BVNodeId tv = toBV64(rawTv);
        BVNodeId fv = toBV64(getVal(fStop, vid));
        state.values[vid] = (tv == fv) ? tv : ctx_.make_ite(condNode, tv, fv);
        BVNodeId tk = effKind(tStop, vid);   // undefined on one side only is a kind
        BVNodeId fk = effKind(fStop, vid);
        setKind(state, vid, mergeKinds(condNode, tk, fk));
        if (tStop.undefValues.count(vid) && fStop.undefValues.count(vid)) {
            state.undefValues.insert(vid);
        } else {
            state.undefValues.erase(vid);
        }
    }
    for (const auto& [vid, rawFv] : fStop.values) {
        if (tStop.values.count(vid)) continue;
        BVNodeId tv = toBV64(getVal(tStop, vid));
        BVNodeId fv = toBV64(rawFv);
        state.values[vid] = (tv == fv) ? tv : ctx_.make_ite(condNode, tv, fv);
        BVNodeId tk = effKind(tStop, vid);   // undefined on one side only is a kind
        BVNodeId fk = effKind(fStop, vid);
        setKind(state, vid, mergeKinds(condNode, tk, fk));
        if (tStop.undefValues.count(vid) && fStop.undefValues.count(vid)) state.undefValues.insert(vid);
        else state.undefValues.erase(vid);
    }

    outJoinBlk = joinBlk;
    return true;
}

}  // namespace bronze::check
