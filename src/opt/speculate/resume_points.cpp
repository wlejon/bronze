#include "opt/speculate/resume_points.h"

#include <algorithm>
#include <cassert>

namespace bronze::opt::speculate {

ResumePoints::ResumePoints(const il::Function& generic)
    : generic_(generic), cfg_(generic), live_(generic, cfg_, /*pruneDead=*/true) {
    // Ids are unique within G. A G that already carries points (none does
    // today: the step runs once, on lowering's output) keeps them, and the new
    // ones start past the largest.
    for (const il::Block& block : generic.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            if (inst.op == il::Op::ResumePoint && inst.immI32 >= 0) {
                nextId_ = std::max(nextId_, static_cast<uint32_t>(inst.immI32) + 1);
            }
        }
    }
}

uint32_t ResumePoints::at(BlockId block, uint32_t index, bool optimistic) {
    assert(!inserted_ && "a resume point asked for after they were written into G");
    assert(block < generic_.blocks.size() && index < generic_.blocks[block].instructions.size());
    const Location key{block, index, optimistic};
    if (auto it = byLocation_.find(key); it != byLocation_.end()) return it->second;
    Point p;
    p.block = block;
    p.index = index;
    p.id = nextId_++;
    p.optimistic = optimistic;
    p.state = live_.liveBefore(generic_, block, index);
    byLocation_.emplace(key, p.id);
    points_.push_back(std::move(p));
    return points_.back().id;
}

bool ResumePoints::has(BlockId block, uint32_t index, bool optimistic) const {
    return byLocation_.count(Location{block, index, optimistic}) != 0;
}

const std::vector<ValueId>& ResumePoints::state(uint32_t id) const {
    // The ids are given out in the order of points_, one after another.
    if (!points_.empty() && id >= points_.front().id && id - points_.front().id < points_.size()) {
        return points_[id - points_.front().id].state;
    }
    assert(false && "state of a resume point this function never made");
    static const std::vector<ValueId> none;
    return none;
}

void ResumePoints::insertInto(il::Function& generic) {
    assert(&generic == &generic_ && !inserted_);
    inserted_ = true;
    // Each block with points is written once, its points merged in by their
    // indices; at one location the ordinary point comes before the optimistic.
    std::vector<const Point*> order;
    order.reserve(points_.size());
    for (const Point& p : points_) order.push_back(&p);
    std::sort(order.begin(), order.end(), [](const Point* a, const Point* b) {
        if (a->block != b->block) return a->block < b->block;
        if (a->index != b->index) return a->index < b->index;
        return !a->optimistic && b->optimistic;
    });
    for (size_t first = 0; first < order.size();) {
        size_t last = first;
        while (last < order.size() && order[last]->block == order[first]->block) ++last;
        auto& insts = generic.blocks[order[first]->block].instructions;
        std::vector<il::Instruction> merged;
        merged.reserve(insts.size() + (last - first));
        for (uint32_t i = 0; i < insts.size(); ++i) {
            for (; first < last && order[first]->index == i; ++first) {
                const Point& p = *order[first];
                il::Instruction rp;
                rp.op = il::Op::ResumePoint;
                rp.type = il::Type::Void;
                rp.result = il::kNoValue;
                rp.immI32 = static_cast<int32_t>(p.id);
                rp.keyIndex = p.optimistic ? il::kResumeOptimistic : 0;
                rp.operands = p.state;
                rp.span = insts[i].span;
                merged.push_back(std::move(rp));
            }
            merged.push_back(std::move(insts[i]));
        }
        insts = std::move(merged);
        first = last;
    }
}

}  // namespace bronze::opt::speculate
