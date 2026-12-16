// SLOT-KEYED PROPERTY ACCESS: `r = prop.get %obj, <key>` and the assignment
// `prop.set %obj, <key>, %v` on receivers that come in more shapes than a
// chain of identity tests covers.
//
// Evidence (evidence.cpp planSlotKeyed): the site's cache was full, or met
// receivers none of its ways could hold, and every shape its ways sampled
// keeps the key as an own data property (writable, for a write) at one of at
// most kMaxChainShapes slots. three.js's Object3D fields are the case: every
// subclass's constructor runs Object3D's first, so `this.matrixWorld` sits at
// one slot in a Bone, a Mesh and a light alike, on a dozen shapes.
//
//     br is.object %obj, L, G
//  L: s = load.shape %obj
//     br shape.has_own s, <k1>, "key", H1, N1    H1: r1 = slot.load %obj, k1 ; jump J(r1)
// N1: br shape.has_own s, <k2>, "key", H2, G     H2: r2 = slot.load %obj, k2 ; jump J(r2)
//  G: r3 = prop.get %obj, <key>, <a fresh IC> ; jump J(r3)            (cold)
//  J(r): ...
//
// and for a write the same with `slot.store %obj, k, %v` in each Hi and the
// write form of the test (writable, and the shape no prototype's), so the
// store is OrdinarySet's in-place write of an existing own data property: no
// setter can be reached and no prototype's member cell is invalidated. Any
// receiver the tests do not answer, a primitive included, takes the generic
// access in the cold arm and the function stays in S: nothing here leaves.
//
// ABSENT KEYS. A read whose ways also found the key nowhere (evidence.cpp
// planPropRead: more receivers than member cells cover, or own ways beside
// them) tests the shape's absent cache too, before the slots when most ways
// were absent ones:
//
//     br shape.lacks %obj, s, "key", U, N     U: jump J(undefined)
//
// `shape.lacks` is answered by the runtime for a plain receiver and recorded
// per shape under the prototype epoch (il_op.h ShapeLacks), so a shape the
// ways never saw is answered too, and a receiver it does not answer takes
// the generic arm.
//
// DOUBLE SLOTS (runtime/slot_repr.h). The table says which slots are double
// ones (BRONZE_ABI_SLOTKEY_NUMBER). A read tests the plain form, which takes
// either representation, unless every sampled shape keeps the key at that
// slot a double one: then it tests the Number form, and the load is a
// Number. A write first tests the form that takes either representation and
// stores a Number; any other value tests the boxed form:
//
//  T: br shape.has_own s, <k> write number, "key", N, T'
//  N: br is.number %v, H, B
//  B: br shape.has_own s, <k> write, "key", H, T'
//  H: slot.store %obj, k, %v ; jump J

#include "opt/speculate/sites.h"

namespace bronze::opt::speculate {

namespace {

bool isKnownNonNumberVal(const il::Function& fn, ValueId v) {
    for (const il::Block& blk : fn.blocks) {
        for (const il::Instruction& inst : blk.instructions) {
            if (inst.result != v) continue;
            switch (inst.op) {
                case il::Op::ConstBool:
                case il::Op::ConstNull:
                case il::Op::ConstUndefined:
                case il::Op::CreateObject:
                case il::Op::CreateArray:
                case il::Op::ObjectLiteral:
                case il::Op::ArrayLiteral:
                case il::Op::CreateFunction:
                case il::Op::FunctionRef:
                case il::Op::CreateThis:
                case il::Op::ConcatEnd:
                case il::Op::ConcatN:
                case il::Op::ToStr:
                    return true;
                case il::Op::Box:
                    return inst.boxType == il::Type::Bool || inst.boxType == il::Type::Str;
                default:
                    return false;
            }
        }
    }
    return false;
}

bool isKnownNumberVal(const il::Function& fn, ValueId v) {
    for (const il::Block& blk : fn.blocks) {
        for (const il::Instruction& inst : blk.instructions) {
            if (inst.result != v) continue;
            switch (inst.op) {
                case il::Op::ConstF64:
                case il::Op::ConstI32:
                    return true;
                case il::Op::Box:
                case il::Op::SlotLoad:
                    return inst.boxType == il::Type::F64 || inst.boxType == il::Type::I32;
                default:
                    return false;
            }
        }
    }
    return false;
}

}  // namespace

void rewritePropSlot(RewriteContext& ctx, const SitePlan& plan) {
    const bool write = plan.kind == SiteKind::PropSlotWrite;
    assert((write || plan.kind == SiteKind::PropSlotRead) && (!plan.shapes.empty() || plan.absent) &&
           plan.shapes.size() <= kMaxChainShapes && (!plan.absent || !write));
    GuardBuilder b(ctx, plan.block, plan.index);
    const il::Instruction site = b.site();
    assert(write ? site.op == il::Op::PropSet && !il::isDefineWrite(site) && site.result == il::kNoValue
                 : site.op == il::Op::PropGet && site.type == il::Type::Dynamic && site.result != il::kNoValue);
    const ValueId object = site.operands[0];

    // Optimistic leaving fast path in S+: when all sampled ways hit one slot
    // (or up to 2 slots for a read) with zero uncached receivers, guard directly
    // to an optimistic exit with no rejoining genericArm so redundancy/LICM keep
    // shape/heap facts intact across consecutive property accesses.
    if (ctx.optimistic && plan.cleanSlotOnly && !plan.absent &&
        (write ? plan.shapes.size() == 1 : (plan.shapes.size() >= 1 && plan.shapes.size() <= 2))) {
        const BlockId exit = b.exitBeforeOptimistic();
        b.guardTo(b.emit(il::Op::IsObject, il::Type::Bool, {object}), true, exit);
        const ValueId shape = b.emit(il::Op::LoadShape, il::Type::Ptr, {object});
        auto hasOwnOpt = [&](int32_t slot, int32_t mode) {
            il::Instruction test;
            test.op = il::Op::ShapeHasOwn;
            test.type = il::Type::Bool;
            test.operands = {shape};
            test.immI32 = (slot << il::kHasOwnSlotShift) | mode;
            test.keyIndex = site.keyIndex;
            return b.emitInst(std::move(test));
        };
        if (!write && plan.shapes.size() == 1) {
            const int32_t slot = plan.shapes[0].slot;
            const bool number = plan.shapes[0].number;
            b.guardTo(hasOwnOpt(slot, number ? il::kHasOwnNumber : 0), true, exit);
            il::Instruction access;
            access.op = il::Op::SlotLoad;
            access.type = il::Type::Dynamic;
            access.operands = {object};
            access.immI32 = slot;
            if (number) {
                access.boxType = il::Type::F64;
                ++ctx.stats.numberSlotReads;
            }
            b.emitResult(std::move(access));
        } else if (!write) {
            const BlockId join = b.newBlock();
            b.resultParam(join);
            const BlockId hit0 = b.newBlock();
            const BlockId try1 = b.newBlock();
            const BlockId hit1 = b.newBlock();
            b.branch(hasOwnOpt(plan.shapes[0].slot, plan.shapes[0].number ? il::kHasOwnNumber : 0), hit0, {}, try1, {});
            b.moveTo(hit0);
            il::Instruction load0;
            load0.op = il::Op::SlotLoad;
            load0.type = il::Type::Dynamic;
            load0.operands = {object};
            load0.immI32 = plan.shapes[0].slot;
            if (plan.shapes[0].number) {
                load0.boxType = il::Type::F64;
                ++ctx.stats.numberSlotReads;
            }
            const ValueId r0 = b.emitInst(std::move(load0));
            b.jump(join, {r0});
            b.moveTo(try1);
            b.branch(hasOwnOpt(plan.shapes[1].slot, plan.shapes[1].number ? il::kHasOwnNumber : 0), hit1, {}, exit, {});
            b.moveTo(hit1);
            il::Instruction load1;
            load1.op = il::Op::SlotLoad;
            load1.type = il::Type::Dynamic;
            load1.operands = {object};
            load1.immI32 = plan.shapes[1].slot;
            if (plan.shapes[1].number) {
                load1.boxType = il::Type::F64;
                ++ctx.stats.numberSlotReads;
            }
            const ValueId r1 = b.emitInst(std::move(load1));
            b.jump(join, {r1});
            b.moveTo(join);
        } else {
            const int32_t slot = plan.shapes[0].slot;
            if (isKnownNonNumberVal(ctx.speculated, site.operands[1])) {
                b.guardTo(hasOwnOpt(slot, il::kHasOwnWrite), true, exit);
            } else if (isKnownNumberVal(ctx.speculated, site.operands[1])) {
                b.guardTo(hasOwnOpt(slot, il::kHasOwnWrite | il::kHasOwnNumber), true, exit);
            } else {
                b.guardTo(hasOwnOpt(slot, il::kHasOwnWrite | il::kHasOwnNumber), true, exit);
                const BlockId hit = b.newBlock();
                const BlockId boxed = b.newBlock();
                b.branch(b.emit(il::Op::IsNumber, il::Type::Bool, {site.operands[1]}), hit, {}, boxed, {});
                b.moveTo(boxed);
                b.guardTo(hasOwnOpt(slot, il::kHasOwnWrite), true, exit);
                b.jump(hit, {});
                b.moveTo(hit);
            }
            il::Instruction access;
            access.op = il::Op::SlotStore;
            access.type = il::Type::Void;
            access.operands = {object, site.operands[1]};
            access.immI32 = slot;
            b.emitInst(std::move(access));
        }
        b.finish();
        if (write) {
            ++ctx.stats.propWrites;
        } else {
            ++ctx.stats.propReads;
        }
        ++ctx.stats.propSlotKeyed;
        return;
    }

    const BlockId join = b.newBlock();
    const BlockId other = b.genericArm(join, {}, /*mayLeave=*/false);
    if (!write) b.resultParam(join);

    const BlockId tests = b.newBlock();
    b.branch(b.emit(il::Op::IsObject, il::Type::Bool, {object}), tests, {}, other, {});
    b.moveTo(tests);
    const ValueId shape = b.emit(il::Op::LoadShape, il::Type::Ptr, {object});
    auto hasOwn = [&](int32_t slot, int32_t mode) {
        il::Instruction test;
        test.op = il::Op::ShapeHasOwn;
        test.type = il::Type::Bool;
        test.operands = {shape};
        test.immI32 = (slot << il::kHasOwnSlotShift) | mode;
        test.keyIndex = site.keyIndex;
        return b.emitInst(std::move(test));
    };
    // The absent test, in front of the slot tests or behind them; `next` is
    // where its miss goes.
    auto lacks = [&](BlockId next) {
        il::Instruction test;
        test.op = il::Op::ShapeLacks;
        test.type = il::Type::Bool;
        test.operands = {object, shape};
        test.keyIndex = site.keyIndex;
        const ValueId absent = b.emitInst(std::move(test));
        const BlockId undef = b.newBlock();
        b.branch(absent, undef, {}, next, {});
        b.moveTo(undef);
        b.jump(join, {b.emit(il::Op::ConstUndefined, il::Type::Dynamic, {})});
        ++ctx.stats.propAbsentTests;
    };
    if (plan.absent && (plan.absentFirst || plan.shapes.empty())) {
        const BlockId next = plan.shapes.empty() ? other : b.newBlock();
        lacks(next);
        if (!plan.shapes.empty()) b.moveTo(next);
    }
    const bool lacksLast = plan.absent && !plan.absentFirst && !plan.shapes.empty();
    for (size_t i = 0; i < plan.shapes.size(); ++i) {
        const int32_t slot = plan.shapes[i].slot;
        const bool number = !write && plan.shapes[i].number;
        const int32_t mode = write ? il::kHasOwnWrite | il::kHasOwnNumber : number ? il::kHasOwnNumber : 0;
        const bool last = i + 1 == plan.shapes.size();
        const BlockId hit = b.newBlock();
        const BlockId next = last && !lacksLast ? other : b.newBlock();
        if (!write) {
            b.branch(hasOwn(slot, mode), hit, {}, next, {});
        } else if (isKnownNonNumberVal(ctx.speculated, site.operands[1])) {
            b.branch(hasOwn(slot, il::kHasOwnWrite), hit, {}, next, {});
        } else {
            const BlockId numeric = b.newBlock();
            const BlockId boxed = b.newBlock();
            b.branch(hasOwn(slot, mode), numeric, {}, next, {});
            b.moveTo(numeric);
            b.branch(b.emit(il::Op::IsNumber, il::Type::Bool, {site.operands[1]}), hit, {}, boxed, {});
            b.moveTo(boxed);
            b.branch(hasOwn(slot, il::kHasOwnWrite), hit, {}, next, {});
        }
        b.moveTo(hit);
        il::Instruction access;
        access.op = write ? il::Op::SlotStore : il::Op::SlotLoad;
        access.type = write ? il::Type::Void : il::Type::Dynamic;
        access.operands = write ? std::vector<ValueId>{object, site.operands[1]} : std::vector<ValueId>{object};
        access.immI32 = slot;
        if (number) {
            access.boxType = il::Type::F64;
            ++ctx.stats.numberSlotReads;
        }
        const ValueId value = b.emitInst(std::move(access));
        b.jump(join, write ? std::vector<ValueId>{} : std::vector<ValueId>{value});
        if (!last || lacksLast) b.moveTo(next);
    }
    if (lacksLast) lacks(other);
    b.moveTo(join);
    b.finish();
    if (write) {
        ++ctx.stats.propWrites;
    } else {
        ++ctx.stats.propReads;
    }
    ++ctx.stats.propSlotKeyed;
}

}  // namespace bronze::opt::speculate
