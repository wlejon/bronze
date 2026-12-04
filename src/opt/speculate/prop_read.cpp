// PROPERTY READ: `r = prop.get %obj, <key>` on own data slots.
//
// Evidence (evidence.cpp planPropRead): every receiver was a plain object of
// one of 1..kMaxChainShapes shapes, each holding the key as an OWN property —
// a harvest's `own` ways, or a recorded Shape site's names that list the key.
// The slot is the key's position by the slot rule (shape_key.h), and the
// shape cell's key is the profile's name verbatim.
//
// One shape:
//     guard is.object %obj
//     guard ptr.eq (load.shape %obj), (shape.cell n)
//     r = slot.load %obj, k
//
// Several shapes (2..kMaxChainShapes, or a receiver's shape set): one
// `is.object` guard and one shape load, then the slot dispatch of
// prop_shape.cpp emitSlotDispatch, a `slot.load` per distinct slot jumping to
// a join whose parameter is `r`.
//
// Why exact: the loader resolves a cell only to a shape whose every property
// is a plain data property in the representation its name spells
// (shape_key.h), so for an object at that shape [[Get]] of the key is its own
// data property, found without a prototype walk, a getter or a proxy trap —
// the slot's Value, a Number when the name spells the key `%k`. Nothing
// before the last guard is observable (tests and header loads), so a failure
// re-runs the generic `prop.get` in G with nothing done.
// `proto` ways are data member cells (member_data.cpp), `accessor` ways
// getter cells (member_call.cpp), and `array` ways stay generic; `absent`
// ways are member cells or, beside own ways or past what cells cover, a
// slot-keyed read's `shape.lacks` arm (prop_slot.cpp).

#include "opt/speculate/sites.h"

namespace bronze::opt::speculate {

void rewritePropRead(RewriteContext& ctx, const SitePlan& plan) {
    assert(plan.kind == SiteKind::PropRead && !plan.shapes.empty() && plan.shapes.size() <= kMaxSetShapes);
    GuardBuilder b(ctx, plan.block, plan.index);
    const il::Instruction& site = b.site();
    assert(site.op == il::Op::PropGet && site.type == il::Type::Dynamic && site.result != il::kNoValue);
    const ValueId object = site.operands[0];

    // A slot every shape that reaches the load keeps a double one is read
    // as a Number (il_op.h SlotLoad `number`).
    auto slotLoad = [&](int32_t slot, bool number) {
        il::Instruction load;
        load.op = il::Op::SlotLoad;
        load.type = il::Type::Dynamic;
        load.operands = {object};
        load.immI32 = slot;
        if (number) {
            load.boxType = il::Type::F64;
            ++ctx.stats.numberSlotReads;
        }
        return load;
    };

    if (plan.shapes.size() == 1) {
        const ShapeSlot& s0 = plan.shapes.front();
        const bool number = holdsNumber(b, s0);
        const uint32_t keyIndex = site.keyIndex;
        if (ctx.optimistic) {
            const BlockId exit = b.exitBeforeOptimistic();
            b.guardTo(b.emit(il::Op::IsObject, il::Type::Bool, {object}), true, exit);
            const ValueId shape = b.emit(il::Op::LoadShape, il::Type::Ptr, {object});
            b.guardTo(emitShapeIs(b, shape, s0.key), true, exit);
            b.emitResult(slotLoad(s0.slot, number));
        } else if (ctx.hasOptimisticTwin) {
            const BlockId join = b.newBlock();
            const BlockId other = b.genericArm(join, {}, /*mayLeave=*/false);
            b.resultParam(join);
            const BlockId shapeBlk = b.newBlock();
            const BlockId coldSlot = b.newBlock();
            const BlockId hitBlk = b.newBlock();
            ctx.speculated.blocks[coldSlot].cold = true;
            b.branch(b.emit(il::Op::IsObject, il::Type::Bool, {object}), shapeBlk, {}, other, {});
            b.moveTo(shapeBlk);
            const ValueId shape = b.emit(il::Op::LoadShape, il::Type::Ptr, {object});
            b.branch(emitShapeIs(b, shape, s0.key), hitBlk, {}, coldSlot, {});
            b.moveTo(coldSlot);
            il::Instruction test;
            test.op = il::Op::ShapeHasOwn;
            test.type = il::Type::Bool;
            test.operands = {shape};
            test.immI32 = (s0.slot << il::kHasOwnSlotShift) | (number ? il::kHasOwnNumber : 0);
            test.keyIndex = keyIndex;
            b.branch(b.emitInst(std::move(test)), hitBlk, {}, other, {});
            b.moveTo(hitBlk);
            b.jump(join, {b.emitInst(slotLoad(s0.slot, number))});
            b.moveTo(join);
        } else {
            guardShape(b, object, s0.key);
            b.emitResult(slotLoad(s0.slot, number));
        }
        b.finish();
        ++ctx.stats.propReads;
        return;
    }

    emitSlotDispatch(b, plan, object,
                     [&](const SlotGroup& g, BlockId) { return b.emitInst(slotLoad(g.slot, g.allNumber)); });
    b.finish();
    ++ctx.stats.propReads;
    ++ctx.stats.propReadChains;
}

}  // namespace bronze::opt::speculate
