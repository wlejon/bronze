#include "check/prove_equiv.h"
#include "check/prove_equiv_heap.h"
#include "check/il_interp.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <verify/bv_solver.hpp>
#include <brass/verify/bv_theories.hpp>

#include "lex/lexer.h"
#include "lower/lower.h"
#include "modules/modules.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "types/infer.h"

namespace bronze::check {
namespace {

// A counterexample value as JS would print it: a double's bits as that
// double (shortest round-trip form), else the integer.
std::string cexValueText(int64_t v, bool isFloat) {
    // An object token (prove_equiv_heap getObjectToken): the value is an object.
    if ((static_cast<uint64_t>(v) >> 48) == 0x00B1u) return "object";
    if (!isFloat) return std::to_string(v);
    double d;
    std::memcpy(&d, &v, sizeof d);
    if (std::isnan(d)) return "NaN";
    if (std::isinf(d)) return d > 0 ? "Infinity" : "-Infinity";
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.17g", d);
    for (int prec = 1; prec < 17; ++prec) {
        char shorter[32];
        std::snprintf(shorter, sizeof shorter, "%.*g", prec, d);
        if (std::strtod(shorter, nullptr) == d) return shorter;
    }
    return buf;
}

// The same in JSON, where NaN and the infinities are strings.
std::string cexJson(int64_t v, bool isFloat) {
    std::string t = cexValueText(v, isFloat);
    if (t == "NaN" || t == "Infinity" || t == "-Infinity") return "\"" + t + "\"";
    return t;
}

const std::string& effectiveFnName(const il::Function& fn) {
    return !fn.displayName.empty() ? fn.displayName : fn.name;
}

bool functionMatchesName(const il::Function& fn, std::string_view query) {
    if (fn.name == query || fn.displayName == query) return true;
    auto pos = fn.name.rfind("::");
    if (pos != std::string::npos && std::string_view(fn.name).substr(pos + 2) == query) {
        return true;
    }
    if (!fn.displayName.empty()) {
        auto dot = fn.displayName.rfind('.');
        if (dot != std::string::npos && std::string_view(fn.displayName).substr(dot + 1) == query) {
            return true;
        }
    }
    return false;
}

bool ilFunctionsIdentical(const il::Module& modA, const il::Function& a,
                          const il::Module& modB, const il::Function& b) {
    if (a.blocks.size() != b.blocks.size() || a.params.size() != b.params.size()) return false;
    for (size_t bi = 0; bi < a.blocks.size(); ++bi) {
        const auto& ba = a.blocks[bi];
        const auto& bb = b.blocks[bi];
        if (ba.instructions.size() != bb.instructions.size()) return false;
        for (size_t ii = 0; ii < ba.instructions.size(); ++ii) {
            const auto& ia = ba.instructions[ii];
            const auto& ib = bb.instructions[ii];
            if (ia.op != ib.op || ia.result != ib.result || ia.operands != ib.operands ||
                ia.immI32 != ib.immI32 || ia.immF64 != ib.immF64 ||
                ia.target.block != ib.target.block || ia.elseTarget.block != ib.elseTarget.block) {
                return false;
            }
            if (ia.keyIndex != ib.keyIndex) {
                std::string_view ka = (ia.keyIndex < modA.keyConstants.size())
                                          ? std::string_view(modA.keyConstants[ia.keyIndex])
                                          : std::string_view{};
                std::string_view kb = (ib.keyIndex < modB.keyConstants.size())
                                          ? std::string_view(modB.keyConstants[ib.keyIndex])
                                          : std::string_view{};
                if (ka != kb) return false;
            }
        }
    }
    return true;
}

std::string jsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

void populateAssignedMethodDisplayNames(il::Module& mod) {
    for (const auto& fn : mod.functions) {
        std::unordered_map<il::ValueId, uint32_t> fnValToCallee;
        for (const auto& blk : fn.blocks) {
            for (const auto& inst : blk.instructions) {
                if ((inst.op == il::Op::CreateFunction || inst.op == il::Op::FunctionRef) &&
                    inst.result != il::kNoValue && inst.calleeIndex < mod.functions.size()) {
                    fnValToCallee[inst.result] = inst.calleeIndex;
                } else if ((inst.op == il::Op::Box || inst.op == il::Op::Unbox) &&
                           !inst.operands.empty() && inst.result != il::kNoValue &&
                           fnValToCallee.count(inst.operands[0])) {
                    fnValToCallee[inst.result] = fnValToCallee[inst.operands[0]];
                } else if ((inst.op == il::Op::PropSet || inst.op == il::Op::MethodDef) &&
                           inst.operands.size() >= 2 && inst.keyIndex < mod.keyConstants.size()) {
                    auto it = fnValToCallee.find(inst.operands[1]);
                    if (it != fnValToCallee.end() && it->second < mod.functions.size()) {
                        il::Function& target = mod.functions[it->second];
                        if (target.displayName.empty() || target.displayName.find("anon") != std::string::npos) {
                            target.displayName = mod.keyConstants[inst.keyIndex];
                        }
                    }
                }
            }
        }
    }
}

bool lowerFileToModule(const std::string& path,
                       const std::vector<modules::ModuleRoot>& moduleRoots,
                       const std::string& importMapPath,
                       il::Module& outMod,
                       std::string& errorMsg) {
    SourceSet sources;
    DiagnosticSink diags;
    auto astMod = modules::loadProgram(path, sources, diags, {moduleRoots, importMapPath});
    if (diags.hasErrors() || !astMod) {
        errorMsg = diags.render(sources);
        return false;
    }
    auto inferred = types::inferModule(*astMod, diags);
    if (diags.hasErrors() || !inferred) {
        errorMsg = diags.render(sources);
        return false;
    }
    auto lowered = lower::lowerModule(*astMod, diags, &*inferred, nullptr, &sources);
    if (diags.hasErrors() || !lowered) {
        errorMsg = diags.render(sources);
        return false;
    }
    outMod = std::move(*lowered);
    populateAssignedMethodDisplayNames(outMod);
    return true;
}

}  // namespace

bool lowerSingleSourceForEquiv(std::string_view src,
                               std::string_view virtualName,
                               il::Module& outMod,
                               std::string* errorOut) {
    SourceSet sources;
    const auto& buf = sources.add(std::string(virtualName), std::string(src));
    DiagnosticSink diags;
    auto tokens = Lexer(buf, diags).lex();
    if (diags.hasErrors()) {
        if (errorOut) *errorOut = diags.render(buf);
        return false;
    }
    auto astMod = Parser(std::move(tokens), diags).parseModule(std::string(virtualName));
    if (diags.hasErrors() || !astMod) {
        if (errorOut) *errorOut = diags.render(buf);
        return false;
    }
    auto inferred = types::inferModule(*astMod, diags);
    if (diags.hasErrors() || !inferred) {
        if (errorOut) *errorOut = diags.render(buf);
        return false;
    }
    auto lowered = lower::lowerModule(*astMod, diags, &*inferred, nullptr, &sources);
    if (diags.hasErrors() || !lowered) {
        if (errorOut) *errorOut = diags.render(buf);
        return false;
    }
    outMod = std::move(*lowered);
    populateAssignedMethodDisplayNames(outMod);
    return true;
}

std::string freeVariableReason(const il::Module& mod) {
    for (const auto& fn : mod.functions) {
        if (fn.isExternal) continue;
        for (const auto& blk : fn.blocks) {
            for (const auto& inst : blk.instructions) {
                if (inst.op != il::Op::ResolveName) continue;
                std::string name = inst.keyIndex < mod.keyConstants.size()
                                       ? mod.keyConstants[inst.keyIndex] : std::string("?");
                return "free variable " + name +
                       ": the function's source is analysed, not its closure; pass the value "
                       "as a parameter or inline it";
            }
        }
    }
    return {};
}

const char* equivStatusTag(EquivStatus status) {
    switch (status) {
        case EquivStatus::Equivalent: return "EQUIVALENT";
        case EquivStatus::Bounded: return "BOUNDED";
        case EquivStatus::Counterexample: return "COUNTEREXAMPLE";
        case EquivStatus::Unknown: return "UNKNOWN";
    }
    return "UNKNOWN";
}

bool ProveEquivReport::allEquivalent() const {
    if (functions.empty()) return false;
    for (const auto& f : functions) {
        if (f.status != EquivStatus::Equivalent) return false;
    }
    return true;
}

bool ProveEquivReport::hasCounterexample() const {
    for (const auto& f : functions) {
        if (f.status == EquivStatus::Counterexample) return true;
    }
    return false;
}

std::string ProveEquivReport::renderText() const {
    std::ostringstream os;
    for (const auto& f : functions) {
        os << f.name << ": " << equivStatusTag(f.status);
        if (f.status == EquivStatus::Bounded) {
            os << " (";
            bool first = true;
            if (f.bounds.maxLoopIterations > 0) {
                os << "loop <= " << f.bounds.maxLoopIterations;
                first = false;
            }
            if (f.bounds.maxArrayLength > 0) {
                if (!first) os << ", ";
                os << "arrayLen <= " << f.bounds.maxArrayLength;
                first = false;
            }
            if (f.bounds.maxStringLength > 0) {
                if (!first) os << ", ";
                os << "stringLen <= " << f.bounds.maxStringLength;
                first = false;
            }
            if (!f.detail.empty()) {
                if (!first) os << "; ";
                os << f.detail;
            }
            os << ")";
        } else if (f.status == EquivStatus::Counterexample) {
            os << " (";
            for (size_t i = 0; i < f.counterexampleArgs.size(); ++i) {
                if (i > 0) os << ", ";
                std::string pname = (i < f.paramNames.size()) ? f.paramNames[i] : ("arg_" + std::to_string(i));
                if (i < f.sameObjectAs.size() && !f.sameObjectAs[i].empty()) {
                    os << pname << " = " << f.sameObjectAs[i];
                    continue;
                }
                os << pname << " = " << cexValueText(f.counterexampleArgs[i], f.floatValues);
            }
            os << ") -> old = " << (f.oldThrows ? std::string("throws") : cexValueText(f.oldReturnValue, f.floatValues))
               << ", new = " << (f.newThrows ? std::string("throws") : cexValueText(f.newReturnValue, f.floatValues));
        } else if (f.status == EquivStatus::Unknown && !f.detail.empty()) {
            os << " (" << f.detail << ")";
        }
        os << "\n";
    }
    return os.str();
}

std::string ProveEquivReport::renderJson() const {
    std::ostringstream os;
    os << "{\"functions\":[";
    for (size_t i = 0; i < functions.size(); ++i) {
        if (i > 0) os << ",";
        const auto& f = functions[i];
        os << "{\"name\":\"" << jsonEscape(f.name) << "\","
           << "\"status\":\"" << equivStatusTag(f.status) << "\","
           << "\"detail\":\"" << jsonEscape(f.detail) << "\"";
        if (f.status == EquivStatus::Bounded || f.bounds.hasBounds()) {
            os << ",\"bounds\":{"
               << "\"loopTripCount\":" << f.bounds.maxLoopIterations << ","
               << "\"arrayLength\":" << f.bounds.maxArrayLength << ","
               << "\"stringLength\":" << f.bounds.maxStringLength << "}";
        }
        if (f.status == EquivStatus::Counterexample) {
            os << ",\"counterexample\":{\"params\":[";
            for (size_t j = 0; j < f.paramNames.size(); ++j) {
                if (j > 0) os << ",";
                os << "\"" << jsonEscape(f.paramNames[j]) << "\"";
            }
            os << "],\"args\":[";
            for (size_t j = 0; j < f.counterexampleArgs.size(); ++j) {
                if (j > 0) os << ",";
                os << cexJson(f.counterexampleArgs[j], f.floatValues);
            }
            os << "],\"oldReturn\":" << cexJson(f.oldReturnValue, f.floatValues)
               << ",\"newReturn\":" << cexJson(f.newReturnValue, f.floatValues)
               << ",\"oldThrows\":" << (f.oldThrows ? "true" : "false")
               << ",\"newThrows\":" << (f.newThrows ? "true" : "false");
            if (!f.sameObjectAs.empty()) {
                os << ",\"sameObjectAs\":[";
                for (size_t j = 0; j < f.sameObjectAs.size(); ++j) {
                    if (j > 0) os << ",";
                    os << "\"" << jsonEscape(f.sameObjectAs[j]) << "\"";
                }
                os << "]";
            }
            os << "}";
        }
        os << "}";
    }
    os << "],\"allEquivalent\":" << (allEquivalent() ? "true" : "false") << "}\n";
    return os.str();
}

namespace {

// One aliasing of the object roots: argRootPaths says which root each
// parameter's fields live under (compareIlFunctionPair enumerates them).
FunctionEquivResult compareIlFunctionPairRoots(const il::Module& oldMod,
                                               const il::Function& oldFn,
                                               const il::Module& newMod,
                                               const il::Function& newFn,
                                               bool strictJs32Bitwise,
                                               int32_t domainMin,
                                               int32_t domainMax,
                                               const std::vector<std::string>* argRootPaths) {
    using brass::verify::BVContext;
    using brass::verify::BVNodeId;
    using brass::verify::BVOp;
    using brass::verify::SolveOutcome;

    FunctionEquivResult res;
    res.name = !oldFn.displayName.empty() ? oldFn.displayName : oldFn.name;

    uint32_t oldParams = static_cast<uint32_t>(oldFn.callerParamCount());
    uint32_t newParams = static_cast<uint32_t>(newFn.callerParamCount());
    uint32_t numParams = std::max(oldParams, newParams);

    for (uint32_t i = 0; i < numParams; ++i) {
        std::string pname;
        if (i < oldParams && (oldFn.firstSourceParam() + i) < oldFn.params.size()) {
            pname = oldFn.params[oldFn.firstSourceParam() + i].name;
        } else if (i < newParams && (newFn.firstSourceParam() + i) < newFn.params.size()) {
            pname = newFn.params[newFn.firstSourceParam() + i].name;
        }
        if (pname.empty()) pname = "arg_" + std::to_string(i);
        res.paramNames.push_back(pname);
    }

    const bool floatMode = (domainMin == INT32_MIN && domainMax == INT32_MAX) &&
                           (functionRequiresFloatMode(oldMod, oldFn) || functionRequiresFloatMode(newMod, newFn));
    res.floatValues = floatMode;

    BVContext ctx;
    std::vector<BVNodeId> argNodes;
    argNodes.reserve(numParams);
    for (uint32_t i = 0; i < numParams; ++i) {
        if (floatMode) {
            argNodes.push_back(ctx.make_var("arg_" + std::to_string(i), 64, true));
        } else {
            BVNodeId raw32 = ctx.make_var("arg_" + std::to_string(i), 32);
            argNodes.push_back(ctx.make_sext(raw32, 32));
        }
    }

    SymbolicHeapTable heapTable(ctx, floatMode);
    heapTable.setDomainBounds(domainMin, domainMax);
    heapTable.setAllowUfCalls(true);
    heapTable.setPreferStringSeq(functionUsesStringOps(oldMod, oldFn) || functionUsesStringOps(newMod, newFn));
    BVNodeId oldRetNode = 0;
    BVNodeId newRetNode = 0;
    BVNodeId oldThrewNode = 0;
    BVNodeId newThrewNode = 0;
    BVNodeId oldExceededNode = 0;
    BVNodeId newExceededNode = 0;
    ProofBounds oldBounds;
    ProofBounds newBounds;
    std::string oldReason;
    std::string newReason;
    SymbolicHeapState oldFinalHeap;
    SymbolicHeapState newFinalHeap;
    bool oldHitUnroll = false;
    bool newHitUnroll = false;

    BVNodeId oldKind = 0;
    BVNodeId newKind = 0;
    bool oldOk = evalIlFunctionSymbolic(ctx, oldMod, oldFn, argNodes, strictJs32Bitwise,
                                        &oldRetNode, &oldReason, &heapTable, &oldFinalHeap,
                                        &oldHitUnroll, &oldThrewNode, &oldExceededNode, &oldBounds,
                                        &oldKind, argRootPaths);
    bool newOk = evalIlFunctionSymbolic(ctx, newMod, newFn, argNodes, strictJs32Bitwise,
                                        &newRetNode, &newReason, &heapTable, &newFinalHeap,
                                        &newHitUnroll, &newThrewNode, &newExceededNode, &newBounds,
                                        &newKind, argRootPaths);

    bool aliased = false;
    if (argRootPaths) {
        for (const std::string& p : *argRootPaths) aliased = aliased || !p.empty();
    }
    if (!oldOk || !newOk || oldHitUnroll || newHitUnroll) {
        // The inductive proof has no aliasing of its own: only the unaliased run takes it.
        auto indRes = aliased ? FunctionEquivResult{}
                              : compareIlLoopFunctionPairInductive(
                                    oldMod, oldFn, newMod, newFn, strictJs32Bitwise, domainMin, domainMax);
        if (indRes.status != EquivStatus::Unknown) {
            return indRes;
        }
        if (!oldOk) {
            res.status = EquivStatus::Unknown;
            res.detail = "old function not symbolically decidable: " + oldReason;
            return res;
        }
        if (!newOk) {
            res.status = EquivStatus::Unknown;
            res.detail = "new function not symbolically decidable: " + newReason;
            return res;
        }
    }

    ProofBounds combinedBounds;
    combinedBounds.maxLoopIterations = std::max(oldBounds.maxLoopIterations, newBounds.maxLoopIterations);
    if (oldBounds.maxLoopIterations > 0 && newBounds.maxLoopIterations > 0) {
        combinedBounds.maxLoopIterations = std::min(oldBounds.maxLoopIterations, newBounds.maxLoopIterations);
    }
    combinedBounds.maxArrayLength = std::max(oldBounds.maxArrayLength, newBounds.maxArrayLength);
    combinedBounds.maxStringLength = std::max(oldBounds.maxStringLength, newBounds.maxStringLength);
    if (heapTable.usedBoundedArrayLen() && combinedBounds.maxArrayLength == 0) {
        combinedBounds.maxArrayLength = static_cast<uint32_t>(kMaxBoundedSeqLen);
    }
    if (heapTable.usedBoundedStringLen() && combinedBounds.maxStringLength == 0) {
        combinedBounds.maxStringLength = static_cast<uint32_t>(kMaxBoundedSeqLen);
    }
    if ((oldHitUnroll || newHitUnroll) && combinedBounds.maxLoopIterations == 0) {
        combinedBounds.maxLoopIterations = 8;
    }
    const bool isBounded = oldHitUnroll || newHitUnroll || combinedBounds.hasBounds();

    BVNodeId zero1 = ctx.make_const(0, 1);
    BVNodeId oExc = (oldExceededNode != 0) ? oldExceededNode : zero1;
    BVNodeId nExc = (newExceededNode != 0) ? newExceededNode : zero1;
    BVNodeId neitherExceeded = ctx.make_unary(BVOp::Not, ctx.make_binary(BVOp::Or, oExc, nExc));

    auto applyDomainConstraints = [&](BVNodeId cond) {
        BVNodeId seqCond = heapTable.buildBoundedSeqConstraintCond();
        if (seqCond != 0) {
            cond = ctx.make_binary(BVOp::And, cond, seqCond);
        }
        if (domainMin > INT32_MIN || domainMax < INT32_MAX) {
            BVNodeId minNode = ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMin)), 64);
            BVNodeId maxNode = ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMax)), 64);
            auto constrainNode = [&](BVNodeId n) {
                if (domainMin > INT32_MIN) {
                    cond = ctx.make_binary(BVOp::And, cond, ctx.make_binary(BVOp::Sge, n, minNode));
                }
                if (domainMax < INT32_MAX) {
                    cond = ctx.make_binary(BVOp::And, cond, ctx.make_binary(BVOp::Sle, n, maxNode));
                }
            };
            for (BVNodeId arg : argNodes) constrainNode(arg);
            for (size_t i = 0; i < heapTable.varNodes().size(); ++i) {
                const std::string& vp = heapTable.varPaths()[i];
                if (heapTable.isBoundedLenPath(vp) || heapTable.isCharCodePath(vp)) continue;
                constrainNode(heapTable.varNodes()[i]);
            }
        }
        return cond;
    };

    auto finalizeNoCounterexample = [&](std::string unbDetail) -> FunctionEquivResult {
        if (!isBounded) {
            res.status = EquivStatus::Equivalent;
            res.detail = std::move(unbDetail);
            return res;
        }
        if (oExc != nExc) {
            BVNodeId excDiff = applyDomainConstraints(ctx.make_binary(BVOp::Ne, oExc, nExc));
            SolveOutcome excSat = brass::verify::solve_nonzero(ctx, excDiff);
            if (excSat.status == SolveOutcome::Sat) {
                const size_t totalVars = numParams + heapTable.varNodes().size();
                std::vector<uint64_t> candModel = excSat.model;
                if (candModel.size() < totalVars) candModel.resize(totalVars, 0);
                if (floatMode) {
                    minimizeFloatCounterexampleModel(ctx, excDiff, totalVars, candModel);
                } else {
                    minimizeCounterexampleModel(ctx, excDiff, totalVars, domainMin, domainMax, candModel);
                }
                std::vector<std::string> candNames = res.paramNames;
                std::vector<int64_t> candArgs(numParams, 0);
                for (uint32_t i = 0; i < numParams; ++i) {
                    candArgs[i] = floatMode ? static_cast<int64_t>(candModel[i])
                                            : static_cast<int64_t>(static_cast<int32_t>(candModel[i]));
                }
                for (size_t i = 0; i < heapTable.varNodes().size(); ++i) {
                    candNames.push_back(heapTable.varPaths()[i]);
                    candArgs.push_back(floatMode ? static_cast<int64_t>(candModel[numParams + i])
                                                 : static_cast<int64_t>(static_cast<int32_t>(candModel[numParams + i])));
                }
                InterpResult oRun = runIlFunctionConcrete(oldMod, oldFn, candNames, candArgs, 50000, floatMode);
                InterpResult nRun = runIlFunctionConcrete(newMod, newFn, candNames, candArgs, 50000, floatMode);
                int64_t oVal = 0, nVal = 0;
                if (oRun.completed && nRun.completed && concreteResultsDiverge(oRun, nRun, &oVal, &nVal)) {
                    res.status = EquivStatus::Counterexample;
                    res.paramNames = std::move(candNames);
                    res.counterexampleArgs = std::move(candArgs);
                    res.oldReturnValue = oVal;
                    res.newReturnValue = nVal;
                    res.oldThrows = oRun.threw;
                    res.newThrows = nRun.threw;
                    res.detail = "counterexample found where loop trip count or return value diverges";
                    return res;
                }
            }
        }
        BVNodeId inBoundsCond = applyDomainConstraints(neitherExceeded);
        if (brass::verify::solve_nonzero(ctx, inBoundsCond).status != SolveOutcome::Sat) {
            res.status = EquivStatus::Unknown;
            res.detail = "loop minimum trip count exceeds bounded unroll limit";
            return res;
        }
        res.status = EquivStatus::Bounded;
        res.bounds = combinedBounds;
        res.detail = "proven equivalent for all inputs up to stated bounds";
        return res;
    };

    std::vector<std::string> checkedHeapPaths;
    BVNodeId heapMismatch = SymbolicHeapState::buildHeapMismatchCond(
        heapTable, oldFinalHeap, newFinalHeap, &checkedHeapPaths);

    if (oldRetNode == newRetNode && oldKind == newKind && heapMismatch == 0 &&
        oldThrewNode == newThrewNode) {
        return finalizeNoCounterexample("proven equivalent by structural BV hash-consing");
    }

    BVNodeId valMismatch = 0;
    if (oldRetNode != newRetNode) {
        if (floatMode) {
            BVNodeId oldNaN = ctx.make_binary(BVOp::FNe, oldRetNode, oldRetNode, 1);
            BVNodeId newNaN = ctx.make_binary(BVOp::FNe, newRetNode, newRetNode, 1);
            BVNodeId bothNaN = ctx.make_binary(BVOp::And, oldNaN, newNaN, 1);
            BVNodeId bitEq = ctx.make_binary(BVOp::Eq, oldRetNode, newRetNode, 1);
            valMismatch = ctx.make_unary(BVOp::Not, ctx.make_binary(BVOp::Or, bothNaN, bitEq, 1), 1);
        } else {
            valMismatch = ctx.make_unary(BVOp::Not, ctx.make_binary(BVOp::Eq, oldRetNode, newRetNode));
        }
    }
    // `true`, `1` and `undefined` / `0` share bit-vectors; results of
    // different kinds differ in JS (`===`, typeof) all the same.
    if (oldKind != newKind) {
        BVNodeId kindMismatch = ctx.make_binary(BVOp::Ne, oldKind, newKind, 1);
        valMismatch = (valMismatch == 0) ? kindMismatch : ctx.make_binary(BVOp::Or, valMismatch, kindMismatch, 1);
    }
    if (heapMismatch != 0) {
        valMismatch = (valMismatch == 0) ? heapMismatch : ctx.make_binary(BVOp::Or, valMismatch, heapMismatch);
    }

    BVNodeId threwDiff = (oldThrewNode != newThrewNode)
                             ? ctx.make_binary(BVOp::Ne, oldThrewNode, newThrewNode) : 0;
    BVNodeId neitherThrew = ctx.make_unary(BVOp::Not, ctx.make_binary(BVOp::Or, oldThrewNode, newThrewNode));
    BVNodeId badCond = (valMismatch != 0) ? ctx.make_binary(BVOp::And, neitherThrew, valMismatch) : 0;
    if (threwDiff != 0) {
        badCond = (badCond == 0) ? threwDiff : ctx.make_binary(BVOp::Or, threwDiff, badCond);
    }
    if (isBounded) {
        badCond = ctx.make_binary(BVOp::And, badCond, neitherExceeded);
    }

    BVNodeId aliasCongruence = heapTable.buildAliasCongruenceCond();
    if (aliasCongruence != 0) {
        badCond = ctx.make_binary(BVOp::And, badCond, aliasCongruence);
    }
    badCond = applyDomainConstraints(badCond);

    SolveOutcome satRes = brass::verify::solve_nonzero(ctx, badCond);

    if (satRes.status == SolveOutcome::Unsat) {
        return finalizeNoCounterexample(
            "proven equivalent across all symbolic inputs and post-states via CDCL bit-blasting");
    }

    if (satRes.status == SolveOutcome::Sat) {
        if (brass::verify::cone_has_arrays_or_uf(ctx, badCond)) {
            res.status = EquivStatus::Unknown;
            res.detail = "unproven under abstract array/UF theory";
            return res;
        }
        res.status = EquivStatus::Counterexample;
        const size_t totalVars = numParams + heapTable.varNodes().size();
        std::vector<uint64_t> bestModel = satRes.model;
        if (bestModel.size() < totalVars) bestModel.resize(totalVars, 0);
        if (floatMode) {
            minimizeFloatCounterexampleModel(ctx, badCond, totalVars, bestModel);
        } else {
            minimizeCounterexampleModel(ctx, badCond, totalVars, domainMin, domainMax, bestModel);
            for (size_t i = 0; i < totalVars; ++i) {
                int32_t signed32 = static_cast<int32_t>(static_cast<uint32_t>(bestModel[i]));
                bestModel[i] = static_cast<uint64_t>(static_cast<uint32_t>(signed32));
            }
        }
        res.counterexampleArgs.resize(numParams, 0);
        for (uint32_t i = 0; i < numParams; ++i) {
            res.counterexampleArgs[i] = floatMode
                ? static_cast<int64_t>(bestModel[i])
                : static_cast<int64_t>(static_cast<int32_t>(bestModel[i]));
        }
        if (!heapTable.varNodes().empty()) {
            for (size_t i = 0; i < heapTable.varNodes().size(); ++i) {
                res.paramNames.push_back(heapTable.varPaths()[i]);
                res.counterexampleArgs.push_back(
                    floatMode ? static_cast<int64_t>(bestModel[numParams + i])
                              : static_cast<int64_t>(static_cast<int32_t>(bestModel[numParams + i])));
            }
        }
        int64_t oldRet = static_cast<int64_t>(ctx.eval_concrete(oldRetNode, bestModel));
        int64_t newRet = static_cast<int64_t>(ctx.eval_concrete(newRetNode, bestModel));
        if (oldRet == newRet && !checkedHeapPaths.empty()) {
            for (const std::string& p : checkedHeapPaths) {
                int64_t ov = static_cast<int64_t>(
                    ctx.eval_concrete(oldFinalHeap.getFinalValue(heapTable, p), bestModel));
                int64_t nv = static_cast<int64_t>(
                    ctx.eval_concrete(newFinalHeap.getFinalValue(heapTable, p), bestModel));
                if (ov != nv) {
                    oldRet = ov;
                    newRet = nv;
                    res.detail = "counterexample found where post-state property `" + p + "` diverges";
                    break;
                }
            }
        }
        res.oldReturnValue = oldRet;
        res.newReturnValue = newRet;
        res.oldThrows = (ctx.eval_concrete(oldThrewNode, bestModel) != 0);
        res.newThrows = (ctx.eval_concrete(newThrewNode, bestModel) != 0);
        if (res.detail.empty() && oldKind != newKind) {
            uint64_t ok = ctx.eval_concrete(oldKind, bestModel);
            uint64_t nk = ctx.eval_concrete(newKind, bestModel);
            auto kindName = [](uint64_t k) {
                return k == 1 ? "a boolean" : k == 2 ? "undefined or null" : "a number";
            };
            if (ok != nk) {
                res.detail = std::string("counterexample found where the old function returns ") + kindName(ok) +
                             " and the new one " + kindName(nk);
            }
        }
        if (res.detail.empty()) {
            res.detail = "counterexample found where old and new return values diverge";
        }
        verifyCounterexampleWithReplay(oldMod, oldFn, newMod, newFn, res, floatMode, argRootPaths);
        return res;
    }

    res.status = EquivStatus::Unknown;
    res.detail = "solver returned UNKNOWN (unsupported non-linear op or resource bound)";
    return res;
}

// The object roots of fn: its receiver (kReceiverRoot) when it reads `this`,
// and each source parameter that reaches, through block arguments, an object
// operand (a property or element read or write) or a call's argument (the
// callee may read or write its fields).
constexpr int32_t kReceiverRoot = -1;

void collectObjectRoots(const il::Function& fn, std::set<int32_t>& roots) {
    using il::Op;
    std::unordered_map<il::ValueId, std::set<int32_t>> origin;
    const uint32_t firstSrc = static_cast<uint32_t>(fn.firstSourceParam());
    if (fn.needsThis && !fn.params.empty()) {
        origin[static_cast<il::ValueId>(fn.needsEnv ? 1 : 0)].insert(kReceiverRoot);
    }
    for (uint32_t i = firstSrc; i < fn.params.size(); ++i) {
        origin[static_cast<il::ValueId>(i)].insert(static_cast<int32_t>(i - firstSrc));
    }
    std::unordered_map<il::BlockId, const il::Block*> byId;
    for (const auto& b : fn.blocks) byId[b.id] = &b;
    auto flow = [&](const il::BlockTarget& t, bool& changed) {
        auto it = byId.find(t.block);
        if (it == byId.end()) return;
        const auto& params = it->second->params;
        for (size_t k = 0; k < t.args.size() && k < params.size(); ++k) {
            auto src = origin.find(t.args[k]);
            if (src == origin.end()) continue;
            auto& dst = origin[params[k].id];
            const size_t before = dst.size();
            dst.insert(src->second.begin(), src->second.end());
            changed = changed || dst.size() != before;
        }
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (const auto& b : fn.blocks) {
            for (const auto& inst : b.instructions) {
                if (inst.target.block != il::kNoBlock) flow(inst.target, changed);
                if (inst.elseTarget.block != il::kNoBlock) flow(inst.elseTarget, changed);
            }
        }
    }
    auto use = [&](il::ValueId v) {
        auto it = origin.find(v);
        if (it != origin.end()) roots.insert(it->second.begin(), it->second.end());
    };
    for (const auto& b : fn.blocks) {
        for (const auto& inst : b.instructions) {
            if (inst.operands.empty()) continue;
            switch (inst.op) {
                case Op::PropGet:
                case Op::PropSet:
                case Op::ElemGet:
                case Op::ElemSet:
                    use(inst.operands[0]);
                    break;
                case Op::Call:
                case Op::DynamicCall:
                case Op::MethodCall:
                case Op::SuperCall:
                    for (il::ValueId v : inst.operands) use(v);
                    break;
                default:
                    break;
            }
        }
    }
}

}  // namespace

// Each way the object roots of the pair (the receiver and the parameters
// used as objects) can be one object is compared: a write through one root is
// seen through every root it aliases. The pair is equivalent when every
// aliasing is; the first aliasing with a counterexample, or that cannot be
// decided, is the answer.
FunctionEquivResult compareIlFunctionPair(const il::Module& oldMod,
                                          const il::Function& oldFn,
                                          const il::Module& newMod,
                                          const il::Function& newFn,
                                          bool strictJs32Bitwise,
                                          int32_t domainMin,
                                          int32_t domainMax) {
    FunctionEquivResult base = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                          domainMin, domainMax, nullptr);
    if (base.status != EquivStatus::Equivalent && base.status != EquivStatus::ProvenEquivalent &&
        base.status != EquivStatus::Bounded) {
        return base;
    }
    std::set<int32_t> rootSet;
    collectObjectRoots(oldFn, rootSet);
    collectObjectRoots(newFn, rootSet);
    const std::vector<int32_t> roots(rootSet.begin(), rootSet.end());
    if (roots.size() < 2) return base;
    constexpr size_t kMaxRoots = 5;   // 52 aliasings
    auto rootName = [&](int32_t r) {
        if (r == kReceiverRoot) return std::string("this");
        return static_cast<size_t>(r) < base.paramNames.size() ? base.paramNames[r] : "arg_" + std::to_string(r);
    };
    if (roots.size() > kMaxRoots) {
        base.status = EquivStatus::Unknown;
        base.detail = "equivalent with no two of its " + std::to_string(roots.size()) +
                      " objects the same; their aliasing (more than " + std::to_string(kMaxRoots) +
                      ") is not checked";
        return base;
    }
    size_t numSrc = 0;
    for (int32_t r : roots) {
        if (r >= 0) numSrc = std::max(numSrc, static_cast<size_t>(r) + 1);
    }
    // Restricted growth strings, all together (all 0) to all apart (0, 1, 2,
    // ...): block[i] is root i's group, at most one past block[0..i-1]'s largest.
    const size_t k = roots.size();
    std::vector<size_t> block(k, 0);
    bool anyBounded = base.status == EquivStatus::Bounded;
    auto advance = [&]() {
        for (size_t i = k; i-- > 1;) {
            size_t mx = 0;
            for (size_t j = 0; j < i; ++j) mx = std::max(mx, block[j]);
            if (block[i] <= mx) {
                ++block[i];
                for (size_t j = i + 1; j < k; ++j) block[j] = 0;
                return true;
            }
        }
        return false;
    };
    for (bool more = true; more; more = advance()) {
        // All apart was `base`.
        std::set<size_t> distinct(block.begin(), block.end());
        if (distinct.size() == k) continue;

        std::vector<std::string> paths(numSrc);
        std::string together;
        for (size_t g : distinct) {
            std::vector<int32_t> members;
            for (size_t m = 0; m < k; ++m) {
                if (block[m] == g) members.push_back(roots[m]);
            }
            if (members.size() < 2) continue;
            // The group's root: the receiver if it is in it, else its first parameter.
            const int32_t rep = members[0];
            const std::string repPath = rep == kReceiverRoot ? "this" : "arg_" + std::to_string(rep);
            for (int32_t m : members) {
                if (m >= 0 && m != rep) paths[m] = repPath;
            }
            if (!together.empty()) together += "; ";
            for (size_t m = 0; m < members.size(); ++m) {
                together += (m ? " and " : "") + rootName(members[m]);
            }
        }
        FunctionEquivResult r = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                           domainMin, domainMax, &paths);
        if (r.status == EquivStatus::Bounded) {
            anyBounded = true;
            continue;
        }
        if (r.status == EquivStatus::Equivalent || r.status == EquivStatus::ProvenEquivalent) continue;
        r.detail = "with " + together + " the same object: " + r.detail;
        if (r.status == EquivStatus::Counterexample) {
            r.sameObjectAs.assign(numSrc, std::string());
            for (size_t j = 0; j < numSrc; ++j) {
                if (paths[j].empty()) continue;
                r.sameObjectAs[j] = paths[j] == "this" ? "this" : rootName(std::stoi(paths[j].substr(4)));
            }
        }
        return r;
    }
    if (anyBounded && base.status != EquivStatus::Bounded) {
        base.status = EquivStatus::Bounded;
    }
    base.detail += " (each aliasing of " + std::to_string(k) + " objects checked)";
    return base;
}

ProveEquivReport proveModuleEquiv(const il::Module& oldMod,
                                  const il::Module& newMod,
                                  const std::string& fnFilter) {
    ProveEquivReport report;

    if (!fnFilter.empty()) {
        const il::Function* oldFn = nullptr;
        const il::Function* newFn = nullptr;
        for (const auto& f : oldMod.functions) {
            if (!f.isExternal && functionMatchesName(f, fnFilter)) {
                oldFn = &f;
                break;
            }
        }
        for (const auto& f : newMod.functions) {
            if (!f.isExternal && functionMatchesName(f, fnFilter)) {
                newFn = &f;
                break;
            }
        }
        if (!oldFn || !newFn) {
            FunctionEquivResult missing;
            missing.name = fnFilter;
            missing.status = EquivStatus::Unknown;
            missing.detail = !oldFn ? "function not found in old module"
                                    : "function not found in new module";
            report.functions.push_back(std::move(missing));
            return report;
        }
        report.functions.push_back(compareIlFunctionPair(oldMod, *oldFn, newMod, *newFn));
        return report;
    }

    for (const auto& oldFn : oldMod.functions) {
        if (oldFn.isExternal || oldFn.isEntryPoint || oldFn.name == "main") continue;
        const std::string& oldKey = effectiveFnName(oldFn);
        const il::Function* matchedNew = nullptr;
        for (const auto& newFn : newMod.functions) {
            if (newFn.isExternal || newFn.isEntryPoint || newFn.name == "main") continue;
            if (effectiveFnName(newFn) == oldKey ||
                functionMatchesName(newFn, oldKey) ||
                functionMatchesName(oldFn, effectiveFnName(newFn))) {
                matchedNew = &newFn;
                break;
            }
        }
        if (matchedNew) {
            report.functions.push_back(compareIlFunctionPair(oldMod, oldFn, newMod, *matchedNew));
        }
    }

    if (report.functions.empty()) {
        const il::Function* oldMain = nullptr;
        const il::Function* newMain = nullptr;
        for (const auto& f : oldMod.functions) {
            if (f.isEntryPoint || f.name == "main") { oldMain = &f; break; }
        }
        for (const auto& f : newMod.functions) {
            if (f.isEntryPoint || f.name == "main") { newMain = &f; break; }
        }
        if (oldMain && newMain) {
            report.functions.push_back(compareIlFunctionPair(oldMod, *oldMain, newMod, *newMain));
        }
    }

    return report;
}

ProveEquivReport proveSourceEquiv(std::string_view oldSrc,
                                  std::string_view newSrc,
                                  const std::string& fnFilter,
                                  std::string* errorOut) {
    il::Module oldMod;
    il::Module newMod;
    if (!lowerSingleSourceForEquiv(oldSrc, "old.js", oldMod, errorOut)) {
        return {};
    }
    if (!lowerSingleSourceForEquiv(newSrc, "new.js", newMod, errorOut)) {
        return {};
    }
    return proveModuleEquiv(oldMod, newMod, fnFilter);
}

EquivReport proveSourceEquivalent(std::string_view oldSrc, std::string_view newSrc,
                                  std::string_view fnFilter, int32_t domainMin,
                                  int32_t domainMax, std::string* errorOut) {
    EquivReport rep;
    rep.domainMin = domainMin;
    rep.domainMax = domainMax;
    il::Module oldMod, newMod;
    if (!lowerSingleSourceForEquiv(oldSrc, "old.js", oldMod, errorOut) ||
        !lowerSingleSourceForEquiv(newSrc, "new.js", newMod, errorOut)) {
        rep.status = EquivStatus::Unknown;
        rep.detail = errorOut ? *errorOut : "failed to lower source";
        return rep;
    }
    // Two functions from two closures: a free name in either stands for a
    // value neither proof can see, so an answer about it would be about
    // some other program.
    for (const il::Module* m : {&oldMod, &newMod}) {
        std::string freeVar = freeVariableReason(*m);
        if (!freeVar.empty()) {
            rep.status = EquivStatus::Unknown;
            rep.detail = std::move(freeVar);
            return rep;
        }
    }

    auto populateReportFromFnResult = [&](FunctionEquivResult fnRes) {
        rep.status = fnRes.status;
        rep.fnName = fnRes.name;
        rep.detail = fnRes.detail;
        rep.bounds = fnRes.bounds;
        if (!fnRes.counterexampleArgs.empty()) {
            rep.counterexampleInput = fnRes.counterexampleArgs[0];
            rep.counterexampleArgs = fnRes.counterexampleArgs;
        }
        rep.expectedOutput = fnRes.oldReturnValue;
        rep.actualOutput = fnRes.newReturnValue;
        rep.floatValues = fnRes.floatValues;
        rep.functions.push_back(std::move(fnRes));
    };

    if (!fnFilter.empty()) {
        const il::Function* oldFn = nullptr;
        const il::Function* newFn = nullptr;
        for (const auto& f : oldMod.functions) {
            if (!f.isExternal && !f.isEntryPoint && f.name != "main" && functionMatchesName(f, fnFilter)) {
                oldFn = &f;
                break;
            }
        }
        for (const auto& f : newMod.functions) {
            if (!f.isExternal && !f.isEntryPoint && f.name != "main" && functionMatchesName(f, fnFilter)) {
                newFn = &f;
                break;
            }
        }
        if (!oldFn || !newFn) {
            rep.status = EquivStatus::Unknown;
            rep.detail = "target function not found";
            return rep;
        }
        populateReportFromFnResult(
            compareIlFunctionPair(oldMod, *oldFn, newMod, *newFn, true, domainMin, domainMax));
        return rep;
    }

    // Collect all matched non-entry functions/methods.
    struct FnPair {
        const il::Function* oldFn = nullptr;
        const il::Function* newFn = nullptr;
        bool modified = false;
    };
    std::vector<FnPair> allPairs;
    for (const auto& oldFn : oldMod.functions) {
        if (oldFn.isExternal || oldFn.isEntryPoint || oldFn.name == "main") continue;
        const std::string& oldKey = effectiveFnName(oldFn);
        for (const auto& newFn : newMod.functions) {
            if (newFn.isExternal || newFn.isEntryPoint || newFn.name == "main") continue;
            if (effectiveFnName(newFn) == oldKey ||
                functionMatchesName(newFn, oldKey) ||
                functionMatchesName(oldFn, effectiveFnName(newFn))) {
                bool same = ilFunctionsIdentical(oldMod, oldFn, newMod, newFn);
                allPairs.push_back({&oldFn, &newFn, !same});
                break;
            }
        }
    }
    if (allPairs.empty()) {
        const il::Function* oldFn = nullptr;
        const il::Function* newFn = nullptr;
        for (const auto& f : oldMod.functions) {
            if (!f.isExternal && !f.isEntryPoint && f.name != "main") { oldFn = &f; break; }
        }
        for (const auto& f : newMod.functions) {
            if (!f.isExternal && !f.isEntryPoint && f.name != "main") { newFn = &f; break; }
        }
        if (!oldFn || !newFn) {
            rep.status = EquivStatus::Unknown;
            rep.detail = "target function not found";
            return rep;
        }
        allPairs.push_back({oldFn, newFn, true});
    }

    std::vector<FnPair> targetPairs;
    for (const auto& p : allPairs) {
        if (p.modified) targetPairs.push_back(p);
    }
    if (targetPairs.empty()) {
        // No function changed at IL level: prefer methods (containing `.`) over synthetic constructors
        for (const auto& p : allPairs) {
            if (effectiveFnName(*p.oldFn).find('.') != std::string::npos) {
                targetPairs.push_back(p);
            }
        }
        if (targetPairs.empty()) targetPairs = allPairs;
    }

    for (const auto& p : targetPairs) {
        FunctionEquivResult fnRes = compareIlFunctionPair(
            oldMod, *p.oldFn, newMod, *p.newFn, true, domainMin, domainMax);
        if (fnRes.status != EquivStatus::Equivalent) {
            populateReportFromFnResult(std::move(fnRes));
            return rep;
        }
        if (rep.functions.empty()) {
            rep.status = fnRes.status;
            rep.fnName = fnRes.name;
            rep.detail = fnRes.detail;
        }
        rep.functions.push_back(std::move(fnRes));
    }
    return rep;
}

EquivReport proveRoundTripSource(std::string_view source, std::string_view encodeFnName,
                                 std::string_view decodeFnName, int32_t domainMin,
                                 int32_t domainMax, std::string* errorOut) {
    using brass::verify::BVContext;
    using brass::verify::BVNodeId;
    using brass::verify::BVOp;
    using brass::verify::SolveOutcome;

    EquivReport rep;
    rep.fnName = std::string(decodeFnName) + "(" + std::string(encodeFnName) + "(x))";
    rep.domainMin = domainMin;
    rep.domainMax = domainMax;
    il::Module mod;
    if (!lowerSingleSourceForEquiv(source, "roundtrip.js", mod, errorOut)) {
        rep.status = EquivStatus::Unknown;
        rep.detail = errorOut ? *errorOut : "failed to lower source";
        return rep;
    }
    if (std::string freeVar = freeVariableReason(mod); !freeVar.empty()) {
        rep.status = EquivStatus::Unknown;
        rep.detail = std::move(freeVar);
        return rep;
    }
    const il::Function* encFn = nullptr;
    const il::Function* decFn = nullptr;
    for (const auto& f : mod.functions) {
        if (f.isExternal) continue;
        if (!encFn && functionMatchesName(f, encodeFnName)) encFn = &f;
        if (!decFn && functionMatchesName(f, decodeFnName)) decFn = &f;
    }
    if (!encFn || !decFn) {
        rep.status = EquivStatus::Unknown;
        rep.detail = !encFn ? "encode function not found" : "decode function not found";
        return rep;
    }
    BVContext ctx;
    BVNodeId raw32 = ctx.make_var("x", 32);
    BVNodeId xNode = ctx.make_sext(raw32, 32);
    SymbolicHeapTable heapTable(ctx);
    heapTable.setDomainBounds(domainMin, domainMax);
    BVNodeId encRet = 0, decRet = 0;
    BVNodeId encThrew = 0, decThrew = 0;
    std::string reason;
    if (!evalIlFunctionSymbolic(ctx, mod, *encFn, {xNode}, true, &encRet, &reason, &heapTable, nullptr, nullptr, &encThrew)) {
        rep.status = EquivStatus::Unknown;
        rep.detail = "encode function not symbolically decidable: " + reason;
        return rep;
    }
    if (!evalIlFunctionSymbolic(ctx, mod, *decFn, {encRet}, true, &decRet, &reason, &heapTable, nullptr, nullptr, &decThrew)) {
        rep.status = EquivStatus::Unknown;
        rep.detail = "decode function not symbolically decidable: " + reason;
        return rep;
    }
    BVNodeId badCond = ctx.make_binary(BVOp::Or, decThrew, ctx.make_binary(BVOp::Ne, decRet, xNode));
    // An x encode throws on is outside its domain; decode throwing on what encode
    // produced is a round-trip failure, so only the encode side is excluded.
    badCond = ctx.make_binary(BVOp::And, badCond, ctx.make_unary(BVOp::Not, encThrew));
    if (domainMin > INT32_MIN) {
        BVNodeId minNode = ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMin)), 64);
        badCond = ctx.make_binary(BVOp::And, badCond, ctx.make_binary(BVOp::Sge, xNode, minNode));
    }
    if (domainMax < INT32_MAX) {
        BVNodeId maxNode = ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMax)), 64);
        badCond = ctx.make_binary(BVOp::And, badCond, ctx.make_binary(BVOp::Sle, xNode, maxNode));
    }
    SolveOutcome satRes = brass::verify::solve_nonzero(ctx, badCond);
    if (satRes.status == SolveOutcome::Unsat) {
        // Excluding the x encode throws on leaves nothing to refute when it
        // throws on every x: the round trip was never run, not proven.
        BVNodeId encOk = ctx.make_unary(BVOp::Not, encThrew);
        if (domainMin > INT32_MIN) {
            encOk = ctx.make_binary(BVOp::And, encOk,
                ctx.make_binary(BVOp::Sge, xNode, ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMin)), 64)));
        }
        if (domainMax < INT32_MAX) {
            encOk = ctx.make_binary(BVOp::And, encOk,
                ctx.make_binary(BVOp::Sle, xNode, ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMax)), 64)));
        }
        if (brass::verify::solve_nonzero(ctx, encOk).status == SolveOutcome::Unsat) {
            rep.status = EquivStatus::Unknown;
            rep.detail = "encode throws on every x in the domain: the round trip is never run";
            FunctionEquivResult fnRes{rep.fnName, {"x"}, EquivStatus::Unknown, {}, 0, 0, rep.detail};
            rep.functions.push_back(std::move(fnRes));
            return rep;
        }
        rep.status = EquivStatus::ProvenEquivalent;
        rep.detail = "proven decode(encode(x)) === x across all symbolic inputs in domain";
        FunctionEquivResult fnRes{rep.fnName, {"x"}, EquivStatus::ProvenEquivalent, {}, 0, 0, rep.detail};
        rep.functions.push_back(std::move(fnRes));
        return rep;
    }
    if (satRes.status == SolveOutcome::Sat) {
        rep.status = EquivStatus::RefutedWithCounterexample;
        std::vector<uint64_t> bestModel = satRes.model.empty() ? std::vector<uint64_t>{0} : satRes.model;
        static constexpr int32_t kBoundaryCandidates[] = {
            0, 1, -1, 2, -2, 63, 64, 127, 128, -128, 255, 256,
            1073741823, 1073741824, -1073741823, -1073741824, INT32_MAX, INT32_MIN
        };
        for (int32_t c : kBoundaryCandidates) {
            if (c < domainMin || c > domainMax) continue;
            std::vector<uint64_t> cand{static_cast<uint64_t>(static_cast<uint32_t>(c))};
            if (ctx.eval_concrete(badCond, cand) != 0) {
                bestModel = std::move(cand);
                break;
            }
        }
        int32_t signed32 = static_cast<int32_t>(static_cast<uint32_t>(bestModel[0]));
        bestModel[0] = static_cast<uint64_t>(static_cast<uint32_t>(signed32));
        rep.counterexampleInput = static_cast<int64_t>(signed32);
        rep.counterexampleArgs = {rep.counterexampleInput};
        rep.expectedOutput = rep.counterexampleInput;
        rep.encodedIntermediate = static_cast<int64_t>(ctx.eval_concrete(encRet, bestModel));
        rep.actualOutput = static_cast<int64_t>(ctx.eval_concrete(decRet, bestModel));
        rep.detail = "refuted round-trip: found input x where decode(encode(x)) !== x";
        FunctionEquivResult fnRes{rep.fnName, {"x"}, EquivStatus::RefutedWithCounterexample,
                                  rep.counterexampleArgs, rep.expectedOutput, rep.actualOutput, rep.detail};
        rep.functions.push_back(std::move(fnRes));
        return rep;
    }
    rep.status = EquivStatus::Unknown;
    rep.detail = "solver returned UNKNOWN on round-trip condition";
    return rep;
}

int runProveEquiv(const std::string& oldPath,
                  const std::string& newPath,
                  const std::string& fnFilter,
                  bool jsonOutput,
                  std::ostream& out,
                  std::ostream& err,
                  const std::vector<modules::ModuleRoot>& moduleRoots,
                  const std::string& importMapPath) {
    il::Module oldMod;
    il::Module newMod;
    std::string errMsg;
    if (!lowerFileToModule(oldPath, moduleRoots, importMapPath, oldMod, errMsg)) {
        err << errMsg;
        return 1;
    }
    if (!lowerFileToModule(newPath, moduleRoots, importMapPath, newMod, errMsg)) {
        err << errMsg;
        return 1;
    }

    ProveEquivReport report = proveModuleEquiv(oldMod, newMod, fnFilter);
    if (report.empty()) {
        err << "error: no matching functions found to compare between " << oldPath << " and " << newPath << "\n";
        return 1;
    }

    if (jsonOutput) {
        out << report.renderJson();
    } else {
        out << report.renderText();
    }

    if (report.hasCounterexample()) return 1;
    if (!report.allEquivalent()) return 2;
    return 0;
}

}  // namespace bronze::check
