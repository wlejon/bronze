#include "check/prove_equiv_heap.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <set>
#include <unordered_set>

namespace bronze::check {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;

namespace {

// A global of the host (`globalThis`, `Math`, a name the module does not
// define), held as `__fn_<name>`: not the function's own, as a module
// function's object (`__fn_<index>`) is. Its fields are the host's.
}  // namespace

bool isHostGlobalPath(const std::string& path) {
    if (path.rfind("__fn_", 0) != 0) return false;
    const size_t end = path.find_first_of(".[", 5);
    const std::string name = path.substr(5, end == std::string::npos ? std::string::npos : end - 5);
    return !name.empty() && name.find_first_not_of("0123456789") != std::string::npos;
}

namespace {

bool isLocalRootPath(const std::string& path) {
    return path.rfind("__local_", 0) == 0 || (path.rfind("__fn_", 0) == 0 && !isHostGlobalPath(path)) ||
           path.rfind("__module_this", 0) == 0;
}

}  // namespace

bool parseSymbolicIdxPath(const std::string& path, std::string& outBase, BVNodeId& outIdxNode) {
    auto lb = path.rfind("[@");
    if (lb == std::string::npos || path.back() != ']') return false;
    std::string numStr = path.substr(lb + 2, path.size() - (lb + 3));
    if (numStr.empty()) return false;
    char* endPtr = nullptr;
    unsigned long val = std::strtoul(numStr.c_str(), &endPtr, 10);
    if (!endPtr || *endPtr != '\0') return false;
    outBase = path.substr(0, lb);
    outIdxNode = static_cast<BVNodeId>(val);
    return true;
}

BVNodeId SymbolicHeapTable::getInitialVal(const std::string& path) {
    auto it = initialVals_.find(path);
    if (it != initialVals_.end()) return it->second;
    BVNodeId var64 = floatMode_ ? ctx_.make_var("heap:" + path, 64, /*is_float=*/true)
                                : ctx_.make_sext(ctx_.make_var("heap:" + path, 32), 32);
    initialVals_[path] = var64;
    varPaths_.push_back(path);
    varNodes_.push_back(var64);
    return var64;
}

BVNodeId SymbolicHeapTable::getBoundedLenVal(const std::string& path, bool isString) {
    if (isString) usedBoundedStringLen_ = true;
    else usedBoundedArrayLen_ = true;
    boundedLenPaths_.insert(path);
    auto dot = path.rfind(".length");
    if (dot != std::string::npos) {
        if (isString) stringRoots_.insert(path.substr(0, dot));
        else arrayRoots_.insert(path.substr(0, dot));
    }
    return getInitialVal(path);
}

BVNodeId SymbolicHeapTable::getCharCodeVal(const std::string& path) {
    usedBoundedStringLen_ = true;
    charCodePaths_.insert(path);
    return getInitialVal(path);
}

void SymbolicHeapTable::markStringRoot(const std::string& basePath) {
    if (basePath.empty()) return;
    stringRoots_.insert(basePath);
    usedBoundedStringLen_ = true;
}

void SymbolicHeapTable::markArrayRoot(const std::string& basePath) {
    if (basePath.empty()) return;
    arrayRoots_.insert(basePath);
    usedBoundedArrayLen_ = true;}

void SymbolicHeapTable::seedFixedArray(const std::string& basePath,
                                       uint32_t len,
                                       const std::vector<BVNodeId>& elemNodes) {
    if (basePath.empty()) return;
    arrayRoots_.insert(basePath);
    allowedRoots_.insert(basePath);
    fixedArrayLens_[basePath] = len;
    initialVals_[basePath + ".length"] = ctx_.make_const(len, 64);
    for (uint32_t i = 0; i < len && i < elemNodes.size(); ++i) {
        initialVals_[basePath + "." + std::to_string(i)] = elemNodes[i];
    }
}

void SymbolicHeapTable::seedFixedString(const std::string& basePath,
                                        BVNodeId lenNode,
                                        const std::vector<BVNodeId>& charNodes) {
    if (basePath.empty()) return;
    stringRoots_.insert(basePath);
    allowedRoots_.insert(basePath);
    initialVals_[basePath + ".length"] = lenNode;
    BVNodeId zero64 = ctx_.make_const(0, 64);
    for (size_t i = 0; i < kMaxBoundedSeqLen; ++i) {
        initialVals_[basePath + "." + std::to_string(i)] = (i < charNodes.size()) ? charNodes[i] : zero64;
    }
}

void SymbolicHeapTable::seedObjectField(const std::string& basePath,
                                        const std::string& field,
                                        BVNodeId valNode) {
    if (basePath.empty() || field.empty()) return;
    allowedRoots_.insert(basePath);
    initialVals_[basePath + "." + field] = valNode;
}

void SymbolicHeapTable::seedSymbolicArray(const std::string& basePath,
                                          uint32_t idxWidth,
                                          uint32_t elemWidth) {
    if (basePath.empty() || symArrayVars_.count(basePath)) return;
    arrayRoots_.insert(basePath);
    symArrayVars_[basePath] = ctx_.make_array_var("symarr_" + basePath, idxWidth, elemWidth);
}

void SymbolicHeapTable::addModuleNames(const il::Module& mod) {
    for (const auto& f : mod.functions) {
        if (f.isExternal || f.isEntryPoint || f.name == "main") continue;
        moduleNames_.emplace_back(f.name, f.displayName);
    }
}

void SymbolicHeapTable::noteModuleObjects(uint32_t count, const std::string& signature) {
    if (!moduleObjNoted_) {
        moduleObjNoted_ = true;
        moduleObjSignature_ = signature;
    } else if (signature != moduleObjSignature_ || count != moduleObjCount_) {
        moduleObjectsDiffer_ = true;
    }
    moduleObjCount_ = std::max(moduleObjCount_, count);
}

bool SymbolicHeapTable::isModuleObjectPath(const std::string& path) const {
    return path.rfind("__mod_", 0) == 0;
}

bool SymbolicHeapTable::comparedPath(const std::string& path) const {
    return !isLocalRootPath(path) || isModuleObjectPath(path);
}

bool SymbolicHeapTable::moduleDefines(const std::string& method) const {
    if (method.empty()) return false;
    const std::string dotM = "." + method;
    const std::string underM = "_" + method;
    auto endsWith = [](const std::string& s, const std::string& suf) {
        return s.size() > suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
    };
    for (const auto& [name, display] : moduleNames_) {
        if (name == method || display == method || endsWith(display, dotM) || endsWith(name, dotM) ||
            endsWith(name, underM)) {
            return true;
        }
    }
    return false;
}

BVNodeId SymbolicHeapTable::worldStart() {
    if (worldStart_ == 0) worldStart_ = ctx_.make_const(0x00C0000000000000ULL, 64);
    return worldStart_;
}

BVNodeId SymbolicHeapTable::havocField(BVNodeId world, const std::string& path, BVNodeId idx, FieldKind kind) {
    std::vector<BVNodeId> args{world};
    if (idx != 0) args.push_back(idx);
    const std::string sym = "field:" + path;
    // Represented as an input's field is (getInitialVal).
    BVNodeId v = floatMode_ ? ctx_.make_uf(sym, args, 64)
                     : ctx_.make_sext(ctx_.make_uf(sym, args, 32), 32);
    switch (kind) {
        case FieldKind::Value: havocValues_.push_back(v); break;
        case FieldKind::Length: havocLens_.push_back(v); usedBoundedArrayLen_ = true; break;
        case FieldKind::Char: havocChars_.push_back(v); usedBoundedStringLen_ = true; break;
    }
    return v;
}

std::string SymbolicHeapState::rootOfPath(const std::string& p) {
    const size_t cut = p.find_first_of(".[");
    return cut == std::string::npos ? p : p.substr(0, cut);
}

bool SymbolicHeapState::fieldAfterCalls(const SymbolicHeapTable& table, const std::string& path) const {
    if (world == 0) return false;
    const std::string root = rootOfPath(path);
    // An argument's (or `this`'s) field before the function's first call
    // outside: the caller's (readWorld), whatever init's calls did.
    if (startWorld != 0 && world == startWorld && (root == "this" || root.rfind("arg_", 0) == 0)) return false;
    // (An object module init made is its own until it escapes, as a run's is.)
    const bool own = isLocalRootPath(root) || (madeByModuleInit && root.rfind("__mod_", 0) == 0);
    if (own && !escapedLocals.count(root)) return false;
    const size_t dot = path.rfind('.');
    const std::string base = dot == std::string::npos ? path : path.substr(0, dot);
    // A typed array's length, made fixed, no call changes.
    if (dot != std::string::npos && path.compare(dot, std::string::npos, ".length") == 0 &&
        fixedLength.count(base))
        return false;
    return !isStringPath(base) && !table.isStringRoot(base) && base.rfind("__strlit_", 0) != 0;
}

bool SymbolicHeapState::writtenUnder(const std::string& base, const std::string& key) const {
    const std::string p = base + "." + key;
    auto under = [&](const std::string& k) {
        if (k.compare(0, base.size(), base) != 0 || k.size() <= base.size()) return false;
        if (k[base.size()] == '[') return true;   // an index not known
        if (k.compare(0, p.size(), p) != 0) return false;
        return k.size() == p.size() || k[p.size()] == '.' || k[p.size()] == '[';
    };
    auto any = [&](const auto& m) {
        for (auto it = m.lower_bound(base); it != m.end() && it->first.compare(0, base.size(), base) == 0; ++it)
            if (under(it->first)) return true;
        return false;
    };
    if (any(writes) || any(propFuncRefs) || any(propGlobalRefs)) return true;
    for (const auto& [k, v] : propObjAliases)
        if (under(k)) return true;
    return false;
}

BVNodeId SymbolicHeapState::readWorld(SymbolicHeapTable& table, const std::string& path) const {
    if (startWorld == 0 || world == 0) return world;
    const std::string root = rootOfPath(path);
    if (root != "this" && root.rfind("arg_", 0) != 0) return world;
    BVContext& ctx = table.ctx();
    auto sub = [&](auto& self, BVNodeId w, int depth) -> BVNodeId {
        if (w == startWorld) return table.worldStart();
        if (depth > 32 || w == 0 || w >= ctx.nodes().size()) return w;
        const auto nd = ctx.nodes()[w];
        if (nd.op != BVOp::Ite) return w;
        return ctx.make_ite(nd.a, self(self, nd.b, depth + 1), self(self, nd.c, depth + 1));
    };
    return sub(sub, world, 0);
}

bool SymbolicHeapState::objectAfterCalls(const SymbolicHeapTable& table, const std::string& path) const {
    return fieldAfterCalls(table, path) && !propObjAliases.count(path);
}

BVNodeId SymbolicHeapTable::buildBoundedSeqConstraintCond() {
    if (boundedLenPaths_.empty() && charCodePaths_.empty() && havocLens_.empty() && havocChars_.empty()) return 0;
    BVNodeId conj = 0;
    auto andCond = [&](BVNodeId c) {
        if (c == 0) return;
        conj = (conj == 0) ? c : ctx_.make_binary(BVOp::And, conj, c, 1);
    };
    BVNodeId zero64 = ctx_.make_const(0, 64);
    BVNodeId maxLen64 = ctx_.make_const(kMaxBoundedSeqLen, 64);
    BVNodeId maxChar64 = ctx_.make_const(127, 64);
    BVNodeId one64 = ctx_.make_const(1, 64);
    for (const std::string& p : boundedLenPaths_) {
        BVNodeId v = getInitialVal(p);
        BVNodeId minLen = (p.rfind("this.", 0) == 0 && p != "this.length") ? one64 : zero64;
        andCond(ctx_.make_binary(BVOp::Sge, v, minLen, 1));
        andCond(ctx_.make_binary(BVOp::Sle, v, maxLen64, 1));
    }
    for (const std::string& p : charCodePaths_) {
        BVNodeId v = getInitialVal(p);
        andCond(ctx_.make_binary(BVOp::Sge, v, zero64, 1));
        andCond(ctx_.make_binary(BVOp::Sle, v, maxChar64, 1));
    }
    for (BVNodeId v : havocLens_) {
        andCond(ctx_.make_binary(BVOp::Sge, v, zero64, 1));
        andCond(ctx_.make_binary(BVOp::Sle, v, maxLen64, 1));
    }
    for (BVNodeId v : havocChars_) {
        andCond(ctx_.make_binary(BVOp::Sge, v, zero64, 1));
        andCond(ctx_.make_binary(BVOp::Sle, v, maxChar64, 1));
    }
    return conj;
}

std::unordered_set<BVNodeId> SymbolicHeapTable::boundedModelNodes() const {
    std::unordered_set<BVNodeId> out(havocLens_.begin(), havocLens_.end());
    out.insert(havocChars_.begin(), havocChars_.end());
    for (const auto& [p, v] : initialVals_) {
        if (boundedLenPaths_.count(p) || charCodePaths_.count(p)) { out.insert(v); continue; }
        const size_t dot = p.rfind('.');
        if (dot == std::string::npos) continue;
        const std::string base = p.substr(0, dot);
        if (stringRoots_.count(base) || arrayRoots_.count(base)) out.insert(v);
    }
    // (An integer is sext(var): either may be what a term holds.)
    std::vector<BVNodeId> inner;
    for (BVNodeId v : out) {
        if (v < ctx_.nodes().size() && ctx_.nodes()[v].op == BVOp::SExt) inner.push_back(ctx_.nodes()[v].a);
    }
    out.insert(inner.begin(), inner.end());
    return out;
}

BVNodeId SymbolicHeapTable::getObjectToken(const std::string& rootPath) {
    auto it = objectTokens_.find(rootPath);
    if (it != objectTokens_.end()) return it->second;
    uint64_t tokenImm = 0x00B1000000000001ULL + static_cast<uint64_t>(objectTokens_.size());
    BVNodeId tok = ctx_.make_const(tokenImm, 64);
    objectTokens_[rootPath] = tok;
    return tok;
}

void SymbolicHeapTable::recordAliasedRoots(const std::string& rootA,
                                           const std::string& rootB,
                                           BVNodeId eqCond) {
    if (rootA.empty() || rootB.empty() || rootA == rootB || eqCond == 0) return;
    std::string a = (rootA < rootB) ? rootA : rootB;
    std::string b = (rootA < rootB) ? rootB : rootA;
    for (const auto& existing : aliasedPairs_) {
        if (existing.rootA == a && existing.rootB == b && existing.eqCond == eqCond) return;
    }
    aliasedPairs_.push_back({std::move(a), std::move(b), eqCond});
}

BVNodeId SymbolicHeapTable::buildAliasCongruenceCond() {
    if (aliasedPairs_.empty()) return 0;
    BVNodeId conj = 0;
    auto andCond = [&](BVNodeId c) {
        if (c == 0) return;
        conj = (conj == 0) ? c : ctx_.make_binary(BVOp::And, conj, c);
    };
    std::vector<std::string> snapshot = varPaths_;
    for (const auto& pair : aliasedPairs_) {
        std::set<std::string> suffixes;
        std::string prefA = pair.rootA + ".";
        std::string prefB = pair.rootB + ".";
        for (const std::string& p : snapshot) {
            if (p.rfind(prefA, 0) == 0) {
                suffixes.insert(p.substr(prefA.size()));
            } else if (p.rfind(prefB, 0) == 0) {
                suffixes.insert(p.substr(prefB.size()));
            }
        }
        BVNodeId notEq = ctx_.make_unary(BVOp::Not, pair.eqCond);
        for (const std::string& sfx : suffixes) {
            BVNodeId va = getInitialVal(prefA + sfx);
            BVNodeId vb = getInitialVal(prefB + sfx);
            BVNodeId sameVal = ctx_.make_binary(BVOp::Eq, va, vb);
            andCond(ctx_.make_binary(BVOp::Or, notEq, sameVal));
        }
    }
    return conj;
}

void SymbolicHeapState::initFunctionHeap(SymbolicHeapTable& table,
                                         const il::Function& fn,
                                         std::unordered_map<il::ValueId, BVNodeId>& valMap,
                                         const std::string& thisPath,
                                         const std::vector<std::string>* callerArgPaths) {
    if (fn.needsThis && !fn.params.empty()) {
        il::ValueId thisParamId = static_cast<il::ValueId>(fn.needsEnv ? 1 : 0);
        objPaths[thisParamId] = thisPath;
        valMap[thisParamId] = table.getObjectToken(thisPath);
    }
    uint32_t firstSrc = static_cast<uint32_t>(fn.firstSourceParam());
    uint32_t srcCount = static_cast<uint32_t>(fn.callerParamCount());
    for (uint32_t i = 0; i < srcCount; ++i) {
        il::ValueId pid = static_cast<il::ValueId>(firstSrc + i);
        std::string p = (callerArgPaths && i < callerArgPaths->size() && !(*callerArgPaths)[i].empty())
                            ? (*callerArgPaths)[i]
                            : ("arg_" + std::to_string(i));
        objPaths[pid] = p;
        if (table.isStringRoot(p)) stringPaths.insert(p);
    }
}

std::string SymbolicHeapState::resolveObjPath(const std::string& p) const {
    std::string cur = p;
    for (int hop = 0; hop < 8; ++hop) {
        auto it = propObjAliases.find(cur);
        if (it == propObjAliases.end() || it->second == cur) break;
        cur = it->second;
    }
    return cur;
}

bool SymbolicHeapState::isStringPath(const std::string& p) const {
    if (p.empty()) return false;
    return stringPaths.count(p) > 0 || stringPaths.count(resolveObjPath(p)) > 0;
}

bool SymbolicHeapState::isStringValue(il::ValueId id) const {
    auto it = objPaths.find(id);
    return (it != objPaths.end()) && isStringPath(it->second);
}

std::string SymbolicHeapState::lookupObjPath(il::ValueId id) const {
    auto it = objPaths.find(id);
    return (it != objPaths.end()) ? resolveObjPath(it->second) : std::string{};
}

void SymbolicHeapState::propagateAlias(il::ValueId src, il::ValueId dst) {
    auto it = objPaths.find(src);
    if (it != objPaths.end()) {
        objPaths[dst] = it->second;
    }
    auto cmpIt = objComparisons.find(src);
    if (cmpIt != objComparisons.end()) {
        objComparisons[dst] = cmpIt->second;
    }
    auto divIt = divResults.find(src);
    if (divIt != divResults.end()) {
        divResults[dst] = divIt->second;
    }
}

void SymbolicHeapState::recordObjComparison(il::ValueId resultId,
                                            il::ValueId lhsId,
                                            il::ValueId rhsId,
                                            bool isEq) {
    if (resultId == il::kNoValue) return;
    std::string lp = lookupObjPath(lhsId);
    std::string rp = lookupObjPath(rhsId);
    if (!lp.empty() && !rp.empty() && lp != rp) {
        objComparisons[resultId] = {std::move(lp), std::move(rp), isEq};
    }
}

void SymbolicHeapState::unifyBranchAlias(SymbolicHeapTable& table,
                                         il::ValueId condValId,
                                         BVNodeId condBool1,
                                         bool isTrueBranch) {
    BVContext& ctx = table.ctx();
    int32_t dMin = table.domainMin();
    int32_t dMax = table.domainMax();
    auto tighten = [&](auto& selfT, BVNodeId id, int64_t lo, int64_t hi, int depth) -> void {
        if (id >= ctx.nodes().size() || lo > hi || depth <= 0) return;
        auto cur = getSignedInterval64(ctx, id, dMin, dMax, 16, &refinedIntervals);
        cur.smin = std::max(cur.smin, lo);
        cur.smax = std::min(cur.smax, hi);
        if (cur.smin <= cur.smax) refinedIntervals[id] = cur;
        const brass::verify::BVNode n = ctx.nodes()[id];
        if (n.op == BVOp::Add && ctx.nodes()[n.b].op == BVOp::Const) {
            int64_t c = static_cast<int64_t>(ctx.nodes()[n.b].imm);
            int64_t nLo = (lo == INT64_MIN) ? INT64_MIN : (lo - c);
            int64_t nHi = (hi == INT64_MAX) ? INT64_MAX : (hi - c);
            selfT(selfT, n.a, nLo, nHi, depth - 1);
        } else if (n.op == BVOp::Add && ctx.nodes()[n.a].op == BVOp::Const) {
            int64_t c = static_cast<int64_t>(ctx.nodes()[n.a].imm);
            int64_t nLo = (lo == INT64_MIN) ? INT64_MIN : (lo - c);
            int64_t nHi = (hi == INT64_MAX) ? INT64_MAX : (hi - c);
            selfT(selfT, n.b, nLo, nHi, depth - 1);
        } else if (n.op == BVOp::Sub && ctx.nodes()[n.b].op == BVOp::Const) {
            int64_t c = static_cast<int64_t>(ctx.nodes()[n.b].imm);
            int64_t nLo = (lo == INT64_MIN) ? INT64_MIN : (lo + c);
            int64_t nHi = (hi == INT64_MAX) ? INT64_MAX : (hi + c);
            selfT(selfT, n.a, nLo, nHi, depth - 1);
        } else if (n.op == BVOp::Sub && ctx.nodes()[n.a].op == BVOp::Const) {
            int64_t c = static_cast<int64_t>(ctx.nodes()[n.a].imm);
            int64_t nLo = (hi == INT64_MAX) ? INT64_MIN : (c - hi);
            int64_t nHi = (lo == INT64_MIN) ? INT64_MAX : (c - lo);
            selfT(selfT, n.b, nLo, nHi, depth - 1);
        }
    };
    auto applyTighten = [&](BVNodeId id, int64_t lo, int64_t hi) {
        tighten(tighten, id, lo, hi, 4);
    };
    auto refineCond = [&](auto& self, BVNodeId cId, bool truth) -> void {
        if (cId >= ctx.nodes().size()) return;
        const brass::verify::BVNode cn = ctx.nodes()[cId];
        if (cn.op == BVOp::ZExt || cn.op == BVOp::SExt) {
            self(self, cn.a, truth);
            return;
        }
        if (cn.op == BVOp::Ne && ctx.nodes()[cn.b].op == BVOp::Const && ctx.nodes()[cn.b].imm == 0) {
            self(self, cn.a, truth);
            return;
        }
        if (cn.op == BVOp::Eq && ctx.nodes()[cn.b].op == BVOp::Const && ctx.nodes()[cn.b].imm == 0) {
            self(self, cn.a, !truth);
            return;
        }
        if (cn.op == BVOp::Not) {
            self(self, cn.a, !truth);
            return;
        }
        if (cn.op == BVOp::And && truth) {
            self(self, cn.a, true);
            self(self, cn.b, true);
            return;
        }
        if (cn.op == BVOp::Or && !truth) {
            self(self, cn.a, false);
            self(self, cn.b, false);
            return;
        }
        if (cn.op == BVOp::Ite && cn.b < ctx.nodes().size() && cn.c < ctx.nodes().size()) {
            auto isC = [&](BVNodeId id, uint64_t v) { const auto& x = ctx.nodes()[id]; return x.op == BVOp::Const && x.imm == v; };
            auto strip = [&](BVNodeId id) { while (id < ctx.nodes().size() && (ctx.nodes()[id].op == BVOp::ZExt || ctx.nodes()[id].op == BVOp::SExt)) id = ctx.nodes()[id].a; return id; };
            BVNodeId ca = strip(cn.a);
            if (!truth && (isC(cn.b, 1) || strip(cn.b) == ca)) { self(self, cn.a, false); self(self, cn.c, false); return; }
            if (truth && (isC(cn.c, 0) || strip(cn.c) == ca)) { self(self, cn.a, true); self(self, cn.b, true); return; }
            // On a value p (the result of an inner || or &&), `p || q` is
            // Ite(p == 0, q, p) and `p && q` is Ite(p == 0, p, q): how
            // `a < 1 || b < 1 || c < 1` reaches its outer ||.
            const brass::verify::BVNode an = ca < ctx.nodes().size() ? ctx.nodes()[ca] : brass::verify::BVNode{};
            if (an.op == BVOp::Eq && an.b < ctx.nodes().size() && isC(an.b, 0)) {
                BVNodeId p = strip(an.a);
                if (!truth && strip(cn.c) == p) { self(self, an.a, false); self(self, cn.b, false); return; }
                if (truth && strip(cn.b) == p) { self(self, an.a, true); self(self, cn.c, true); return; }
            }
            if (truth && isC(cn.b, 0)) { self(self, cn.a, false); self(self, cn.c, true); return; }
            if (!truth && isC(cn.c, 1)) { self(self, cn.a, true); self(self, cn.b, false); return; }
        }
        if (cn.op != BVOp::Slt && cn.op != BVOp::Sle) return;
        BVNodeId L = cn.a;
        BVNodeId R = cn.b;
        bool strict = (cn.op == BVOp::Slt);
        auto lIv = getSignedInterval64(ctx, L, dMin, dMax, 16, &refinedIntervals);
        auto rIv = getSignedInterval64(ctx, R, dMin, dMax, 16, &refinedIntervals);
        if (truth) {
            int64_t d = strict ? 1 : 0;
            if (rIv.smax < INT64_MAX) applyTighten(L, INT64_MIN, rIv.smax - d);
            if (lIv.smin > INT64_MIN) applyTighten(R, lIv.smin + d, INT64_MAX);
            applyTighten(ctx.make_binary(BVOp::Sub, L, R), INT64_MIN, -d);
            applyTighten(ctx.make_binary(BVOp::Sub, R, L), d, INT64_MAX);
            if (ctx.nodes()[R].op == BVOp::Add && ctx.nodes()[ctx.nodes()[R].b].op == BVOp::Const) {
                int64_t c = static_cast<int64_t>(ctx.nodes()[ctx.nodes()[R].b].imm);
                applyTighten(ctx.make_binary(BVOp::Sub, L, ctx.nodes()[R].a), INT64_MIN, c - d);
            }
            if (ctx.nodes()[L].op == BVOp::Add && ctx.nodes()[ctx.nodes()[L].b].op == BVOp::Const) {
                int64_t c = static_cast<int64_t>(ctx.nodes()[ctx.nodes()[L].b].imm);
                applyTighten(ctx.make_binary(BVOp::Sub, R, ctx.nodes()[L].a), d - c, INT64_MAX);
            }
        } else {
            int64_t d = strict ? 0 : 1;
            if (rIv.smin > INT64_MIN) applyTighten(L, rIv.smin + d, INT64_MAX);
            if (lIv.smax < INT64_MAX) applyTighten(R, INT64_MIN, lIv.smax - d);
            applyTighten(ctx.make_binary(BVOp::Sub, L, R), d, INT64_MAX);
            applyTighten(ctx.make_binary(BVOp::Sub, R, L), INT64_MIN, -d);
            if (ctx.nodes()[R].op == BVOp::Add && ctx.nodes()[ctx.nodes()[R].b].op == BVOp::Const) {
                int64_t c = static_cast<int64_t>(ctx.nodes()[ctx.nodes()[R].b].imm);
                applyTighten(ctx.make_binary(BVOp::Sub, L, ctx.nodes()[R].a), c + d, INT64_MAX);
            }
            if (ctx.nodes()[L].op == BVOp::Add && ctx.nodes()[ctx.nodes()[L].b].op == BVOp::Const) {
                int64_t c = static_cast<int64_t>(ctx.nodes()[ctx.nodes()[L].b].imm);
                applyTighten(ctx.make_binary(BVOp::Sub, R, ctx.nodes()[L].a), INT64_MIN, c - d);
            }
        }
    };
    refineCond(refineCond, condBool1, isTrueBranch);

    auto it = objComparisons.find(condValId);
    if (it == objComparisons.end()) return;
    const auto& info = it->second;
    bool aliasHoldsOnBranch = (info.isEq == isTrueBranch);
    if (!aliasHoldsOnBranch) return;

    std::string canonical = (info.lhsPath < info.rhsPath) ? info.lhsPath : info.rhsPath;
    std::string replaced = (info.lhsPath < info.rhsPath) ? info.rhsPath : info.lhsPath;
    BVNodeId eqCond = info.isEq ? condBool1 : table.ctx().make_unary(BVOp::Not, condBool1);
    table.recordAliasedRoots(canonical, replaced, eqCond);

    auto rewritePath = [&](std::string& p) {
        if (p == replaced) {
            p = canonical;
        } else if (p.rfind(replaced + ".", 0) == 0) {
            p = canonical + p.substr(replaced.size());
        } else if (p.rfind(replaced + "[", 0) == 0) {
            p = canonical + p.substr(replaced.size());
        }
    };
    for (auto& [_, p] : objPaths) rewritePath(p);
    for (auto& [_, p] : envObjPaths) rewritePath(p);

    std::map<std::string, BVNodeId> nextWrites;
    for (const auto& [k, v] : writes) {
        std::string nk = k;
        rewritePath(nk);
        nextWrites[nk] = v;
    }
    writes = std::move(nextWrites);
}

void SymbolicHeapState::propagateEnvSet(uint64_t envKey, il::ValueId src) {
    auto it = objPaths.find(src);
    if (it != objPaths.end()) {
        envObjPaths[envKey] = it->second;
    } else {
        envObjPaths.erase(envKey);  // no longer the object it held
    }
}

void SymbolicHeapState::propagateEnvGet(uint64_t envKey, il::ValueId dst) {
    auto it = envObjPaths.find(envKey);
    if (it != envObjPaths.end()) {
        objPaths[dst] = it->second;
    }
}

BVNodeId SymbolicHeapState::createLocalObject(SymbolicHeapTable& table, il::ValueId resultId) {
    std::string path = (madeByModuleInit ? "__mod_" : "__local_") + std::to_string(localObjCounter++);
    if (resultId != il::kNoValue) {
        objPaths[resultId] = path;
    }
    return table.getObjectToken(path);
}


}  // namespace bronze::check
