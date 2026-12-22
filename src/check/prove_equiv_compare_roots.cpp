#include "check/prove_equiv.h"
#include "check/prove_equiv_heap.h"
#include "check/il_interp.h"
#include "check/prove_equiv_sym.h"
#include "check/big_stack.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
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

#include "check/prove_equiv_detail.h"

namespace bronze::check::equiv_detail {

FunctionEquivResult compareIlFunctionPairRoots(const il::Module& oldMod,
                                               const il::Function& oldFn,
                                               const il::Module& newMod,
                                               const il::Function& newFn,
                                               bool strictJs32Bitwise,
                                               int32_t domainMin,
                                               int32_t domainMax,
                                               const Aliasing* al,
                                               RunObjects* objs,
                                               bool intArgsOverDoubles,
                                               // Parameters that may also be undefined or null.
                                               const std::vector<bool>* kindedParams) {
    const std::vector<std::string>* argRootPaths = al ? &al->argRoot : nullptr;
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

    // intArgsOverDoubles: integer arguments (in the domain) computed with as
    // doubles, as JS does, where an integer result could pass 2^53.
    const bool floatMode = intArgsOverDoubles ||
                           ((domainMin == INT32_MIN && domainMax == INT32_MAX) &&
                            (functionRequiresFloatMode(oldMod, oldFn) || functionRequiresFloatMode(newMod, newFn)));
    res.floatValues = floatMode;

    BVContext ctx;
    std::vector<BVNodeId> argNodes;
    std::vector<BVNodeId> argInts;  // intArgsOverDoubles: each argument's integer
    argNodes.reserve(numParams);
    for (uint32_t i = 0; i < numParams; ++i) {
        if (intArgsOverDoubles) {
            BVNodeId asInt = ctx.make_sext(ctx.make_var("arg_" + std::to_string(i), 32), 32);
            argInts.push_back(asInt);
            argNodes.push_back(ctx.make_unary(BVOp::SiToFp, asInt, 64));
        } else if (floatMode) {
            argNodes.push_back(ctx.make_var("arg_" + std::to_string(i), 64, true));
        } else {
            BVNodeId raw32 = ctx.make_var("arg_" + std::to_string(i), 32);
            argNodes.push_back(ctx.make_sext(raw32, 32));
        }
    }
    // A parameter that may be undefined or null has a kind of its own, the
    // variables after the arguments' (the fields' come after them): null's
    // value is 0, as arithmetic takes it, and undefined's NaN over doubles.
    // As integers undefined's value is any int32, so only a counterexample
    // the replay (given undefined) confirms is taken from such a run.
    const std::vector<BVNodeId> argValueNodes = argNodes;
    std::vector<BVNodeId> argKindNodes;
    std::vector<size_t> kindVarOf(numParams, SIZE_MAX);
    BVNodeId kindsAllowed = 0;
    if (kindedParams) {
        argKindNodes.assign(numParams, ctx.make_const(kKindNumber, kKindWidth));
        for (uint32_t i = 0; i < numParams && i < kindedParams->size(); ++i) {
            if (!(*kindedParams)[i]) continue;
            kindVarOf[i] = ctx.vars().size();
            const BVNodeId k = ctx.make_var("kind_" + std::to_string(i), kKindWidth);
            argKindNodes[i] = k;
            const BVNodeId notBool = ctx.make_binary(BVOp::Ne, k, ctx.make_const(kKindBool, kKindWidth), 1);
            kindsAllowed = kindsAllowed == 0 ? notBool : ctx.make_binary(BVOp::And, kindsAllowed, notBool, 1);
            const BVNodeId isNull = ctx.make_binary(BVOp::Eq, k, ctx.make_const(kKindNull, kKindWidth), 1);
            BVNodeId v = ctx.make_ite(isNull, ctx.make_const(0, 64), argNodes[i]);   // +0 either way
            if (floatMode) {
                const BVNodeId isUndef = ctx.make_binary(BVOp::Eq, k, ctx.make_const(kKindNullish, kKindWidth), 1);
                v = ctx.make_ite(isUndef, ctx.make_const(0x7FF8000000000000ULL, 64), v);
            }
            argNodes[i] = v;
        }
    }
    const size_t heapBase = ctx.vars().size();

    SymbolicHeapTable heapTable(ctx, floatMode);
    heapTable.setDomainBounds(domainMin, domainMax);
    heapTable.setAllowUfCalls(true);
    heapTable.setOpaqueCalls(true);
    heapTable.addModuleNames(oldMod);
    heapTable.addModuleNames(newMod);
    heapTable.setPreferStringSeq(functionUsesStringOps(oldMod, oldFn) || functionUsesStringOps(newMod, newFn));
    {
        std::set<std::string> keys;
        nullTestedFieldKeys(oldMod, keys);
        nullTestedFieldKeys(newMod, keys);
        heapTable.setNullTestedKeys(std::move(keys));
    }
    // A parameter that is one object with others has that object's token as
    // its value (so === sees them as one); it is not an int32 of the domain.
    std::vector<bool> argIsObject(numParams, false);
    if (al) {
        for (uint32_t i = 0; i < numParams && i < al->argToken.size(); ++i) {
            if (al->argToken[i].empty()) continue;
            argNodes[i] = heapTable.getObjectToken(al->argToken[i]);
            argIsObject[i] = true;
        }
    }
    const std::map<std::string, std::string>* seeds = al ? &al->seeds : nullptr;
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
    BVNodeId oldUndefUse = 0;
    BVNodeId newUndefUse = 0;
    bool oldOk = false;
    bool newOk = false;
    // Each run reads the roots it learns are strings or arrays as such; one
    // learned in the new run that the old did not know is read again in
    // both, so the versions are read alike.
    for (int pass = 0; pass < 3; ++pass) {
        const size_t known = heapTable.learnedRoots();
        oldReason.clear();
        newReason.clear();
        oldOk = evalIlFunctionSymbolic(ctx, oldMod, oldFn, argNodes, strictJs32Bitwise,
                                       &oldRetNode, &oldReason, &heapTable, &oldFinalHeap,
                                       &oldHitUnroll, &oldThrewNode, &oldExceededNode, &oldBounds,
                                       &oldKind, argRootPaths, seeds, kindedParams ? &argKindNodes : nullptr,
                                       &oldUndefUse);
        newOk = evalIlFunctionSymbolic(ctx, newMod, newFn, argNodes, strictJs32Bitwise,
                                       &newRetNode, &newReason, &heapTable, &newFinalHeap,
                                       &newHitUnroll, &newThrewNode, &newExceededNode, &newBounds,
                                       &newKind, argRootPaths, seeds, kindedParams ? &argKindNodes : nullptr,
                                       &newUndefUse);
        if (!oldOk || !newOk || heapTable.learnedRoots() == known) break;
    }
    if (t_functionValues) {
        for (BVNodeId r : {oldRetNode, newRetNode, oldFinalHeap.world, newFinalHeap.world}) {
            collectFunctionValues(ctx, r, *t_functionValues);
        }
        for (const SymbolicHeapState* h : {&oldFinalHeap, &newFinalHeap}) {
            // What the function left (a throw's too: leftHeap), not what
            // module init put there and it left alone.
            for (const auto& [key, v] : h->writes) {
                if (h->initWrites) {
                    auto it = h->initWrites->find(key);
                    if (it != h->initWrites->end() && it->second == v) continue;
                }
                collectFunctionValues(ctx, v, *t_functionValues);
            }
        }
    }
    if (objs) {
        objs->receivers = heapTable.receivers();
        objs->written = heapTable.written();
        objs->compared = heapTable.compared();
        // Every write either version leaves (a builtin's too: push, fill)
        // is to a field of an object it used.
        for (const SymbolicHeapState* h : {&oldFinalHeap, &newFinalHeap}) {
            for (const auto& [key, v] : h->writes) {
                (void)v;
                const size_t dot = key.rfind('.');
                if (dot == std::string::npos || dot == 0) continue;
                // A field that holds another object is that object (its
                // copied keys are reached through the alias).
                const std::string obj = h->resolveObjPath(key.substr(0, dot));
                objs->written.insert(obj);
                objs->receivers.insert(obj);
            }
        }
        for (const std::string& r : objs->receivers) {
            if (heapTable.isStringRoot(r) || oldFinalHeap.isStringPath(r) || newFinalHeap.isStringPath(r)) {
                objs->strings.insert(r);
            }
        }
    }

    // An integer that may pass 2^53 is no longer exact as an int64: compare
    // over doubles instead, with the arguments still integers in the domain.
    // Not where a string made may reach a `+` not typed a number: an encoding
    // of one there unmarked would be a double, and a large one absorbs what
    // is added (stringsMayMeetPlus).
    if (!floatMode && ((!oldOk && oldReason.find("2^53") != std::string::npos) ||
                       (!newOk && newReason.find("2^53") != std::string::npos)) &&
        !stringsMayMeetPlus(oldMod, oldFn) && !stringsMayMeetPlus(newMod, newFn)) {
        FunctionEquivResult r = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                           domainMin, domainMax, al, objs, true, kindedParams);
        if (r.status == EquivStatus::Equivalent || r.status == EquivStatus::Bounded) {
            r.detail += " (computed as doubles, as JS does: past 2^53 an integer is rounded)";
        }
        return r;
    }
    // Module init stopped on a number only a double holds (a fraction): what
    // it left is each version's own over integers. Compared as doubles, with
    // the arguments still integers in the domain, as the 2^53 retry is.
    if (!floatMode && heapTable.initNeedsFloat() && !stringsMayMeetPlus(oldMod, oldFn) &&
        !stringsMayMeetPlus(newMod, newFn)) {
        FunctionEquivResult r = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                           domainMin, domainMax, al, objs, true, kindedParams);
        if (r.status == EquivStatus::Equivalent || r.status == EquivStatus::Bounded ||
            r.status == EquivStatus::Counterexample) {
            if (r.status != EquivStatus::Counterexample)
                r.detail += " (computed as doubles: module init holds fractions)";
            return r;
        }
    }
    const bool aliased = al != nullptr && al->grouped;
    if (!oldOk || !newOk || oldHitUnroll || newHitUnroll) {
        // The inductive proof has no aliasing of its own: only the unaliased run takes it.
        auto indRes = (aliased || kindedParams) ? FunctionEquivResult{}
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
    // Calls made over a world module init built from the bounded model,
    // where the inits differ (SymbolicHeapTable::noteInitWorldRead).
    if (heapTable.initWorldRead() && !sameModuleInit(oldMod, newMod)) {
        heapTable.setBoundedUsed(heapTable.usedBoundedArrayLen() || heapTable.initBoundedArr(),
                                 heapTable.usedBoundedStringLen() || heapTable.initBoundedStr());
    }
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
        if (kindsAllowed != 0) cond = ctx.make_binary(BVOp::And, cond, kindsAllowed, 1);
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
            for (size_t i = 0; i < argNodes.size(); ++i) {
                if (argIsObject[i]) continue;
                constrainNode(intArgsOverDoubles ? argInts[i] : argValueNodes[i]);
            }
            // Over doubles a field is any double; as integers, one in the domain.
            if (!floatMode) {
                for (size_t i = 0; i < heapTable.varNodes().size(); ++i) {
                    const std::string& vp = heapTable.varPaths()[i];
                    if (heapTable.isBoundedLenPath(vp) || heapTable.isCharCodePath(vp)) continue;
                    constrainNode(heapTable.varNodes()[i]);
                }
                for (BVNodeId v : heapTable.havocValues()) constrainNode(v);
            }
        }
        return cond;
    };
    // An argument's value in a model: an int32, a double's bits, or (over
    // doubles with integer arguments) the bits of that integer as a double.
    auto argOfModel = [&](const std::vector<uint64_t>& model, size_t i) -> int64_t {
        if (intArgsOverDoubles) {
            const double d = static_cast<double>(static_cast<int32_t>(model[i]));
            int64_t bits = 0;
            std::memcpy(&bits, &d, sizeof bits);
            return bits;
        }
        return floatMode ? static_cast<int64_t>(model[i]) : static_cast<int64_t>(static_cast<int32_t>(model[i]));
    };

    // Each parameter's kind in a model (empty when none has one).
    auto kindsOfModel = [&](const std::vector<uint64_t>& model) {
        std::vector<uint8_t> kinds;
        if (heapBase == numParams) return kinds;
        kinds.assign(numParams, 0);
        for (uint32_t i = 0; i < numParams; ++i) {
            if (kindVarOf[i] != SIZE_MAX && kindVarOf[i] < model.size()) {
                kinds[i] = static_cast<uint8_t>(model[kindVarOf[i]]);
            }
        }
        return kinds;
    };

    // A proof that rests on calls outside the module says so.
    std::string callsNote;
    if (!heapTable.opaqueCallNames().empty()) {
        callsNote = " (calls outside the module, taken to act the same in both and not to call back into it:";
        for (const std::string& n : heapTable.opaqueCallNames()) callsNote += " " + n;
        callsNote += ")";
    }
    auto finalizeNoCounterexample = [&](std::string unbDetail, bool baseCertified,
                                        std::string baseCertKind) -> FunctionEquivResult {
        res.proofCertified = false;
        res.proofCertKind.clear();
        // As integers an undefined parameter's bits are any int32: a proof
        // holds only where none is used for its value (NaN in JS).
        BVNodeId undefUse = oldUndefUse == 0 ? newUndefUse
                          : newUndefUse == 0 ? oldUndefUse : ctx.make_binary(BVOp::Or, oldUndefUse, newUndefUse, 1);
        if (kindedParams && !floatMode && undefUse != 0) {
            CertifiedSolveSummary undefSum = solveDeepCertified(ctx, applyDomainConstraints(undefUse));
            if (undefSum.outcome.status != SolveOutcome::Unsat) {
                res.status = EquivStatus::Unknown;
                res.detail = "an undefined parameter may be used for its value (NaN in JS)";
                return res;
            }
            baseCertified = baseCertified && undefSum.certified;
        }
        unbDetail += callsNote;
        if (!isBounded) {
            res.status = EquivStatus::Equivalent;
            res.detail = std::move(unbDetail);
            // A proof resting on unverified external host-call assumptions is not self-certified.
            res.proofCertified = baseCertified && callsNote.empty();
            res.proofCertKind = res.proofCertified ? std::move(baseCertKind) : "heuristic_unchecked";
            return res;
        }
        if (oExc != nExc) {
            BVNodeId excDiff = applyDomainConstraints(ctx.make_binary(BVOp::Ne, oExc, nExc));
            SolveOutcome excSat = solveDeep(ctx, excDiff);
            if (excSat.status == SolveOutcome::Sat) {
                const size_t totalVars = heapBase + heapTable.varNodes().size();
                std::vector<uint64_t> candModel = excSat.model;
                if (candModel.size() < totalVars) candModel.resize(totalVars, 0);
                if (intArgsOverDoubles || heapBase != numParams) {
                    // Integer arguments and double fields, or kinds: neither search fits.
                } else if (floatMode) {
                    minimizeFloatCounterexampleModel(ctx, excDiff, totalVars, candModel);
                } else {
                    minimizeCounterexampleModel(ctx, excDiff, totalVars, domainMin, domainMax, candModel);
                }
                std::vector<std::string> candNames = res.paramNames;
                std::vector<int64_t> candArgs(numParams, 0);
                for (uint32_t i = 0; i < numParams; ++i) candArgs[i] = argOfModel(candModel, i);
                for (size_t i = 0; i < heapTable.varNodes().size(); ++i) {
                    candNames.push_back(heapTable.varPaths()[i]);
                    candArgs.push_back(floatMode ? static_cast<int64_t>(candModel[heapBase + i])
                                                 : static_cast<int64_t>(static_cast<int32_t>(candModel[heapBase + i])));
                }
                const std::vector<uint8_t> candKinds = kindsOfModel(candModel);
                InterpResult oRun = runIlFunctionConcrete(oldMod, oldFn, candNames, candArgs, 50000, floatMode,
                                                          nullptr, nullptr, &candKinds);
                InterpResult nRun = runIlFunctionConcrete(newMod, newFn, candNames, candArgs, 50000, floatMode,
                                                          nullptr, nullptr, &candKinds);
                int64_t oVal = 0, nVal = 0;
                if (oRun.completed && nRun.completed && concreteResultsDiverge(oRun, nRun, &oVal, &nVal)) {
                    res.status = EquivStatus::Counterexample;
                    res.paramNames = std::move(candNames);
                    res.counterexampleArgs = std::move(candArgs);
                    res.argKinds = candKinds;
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
        if (solveDeep(ctx, inBoundsCond).status != SolveOutcome::Sat) {
            res.status = EquivStatus::Unknown;
            res.detail = "loop minimum trip count exceeds bounded unroll limit";
            return res;
        }
        res.status = EquivStatus::Bounded;
        res.bounds = combinedBounds;
        res.detail = "proven equivalent for all inputs up to stated bounds" + callsNote;
        return res;
    };

    std::vector<std::string> checkedHeapPaths;
    BVNodeId heapMismatch = SymbolicHeapState::buildHeapMismatchCond(
        heapTable, oldFinalHeap, newFinalHeap, &checkedHeapPaths);
    // The calls outside the module made, and what they did, are the same.
    // (Where a version made none, on a path, it is where it began, which
    // module init's calls decide: the same "began" in both, there. Inside a
    // call's key it is what that call saw, and stays.)
    auto fromStart = [&](auto& self, BVNodeId w, BVNodeId start, int depth) -> BVNodeId {
        if (w == 0 || w == start) return heapTable.worldStart();
        if (depth > 32 || w >= ctx.nodes().size()) return w;
        const auto nd = ctx.nodes()[w];
        if (nd.op != BVOp::Ite) return w;
        return ctx.make_ite(nd.a, self(self, nd.b, start, depth + 1), self(self, nd.c, start, depth + 1));
    };
    const BVNodeId oldW = fromStart(fromStart, oldFinalHeap.world, oldFinalHeap.startWorld, 0);
    const BVNodeId newW = fromStart(fromStart, newFinalHeap.world, newFinalHeap.startWorld, 0);
    if (oldW != newW) {
        BVNodeId ow = oldW;
        BVNodeId nw = newW;
        BVNodeId worldDiff = ctx.make_binary(BVOp::Ne, ow, nw, 1);
        heapMismatch = heapMismatch == 0 ? worldDiff : ctx.make_binary(BVOp::Or, heapMismatch, worldDiff);
    }
    // An object the module made is told apart from the others by how its
    // init holds it; where the versions' inits differ in that, a write to
    // one may be to a different object in each.
    if (heapTable.moduleObjectsDiffer()) {
        for (const auto* h : {&oldFinalHeap, &newFinalHeap}) {
            for (const auto& [p, v] : h->writes) {
                // (Not one it left as init or a call outside left it: no
                // store of its own, whichever object that is.)
                // (Nor a character of a string: a string is a value, never
                // stored into.)
                const std::string strBase = p.substr(0, p.rfind('.') == std::string::npos ? p.size() : p.rfind('.'));
                if (h->isStringPath(strBase) || heapTable.isStringRoot(strBase)) continue;
                if (heapTable.isModuleObjectPath(p) && !h->leftAsFound.count(p)) {
                    res.status = EquivStatus::Unknown;
                    res.detail = "writes an object the module made, which the versions make differently";
                    return res;
                }
            }
        }
    }

    if (oldRetNode == newRetNode && oldKind == newKind && heapMismatch == 0 &&
        oldThrewNode == newThrewNode) {
        return finalizeNoCounterexample("proven equivalent by structural BV hash-consing",
                                        true, "constant_false");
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
    // Both threw: what they wrote, and the calls outside they made, before
    // the throw still differ (what is thrown is not compared).
    if (heapMismatch != 0) {
        BVNodeId bothThrew = ctx.make_binary(BVOp::And, oldThrewNode, newThrewNode);
        BVNodeId thrownDiff = ctx.make_binary(BVOp::And, bothThrew, heapMismatch);
        badCond = (badCond == 0) ? thrownDiff : ctx.make_binary(BVOp::Or, badCond, thrownDiff);
    }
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

    {
        // A comparison too large to decide (a call outside in a loop leaves
        // every field it can reach unknown, each a term of all before it):
        // no answer, rather than minutes of theory lowering, or a stack
        // its recursion runs out of.
        std::vector<BVNodeId> coneNodes;
        std::vector<uint32_t> coneVars;
        ctx.compute_cone(badCond, coneNodes, coneVars);
        if (coneNodes.size() > kMaxSolveCone) {
            res.status = EquivStatus::Unknown;
            res.detail = "not proven: the comparison is too large to decide (" + std::to_string(coneNodes.size()) +
                         " terms)" + callsNote;
            return res;
        }
    }
    CertifiedSolveSummary satSum = solveDeepCertified(ctx, badCond);
    SolveOutcome& satRes = satSum.outcome;

    if (satRes.status == SolveOutcome::Unsat) {
        return finalizeNoCounterexample(
            "proven equivalent across all symbolic inputs and post-states via CDCL bit-blasting",
            satSum.certified, certKindTag(satSum.certKind));
    }

    if (satRes.status == SolveOutcome::Sat) {
        // What a version's run gave: its result, and what it changed in the
        // heap (not a field module init left, which holds init's calls).
        auto ownResults = [&](const SymbolicHeapState& h, std::vector<BVNodeId> o) {
            for (const auto& [key, v] : h.writes) {
                if (h.initWrites) {
                    auto it = h.initWrites->find(key);
                    if (it != h.initWrites->end() && it->second == v) continue;
                }
                o.push_back(v);
            }
            return o;
        };
        // Looking for a counterexample with parameters that may be undefined
        // or null, the replay decides typeof tests of them.
        const bool replayDecides = kindedParams && callsNote.empty() && coneUnknownsAreTypeofTests(ctx, badCond);
        if (!replayDecides && brass::verify::cone_has_arrays_or_uf(ctx, badCond)) {
            std::string differ;
            if (!callsNote.empty() && oldW != newW &&
                callsDivergeUnder(ctx, oldW, newW, heapTable.worldStart(), oldFinalHeap.startWorld,
                                  newFinalHeap.startWorld, {oldExceededNode, newExceededNode},
                                  {oldThrewNode, newThrewNode},
                                  ownResults(oldFinalHeap, {oldRetNode, oldKind, oldThrewNode}),
                                  ownResults(newFinalHeap, {newRetNode, newKind, newThrewNode}),
                                  satRes.model, differ)) {
                std::vector<uint64_t> m = satRes.model;
                const size_t totalVars = heapBase + heapTable.varNodes().size();
                if (m.size() < totalVars) m.resize(totalVars, 0);
                res.status = EquivStatus::Counterexample;
                res.callsDiffer = differ;
                res.detail = "the versions make different calls outside the module: " + differ;
                res.counterexampleArgs.resize(numParams, 0);
                for (uint32_t i = 0; i < numParams; ++i) res.counterexampleArgs[i] = argOfModel(m, i);
                res.argKinds = kindsOfModel(m);
                // The fields that decided the way taken (`this.id = 0`).
                for (size_t i = 0; i < heapTable.varNodes().size(); ++i) {
                    res.paramNames.push_back(heapTable.varPaths()[i]);
                    res.counterexampleArgs.push_back(
                        floatMode ? static_cast<int64_t>(m[heapBase + i])
                                  : static_cast<int64_t>(static_cast<int32_t>(m[heapBase + i])));
                }
                return res;
            }
            res.status = EquivStatus::Unknown;
            res.detail = callsNote.empty()
                             ? (coneHasUf(ctx, badCond, "isstr")
                                    ? "not proven: where a value given to the function is a string it is compared "
                                      "with, the versions may differ (its strings are not modelled)"
                                    : "unproven under abstract array/UF theory")
                             : "not proven: the versions may differ in, or through, their calls outside the module" +
                                   callsNote.substr(callsNote.find(':'), callsNote.size() - 1 - callsNote.find(':'));
            return res;
        }
        res.status = EquivStatus::Counterexample;
        const size_t totalVars = heapBase + heapTable.varNodes().size();
        std::vector<uint64_t> bestModel = satRes.model;
        if (bestModel.size() < totalVars) bestModel.resize(totalVars, 0);
        if (intArgsOverDoubles || heapBase != numParams) {
            // Integer arguments and double fields, or kinds: neither search fits.
        } else if (floatMode) {
            minimizeFloatCounterexampleModel(ctx, badCond, totalVars, bestModel);
        } else {
            minimizeCounterexampleModel(ctx, badCond, totalVars, domainMin, domainMax, bestModel);
            for (size_t i = 0; i < totalVars; ++i) {
                int32_t signed32 = static_cast<int32_t>(static_cast<uint32_t>(bestModel[i]));
                bestModel[i] = static_cast<uint64_t>(static_cast<uint32_t>(signed32));
            }
        }
        res.counterexampleArgs.resize(numParams, 0);
        for (uint32_t i = 0; i < numParams; ++i) res.counterexampleArgs[i] = argOfModel(bestModel, i);
        res.argKinds = kindsOfModel(bestModel);
        if (!heapTable.varNodes().empty()) {
            for (size_t i = 0; i < heapTable.varNodes().size(); ++i) {
                res.paramNames.push_back(heapTable.varPaths()[i]);
                res.counterexampleArgs.push_back(
                    floatMode ? static_cast<int64_t>(bestModel[heapBase + i])
                              : static_cast<int64_t>(static_cast<int32_t>(bestModel[heapBase + i])));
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
                return k == kKindBool ? "a boolean" : k == kKindNullish ? "undefined" : k == kKindNull ? "null" : "a number";
            };
            if (ok != nk) {
                res.detail = std::string("counterexample found where the old function returns ") + kindName(ok) +
                             " and the new one " + kindName(nk);
            }
        }
        if (res.detail.empty()) {
            res.detail = "counterexample found where old and new return values diverge";
        }
        verifyCounterexampleWithReplay(oldMod, oldFn, newMod, newFn, res, floatMode, argRootPaths, seeds);
        return res;
    }

    res.status = EquivStatus::Unknown;
    res.detail = "solver returned UNKNOWN (unsupported non-linear op or resource bound)";
    return res;
}


}  // namespace bronze::check::equiv_detail
