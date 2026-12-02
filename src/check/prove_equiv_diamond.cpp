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

// Module init's arm: forward blocks of straight code to `target`, none with a
// handler, none branching, returning or throwing (what it calls may change
// the heap: those are merged).
bool reachesTargetStraight(const il::Function& fn, il::BlockId start, il::BlockId target, uint32_t maxBlock) {
    for (il::BlockId b = start;;) {
        if (b == target) return true;
        if (b > target || b >= fn.blocks.size() || b >= maxBlock) return false;
        const il::Block& blk = fn.blocks[b];
        if (blk.instructions.empty() || blk.handler != il::kNoBlock) return false;
        for (const auto& inst : blk.instructions) {
            if (inst.op == il::Op::Ret || inst.op == il::Op::Throw || inst.op == il::Op::Branch ||
                inst.op == il::Op::ExcTake)
                return false;
        }
        const auto& term = blk.instructions.back();
        if (term.op != il::Op::Jump || term.target.block <= b) return false;
        b = term.target.block;
    }
}

// Whether two maps keyed by SSA value agree on every value both sides hold
// (one an arm alone made is not used past the join).
template <typename M>
bool agreeOnShared(const M& a, const M& b, const SymState& ta, const SymState& fa) {
    auto shared = [&](auto k) { return ta.values.count(k) > 0 && fa.values.count(k) > 0; };
    for (const auto& [k, v] : a) {
        if (!shared(k)) continue;
        auto it = b.find(k);
        if (it == b.end() || !(it->second == v)) return false;
    }
    for (const auto& [k, v] : b) {
        if (shared(k) && !a.count(k)) return false;
    }
    return true;
}

}  // namespace

// Module init's `if (c) <calls>` on a value it cannot decide (a host's): the
// two arms' states merged at the join, rather than all that follows run once
// for each (a run of such tests doubles the paths each time). Only where the
// arms differ in values, variables, the heap's fields and the world, and
// nothing else.
bool SymbolicIlBuilder::tryMergeInitDiamond(const il::Function& fn,
                                            il::BlockId curBlkId,
                                            const il::Instruction& branchInst,
                                            BVNodeId condNode,
                                            uint32_t steps,
                                            uint32_t inlineDepth,
                                            SymState& state,
                                            il::BlockId& outJoinBlk) {
    const il::BlockId tBlk = branchInst.target.block;
    const il::BlockId fBlk = branchInst.elseTarget.block;
    if (tBlk <= curBlkId || fBlk <= curBlkId || tBlk >= fn.blocks.size() || fBlk >= fn.blocks.size()) return false;
    const uint32_t limit = std::min<uint32_t>(static_cast<uint32_t>(fn.blocks.size()), curBlkId + 24u);
    il::BlockId joinBlk = il::kNoBlock;
    for (uint32_t cand = std::min(tBlk, fBlk); cand < limit; ++cand) {
        if (reachesTargetStraight(fn, tBlk, cand, limit) && reachesTargetStraight(fn, fBlk, cand, limit)) {
            joinBlk = cand;
            break;
        }
    }
    if (joinBlk == il::kNoBlock) return false;
    const bool haltedBefore = initHalted_;

    SymState tState = state;
    tState.heap.unifyBranchAlias(heapTable_, branchInst.operands[0], condNode, true);
    applyEdgeArgsInPlace(fn, branchInst.target, tState);
    SymState tStop;
    tStop.nextEnvId = 0;   // (set where the arm reaches the join)
    auto tOut = evalBlockPath(fn, tBlk, std::move(tState), steps + 1, inlineDepth, joinBlk, &tStop);
    if (!tOut.supported || !tOut.hasReturn || tStop.nextEnvId == 0 || initHalted_ != haltedBefore) return false;

    SymState fState = state;
    fState.heap.unifyBranchAlias(heapTable_, branchInst.operands[0], condNode, false);
    applyEdgeArgsInPlace(fn, branchInst.elseTarget, fState);
    SymState fStop;
    fStop.nextEnvId = 0;
    auto fOut = evalBlockPath(fn, fBlk, std::move(fState), steps + 1, inlineDepth, joinBlk, &fStop);
    if (!fOut.supported || !fOut.hasReturn || fStop.nextEnvId == 0 || initHalted_ != haltedBefore) return false;

    const SymState& t = tStop;
    const SymState& f = fStop;
    // What is not merged is the same on both sides.
    if (t.envGlobalRefs != f.envGlobalRefs || t.envArrays != f.envArrays || t.envParent != f.envParent ||
        t.envOrigin != f.envOrigin || t.envFuncRefs != f.envFuncRefs || t.envFuncEnvs != f.envFuncEnvs ||
        t.funcCapturedEnvs != f.funcCapturedEnvs || t.funcOwnerCtor != f.funcOwnerCtor || t.envUndef != f.envUndef || t.envFloor != f.envFloor || t.loopHeaderVisits != f.loopHeaderVisits ||
        t.nextEnvId != f.nextEnvId || t.isConstructCall != f.isConstructCall || t.receiverId != f.receiverId ||
        t.throwHeap != f.throwHeap) {
        return false;
    }
    // A prototype read on one side (`F.prototype`): the object it is, and its
    // constructor, are so on both.
    auto unionOf = [](const auto& a, const auto& b, const auto& base, auto& out) {
        for (const auto& [k, v] : b) {
            auto it = a.find(k);
            if (it != a.end() && !(it->second == v)) return false;
            if (it == a.end() && base.count(k)) return false;   // (removed on one side)
            out[k] = v;
        }
        for (const auto& [k, v] : a)
            if (!b.count(k) && base.count(k)) return false;
        return true;
    };
    auto protoToCtor = t.protoToCtor;
    auto ctorToProto = t.ctorToProto;
    if (!unionOf(t.protoToCtor, f.protoToCtor, state.protoToCtor, protoToCtor) ||
        !unionOf(t.ctorToProto, f.ctorToProto, state.ctorToProto, ctorToProto))
        return false;
    uint32_t moduleCtorIdx = t.moduleCtorIdx;
    if (t.moduleCtorIdx != f.moduleCtorIdx) {
        if (t.moduleCtorIdx == state.moduleCtorIdx) moduleCtorIdx = f.moduleCtorIdx;
        else if (f.moduleCtorIdx != state.moduleCtorIdx) return false;
    }
    auto propFuncRefs = t.heap.propFuncRefs;
    {
        auto isCtorOfProto = [&](const std::string& k, uint32_t v) {
            static const std::string kCtor = ".constructor";
            if (k.size() <= kCtor.size() || k.compare(k.size() - kCtor.size(), kCtor.size(), kCtor) != 0) return false;
            auto p = protoToCtor.find(k.substr(0, k.size() - kCtor.size()));
            return p != protoToCtor.end() && p->second == v;
        };
        for (const auto* side : {&t.heap.propFuncRefs, &f.heap.propFuncRefs}) {
            const auto& other = side == &t.heap.propFuncRefs ? f.heap.propFuncRefs : t.heap.propFuncRefs;
            for (const auto& [k, v] : *side) {
                auto o = other.find(k);
                if (o != other.end()) {
                    if (o->second != v) return false;
                    continue;
                }
                if (!isCtorOfProto(k, v)) return false;
                propFuncRefs[k] = v;
            }
        }
    }
    for (const auto* m : {&t.envSlots, &f.envSlots}) {
        for (const auto& [k, v] : *m)
            if (!t.envSlots.count(k) || !f.envSlots.count(k)) return false;
    }
    for (const auto* m : {&t.envKinds, &f.envKinds}) {
        for (const auto& [k, v] : *m)
            if (!t.envKinds.count(k) || !f.envKinds.count(k)) return false;
    }
    const SymbolicHeapState& th = t.heap;
    const SymbolicHeapState& fh = f.heap;
    if (th.envObjPaths != fh.envObjPaths || th.propObjAliases != fh.propObjAliases ||
        th.stringPaths != fh.stringPaths || th.arrayPaths != fh.arrayPaths || th.propFuncEnvs != fh.propFuncEnvs || th.propGlobalRefs != fh.propGlobalRefs ||
        th.localObjCounter != fh.localObjCounter || th.madeByModuleInit != fh.madeByModuleInit ||
        th.initWrites != fh.initWrites || th.startWorld != fh.startWorld || th.escapedLocals != fh.escapedLocals ||
        th.leftAsFound != fh.leftAsFound || th.objComparisons.size() != state.heap.objComparisons.size() ||
        fh.objComparisons.size() != state.heap.objComparisons.size() ||
        th.divResults.size() != state.heap.divResults.size() || fh.divResults.size() != state.heap.divResults.size())
        return false;
    if (!agreeOnShared(t.globalRefs, f.globalRefs, t, f) || !agreeOnShared(t.arrayValues, f.arrayValues, t, f) ||
        !agreeOnShared(t.envIds, f.envIds, t, f) || !agreeOnShared(t.funcRefs, f.funcRefs, t, f) ||
        !agreeOnShared(t.funcEnvs, f.funcEnvs, t, f) || !agreeOnShared(t.ctorOf, f.ctorOf, t, f) ||
        !agreeOnShared(t.typeofOf, f.typeofOf, t, f) || !agreeOnShared(th.objPaths, fh.objPaths, t, f))
        return false;
    auto isStr = [](const SymState& s, il::ValueId v) { return s.hashedStrings.count(v) > 0 || s.heap.isStringValue(v); };
    for (const auto& [vid, unused] : t.values) {
        (void)unused;
        if (f.values.count(vid) && isStr(t, vid) != isStr(f, vid)) return false;
    }

    SymState merged = t;
    merged.pathCond = state.pathCond;
    merged.symbolicLoopActive = t.symbolicLoopActive || f.symbolicLoopActive;
    auto ite = [&](BVNodeId a, BVNodeId b) { return a == b ? a : ctx_.make_ite(condNode, a, b); };
    merged.threwCond = ite(t.threwCond ? t.threwCond : zero1_, f.threwCond ? f.threwCond : zero1_);
    merged.exceededCond = ite(t.exceededCond ? t.exceededCond : zero1_, f.exceededCond ? f.exceededCond : zero1_);
    for (auto& [k, v] : merged.envSlots) v = ite(v, f.envSlots.at(k));
    for (auto& [k, v] : merged.envKinds) v = ite(v, f.envKinds.at(k));
    for (auto& [vid, v] : merged.values) {
        if (!f.values.count(vid)) continue;
        v = ite(toBV64(v), toBV64(f.values.at(vid)));
        setKind(merged, vid, mergeKinds(condNode, effKind(t, vid), effKind(f, vid)));
        if (!(t.undefValues.count(vid) && f.undefValues.count(vid))) merged.undefValues.erase(vid);
        if (isStr(t, vid) && !state.heap.isStringValue(vid)) merged.hashedStrings.insert(vid);
    }
    merged.heap = SymbolicHeapState::mergeBranches(heapTable_, condNode, th, fh);
    merged.heap.propFuncRefs = std::move(propFuncRefs);
    merged.protoToCtor = std::move(protoToCtor);
    merged.ctorToProto = std::move(ctorToProto);
    merged.moduleCtorIdx = moduleCtorIdx;
    state = std::move(merged);
    outJoinBlk = joinBlk;
    return true;
}

bool SymbolicIlBuilder::tryMergeLocalDiamond(const il::Function& fn,
                                             il::BlockId curBlkId,
                                             const il::Instruction& branchInst,
                                             BVNodeId condNode,
                                             uint32_t steps,
                                             uint32_t inlineDepth,
                                             SymState& state,
                                             il::BlockId& outJoinBlk) {
    if (inModuleInit_)
        return tryMergeInitDiamond(fn, curBlkId, branchInst, condNode, steps, inlineDepth, state, outJoinBlk);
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
