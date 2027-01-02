// Modular narrowing of exact integer `f64` Add/Sub trees consumed by `to.int32`:
//
// In hash/crypto/emulator kernels (SHA-256, SHA-512, inflate, RV32), expressions
// like `(a + b + c + d + k + w) | 0` have intermediate sums that may exceed
// `i32` range (~32-35 bits), so arithmetic speculation keeps `+` in `f64` even
// when every input is an integer and the sole consumer is `to.int32`.
// Whenever every leaf is an exact integer and the sum of worst-case leaf
// magnitudes is <= 2^52 (strictly within IEEE-754 exact integer precision,
// 2^53), the entire `Add`/`Sub` tree produces exact mathematical integers in
// `f64`, so computing the same tree in modular 32-bit `i32` arithmetic gives the
// exact same low 32 bits with zero `cvtsi2sd`/`addsd`/`cvttsd2si` traffic.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "abi/bronze_abi.h"
#include "il/effects.h"
#include "opt/core/cfg.h"
#include "opt/core/uses.h"
#include "opt/repr/phases.h"
#include "opt/repr/rewrite.h"

namespace bronze::opt::repr {

namespace {

using il::Op;
using il::Type;

constexpr uint64_t kMaxSafeBound = uint64_t{1} << 52;
constexpr uint32_t kMaxTreeOps = 24;

bool isIntegerTypedLoad(const il::Instruction& d) {
    return d.op == Op::TypedLoad && d.type == Type::F64 &&
           d.immI32 >= BRONZE_ABI_TA_KIND_INT8 && d.immI32 <= BRONZE_ABI_TA_KIND_UINT32;
}

bool canReissueUint32LoadInBlock(const il::Function& fn, const DefUse& defs, BlockId block, uint32_t beforeIdx,
                                 ValueId v, const il::Instruction& d) {
    if (d.immI32 != BRONZE_ABI_TA_KIND_UINT32 || d.operands.size() != 2) return false;
    const DefSite& site = defs.def(v);
    if (site.kind != DefSite::Kind::Instruction || site.block != block || site.index >= beforeIdx) {
        return false;
    }
    const il::LocSet viewLocs = il::Loc::Views | il::Loc::TypedElements;
    const auto& insts = fn.blocks[block].instructions;
    for (uint32_t k = site.index + 1; k < beforeIdx; ++k) {
        const il::Effects fx = il::effectsOf(insts[k]);
        if (fx.callsUnknown || fx.barrier || fx.writes.intersects(viewLocs)) return false;
    }
    return true;
}

uint64_t treeBound(const il::Function& fn, const DefUse& defs, BlockId block, uint32_t beforeIdx,
                   ValueId v, uint32_t depth, uint32_t& opsLeft) {
    if (depth > kMaxTreeOps || opsLeft == 0) return 0;
    const il::Instruction* d = defs.defInst(fn, v);
    if (d == nullptr) return 0;
    if (d->op == Op::I32ToF64 && d->operands.size() == 1 && defs.type(d->operands[0]) == Type::I32) {
        return uint64_t{1} << 31;
    }
    if (d->op == Op::ConstF64 && d->type == Type::F64 &&
        std::isfinite(d->immF64) && d->immF64 == std::trunc(d->immF64) &&
        std::fabs(d->immF64) <= 4294967296.0) {
        return std::max<uint64_t>(1, static_cast<uint64_t>(std::fabs(d->immF64)));
    }
    if (d->op == Op::UShr && d->type == Type::F64 && d->operands.size() == 2 &&
        defs.type(d->operands[0]) == Type::I32 && defs.type(d->operands[1]) == Type::I32) {
        return uint64_t{1} << 32;
    }
    if (isIntegerTypedLoad(*d)) {
        return uint64_t{1} << 32;
    }
    if (d->op == Op::Neg && d->type == Type::F64 && d->operands.size() == 1) {
        const DefSite& site = defs.def(v);
        if (site.kind != DefSite::Kind::Instruction || site.block != block || site.index >= beforeIdx) {
            return 0;
        }
        --opsLeft;
        return treeBound(fn, defs, block, beforeIdx, d->operands[0], depth + 1, opsLeft);
    }
    if ((d->op == Op::Add || d->op == Op::Sub || d->op == Op::Mul) && d->type == Type::F64 &&
        d->operands.size() == 2) {
        const DefSite& site = defs.def(v);
        if (site.kind != DefSite::Kind::Instruction || site.block != block || site.index >= beforeIdx) {
            return 0;
        }
        --opsLeft;
        const uint64_t b0 = treeBound(fn, defs, block, beforeIdx, d->operands[0], depth + 1, opsLeft);
        if (b0 == 0) return 0;
        const uint64_t b1 = treeBound(fn, defs, block, beforeIdx, d->operands[1], depth + 1, opsLeft);
        if (b1 == 0) return 0;
        if (d->op == Op::Mul) {
            if (b0 > kMaxSafeBound / b1) return 0;
            return b0 * b1;
        }
        if (b0 > kMaxSafeBound - b1) return 0;
        return b0 + b1;
    }
    return 0;
}

ValueId emitModularI32(il::Function& fn, const DefUse& defs, BlockId block, uint32_t beforeIdx,
                       ValueId v, EditPlan& edits, std::unordered_map<ValueId, ValueId>& memo) {
    if (auto it = memo.find(v); it != memo.end()) return it->second;
    const il::Instruction* d = defs.defInst(fn, v);
    ValueId out = kNoValue;
    if (d->op == Op::I32ToF64) {
        out = d->operands[0];
    } else if (d->op == Op::ConstF64) {
        il::Instruction c = makeConstI32(fn, static_cast<int32_t>(static_cast<int64_t>(d->immF64)),
                                         d->span, d->inlineScope);
        out = c.result;
        edits.insertBefore(block, beforeIdx, std::move(c));
    } else if (d->op == Op::UShr) {
        out = newValue(fn);
        il::Instruction inst;
        inst.op = Op::UShr;
        inst.type = Type::I32;
        inst.result = out;
        inst.operands = d->operands;
        inst.span = d->span;
        inst.inlineScope = d->inlineScope;
        edits.insertBefore(block, beforeIdx, std::move(inst));
    } else if (isIntegerTypedLoad(*d)) {
        out = newValue(fn);
        il::Instruction inst;
        if (canReissueUint32LoadInBlock(fn, defs, block, beforeIdx, v, *d)) {
            inst.op = Op::TypedLoad;
            inst.type = Type::I32;
            inst.immI32 = BRONZE_ABI_TA_KIND_INT32;
            inst.result = out;
            inst.operands = d->operands;
        } else {
            inst.op = Op::ToInt32;
            inst.type = Type::I32;
            inst.boxType = Type::F64;
            inst.result = out;
            inst.operands = {v};
        }
        inst.span = d->span;
        inst.inlineScope = d->inlineScope;
        edits.insertBefore(block, beforeIdx, std::move(inst));
    } else if (d->op == Op::Neg) {
        const ValueId operand = emitModularI32(fn, defs, block, beforeIdx, d->operands[0], edits, memo);
        out = newValue(fn);
        il::Instruction inst;
        inst.op = Op::Neg;
        inst.type = Type::I32;
        inst.result = out;
        inst.operands = {operand};
        inst.span = d->span;
        inst.inlineScope = d->inlineScope;
        edits.insertBefore(block, beforeIdx, std::move(inst));
    } else {
        const ValueId lhs = emitModularI32(fn, defs, block, beforeIdx, d->operands[0], edits, memo);
        const ValueId rhs = emitModularI32(fn, defs, block, beforeIdx, d->operands[1], edits, memo);
        out = newValue(fn);
        il::Instruction inst;
        inst.op = d->op;
        inst.type = Type::I32;
        inst.result = out;
        inst.operands = {lhs, rhs};
        inst.span = d->span;
        inst.inlineScope = d->inlineScope;
        edits.insertBefore(block, beforeIdx, std::move(inst));
    }
    memo.emplace(v, out);
    return out;
}

}  // namespace

bool narrowModularInt32Trees(PhaseContext& ctx) {
    il::Function& fn = ctx.fn;
    if (fn.blocks.empty()) return false;
    const DefUse defs(fn);
    const Cfg cfg(fn);
    std::vector<ValueId> repl(fn.valueCount, kNoValue);
    EditPlan edits;
    bool changed = false;

    for (BlockId b : cfg.rpo()) {
        const auto& insts = fn.blocks[b].instructions;
        for (uint32_t i = 0; i < insts.size(); ++i) {
            const il::Instruction& inst = insts[i];
            if (inst.op != Op::ToInt32 || inst.type != Type::I32 || inst.boxType != Type::F64 ||
                inst.result == kNoValue || inst.operands.size() != 1) {
                continue;
            }
            const il::Instruction* root = defs.defInst(fn, inst.operands[0]);
            if (root == nullptr ||
                (root->op != Op::Add && root->op != Op::Sub && root->op != Op::Neg) ||
                root->type != Type::F64) {
                continue;
            }
            uint32_t opsLeft = kMaxTreeOps;
            if (treeBound(fn, defs, b, i, inst.operands[0], 0, opsLeft) == 0) continue;

            std::unordered_map<ValueId, ValueId> memo;
            const ValueId i32Res = emitModularI32(fn, defs, b, i, inst.operands[0], edits, memo);
            repl[inst.result] = i32Res;
            edits.remove(b, i);
            ++ctx.stats.conversionsFolded;
            changed = true;
        }
    }
    if (!changed) return false;
    // The inserted instructions first: a tree's leaf can be a conversion
    // another tree folds (`ushr %c, 0` of a folded `%c = to.int32 ...`), and
    // its re-emitted copy must take the replacement too, or it keeps a use of
    // the conversion the edits remove.
    edits.apply(fn);
    replaceAllUses(fn, repl);
    return true;
}

}  // namespace bronze::opt::repr
