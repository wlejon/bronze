// THE INDEX OF A FOR-OF OVER AN ARRAY (lower_iter_loop.cpp): an i32 counted up
// from 0 and read as unsigned (`ushr %i, 0`), which holds every index an array
// can have. Speculated, the loop's length is an i32 l behind a guard l >= 0, and
// then the unsigned reading comes down to the i32 the element access wants:
//
//   cmp.lt (ushr %i, 0), l   is  in.bounds %i, l   ((uint32)i < (uint32)l, l >= 0)
//   box.f64 (ushr %i, 0)     is  box.i32 %i        where that held: i < l < 2^31
//   is.i32 (ushr %i, 0)      is  true              there
//   unbox.i32 (ushr %i, 0)   is  %i                there
//
// (two boxes of one Number: nothing tells them apart but a tag test).

#include "opt/redundancy/tests.h"

#include "opt/core/cfg.h"
#include "opt/core/fact_env.h"

namespace bronze::opt::redundancy {

using il::Op;

namespace {

ValueId unsignedReading(const ValueView& values, ValueId v) {
    const il::Instruction* d = values.defIs(v, Op::UShr);
    if (d == nullptr || d->type != il::Type::F64 || d->operands.size() != 2) return kNoValue;
    const il::Instruction* by = values.defIs(d->operands[1], Op::ConstI32);
    return by != nullptr && by->immI32 == 0 ? d->operands[0] : kNoValue;
}

// The i32 `v` (an f64) is the Number of.
ValueId int32Source(const ValueView& values, ValueId v) {
    if (const il::Instruction* d = values.defIs(v, Op::I32ToF64)) return d->operands[0];
    if (const il::Instruction* u = values.defIs(v, Op::UnboxF64)) {
        const il::Instruction* box = values.defIs(u->operands[0], Op::Box);
        if (box != nullptr && box->boxType == il::Type::I32) return box->operands[0];
    }
    return kNoValue;
}

// Whether a branch on `cmp.ge %v, 0` lets only its true side reach `b`.
bool atLeastZero(const il::Function& fn, const Cfg& cfg, const DomTree& dom, const ValueView& values, BlockId b,
                 ValueId v) {
    for (BlockId d = b; d != kNoBlock; d = dom.idom(d)) {
        const std::optional<Edge> in = cfg.uniqueInEdge(d);
        if (!in || in->kind != EdgeKind::BranchThen) continue;
        const il::Instruction* cmp = values.defIs(fn.blocks[in->from].instructions.back().operands[0], Op::CmpGe);
        if (cmp == nullptr || cmp->operands[0] != v) continue;
        const il::Instruction* zero = values.defIs(cmp->operands[1], Op::ConstI32);
        if (zero != nullptr && zero->immI32 == 0) return true;
    }
    return false;
}

// The i32 the unsigned reading `v` is the Number of, where the index is below
// a length that is no less than 0.
ValueId boundedIndex(BlockId b, ValueId v, const il::Function& fn, const Cfg& cfg, const DomTree& dom,
                     const FactEnv& facts, const ValueView& values) {
    const ValueId i = unsignedReading(values, v);
    if (i == kNoValue) return kNoValue;
    for (ValueId length : facts.inBoundsLimits(i)) {
        if (atLeastZero(fn, cfg, dom, values, b, length)) return i;
    }
    return kNoValue;
}

}  // namespace

ValueId unsignedIndexInt32(const il::Instruction& inst, BlockId b, const il::Function& fn, const Cfg& cfg,
                           const DomTree& dom, const FactEnv& facts, const ValueView& values) {
    if (inst.op != Op::UnboxI32 || inst.operands.size() != 1) return kNoValue;
    return boundedIndex(b, inst.operands[0], fn, cfg, dom, facts, values);
}

bool foldUnsignedIndex(il::Instruction& inst, BlockId b, const il::Function& fn, const Cfg& cfg, const DomTree& dom,
                       const FactEnv& facts, const ValueView& values) {
    if (inst.op == Op::CmpLt && inst.operands.size() == 2) {
        const ValueId i = unsignedReading(values, inst.operands[0]);
        if (i == kNoValue) return false;
        const ValueId length = int32Source(values, inst.operands[1]);
        if (length == kNoValue || !atLeastZero(fn, cfg, dom, values, b, length)) return false;
        inst.op = Op::InBounds;
        inst.operands = {i, length};
        return true;
    }
    if (inst.op == Op::Box && inst.boxType == il::Type::F64 && inst.operands.size() == 1) {
        const ValueId i = boundedIndex(b, inst.operands[0], fn, cfg, dom, facts, values);
        if (i == kNoValue) return false;
        inst.boxType = il::Type::I32;
        inst.operands = {i};
        return true;
    }
    if (inst.op == Op::IsI32 && inst.operands.size() == 1) {
        const ValueId i = boundedIndex(b, inst.operands[0], fn, cfg, dom, facts, values);
        if (i == kNoValue) return false;
        inst.op = Op::CmpEq;
        inst.operands = {i, i};
        return true;
    }
    return false;
}

}  // namespace bronze::opt::redundancy
