// Self-recursive unboxed worker specialization:
//
// When a speculated function `S` calls itself directly with `box.i32` or
// `box.f64` arguments (e.g., `dfs$opt` in nqueens, `qsort$opt`, `fib$spec`),
// cloning `S` into a private worker `S$w` with unboxed `i32`/`f64` parameter
// types (and, when leave-free, an unboxed return type) eliminates per-call
// argument boxing, entry type/int guards, `to.int32` conversions, tagged entry
// spills, and indirect entry-cell dispatch across the entire recursion tree.

#include <cassert>
#include <cstdint>
#include <vector>

#include "opt/core/uses.h"
#include "opt/redundancy/redundancy.h"
#include "opt/repr/phases.h"
#include "opt/repr/rewrite.h"

namespace bronze::opt::repr {

namespace {

using il::Op;
using il::Type;

constexpr size_t kMaxWorkerInsts = 400;

bool isBoxNum(const il::Instruction* d) {
    return d != nullptr && d->op == Op::Box && d->operands.size() == 1 &&
           (d->boxType == Type::I32 || d->boxType == Type::F64);
}

Type mergeNumType(Type cur, Type next) {
    if (cur == Type::Void) return next;
    if (cur == next) return cur;
    return Type::F64;
}

bool hasLeaveOrResumeCall(const il::Function& fn) {
    for (const il::Block& b : fn.blocks) {
        for (const il::Instruction& inst : b.instructions) {
            if (inst.op == Op::Leave || inst.op == Op::ResumeCall) return true;
        }
    }
    return false;
}

// Rewrites all `Op::Call` sites in `fn` targeting `oldCallee` to target
// `newCallee`, peeling `box.i32`/`box.f64` on unboxed parameter positions and
// optionally wrapping an unboxed return value back in `box.<retType>`.
void rewriteCallsToWorker(il::Function& fn, uint32_t oldCallee, uint32_t newCallee,
                          const std::vector<Type>& paramTypes, Type workerRetType, bool wrapReturn) {
    // Snapshot box definitions before mutating block instruction vectors.
    std::vector<Type> boxTypeOf(fn.valueCount, Type::Void);
    std::vector<ValueId> boxSrcOf(fn.valueCount, kNoValue);
    for (const il::Block& block : fn.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            if (inst.result != kNoValue && inst.result < boxTypeOf.size() && isBoxNum(&inst)) {
                boxTypeOf[inst.result] = inst.boxType;
                boxSrcOf[inst.result] = inst.operands[0];
            }
        }
    }
    for (il::Block& block : fn.blocks) {
        std::vector<il::Instruction> out;
        out.reserve(block.instructions.size() + 4);
        for (il::Instruction& inst : block.instructions) {
            if (inst.op != Op::Call || inst.calleeIndex != oldCallee ||
                inst.operands.size() != paramTypes.size()) {
                out.push_back(std::move(inst));
                continue;
            }
            const Span span = inst.span;
            const uint32_t inlineScope = inst.inlineScope;
            for (size_t p = 0; p < paramTypes.size(); ++p) {
                if (paramTypes[p] == Type::Dynamic) continue;
                const ValueId arg = inst.operands[p];
                assert(arg < boxTypeOf.size() && boxSrcOf[arg] != kNoValue);
                const Type bType = boxTypeOf[arg];
                ValueId unboxed = boxSrcOf[arg];
                if (bType == Type::I32 && paramTypes[p] == Type::F64) {
                    const ValueId f = newValue(fn);
                    il::Instruction cvt;
                    cvt.op = Op::I32ToF64;
                    cvt.type = Type::F64;
                    cvt.result = f;
                    cvt.operands = {unboxed};
                    cvt.span = span;
                    cvt.inlineScope = inlineScope;
                    out.push_back(std::move(cvt));
                    unboxed = f;
                }
                inst.operands[p] = unboxed;
            }
            inst.calleeIndex = newCallee;
            if (wrapReturn && inst.result != kNoValue) {
                const ValueId origRes = inst.result;
                const ValueId unboxedRes = newValue(fn);
                inst.result = unboxedRes;
                inst.type = workerRetType;
                out.push_back(std::move(inst));

                il::Instruction box;
                box.op = Op::Box;
                box.type = Type::Dynamic;
                box.boxType = workerRetType;
                box.result = origRes;
                box.operands = {unboxedRes};
                box.span = span;
                box.inlineScope = inlineScope;
                out.push_back(std::move(box));
            } else {
                if (wrapReturn) inst.type = workerRetType;
                out.push_back(std::move(inst));
            }
        }
        block.instructions = std::move(out);
    }
}

bool tryUnboxWorkerReturn(il::Module& module, uint32_t wIdx, const RedundancyOptions& workerCleanup,
                          ReprStats& stats) {
    il::Function& w = module.functions[wIdx];
    if (w.returnType != Type::Dynamic || hasLeaveOrResumeCall(w)) return false;

    const DefUse defs(w);
    Type retType = Type::Void;
    bool anyRet = false;
    for (const il::Block& block : w.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            if (inst.op == Op::Call && inst.calleeIndex == wIdx &&
                inst.resumeAfter != il::Instruction::kNoResumeAfter) {
                return false;
            }
            if (inst.op != Op::Ret) continue;
            if (inst.operands.size() != 1) return false;
            const il::Instruction* bd = defs.defInst(w, inst.operands[0]);
            if (!isBoxNum(bd)) return false;
            retType = mergeNumType(retType, bd->boxType);
            anyRet = true;
        }
    }
    if (!anyRet || (retType != Type::I32 && retType != Type::F64)) return false;

    std::vector<Type> boxTypeOf(w.valueCount, Type::Void);
    std::vector<ValueId> boxSrcOf(w.valueCount, kNoValue);
    for (const il::Block& block : w.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            if (inst.result != kNoValue && inst.result < boxTypeOf.size() && isBoxNum(&inst)) {
                boxTypeOf[inst.result] = inst.boxType;
                boxSrcOf[inst.result] = inst.operands[0];
            }
        }
    }
    w.returnType = retType;
    for (il::Block& block : w.blocks) {
        std::vector<il::Instruction> out;
        out.reserve(block.instructions.size() + 2);
        for (il::Instruction& inst : block.instructions) {
            if (inst.op == Op::Ret) {
                const ValueId arg = inst.operands[0];
                assert(arg < boxTypeOf.size() && boxSrcOf[arg] != kNoValue);
                const Type bType = boxTypeOf[arg];
                ValueId val = boxSrcOf[arg];
                if (bType == Type::I32 && retType == Type::F64) {
                    const ValueId f = newValue(w);
                    il::Instruction cvt;
                    cvt.op = Op::I32ToF64;
                    cvt.type = Type::F64;
                    cvt.result = f;
                    cvt.operands = {val};
                    cvt.span = inst.span;
                    cvt.inlineScope = inst.inlineScope;
                    out.push_back(std::move(cvt));
                    val = f;
                }
                inst.operands[0] = val;
                out.push_back(std::move(inst));
                continue;
            }
            if (inst.op == Op::Call && inst.calleeIndex == wIdx) {
                if (inst.result != kNoValue) {
                    const ValueId origRes = inst.result;
                    const ValueId unboxedRes = newValue(w);
                    const Span span = inst.span;
                    const uint32_t inlineScope = inst.inlineScope;
                    inst.result = unboxedRes;
                    inst.type = retType;
                    out.push_back(std::move(inst));

                    il::Instruction box;
                    box.op = Op::Box;
                    box.type = Type::Dynamic;
                    box.boxType = retType;
                    box.result = origRes;
                    box.operands = {unboxedRes};
                    box.span = span;
                    box.inlineScope = inlineScope;
                    out.push_back(std::move(box));
                    continue;
                }
                inst.type = retType;
            }
            out.push_back(std::move(inst));
        }
        block.instructions = std::move(out);
    }

    selectRepresentations(module, w, &stats);
    runRedundancy(module, w, workerCleanup, &stats.redundancy);
    selectRepresentations(module, w, &stats);
    return true;
}

}  // namespace

bool specializeRecursiveWorkers(il::Module& module, const RedundancyOptions& cleanup, ReprStats& stats) {
    RedundancyOptions workerCleanup = cleanup;
    workerCleanup.removeUnnamedResumePoints = false;
    workerCleanup.preheaderResume = nullptr;

    const size_t initialCount = module.functions.size();
    bool any = false;

    for (size_t sIdx = 0; sIdx < initialCount; ++sIdx) {
        const il::Function& sCheck = module.functions[sIdx];
        if (!sCheck.isSpeculated() || sCheck.isExternal || sCheck.blocks.empty() ||
            sCheck.isCoroutineBody() || il::isUnboxedSpeculatedWorker(module, sCheck)) {
            continue;
        }
        size_t instCount = 0;
        bool hasSelfCall = false;
        bool hasResumeAfterOnSelf = false;
        for (const il::Block& b : sCheck.blocks) {
            instCount += b.instructions.size();
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op == Op::Call && inst.calleeIndex == static_cast<uint32_t>(sIdx)) {
                    if (inst.operands.size() != sCheck.params.size()) {
                        hasSelfCall = false;
                        instCount = kMaxWorkerInsts + 1;
                        break;
                    }
                    hasSelfCall = true;
                    if (inst.resumeAfter != il::Instruction::kNoResumeAfter) hasResumeAfterOnSelf = true;
                }
            }
            if (instCount > kMaxWorkerInsts) break;
        }
        if (!hasSelfCall || instCount > kMaxWorkerInsts) continue;

        const DefUse defs(sCheck);
        const size_t firstSrc = sCheck.firstSourceParam();
        std::vector<Type> paramTypes(sCheck.params.size(), Type::Dynamic);
        bool anyUnboxedParam = false;
        for (size_t p = firstSrc; p < sCheck.params.size(); ++p) {
            if (sCheck.params[p].type != Type::Dynamic) {
                paramTypes[p] = sCheck.params[p].type;
                continue;
            }
            Type merged = Type::Void;
            bool ok = true;
            for (const il::Block& b : sCheck.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if (inst.op != Op::Call || inst.calleeIndex != static_cast<uint32_t>(sIdx)) continue;
                    const il::Instruction* bd = defs.defInst(sCheck, inst.operands[p]);
                    if (!isBoxNum(bd)) {
                        ok = false;
                        break;
                    }
                    merged = mergeNumType(merged, bd->boxType);
                }
                if (!ok) break;
            }
            if (ok && (merged == Type::I32 || merged == Type::F64)) {
                paramTypes[p] = merged;
                anyUnboxedParam = true;
            }
        }
        if (!anyUnboxedParam) continue;

        il::Function worker = sCheck;
        worker.name = sCheck.name + "$w";
        worker.isExported = false;
        worker.isEntryPoint = false;
        worker.sourceBegin = 0;
        worker.sourceEnd = 0;

        const auto wIdx = static_cast<uint32_t>(module.functions.size());
        module.functions.push_back(std::move(worker));
        il::Function& w = module.functions[wIdx];

        // Replace each unboxed param with a fresh entry-block `box`, then
        // let foldBoxedUses + ValueWalk + sinkBoxes fold/sink it cleanly.
        std::vector<ValueId> paramRepl(w.valueCount, kNoValue);
        std::vector<il::Instruction> entryBoxes;
        for (size_t p = firstSrc; p < paramTypes.size(); ++p) {
            if (paramTypes[p] == Type::Dynamic || w.params[p].type != Type::Dynamic) continue;
            const ValueId boxId = newValue(w);
            paramRepl[p] = boxId;
            il::Instruction box;
            box.op = Op::Box;
            box.type = Type::Dynamic;
            box.boxType = paramTypes[p];
            box.result = boxId;
            box.operands = {static_cast<ValueId>(p)};
            entryBoxes.push_back(std::move(box));
        }
        replaceAllUses(w, paramRepl);
        for (size_t p = firstSrc; p < paramTypes.size(); ++p) {
            if (paramTypes[p] != Type::Dynamic) w.params[p].type = paramTypes[p];
        }
        auto& b0 = w.blocks[0].instructions;
        b0.insert(b0.begin(), std::make_move_iterator(entryBoxes.begin()),
                  std::make_move_iterator(entryBoxes.end()));

        rewriteCallsToWorker(w, static_cast<uint32_t>(sIdx), wIdx, paramTypes, w.returnType,
                             /*wrapReturn=*/false);

        selectRepresentations(module, w, &stats);
        runRedundancy(module, w, workerCleanup, &stats.redundancy);
        selectRepresentations(module, w, &stats);

        bool unboxedRet = false;
        if (!hasResumeAfterOnSelf) {
            unboxedRet = tryUnboxWorkerReturn(module, wIdx, workerCleanup, stats);
        }

        il::Function& s = module.functions[sIdx];
        rewriteCallsToWorker(s, static_cast<uint32_t>(sIdx), wIdx, paramTypes, module.functions[wIdx].returnType,
                             unboxedRet);
        stats.deadRemoved += removeDeadInstructions(s);
        any = true;
    }
    return any;
}

}  // namespace bronze::opt::repr
