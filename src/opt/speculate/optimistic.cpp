// The optimistic copy's own steps (optimistic.h has the design).

#include "opt/speculate/optimistic.h"

#include <algorithm>
#include <cassert>

#include "opt/core/cfg.h"
#include "opt/core/cfg_edit.h"

namespace bronze::opt::speculate {

std::vector<SitePlan> sitesOutsideLeftCode(const il::Function& generic, const FunctionPlan& plan) {
    if (plan.neverEntered.empty()) return plan.sites;
    const Cfg cfg(generic);
    const DomTree dom(cfg);
    std::vector<SitePlan> out;
    for (const SitePlan& site : plan.sites) {
        const bool left = std::any_of(plan.neverEntered.begin(), plan.neverEntered.end(),
                                      [&](BlockId b) { return dom.dominates(b, site.block); });
        if (!left) out.push_back(site);
    }
    return out;
}

void leaveAt(RewriteContext& ctx, BlockId b, bool optimistic) {
    il::Function& s = ctx.speculated;
    assert(b < s.blocks.size() && !s.blocks[b].instructions.empty());
    const uint32_t id = ctx.resume.at(b, 0, optimistic);
    il::Instruction leave;
    leave.op = il::Op::Leave;
    leave.type = il::Type::Void;
    leave.calleeIndex = ctx.genericIndex;
    leave.immI32 = static_cast<int32_t>(id);
    leave.keyIndex = optimistic ? il::kResumeOptimistic : 0;
    // The point's state is liveBefore(G, b, 0): b's parameters and values
    // from blocks dominating b, which the copy has under G's ids there.
    leave.operands = ctx.resume.state(id);
    leave.span = s.blocks[b].instructions.front().span;
    s.blocks[b].instructions.clear();
    s.blocks[b].instructions.push_back(std::move(leave));
    s.blocks[b].cold = true;
    s.blocks[b].handler = il::kNoBlock;
}

uint32_t leaveNeverEntered(RewriteContext& ctx, const std::vector<BlockId>& blocks) {
    assert(ctx.optimistic);
    il::Function& s = ctx.speculated;
    const auto turned = static_cast<uint32_t>(blocks.size());
    for (BlockId b : blocks) leaveAt(ctx, b, true);
    ctx.optimisticExits += turned;
    if (turned != 0) removeUnreachableBlocks(s);
    return turned;
}

}  // namespace bronze::opt::speculate
