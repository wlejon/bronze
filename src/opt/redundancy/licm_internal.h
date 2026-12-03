#pragma once

// Shared guard-hoisting and self-warming member-cell helpers for licm.cpp.

#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "il/il.h"
#include "opt/core/cfg.h"
#include "opt/core/loops.h"
#include "opt/core/uses.h"
#include "opt/redundancy/jobs.h"

namespace bronze::opt::redundancy {

// One step of a loop's LICM plan, applied in order at the preheader's end.
struct Step {
    enum class Kind : uint8_t { Move, Guard, WarmMember, ParamGuard };
    enum class WarmFill : uint8_t { None, MemberCell, ProtoCell };
    Kind kind = Kind::Move;
    // The instruction to move (Move), or the guard's block (Guard).
    BlockId block = kNoBlock;
    uint32_t index = 0;
    // Guard / ParamGuard.
    ValueId cond = kNoValue;
    bool exitOnTrue = false;
    LeaveTarget target;
    // The cache fills copied to the hoisted exit / cold fill block.
    std::vector<il::Instruction> fills;
    WarmFill warmKind = WarmFill::None;
    int32_t warmCell = 0;
    ValueId warmShape = kNoValue;
    // WarmMember only: loop branch blocks whose condition becomes the preheader's
    // warmed member-cell result.
    std::vector<BlockId> memberBlocks;
    // ParamGuard only: loop header parameter index, loop-entry argument, and
    // whether to guard `is.i32` / unbox to i32 vs `is.number` / unbox to f64.
    uint32_t paramIndex = 0;
    ValueId initValue = kNoValue;
    bool wantI32 = false;
};

struct SelfWarmMemberMatch {
    int32_t cellIdx = 0;
    ValueId shapeId = il::kNoValue;
    bool optimistic = false;
    std::vector<il::Instruction> fills;
};

bool endsInLeave(const il::Block& block);
bool isCacheFill(il::Op op);
void insertBeforeTerminator(il::Function& fn, BlockId b, il::Instruction inst);

std::optional<SelfWarmMemberMatch> matchSelfWarmMemberBlock(const il::Function& fn, const DefUse& defs,
                                                            const Loop& loop, BlockId b, BlockId thenBlock,
                                                            BlockId elseBlock,
                                                            const std::function<bool(ValueId)>& invariant,
                                                            bool requireLeave = true);

void planWarmMemberSteps(const il::Function& fn, const DefUse& defs, const Loop& loop,
                         const std::vector<BlockId>& rpoBlocks, uint32_t loopIndex, const LoopForest& loops,
                         const std::function<bool(ValueId)>& invariant, std::vector<Step>& steps);

BlockId hoistGuard(il::Function& fn, BlockId tail, const Step& step, const std::vector<BlockId>& loopBlocks,
                   ValueId* warmCondOut = nullptr);

bool applyLicmPlan(JobContext& ctx, BlockId preheader, const std::vector<BlockId>& loopBlocks,
                   std::vector<Step> steps);

}  // namespace bronze::opt::redundancy
