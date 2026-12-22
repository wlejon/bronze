// INT SOURCES: which int-form arithmetic plans keep their int form.
//
// A boxed Number is the double's bits (runtime/value.h). The int form of
// `+ - * ++ --`, of a compare and of ToBoolean begins with `is.i32` and
// `unbox.i32.unchecked` on each Dynamic operand: a convert, a convert back and
// three compares when the value really is a double box, and nothing once
// representation selection (opt/repr) has paired the unbox with the
// `box.i32` that made the value. And its result is boxed again as a double,
// a conversion of its own wherever it is stored. So the form pays only where
// its operands come from int-producing operations of the same function: a
// loop counter, a sum of counters, a length. On a value read from the heap
// (a property, an element, a closure's variable, a call's result, a
// parameter) the double form costs one compare and a move per operand, and
// the evidence that the value happened to be an int32 on the harvested run
// buys nothing but conversions.
//
// So a Dynamic value is an INT SOURCE when it is
//   - typed I32, or the box of an I32, or the box of an int32 constant;
//   - the result of a site planned in the Int or Bits form (not `>>>`, a
//     uint32), or a planned `array.length`, or a planned ToNumeric of one;
//   - a block parameter at least one of whose incoming values is one (a loop
//     counter entered from a parameter is unboxed once per loop entry and is
//     an i32 on every iteration after).
// An Int-form plan of `+`, `-`, `*`, `++`/`--`, a compare or ToBoolean whose
// Dynamic operands are not all int sources becomes Double. `%` keeps its int
// form: its double form is a library remainder, dearer than the test.
// The sources are a greatest fixpoint: everything planned Int starts as a
// source and is demoted until nothing changes, so a counter whose only int
// input is its own increment stays int.
//
// An INDEX keeps its int form whatever its operands are: a sum or product
// whose result is the index of a planned element access (`v[i + 3]`). The
// access converts its index to an int32 anyway, so the int form moves that
// test onto the operands, where a value used in several indices (a
// parameter `i` in `v[i]`, `v[i + 1]`, ...) is unboxed once.

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

#include "abi/bronze_abi.h"
#include "il/effects.h"
#include "opt/core/cfg.h"
#include "opt/core/loops.h"
#include "opt/speculate/evidence.h"
#include "opt/speculate/sites.h"

namespace bronze::opt::speculate {

namespace {

bool demotable(il::Op op) {
    switch (op) {
        case il::Op::Add: case il::Op::Sub: case il::Op::Mul: case il::Op::NumericStep:
        case il::Op::RelLt: case il::Op::RelGt: case il::Op::RelLe: case il::Op::RelGe:
        case il::Op::StrictEq: case il::Op::LooseEq:
        case il::Op::Unbox:
            return true;
        default:
            return false;
    }
}

bool isRelCompare(il::Op op) {
    return op == il::Op::RelLt || op == il::Op::RelGt || op == il::Op::RelLe || op == il::Op::RelGe;
}

bool isIntTypedReadKind(int32_t kind) {
    return kind != kDenseArray &&
           kind != BRONZE_ABI_TA_KIND_FLOAT32 &&
           kind != BRONZE_ABI_TA_KIND_FLOAT64 &&
           kind != BRONZE_ABI_TA_KIND_UINT32;
}

bool isModularTypedStoreKind(int32_t kind) {
    return kind != kDenseArray &&
           kind != BRONZE_ABI_TA_KIND_FLOAT32 &&
           kind != BRONZE_ABI_TA_KIND_FLOAT64 &&
           kind != BRONZE_ABI_TA_KIND_UINT8CLAMPED;
}

bool isSideEffectFreeInst(const il::Instruction& inst) {
    const il::Effects fx = il::effectsOf(inst);
    return !fx.callsUnknown && fx.writes.empty() && !fx.throws && !fx.barrier;
}

std::vector<uint32_t> computeUseCounts(const il::Function& fn, size_t maxValueId) {
    std::vector<uint32_t> counts(maxValueId, 0);
    auto bump = [&](ValueId v) {
        if (v < counts.size()) ++counts[v];
    };
    for (const il::Block& block : fn.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            for (ValueId op : inst.operands) bump(op);
            for (ValueId arg : inst.target.args) bump(arg);
            for (ValueId arg : inst.elseTarget.args) bump(arg);
        }
    }
    return counts;
}

bool int32Constant(double d) {
    return d >= -2147483648.0 && d <= 2147483647.0 && static_cast<double>(static_cast<int32_t>(d)) == d &&
           !(d == 0 && std::signbit(d));
}

}  // namespace

void demoteUnsourcedInts(const il::Function& fn, FunctionPlan& plan) {
    const Cfg cfg(fn);
    const DomTree dom(cfg);
    const LoopForest loops(cfg, dom);

    struct Def {
        BlockId block = il::kNoBlock;
        uint32_t index = 0;  // instruction; UINT32_MAX for a block parameter
        uint32_t param = 0;
    };
    std::unordered_map<ValueId, Def> defs;
    std::unordered_map<uint64_t, size_t> planAt;  // (block, index) -> plan.sites index
    auto at = [](BlockId b, uint32_t i) { return (uint64_t{b} << 32) | i; };
    for (size_t s = 0; s < plan.sites.size(); ++s) planAt[at(plan.sites[s].block, plan.sites[s].index)] = s;

    // Incoming values of each block parameter.
    std::unordered_map<ValueId, std::vector<ValueId>> incoming;
    std::unordered_map<ValueId, il::Type> types;
    for (BlockId b = 0; b < fn.blocks.size(); ++b) {
        const il::Block& block = fn.blocks[b];
        for (uint32_t p = 0; p < block.params.size(); ++p) {
            defs[block.params[p].id] = Def{b, UINT32_MAX, p};
            types[block.params[p].id] = block.params[p].type;
        }
        for (uint32_t i = 0; i < block.instructions.size(); ++i) {
            const il::Instruction& inst = block.instructions[i];
            if (inst.result != il::kNoValue) {
                defs[inst.result] = Def{b, i, 0};
                types[inst.result] = inst.type;
            }
            for (const il::BlockTarget* t : {&inst.target, &inst.elseTarget}) {
                if (t->block == il::kNoBlock || t->block >= fn.blocks.size()) continue;
                const auto& params = fn.blocks[t->block].params;
                for (size_t a = 0; a < t->args.size() && a < params.size(); ++a) {
                    incoming[params[a].id].push_back(t->args[a]);
                }
            }
        }
    }

    for (ValueId v = 0; v < fn.params.size(); ++v) types[v] = fn.params[v].type;

    // The indices of the planned element accesses, closed backward through
    // block-parameter incoming edges and int-planned index arithmetic
    // subexpressions (e.g. `a[i + j - 1]`, `a[i * stride + j]`) so
    // loop-carried index offsets and nested index intermediates stay int32
    // instead of being demoted to doubles.
    std::unordered_set<ValueId> indices;
    std::unordered_set<ValueId> directElemIndices;
    std::vector<ValueId> indexWork;
    auto pushIndex = [&](ValueId id) {
        if (id != il::kNoValue && indices.insert(id).second) indexWork.push_back(id);
    };
    for (const SitePlan& p : plan.sites) {
        if (p.kind != SiteKind::ElemRead && p.kind != SiteKind::ElemWrite) continue;
        const il::Instruction& inst = fn.blocks[p.block].instructions[p.index];
        if ((inst.op == il::Op::ElemGet || inst.op == il::Op::ElemSet) && inst.operands.size() >= 2) {
            directElemIndices.insert(inst.operands[1]);
            pushIndex(inst.operands[1]);
        }
    }
    for (size_t wi = 0; wi < indexWork.size(); ++wi) {
        const ValueId v = indexWork[wi];
        const auto dIt = defs.find(v);
        if (dIt == defs.end()) continue;
        if (dIt->second.index == UINT32_MAX) {
            if (const auto inIt = incoming.find(v); inIt != incoming.end()) {
                for (ValueId in : inIt->second) pushIndex(in);
            }
            continue;
        }
        const auto pIt = planAt.find(at(dIt->second.block, dIt->second.index));
        if (pIt == planAt.end()) continue;
        const SitePlan& sp = plan.sites[pIt->second];
        if (sp.kind != SiteKind::Arith || (sp.form != ArithForm::Int && sp.form != ArithForm::Bits)) continue;
        const il::Instruction& dInst = fn.blocks[dIt->second.block].instructions[dIt->second.index];
        const bool walkOp =
            sp.form == ArithForm::Int
                ? (dInst.op == il::Op::Add || dInst.op == il::Op::Sub || dInst.op == il::Op::Mul ||
                   dInst.op == il::Op::NumericStep)
                : (dInst.op == il::Op::UShr || dInst.op == il::Op::Shr || dInst.op == il::Op::Shl ||
                   dInst.op == il::Op::BitAnd || dInst.op == il::Op::BitOr || dInst.op == il::Op::BitXor);
        if (!walkOp) continue;
        for (ValueId opd : dInst.operands) {
            const auto opDef = defs.find(opd);
            if (opDef == defs.end()) continue;
            if (opDef->second.index == UINT32_MAX) {
                pushIndex(opd);
            } else if (const auto opPlan = planAt.find(at(opDef->second.block, opDef->second.index));
                       opPlan != planAt.end() && plan.sites[opPlan->second].kind == SiteKind::Arith &&
                       (plan.sites[opPlan->second].form == ArithForm::Int ||
                        plan.sites[opPlan->second].form == ArithForm::Bits)) {
                pushIndex(opd);
            }
        }
    }

    std::vector<ValueId> values;
    values.reserve(defs.size());
    for (const auto& [v, d] : defs) values.push_back(v);
    std::sort(values.begin(), values.end());
    // The current answer per value, true until shown otherwise.
    std::unordered_map<ValueId, bool> source;
    auto isSource = [&](ValueId v) {
        if (types[v] == il::Type::I32) return true;
        auto it = source.find(v);
        return it != source.end() && it->second;
    };
    auto isNonZeroConstUShr = [&](const il::Instruction& inst) -> bool {
        if (inst.op != il::Op::UShr || inst.operands.size() != 2) return false;
        auto checkShift = [&](ValueId sv) -> bool {
            const auto sIt = defs.find(sv);
            if (sIt == defs.end() || sIt->second.index == UINT32_MAX) return false;
            const il::Instruction* k = &fn.blocks[sIt->second.block].instructions[sIt->second.index];
            if (k->op == il::Op::Box && !k->operands.empty()) {
                const auto inner = defs.find(k->operands[0]);
                if (inner == defs.end() || inner->second.index == UINT32_MAX) return false;
                k = &fn.blocks[inner->second.block].instructions[inner->second.index];
            }
            if (k->op == il::Op::ConstI32) return (k->immI32 & 31) != 0;
            if (k->op == il::Op::ConstF64 && int32Constant(k->immF64)) {
                return (static_cast<int32_t>(k->immF64) & 31) != 0;
            }
            return false;
        };
        return checkShift(inst.operands[1]);
    };
    auto siteIsInt = [&](size_t s) {
        const SitePlan& p = plan.sites[s];
        if (p.kind == SiteKind::ArrayLength || p.kind == SiteKind::TypedLength || p.kind == SiteKind::StringLength) {
            return true;
        }
        if (p.kind == SiteKind::ElemRead) {
            return isIntTypedReadKind(p.viewKind) &&
                   (p.otherViewKind == kDenseArray || isIntTypedReadKind(p.otherViewKind));
        }
        if (p.kind == SiteKind::MathCall) {
            const auto intr = static_cast<il::Intrinsic>(p.intrinsic);
            return intr == il::Intrinsic::MathImul || intr == il::Intrinsic::MathClz32 ||
                   ((intr == il::Intrinsic::MathMin || intr == il::Intrinsic::MathMax) &&
                    p.form == ArithForm::Int);
        }
        if (p.kind == SiteKind::AtomicsCall) {
            return static_cast<il::AtomicOp>(p.intrinsic) == il::AtomicOp::Store ||
                   (p.viewKind == BRONZE_ABI_TA_KIND_INT32 && p.otherViewKind == kDenseArray);
        }
        if (p.kind != SiteKind::Arith) return false;
        const il::Instruction& inst = fn.blocks[p.block].instructions[p.index];
        if (p.form == ArithForm::Bits) return inst.op != il::Op::UShr || isNonZeroConstUShr(inst);
        return p.form == ArithForm::Int;
    };
    auto evaluate = [&](ValueId v) -> bool {
        const il::Type type = types[v];
        if (type == il::Type::I32) return true;
        if (type != il::Type::Dynamic) return false;
        const Def& d = defs.at(v);
        if (d.index == UINT32_MAX) {
            for (ValueId in : incoming[v]) {
                if (isSource(in)) return true;
            }
            return false;
        }
        const il::Instruction& inst = fn.blocks[d.block].instructions[d.index];
        if (inst.op == il::Op::Box) {
            if (inst.boxType == il::Type::I32) return true;
            if (inst.boxType != il::Type::F64 || inst.operands.empty()) return false;
            auto c = defs.find(inst.operands[0]);
            if (c == defs.end() || c->second.index == UINT32_MAX) return false;
            const il::Instruction& k = fn.blocks[c->second.block].instructions[c->second.index];
            return k.op == il::Op::ConstF64 && int32Constant(k.immF64);
        }
        auto p = planAt.find(at(d.block, d.index));
        if (p == planAt.end()) return false;
        if (inst.op == il::Op::ToNumeric && plan.sites[p->second].kind == SiteKind::Arith) {
            return isSource(inst.operands[0]);
        }
        return siteIsInt(p->second);
    };

    auto isLoopInvariantBound = [&](ValueId v, uint32_t loopIdx) -> bool {
        const auto dIt = defs.find(v);
        if (dIt == defs.end()) return true;
        return !loops.loop(loopIdx).contains(dIt->second.block);
    };
    auto keepLoopBoundedIntCompare = [&](const SitePlan& p, const il::Instruction& inst) -> bool {
        if ((!isRelCompare(inst.op) && inst.op != il::Op::StrictEq) || inst.operands.size() != 2) return false;
        const uint32_t loopIdx = p.block < fn.blocks.size() ? loops.innermost(p.block) : kNoLoop;
        if (loopIdx == kNoLoop) return false;
        bool anyIntOperand = false;
        for (ValueId v : inst.operands) {
            if (types[v] == il::Type::I32 || (types[v] == il::Type::Dynamic && isSource(v))) {
                anyIntOperand = true;
            } else if (types[v] != il::Type::Dynamic || !isLoopInvariantBound(v, loopIdx)) {
                return false;
            }
        }
        return anyIntOperand;
    };

    std::unordered_map<ValueId, bool> strictInt;
    auto isStrictInt = [&](ValueId v) {
        if (types[v] == il::Type::I32) return true;
        auto it = strictInt.find(v);
        return it != strictInt.end() && it->second;
    };
    auto siteIsStrictInt = [&](size_t s) {
        const SitePlan& p = plan.sites[s];
        if (p.kind == SiteKind::ArrayLength || p.kind == SiteKind::TypedLength || p.kind == SiteKind::StringLength) {
            return true;
        }
        if (p.kind == SiteKind::ElemRead) {
            return isIntTypedReadKind(p.viewKind) &&
                   (p.otherViewKind == kDenseArray || isIntTypedReadKind(p.otherViewKind));
        }
        if (p.kind == SiteKind::MathCall) {
            const auto intr = static_cast<il::Intrinsic>(p.intrinsic);
            return intr == il::Intrinsic::MathImul || intr == il::Intrinsic::MathClz32 ||
                   ((intr == il::Intrinsic::MathMin || intr == il::Intrinsic::MathMax) &&
                    p.form == ArithForm::Int);
        }
        if (p.kind == SiteKind::AtomicsCall) {
            return static_cast<il::AtomicOp>(p.intrinsic) == il::AtomicOp::Store ||
                   (p.viewKind == BRONZE_ABI_TA_KIND_INT32 && p.otherViewKind == kDenseArray);
        }
        if (p.kind != SiteKind::Arith) return false;
        const il::Instruction& inst = fn.blocks[p.block].instructions[p.index];
        if (p.form == ArithForm::Bits) return inst.op != il::Op::UShr || isNonZeroConstUShr(inst);
        if (p.form != ArithForm::Int) return false;
        return inst.op == il::Op::Add || inst.op == il::Op::Sub || inst.op == il::Op::Mul ||
               inst.op == il::Op::Mod || inst.op == il::Op::NumericStep;
    };
    auto evaluateStrict = [&](ValueId v) -> bool {
        const il::Type type = types[v];
        if (type == il::Type::I32) return true;
        if (type != il::Type::Dynamic) return false;
        const Def& d = defs.at(v);
        if (d.index == UINT32_MAX) {
            const auto inIt = incoming.find(v);
            if (inIt == incoming.end() || inIt->second.empty()) return false;
            for (ValueId in : inIt->second) {
                if (!isStrictInt(in)) return false;
            }
            return true;
        }
        const il::Instruction& inst = fn.blocks[d.block].instructions[d.index];
        if (inst.op == il::Op::Box) {
            if (inst.boxType == il::Type::I32) return true;
            if (inst.boxType != il::Type::F64 || inst.operands.empty()) return false;
            auto c = defs.find(inst.operands[0]);
            if (c == defs.end() || c->second.index == UINT32_MAX) return false;
            const il::Instruction& k = fn.blocks[c->second.block].instructions[c->second.index];
            return k.op == il::Op::ConstF64 && int32Constant(k.immF64);
        }
        auto p = planAt.find(at(d.block, d.index));
        if (p == planAt.end()) return false;
        if (inst.op == il::Op::ToNumeric && plan.sites[p->second].kind == SiteKind::Arith) {
            return isStrictInt(inst.operands[0]);
        }
        return siteIsStrictInt(p->second);
    };

    std::unordered_map<ValueId, std::vector<size_t>> i32GuardSites;
    for (size_t s = 0; s < plan.sites.size(); ++s) {
        const SitePlan& p = plan.sites[s];
        const il::Instruction& inst = fn.blocks[p.block].instructions[p.index];
        if (p.kind == SiteKind::Arith && p.form == ArithForm::Int) {
            for (ValueId v : inst.operands) {
                if (types[v] == il::Type::Dynamic) i32GuardSites[v].push_back(s);
            }
        } else if ((p.kind == SiteKind::ElemRead || p.kind == SiteKind::ElemWrite) && p.constIndex == kNoConstIndex) {
            if ((inst.op == il::Op::ElemGet || inst.op == il::Op::ElemSet) && inst.operands.size() >= 2 &&
                types[inst.operands[1]] == il::Type::Dynamic) {
                i32GuardSites[inst.operands[1]].push_back(s);
            }
        }
    }
    auto domGuardedI32 = [&](ValueId v, BlockId useBlock, uint32_t useIdx) -> bool {
        const auto it = i32GuardSites.find(v);
        if (it == i32GuardSites.end()) return false;
        for (size_t s : it->second) {
            const SitePlan& g = plan.sites[s];
            if (g.kind == SiteKind::Arith && g.form != ArithForm::Int) continue;
            if (g.block == useBlock) {
                if (g.index < useIdx) return true;
            } else if (valueReaches(cfg, dom, g.block, useBlock)) {
                return true;
            }
        }
        return false;
    };

    ValueId maxValueId = 0;
    for (ValueId v : values) maxValueId = std::max(maxValueId, v + 1);
    for (ValueId v = 0; v < fn.params.size(); ++v) maxValueId = std::max(maxValueId, v + 1);
    const std::vector<uint32_t> useCount = computeUseCounts(fn, maxValueId);

    std::unordered_map<BlockId, std::vector<size_t>> sitesInBlock;
    for (size_t s = 0; s < plan.sites.size(); ++s) sitesInBlock[plan.sites[s].block].push_back(s);

    auto isPlannedSideEffectFree = [&](BlockId b, uint32_t idx, const il::Instruction& inst) -> bool {
        if (isSideEffectFreeInst(inst)) return true;
        const auto pIt = planAt.find(at(b, idx));
        if (pIt == planAt.end()) return false;
        switch (plan.sites[pIt->second].kind) {
            case SiteKind::Arith:
            case SiteKind::PropRead:
            case SiteKind::PropSlotRead:
            case SiteKind::ArrayLength:
            case SiteKind::TypedLength:
            case SiteKind::StringLength:
                return true;
            default:
                return false;
        }
    };

    auto sameTypedArrayRef = [&](BlockId pred, ValueId arrA, ValueId arrB) -> bool {
        if (arrA == arrB) return true;
        const auto defA = defs.find(arrA);
        const auto defB = defs.find(arrB);
        if (defA == defs.end() || defB == defs.end()) return false;
        if (defA->second.block != pred || defB->second.block != pred) return false;
        if (defA->second.index == UINT32_MAX || defB->second.index == UINT32_MAX) return false;
        const uint32_t idxA = defA->second.index;
        const uint32_t idxB = defB->second.index;
        const auto& predInsts = fn.blocks[pred].instructions;
        const il::Instruction& instA = predInsts[idxA];
        const il::Instruction& instB = predInsts[idxB];
        if (instA.op != il::Op::PropGet || instB.op != il::Op::PropGet) return false;
        if (instA.operands.size() != 1 || instB.operands.size() != 1) return false;
        if (instA.operands[0] != instB.operands[0] || instA.keyIndex != instB.keyIndex) return false;
        const auto planA = planAt.find(at(pred, idxA));
        const auto planB = planAt.find(at(pred, idxB));
        if (planA == planAt.end() || planB == planAt.end()) return false;
        const SiteKind kA = plan.sites[planA->second].kind;
        const SiteKind kB = plan.sites[planB->second].kind;
        if ((kA != SiteKind::PropRead && kA != SiteKind::PropSlotRead) ||
            (kB != SiteKind::PropRead && kB != SiteKind::PropSlotRead)) {
            return false;
        }
        const uint32_t lo = std::min(idxA, idxB);
        const uint32_t hi = std::max(idxA, idxB);
        for (uint32_t k = lo + 1; k < hi; ++k) {
            if (isPlannedSideEffectFree(pred, k, predInsts[k])) continue;
            const auto kPlan = planAt.find(at(pred, k));
            if (kPlan != planAt.end() && plan.sites[kPlan->second].kind == SiteKind::ElemRead) continue;
            return false;
        }
        return true;
    };

    auto isShortDiamondArm = [&](BlockId arm, BlockId& predOut, BlockId& joinOut, BlockId& otherOut,
                                 uint32_t& armArgIdxOut, ValueId armVal) -> bool {
        const auto& armPreds = cfg.preds(arm);
        if (armPreds.size() != 1) return false;
        const BlockId pred = armPreds[0];
        if (pred >= fn.blocks.size()) return false;
        const auto& predInsts = fn.blocks[pred].instructions;
        if (predInsts.empty()) return false;
        const il::Instruction& predTerm = predInsts.back();
        if (predTerm.op != il::Op::Branch) return false;
        const BlockId tBlk = predTerm.target.block;
        const BlockId fBlk = predTerm.elseTarget.block;
        if (tBlk == fBlk || (tBlk != arm && fBlk != arm)) return false;
        const BlockId other = (tBlk == arm) ? fBlk : tBlk;

        const auto& armInsts = fn.blocks[arm].instructions;
        if (armInsts.empty()) return false;
        const il::Instruction& armTerm = armInsts.back();
        if (armTerm.op != il::Op::Jump) return false;
        const BlockId join = armTerm.target.block;
        if (join == il::kNoBlock || join >= fn.blocks.size() || join == arm || join == pred) return false;
        if (armInsts.size() - 1 > 8) return false;
        for (size_t i = 0; i + 1 < armInsts.size(); ++i) {
            if (!isPlannedSideEffectFree(arm, static_cast<uint32_t>(i), armInsts[i])) return false;
        }

        if (other != join) {
            if (other >= fn.blocks.size() || cfg.preds(other).size() != 1) return false;
            const auto& otherInsts = fn.blocks[other].instructions;
            if (otherInsts.empty() || otherInsts.back().op != il::Op::Jump || otherInsts.back().target.block != join) {
                return false;
            }
            if (otherInsts.size() - 1 > 8) return false;
            for (size_t i = 0; i + 1 < otherInsts.size(); ++i) {
                if (!isPlannedSideEffectFree(other, static_cast<uint32_t>(i), otherInsts[i])) return false;
            }
        }

        uint32_t argIdx = UINT32_MAX;
        if (armVal != il::kNoValue) {
            for (size_t i = 0; i < armTerm.target.args.size(); ++i) {
                if (armTerm.target.args[i] == armVal) {
                    if (argIdx != UINT32_MAX) return false;
                    argIdx = static_cast<uint32_t>(i);
                }
            }
        }
        predOut = pred;
        joinOut = join;
        otherOut = other;
        armArgIdxOut = argIdx;
        return true;
    };

    auto predBranchIntCompareUses = [&](BlockId pred, ValueId v) -> bool {
        if (pred >= fn.blocks.size()) return false;
        const auto& predInsts = fn.blocks[pred].instructions;
        if (predInsts.empty() || predInsts.back().op != il::Op::Branch || predInsts.back().operands.empty()) {
            return false;
        }
        const ValueId cond = predInsts.back().operands[0];
        const auto cDef = defs.find(cond);
        if (cDef == defs.end() || cDef->second.block != pred || cDef->second.index == UINT32_MAX) return false;
        const il::Instruction& cInst = predInsts[cDef->second.index];
        if (!isRelCompare(cInst.op)) return false;
        const auto cPlanIt = planAt.find(at(pred, cDef->second.index));
        if (cPlanIt == planAt.end()) return false;
        const SitePlan& cp = plan.sites[cPlanIt->second];
        if (cp.kind != SiteKind::Arith || cp.form != ArithForm::Int) return false;
        for (ValueId op : cInst.operands) {
            if (op == v) return true;
        }
        return false;
    };

    auto canWrapDiamondToTypedStore = [&](const il::Instruction& inst, BlockId pred, BlockId join, BlockId other,
                                          uint32_t argIdx) -> bool {
        if ((inst.op != il::Op::Add && inst.op != il::Op::Sub) || inst.result == il::kNoValue) return false;
        if (argIdx == UINT32_MAX || inst.result >= useCount.size() || useCount[inst.result] != 1) return false;
        const auto& joinPreds = cfg.preds(join);
        if (joinPreds.size() != 2) return false;
        const BlockId otherJoinPred = (other == join) ? pred : other;
        if (!(joinPreds[0] == otherJoinPred || joinPreds[1] == otherJoinPred)) return false;
        if (argIdx >= fn.blocks[join].params.size()) return false;
        const ValueId joinParam = fn.blocks[join].params[argIdx].id;
        if (joinParam >= useCount.size() || useCount[joinParam] != 1) return false;
        for (ValueId in : incoming[joinParam]) {
            if (in == inst.result) continue;
            if (types[in] != il::Type::I32 && !(types[in] == il::Type::Dynamic && isSource(in))) return false;
        }
        const auto& joinInsts = fn.blocks[join].instructions;
        uint32_t wIdx = UINT32_MAX;
        for (uint32_t k = 0; k < joinInsts.size(); ++k) {
            const il::Instruction& jInst = joinInsts[k];
            if (jInst.op == il::Op::ElemSet && jInst.operands.size() >= 3 && jInst.operands[2] == joinParam) {
                wIdx = k;
                break;
            }
            if (!isPlannedSideEffectFree(join, k, jInst)) return false;
        }
        if (wIdx == UINT32_MAX) return false;
        const auto wIt = planAt.find(at(join, wIdx));
        if (wIt == planAt.end()) return false;
        const SitePlan& wPlan = plan.sites[wIt->second];
        if (wPlan.kind != SiteKind::ElemWrite || !isModularTypedStoreKind(wPlan.viewKind) ||
            wPlan.otherViewKind != kDenseArray || wPlan.constIndex != kNoConstIndex) {
            return false;
        }
        const ValueId arr = joinInsts[wIdx].operands[0];
        const ValueId idx = joinInsts[wIdx].operands[1];
        const auto& predInsts = fn.blocks[pred].instructions;
        for (size_t r = predInsts.size() - 1; r-- > 0;) {
            const il::Instruction& pInst = predInsts[r];
            const uint32_t rIdx = static_cast<uint32_t>(r);
            if (pInst.op == il::Op::ElemGet && pInst.operands.size() >= 2 &&
                sameTypedArrayRef(pred, pInst.operands[0], arr) && pInst.operands[1] == idx) {
                const auto rIt = planAt.find(at(pred, rIdx));
                if (rIt != planAt.end()) {
                    const SitePlan& rPlan = plan.sites[rIt->second];
                    if (rPlan.kind == SiteKind::ElemRead && rPlan.viewKind == wPlan.viewKind &&
                        rPlan.otherViewKind == kDenseArray && rPlan.constIndex == kNoConstIndex) {
                        return true;
                    }
                }
            }
            if (!isPlannedSideEffectFree(pred, rIdx, pInst)) return false;
        }
        return false;
    };

    auto keepDiamondModularIntOp = [&](const SitePlan& p, const il::Instruction& inst, BlockId& predOut,
                                       BlockId& joinOut, BlockId& otherOut, uint32_t& argIdxOut) -> bool {
        if (inst.op != il::Op::Add && inst.op != il::Op::Sub) return false;
        if (!isShortDiamondArm(p.block, predOut, joinOut, otherOut, argIdxOut, inst.result)) return false;
        if (!canWrapDiamondToTypedStore(inst, predOut, joinOut, otherOut, argIdxOut)) return false;
        const uint32_t loopIdx = p.block < fn.blocks.size() ? loops.innermost(p.block) : kNoLoop;
        for (ValueId v : inst.operands) {
            if (types[v] != il::Type::Dynamic || isSource(v)) continue;
            if (loopIdx == kNoLoop || !isLoopInvariantBound(v, loopIdx) || !predBranchIntCompareUses(predOut, v)) {
                return false;
            }
        }
        return true;
    };

    auto keepDiamondIndexOp = [&](const SitePlan& p, const il::Instruction& inst) -> bool {
        if ((inst.op != il::Op::Add && inst.op != il::Op::Sub) || inst.result == il::kNoValue ||
            inst.operands.size() != 2) {
            return false;
        }
        BlockId pred = il::kNoBlock, join = il::kNoBlock, other = il::kNoBlock;
        uint32_t argIdx = UINT32_MAX;
        if (!isShortDiamondArm(p.block, pred, join, other, argIdx, inst.result)) return false;
        if (cfg.preds(join).size() < 2 || argIdx >= fn.blocks[join].params.size()) return false;
        const ValueId joinParam = fn.blocks[join].params[argIdx].id;
        if (indices.count(joinParam) == 0) return false;
        for (ValueId in : incoming[joinParam]) {
            if (in == inst.result) continue;
            if (in == inst.operands[0] || in == inst.operands[1]) continue;
            if (types[in] != il::Type::I32 && !(types[in] == il::Type::Dynamic && isSource(in))) return false;
        }
        bool anySourceOp = false;
        for (ValueId v : inst.operands) {
            if (types[v] == il::Type::I32 || (types[v] == il::Type::Dynamic && isSource(v))) {
                anySourceOp = true;
            } else if (types[v] != il::Type::Dynamic || !predBranchIntCompareUses(pred, v)) {
                return false;
            }
        }
        return anySourceOp;
    };

    auto keepDiamondIndexCompare = [&](const SitePlan& cp, const il::Instruction& cInst) -> bool {
        if (!isRelCompare(cInst.op) || cInst.operands.size() != 2 || cInst.result == il::kNoValue ||
            cInst.result >= useCount.size() || useCount[cInst.result] != 1) {
            return false;
        }
        const BlockId pred = cp.block;
        const auto& predInsts = fn.blocks[pred].instructions;
        if (predInsts.empty()) return false;
        const il::Instruction& br = predInsts.back();
        if (br.op != il::Op::Branch || br.operands.empty() || br.operands[0] != cInst.result) return false;
        ValueId dynX = il::kNoValue;
        for (ValueId v : cInst.operands) {
            if (types[v] == il::Type::I32 || (types[v] == il::Type::Dynamic && isSource(v))) continue;
            if (types[v] != il::Type::Dynamic || dynX != il::kNoValue) return false;
            dynX = v;
        }
        if (dynX == il::kNoValue) return false;
        for (BlockId arm : {br.target.block, br.elseTarget.block}) {
            BlockId dPred = il::kNoBlock, join = il::kNoBlock, other = il::kNoBlock;
            uint32_t unusedIdx = UINT32_MAX;
            if (!isShortDiamondArm(arm, dPred, join, other, unusedIdx, il::kNoValue)) continue;
            if (dPred != pred || cfg.preds(join).size() != 2) continue;
            const il::Instruction& armTerm = fn.blocks[arm].instructions.back();
            const auto& jParams = fn.blocks[join].params;
            for (size_t a = 0; a < armTerm.target.args.size() && a < jParams.size(); ++a) {
                const ValueId joinParam = jParams[a].id;
                if (directElemIndices.count(joinParam) == 0) continue;
                const ValueId armVal = armTerm.target.args[a];
                const auto aDef = defs.find(armVal);
                if (aDef == defs.end() || aDef->second.block != arm || aDef->second.index == UINT32_MAX) continue;
                const il::Instruction& aInst = fn.blocks[arm].instructions[aDef->second.index];
                if ((aInst.op != il::Op::Add && aInst.op != il::Op::Sub) || aInst.operands.size() != 2) continue;
                const auto aPlanIt = planAt.find(at(arm, aDef->second.index));
                if (aPlanIt == planAt.end() || plan.sites[aPlanIt->second].kind != SiteKind::Arith ||
                    plan.sites[aPlanIt->second].form != ArithForm::Int) {
                    continue;
                }
                const ValueId o0 = aInst.operands[0];
                const ValueId o1 = aInst.operands[1];
                ValueId otherOp = il::kNoValue;
                if (o0 == dynX) otherOp = o1;
                else if (o1 == dynX) otherOp = o0;
                else continue;
                if (types[otherOp] != il::Type::I32 && !(types[otherOp] == il::Type::Dynamic && isSource(otherOp))) {
                    continue;
                }
                bool incomingOk = true;
                for (ValueId in : incoming[joinParam]) {
                    if (in == armVal || in == dynX) continue;
                    if (types[in] != il::Type::I32 && !(types[in] == il::Type::Dynamic && isSource(in))) {
                        incomingOk = false;
                        break;
                    }
                }
                if (incomingOk) return true;
            }
        }
        return false;
    };

    auto runFixpoint = [&] {
        for (ValueId v : values) {
            source[v] = true;
            strictInt[v] = true;
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (ValueId v : values) {
                if (source[v] && !evaluate(v)) {
                    source[v] = false;
                    changed = true;
                }
                if (strictInt[v] && !evaluateStrict(v)) {
                    strictInt[v] = false;
                    changed = true;
                }
            }
            for (SitePlan& p : plan.sites) {
                if (p.kind == SiteKind::MathCall && p.form == ArithForm::Int) {
                    const auto intr = static_cast<il::Intrinsic>(p.intrinsic);
                    if (intr != il::Intrinsic::MathMin && intr != il::Intrinsic::MathMax) {
                        p.form = ArithForm::Double;
                        changed = true;
                        continue;
                    }
                    const il::Instruction& inst = fn.blocks[p.block].instructions[p.index];
                    const size_t firstArg = (inst.op == il::Op::DynamicCall) ? 2 : 1;
                    for (size_t ai = firstArg; ai < inst.operands.size(); ++ai) {
                        const ValueId a = inst.operands[ai];
                        const bool ok = types[a] == il::Type::I32 ||
                                        (types[a] == il::Type::Dynamic &&
                                         (isStrictInt(a) || domGuardedI32(a, p.block, p.index)));
                        if (!ok) {
                            p.form = ArithForm::Double;
                            changed = true;
                            break;
                        }
                    }
                    continue;
                }
                if (p.kind != SiteKind::Arith || p.form != ArithForm::Int) continue;
                const il::Instruction& inst = fn.blocks[p.block].instructions[p.index];
                if (!demotable(inst.op)) continue;
                if (inst.result != il::kNoValue && indices.count(inst.result) != 0 &&
                    (inst.op == il::Op::Add || inst.op == il::Op::Sub || inst.op == il::Op::Mul ||
                     inst.op == il::Op::NumericStep)) {
                    continue;
                }
                if (keepLoopBoundedIntCompare(p, inst)) continue;
                if (keepDiamondIndexCompare(p, inst)) continue;
                BlockId dPred = il::kNoBlock, dJoin = il::kNoBlock, dOther = il::kNoBlock;
                uint32_t dArgIdx = UINT32_MAX;
                if (keepDiamondModularIntOp(p, inst, dPred, dJoin, dOther, dArgIdx)) continue;
                for (ValueId v : inst.operands) {
                    if (types[v] != il::Type::Dynamic || isSource(v)) continue;
                    p.form = ArithForm::Double;
                    changed = true;
                    break;
                }
            }
        }
    };
    runFixpoint();

    auto demotePredCompareIfSingleUse = [&](BlockId pred) {
        const auto& predInsts = fn.blocks[pred].instructions;
        const il::Instruction& br = predInsts.back();
        if (br.operands.empty()) return false;
        const ValueId cond = br.operands[0];
        if (cond >= useCount.size() || useCount[cond] != 1) return false;
        const auto cDef = defs.find(cond);
        if (cDef == defs.end() || cDef->second.block != pred || cDef->second.index == UINT32_MAX) return false;
        const il::Instruction& cInst = predInsts[cDef->second.index];
        if (!isRelCompare(cInst.op)) return false;
        const auto cPlanIt = planAt.find(at(pred, cDef->second.index));
        if (cPlanIt == planAt.end()) return false;
        SitePlan& cp = plan.sites[cPlanIt->second];
        if (cp.kind == SiteKind::Arith && cp.form == ArithForm::Int) {
            cp.form = ArithForm::Double;
            return true;
        }
        return false;
    };

    bool demotedAny = false;
    for (SitePlan& p : plan.sites) {
        if (p.kind != SiteKind::Arith || p.form != ArithForm::Int) continue;
        const il::Instruction& inst = fn.blocks[p.block].instructions[p.index];
        if (inst.op != il::Op::Add && inst.op != il::Op::Sub && inst.op != il::Op::Mul) continue;
        BlockId pred = il::kNoBlock, join = il::kNoBlock, other = il::kNoBlock;
        uint32_t argIdx = UINT32_MAX;
        if (!isShortDiamondArm(p.block, pred, join, other, argIdx, inst.result)) continue;
        if (keepDiamondModularIntOp(p, inst, pred, join, other, argIdx)) {
            p.modularWrap = true;
            continue;
        }
        if (keepDiamondIndexOp(p, inst)) continue;
        p.form = ArithForm::Double;
        demotedAny = true;
        demotePredCompareIfSingleUse(pred);
    }

    auto armHasDoubleArith = [&](BlockId blk, BlockId join) {
        if (blk == join) return false;
        const auto it = sitesInBlock.find(blk);
        if (it == sitesInBlock.end()) return false;
        for (size_t s : it->second) {
            if (plan.sites[s].kind == SiteKind::Arith && plan.sites[s].form == ArithForm::Double) return true;
        }
        return false;
    };

    for (SitePlan& cp : plan.sites) {
        if (cp.kind != SiteKind::Arith || cp.form != ArithForm::Int) continue;
        const il::Instruction& cInst = fn.blocks[cp.block].instructions[cp.index];
        if (!isRelCompare(cInst.op) || cInst.result >= useCount.size() || useCount[cInst.result] != 1) continue;
        const auto& predInsts = fn.blocks[cp.block].instructions;
        if (predInsts.empty()) continue;
        const il::Instruction& br = predInsts.back();
        if (br.op != il::Op::Branch || br.operands.empty() || br.operands[0] != cInst.result) continue;
        const BlockId tBlk = br.target.block;
        const BlockId fBlk = br.elseTarget.block;
        BlockId pred = il::kNoBlock, join = il::kNoBlock, other = il::kNoBlock;
        uint32_t argIdx = UINT32_MAX;
        if (!isShortDiamondArm(tBlk, pred, join, other, argIdx, il::kNoValue) &&
            !isShortDiamondArm(fBlk, pred, join, other, argIdx, il::kNoValue)) {
            continue;
        }
        if (pred != cp.block) continue;
        if (armHasDoubleArith(tBlk, join) || armHasDoubleArith(fBlk, join)) {
            cp.form = ArithForm::Double;
            demotedAny = true;
        }
    }

    if (demotedAny) {
        for (SitePlan& p : plan.sites) p.modularWrap = false;
        runFixpoint();
        for (SitePlan& p : plan.sites) {
            if (p.kind != SiteKind::Arith || p.form != ArithForm::Int) continue;
            const il::Instruction& inst = fn.blocks[p.block].instructions[p.index];
            BlockId pred = il::kNoBlock, join = il::kNoBlock, other = il::kNoBlock;
            uint32_t argIdx = UINT32_MAX;
            if (keepDiamondModularIntOp(p, inst, pred, join, other, argIdx)) p.modularWrap = true;
        }
    }

    for (SitePlan& p : plan.sites) {
        if (p.kind != SiteKind::Arith || p.form != ArithForm::Int) continue;
        const il::Instruction& inst = fn.blocks[p.block].instructions[p.index];
        bool allStrict = !inst.operands.empty();
        for (ValueId v : inst.operands) {
            if (types[v] != il::Type::I32 && !(types[v] == il::Type::Dynamic && isStrictInt(v))) {
                allStrict = false;
                break;
            }
        }
        p.provenInt = allStrict;
    }
}

}  // namespace bronze::opt::speculate
