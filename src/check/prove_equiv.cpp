#include "check/prove_equiv.h"
#include "check/certified_solve_helper.h"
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

namespace bronze::check {
using namespace equiv_detail;

namespace {

// Each comparable function under the function that creates it (kRoot for
// the module's top level), by name, each name's functions in source order.
struct ModuleLayout {
    static constexpr uint32_t kRoot = UINT32_MAX;
    std::map<uint32_t, std::map<std::string, std::vector<uint32_t>>> children;
};

ModuleLayout layoutOf(const il::Module& m) {
    const uint32_t n = static_cast<uint32_t>(m.functions.size());
    std::vector<uint32_t> parent(n, UINT32_MAX);
    for (int pass = 0; pass < 2; ++pass) {  // CreateFunction first, then FunctionRef
        const il::Op want = pass == 0 ? il::Op::CreateFunction : il::Op::FunctionRef;
        for (uint32_t i = 0; i < n; ++i) {
            for (const auto& blk : m.functions[i].blocks) {
                for (const auto& inst : blk.instructions) {
                    if (inst.op == want && inst.calleeIndex < n && inst.calleeIndex != i &&
                        parent[inst.calleeIndex] == UINT32_MAX) {
                        parent[inst.calleeIndex] = i;
                    }
                }
            }
        }
    }
    auto comparable = [&](uint32_t i) {
        const il::Function& f = m.functions[i];
        return !f.isExternal && !f.isEntryPoint && f.name != "main";
    };
    // Whose child each is: a function made by the module's entry (or by
    // nothing) is at the top level.
    ModuleLayout lay;
    for (uint32_t i = 0; i < n; ++i) {
        if (!comparable(i)) continue;
        const uint32_t p = (parent[i] != UINT32_MAX && comparable(parent[i])) ? parent[i] : ModuleLayout::kRoot;
        lay.children[p][effectiveFnName(m.functions[i])].push_back(i);
    }
    for (auto& [p, byName] : lay.children) {
        for (auto& [name, list] : byName) {
            std::stable_sort(list.begin(), list.end(), [&](uint32_t a, uint32_t b) {
                return m.functions[a].sourceBegin < m.functions[b].sourceBegin;
            });
        }
    }
    return lay;
}

// Same-named siblings of two versions paired: the longest run of unchanged
// ones in source order anchors, and between two anchors a run of equal
// length on both sides is paired in order; an unequal run is unpaired.
struct SiblingAlignment {
    std::vector<std::pair<uint32_t, uint32_t>> pairs;
    std::vector<uint32_t> unpaired;
};

SiblingAlignment alignSiblings(const il::Module& oldMod, const std::vector<uint32_t>& oldList,
                               const il::Module& newMod, const std::vector<uint32_t>& newList) {
    const size_t no = oldList.size(), nn = newList.size();
    std::vector<std::vector<uint32_t>> lcs(no + 1, std::vector<uint32_t>(nn + 1, 0));
    std::vector<std::vector<char>> eq(no, std::vector<char>(nn, 0));
    for (size_t i = no; i-- > 0;) {
        for (size_t j = nn; j-- > 0;) {
            std::set<std::pair<uint32_t, uint32_t>> assumed;
            eq[i][j] = sameFunctionDeep(oldMod, oldList[i], newMod, newList[j], assumed) ? 1 : 0;
            lcs[i][j] = eq[i][j] ? lcs[i + 1][j + 1] + 1 : std::max(lcs[i + 1][j], lcs[i][j + 1]);
        }
    }
    std::vector<std::pair<size_t, size_t>> anchors;
    for (size_t i = 0, j = 0; i < no && j < nn;) {
        if (eq[i][j] && lcs[i][j] == lcs[i + 1][j + 1] + 1) {
            anchors.push_back({i, j});
            ++i, ++j;
        } else if (lcs[i + 1][j] >= lcs[i][j + 1]) {
            ++i;
        } else {
            ++j;
        }
    }
    anchors.push_back({no, nn});
    SiblingAlignment out;
    size_t pi = 0, pj = 0;
    for (const auto& [ai, aj] : anchors) {
        if (ai - pi == aj - pj) {
            for (size_t k = 0; k < ai - pi; ++k) out.pairs.push_back({oldList[pi + k], newList[pj + k]});
        } else {
            for (size_t k = pi; k < ai; ++k) out.unpaired.push_back(oldList[k]);
        }
        if (ai < no) out.pairs.push_back({oldList[ai], newList[aj]});
        pi = ai + 1, pj = aj + 1;
    }
    return out;
}

}  // namespace

ProveEquivReport proveModuleEquiv(const il::Module& oldMod,
                                  const il::Module& newMod,
                                  const std::string& fnFilter,
                                  bool changedOnly) {
    ProveEquivReport report;
    auto indexOf = [](const il::Module& m, const il::Function& f) {
        for (size_t i = 0; i < m.functions.size(); ++i) {
            if (&m.functions[i] == &f) return static_cast<uint32_t>(i);
        }
        return UINT32_MAX;
    };
    auto unchanged = [&](const il::Function& o, const il::Function& n) {
        std::set<std::pair<uint32_t, uint32_t>> assumed;
        return changedOnly && sameFunctionDeep(oldMod, indexOf(oldMod, o), newMod, indexOf(newMod, n), assumed);
    };
    std::map<uint32_t, uint32_t> pairOf;        // old function -> the new one it is paired with
    std::map<uint32_t, size_t> resultOf;        // old function -> its result in report.functions
    std::vector<uint32_t> oldOfResult;          // report.functions[i]'s old function
    auto compare = [&](const il::Function& o, const il::Function& n) {
        FunctionEquivResult r = compareIlFunctionPair(oldMod, o, newMod, n);
        r.calleeChangedOnly = changedOnly && ilFunctionsIdentical(oldMod, o, newMod, n);
        const uint32_t oi = indexOf(oldMod, o);
        pairOf[oi] = indexOf(newMod, n);
        resultOf[oi] = report.functions.size();
        oldOfResult.push_back(oi);
        report.functions.push_back(std::move(r));
    };
    // A proof that hands on a function value (returned, stored, given to a
    // call outside) compared it as the same function: it holds only where
    // that function is the same in both versions, or paired with itself and
    // proven. Demoted otherwise, and again for what rests on what was.
    auto sameDeep = [&](uint32_t t) {
        if (t >= oldMod.functions.size() || t >= newMod.functions.size()) return false;
        std::set<std::pair<uint32_t, uint32_t>> assumed;
        return sameFunctionDeep(oldMod, t, newMod, t, assumed);
    };
    auto settleFunctionValues = [&]() {
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t i = 0; i < report.functions.size(); ++i) {
                FunctionEquivResult& r = report.functions[i];
                if (r.status != EquivStatus::Equivalent && r.status != EquivStatus::Bounded) continue;
                const uint32_t self = i < oldOfResult.size() ? oldOfResult[i] : UINT32_MAX;
                for (uint32_t t : r.functionValues) {
                    if (t == self || sameDeep(t)) continue;
                    auto pIt = pairOf.find(t);
                    auto rIt = resultOf.find(t);
                    const bool proven = pIt != pairOf.end() && pIt->second == t && rIt != resultOf.end() &&
                                        (report.functions[rIt->second].status == EquivStatus::Equivalent ||
                                         report.functions[rIt->second].status == EquivStatus::Bounded);
                    if (proven) continue;
                    const il::Function& tf = oldMod.functions[t];
                    const std::string tn = effectiveFnName(tf).empty() ? std::string("<anonymous>") : effectiveFnName(tf);
                    r.status = EquivStatus::Unknown;
                    r.bounds = {};
                    r.proofCertified = false;
                    r.proofCertKind.clear();
                    r.detail = "not proven: it hands on the function " + tn +
                               ", which is not proven the same in both versions";
                    changed = true;
                    break;
                }
            }
        }
    };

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
        if (unchanged(*oldFn, *newFn)) {
            report.unchanged.push_back(effectiveFnName(*oldFn));
            return report;
        }
        compare(*oldFn, *newFn);
        settleFunctionValues();
        return report;
    }

    // Functions are paired by where they are: a top-level function with a
    // top-level one of its name, a function's children with the children of
    // the function it is paired with. Same-named siblings (the callbacks of
    // a module, two `pick`s) are aligned in source order on those left
    // unchanged; between two such, an equal run is paired in order, and an
    // unequal one (a function added or removed there) is not paired at all,
    // nor is anything inside it: a pairing is never a guess.
    const ModuleLayout oldLay = layoutOf(oldMod);
    const ModuleLayout newLay = layoutOf(newMod);
    const std::map<std::string, std::vector<uint32_t>> noChildren;
    auto childrenOf = [&](const ModuleLayout& lay, uint32_t p) -> const std::map<std::string, std::vector<uint32_t>>& {
        auto it = lay.children.find(p);
        return it == lay.children.end() ? noChildren : it->second;
    };
    std::vector<uint32_t> unpairedOld;
    std::set<uint32_t> pairedNew;
    std::function<void(uint32_t)> unpairAll = [&](uint32_t o) {
        unpairedOld.push_back(o);
        for (const auto& [name, list] : childrenOf(oldLay, o)) {
            for (uint32_t c : list) unpairAll(c);
        }
    };
    std::function<void(uint32_t, uint32_t)> pairUnder = [&](uint32_t oldParent, uint32_t newParent) {
        const auto& newByName = childrenOf(newLay, newParent);
        for (const auto& [name, oldList] : childrenOf(oldLay, oldParent)) {
            auto it = newByName.find(name);
            const std::vector<uint32_t> empty;
            const SiblingAlignment al = alignSiblings(oldMod, oldList, newMod, it == newByName.end() ? empty : it->second);
            for (uint32_t o : al.unpaired) unpairAll(o);
            for (const auto& [oi, ni] : al.pairs) {
                const il::Function& o = oldMod.functions[oi];
                const il::Function& n = newMod.functions[ni];
                pairedNew.insert(ni);
                if (unchanged(o, n)) {
                    report.unchanged.push_back(effectiveFnName(o));
                } else {
                    compare(o, n);
                }
                pairUnder(oi, ni);
            }
        }
    };
    pairUnder(ModuleLayout::kRoot, ModuleLayout::kRoot);
    // Left unpaired inside a function that was: a name only one function has
    // in each version (no anonymous one) still names one function, whatever
    // encloses it.
    auto onlyOneNamed = [](const il::Module& m, const std::string& name, uint32_t& out) {
        uint32_t count = 0;
        for (uint32_t i = 0; i < m.functions.size(); ++i) {
            const il::Function& f = m.functions[i];
            if (f.isExternal || f.isEntryPoint || f.name == "main" || effectiveFnName(f) != name) continue;
            out = i;
            ++count;
        }
        return count == 1;
    };
    for (uint32_t oi : unpairedOld) {
        const std::string& name = effectiveFnName(oldMod.functions[oi]);
        uint32_t oOnly = 0, ni = 0;
        if (name.empty() || name.front() == '<' || !onlyOneNamed(oldMod, name, oOnly) ||
            !onlyOneNamed(newMod, name, ni) || pairedNew.count(ni)) {
            report.unpaired.push_back(name);
            continue;
        }
        pairedNew.insert(ni);
        const il::Function& o = oldMod.functions[oi];
        const il::Function& n = newMod.functions[ni];
        if (unchanged(o, n)) {
            report.unchanged.push_back(name);
        } else {
            compare(o, n);
        }
    }

    if (report.functions.empty() && report.unchanged.empty() && report.unpaired.empty()) {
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
    settleFunctionValues();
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
        rep.callsDiffer = fnRes.callsDiffer;
        rep.proofCertified = fnRes.proofCertified;
        rep.proofCertKind = fnRes.proofCertKind;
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

    bool allPairsCertified = true;
    std::string combinedCertKind;
    for (const auto& p : targetPairs) {
        FunctionEquivResult fnRes = compareIlFunctionPair(
            oldMod, *p.oldFn, newMod, *p.newFn, true, domainMin, domainMax);
        if (fnRes.status != EquivStatus::Equivalent) {
            populateReportFromFnResult(std::move(fnRes));
            return rep;
        }
        allPairsCertified = allPairsCertified && fnRes.proofCertified;
        if (!fnRes.proofCertKind.empty()) {
            if (combinedCertKind.empty() || combinedCertKind == "constant_false") {
                combinedCertKind = fnRes.proofCertKind;
            } else if (combinedCertKind != fnRes.proofCertKind && fnRes.proofCertKind != "constant_false") {
                combinedCertKind = "mixed";
            }
        }
        if (rep.functions.empty()) {
            rep.status = fnRes.status;
            rep.fnName = fnRes.name;
            rep.detail = fnRes.detail;
        }
        rep.functions.push_back(std::move(fnRes));
    }
    if (!rep.functions.empty()) {
        rep.proofCertified = allPairsCertified;
        rep.proofCertKind = allPairsCertified ? combinedCertKind : "heuristic_unchecked";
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
    bool encHitBound = false, decHitBound = false;
    BVNodeId encExceeded = 0, decExceeded = 0;
    std::string reason;
    if (!evalIlFunctionSymbolic(ctx, mod, *encFn, {xNode}, true, &encRet, &reason, &heapTable, nullptr,
                                &encHitBound, &encThrew, &encExceeded)) {
        rep.status = EquivStatus::Unknown;
        rep.detail = "encode function not symbolically decidable: " + reason;
        return rep;
    }
    if (!evalIlFunctionSymbolic(ctx, mod, *decFn, {encRet}, true, &decRet, &reason, &heapTable, nullptr,
                                &decHitBound, &decThrew, &decExceeded)) {
        rep.status = EquivStatus::Unknown;
        rep.detail = "decode function not symbolically decidable: " + reason;
        return rep;
    }
    BVNodeId anyExceeded = 0;
    if (encHitBound && encExceeded != 0) anyExceeded = encExceeded;
    if (decHitBound && decExceeded != 0) {
        anyExceeded = (anyExceeded == 0) ? decExceeded : ctx.make_binary(BVOp::Or, anyExceeded, decExceeded, 1);
    }
    if (encHitBound || decHitBound) {
        if (anyExceeded == 0) {
            rep.status = EquivStatus::Unknown;
            rep.detail = "round-trip loop exceeded symbolic unroll bound";
            return rep;
        }
        BVNodeId excInDom = anyExceeded;
        if (domainMin > INT32_MIN) {
            excInDom = ctx.make_binary(BVOp::And, excInDom,
                ctx.make_binary(BVOp::Sge, xNode, ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMin)), 64)));
        }
        if (domainMax < INT32_MAX) {
            excInDom = ctx.make_binary(BVOp::And, excInDom,
                ctx.make_binary(BVOp::Sle, xNode, ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMax)), 64)));
        }
        CertifiedSolveSummary excSum = solveNonzeroCertifiedFirst(ctx, excInDom);
        if (excSum.outcome.status != SolveOutcome::Unsat) {
            rep.status = EquivStatus::Unknown;
            rep.detail = "round-trip loop exceeded symbolic unroll bound on domain";
            return rep;
        }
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
    CertifiedSolveSummary satSum = solveNonzeroCertifiedFirst(ctx, badCond);
    SolveOutcome& satRes = satSum.outcome;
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
        CertifiedSolveSummary encOkSum = solveNonzeroCertifiedFirst(ctx, encOk);
        if (encOkSum.outcome.status != SolveOutcome::Sat) {
            rep.status = EquivStatus::Unknown;
            rep.detail = (encOkSum.outcome.status == SolveOutcome::Unsat)
                             ? "encode throws on every x in the domain: the round trip is never run"
                             : "could not prove encode succeeds on any x in the domain";
            FunctionEquivResult fnRes{rep.fnName, {"x"}, EquivStatus::Unknown, {}, 0, 0, rep.detail};
            rep.functions.push_back(std::move(fnRes));
            return rep;
        }
        rep.status = EquivStatus::ProvenEquivalent;
        rep.proofCertified = satSum.certified && encOkSum.certified && !encHitBound && !decHitBound;
        rep.proofCertKind = rep.proofCertified ? certKindTag(satSum.certKind) : "heuristic_unchecked";
        rep.detail = "proven decode(encode(x)) === x across all symbolic inputs in domain";
        FunctionEquivResult fnRes{rep.fnName, {"x"}, EquivStatus::ProvenEquivalent, {}, 0, 0, rep.detail};
        fnRes.proofCertified = rep.proofCertified;
        fnRes.proofCertKind = rep.proofCertKind;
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
                  const std::string& importMapPath,
                  bool changedOnly) {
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

    ProveEquivReport report = proveModuleEquiv(oldMod, newMod, fnFilter, changedOnly);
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
