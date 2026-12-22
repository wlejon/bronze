#include "check/solve_fn.h"
#include "check/certified_solve_helper.h"
#include "check/solve_fn_internal.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <brass/verify/bv_incremental.hpp>
#include <verify/bv_solver.hpp>

#include "check/prove_equiv.h"
#include "check/prove_equiv_heap.h"

namespace bronze::check {
namespace {

using brass::verify::BVContext;
using brass::verify::BVIncrementalSolver;
using brass::verify::BVNodeId;
using brass::verify::BVOp;
using brass::verify::SolveOutcome;

std::string_view trimView(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return sv;
}

bool isIdentChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
}

bool functionMatchesFilter(const il::Function& fn, std::string_view query) {
    if (query.empty()) return true;
    if (fn.name == query) return true;
    auto pos = fn.name.rfind("::");
    if (pos != std::string::npos && std::string_view(fn.name).substr(pos + 2) == query) {
        return true;
    }
    return false;
}

const il::Function* findTargetFunction(const il::Module& mod, std::string_view filter) {
    for (const auto& f : mod.functions) {
        if (f.isExternal || f.isEntryPoint || f.name == "main") continue;
        if (functionMatchesFilter(f, filter)) return &f;
    }
    for (const auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && f.name != "main") return &f;
    }
    return nullptr;
}

size_t findTopLevelFatArrow(std::string_view sv) {
    int parenDepth = 0;
    int braceDepth = 0;
    int bracketDepth = 0;
    char quote = 0;
    for (size_t i = 0; i + 1 < sv.size(); ++i) {
        char c = sv[i];
        if (quote != 0) {
            if (c == '\\') {
                ++i;
                continue;
            }
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '\'' || c == '"' || c == '`') {
            quote = c;
            continue;
        }
        if (c == '(') ++parenDepth;
        else if (c == ')' && parenDepth > 0) --parenDepth;
        else if (c == '{') ++braceDepth;
        else if (c == '}' && braceDepth > 0) --braceDepth;
        else if (c == '[') ++bracketDepth;
        else if (c == ']' && bracketDepth > 0) --bracketDepth;
        else if (parenDepth == 0 && braceDepth == 0 && bracketDepth == 0 &&
                 c == '=' && sv[i + 1] == '>') {
            return i;
        }
    }
    return std::string_view::npos;
}

void refineModelIncremental(PreparedSolverContext& prep,
                            BVIncrementalSolver& inc,
                            BVNodeId activeCond,
                            const SolveOptions& opts,
                            std::vector<uint64_t>& model) {
    if (!opts.minimizeResult || prep.numParams == 0) return;
    for (uint32_t vi : prep.scalarVarIdx) {
        if (vi == UINT32_MAX) return; // array params not refined lexicographically
    }
    static constexpr int32_t kSmallCandidates[] = {
        0, 1, -1, 2, -2, 3, -3, 4, -4, 5, 6, 7, 8, 9, 10, 12, 16, 20, 24, 32, 42, 50, 64, 100
    };
    auto s32Of = [](uint64_t v) { return static_cast<int32_t>(static_cast<uint32_t>(v)); };
    auto const64 = [&](int64_t v) { return prep.ctx.make_const(static_cast<uint64_t>(v), 64); };
    BVNodeId held = activeCond;
    inc.push();
    for (uint32_t p = 0; p < prep.numParams; ++p) {
        uint32_t vi = prep.scalarVarIdx[p];
        uint64_t orig = model[vi];
        int64_t origAbs = prep.use64Bit
            ? std::llabs(static_cast<int64_t>(orig))
            : std::abs(static_cast<int64_t>(s32Of(orig)));
        if (origAbs < 0) origAbs = INT64_MAX; // guard LLONG_MIN
        for (int32_t c : kSmallCandidates) {
            if (std::abs(static_cast<int64_t>(c)) >= origAbs) continue;
            model[vi] = prep.use64Bit
                ? static_cast<uint64_t>(static_cast<int64_t>(c))
                : static_cast<uint64_t>(static_cast<uint32_t>(c));
            if (prep.ctx.eval_concrete(held, model) != 0) {
                orig = model[vi];
                origAbs = std::abs(static_cast<int64_t>(c));
                break;
            }
            model[vi] = orig;
        }
        int64_t lo = 0;
        int64_t hi = origAbs;
        while (lo < hi) {
            int64_t mid = lo + (hi - lo) / 2;
            BVNodeId x = prep.argNodes[p];
            BVNodeId within = prep.ctx.make_binary(
                BVOp::And,
                prep.ctx.make_binary(BVOp::Sge, x, const64(-mid)),
                prep.ctx.make_binary(BVOp::Sle, x, const64(mid)));
            auto r = inc.solve({within}, opts.maxConflicts, opts.timeoutMs);
            if (r.status == SolveOutcome::Sat) {
                std::vector<uint64_t> m = std::move(r.model);
                if (m.size() < prep.ctx.vars().size()) m.resize(prep.ctx.vars().size(), 0);
                if (prep.ctx.eval_concrete(held, m) == 0) break;
                model = std::move(m);
                hi = prep.use64Bit
                    ? std::llabs(static_cast<int64_t>(model[vi]))
                    : std::abs(static_cast<int64_t>(s32Of(model[vi])));
                if (hi < 0) hi = INT64_MAX;
            } else if (r.status == SolveOutcome::Unsat) {
                lo = mid + 1;
            } else {
                break;
            }
        }
        int64_t fixedVal = prep.use64Bit
            ? static_cast<int64_t>(model[vi])
            : static_cast<int64_t>(s32Of(model[vi]));
        BVNodeId eqFixed = prep.ctx.make_binary(BVOp::Eq, prep.argNodes[p], const64(fixedVal));
        held = prep.ctx.make_binary(BVOp::And, held, eqFixed);
        inc.assert_true(eqFixed);
    }
    inc.pop();
}

}  // namespace

bool prepareSolverContext(std::string_view fnSource,
                          const SolveOptions& opts,
                          PreparedSolverContext& prep,
                          std::string& errOut) {
    std::string detectedName;
    std::string normalized = normalizeJsFunctionSource(fnSource, &detectedName);
    std::string filter = !opts.fnName.empty() ? opts.fnName : detectedName;

    std::string combinedSource = opts.preambleSource.empty()
                                     ? normalized
                                     : (opts.preambleSource + "\n" + normalized);
    if (!lowerSingleSourceForEquiv(combinedSource, "solve_target.js", prep.mod, &errOut)) {
        return false;
    }
    prep.fn = findTargetFunction(prep.mod, filter);
    if (!prep.fn) {
        errOut = "no target function found in source";
        return false;
    }
    if (std::string freeVar = freeVariableReason(prep.mod); !freeVar.empty()) {
        errOut = "function not symbolically decidable: " + freeVar;
        return false;
    }

    prep.numParams = static_cast<uint32_t>(prep.fn->callerParamCount());
    uint32_t firstSrc = static_cast<uint32_t>(prep.fn->firstSourceParam());
    prep.paramNames.reserve(prep.numParams);
    prep.argNodes.reserve(prep.numParams);
    prep.scalarVarIdx.reserve(prep.numParams);

    prep.use64Bit = (opts.bitWidth > 32) || opts.isUnsigned || opts.hasDomainMin64 ||
                    opts.hasDomainMax64 || !opts.varBounds64.empty();
    prep.heapTable = std::make_unique<SymbolicHeapTable>(prep.ctx, opts.floatParams);
    if (opts.floatParams) prep.heapTable->setAllowUfCalls(true);

    auto makeScalarNode = [&](const std::string& vname, uint32_t& outVarIdx) -> BVNodeId {
        if (opts.floatParams) {
            BVNodeId fv = prep.ctx.make_var(vname, 64, true);
            outVarIdx = static_cast<uint32_t>(prep.ctx.vars().size() - 1);
            return fv;
        }
        if (prep.use64Bit) {
            BVNodeId v64 = prep.ctx.make_var(vname, 64);
            outVarIdx = static_cast<uint32_t>(prep.ctx.vars().size() - 1);
            return v64;
        }
        BVNodeId raw32 = prep.ctx.make_var(vname, 32);
        outVarIdx = static_cast<uint32_t>(prep.ctx.vars().size() - 1);
        return prep.ctx.make_sext(raw32, 32);
    };

    std::vector<std::pair<BVNodeId, std::string>> boundedNodes;
    std::vector<BVNodeId> extraDomainConds;
    for (uint32_t i = 0; i < prep.numParams; ++i) {
        std::string pname;
        if ((firstSrc + i) < prep.fn->params.size()) {
            pname = prep.fn->params[firstSrc + i].name;
        }
        if (pname.empty()) pname = "arg_" + std::to_string(i);
        prep.paramNames.push_back(pname);

        std::string argPath = "arg_" + std::to_string(i);
        auto strIt = opts.stringParamLengths.find(pname);
        auto objIt = opts.objectParamFields.find(pname);
        auto arrIt = opts.arrayParamLengths.find(pname);
        if (strIt != opts.stringParamLengths.end() && !opts.floatParams) {
            uint32_t maxLen = std::min<uint32_t>(strIt->second, static_cast<uint32_t>(kMaxBoundedSeqLen));
            uint32_t lenVi = 0;
            BVNodeId lenVar = makeScalarNode("str_" + std::to_string(i) + "_len", lenVi);
            extraDomainConds.push_back(prep.ctx.make_binary(BVOp::Sge, lenVar, prep.ctx.make_const(0, 64), 1));
            extraDomainConds.push_back(prep.ctx.make_binary(BVOp::Sle, lenVar, prep.ctx.make_const(maxLen, 64), 1));
            PreparedSolverContext::StringVarIndices svi;
            svi.lenVarIdx = lenVi;
            std::vector<BVNodeId> cNodes;
            cNodes.reserve(maxLen);
            for (uint32_t k = 0; k < maxLen; ++k) {
                uint32_t cVi = 0;
                BVNodeId cNode = makeScalarNode("str_" + std::to_string(i) + "_c" + std::to_string(k), cVi);
                extraDomainConds.push_back(prep.ctx.make_binary(BVOp::Sge, cNode, prep.ctx.make_const(0, 64), 1));
                extraDomainConds.push_back(prep.ctx.make_binary(BVOp::Sle, cNode, prep.ctx.make_const(127, 64), 1));
                svi.charVarIdx.push_back(cVi);
                cNodes.push_back(cNode);
            }
            prep.heapTable->seedFixedString(argPath, lenVar, cNodes);
            prep.stringVarIndices[pname] = std::move(svi);
            prep.argNodes.push_back(prep.heapTable->getObjectToken(argPath));
            prep.scalarVarIdx.push_back(UINT32_MAX);
        } else if (objIt != opts.objectParamFields.end() && !objIt->second.empty()) {
            std::unordered_map<std::string, uint32_t> fIndices;
            for (const std::string& field : objIt->second) {
                uint32_t fVi = 0;
                BVNodeId fNode = makeScalarNode("obj_" + std::to_string(i) + "_" + field, fVi);
                prep.heapTable->seedObjectField(argPath, field, fNode);
                fIndices[field] = fVi;
                boundedNodes.push_back({fNode, pname});
            }
            prep.objectVarIndices[pname] = std::move(fIndices);
            prep.argNodes.push_back(prep.heapTable->getObjectToken(argPath));
            prep.scalarVarIdx.push_back(UINT32_MAX);
        } else if (opts.callbackParams.count(pname)) {
            prep.heapTable->seedCallbackRoot(argPath);
            prep.argNodes.push_back(prep.heapTable->getObjectToken(argPath));
            prep.scalarVarIdx.push_back(UINT32_MAX);
        } else if (arrIt != opts.arrayParamLengths.end() && !opts.floatParams) {
            uint32_t len = std::min<uint32_t>(arrIt->second, 64u);
            std::vector<BVNodeId> elemNodes;
            std::vector<uint32_t> elemIdx;
            elemNodes.reserve(len);
            elemIdx.reserve(len);
            for (uint32_t k = 0; k < len; ++k) {
                uint32_t vIdx = 0;
                BVNodeId en = makeScalarNode("arr_" + std::to_string(i) + "_" + std::to_string(k), vIdx);
                elemNodes.push_back(en);
                elemIdx.push_back(vIdx);
                boundedNodes.push_back({en, pname});
            }
            prep.heapTable->seedFixedArray("arg_" + std::to_string(i), len, elemNodes);
            prep.arrayVarIndices[pname] = std::move(elemIdx);
            prep.argNodes.push_back(prep.heapTable->getObjectToken("arg_" + std::to_string(i)));
            prep.scalarVarIdx.push_back(UINT32_MAX);
        } else {
            uint32_t vIdx = 0;
            BVNodeId sn = makeScalarNode("arg_" + std::to_string(i), vIdx);
            prep.argNodes.push_back(sn);
            prep.scalarVarIdx.push_back(vIdx);
            boundedNodes.push_back({sn, pname});
        }
    }

    int32_t effMin = opts.domainMin;
    int32_t effMax = opts.domainMax;
    if (!opts.varBounds.empty()) {
        int32_t bMin = INT32_MAX;
        int32_t bMax = INT32_MIN;
        bool allBounded = (prep.numParams > 0);
        for (uint32_t i = 0; i < prep.numParams; ++i) {
            auto it = opts.varBounds.find(prep.paramNames[i]);
            if (it != opts.varBounds.end()) {
                bMin = std::min<int32_t>(bMin, std::max(opts.domainMin, it->second.first));
                bMax = std::max<int32_t>(bMax, std::min(opts.domainMax, it->second.second));
            } else {
                allBounded = false;
            }
        }
        if (allBounded && bMin <= bMax) {
            effMin = bMin;
            effMax = bMax;
        }
    }
    prep.heapTable->setDomainBounds(effMin, effMax);
    prep.heapTable->setNumericParams(true);

    std::string reason;
    if (!evalIlFunctionSymbolic(prep.ctx, prep.mod, *prep.fn, prep.argNodes,
                                /*strictJs32Bitwise=*/true, &prep.retNode, &reason,
                                prep.heapTable.get(), nullptr, &prep.hitLoopUnrollBound, nullptr,
                                &prep.exceededBoundNode, nullptr, &prep.retKind)) {
        errOut = "function not symbolically decidable: " + reason;
        return false;
    }
    if (std::string heapRead = parameterHeapReadReason(*prep.heapTable, prep.paramNames); !heapRead.empty()) {
        errOut = "function not symbolically decidable: " + heapRead;
        return false;
    }

    BVNodeId zero64 = prep.ctx.make_const(0, 64);
    prep.domainCond = prep.ctx.make_const(1, 1);
    for (BVNodeId ec : extraDomainConds) {
        prep.domainCond = prep.ctx.make_binary(BVOp::And, prep.domainCond, ec, 1);
    }

    if (opts.floatParams) {
        if (opts.matchFloatReturn || opts.matchReturnValue) {
            double tf = opts.matchFloatReturn ? opts.targetFloat : static_cast<double>(opts.targetReturn);
            uint64_t tbits = 0;
            std::memcpy(&tbits, &tf, sizeof(tbits));
            BVNodeId targetNode = prep.ctx.make_const(tbits, 64);
            if (prep.ctx.width(prep.retNode) == 1) {
                BVNodeId retF = prep.ctx.make_ite(prep.retNode,
                    prep.ctx.make_const(0x3FF0000000000000ULL, 64), zero64);
                prep.goalCond = prep.ctx.make_binary(BVOp::FEq, retF, targetNode, 1);
            } else {
                prep.goalCond = prep.ctx.make_binary(BVOp::FEq, prep.retNode, targetNode, 1);
            }
        } else {
            if (prep.ctx.width(prep.retNode) == 1) {
                prep.goalCond = prep.retNode;
            } else {
                auto boolOfFloatRet = [&](auto&& self, BVNodeId nid) -> BVNodeId {
                    const auto& nd = prep.ctx.nodes()[nid];
                    if (nd.width == 1) return nid;
                    if (nd.op == BVOp::Const) {
                        bool isZero = (nd.imm == 0ULL || nd.imm == 0x8000000000000000ULL);
                        return prep.ctx.make_const(isZero ? 0ULL : 1ULL, 1);
                    }
                    if (nd.op == BVOp::Ite) {
                        BVNodeId bt = self(self, nd.b);
                        BVNodeId bf = self(self, nd.c);
                        const auto& nbt = prep.ctx.nodes()[bt];
                        const auto& nbf = prep.ctx.nodes()[bf];
                        if (nbf.op == BVOp::Const && nbf.imm == 0ULL) {
                            return prep.ctx.make_binary(BVOp::And, nd.a, bt, 1);
                        }
                        if (nbt.op == BVOp::Const && nbt.imm == 0ULL) {
                            return prep.ctx.make_binary(BVOp::And, prep.ctx.make_unary(BVOp::Not, nd.a, 1), bf, 1);
                        }
                        return prep.ctx.make_ite(nd.a, bt, bf);
                    }
                    return prep.ctx.make_binary(BVOp::FNe, nid, zero64, 1);
                };
                prep.goalCond = boolOfFloatRet(boolOfFloatRet, prep.retNode);
            }
        }

        for (const auto& [bnode, pname] : boundedNodes) {
            double lo = opts.floatMin;
            double hi = opts.floatMax;
            auto fit = opts.floatVarBounds.find(pname);
            if (fit != opts.floatVarBounds.end()) {
                lo = std::max(lo, fit->second.first);
                hi = std::min(hi, fit->second.second);
            }
            uint64_t loBits = 0, hiBits = 0;
            std::memcpy(&loBits, &lo, sizeof(loBits));
            std::memcpy(&hiBits, &hi, sizeof(hiBits));
            BVNodeId fge = prep.ctx.make_binary(BVOp::FGe, bnode, prep.ctx.make_const(loBits, 64), 1);
            BVNodeId fle = prep.ctx.make_binary(BVOp::FLe, bnode, prep.ctx.make_const(hiBits, 64), 1);
            prep.domainCond = prep.ctx.make_binary(BVOp::And, prep.domainCond,
                prep.ctx.make_binary(BVOp::And, fge, fle, 1), 1);
        }
        prep.goalCond = prep.ctx.make_binary(BVOp::And, prep.goalCond, prep.domainCond, 1);
        return true;
    }

    if (opts.matchReturnValue) {
        BVNodeId targetNode = prep.ctx.make_const(static_cast<uint64_t>(opts.targetReturn), 64);
        prep.goalCond = prep.ctx.make_binary(BVOp::Eq, prep.retNode, targetNode, 1);
    } else {
        prep.goalCond = prep.ctx.make_binary(BVOp::Ne, prep.retNode, zero64, 1);
    }

    for (const auto& [bnode, pname] : boundedNodes) {
        if (prep.use64Bit) {
            if (opts.isUnsigned && opts.bitWidth == 64 &&
                !opts.hasDomainMin64 && !opts.hasDomainMax64 &&
                opts.varBounds64.find(pname) == opts.varBounds64.end()) {
                continue;
            }
            if (opts.isUnsigned) {
                uint64_t lo = opts.hasDomainMin64 ? static_cast<uint64_t>(opts.domainMin64) : 0ULL;
                uint64_t hi = opts.hasDomainMax64
                    ? static_cast<uint64_t>(opts.domainMax64)
                    : ((opts.bitWidth >= 64) ? ~0ULL : ((1ULL << opts.bitWidth) - 1ULL));
                if (!opts.hasDomainMin64 && opts.domainMin > INT32_MIN && opts.domainMin >= 0) {
                    lo = std::max<uint64_t>(lo, static_cast<uint64_t>(opts.domainMin));
                }
                if (!opts.hasDomainMax64 && opts.domainMax < INT32_MAX && opts.domainMax >= 0) {
                    hi = std::min<uint64_t>(hi, static_cast<uint64_t>(opts.domainMax));
                }
                if (auto it32 = opts.varBounds.find(pname); it32 != opts.varBounds.end()) {
                    if (it32->second.first >= 0) lo = std::max<uint64_t>(lo, static_cast<uint64_t>(it32->second.first));
                    if (it32->second.second >= 0) hi = std::min<uint64_t>(hi, static_cast<uint64_t>(it32->second.second));
                }
                auto it64 = opts.varBounds64.find(pname);
                if (it64 != opts.varBounds64.end()) {
                    lo = std::max(lo, static_cast<uint64_t>(it64->second.first));
                    hi = std::min(hi, static_cast<uint64_t>(it64->second.second));
                }
                if (lo > 0ULL) {
                    BVNodeId loNode = prep.ctx.make_const(lo, 64);
                    prep.domainCond = prep.ctx.make_binary(
                        BVOp::And, prep.domainCond, prep.ctx.make_binary(BVOp::Uge, bnode, loNode, 1), 1);
                }
                if (hi < ~0ULL) {
                    BVNodeId hiNode = prep.ctx.make_const(hi, 64);
                    prep.domainCond = prep.ctx.make_binary(
                        BVOp::And, prep.domainCond, prep.ctx.make_binary(BVOp::Ule, bnode, hiNode, 1), 1);
                }
            } else {
                int64_t lo = opts.hasDomainMin64
                    ? opts.domainMin64
                    : ((opts.bitWidth >= 64) ? INT64_MIN : -(1LL << (opts.bitWidth - 1)));
                int64_t hi = opts.hasDomainMax64
                    ? opts.domainMax64
                    : ((opts.bitWidth >= 64) ? INT64_MAX : ((1LL << (opts.bitWidth - 1)) - 1LL));
                if (!opts.hasDomainMin64 && opts.domainMin > INT32_MIN) {
                    lo = std::max<int64_t>(lo, opts.domainMin);
                }
                if (!opts.hasDomainMax64 && opts.domainMax < INT32_MAX) {
                    hi = std::min<int64_t>(hi, opts.domainMax);
                }
                auto it64 = opts.varBounds64.find(pname);
                if (it64 != opts.varBounds64.end()) {
                    lo = std::max(lo, it64->second.first);
                    hi = std::min(hi, it64->second.second);
                }
                if (lo > INT64_MIN) {
                    BVNodeId loNode = prep.ctx.make_const(static_cast<uint64_t>(lo), 64);
                    prep.domainCond = prep.ctx.make_binary(
                        BVOp::And, prep.domainCond, prep.ctx.make_binary(BVOp::Sge, bnode, loNode, 1), 1);
                }
                if (hi < INT64_MAX) {
                    BVNodeId hiNode = prep.ctx.make_const(static_cast<uint64_t>(hi), 64);
                    prep.domainCond = prep.ctx.make_binary(
                        BVOp::And, prep.domainCond, prep.ctx.make_binary(BVOp::Sle, bnode, hiNode, 1), 1);
                }
            }
        } else {
            int32_t lo = opts.domainMin;
            int32_t hi = opts.domainMax;
            auto it = opts.varBounds.find(pname);
            if (it != opts.varBounds.end()) {
                lo = std::max(lo, it->second.first);
                hi = std::min(hi, it->second.second);
            }
            if (lo > INT32_MIN) {
                BVNodeId loNode = prep.ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(lo)), 64);
                prep.domainCond = prep.ctx.make_binary(
                    BVOp::And, prep.domainCond, prep.ctx.make_binary(BVOp::Sge, bnode, loNode, 1), 1);
            }
            if (hi < INT32_MAX) {
                BVNodeId hiNode = prep.ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(hi)), 64);
                prep.domainCond = prep.ctx.make_binary(
                    BVOp::And, prep.domainCond, prep.ctx.make_binary(BVOp::Sle, bnode, hiNode, 1), 1);
            }
        }
    }

    if (prep.ctx.nodes()[prep.domainCond].op != BVOp::Const ||
        prep.ctx.nodes()[prep.domainCond].imm != 1ULL) {
        prep.goalCond = prep.ctx.make_binary(BVOp::And, prep.goalCond, prep.domainCond, 1);
    }

    return true;
}

bool lowerExtraPredicate(PreparedSolverContext& prep,
                         std::string_view fnSource,
                         std::string_view virtualName,
                         BVNodeId& outRetNode,
                         std::string& errOut) {
    std::string detectedName;
    std::string norm = normalizeJsFunctionSource(fnSource, &detectedName, "__solve_extra");
    il::Module mod;
    if (!lowerSingleSourceForEquiv(norm, virtualName, mod, &errOut)) {
        return false;
    }
    const il::Function* fn = findTargetFunction(mod, detectedName);
    if (!fn) {
        errOut = "no target function found in source";
        return false;
    }
    if (std::string freeVar = freeVariableReason(mod); !freeVar.empty()) {
        errOut = "function not symbolically decidable: " + freeVar;
        return false;
    }
    std::vector<BVNodeId> callArgs;
    uint32_t argc = static_cast<uint32_t>(fn->callerParamCount());
    callArgs.reserve(argc);
    for (uint32_t i = 0; i < argc; ++i) {
        if (i < prep.argNodes.size()) callArgs.push_back(prep.argNodes[i]);
        else callArgs.push_back(prep.ctx.make_const(0, 64));
    }
    std::string reason;
    bool extraHitBound = false;
    BVNodeId extraExceeded = 0;
    if (!evalIlFunctionSymbolic(prep.ctx, mod, *fn, callArgs, true, &outRetNode, &reason, prep.heapTable.get(),
                                nullptr, &extraHitBound, nullptr, &extraExceeded)) {
        errOut = "function not symbolically decidable: " + reason;
        return false;
    }
    if (extraHitBound) {
        prep.hitLoopUnrollBound = true;
        if (extraExceeded != 0) {
            if (prep.exceededBoundNode == 0) {
                prep.exceededBoundNode = extraExceeded;
            } else {
                prep.exceededBoundNode = prep.ctx.make_binary(BVOp::Or, prep.exceededBoundNode, extraExceeded, 1);
            }
        }
    }
    return true;
}

std::string parameterHeapReadReason(const SymbolicHeapTable& heapTable,
                                    const std::vector<std::string>& paramNames) {
    for (const std::string& path : heapTable.varPaths()) {
        std::string root = path.substr(0, path.find_first_of(".["));
        if (heapTable.isAllowedRoot(root)) continue;
        std::string param;
        if (root.rfind("arg_", 0) == 0) {
            size_t idx = static_cast<size_t>(std::strtoul(root.c_str() + 4, nullptr, 10));
            param = idx < paramNames.size() ? paramNames[idx] : root;
        } else if (root == "this") {
            param = "this";
        } else {
            continue;
        }
        std::string shown = param + path.substr(root.size());
        return "parameter " + param + " is read as a string, array or object (" + shown +
               "); every parameter is a 32-bit integer here";
    }
    return {};
}

const char* solveStatusTag(SolveStatus status) {
    switch (status) {
        case SolveStatus::Sat: return "SAT";
        case SolveStatus::Unsat: return "UNSAT";
        case SolveStatus::Unknown: return "UNKNOWN";
        case SolveStatus::Error: return "ERROR";
    }
    return "UNKNOWN";
}

std::string normalizeJsFunctionSource(std::string_view raw,
                                      std::string* outFnName,
                                      std::string_view defaultName) {
    std::string_view trimmed = trimView(raw);
    if (!trimmed.empty() && trimmed.back() == ';') {
        trimmed = trimView(trimmed.substr(0, trimmed.size() - 1));
    }
    if (trimmed.size() >= 2 && trimmed.front() == '(' && trimmed.back() == ')') {
        int depth = 0;
        bool wrapsAll = true;
        char quote = 0;
        for (size_t i = 0; i < trimmed.size(); ++i) {
            char c = trimmed[i];
            if (quote != 0) {
                if (c == '\\') { ++i; continue; }
                if (c == quote) quote = 0;
                continue;
            }
            if (c == '\'' || c == '"' || c == '`') { quote = c; continue; }
            if (c == '(') ++depth;
            else if (c == ')') {
                --depth;
                if (depth == 0 && i + 1 < trimmed.size()) {
                    wrapsAll = false;
                    break;
                }
            }
        }
        if (wrapsAll) {
            trimmed = trimView(trimmed.substr(1, trimmed.size() - 2));
        }
    }

    std::string_view rest = trimmed;
    bool hasExport = false;
    if (rest.rfind("export ", 0) == 0 || rest.rfind("export\t", 0) == 0 || rest.rfind("export\n", 0) == 0) {
        hasExport = true;
        rest = trimView(rest.substr(6));
    }
    if (rest.rfind("function", 0) == 0 && (rest.size() == 8 || !isIdentChar(rest[8]))) {
        std::string_view afterFn = trimView(rest.substr(8));
        if (!afterFn.empty() && afterFn.front() == '(') {
            if (outFnName) *outFnName = std::string(defaultName);
            return "export function " + std::string(defaultName) + std::string(afterFn);
        }
        if (outFnName) {
            size_t len = 0;
            while (len < afterFn.size() && isIdentChar(afterFn[len])) ++len;
            *outFnName = std::string(afterFn.substr(0, len));
        }
        if (hasExport || trimmed.find("export ") != std::string_view::npos) {
            return std::string(trimmed);
        }
        return "export " + std::string(trimmed);
    }

    size_t arrowPos = findTopLevelFatArrow(trimmed);
    if (arrowPos != std::string_view::npos) {
        std::string_view paramsPart = trimView(trimmed.substr(0, arrowPos));
        std::string_view bodyPart = trimView(trimmed.substr(arrowPos + 2));
        std::string paramsList;
        if (paramsPart.size() >= 2 && paramsPart.front() == '(' && paramsPart.back() == ')') {
            paramsList = std::string(paramsPart);
        } else {
            paramsList = "(" + std::string(paramsPart) + ")";
        }
        if (outFnName) *outFnName = std::string(defaultName);
        if (!bodyPart.empty() && bodyPart.front() == '{') {
            return "export function " + std::string(defaultName) + paramsList + " " + std::string(bodyPart);
        }
        return "export function " + std::string(defaultName) + paramsList + " { return (" +
               std::string(bodyPart) + "); }";
    }

    return std::string(raw);
}

void populateSolverResultModels(const PreparedSolverContext& prep,
                                const std::vector<uint64_t>& model,
                                SolveResult& result) {
    auto readScalar = [&](uint32_t vi) -> int64_t {
        uint64_t raw = (vi < model.size()) ? model[vi] : 0ULL;
        if (prep.use64Bit) return static_cast<int64_t>(raw);
        return static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(raw)));
    };
    result.args.resize(prep.numParams, 0);
    for (uint32_t i = 0; i < prep.numParams; ++i) {
        const std::string& pname = prep.paramNames[i];
        uint32_t vi = prep.scalarVarIdx[i];
        if (vi != UINT32_MAX) {
            result.args[i] = readScalar(vi);
            result.modelMap[pname] = result.args[i];
        } else if (auto itA = prep.arrayVarIndices.find(pname); itA != prep.arrayVarIndices.end()) {
            std::vector<int64_t> arrVals;
            arrVals.reserve(itA->second.size());
            for (uint32_t evi : itA->second) arrVals.push_back(readScalar(evi));
            result.arrayModels[pname] = std::move(arrVals);
        } else if (auto itS = prep.stringVarIndices.find(pname); itS != prep.stringVarIndices.end()) {
            int64_t rawLen = (itS->second.lenVarIdx < model.size()) ? static_cast<int64_t>(model[itS->second.lenVarIdx]) : 0;
            size_t len = static_cast<size_t>(std::clamp<int64_t>(rawLen, 0, static_cast<int64_t>(itS->second.charVarIdx.size())));
            std::string s;
            s.reserve(len);
            for (size_t k = 0; k < len; ++k) {
                uint32_t cvi = itS->second.charVarIdx[k];
                uint64_t ch = (cvi < model.size()) ? (model[cvi] & 0x7FULL) : 0ULL;
                s.push_back(static_cast<char>(ch));
            }
            result.stringModels[pname] = std::move(s);
        } else if (auto itO = prep.objectVarIndices.find(pname); itO != prep.objectVarIndices.end()) {
            std::unordered_map<std::string, int64_t> objMap;
            for (const auto& [field, fvi] : itO->second) {
                objMap[field] = readScalar(fvi);
            }
            result.objectModels[pname] = std::move(objMap);
        }
    }
    result.returnValue = static_cast<int64_t>(prep.ctx.eval_concrete(prep.retNode, model));
}

BVNodeId effectiveGoalWithLoopGuard(PreparedSolverContext& prep, BVNodeId rawGoal) {
    if (!prep.hitLoopUnrollBound || prep.exceededBoundNode == 0) return rawGoal;
    return prep.ctx.make_binary(BVOp::And, rawGoal, prep.ctx.make_unary(BVOp::Not, prep.exceededBoundNode, 1), 1);
}

bool isLoopUnrollDomainExhausted(PreparedSolverContext& prep, const SolveOptions& opts,
                                 bool* outCertified) {
    if (outCertified) *outCertified = true;
    if (!prep.hitLoopUnrollBound || prep.exceededBoundNode == 0) return false;
    BVNodeId excInDom = prep.ctx.make_binary(BVOp::And, prep.domainCond, prep.exceededBoundNode, 1);
    SolveOutcome::Status st = SolveOutcome::Unknown;
    if (opts.timeoutMs == 0) {
        CertifiedSolveSummary sum = solveNonzeroCertifiedFirst(
            prep.ctx, excInDom, opts.maxConflicts, opts.requireCertifiedProof);
        st = sum.outcome.status;
        if (outCertified) *outCertified = sum.certified;
    } else {
        BVIncrementalSolver inc(prep.ctx);
        if (!inc.assert_true(excInDom)) st = SolveOutcome::Unsat;
        else st = inc.solve({}, opts.maxConflicts, opts.timeoutMs).status;
        if (outCertified) *outCertified = false;
    }
    return st != SolveOutcome::Unsat;
}

SolveResult solveJsFunction(std::string_view fnSource, const SolveOptions& opts) {
    if (opts.floatParams || !opts.minimizeExprSource.empty() || !opts.maximizeExprSource.empty() ||
        !opts.softConstraints.empty() || !opts.namedConstraints.empty()) {
        return solveJsFunctionExtended(fnSource, opts);
    }

    auto t0 = std::chrono::steady_clock::now();
    SolveResult result;

    PreparedSolverContext prep;
    std::string errMsg;
    if (!prepareSolverContext(fnSource, opts, prep, errMsg)) {
        result.status = SolveStatus::Error;
        result.error = std::move(errMsg);
        return result;
    }

    result.paramNames = prep.paramNames;
    BVNodeId effGoal = effectiveGoalWithLoopGuard(prep, prep.goalCond);
    std::vector<uint64_t> model;
    SolveOutcome::Status st = SolveOutcome::Unknown;

    if (opts.timeoutMs == 0 && !opts.minimizeResult) {
        CertifiedSolveSummary satSum = solveNonzeroCertifiedFirst(
            prep.ctx, effGoal, opts.maxConflicts, opts.requireCertifiedProof);
        st = satSum.outcome.status;
        model = std::move(satSum.outcome.model);
        result.proofCertified = satSum.certified;
        result.proofCertKind = certKindTag(satSum.certKind);
        result.proofStepsChecked = satSum.proofStepsChecked;
    } else if (opts.requireCertifiedProof) {
        auto t1 = std::chrono::steady_clock::now();
        result.solveTimeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        result.status = SolveStatus::Unknown;
        result.proofCertified = false;
        result.error = "certified proof mode does not support timeoutMs or minimizeResult incremental path";
        return result;
    } else {
        BVIncrementalSolver inc(prep.ctx);
        if (!inc.assert_true(effGoal)) {
            st = SolveOutcome::Unsat;
        } else {
            auto satRes = inc.solve({}, opts.maxConflicts, opts.timeoutMs);
            st = satRes.status;
            if (st == SolveOutcome::Sat) {
                model = std::move(satRes.model);
                if (model.size() < prep.ctx.vars().size()) model.resize(prep.ctx.vars().size(), 0);
                refineModelIncremental(prep, inc, effGoal, opts, model);
            }
        }
    }

    bool loopCheckCertified = true;
    if (st == SolveOutcome::Unsat && isLoopUnrollDomainExhausted(prep, opts, &loopCheckCertified)) {
        auto t1 = std::chrono::steady_clock::now();
        result.solveTimeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        result.status = SolveStatus::Unknown;
        result.proofCertified = false;
        result.proofCertKind.clear();
        result.proofStepsChecked = 0;
        result.error = "loop unroll bound exceeded on domain";
        return result;
    }
    if (st == SolveOutcome::Unsat && !loopCheckCertified) {
        result.proofCertified = false;
        result.proofCertKind = "heuristic_unchecked";
        result.proofStepsChecked = 0;
    }

    auto t1 = std::chrono::steady_clock::now();
    result.solveTimeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    if (st == SolveOutcome::Unsat) {
        result.status = SolveStatus::Unsat;
        return result;
    }
    if (st != SolveOutcome::Sat) {
        result.status = SolveStatus::Unknown;
        result.error = "SMT solver returned UNKNOWN";
        return result;
    }

    result.status = SolveStatus::Sat;
    if (model.size() < prep.ctx.vars().size()) model.resize(prep.ctx.vars().size(), 0);
    populateSolverResultModels(prep, model, result);
    return result;
}

SolveAllResult solveAllJsFunction(std::string_view fnSource,
                                  size_t maxSolutions,
                                  const SolveOptions& opts) {
    SolveAllResult result;
    PreparedSolverContext prep;
    std::string errMsg;
    if (!prepareSolverContext(fnSource, opts, prep, errMsg)) {
        result.stop = SolveStatus::Error;
        result.error = std::move(errMsg);
        return result;
    }
    result.paramNames = prep.paramNames;
    result.stop = SolveStatus::Sat;
    if (maxSolutions == 0) return result;

    std::vector<uint32_t> blockVarIndices;
    for (uint32_t i = 0; i < prep.numParams; ++i) {
        if (prep.scalarVarIdx[i] != UINT32_MAX) {
            blockVarIndices.push_back(prep.scalarVarIdx[i]);
        } else {
            const auto& elemIdx = prep.arrayVarIndices[prep.paramNames[i]];
            blockVarIndices.insert(blockVarIndices.end(), elemIdx.begin(), elemIdx.end());
        }
    }

    BVIncrementalSolver inc(prep.ctx);
    if (!inc.assert_true(prep.goalCond)) {
        result.stop = SolveStatus::Unsat;
        return result;
    }

    for (size_t k = 0; k < maxSolutions; ++k) {
        auto satRes = inc.solve({}, opts.maxConflicts, opts.timeoutMs);
        if (satRes.status == SolveOutcome::Unsat) {
            result.stop = SolveStatus::Unsat;
            break;
        }
        if (satRes.status != SolveOutcome::Sat) {
            result.stop = SolveStatus::Unknown;
            break;
        }

        std::vector<uint64_t> model = std::move(satRes.model);
        if (model.size() < prep.ctx.vars().size()) model.resize(prep.ctx.vars().size(), 0);
        refineModelIncremental(prep, inc, prep.goalCond, opts, model);

        std::vector<int64_t> tuple(prep.numParams, 0);
        for (uint32_t i = 0; i < prep.numParams; ++i) {
            uint32_t vi = prep.scalarVarIdx[i];
            if (vi != UINT32_MAX) {
                if (prep.use64Bit) {
                    tuple[i] = static_cast<int64_t>(model[vi]);
                } else {
                    int32_t s32 = static_cast<int32_t>(static_cast<uint32_t>(model[vi]));
                    tuple[i] = static_cast<int64_t>(s32);
                    model[vi] = static_cast<uint64_t>(static_cast<uint32_t>(s32));
                }
            }
        }
        result.solutions.push_back(std::move(tuple));
        if (blockVarIndices.empty()) {
            result.stop = SolveStatus::Unsat;
            break;
        }
        if (!inc.block_model(blockVarIndices, model)) {
            result.stop = SolveStatus::Unsat;
            break;
        }
    }
    return result;
}

bool evalConcreteJsFunction(std::string_view fnSource,
                            const std::vector<int64_t>& args,
                            int64_t* outReturn,
                            std::string* errorOut,
                            std::string_view fnFilter,
                            ConcreteResultKind* outKind,
                            size_t* outParamCount) {
    SolveOptions opts;
    opts.fnName = std::string(fnFilter);
    PreparedSolverContext prep;
    std::string errMsg;
    if (!prepareSolverContext(fnSource, opts, prep, errMsg)) {
        if (errorOut) *errorOut = errMsg;
        return false;
    }
    std::vector<uint64_t> model(prep.ctx.vars().size(), 0);
    for (uint32_t i = 0; i < prep.numParams && i < args.size(); ++i) {
        if (prep.scalarVarIdx[i] != UINT32_MAX) {
            int32_t s32 = static_cast<int32_t>(args[i]);
            model[prep.scalarVarIdx[i]] = static_cast<uint64_t>(static_cast<uint32_t>(s32));
        }
    }
    int64_t retVal = static_cast<int64_t>(prep.ctx.eval_concrete(prep.retNode, model));
    if (outReturn) *outReturn = retVal;
    if (outKind) *outKind = static_cast<ConcreteResultKind>(prep.ctx.eval_concrete(prep.retKind, model));
    if (outParamCount) *outParamCount = prep.numParams;
    return true;
}

}  // namespace bronze::check
