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

bool isLocalRootPath(const std::string& path) {
    return path.rfind("__local_", 0) == 0 || (path.rfind("__fn_", 0) == 0 && !isHostGlobalPath(path)) ||
           path.rfind("__module_this", 0) == 0;
}

bool isSyntheticNoInitialVarPath(const std::string& path) {
    return isLocalRootPath(path) || path.rfind("__ret.", 0) == 0 || path.rfind("__ret[", 0) == 0 || path == "__ret";
}

bool parseConstElemPath(const std::string& path, std::string& outBase, int64_t& outIdx) {
    auto dot = path.rfind('.');
    if (dot == std::string::npos || dot + 1 >= path.size()) return false;
    std::string key = path.substr(dot + 1);
    if (key.empty() || (key[0] != '-' && (key[0] < '0' || key[0] > '9'))) return false;
    char* endPtr = nullptr;
    long long val = std::strtoll(key.c_str(), &endPtr, 10);
    if (!endPtr || *endPtr != '\0') return false;
    outBase = path.substr(0, dot);
    outIdx = static_cast<int64_t>(val);
    return true;
}

}  // namespace

bool SymbolicHeapState::evalPropGet(SymbolicHeapTable& table,
                                    il::ValueId recvId,
                                    const std::string& key,
                                    il::ValueId resultId,
                                    BVNodeId& outVal,
                                    bool* outIsUndefined) {
    if (outIsUndefined) *outIsUndefined = false;
    auto it = objPaths.find(recvId);
    if (it == objPaths.end() || key.empty()) return false;
    std::string recvBase = resolveObjPath(it->second);
    table.noteReceiver(recvBase);
    table.noteInitRead(recvBase + "." + key);   // (before init's taint is set, none)
    std::string path = recvBase + "." + key;
    // A call outside the module may have put another object in the field.
    const bool afterCalls = fieldAfterCalls(table, path);
    if (resultId != il::kNoValue) {
        if (afterCalls && !propObjAliases.count(path)) objPaths.erase(resultId);
        else objPaths[resultId] = resolveObjPath(path);
    }
    auto wIt = writes.find(path);
    if (wIt != writes.end()) {
        outVal = wIt->second;
        return true;
    }
    if (propObjAliases.count(path)) {
        outVal = table.getObjectToken(resolveObjPath(path));
        return true;
    }
    BVContext& ctx = table.ctx();
    if (afterCalls && table.fixedArrayLen(recvBase) > 0) return false;
    int64_t constIdx = 0;
    std::string base;
    if (parseConstElemPath(path, base, constIdx)) {
        uint32_t faLen = table.fixedArrayLen(base);
        if (constIdx < 0 || (faLen > 0 && static_cast<uint64_t>(constIdx) >= faLen)) {
            if (outIsUndefined) *outIsUndefined = true;
            outVal = ctx.make_const(0, 64);
            return true;
        }
        BVNodeId idxConst = ctx.make_const(static_cast<uint64_t>(constIdx), 64);
        bool localBase = isLocalRootPath(base);
        bool isStrBase = isStringPath(base) || table.isStringRoot(base);
        BVNodeId res = 0;
        auto initial = [&] {
            return localBase ? ctx.make_const(0, 64)
                             : (isStrBase ? table.getCharCodeVal(path) : table.getInitialVal(path));
        };
        if (afterCalls) {
            res = table.readInWorld(readWorld(table, path), path, 0, SymbolicHeapTable::FieldKind::Value, initial);
            localBase = false;  // its fields are not known to be unset
        } else {
            res = initial();
        }
        bool matchedSymWrite = false;
        for (const auto& [wPath, wVal] : writes) {
            std::string symBase;
            BVNodeId symIdx = 0;
            if (parseSymbolicIdxPath(wPath, symBase, symIdx) && symBase == base) {
                BVNodeId eq = ctx.make_binary(BVOp::Eq, idxConst, symIdx);
                res = ctx.make_ite(eq, wVal, res);
                matchedSymWrite = true;
            }
        }
        if (localBase && !matchedSymWrite && outIsUndefined) {
            *outIsUndefined = true;
        }
        outVal = res;
        return true;
    }
    if (afterCalls) {
        const bool asStr = isStringPath(recvBase) || table.isStringRoot(recvBase) || table.preferStringSeq();
        auto initial = [&] {
            if (isLocalRootPath(recvBase)) return ctx.make_const(0, 64);
            return key == "length" ? table.getBoundedLenVal(path, asStr) : table.getInitialVal(path);
        };
        outVal = table.readInWorld(readWorld(table, path), path, 0,
                                   key == "length" ? SymbolicHeapTable::FieldKind::Length
                                                   : SymbolicHeapTable::FieldKind::Value,
                                   initial);
        return true;
    }
    if (isLocalRootPath(recvBase)) {
        if (key != "length" && outIsUndefined) *outIsUndefined = true;
        outVal = ctx.make_const(0, 64);
        return true;
    }
    if (key == "length") {
        uint32_t faLen = table.fixedArrayLen(recvBase);
        if (faLen > 0) {
            outVal = ctx.make_const(faLen, 64);
            return true;
        }
        bool asStr = isStringPath(recvBase) || table.isStringRoot(recvBase) || table.preferStringSeq();
        outVal = table.getBoundedLenVal(path, asStr);
        return true;
    }
    outVal = table.getInitialVal(path);
    return true;
}

bool SymbolicHeapState::evalPropSet(SymbolicHeapTable& table,
                                    il::ValueId recvId,
                                    const std::string& key,
                                    BVNodeId valNode,
                                    il::ValueId valId) {
    BVContext& ctx = table.ctx();
    auto it = objPaths.find(recvId);
    if (it == objPaths.end() || key.empty()) return false;
    std::string recvBase = resolveObjPath(it->second);
    table.noteReceiver(recvBase);
    table.noteWritten(recvBase);
    std::string path = recvBase + "." + key;
    // An element written at an unknown index that may be this key holds
    // this value where it is (elementKeyNode).
    if (key != "length") {
        BVNodeId keyNode = 0;
        if (!key.empty() && key.find_first_not_of("0123456789") == std::string::npos && key.size() < 19) {
            keyNode = ctx.make_const(std::stoull(key), 64);
        } else if (key.find_first_of(".[") == std::string::npos && key.size() <= kMaxBoundedSeqLen) {
            keyNode = ctx.make_const(packConcreteString64(key), 64);
        }
        if (keyNode != 0) {
            for (auto& [wPath, wVal] : writes) {
                std::string wBase;
                BVNodeId wSymIdx = 0;
                if (parseSymbolicIdxPath(wPath, wBase, wSymIdx) && resolveObjPath(wBase) == recvBase) {
                    wVal = ctx.make_ite(ctx.make_binary(BVOp::Eq, wSymIdx, keyNode), valNode, wVal);
                }
            }
        }
    }
    writes[path] = valNode;
    if (key == "length") {
        BVNodeId zero64 = ctx.make_const(0, 64);
        for (size_t idx = 0; idx < kMaxBoundedSeqLen; ++idx) {
            std::string elemKey = recvBase + "." + std::to_string(idx);
            auto eIt = writes.find(elemKey);
            if (eIt != writes.end()) {
                BVNodeId inB = ctx.make_binary(BVOp::Ult, ctx.make_const(idx, 64), valNode, 1);
                eIt->second = ctx.make_ite(inB, eIt->second, zero64);
            } else if (!isLocalRootPath(recvBase) && table.hasBoundedLen(recvBase)) {
                BVNodeId inB = ctx.make_binary(BVOp::Ult, ctx.make_const(idx, 64), valNode, 1);
                writes[elemKey] = ctx.make_ite(inB, table.getInitialVal(elemKey), zero64);
            }
        }
    }
    if (valId != il::kNoValue && key != "constructor") {
        auto vObj = objPaths.find(valId);
        if (vObj != objPaths.end()) {
            std::string srcBase = resolveObjPath(vObj->second);
            if (srcBase.rfind("__fn_", 0) != 0) {
                propObjAliases[path] = srcBase;
                if (stringPaths.count(srcBase)) stringPaths.insert(path);
                if (arrayPaths.count(srcBase)) arrayPaths.insert(path);
                std::vector<std::pair<std::string, BVNodeId>> copied;
                std::string pref = srcBase + ".";
                for (const auto& [k, v] : writes) {
                    if (k.rfind(pref, 0) == 0) {
                        copied.emplace_back(path + k.substr(srcBase.size()), v);
                    }
                }
                for (const auto& [ck, cv] : copied) writes[ck] = cv;
            }
        }
    }
    return true;
}

bool SymbolicHeapState::evalElemGet(SymbolicHeapTable& table,
                                    il::ValueId recvId,
                                    BVNodeId idxNode,
                                    il::ValueId resultId,
                                    BVNodeId& outVal,
                                    bool* outIsUndefined) {
    if (outIsUndefined) *outIsUndefined = false;
    BVContext& ctx = table.ctx();
    {
        auto it = objPaths.find(recvId);
        if (it != objPaths.end()) {
            std::string base = resolveObjPath(it->second);
            table.noteReceiver(base);
            table.noteInitRead(base);   // (every element, and its length)
            if (table.hasSymbolicArray(base)) {
                auto saIt = symArrays.find(base);
                BVNodeId curArr = (saIt != symArrays.end()) ? saIt->second : table.getSymbolicArrayVar(base);
                outVal = ctx.make_select(curArr, idxNode);
                return true;
            }
        }
    }
    if (idxNode < ctx.nodes().size() && ctx.nodes()[idxNode].op == BVOp::Const) {
        uint64_t uImm = ctx.nodes()[idxNode].imm;
        if ((uImm >> 60) == 0x5ULL) {
            size_t sLen = static_cast<size_t>((uImm >> 56) & 0xFULL);
            std::string sKey;
            for (size_t i = 0; i < sLen && i < kMaxBoundedSeqLen; ++i) {
                sKey.push_back(static_cast<char>((uImm >> (i * 7)) & 0x7FULL));
            }
            return evalPropGet(table, recvId, sKey, resultId, outVal, outIsUndefined);
        }
        int64_t imm = static_cast<int64_t>(uImm);
        return evalPropGet(table, recvId, std::to_string(imm), resultId, outVal, outIsUndefined);
    }
    auto it = objPaths.find(recvId);
    if (it == objPaths.end()) return false;
    std::string base = resolveObjPath(it->second);
    const bool afterCalls = fieldAfterCalls(table, base + "[]");
    if (afterCalls && table.fixedArrayLen(base) > 0) return false;
    if (table.hasBoundedLen(base) || table.fixedArrayLen(base) > 0 ||
        stringPaths.count(base) || arrayPaths.count(base)) {
        BVNodeId lenNode = 0;
        evalPropGet(table, recvId, "length", il::kNoValue, lenNode);
        size_t seqLim = (table.fixedArrayLen(base) > 0)
                            ? static_cast<size_t>(table.fixedArrayLen(base))
                            : kMaxBoundedSeqLen;
        BVNodeId res = ctx.make_const(0, 64);
        for (size_t k = 0; k < seqLim; ++k) {
            BVNodeId elemK = 0;
            evalPropGet(table, recvId, std::to_string(k), il::kNoValue, elemK);
            BVNodeId kConst = ctx.make_const(k, 64);
            BVNodeId hit = ctx.make_binary(
                BVOp::And, ctx.make_binary(BVOp::Eq, idxNode, kConst, 1),
                ctx.make_binary(BVOp::Ult, kConst, lenNode, 1), 1);
            res = ctx.make_ite(hit, elemK, res);
        }
        outVal = res;
        return true;
    }
    std::string symPath = base + "[@" + std::to_string(idxNode) + "]";
    if (resultId != il::kNoValue) {
        if (afterCalls) objPaths.erase(resultId);
        else objPaths[resultId] = symPath;
    }
    auto directIt = writes.find(symPath);
    if (directIt != writes.end()) {
        outVal = directIt->second;
        return true;
    }
    const bool localBase = isLocalRootPath(base);
    BVNodeId res = 0;
    if (afterCalls) {
        res = table.readInWorld(readWorld(table, base), base + "[]", idxNode, SymbolicHeapTable::FieldKind::Value, [&] {
            return localBase ? ctx.make_const(0, 64) : table.getInitialVal(symPath);
        });
    } else {
        res = localBase ? ctx.make_const(0, 64) : table.getInitialVal(symPath);
    }
    bool anyBaseWrite = false;
    for (const auto& [wPath, wVal] : writes) {
        std::string wBase;
        BVNodeId wSymIdx = 0;
        int64_t wConstIdx = 0;
        if (parseSymbolicIdxPath(wPath, wBase, wSymIdx) && wBase == base) {
            BVNodeId eq = ctx.make_binary(BVOp::Eq, idxNode, wSymIdx);
            res = ctx.make_ite(eq, wVal, res);
            anyBaseWrite = true;
        } else if (parseConstElemPath(wPath, wBase, wConstIdx) && wBase == base) {
            BVNodeId cNode = ctx.make_const(static_cast<uint64_t>(wConstIdx), 64);
            BVNodeId eq = ctx.make_binary(BVOp::Eq, idxNode, cNode);
            res = ctx.make_ite(eq, wVal, res);
            anyBaseWrite = true;
        } else if (localBase && wPath.rfind(base + ".", 0) == 0) {
            std::string propKey = wPath.substr(base.size() + 1);
            if (propKey != "length" && propKey.find('.') == std::string::npos &&
                propKey.size() <= kMaxBoundedSeqLen) {
                BVNodeId cNode = ctx.make_const(packConcreteString64(propKey), 64);
                BVNodeId eq = ctx.make_binary(BVOp::Eq, idxNode, cNode);
                res = ctx.make_ite(eq, wVal, res);
                anyBaseWrite = true;
            }
        }
    }
    if (localBase && !afterCalls && !anyBaseWrite && outIsUndefined) {
        *outIsUndefined = true;
    }
    outVal = res;
    return true;
}

bool SymbolicHeapState::evalElemSet(SymbolicHeapTable& table,
                                    il::ValueId recvId,
                                    BVNodeId idxNode,
                                    BVNodeId valNode,
                                    il::ValueId valId) {
    BVContext& ctx = table.ctx();
    {
        auto it = objPaths.find(recvId);
        if (it != objPaths.end()) {
            std::string base = resolveObjPath(it->second);
            table.noteReceiver(base);
            table.noteWritten(base);
            if (table.hasSymbolicArray(base)) {
                auto saIt = symArrays.find(base);
                BVNodeId curArr = (saIt != symArrays.end()) ? saIt->second : table.getSymbolicArrayVar(base);
                symArrays[base] = ctx.make_store(curArr, idxNode, valNode);
                return true;
            }
        }
    }
    if (idxNode < ctx.nodes().size() && ctx.nodes()[idxNode].op == BVOp::Const) {
        int64_t imm = static_cast<int64_t>(ctx.nodes()[idxNode].imm);
        return evalPropSet(table, recvId, std::to_string(imm), valNode, valId);
    }
    auto it = objPaths.find(recvId);
    if (it == objPaths.end()) return false;
    // Every element written before that this one may be (another unknown
    // index, a known one, a short key) holds this value where it is: each
    // entry is its element's value now, so a read takes any that matches.
    const std::string base = resolveObjPath(it->second);
    for (auto& [wPath, wVal] : writes) {
        if (const BVNodeId at = elementKeyNode(table, base, wPath); at != 0 && at != idxNode) {
            wVal = ctx.make_ite(ctx.make_binary(BVOp::Eq, idxNode, at), valNode, wVal);
        }
    }
    std::string symPath = it->second + "[@" + std::to_string(idxNode) + "]";
    writes[symPath] = valNode;
    return true;
}

BVNodeId SymbolicHeapState::elementKeyNode(SymbolicHeapTable& table, const std::string& base,
                                           const std::string& wPath) const {
    BVContext& ctx = table.ctx();
    std::string wBase;
    BVNodeId wSymIdx = 0;
    int64_t wConstIdx = 0;
    if (parseSymbolicIdxPath(wPath, wBase, wSymIdx)) return resolveObjPath(wBase) == base ? wSymIdx : 0;
    if (parseConstElemPath(wPath, wBase, wConstIdx)) {
        return wBase == base ? ctx.make_const(static_cast<uint64_t>(wConstIdx), 64) : 0;
    }
    if (wPath.size() > base.size() + 1 && wPath.compare(0, base.size(), base) == 0 && wPath[base.size()] == '.') {
        const std::string key = wPath.substr(base.size() + 1);
        if (key != "length" && key.find_first_of(".[") == std::string::npos && key.size() <= kMaxBoundedSeqLen) {
            return ctx.make_const(packConcreteString64(key), 64);
        }
    }
    return 0;
}

BVNodeId SymbolicHeapState::getFinalValue(SymbolicHeapTable& table,
                                          const std::string& path) const {
    auto it = writes.find(path);
    if (it != writes.end()) return it->second;
    if (fieldAfterCalls(table, path)) {
        std::string symBase;
        BVNodeId symIdx = 0;
        const bool isSym = parseSymbolicIdxPath(path, symBase, symIdx);
        const bool isLen = path.size() > 7 && path.compare(path.size() - 7, 7, ".length") == 0;
        return table.readInWorld(readWorld(table, isSym ? symBase : path), isSym ? symBase + "[]" : path, isSym ? symIdx : 0,
                                 isLen ? SymbolicHeapTable::FieldKind::Length : SymbolicHeapTable::FieldKind::Value,
                                 [&] { return unwrittenValue(table, path); });
    }
    return unwrittenValue(table, path);
}

BVNodeId SymbolicHeapState::unwrittenValue(SymbolicHeapTable& table, const std::string& path) const {
    if (isSyntheticNoInitialVarPath(path)) return table.ctx().make_const(0, 64);
    if (path.size() > 7 && path.compare(path.size() - 7, 7, ".length") == 0) {
        std::string base = path.substr(0, path.size() - 7);
        if (uint32_t faLen = table.fixedArrayLen(base); faLen > 0) {
            return table.ctx().make_const(faLen, 64);
        }
        if (table.hasBoundedLen(base)) {
            return table.getBoundedLenVal(path, table.isStringRoot(base));
        }
    }
    int64_t constIdx = 0;
    std::string base;
    if (parseConstElemPath(path, base, constIdx) && constIdx >= 0 &&
        static_cast<size_t>(constIdx) < kMaxBoundedSeqLen && table.hasBoundedLen(base)) {
        BVContext& ctx = table.ctx();
        BVNodeId lenVal = getFinalValue(table, base + ".length");
        BVNodeId inB = ctx.make_binary(BVOp::Ult, ctx.make_const(static_cast<uint64_t>(constIdx), 64), lenVal, 1);
        BVNodeId raw = table.isStringRoot(base) ? table.getCharCodeVal(path) : table.getInitialVal(path);
        return ctx.make_ite(inB, raw, ctx.make_const(0, 64));
    }
    return table.getInitialVal(path);
}

int tryFoldRefinedBranchCond(
    const BVContext& ctx,
    BVNodeId condNode,
    int32_t dMin,
    int32_t dMax,
    const std::unordered_map<BVNodeId, brass::verify::BVInterval>& refined) {
    if (condNode >= ctx.nodes().size()) return -1;
    const auto& n = ctx.nodes()[condNode];
    if (n.op == BVOp::Const) return (n.imm != 0) ? 1 : 0;
    if (n.op == BVOp::Not) {
        int sub = tryFoldRefinedBranchCond(ctx, n.a, dMin, dMax, refined);
        return (sub < 0) ? -1 : (1 - sub);
    }
    if (n.op == BVOp::Slt || n.op == BVOp::Sle) {
        auto lIv = getSignedInterval64(ctx, n.a, dMin, dMax, 16, &refined);
        auto rIv = getSignedInterval64(ctx, n.b, dMin, dMax, 16, &refined);
        if (n.op == BVOp::Slt) {
            if (lIv.smax < rIv.smin) return 1;
            if (lIv.smin >= rIv.smax) return 0;
        } else {
            if (lIv.smax <= rIv.smin) return 1;
            if (lIv.smin > rIv.smax) return 0;
        }
    }
    return -1;
}

BVNodeId SymbolicHeapState::kindAt(SymbolicHeapTable& table, const std::string& path) const {
    auto it = writeKinds.find(path);
    return it != writeKinds.end() ? it->second : table.ctx().make_const(0, 2);
}

SymbolicHeapState SymbolicHeapState::mergeBranches(SymbolicHeapTable& table,
                                                   BVNodeId condNode,
                                                   const SymbolicHeapState& tHeap,
                                                   const SymbolicHeapState& fHeap,
                                                   BVNodeId tRet,
                                                   BVNodeId tThrew,
                                                   BVNodeId fRet,
                                                   BVNodeId fThrew,
                                                   BVNodeId mergedRet) {
    BVContext& ctx = table.ctx();
    SymbolicHeapState merged = tHeap;
    for (const auto& [k, v] : fHeap.objPaths) {
        merged.objPaths.try_emplace(k, v);
    }
    for (const auto& [k, v] : fHeap.envObjPaths) {
        merged.envObjPaths.try_emplace(k, v);
    }
    for (const auto& [k, v] : fHeap.propFuncRefs) {
        merged.propFuncRefs.try_emplace(k, v);
    }
    for (const auto& [k, v] : fHeap.propObjAliases) {
        merged.propObjAliases.try_emplace(k, v);
    }
    for (const auto& s : fHeap.stringPaths) merged.stringPaths.insert(s);
    for (const auto& a : fHeap.arrayPaths) merged.arrayPaths.insert(a);
    merged.localObjCounter = std::max(tHeap.localObjCounter, fHeap.localObjCounter);
    // Fixed where it is on both sides, or where one side made it and the
    // other made no object of that name (`__local_<n>` counts objects made:
    // the other side's n-th may be another object).
    auto madeOnlyBy = [](const std::string& p, const SymbolicHeapState& other) {
        for (const char* pre : {"__local_", "__mod_"}) {
            const size_t n = std::strlen(pre);
            if (p.compare(0, n, pre) != 0 || p.size() == n) continue;
            if (p.find_first_not_of("0123456789", n) != std::string::npos) return false;
            return std::stoul(p.substr(n)) >= other.localObjCounter;
        }
        return false;
    };
    merged.fixedLength.clear();
    for (const auto& p : tHeap.fixedLength)
        if (fHeap.fixedLength.count(p) || madeOnlyBy(p, fHeap)) merged.fixedLength.insert(p);
    for (const auto& p : fHeap.fixedLength)
        if (madeOnlyBy(p, tHeap)) merged.fixedLength.insert(p);
    for (const auto& l : fHeap.escapedLocals) merged.escapedLocals.insert(l);
    if (tHeap.world != fHeap.world) {
        BVNodeId tw = tHeap.world != 0 ? tHeap.world : table.worldStart();
        BVNodeId fw = fHeap.world != 0 ? fHeap.world : table.worldStart();
        merged.world = ctx.make_ite(condNode, tw, fw);
        // An object one branch put in a field is not known to be there
        // after a call the other made.
        for (auto it = merged.propObjAliases.begin(); it != merged.propObjAliases.end();) {
            auto fIt = fHeap.propObjAliases.find(it->first);
            auto tIt = tHeap.propObjAliases.find(it->first);
            const bool same = fIt != fHeap.propObjAliases.end() && tIt != tHeap.propObjAliases.end() &&
                              fIt->second == tIt->second;
            it = same ? std::next(it) : merged.propObjAliases.erase(it);
        }
    }

    bool tAlwaysThrows = (tThrew != 0 && tThrew < ctx.nodes().size() &&
                          ctx.nodes()[tThrew].op == BVOp::Const && ctx.nodes()[tThrew].imm != 0);
    bool fAlwaysThrows = (fThrew != 0 && fThrew < ctx.nodes().size() &&
                          ctx.nodes()[fThrew].op == BVOp::Const && ctx.nodes()[fThrew].imm != 0);
    if (tAlwaysThrows && !fAlwaysThrows) {
        merged.refinedIntervals = fHeap.refinedIntervals;
    } else if (fAlwaysThrows && !tAlwaysThrows) {
        merged.refinedIntervals = tHeap.refinedIntervals;
    } else {
        merged.refinedIntervals.clear();
        for (const auto& [nid, tIv] : tHeap.refinedIntervals) {
            auto fIt = fHeap.refinedIntervals.find(nid);
            if (fIt != fHeap.refinedIntervals.end()) {
                brass::verify::BVInterval mIv = tIv;
                mIv.smin = std::min(tIv.smin, fIt->second.smin);
                mIv.smax = std::max(tIv.smax, fIt->second.smax);
                merged.refinedIntervals[nid] = mIv;
            }
        }
    }
    if (mergedRet != 0) {
        int32_t dMin = table.domainMin();
        int32_t dMax = table.domainMax();
        auto tIv = getSignedInterval64(ctx, tRet, dMin, dMax, 16, &tHeap.refinedIntervals);
        auto fIv = getSignedInterval64(ctx, fRet, dMin, dMax, 16, &fHeap.refinedIntervals);
        if (tAlwaysThrows && !fAlwaysThrows) {
            merged.refinedIntervals[mergedRet] = fIv;
        } else if (fAlwaysThrows && !tAlwaysThrows) {
            merged.refinedIntervals[mergedRet] = tIv;
        } else {
            brass::verify::BVInterval mIv = tIv;
            mIv.smin = std::min(tIv.smin, fIv.smin);
            mIv.smax = std::max(tIv.smax, fIv.smax);
            merged.refinedIntervals[mergedRet] = mIv;
        }
    }

    // Every path either branch wrote: the true branch's value where both
    // hold the same, else chosen by the condition. (merged starts as the true
    // branch's; the two maps are walked together, so a path both left alone
    // since they parted, the common case, is not touched.)
    auto mergeKind = [&](const std::string& p) {
        const bool tHas = tHeap.writeKinds.count(p) > 0, fHas = fHeap.writeKinds.count(p) > 0;
        if (!tHas && !fHas) return;
        const BVNodeId tk = tHeap.kindAt(table, p), fk = fHeap.kindAt(table, p);
        merged.writeKinds[p] = (tk == fk) ? tk : ctx.make_ite(condNode, tk, fk);
    };
    {
        auto ti = tHeap.writes.begin(), fi = fHeap.writes.begin();
        auto mi = merged.writes.begin();
        while (ti != tHeap.writes.end() || fi != fHeap.writes.end()) {
            const bool takeT = fi == fHeap.writes.end() || (ti != tHeap.writes.end() && ti->first < fi->first);
            const bool takeF = ti == tHeap.writes.end() || (fi != fHeap.writes.end() && fi->first < ti->first);
            if (takeT) {
                // Only the true branch wrote it.
                const BVNodeId fv = fHeap.getFinalValue(table, ti->first);
                if (fv != ti->second) mi->second = ctx.make_ite(condNode, ti->second, fv);
                mergeKind(ti->first);
                ++ti;
                ++mi;
            } else if (takeF) {
                // Only the false branch wrote it.
                const BVNodeId tv = tHeap.getFinalValue(table, fi->first);
                mi = merged.writes.emplace_hint(mi, fi->first, tv == fi->second ? tv : ctx.make_ite(condNode, tv, fi->second));
                mergeKind(fi->first);
                ++fi;
                ++mi;
            } else {
                if (ti->second != fi->second) mi->second = ctx.make_ite(condNode, ti->second, fi->second);
                if (tHeap.writeKinds.size() + fHeap.writeKinds.size() != 0) mergeKind(ti->first);
                ++ti;
                ++fi;
                ++mi;
            }
        }
        // A kind is kept only for a path written.
        for (auto k = merged.writeKinds.begin(); k != merged.writeKinds.end();) {
            k = merged.writes.count(k->first) ? std::next(k) : merged.writeKinds.erase(k);
        }
    }
    for (const auto& [base, ta] : tHeap.symArrays) {
        auto fit = fHeap.symArrays.find(base);
        BVNodeId fa = (fit != fHeap.symArrays.end()) ? fit->second : table.getSymbolicArrayVar(base);
        merged.symArrays[base] = (ta == fa) ? ta : ctx.make_ite(condNode, ta, fa);
    }
    for (const auto& [base, fa] : fHeap.symArrays) {
        if (merged.symArrays.count(base)) continue;
        BVNodeId ta = table.getSymbolicArrayVar(base);
        merged.symArrays[base] = (ta == fa) ? ta : ctx.make_ite(condNode, ta, fa);
    }
    return merged;
}

BVNodeId SymbolicHeapState::buildHeapMismatchCond(SymbolicHeapTable& table,
                                                  const SymbolicHeapState& oldHeap,
                                                  const SymbolicHeapState& newHeap,
                                                  std::vector<std::string>* outCheckedPaths) {
    BVContext& ctx = table.ctx();
    BVNodeId mismatch = 0;
    auto orCond = [&](BVNodeId c) {
        if (c == 0) return;
        mismatch = (mismatch == 0) ? c : ctx.make_binary(BVOp::Or, mismatch, c);
    };

    struct SymWrite {
        std::string fullPath;
        BVNodeId idxNode;
        BVNodeId valNode;
    };
    std::map<std::string, std::vector<SymWrite>> oldSymByBase;
    std::map<std::string, std::vector<SymWrite>> newSymByBase;
    std::set<std::string> namedPaths;

    for (const auto& [p, v] : oldHeap.writes) {
        if (isLocalRootPath(p) && !table.isModuleObjectPath(p)) continue;
        std::string base;
        BVNodeId idx = 0;
        if (parseSymbolicIdxPath(p, base, idx)) {
            oldSymByBase[base].push_back({p, idx, v});
        } else {
            namedPaths.insert(p);
        }
    }
    for (const auto& [p, v] : newHeap.writes) {
        if (isLocalRootPath(p) && !table.isModuleObjectPath(p)) continue;
        std::string base;
        BVNodeId idx = 0;
        if (parseSymbolicIdxPath(p, base, idx)) {
            newSymByBase[base].push_back({p, idx, v});
        } else {
            namedPaths.insert(p);
        }
    }

    for (const std::string& p : namedPaths) {
        if (outCheckedPaths) outCheckedPaths->push_back(p);
        BVNodeId oldV = oldHeap.getFinalValue(table, p);
        BVNodeId newV = newHeap.getFinalValue(table, p);
        if (oldV != newV) {
            orCond(ctx.make_binary(BVOp::Ne, oldV, newV));
        }
        // `true` left where the other left 1.
        const BVNodeId oldK = oldHeap.kindAt(table, p), newK = newHeap.kindAt(table, p);
        if (oldK != newK) orCond(ctx.make_binary(BVOp::Ne, oldK, newK));
    }

    std::set<std::string> symBases;
    for (const auto& [b, _] : oldSymByBase) symBases.insert(b);
    for (const auto& [b, _] : newSymByBase) symBases.insert(b);

    for (const std::string& b : symBases) {
        const auto& ow = oldSymByBase[b];
        const auto& nw = newSymByBase[b];
        if (ow.size() == nw.size()) {
            for (size_t i = 0; i < ow.size(); ++i) {
                if (outCheckedPaths) outCheckedPaths->push_back(ow[i].fullPath);
                if (ow[i].idxNode != nw[i].idxNode) {
                    orCond(ctx.make_binary(BVOp::Ne, ow[i].idxNode, nw[i].idxNode));
                }
                if (ow[i].valNode != nw[i].valNode) {
                    orCond(ctx.make_binary(BVOp::Ne, ow[i].valNode, nw[i].valNode));
                }
                const BVNodeId ok = oldHeap.kindAt(table, ow[i].fullPath), nk = newHeap.kindAt(table, nw[i].fullPath);
                if (ok != nk) orCond(ctx.make_binary(BVOp::Ne, ok, nk));
            }
        } else {
            for (const auto& w : ow) {
                if (outCheckedPaths) outCheckedPaths->push_back(w.fullPath);
                BVNodeId nv = newHeap.getFinalValue(table, w.fullPath);
                if (w.valNode != nv) orCond(ctx.make_binary(BVOp::Ne, w.valNode, nv));
                const BVNodeId ok = oldHeap.kindAt(table, w.fullPath), nk = newHeap.kindAt(table, w.fullPath);
                if (ok != nk) orCond(ctx.make_binary(BVOp::Ne, ok, nk));
            }
            for (const auto& w : nw) {
                if (outCheckedPaths) outCheckedPaths->push_back(w.fullPath);
                BVNodeId ov = oldHeap.getFinalValue(table, w.fullPath);
                if (ov != w.valNode) orCond(ctx.make_binary(BVOp::Ne, ov, w.valNode));
                const BVNodeId ok = oldHeap.kindAt(table, w.fullPath), nk = newHeap.kindAt(table, w.fullPath);
                if (ok != nk) orCond(ctx.make_binary(BVOp::Ne, ok, nk));
            }
        }
    }

    return mismatch;
}

void minimizeCounterexampleModel(const BVContext& ctx,
                                 BVNodeId badCond,
                                 size_t totalVars,
                                 int32_t domainMin,
                                 int32_t domainMax,
                                 std::vector<uint64_t>& bestModel) {
    static constexpr int32_t kSmallCandidates[] = {
        0, 1, -1, 2, -2, 3, -3, 4, -4, 5, 7, 8, -8, 10, 16, 31, 32, -32, 64, 100, -128, 127
    };
    if (totalVars == 1) {
        for (int32_t c0 : kSmallCandidates) {
            if (c0 < domainMin || c0 > domainMax) continue;
            std::vector<uint64_t> cand{static_cast<uint64_t>(static_cast<uint32_t>(c0))};
            if (ctx.eval_concrete(badCond, cand) != 0) {
                bestModel = std::move(cand);
                return;
            }
        }
    } else if (totalVars == 2) {
        for (int32_t c0 : kSmallCandidates) {
            if (c0 < domainMin || c0 > domainMax) continue;
            for (int32_t c1 : kSmallCandidates) {
                if (c1 < domainMin || c1 > domainMax) continue;
                std::vector<uint64_t> cand{static_cast<uint64_t>(static_cast<uint32_t>(c0)),
                                           static_cast<uint64_t>(static_cast<uint32_t>(c1))};
                if (ctx.eval_concrete(badCond, cand) != 0) {
                    bestModel = std::move(cand);
                    return;
                }
            }
        }
    }
}

void minimizeFloatCounterexampleModel(const BVContext& ctx,
                                      BVNodeId badCond,
                                      size_t totalVars,
                                      std::vector<uint64_t>& bestModel) {
    const double kFloatCandidates[] = {
        0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 2.0, -2.0, 3.0, -3.0, 4.0, -4.0,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity()
    };
    auto toBits = [](double d) {
        uint64_t b = 0;
        std::memcpy(&b, &d, sizeof(double));
        return b;
    };
    if (totalVars == 1) {
        for (double d0 : kFloatCandidates) {
            std::vector<uint64_t> cand{toBits(d0)};
            if (ctx.eval_concrete(badCond, cand) != 0) {
                bestModel = std::move(cand);
                return;
            }
        }
    } else if (totalVars == 2) {
        for (double d0 : kFloatCandidates) {
            for (double d1 : kFloatCandidates) {
                std::vector<uint64_t> cand{toBits(d0), toBits(d1)};
                if (ctx.eval_concrete(badCond, cand) != 0) {
                    bestModel = std::move(cand);
                    return;
                }
            }
        }
    }
}

}  // namespace bronze::check
