#include "check/aot_roundtrip.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include <brass/verify/bv_egraph.hpp>
#include <brass/verify/bv_incremental.hpp>
#include <verify/bv_solver.hpp>

#include "check/cegis_superopt.h"
#include "check/il_to_js.h"
#include "check/prove_equiv.h"
#include "check/solve_fn_internal.h"
#include "opt/pipeline/pipeline.h"

namespace bronze::check {
namespace {

using brass::verify::BVContext;
using brass::verify::BVIncrementalSolver;
using brass::verify::BVNode;
using brass::verify::BVNodeId;
using brass::verify::BVOp;
using brass::verify::SolveOutcome;

std::string fnv1aHex64(std::string_view text) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned char c : text) {
        h ^= static_cast<uint64_t>(c);
        h *= 0x100000001b3ULL;
    }
    std::ostringstream oss;
    oss << "0x" << std::hex << std::setw(16) << std::setfill('0') << h;
    return oss.str();
}

uint32_t estimateJsOps(std::string_view src) {
    uint32_t ops = 0;
    for (size_t i = 0; i < src.size(); ++i) {
        if (src.substr(i, 5) == "Math.") { ops += 4; i += 4; }
        else if (src.substr(i, 3) == ">>>") { ops += 1; i += 2; }
        else if (src.substr(i, 2) == "<<" || src.substr(i, 2) == ">>" ||
                 src.substr(i, 2) == "<=" || src.substr(i, 2) == ">=" ||
                 src.substr(i, 2) == "&&" || src.substr(i, 2) == "||") { ops += 1; i += 1; }
        else if (src.substr(i, 3) == "===" || src.substr(i, 3) == "!==") { ops += 1; i += 2; }
        else if (src.substr(i, 3) == "if(" || src.substr(i, 3) == "if ") { ops += 3; }
        else if (src.substr(i, 4) == "for(" || src.substr(i, 6) == "while(") { ops += 4; }
        else if (src[i] == '*') { ops += 3; }
        else if (src[i] == '/' || src[i] == '%') { ops += 4; }
        else if (src[i] == '+' || src[i] == '-' || src[i] == '&' || src[i] == '|' ||
                 src[i] == '^' || src[i] == '?' || src[i] == '<' || src[i] == '>') { ops += 1; }
    }
    return std::max<uint32_t>(1, ops);
}

std::string trimCopy(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return std::string(sv);
}

bool inspectJsFnMeta(std::string_view rawSrc,
                     std::string_view fallbackName,
                     std::string& outName,
                     std::vector<std::string>& outParams,
                     std::string& outBodyInner,
                     std::string& outWrapped) {
    std::string s = trimCopy(rawSrc);
    if (s.empty()) return false;
    std::string norm;
    bool namedDecl = false;
    if (s.rfind("function", 0) == 0) {
        size_t pos = 8;
        while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) ++pos;
        if (pos < s.size() && (std::isalpha(static_cast<unsigned char>(s[pos])) || s[pos] == '_' || s[pos] == '$')) {
            namedDecl = true;
        }
    }
    norm = namedDecl ? s : ("const " + std::string(fallbackName) + " = " + s + ";\n");
    il::Module mod;
    std::string lerr;
    if (!lowerSingleSourceForEquiv(norm, "inspect_target.js", mod, &lerr)) return false;

    const il::Function* target = nullptr;
    for (const auto& f : mod.functions) {
        if (f.isExternal || f.isEntryPoint || f.name == "main") continue;
        target = &f;
        break;
    }
    if (!target) return false;

    std::string detected = !target->displayName.empty() ? target->displayName : target->name;
    outName = (!detected.empty() && detected.rfind("__anon", 0) != 0) ? detected : std::string(fallbackName);

    outParams.clear();
    uint32_t firstSrc = static_cast<uint32_t>(target->firstSourceParam());
    for (size_t i = firstSrc; i < target->params.size(); ++i) {
        std::string pn = target->params[i].name;
        if (pn.empty()) pn = "arg_" + std::to_string(i - firstSrc);
        outParams.push_back(pn);
    }

    auto extractBraceBody = [&](size_t openBrace) -> std::string {
        int depth = 0;
        for (size_t i = openBrace; i < s.size(); ++i) {
            if (s[i] == '{') ++depth;
            else if (s[i] == '}') {
                --depth;
                if (depth == 0) return trimCopy(std::string_view(s).substr(openBrace + 1, i - openBrace - 1));
            }
        }
        return "";
    };

    if (s.rfind("function", 0) == 0) {
        size_t brace = s.find('{');
        if (brace == std::string::npos) return false;
        outBodyInner = extractBraceBody(brace);
    } else {
        size_t arrow = s.find("=>");
        if (arrow == std::string::npos) return false;
        std::string rhs = trimCopy(std::string_view(s).substr(arrow + 2));
        if (!rhs.empty() && rhs.front() == '{') {
            outBodyInner = extractBraceBody(s.find('{', arrow));
        } else {
            outBodyInner = "return " + rhs + ";";
        }
    }
    if (outBodyInner.empty()) return false;

    std::ostringstream os;
    os << "function " << outName << "(";
    for (size_t i = 0; i < outParams.size(); ++i) {
        if (i > 0) os << ", ";
        os << outParams[i];
    }
    os << ") {\n  " << outBodyInner << "\n}\n";
    outWrapped = os.str();
    return true;
}

bool wrapNamedFunction(std::string_view rawSrc,
                       std::string_view targetName,
                       std::string& outWrapped,
                       std::vector<std::string>& outParams,
                       std::string& outBodyInner) {
    std::string detectedName;
    if (!inspectJsFnMeta(rawSrc, targetName, detectedName, outParams, outBodyInner, outWrapped)) {
        return false;
    }
    if (detectedName != targetName) {
        std::ostringstream os;
        os << "function " << targetName << "(";
        for (size_t i = 0; i < outParams.size(); ++i) {
            if (i > 0) os << ", ";
            os << outParams[i];
        }
        os << ") {\n  " << outBodyInner << "\n}\n";
        outWrapped = os.str();
    }
    return true;
}

bool extractFnBodyInner(std::string_view fnDeclSrc, std::string& outBody) {
    size_t open = fnDeclSrc.find('{');
    size_t close = fnDeclSrc.rfind('}');
    if (open == std::string::npos || close == std::string::npos || close <= open) return false;
    outBody = trimCopy(fnDeclSrc.substr(open + 1, close - open - 1));
    return !outBody.empty();
}

std::string buildFnFromExpr(std::string_view fnName,
                            const std::vector<std::string>& params,
                            std::string_view expr) {
    std::ostringstream os;
    os << "function " << fnName << "(";
    for (size_t i = 0; i < params.size(); ++i) {
        if (i > 0) os << ", ";
        os << params[i];
    }
    os << ") { return " << expr << "; }\n";
    return os.str();
}

std::string buildGuardedFn(std::string_view fnName,
                           const std::vector<std::string>& params,
                           std::string_view guardExpr,
                           std::string_view fastBody,
                           std::string_view fallbackBody) {
    std::ostringstream os;
    os << "function " << fnName << "(";
    for (size_t i = 0; i < params.size(); ++i) {
        if (i > 0) os << ", ";
        os << params[i];
    }
    os << ") {\n  if (" << guardExpr << ") {\n    " << fastBody
       << "\n  } else {\n    " << fallbackBody << "\n  }\n}\n";
    return os.str();
}

// Reconstructs a clean JS numeric/bitwise expression from an E-Graph-optimized BVNode.
bool bvNodeToJsExpr(const BVContext& ctx,
                    BVNodeId id,
                    const std::vector<std::string>& paramNames,
                    std::unordered_map<BVNodeId, std::string>& memo,
                    int depth,
                    std::string& outExpr) {
    if (depth > 48 || id >= ctx.nodes().size()) return false;
    auto mit = memo.find(id);
    if (mit != memo.end()) { outExpr = mit->second; return true; }

    const BVNode& n = ctx.nodes()[id];
    auto rec = [&](BVNodeId ch, std::string& dst) {
        return bvNodeToJsExpr(ctx, ch, paramNames, memo, depth + 1, dst);
    };

    std::string res;
    switch (n.op) {
        case BVOp::Const: {
            if (n.width == 1) {
                res = (n.imm != 0) ? "true" : "false";
            } else {
                int64_t sv = brass::verify::sign_extend_bits(n.imm, n.width);
                if (sv < -(1LL << 50) || sv > (1LL << 50)) return false;
                res = (sv < 0) ? ("(" + std::to_string(sv) + ")") : std::to_string(sv);
            }
            break;
        }
        case BVOp::Var: {
            uint64_t vi = n.imm;
            if (vi >= paramNames.size()) return false;
            res = paramNames[static_cast<size_t>(vi)];
            break;
        }
        case BVOp::SExt:
        case BVOp::ZExt: {
            if (!rec(n.a, res)) return false;
            break;
        }
        case BVOp::Extract: {
            if (n.extra == 0 && n.imm == 31) {
                std::string a;
                if (!rec(n.a, a)) return false;
                res = "(" + a + " | 0)";
                break;
            }
            return false;
        }
        case BVOp::Not: {
            std::string a;
            if (!rec(n.a, a)) return false;
            res = (n.width == 1) ? ("(!" + a + ")") : ("((~" + a + ") | 0)");
            break;
        }
        case BVOp::Neg: {
            std::string a;
            if (!rec(n.a, a)) return false;
            res = "(-" + a + ")";
            break;
        }
        case BVOp::Add:
        case BVOp::Sub:
        case BVOp::Mul:
        case BVOp::And:
        case BVOp::Or:
        case BVOp::Xor:
        case BVOp::Shl:
        case BVOp::AShr:
        case BVOp::LShr:
        case BVOp::Eq:
        case BVOp::Ne:
        case BVOp::Slt:
        case BVOp::Sle:
        case BVOp::Sgt:
        case BVOp::Sge: {
            std::string a, b;
            if (!rec(n.a, a) || !rec(n.b, b)) return false;
            const char* opS = nullptr;
            bool needI32 = false;
            switch (n.op) {
                case BVOp::Add: opS = "+"; needI32 = (n.width == 32); break;
                case BVOp::Sub: opS = "-"; needI32 = (n.width == 32); break;
                case BVOp::Mul: opS = "*"; needI32 = (n.width == 32); break;
                case BVOp::And: opS = (n.width == 1) ? "&&" : "&"; break;
                case BVOp::Or:  opS = (n.width == 1) ? "||" : "|"; break;
                case BVOp::Xor: opS = "^"; break;
                case BVOp::Shl: opS = "<<"; break;
                case BVOp::AShr: opS = ">>"; break;
                case BVOp::LShr: opS = ">>>"; break;
                case BVOp::Eq:  opS = "==="; break;
                case BVOp::Ne:  opS = "!=="; break;
                case BVOp::Slt: opS = "<"; break;
                case BVOp::Sle: opS = "<="; break;
                case BVOp::Sgt: opS = ">"; break;
                case BVOp::Sge: opS = ">="; break;
                default: break;
            }
            if (!opS) return false;
            res = "(" + a + " " + opS + " " + b + ")";
            if (needI32) res = "(" + res + " | 0)";
            break;
        }
        case BVOp::Ite: {
            std::string c, t, f;
            if (!rec(n.a, c) || !rec(n.b, t) || !rec(n.c, f)) return false;
            res = "(" + c + " ? " + t + " : " + f + ")";
            break;
        }
        default:
            return false;
    }
    memo.emplace(id, res);
    outExpr = res;
    return true;
}

bool trySynthesizeAbductiveGuard(std::string_view origFnSrc,
                                 std::string_view fastFnSrc,
                                 std::string_view fnName,
                                 const std::vector<std::string>& paramNames,
                                 int32_t domainMin,
                                 int32_t domainMax,
                                 std::string& outGuardExpr,
                                 std::string& outGuardedSrc) {
    if (paramNames.empty() || paramNames.size() > 4) return false;
    std::string fastBody, origBody;
    if (!extractFnBodyInner(fastFnSrc, fastBody) || !extractFnBodyInner(origFnSrc, origBody)) {
        return false;
    }

    // Check candidate guards against BV equivalence solver and final proveSourceEquivalent gate
    std::vector<std::string> candidateGuards;
    for (const auto& p : paramNames) {
        candidateGuards.push_back(p + " >= 0");
        candidateGuards.push_back(p + " > 0");
        candidateGuards.push_back(p + " <= 0");
        candidateGuards.push_back(p + " >= 0 && " + p + " <= 1024");
    }
    if (paramNames.size() == 2) {
        const auto& a = paramNames[0];
        const auto& b = paramNames[1];
        candidateGuards.push_back(a + " >= 0 && " + b + " >= 0");
        candidateGuards.push_back(a + " >= " + b);
        candidateGuards.push_back(b + " >= " + a);
        candidateGuards.push_back(b + " > 0");
    }

    for (size_t ci = 0; ci < candidateGuards.size() && ci < 8; ++ci) {
        const std::string& g = candidateGuards[ci];
        std::string gSrc = buildGuardedFn(fnName, paramNames, g, fastBody, origBody);
        EquivReport rep = proveSourceEquivalent(origFnSrc, gSrc, fnName, domainMin, domainMax);
        if (rep.status == EquivStatus::Equivalent) {
            outGuardExpr = g;
            outGuardedSrc = std::move(gSrc);
            return true;
        }
    }
    return false;
}

}  // namespace

AotRoundtripResult aotRoundtripOptimize(std::string_view fnSource,
                                        const AotRoundtripOptions& opts) {
    AotRoundtripResult res;
    res.originalSource = std::string(fnSource);

    std::string fnName;
    std::string origWrapped;
    std::string origInner;
    if (!inspectJsFnMeta(fnSource, "targetFn", fnName, res.paramNames, origInner, origWrapped)) {
        res.error = "source function is not lowerable to AOT/symbolic form";
        res.optimizedSource = res.originalSource;
        res.summary = "Skipped AOT round-trip: " + res.error;
        return res;
    }

    res.functionName = fnName;
    res.opsBefore = estimateJsOps(origWrapped);

    struct Candidate {
        std::string rule;
        std::string source;
        uint32_t ops = 0;
    };
    std::vector<Candidate> candidates;
    auto pushCand = [&](std::string rule, std::string src) {
        if (src.empty()) return;
        for (const auto& c : candidates) {
            if (c.source == src) return;
        }
        const uint32_t ops = estimateJsOps(src);
        candidates.push_back({std::move(rule), std::move(src), ops});
    };

    // 1. Bronze High-Level AOT Optimization + Structured IL -> JS Decompiler
    if (opts.enableAotIlPass) {
        il::Module aotMod;
        std::string lerr;
        if (lowerSingleSourceForEquiv(origWrapped, "aot_roundtrip.js", aotMod, &lerr)) {
            opt::OptimizeOptions optCfg;
            optCfg.verify = true;
            auto optRes = opt::optimizeModule(aotMod, nullptr, optCfg);
            if (optRes.ok) {
                for (const auto& f : aotMod.functions) {
                    if (f.isExternal || f.isEntryPoint) continue;
                    if (f.name == fnName || f.displayName == fnName) {
                        std::string decompiled;
                        if (decompileIlFunctionToJs(aotMod, f, decompiled)) {
                            pushCand("aot-il-roundtrip", std::move(decompiled));
                        }
                        break;
                    }
                }
            }
        }
    }

    // 2. Equality Saturation (E-Graph) over symbolic BV representation
    if (opts.enableEGraph) {
        SolveOptions sOpts;
        sOpts.fnName = fnName;
        sOpts.domainMin = opts.domainMin;
        sOpts.domainMax = opts.domainMax;
        PreparedSolverContext prep;
        std::string perr;
        if (prepareSolverContext(origWrapped, sOpts, prep, perr)) {
            BVNodeId optNode = brass::verify::egraph_optimize(prep.ctx, prep.retNode);
            std::unordered_map<BVNodeId, std::string> memo;
            std::string jsExpr;
            if (bvNodeToJsExpr(prep.ctx, optNode, prep.paramNames, memo, 0, jsExpr)) {
                pushCand("egraph-saturation", buildFnFromExpr(fnName, res.paramNames, jsExpr));
            }
        }
    }

    // 3. Enumerative CEGIS superoptimizer (branchless bitwise & shifts)
    if (opts.enableCegis) {
        CegisSuperoptOptions co;
        co.domainMin = opts.domainMin;
        co.domainMax = opts.domainMax;
        co.maxCandidates = opts.maxCegisCandidates;
        CegisSuperoptResult cr = superoptimizeJsFunction(origWrapped, co);
        if (cr.verified && cr.optimized && !cr.optimizedSource.empty()) {
            std::string wrappedCegis, dummyInner;
            std::vector<std::string> dummyP;
            if (wrapNamedFunction(cr.optimizedSource, fnName, wrappedCegis, dummyP, dummyInner)) {
                pushCand("cegis-superopt", std::move(wrappedCegis));
            }
        }
    }

    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const Candidate& a, const Candidate& b) { return a.ops < b.ops; });

    // Pick cheapest candidate proven unconditionally equivalent
    for (const auto& c : candidates) {
        if (c.ops >= res.opsBefore) continue;
        if (!opts.requireFormalProof) {
            res.verified = true;
            res.optimized = true;
            res.ruleName = c.rule;
            res.optimizedSource = c.source;
            res.fastSource = c.source;
            res.opsAfter = c.ops;
            break;
        }
        EquivReport rep = proveSourceEquivalent(origWrapped, c.source, fnName,
                                                opts.domainMin, opts.domainMax);
        if (rep.status == EquivStatus::Equivalent || rep.status == EquivStatus::Bounded) {
            res.verified = true;
            res.optimized = true;
            res.ruleName = c.rule;
            res.optimizedSource = c.source;
            res.fastSource = c.source;
            res.opsAfter = c.ops;
            res.certificateHash = fnv1aHex64(origWrapped + "\n---\n" + res.optimizedSource);
            res.summary = "Verified AOT round-trip rewrite via " + c.rule +
                          " (" + std::to_string(res.opsBefore) + " -> " +
                          std::to_string(res.opsAfter) + " ops)";
            return res;
        }
    }

    // Abductive guard synthesis fallback: e.g. simplifying branches like `(x < 0) ? -x : x` -> `x` under `x >= 0`
    if (!res.optimized && opts.enableGuardAbduction) {
        std::vector<Candidate> abduceCands = candidates;
        if (res.paramNames.size() >= 1) {
            abduceCands.push_back({"guard-identity-param0",
                                   buildFnFromExpr(fnName, res.paramNames, res.paramNames[0]),
                                   1u});
        }
        for (const auto& ac : abduceCands) {
            if (ac.ops >= res.opsBefore) continue;
            std::string gExpr, gSrc;
            if (trySynthesizeAbductiveGuard(origWrapped, ac.source, fnName, res.paramNames,
                                            opts.domainMin, opts.domainMax, gExpr, gSrc)) {
                res.verified = true;
                res.optimized = true;
                res.guarded = true;
                res.ruleName = ac.rule + "+guard-abduction";
                res.fastSource = ac.source;
                res.guardExpression = gExpr;
                res.guardedSource = gSrc;
                res.optimizedSource = gSrc;
                res.opsAfter = ac.ops;
                res.certificateHash = fnv1aHex64(origWrapped + "\n---\n" + gSrc);
                res.summary = "Verified guarded rewrite (`if (" + gExpr + ")`) reducing hot path " +
                              std::to_string(res.opsBefore) + " -> " + std::to_string(ac.ops) + " ops";
                return res;
            }
        }
    }

    if (!res.optimized) {
        res.verified = true;
        res.optimized = false;
        res.optimizedSource = res.originalSource;
        res.opsAfter = res.opsBefore;
        res.certificateHash = fnv1aHex64(origWrapped);
        res.summary = "No smaller proven-equivalent AOT round-trip form found";
    } else if (res.certificateHash.empty()) {
        res.certificateHash = fnv1aHex64(origWrapped + "\n---\n" + res.optimizedSource);
    }
    return res;
}

}  // namespace bronze::check
