#include "opt/pipeline/unproven_guards.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "il/effects.h"
#include "opt/core/cfg.h"
#include "opt/core/edge_facts.h"
#include "opt/core/fact_env.h"
#include "opt/core/loops.h"
#include "opt/core/uses.h"
#include "opt/redundancy/dom_walk.h"
#include "opt/redundancy/index_facts.h"
#include "opt/redundancy/location.h"
#include "opt/speculate/speculate.h"

namespace bronze::opt {

namespace {

using il::Op;

std::string basenameOf(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string formatLoc(const il::Module& mod, Span sp) {
    if (sp.file < mod.lineTables.size() && mod.lineTables[sp.file].size() > 0) {
        const auto lc = mod.lineTables[sp.file].lineCol(sp.begin);
        const std::string f = sp.file < mod.sourceFiles.size() ? basenameOf(mod.sourceFiles[sp.file]) : "?";
        return f + ":" + std::to_string(lc.line);
    }
    return "offset+" + std::to_string(sp.begin);
}

std::string formatLocSet(il::LocSet locs) {
    if (locs.empty()) return "none";
    if (locs.isAll()) return "all(callsUnknown/barrier)";
    static constexpr struct {
        il::Loc loc;
        const char* name;
    } kNames[] = {
        {il::Loc::Slots, "Slots"},       {il::Loc::Shapes, "Shapes"},
        {il::Loc::Elements, "Elements"}, {il::Loc::ArrayLen, "ArrayLen"},
        {il::Loc::EnvSlots, "EnvSlots"}, {il::Loc::ModuleEnv, "ModuleEnv"},
        {il::Loc::Globals, "Globals"},   {il::Loc::FnFields, "FnFields"},
        {il::Loc::Heap, "Heap"},         {il::Loc::Views, "Views"},
        {il::Loc::Protos, "Protos"},     {il::Loc::ElemKinds, "ElemKinds"},
        {il::Loc::ArrayShrink, "ArrayShrink"},
    };
    std::string out;
    for (const auto& e : kNames) {
        if (locs.has(e.loc)) {
            if (!out.empty()) out += "|";
            out += e.name;
        }
    }
    return out.empty() ? "other" : out;
}

bool blockEndsWithLeave(const il::Block& b) {
    for (const auto& inst : b.instructions) {
        if (inst.op == Op::Leave) return true;
    }
    return false;
}

const char* classifyGuardOp(Op op) {
    switch (op) {
        case Op::PtrEq:
        case Op::ShapeIn:
        case Op::ShapeHasOwn:
        case Op::ShapeLacks:
        case Op::ProtoCell:
            return "Shape/Proto";
        case Op::InBounds:
            return "Bounds";
        case Op::AddWouldOvf:
        case Op::SubWouldOvf:
        case Op::MulWouldOvf:
            return "Ovf";
        case Op::IsI32:
        case Op::IsNumber:
        case Op::IsObject:
        case Op::IsNullish:
        case Op::IsHole:
        case Op::IsUninit:
        case Op::TypeOfIs:
        case Op::IsArray:
        case Op::IsDenseArray:
        case Op::IsPlainArray:
        case Op::IsPlainFunction:
        case Op::IsTypedArray:
        case Op::IsCollection:
        case Op::ToInt32:
        case Op::Unbox:
        case Op::PatternCheck:
        case Op::ConstructResult:
            return "Tag/Kind";
        case Op::FnCodeIs:
        case Op::FnConstructs:
            return "Callee";
        default:
            return "Branch";
    }
}

bool isInvariantInLoop(const DefUse& defs, const Loop& loop, il::ValueId v) {
    if (v == il::kNoValue) return true;
    const DefSite& ds = defs.def(v);
    if (ds.kind == DefSite::Kind::Param || ds.kind == DefSite::Kind::None) return true;
    return !loop.contains(ds.block);
}

struct GuardFinding {
    std::string fnName;
    std::string loc;
    std::string kind;
    std::string opNameStr;
    std::string reason;
    uint32_t loopDepth = 0;
    uint64_t heat = 0;
    uint64_t score = 0;
};

}  // namespace

std::string analyzeUnprovenGuards(const il::Module& module, const OptimizeOptions& options) {
    std::vector<GuardFinding> findings;
    std::map<std::string, uint64_t> byCategory;
    size_t functionsScanned = 0;

    for (const il::Function& fn : module.functions) {
        if (fn.isExternal || fn.blocks.empty()) continue;
        if (!options.reportFnFilter.empty()) {
            if (fn.name.find(options.reportFnFilter) == std::string::npos) continue;
        } else if (!fn.isSpeculated()) {
            continue;
        }
        functionsScanned++;

        const Cfg cfg(fn);
        const DomTree dom(cfg);
        const LoopForest loops(cfg, dom);
        const DefUse defs(fn);
        const redundancy::AliasInfo alias(fn, &dom);
        const redundancy::IndexFacts idxFacts(fn, cfg, dom, defs);
        const std::vector<il::LocSet> bwrites = blockWrites(fn);

        std::vector<il::LocSet> loopWriteUnion(loops.loops().size());
        for (size_t li = 0; li < loops.loops().size(); ++li) {
            il::LocSet u;
            for (BlockId lb : loops.loops()[li].blocks) u |= bwrites[lb];
            loopWriteUnion[li] = u;
        }

        FactEnv facts;
        redundancy::ExprTable exprs;
        redundancy::walkDominatorTree(
            fn, cfg, dom, defs, alias, facts, exprs,
            [&](BlockId b) {
                const auto entryIdx = idxFacts.onEntry(b);
                facts.addAll(entryIdx);

                const il::Block& blk = fn.blocks[b];
                const uint32_t lIdx = loops.innermost(b);
                const uint32_t lDepth = loops.depth(b);

                auto diagnoseInst = [&](const il::Instruction& checkInst, const char* fallbackOpName) {
                    const char* kind = classifyGuardOp(checkInst.op);
                    std::string reason;
                    if (lIdx != kNoLoop) {
                        const Loop& loop = loops.loop(lIdx);
                        bool allInv = true;
                        for (il::ValueId opnd : checkInst.operands) {
                            if (!isInvariantInLoop(defs, loop, opnd)) {
                                allInv = false;
                                break;
                            }
                        }
                        if (allInv) {
                            const il::Effects eff = il::effectsOf(checkInst);
                            const il::LocSet bodyW = loopWriteUnion[lIdx];
                            const il::LocSet overlap = eff.reads & bodyW;
                            bool invOpsNeedMem = !overlap.empty();
                            if (!invOpsNeedMem && !checkInst.operands.empty()) {
                                if (const il::Instruction* def0 = defs.defInst(fn, checkInst.operands[0])) {
                                    const il::Effects e0 = il::effectsOf(*def0);
                                    if (!(e0.reads & bodyW).empty()) {
                                        invOpsNeedMem = true;
                                        reason = "loop-invariant test over load clobbered by loop writes (" +
                                                 formatLocSet(e0.reads & bodyW) + ")";
                                    }
                                }
                            }
                            if (reason.empty()) {
                                if (invOpsNeedMem) {
                                    reason = "loop-invariant but loop writes " + formatLocSet(overlap);
                                } else {
                                    bool domAllLatches = true;
                                    for (BlockId latch : loop.latches) {
                                        if (!dom.dominates(b, latch)) {
                                            domAllLatches = false;
                                            break;
                                        }
                                    }
                                    if (!domAllLatches) {
                                        reason = "loop-invariant but guard block does not dominate all latches";
                                    } else {
                                        reason = "loop-invariant, stayed after LICM (missing preheader resume or side effect)";
                                    }
                                }
                            }
                        } else if (checkInst.op == Op::InBounds && checkInst.operands.size() >= 2) {
                            const il::ValueId x = checkInst.operands[0];
                            const il::ValueId n = checkInst.operands[1];
                            reason = std::string("loop-variant bounds: nonNegative=") +
                                     (idxFacts.nonNegative(x) ? "yes" : "no") +
                                     ", inBoundsFact=" + (facts.inBounds(x, n) ? "yes" : "no");
                        } else if (checkInst.op == Op::AddWouldOvf || checkInst.op == Op::SubWouldOvf ||
                                   checkInst.op == Op::MulWouldOvf) {
                            reason = "loop-variant ovf check (missing NoOvf/InRange proof)";
                        } else {
                            reason = "loop-variant operand (phi/reload inside loop)";
                        }
                    } else {
                        if (!checkInst.operands.empty()) {
                            const il::ValueId v0 = checkInst.operands[0];
                            const il::Instruction* d0 = defs.defInst(fn, v0);
                            if (!d0) {
                                reason = "parameter/block-phi without dominating fact";
                            } else {
                                reason = std::string("depends on ") + il::opName(d0->op) + " (killed at join/call or unproven)";
                            }
                        } else {
                            reason = "unproven condition outside loop";
                        }
                    }

                    byCategory[kind]++;
                    const uint64_t heat = fn.harvestEntries ? fn.harvestEntries : 1ULL;
                    const uint64_t mult = (lDepth > 0) ? (10ULL * lDepth) : 1ULL;
                    findings.push_back(GuardFinding{
                        fn.name,
                        formatLoc(module, checkInst.span),
                        kind,
                        fallbackOpName ? fallbackOpName : il::opName(checkInst.op),
                        std::move(reason),
                        lDepth,
                        fn.harvestEntries,
                        heat * mult,
                    });
                };

                for (size_t i = 0; i < blk.instructions.size(); ++i) {
                    const il::Instruction& inst = blk.instructions[i];
                    if (inst.op == Op::Branch && !inst.operands.empty() &&
                        inst.target.block < fn.blocks.size() && inst.elseTarget.block < fn.blocks.size()) {
                        const bool tLeave = blockEndsWithLeave(fn.blocks[inst.target.block]);
                        const bool eLeave = blockEndsWithLeave(fn.blocks[inst.elseTarget.block]);
                        if (tLeave != eLeave) {
                            const il::Instruction* condDef = defs.defInst(fn, inst.operands[0]);
                            if (condDef) {
                                diagnoseInst(*condDef, il::opName(condDef->op));
                            } else {
                                byCategory["Branch"]++;
                                const uint64_t heat = fn.harvestEntries ? fn.harvestEntries : 1ULL;
                                const uint64_t mult = (lDepth > 0) ? (10ULL * lDepth) : 1ULL;
                                findings.push_back(GuardFinding{
                                    fn.name, formatLoc(module, inst.span), "Branch", "br",
                                    "branch condition defined by block param/param", lDepth, fn.harvestEntries,
                                    heat * mult});
                            }
                        }
                    } else if ((inst.op == Op::ToInt32 || inst.op == Op::Unbox ||
                                inst.op == Op::PatternCheck || inst.op == Op::ConstructResult) &&
                               lDepth > 0) {
                        // Only flag checked conversions inside loops so cold setup code does not drown loops.
                        if (inst.op == Op::Unbox && inst.operands.size() >= 1 &&
                            defs.type(inst.operands[0]) == il::Type::F64 &&
                            inst.type == il::Type::I32 && facts.isI32(inst.operands[0])) {
                            // Still flagged if not lowered to UnboxUnchecked
                        }
                        if (inst.op != Op::Unbox || defs.type(inst.operands[0]) == il::Type::Dynamic) {
                            diagnoseInst(inst, il::opName(inst.op));
                        }
                    }
                    facts.stepOver(inst);
                }
            },
            [](BlockId, BlockId) { return false; });
    }

    std::sort(findings.begin(), findings.end(), [](const GuardFinding& a, const GuardFinding& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.loopDepth != b.loopDepth) return a.loopDepth > b.loopDepth;
        return a.fnName < b.fnName;
    });

    std::ostringstream os;
    os << "\n=== Unproven Guards / Missed Proofs Report ===\n";
    os << "  functions scanned: " << functionsScanned << ", surviving guards/checks: " << findings.size() << "\n";
    if (!byCategory.empty()) {
        os << "  by category      :";
        for (const auto& [k, c] : byCategory) {
            os << " " << k << "=" << c;
        }
        os << "\n";
    }
    const size_t limit = std::min<size_t>(options.reportTopN ? options.reportTopN : 30u, findings.size());
    if (limit > 0) {
        os << "\n  top " << limit << " surviving guards (ranked by heat * loop_depth):\n";
        for (size_t i = 0; i < limit; ++i) {
            const GuardFinding& g = findings[i];
            os << "    [" << g.kind << "] " << g.fnName << " (" << g.loc << ", depth=" << g.loopDepth
               << ", heat=" << g.heat << ") " << g.opNameStr << " -> " << g.reason << "\n";
        }
    }
    return os.str();
}

}  // namespace bronze::opt
