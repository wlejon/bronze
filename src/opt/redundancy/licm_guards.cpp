// Guard hoisting, self-warming member-cell matching, and LICM plan application.

#include "opt/redundancy/licm_internal.h"

#include <cassert>
#include <utility>

#include "il/effects.h"
#include "opt/core/cfg_edit.h"

namespace bronze::opt::redundancy {

using il::Op;

bool endsInLeave(const il::Block& block) {
    return !block.instructions.empty() && block.instructions.back().op == Op::Leave;
}

bool isCacheFill(Op op) { return op == Op::ProtoPublish || op == Op::MemberPublish; }

void insertBeforeTerminator(il::Function& fn, BlockId b, il::Instruction inst) {
    auto& insts = fn.blocks[b].instructions;
    assert(!insts.empty() && il::isTerminator(insts.back().op));
    insts.insert(insts.end() - 1, std::move(inst));
}

std::optional<SelfWarmMemberMatch> matchSelfWarmMemberBlock(const il::Function& fn, const DefUse& defs,
                                                            const Loop& loop, BlockId b, BlockId thenBlock,
                                                            BlockId elseBlock,
                                                            const std::function<bool(ValueId)>& invariant,
                                                            bool requireLeave) {
    if (fn.blocks[b].cold || fn.blocks[thenBlock].cold) return std::nullopt;
    if (!loop.contains(elseBlock) || !fn.blocks[elseBlock].cold) return std::nullopt;
    const auto& branch = fn.blocks[b].instructions.back();
    if (branch.op != Op::Branch || branch.operands.empty()) return std::nullopt;
    const il::Instruction* cmp = defs.defInstIs(fn, branch.operands[0], Op::PtrEq);
    if (cmp == nullptr || cmp->operands.size() != 2) return std::nullopt;

    int32_t cellIdx = -1;
    ValueId shapeId = kNoValue;
    for (int flip = 0; flip < 2; ++flip) {
        const ValueId s = flip ? cmp->operands[1] : cmp->operands[0];
        const ValueId c = flip ? cmp->operands[0] : cmp->operands[1];
        if (const il::Instruction* mc = defs.defInstIs(fn, c, Op::MemberCell)) {
            cellIdx = mc->immI32;
            shapeId = s;
            break;
        }
    }
    if (cellIdx < 0 || shapeId == kNoValue || !invariant(shapeId)) return std::nullopt;

    const il::Block& cold = fn.blocks[elseBlock];
    if (cold.instructions.size() < 2) return std::nullopt;
    const il::Instruction& coldTerm = cold.instructions.back();
    if (coldTerm.op != Op::Branch || coldTerm.operands.size() != 1) return std::nullopt;
    if (coldTerm.target.block != thenBlock || !coldTerm.target.args.empty()) return std::nullopt;
    const bool leaves = endsInLeave(fn.blocks[coldTerm.elseTarget.block]);
    if (requireLeave && !leaves) return std::nullopt;

    std::vector<il::Instruction> fills;
    bool hasOwnPublish = false;
    for (size_t i = 0; i + 1 < cold.instructions.size(); ++i) {
        const il::Instruction& inst = cold.instructions[i];
        switch (inst.op) {
            case Op::MemberPublish:
                for (ValueId v : inst.operands) {
                    if (!invariant(v)) return std::nullopt;
                }
                if (inst.immI32 == cellIdx) hasOwnPublish = true;
                fills.push_back(inst);
                break;
            case Op::LoadShape:
                if (inst.operands.size() != 1 || !invariant(inst.operands[0])) return std::nullopt;
                break;
            case Op::MemberCell:
                if (inst.immI32 != cellIdx) return std::nullopt;
                break;
            case Op::PtrEq:
                break;
            default:
                return std::nullopt;
        }
    }
    if (!hasOwnPublish) return std::nullopt;

    SelfWarmMemberMatch match;
    match.cellIdx = cellIdx;
    match.shapeId = shapeId;
    match.optimistic = leaves && fn.blocks[coldTerm.elseTarget.block].instructions.back().keyIndex == il::kResumeOptimistic;
    match.fills = std::move(fills);
    return match;
}

void planWarmMemberSteps(const il::Function& fn, const DefUse& defs, const Loop& loop,
                         const std::vector<BlockId>& rpoBlocks, uint32_t loopIndex, const LoopForest& loops,
                         const std::function<bool(ValueId)>& invariant, std::vector<Step>& steps) {
    std::vector<BlockId> guardedBlocks;
    std::vector<std::pair<int32_t, ValueId>> guardedCells;
    for (const Step& s : steps) {
        if (s.kind != Step::Kind::Guard) continue;
        guardedBlocks.push_back(s.block);
        if (s.warmKind == Step::WarmFill::MemberCell) {
            guardedCells.emplace_back(s.warmCell, s.warmShape);
        }
    }

    auto hasBlock = [&](BlockId b) {
        return std::find(guardedBlocks.begin(), guardedBlocks.end(), b) != guardedBlocks.end();
    };
    auto hasGuardedCell = [&](int32_t cell, ValueId shape) {
        return std::find(guardedCells.begin(), guardedCells.end(), std::pair<int32_t, ValueId>{cell, shape}) !=
               guardedCells.end();
    };

    const size_t firstWarm = steps.size();
    for (BlockId b : rpoBlocks) {
        if (!loop.contains(b) || loops.innermost(b) != loopIndex) continue;
        if (hasBlock(b)) continue;
        const auto& insts = fn.blocks[b].instructions;
        if (insts.empty()) continue;
        const il::Instruction& term = insts.back();
        if (term.op != Op::Branch || term.operands.empty()) continue;
        const BlockId thenBlock = term.target.block;
        const BlockId elseBlock = term.elseTarget.block;
        if (thenBlock == elseBlock) continue;

        auto match = matchSelfWarmMemberBlock(fn, defs, loop, b, thenBlock, elseBlock, invariant,
                                              /*requireLeave=*/false);
        if (!match || hasGuardedCell(match->cellIdx, match->shapeId)) continue;

        Step* existing = nullptr;
        for (size_t i = firstWarm; i < steps.size(); ++i) {
            if (steps[i].kind == Step::Kind::WarmMember && steps[i].warmCell == match->cellIdx &&
                steps[i].warmShape == match->shapeId) {
                existing = &steps[i];
                break;
            }
        }
        if (existing != nullptr) {
            existing->memberBlocks.push_back(b);
            continue;
        }

        Step step;
        step.kind = Step::Kind::WarmMember;
        step.warmKind = Step::WarmFill::MemberCell;
        step.warmCell = match->cellIdx;
        step.warmShape = match->shapeId;
        step.fills = std::move(match->fills);
        step.memberBlocks.push_back(b);
        steps.push_back(std::move(step));
    }
}

static BlockId hoistWarmMember(il::Function& fn, BlockId tail, const Step& step) {
    const BlockId handler = fn.blocks[tail].handler;
    const bool cold = fn.blocks[tail].cold;
    il::Instruction jump = std::move(fn.blocks[tail].instructions.back());
    fn.blocks[tail].instructions.pop_back();
    assert(jump.op == Op::Jump);

    const ValueId c0 = newValue(fn);
    il::Instruction cell0;
    cell0.op = Op::MemberCell;
    cell0.type = il::Type::Ptr;
    cell0.result = c0;
    cell0.immI32 = step.warmCell;
    fn.blocks[tail].instructions.push_back(std::move(cell0));

    const ValueId ok0 = newValue(fn);
    il::Instruction eq0;
    eq0.op = Op::PtrEq;
    eq0.type = il::Type::Bool;
    eq0.result = ok0;
    eq0.operands = {step.warmShape, c0};
    fn.blocks[tail].instructions.push_back(std::move(eq0));

    // newBlock invalidates references into fn.blocks: ids only from here.
    const ValueId okParam = newValue(fn);
    const BlockId cont = newBlock(fn).id;
    fn.blocks[cont].handler = handler;
    fn.blocks[cont].cold = cold;
    fn.blocks[cont].params.push_back(il::BlockParam{okParam, il::Type::Bool});
    fn.blocks[cont].instructions.push_back(std::move(jump));

    const BlockId coldFill = newBlock(fn).id;
    fn.blocks[coldFill].handler = handler;
    fn.blocks[coldFill].cold = true;
    for (const il::Instruction& fill : step.fills) fn.blocks[coldFill].instructions.push_back(fill);

    const ValueId c1 = newValue(fn);
    il::Instruction cell1;
    cell1.op = Op::MemberCell;
    cell1.type = il::Type::Ptr;
    cell1.result = c1;
    cell1.immI32 = step.warmCell;
    fn.blocks[coldFill].instructions.push_back(std::move(cell1));

    const ValueId ok1 = newValue(fn);
    il::Instruction eq1;
    eq1.op = Op::PtrEq;
    eq1.type = il::Type::Bool;
    eq1.result = ok1;
    eq1.operands = {step.warmShape, c1};
    fn.blocks[coldFill].instructions.push_back(std::move(eq1));

    il::Instruction fillJump;
    fillJump.op = Op::Jump;
    fillJump.target.block = cont;
    fillJump.target.args = {ok1};
    fn.blocks[coldFill].instructions.push_back(std::move(fillJump));

    il::Instruction br;
    br.op = Op::Branch;
    br.operands = {ok0};
    br.target.block = cont;
    br.target.args = {ok0};
    br.elseTarget.block = coldFill;
    fn.blocks[tail].instructions.push_back(std::move(br));

    for (BlockId mb : step.memberBlocks) {
        auto& term = fn.blocks[mb].instructions.back();
        assert(term.op == Op::Branch && !term.operands.empty());
        term.operands[0] = okParam;
    }
    return cont;
}

// Ends block `tail` (which ends in a jump to the loop header) with the
// hoisted guard instead, and answers the new end of the preheader chain.
BlockId hoistGuard(il::Function& fn, BlockId tail, const Step& step, const std::vector<BlockId>& loopBlocks,
                   ValueId* warmCondOut) {
    assert(fn.isSpeculated());
    const BlockId handler = fn.blocks[tail].handler;
    const bool cold = fn.blocks[tail].cold;
    il::Instruction jump = std::move(fn.blocks[tail].instructions.back());
    fn.blocks[tail].instructions.pop_back();
    assert(jump.op == Op::Jump);

    // newBlock invalidates references into fn.blocks: ids only from here.
    const BlockId cont = newBlock(fn).id;
    fn.blocks[cont].handler = handler;
    fn.blocks[cont].cold = cold;
    fn.blocks[cont].instructions.push_back(std::move(jump));

    const BlockId exit = newBlock(fn).id;
    fn.blocks[exit].handler = handler;
    fn.blocks[exit].cold = true;
    if (step.warmKind != Step::WarmFill::None && !step.exitOnTrue) {
        const BlockId coldFill = newBlock(fn).id;
        fn.blocks[coldFill].handler = handler;
        fn.blocks[coldFill].cold = true;
        for (const il::Instruction& fill : step.fills) fn.blocks[coldFill].instructions.push_back(fill);

        const BlockId ready = newBlock(fn).id;
        fn.blocks[ready].handler = handler;
        fn.blocks[ready].cold = cold;

        il::Instruction fillJump;
        fillJump.op = Op::Jump;
        fillJump.target.block = ready;
        fn.blocks[coldFill].instructions.push_back(std::move(fillJump));

        ValueId ok2 = kNoValue;
        if (step.warmKind == Step::WarmFill::MemberCell) {
            const ValueId c2 = newValue(fn);
            il::Instruction cellInst;
            cellInst.op = Op::MemberCell;
            cellInst.type = il::Type::Ptr;
            cellInst.result = c2;
            cellInst.immI32 = step.warmCell;
            fn.blocks[ready].instructions.push_back(std::move(cellInst));

            ok2 = newValue(fn);
            il::Instruction eqInst;
            eqInst.op = Op::PtrEq;
            eqInst.type = il::Type::Bool;
            eqInst.result = ok2;
            eqInst.operands = {step.warmShape, c2};
            fn.blocks[ready].instructions.push_back(std::move(eqInst));
        } else {
            ok2 = newValue(fn);
            il::Instruction pcInst;
            pcInst.op = Op::ProtoCell;
            pcInst.type = il::Type::Bool;
            pcInst.result = ok2;
            pcInst.immI32 = step.warmCell;
            fn.blocks[ready].instructions.push_back(std::move(pcInst));
        }
        il::Instruction recheck;
        recheck.op = Op::Branch;
        recheck.operands = {ok2};
        recheck.target.block = cont;
        recheck.elseTarget.block = exit;
        fn.blocks[ready].instructions.push_back(std::move(recheck));

        for (BlockId lb : loopBlocks) {
            for (il::Instruction& inst : fn.blocks[lb].instructions) {
                for (ValueId& v : inst.operands) {
                    if (v == step.cond) v = ok2;
                }
                for (ValueId& v : inst.target.args) {
                    if (v == step.cond) v = ok2;
                }
                for (ValueId& v : inst.elseTarget.args) {
                    if (v == step.cond) v = ok2;
                }
            }
        }
        if (warmCondOut != nullptr) *warmCondOut = ok2;

        std::vector<ValueId> state = step.target.buildState(fn, exit);
        il::Instruction leave;
        leave.op = Op::Leave;
        leave.calleeIndex = fn.speculatedFrom;
        leave.immI32 = static_cast<int32_t>(step.target.resumeId);
        leave.keyIndex = step.target.kind;
        leave.operands = std::move(state);
        fn.blocks[exit].instructions.push_back(std::move(leave));
        unprotectLeave(fn, exit);

        il::Instruction br;
        br.op = Op::Branch;
        br.operands = {step.cond};
        br.target.block = ready;
        br.elseTarget.block = coldFill;
        fn.blocks[tail].instructions.push_back(std::move(br));
        return cont;
    }
    for (const il::Instruction& fill : step.fills) fn.blocks[exit].instructions.push_back(fill);
    std::vector<ValueId> state = step.target.buildState(fn, exit);
    il::Instruction leave;
    leave.op = Op::Leave;
    leave.calleeIndex = fn.speculatedFrom;
    leave.immI32 = static_cast<int32_t>(step.target.resumeId);
    leave.keyIndex = step.target.kind;
    leave.operands = std::move(state);
    fn.blocks[exit].instructions.push_back(std::move(leave));
    unprotectLeave(fn, exit);

    il::Instruction br;
    br.op = Op::Branch;
    br.operands = {step.cond};
    br.target.block = step.exitOnTrue ? exit : cont;
    br.elseTarget.block = step.exitOnTrue ? cont : exit;
    fn.blocks[tail].instructions.push_back(std::move(br));
    return cont;
}

bool applyLicmPlan(JobContext& ctx, BlockId preheader, const std::vector<BlockId>& loopBlocks,
                   std::vector<Step> steps) {
    il::Function& fn = ctx.fn;
    if (steps.empty()) return false;
    std::vector<std::vector<uint8_t>> moved(fn.blocks.size());
    BlockId tail = preheader;
    for (size_t si = 0; si < steps.size(); ++si) {
        const Step& step = steps[si];
        if (step.kind == Step::Kind::Guard) {
            ValueId warmCond = kNoValue;
            tail = hoistGuard(fn, tail, step, loopBlocks, &warmCond);
            if (warmCond != kNoValue) {
                for (size_t sj = si + 1; sj < steps.size(); ++sj) {
                    if (steps[sj].cond == step.cond) steps[sj].cond = warmCond;
                }
            }
            ++ctx.stats.guardsHoisted;
            continue;
        }
        if (step.kind == Step::Kind::WarmMember) {
            tail = hoistWarmMember(fn, tail, step);
            ++ctx.stats.hoisted;
            continue;
        }
        if (step.kind == Step::Kind::ParamGuard) {
            const ValueId cond = newValue(fn);
            il::Instruction test;
            test.op = step.wantI32 ? Op::IsI32 : Op::IsNumber;
            test.type = il::Type::Bool;
            test.result = cond;
            test.operands = {step.initValue};
            insertBeforeTerminator(fn, tail, std::move(test));

            Step guardStep = step;
            guardStep.cond = cond;
            tail = hoistGuard(fn, tail, guardStep, loopBlocks);

            const ValueId unboxed = newValue(fn);
            il::Instruction unbox;
            unbox.op = step.wantI32 ? Op::UnboxI32 : Op::UnboxF64;
            unbox.type = step.wantI32 ? il::Type::I32 : il::Type::F64;
            unbox.result = unboxed;
            unbox.operands = {step.initValue};
            insertBeforeTerminator(fn, tail, std::move(unbox));

            const ValueId reboxed = newValue(fn);
            il::Instruction box;
            box.op = Op::Box;
            box.type = il::Type::Dynamic;
            box.boxType = unbox.type;
            box.result = reboxed;
            box.operands = {unboxed};
            insertBeforeTerminator(fn, tail, std::move(box));

            fn.blocks[tail].instructions.back().target.args[step.paramIndex] = reboxed;
            ++ctx.stats.guardsHoisted;
            continue;
        }
        assert(step.block != tail);
        auto& marks = moved[step.block];
        if (marks.empty()) marks.assign(fn.blocks[step.block].instructions.size(), 0);
        marks[step.index] = 1;
        insertBeforeTerminator(fn, tail, fn.blocks[step.block].instructions[step.index]);
        ++ctx.stats.hoisted;
    }
    for (size_t b = 0; b < moved.size(); ++b) {
        if (moved[b].empty()) continue;
        auto& insts = fn.blocks[b].instructions;
        std::vector<il::Instruction> kept;
        kept.reserve(insts.size());
        for (size_t i = 0; i < insts.size(); ++i) {
            if (!moved[b][i]) kept.push_back(std::move(insts[i]));
        }
        insts = std::move(kept);
    }
    return true;
}

}  // namespace bronze::opt::redundancy
