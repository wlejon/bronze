// ATOMICS INTRINSICS: `r = method.call %Atomics, <op>, %ta, %idx[, %v[, %rep]]`
// on the pinned `Atomics` namespace (il::Module::atomicsPinned) for Int32Array
// and Uint32Array views.
//
// Guards all non-view arguments as int32, checks that `%ta` is Int32Array (or
// Uint32Array, with 1-kind or 2-kind dispatch), checks `in.bounds %idx,
// typed.length(%ta)` (which also rejects negative indices, OOB indices, and
// detached ArrayBuffers whose view length is zeroed to 0), and lowers to a
// single `typed.atomic` instruction backed by native seq_cst CPU atomics.
// Any guard failure leaves in front of the site before any side effect, so the
// generic runtime handles other TypedArray kinds, coercions, detached buffers,
// and RangeError/TypeError throws identically to ECMA-262 25.4.

#include "abi/bronze_abi.h"
#include "opt/speculate/sites.h"

namespace bronze::opt::speculate {

namespace {

ValueId guardI32Arg(GuardBuilder& b, ValueId v) {
    if (b.typeOf(v) == il::Type::I32) return v;
    b.guard(b.emit(il::Op::IsI32, il::Type::Bool, {v}));
    return b.emit(il::Op::UnboxI32, il::Type::I32, {v});
}

ValueId emitBoxedValue(GuardBuilder& b, il::Type type, ValueId raw, bool asSiteResult) {
    il::Instruction boxed;
    boxed.op = il::Op::Box;
    boxed.type = il::Type::Dynamic;
    boxed.boxType = type;
    boxed.operands = {raw};
    if (asSiteResult) {
        b.emitResult(std::move(boxed));
        return il::kNoValue;
    }
    return b.emitInst(std::move(boxed));
}

ValueId emitAtomicForKind(GuardBuilder& b, il::AtomicOp op, int32_t kind, ValueId view, ValueId idx,
                          const std::vector<ValueId>& valArgs, bool hasResult, bool asSiteResult) {
    const ValueId len = b.emit(il::Op::TypedLength, il::Type::I32, {view});
    b.guard(b.emit(il::Op::InBounds, il::Type::Bool, {idx, len}));

    std::vector<ValueId> ops;
    ops.reserve(2 + valArgs.size());
    ops.push_back(view);
    ops.push_back(idx);
    for (ValueId v : valArgs) ops.push_back(v);

    const int32_t imm = il::encodeTypedAtomic(op, kind);
    if (op == il::AtomicOp::Store) {
        b.emit(il::Op::TypedAtomic, il::Type::Void, std::move(ops), imm);
        if (!hasResult) return il::kNoValue;
        // 25.4.3.11 Atomics.store returns ToIntegerOrInfinity(value); for any
        // int32 value this is the int32 itself (even for Uint32Array).
        return emitBoxedValue(b, il::Type::I32, valArgs[0], asSiteResult);
    }

    const il::Type resType = (kind == BRONZE_ABI_TA_KIND_UINT32) ? il::Type::F64 : il::Type::I32;
    const ValueId old = b.emit(il::Op::TypedAtomic, resType, std::move(ops), imm);
    if (!hasResult) return il::kNoValue;
    return emitBoxedValue(b, resType, old, asSiteResult);
}

}  // namespace

std::optional<il::AtomicOp> pinnedAtomicsOpNamed(std::string_view key, size_t argc) {
    using il::AtomicOp;
    if (key == "load" && argc == 2) return AtomicOp::Load;
    if (key == "store" && argc == 3) return AtomicOp::Store;
    if (key == "add" && argc == 3) return AtomicOp::Add;
    if (key == "sub" && argc == 3) return AtomicOp::Sub;
    if (key == "and" && argc == 3) return AtomicOp::And;
    if (key == "or" && argc == 3) return AtomicOp::Or;
    if (key == "xor" && argc == 3) return AtomicOp::Xor;
    if (key == "exchange" && argc == 3) return AtomicOp::Exchange;
    if (key == "compareExchange" && argc == 4) return AtomicOp::CompareExchange;
    if (key == "pause" && argc == 0) return AtomicOp::Pause;
    return std::nullopt;
}

void rewriteAtomicsCall(RewriteContext& ctx, const SitePlan& plan) {
    assert(plan.kind == SiteKind::AtomicsCall);
    GuardBuilder b(ctx, plan.block, plan.index);
    const il::Instruction& site = b.site();
    assert(site.op == il::Op::MethodCall);

    const auto op = static_cast<il::AtomicOp>(plan.intrinsic);
    const bool hasResult = site.result != il::kNoValue;
    if (op == il::AtomicOp::Pause) {
        b.emit(il::Op::TypedAtomic, il::Type::Void, {}, il::encodeTypedAtomic(op, 0));
        if (hasResult) {
            il::Instruction undef;
            undef.op = il::Op::ConstUndefined;
            undef.type = il::Type::Dynamic;
            b.emitResult(std::move(undef));
        }
        b.finish();
        ++ctx.stats.mathCalls;
        return;
    }
    assert(site.operands.size() >= 3);
    const ValueId view = site.operands[1];
    const ValueId idx = guardI32Arg(b, site.operands[2]);
    std::vector<ValueId> valArgs;
    for (size_t i = 3; i < site.operands.size(); ++i) {
        valArgs.push_back(guardI32Arg(b, site.operands[i]));
    }

    if (plan.otherViewKind == kDenseArray) {
        b.guard(b.emit(il::Op::IsTypedArray, il::Type::Bool, {view}, plan.viewKind));
        emitAtomicForKind(b, op, plan.viewKind, view, idx, valArgs, hasResult, /*asSiteResult=*/true);
        b.finish();
        ++ctx.stats.mathCalls;
        return;
    }

    // Two-kind dispatch: Int32Array vs Uint32Array.
    const BlockId bFirst = b.newBlock();
    const BlockId bSecond = b.newBlock();
    const BlockId join = b.newBlock();
    if (hasResult) b.resultParam(join);

    b.branch(b.emit(il::Op::IsTypedArray, il::Type::Bool, {view}, plan.viewKind), bFirst, {}, bSecond, {});

    b.moveTo(bFirst);
    const ValueId r1 = emitAtomicForKind(b, op, plan.viewKind, view, idx, valArgs, hasResult, /*asSiteResult=*/false);
    b.jump(join, hasResult ? std::vector<ValueId>{r1} : std::vector<ValueId>{});

    b.moveTo(bSecond);
    b.guard(b.emit(il::Op::IsTypedArray, il::Type::Bool, {view}, plan.otherViewKind));
    const ValueId r2 =
        emitAtomicForKind(b, op, plan.otherViewKind, view, idx, valArgs, hasResult, /*asSiteResult=*/false);
    b.jump(join, hasResult ? std::vector<ValueId>{r2} : std::vector<ValueId>{});

    b.moveTo(join);
    b.finish();
    ++ctx.stats.mathCalls;
}

}  // namespace bronze::opt::speculate
