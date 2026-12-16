#include "check/prove_equiv_sym.h"
#include "check/prove_equiv_calls_helpers.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>

#include "opt/core/cfg.h"

namespace bronze::check {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;
using namespace calls_detail;

void SymbolicIlBuilder::buildScopeTables() {
    using Op = il::Op;
    if (!creatorHopsBuilt_) {
        creatorHopsBuilt_ = true;
        const uint32_t nf = static_cast<uint32_t>(mod_.functions.size());
        std::vector<std::unordered_map<il::ValueId, const il::Instruction*>> defs(nf);
        for (uint32_t ci = 0; ci < nf; ++ci)
            for (const auto& b : mod_.functions[ci].blocks)
                for (const auto& i : b.instructions)
                    if (i.result != il::kNoValue) defs[ci][i.result] = &i;
        // The scopes of function ci from v up to its env parameter (v first);
        // false where v is not plainly one of them.
        auto localChain = [&](uint32_t ci, il::ValueId v, std::vector<il::ValueId>& out) {
            for (int g = 0; g < 64; ++g) {
                if (mod_.functions[ci].needsEnv && v == 0) return true;
                auto it = defs[ci].find(v);
                if (it == defs[ci].end() || it->second->op != Op::EnvCreate || it->second->operands.empty()) {
                    return false;
                }
                out.push_back(v);
                v = it->second->operands[0];
                // A function given no environment begins its own.
                if (!mod_.functions[ci].needsEnv) {
                    auto p = defs[ci].find(v);
                    if (p != defs[ci].end() && p->second->op == Op::ConstUndefined) return true;
                }
            }
            return false;
        };
        for (uint32_t ci = 0; ci < nf; ++ci) {
            for (const auto& b : mod_.functions[ci].blocks) {
                for (const auto& i : b.instructions) {
                    if (i.op != Op::CreateFunction) continue;
                    std::vector<il::ValueId> scopes;
                    const bool plain = !i.operands.empty() && localChain(ci, i.operands[0], scopes);
                    const uint32_t h = plain ? static_cast<uint32_t>(scopes.size()) : UINT32_MAX;
                    auto [it, fresh] = creatorHops_.emplace(i.calleeIndex, std::make_pair(ci, h));
                    if (!fresh && it->second != std::make_pair(ci, h)) it->second.second = UINT32_MAX;
                    if (fresh) creatorScopes_[i.calleeIndex] = std::move(scopes);
                }
            }
        }
        // The scope (function, env.create) env.set's `env` at `depth` names.
        auto target = [&](uint32_t fi, il::ValueId v, uint32_t depth)
            -> std::optional<std::pair<uint32_t, il::ValueId>> {
            std::vector<il::ValueId> local;
            if (!localChain(fi, v, local)) return std::nullopt;
            if (depth < local.size()) return std::make_pair(fi, local[depth]);
            uint32_t r = depth - static_cast<uint32_t>(local.size());
            for (int g = 0; g < 16; ++g) {
                auto it = creatorHops_.find(fi);
                if (it == creatorHops_.end() || it->second.second == UINT32_MAX) return std::nullopt;
                const auto& sc = creatorScopes_[fi];
                if (r < sc.size()) return std::make_pair(it->second.first, sc[r]);
                r -= static_cast<uint32_t>(sc.size());
                fi = it->second.first;
                if (!mod_.functions[fi].needsEnv) return std::nullopt;
            }
            return std::nullopt;
        };
        // Each scope's slots: how often set anywhere, and to what where set
        // by the function that makes the scope.
        using SlotKey = std::tuple<uint32_t, il::ValueId, uint32_t>;
        std::map<SlotKey, int> sets;
        std::map<SlotKey, il::ValueId> setTo;
        std::map<SlotKey, std::pair<il::BlockId, size_t>> setAt;
        std::set<uint32_t> killedSlots;   // set where it is not known which scope's
        std::set<uint32_t> referenced;    // func.ref'd: made other than by create.func
        for (uint32_t fi = 0; fi < nf; ++fi) {
            const auto& blocks = mod_.functions[fi].blocks;
            for (il::BlockId bi = 0; bi < blocks.size(); ++bi) {
                for (size_t pos = 0; pos < blocks[bi].instructions.size(); ++pos) {
                    const auto& i = blocks[bi].instructions[pos];
                    if (i.op == Op::FunctionRef) referenced.insert(i.calleeIndex);
                    if (i.op != Op::EnvSet || i.operands.size() < 2) continue;
                    const auto t = target(fi, i.operands[0], i.envDepth);
                    if (!t) {
                        killedSlots.insert(i.envIndex);
                        continue;
                    }
                    const SlotKey key{t->first, t->second, i.envIndex};
                    ++sets[key];
                    if (t->first == fi) {
                        setTo[key] = i.operands[1];
                        setAt[key] = {bi, pos};
                    } else {
                        sets[key] = 2;   // set by another function: any value
                    }
                }
            }
        }
        funcReferenced_ = std::move(referenced);
        for (const auto& [key, n] : sets) {
            if (n != 1 || killedSlots.count(std::get<2>(key)) || !setTo.count(key)) continue;
            slotsSetOnceByMaker_.insert(key);
            const auto& def = defs[std::get<0>(key)];
            auto d = def.find(setTo[key]);
            if (d == def.end() || d->second->op != Op::CreateFunction || d->second->operands.empty()) continue;
            slotFunctions_[key] = {d->second->calleeIndex, d->second->operands[0], setAt[key].first,
                                   setAt[key].second};
        }
    }
}

uint64_t SymbolicIlBuilder::resolveEnvSlotKey(const SymState& st,
                                              il::ValueId envVal,
                                              uint32_t depth,
                                              uint32_t index) const {
    uint32_t cur = 0;
    auto it = st.envIds.find(envVal);
    if (it != st.envIds.end()) cur = it->second;
    for (uint32_t d = 0; d < depth; ++d) {
        auto pIt = st.envParent.find(cur);
        if (pIt != st.envParent.end()) cur = pIt->second;
        else cur = 0;
    }
    return (static_cast<uint64_t>(cur) << 32) | index;
}

BVNodeId SymbolicIlBuilder::getVal(const SymState& st, il::ValueId v) const {
    auto it = st.values.find(v);
    return (it != st.values.end()) ? it->second : zero64_;
}

BVNodeId SymbolicIlBuilder::toBool1(BVNodeId node) {
    if (ctx_.width(node) == 1) return node;
    BVNodeId b64 = toBV64(node);
    const brass::verify::BVNode n = ctx_.nodes()[b64];
    if (!floatMode_) {
        if (n.op == BVOp::ZExt && ctx_.width(n.a) == 1) return n.a;
        return ctx_.make_binary(BVOp::Ne, b64, zero64_);
    }
    if (n.op == BVOp::Ite && n.b == f64One_ && n.c == zero64_) return n.a;
    return ctx_.make_binary(BVOp::And, ctx_.make_binary(BVOp::FEq, b64, b64, 1),
                            ctx_.make_binary(BVOp::FNe, b64, zero64_, 1), 1);
}

BVNodeId SymbolicIlBuilder::toBV64(BVNodeId node) {
    uint32_t w = ctx_.width(node);
    if (w >= 64) return node;
    if (w == 1) return floatMode_ ? ctx_.make_ite(node, f64One_, zero64_) : ctx_.make_zext(node, 63);
    return floatMode_ ? ctx_.make_unary(BVOp::SiToFp, node, 64) : ctx_.make_sext(node, 64 - w);
}

BVNodeId SymbolicIlBuilder::toSInt32In64(BVNodeId node) {
    if (floatMode_) {
        return ctx_.make_unary(BVOp::SiToFp, evalFloatToInt32Node(ctx_, toBV64(node)), 64);
    }
    return ctx_.make_sext(ctx_.make_extract(toBV64(node), 31, 0), 32);
}

BVNodeId SymbolicIlBuilder::kindConst(uint64_t kind) const {
    return ctx_.make_const(kind, kKindWidth);
}

BVNodeId SymbolicIlBuilder::kindOf(const SymState& st, il::ValueId v) const {
    auto it = st.valueKind.find(v);
    return it == st.valueKind.end() ? kindConst(kKindNumber) : it->second;
}

BVNodeId SymbolicIlBuilder::effKind(const SymState& st, il::ValueId v) const {
    const BVNodeId k = kindOf(st, v);
    return (st.undefValues.count(v) && k == kindConst(kKindNumber)) ? kindConst(kKindNullish) : k;
}

bool SymbolicIlBuilder::hasSymbolicKinds(const SymState& st, const std::string& base) const {
    for (const auto& [p, k] : st.heap.writeKinds) {
        std::string wBase;
        BVNodeId idx = 0;
        if (parseSymbolicIdxPath(p, wBase, idx) && st.heap.resolveObjPath(wBase) == base) return true;
    }
    return false;
}

// `key` as an index node (a number, or a short string packed as a key is),
// 0 where none can be it.
static BVNodeId keyAsIndexNode(BVContext& ctx, const std::string& key) {
    if (key.empty() || key == "length") return 0;
    if (key.find_first_not_of("0123456789") == std::string::npos && key.size() < 19)
        return ctx.make_const(std::stoull(key), 64);
    if (key.find_first_of(".[") == std::string::npos && key.size() <= kMaxBoundedSeqLen)
        return ctx.make_const(packConcreteString64(key), 64);
    return 0;
}

void SymbolicIlBuilder::storeKind(SymState& st, il::ValueId recv, const std::string& key, il::ValueId val) {
    const std::string base = st.heap.lookupObjPath(recv);
    if (base.empty() || key.empty()) return;
    const std::string rb = st.heap.resolveObjPath(base);
    const std::string path = rb + "." + key;
    const BVNodeId k = val == il::kNoValue ? kindConst(kKindNumber) : effKind(st, val);
    // Elements written at an unknown index with a kind of their own: one
    // that may be this key is of this kind where it is, and this key's kind
    // is kept even where a number's (no entry would read as theirs).
    if (hasSymbolicKinds(st, rb)) {
        if (const BVNodeId at = keyAsIndexNode(ctx_, key); at != 0) {
            for (auto& [p, wk] : st.heap.writeKinds) {
                std::string wBase;
                BVNodeId idx = 0;
                if (parseSymbolicIdxPath(p, wBase, idx) && st.heap.resolveObjPath(wBase) == rb && wk != k)
                    wk = ctx_.make_ite(ctx_.make_binary(BVOp::Eq, idx, at, 1), k, wk);
            }
        }
        st.heap.writeKinds[path] = k;
        return;
    }
    if (k == kindConst(kKindNumber)) st.heap.writeKinds.erase(path);
    else st.heap.writeKinds[path] = k;
}

BVNodeId SymbolicIlBuilder::symbolicKindsAt(const SymState& st, const std::string& base, BVNodeId idx,
                                            BVNodeId otherwise) {
    BVNodeId k = otherwise;
    for (const auto& [p, wk] : st.heap.writeKinds) {
        std::string wBase;
        BVNodeId at = 0;
        if (parseSymbolicIdxPath(p, wBase, at) && st.heap.resolveObjPath(wBase) == base)
            k = ctx_.make_ite(ctx_.make_binary(BVOp::Eq, idx, at, 1), wk, k);
    }
    return k;
}

void SymbolicIlBuilder::loadKind(SymState& st, il::ValueId recv, const std::string& key, il::ValueId result) {
    loadKindHere(st, recv, key, result);
    // An element not written at this key, that one written at an unknown
    // index may be: its kind where it is.
    const std::string base = st.heap.lookupObjPath(recv);
    if (base.empty() || key.empty() || result == il::kNoValue) return;
    const std::string rb = st.heap.resolveObjPath(base);
    const std::string path = rb + "." + key;
    if (st.heap.writeKinds.count(path) || st.heap.writes.count(path) || !hasSymbolicKinds(st, rb)) return;
    if (const BVNodeId at = keyAsIndexNode(ctx_, key); at != 0)
        setKind(st, result, symbolicKindsAt(st, rb, at, effKind(st, result)));
}

void SymbolicIlBuilder::loadKindHere(SymState& st, il::ValueId recv, const std::string& key, il::ValueId result) {
    const std::string base = st.heap.lookupObjPath(recv);
    if (base.empty() || key.empty() || result == il::kNoValue) return;
    const std::string path = st.heap.resolveObjPath(base) + "." + key;
    auto it = st.heap.writeKinds.find(path);
    if (it != st.heap.writeKinds.end()) {
        setKind(st, result, it->second);
        return;
    }
    // A field of an object the function was given, not written here: it
    // may be missing (undefined) or null, which is an unknown of where it
    // is, the same in both versions (`opts.depth !== undefined` is not
    // always true).
    const std::string root = path.substr(0, path.find('.'));
    const bool input = path.find('[') == std::string::npos && path.find('@') == std::string::npos &&
                       (root == "this" || (root.size() > 4 && root.compare(0, 4, "arg_") == 0 &&
                                           std::all_of(root.begin() + 4, root.end(),
                                                       [](char c) { return c >= '0' && c <= '9'; })));
    if (!input || st.heap.writes.count(path) || !heapTable_.nullTestedKeys().count(key)) return;
    // Of what the calls before it left too: a call outside given the object
    // may set or delete the field.
    const BVNodeId where = ctx_.make_const(hashStringLiteral(path), 64);
    const BVNodeId world = st.heap.world != 0 ? st.heap.world : heapTable_.worldStart();
    setKind(st, result,
            ctx_.make_ite(ctx_.make_uf("field:missing", {where, world}, 1), kindConst(kKindNullish),
                          ctx_.make_ite(ctx_.make_uf("field:null", {where, world}, 1), kindConst(kKindNull),
                                        kindConst(kKindNumber))));
}

BVNodeId SymbolicIlBuilder::nullishKind(BVNodeId kind) {
    if (kind == kindConst(kKindNumber) || kind == kindConst(kKindBool)) return zero1_;
    if (kind == kindConst(kKindNullish) || kind == kindConst(kKindNull)) return one1_;
    return ctx_.make_binary(BVOp::Ugt, kind, kindConst(kKindBool), 1);
}

void SymbolicIlBuilder::setKind(SymState& st, il::ValueId v, BVNodeId kind) const {
    if (kind == kindConst(kKindNumber)) st.valueKind.erase(v);
    else st.valueKind[v] = kind;
}

BVNodeId SymbolicIlBuilder::returnKindOf(const SymEvalOutcome& out) const {
    return out.returnKind == kNoKind ? kindConst(kKindNumber) : out.returnKind;
}

BVNodeId SymbolicIlBuilder::mergeKinds(BVNodeId cond, BVNodeId tKind, BVNodeId fKind) {
    return tKind == fKind ? tKind : ctx_.make_ite(cond, tKind, fKind);
}

void SymbolicIlBuilder::applyEdgeArgsInPlace(const il::Function& fn,
                                             const il::BlockTarget& edge,
                                             SymState& state) {
    if (edge.block >= fn.blocks.size()) return;
    const auto& targetBlk = fn.blocks[edge.block];
    std::vector<std::pair<il::ValueId, BVNodeId>> updates;
    std::vector<std::pair<il::ValueId, bool>> undefUpdates;
    std::vector<std::pair<il::ValueId, BVNodeId>> kindUpdates;
    std::vector<std::pair<il::ValueId, bool>> hashedUpdates;
    updates.reserve(targetBlk.params.size());
    for (size_t k = 0; k < targetBlk.params.size() && k < edge.args.size(); ++k) {
        il::ValueId src = edge.args[k], dst = targetBlk.params[k].id;
        updates.emplace_back(dst, toBV64(getVal(state, src)));
        undefUpdates.emplace_back(dst, state.undefValues.count(src) > 0);
        hashedUpdates.emplace_back(dst, state.hashedStrings.count(src) > 0);
        kindUpdates.emplace_back(dst, kindOf(state, src));
        state.heap.propagateAlias(src, dst);
        if (state.funcRefs.count(src)) state.funcRefs[dst] = state.funcRefs[src];
        if (state.funcEnvs.count(src)) state.funcEnvs[dst] = state.funcEnvs[src];
        if (state.ctorOf.count(src)) state.ctorOf[dst] = state.ctorOf[src];
        if (state.globalRefs.count(src)) state.globalRefs[dst] = state.globalRefs[src];
        if (state.envIds.count(src)) state.envIds[dst] = state.envIds[src];
        if (state.arrayValues.count(src)) state.arrayValues[dst] = state.arrayValues[src];
    }
    for (const auto& [dst, val] : updates) state.values[dst] = val;
    for (const auto& [dst, isU] : undefUpdates) {
        if (isU) state.undefValues.insert(dst);
        else state.undefValues.erase(dst);
    }
    for (const auto& [dst, isH] : hashedUpdates) {
        if (isH) state.hashedStrings.insert(dst);
        else state.hashedStrings.erase(dst);
    }
    for (const auto& [dst, kind] : kindUpdates) setKind(state, dst, kind);
}

void SymbolicIlBuilder::saveModuleInitSnapshot(const SymState& state) {
    if (!inModuleInit_) return;
    for (const auto& [k, v] : state.envSlots) moduleState_.envSlots[k] = v;
    for (const auto& [k, v] : state.envGlobalRefs) moduleState_.envGlobalRefs[k] = v;
    for (const auto& [k, v] : state.envArrays) moduleState_.envArrays[k] = v;
    for (const auto& [k, v] : state.envParent) moduleState_.envParent[k] = v;
    for (const auto& [k, v] : state.envFuncRefs) moduleState_.envFuncRefs[k] = v;
    for (const auto& [k, v] : state.envFuncEnvs) moduleState_.envFuncEnvs[k] = v;
    for (uint64_t k : state.envUndef) moduleState_.envUndef.insert(k);
    for (const auto& [k, v] : state.envKinds) moduleState_.envKinds[k] = v;
    for (const auto& [k, v] : state.envOrigin) moduleState_.envOrigin[k] = v;
    moduleState_.nextEnvId = std::max(moduleState_.nextEnvId, state.nextEnvId);
    for (const auto& [k, v] : state.funcCapturedEnvs) moduleState_.funcCapturedEnvs[k] = v;
    for (const auto& [k, v] : state.protoToCtor) moduleState_.protoToCtor[k] = v;
    for (const auto& [k, v] : state.ctorToProto) moduleState_.ctorToProto[k] = v;
    for (const auto& [k, v] : state.funcOwnerCtor) moduleState_.funcOwnerCtor[k] = v;
    if (state.moduleCtorIdx != UINT32_MAX) moduleState_.moduleCtorIdx = state.moduleCtorIdx;
    for (const auto& [k, v] : state.heap.envObjPaths) moduleState_.heap.envObjPaths[k] = v;
    for (const auto& [k, v] : state.heap.writes) {
        moduleState_.heap.writes[k] = v;
        auto kIt = state.heap.writeKinds.find(k);
        if (kIt != state.heap.writeKinds.end()) moduleState_.heap.writeKinds[k] = kIt->second;
        else moduleState_.heap.writeKinds.erase(k);
    }
    for (const auto& [k, v] : state.heap.propFuncRefs) moduleState_.heap.propFuncRefs[k] = v;
    for (const auto& [k, v] : state.heap.propFuncEnvs) moduleState_.heap.propFuncEnvs[k] = v;
    for (const auto& [k, v] : state.heap.propGlobalRefs) moduleState_.heap.propGlobalRefs[k] = v;
    for (const auto& s : state.heap.stringPaths) moduleState_.heap.stringPaths.insert(s);
    for (const auto& a : state.heap.arrayPaths) moduleState_.heap.arrayPaths.insert(a);
    moduleState_.heap.localObjCounter = std::max(moduleState_.heap.localObjCounter, state.heap.localObjCounter);
}

const il::Function* findMethodCalleeInModule(const il::Module& mod,
                                             const SymbolicHeapState& heap,
                                             const std::string& recvPath,
                                             const std::string& method) {
    if (!recvPath.empty()) {
        auto pIt = heap.propFuncRefs.find(recvPath + "." + method);
        if (pIt != heap.propFuncRefs.end() && pIt->second < mod.functions.size()) {
            return &mod.functions[pIt->second];
        }
    }
    std::string dotMethod = "." + method;
    for (const auto& [k, fnIdx] : heap.propFuncRefs) {
        if (fnIdx < mod.functions.size() && k.size() > dotMethod.size() &&
            k.compare(k.size() - dotMethod.size(), dotMethod.size(), dotMethod) == 0) {
            return &mod.functions[fnIdx];
        }
    }
    std::string underMethod = "_" + method;
    for (const auto& cand : mod.functions) {
        if (cand.isExternal || cand.isEntryPoint || cand.name == "main") continue;
        if (cand.name == method || cand.displayName == method ||
            (cand.displayName.size() > dotMethod.size() &&
             cand.displayName.compare(cand.displayName.size() - dotMethod.size(),
                                      dotMethod.size(), dotMethod) == 0) ||
            (cand.name.size() > underMethod.size() &&
             cand.name.compare(cand.name.size() - underMethod.size(),
                               underMethod.size(), underMethod) == 0)) {
            return &cand;
        }
    }
    return nullptr;
}


uint32_t ownerCtorOf(const il::Module& mod, const il::Function& fn) {
    const std::string& dn = fnDisplayName(fn);
    const auto dot = dn.find('.');
    if (dot == std::string::npos || dot == 0) return UINT32_MAX;
    const std::string cls = dn.substr(0, dot);
    for (size_t ci = 0; ci < mod.functions.size(); ++ci) {
        const auto& cf = mod.functions[ci];
        if (!cf.isExternal && !cf.isEntryPoint && (cf.name == cls || cf.displayName == cls)) {
            return static_cast<uint32_t>(ci);
        }
    }
    return UINT32_MAX;
}

const il::Function* classMethodOf(const il::Module& mod, uint32_t ctorIdx, const std::string& method) {
    if (ctorIdx >= mod.functions.size()) return nullptr;
    const std::string want = fnDisplayName(mod.functions[ctorIdx]) + "." + method;
    for (const auto& f : mod.functions) {
        if (!f.isExternal && !f.blocks.empty() && fnDisplayName(f) == want) return &f;
    }
    return nullptr;
}

SymEvalOutcome SymbolicIlBuilder::invokeCallee(const il::Function& callee,
                                               const il::Instruction& inst,
                                               size_t startOp,
                                               const std::string& thisPath,
                                               uint32_t envId,
                                               uint32_t inlineDepth,
                                               SymState& state,
                                               bool writeScalarRet,
                                               bool isConstructCall) {
    uint32_t calleeIdx = UINT32_MAX;
    for (size_t fi = 0; fi < mod_.functions.size(); ++fi) {
        if (&mod_.functions[fi] == &callee) {
            calleeIdx = static_cast<uint32_t>(fi);
            break;
        }
    }
    if (envId == 0 && calleeIdx != UINT32_MAX && state.funcCapturedEnvs.count(calleeIdx)) {
        envId = state.funcCapturedEnvs[calleeIdx];
    }
    uint32_t callerThisCtor = UINT32_MAX;
    std::string effThis = thisPath.empty() ? "this" : thisPath;
    for (const auto& [vid, p] : state.heap.objPaths) {
        if (p == effThis && state.ctorOf.count(vid)) {
            callerThisCtor = state.ctorOf[vid];
            break;
        }
    }
    std::vector<BVNodeId> callArgs;
    std::vector<std::string> callPaths;
    std::vector<bool> callUndef;
    std::vector<uint32_t> callCtors;
    std::vector<BVNodeId> callKinds;
    for (size_t k = startOp; k < inst.operands.size(); ++k) {
        il::ValueId opId = inst.operands[k];
        callArgs.push_back(toBV64(getVal(state, opId)));
        callKinds.push_back(kindOf(state, opId));
        callPaths.push_back(state.heap.lookupObjPath(opId));
        callUndef.push_back(state.undefValues.count(opId) > 0);
        callCtors.push_back(state.ctorOf.count(opId) ? state.ctorOf[opId] : UINT32_MAX);
    }
    auto sub = evalFunction(callee, callArgs, inlineDepth + 1, &state.heap,
                            effThis, &callPaths, envId, &callUndef, isConstructCall,
                            callerThisCtor, &callCtors, &state, &callKinds);
    if (!sub.supported || !sub.hasReturn) {
        return {false, sub.unsupportedReason.empty() ? "callee hit loop unroll bound" : sub.unsupportedReason,
                false, zero64_, {}, {}, zero1_};
    }
    BVNodeId calleeThrew = (sub.threwNode != 0) ? sub.threwNode : zero1_;
    // What the callee left (where it threw, as at its throw) is what the
    // caller has from here, and where it threw, what the caller leaves.
    state.heap.writes = std::move(sub.finalHeap.writes);
    state.heap.writeKinds = std::move(sub.finalHeap.writeKinds);
    state.heap.world = sub.finalHeap.world;
    state.heap.escapedLocals = std::move(sub.finalHeap.escapedLocals);
    state.heap.fixedLength = std::move(sub.finalHeap.fixedLength);
    if (calleeThrew != zero1_) noteThrow(state, calleeThrew, state.heap);
    if (calleeThrew < ctx_.nodes().size() && ctx_.nodes()[calleeThrew].op == BVOp::Const &&
        ctx_.nodes()[calleeThrew].imm != 0) {
        return {true, {}, true, zero64_, leftHeap(state), {}, one1_};
    }
    if (sub.exceededBoundNode != 0 && sub.exceededBoundNode != zero1_) {
        state.exceededCond = (state.exceededCond == 0 || state.exceededCond == zero1_)
                                 ? sub.exceededBoundNode
                                 : ctx_.make_binary(BVOp::Or, state.exceededCond, sub.exceededBoundNode);
    }
    state.heap.propObjAliases = std::move(sub.finalHeap.propObjAliases);
    // Which object a variable holds, as the callee (handed the caller's)
    // left it: it may have assigned one of its caller's.
    if (!inModuleInit_) state.heap.envObjPaths = std::move(sub.finalHeap.envObjPaths);
    state.heap.propFuncRefs = std::move(sub.finalHeap.propFuncRefs);
    state.heap.propFuncEnvs = std::move(sub.finalHeap.propFuncEnvs);
    state.heap.propGlobalRefs = std::move(sub.finalHeap.propGlobalRefs);
    for (const auto& [nid, iv] : sub.finalHeap.refinedIntervals) {
        if (nid == sub.returnVal) state.heap.refinedIntervals[nid] = iv;
    }
    for (const auto& s : sub.finalHeap.stringPaths) state.heap.stringPaths.insert(s);
    for (const auto& a : sub.finalHeap.arrayPaths) state.heap.arrayPaths.insert(a);
    state.heap.localObjCounter = sub.finalHeap.localObjCounter;
    if (inModuleInit_) {
        for (const auto& [k, v] : moduleState_.envSlots) state.envSlots[k] = v;
        for (const auto& [k, v] : moduleState_.envGlobalRefs) state.envGlobalRefs[k] = v;
        for (const auto& [k, v] : moduleState_.envArrays) state.envArrays[k] = v;
        for (const auto& [k, v] : moduleState_.envParent) state.envParent[k] = v;
        for (const auto& [k, v] : moduleState_.envFuncRefs) state.envFuncRefs[k] = v;
        for (const auto& [k, v] : moduleState_.envFuncEnvs) state.envFuncEnvs[k] = v;
        for (const auto& [k, v] : moduleState_.envKinds) state.envKinds[k] = v;
        state.nextEnvId = std::max(state.nextEnvId, moduleState_.nextEnvId);
        for (const auto& [k, v] : moduleState_.funcCapturedEnvs) state.funcCapturedEnvs[k] = v;
        for (const auto& [k, v] : moduleState_.protoToCtor) state.protoToCtor[k] = v;
        for (const auto& [k, v] : moduleState_.ctorToProto) state.ctorToProto[k] = v;
        for (const auto& [k, v] : moduleState_.funcOwnerCtor) state.funcOwnerCtor[k] = v;
        if (moduleState_.moduleCtorIdx != UINT32_MAX) state.moduleCtorIdx = moduleState_.moduleCtorIdx;
    }
    if (writeScalarRet && inst.result != il::kNoValue) state.values[inst.result] = sub.returnVal;
    if (!sub.returnObjPath.empty() && inst.result != il::kNoValue) {
        state.heap.objPaths[inst.result] = sub.returnObjPath;
        state.values[inst.result] = sub.returnVal;
    }
    if (inst.result != il::kNoValue) {
        setKind(state, inst.result, returnKindOf(sub));
        if (sub.returnFuncRef != UINT32_MAX) {
            state.funcRefs[inst.result] = sub.returnFuncRef;
            state.funcEnvs[inst.result] = sub.returnFuncEnv;
        }
        if (sub.returnCtorOf != UINT32_MAX) {
            state.ctorOf[inst.result] = sub.returnCtorOf;
        }
        if (!sub.returnGlobalRef.empty()) {
            state.globalRefs[inst.result] = sub.returnGlobalRef;
        }
        if (!sub.returnArray.empty()) {
            state.arrayValues[inst.result] = sub.returnArray;
        }
    }
    return {true, {}, false, zero64_, {}, {}, zero1_};
}

SymEvalOutcome SymbolicIlBuilder::evalConstructOp(const il::Instruction& inst,
                                                  uint32_t inlineDepth,
                                                  SymState& state) {
    uint32_t ctorIdx = UINT32_MAX;
    uint32_t ctorEnv = 0;
    if (!inst.operands.empty()) {
        il::ValueId op0 = inst.operands[0];
        if (state.funcRefs.count(op0)) {
            ctorIdx = state.funcRefs[op0];
            ctorEnv = state.funcEnvs.count(op0) ? state.funcEnvs[op0] : 0;
        } else {
            BVNodeId v0 = toBV64(getVal(state, op0));
            if (v0 < ctx_.nodes().size() && ctx_.nodes()[v0].op == BVOp::Const &&
                (ctx_.nodes()[v0].imm >> 48) == 0x00F0u) {
                ctorIdx = static_cast<uint32_t>(ctx_.nodes()[v0].imm & 0xFFFFFFFFu);
                ctorEnv = static_cast<uint32_t>((ctx_.nodes()[v0].imm >> 32) & 0xFFFFu);
            }
        }
    }
    if (!inModuleInit_ && !inst.operands.empty() &&
        ctorIdx == UINT32_MAX && !state.globalRefs.count(inst.operands[0])) {
        return {false, "unsupported IL operation: construct on unknown target", false, zero64_, {}, {}, zero1_};
    }
    // The object below is an array's: its length (and elements) from the
    // arguments. Any other constructor outside the module makes an object
    // its arguments decide, which is a call outside.
    if (heapTable_.opaqueCalls() && ctorIdx == UINT32_MAX && !inst.operands.empty() &&
        state.globalRefs.count(inst.operands[0])) {
        static const std::set<std::string> kArrayCtors = {
            "Array", "ArrayBuffer", "Int8Array", "Uint8Array", "Uint8ClampedArray", "Int16Array", "Uint16Array",
            "Int32Array", "Uint32Array", "Float32Array", "Float64Array", "BigInt64Array", "BigUint64Array"};
        // An error made of its message, which nothing else reads or sees.
        static const std::set<std::string> kErrorCtors = {"Error", "TypeError", "RangeError", "SyntaxError",
                                                          "ReferenceError", "EvalError", "URIError"};
        const std::string gName = state.globalRefs[inst.operands[0]];
        // An empty collection module init makes: an object from outside, its
        // own (the n-th of its kind init made), which nothing else holds.
        // What its methods do later is a call outside.
        static const std::set<std::string> kCollections = {"WeakMap", "Map", "Set", "WeakSet"};
        if (inModuleInit_ && inst.operands.size() == 1 && kCollections.count(gName) &&
            inst.result != il::kNoValue) {
            const uint64_t nth = freshHostObjects_++;
            const BVNodeId site = ctx_.make_uf("call:new " + gName, {ctx_.make_const(nth, 64)}, 64);
            state.values[inst.result] = ctx_.make_uf("result:new " + gName, {site}, 64);
            state.valueKind[inst.result] = ctx_.make_uf("kind:new " + gName, {site}, kKindWidth);
            state.undefValues.erase(inst.result);
            return {true, {}, false, zero64_, {}, {}, zero1_};
        }
        // An error init makes changes nothing: an object of this version's
        // own (what is read from it, not taken for the other's).
        if (inModuleInit_ && kErrorCtors.count(gName)) {
            initGuessInto(state, inst.result);
            return {true, {}, false, zero64_, {}, {}, zero1_};
        }
        if (!kArrayCtors.count(gName)) {
            std::vector<il::ValueId> ops(inst.operands.begin() + 1, inst.operands.end());
            return evalOpaqueCall(inst, "new " + gName, gName, il::kNoValue, ops, state,
                                  "construct of " + gName + " outside the module is not modelled",
                                  kErrorCtors.count(gName) > 0);
        }
    }
    state.values[inst.result] = state.heap.createLocalObject(heapTable_, inst.result);
    std::string localPath = state.heap.lookupObjPath(inst.result);
    if (ctorIdx != UINT32_MAX) {
        state.ctorOf[inst.result] = ctorIdx;
        if (ctorIdx < mod_.functions.size() && !mod_.functions[ctorIdx].isExternal) {
            return invokeCallee(mod_.functions[ctorIdx], inst, 1, localPath,
                                ctorEnv, inlineDepth, state, false, true);
        }
    }
    // A typed array made of nothing, a length or an array literal.
    bool typed = false;
    if (ctorIdx == UINT32_MAX && !inst.operands.empty()) {
        if (auto g = state.globalRefs.find(inst.operands[0]); g != state.globalRefs.end()) {
            static const std::set<std::string> kTyped = {
                "Int8Array", "Uint8Array", "Uint8ClampedArray", "Int16Array", "Uint16Array", "Int32Array",
                "Uint32Array", "Float32Array", "Float64Array", "BigInt64Array", "BigUint64Array"};
            typed = kTyped.count(g->second) > 0;
        }
    }
    if (typed) {
        const bool fixed =
            inst.operands.size() < 2 || state.arrayValues.count(inst.operands[1]) ||
            (state.heap.lookupObjPath(inst.operands[1]).empty() && !state.globalRefs.count(inst.operands[1]) &&
             !isOpaqueResult(toBV64(getVal(state, inst.operands[1]))) &&
             effKind(state, inst.operands[1]) == kindConst(kKindNumber));
        if (fixed) state.heap.fixedLength.insert(state.heap.resolveObjPath(localPath));    }
    if (inst.operands.size() >= 2) {
        il::ValueId arg1 = inst.operands[1];
        auto arrIt = state.arrayValues.find(arg1);
        std::string arg1Path = state.heap.lookupObjPath(arg1);
        if (arrIt != state.arrayValues.end()) {
            state.arrayValues[inst.result] = arrIt->second;
            state.heap.evalPropSet(heapTable_, inst.result, "length", ctx_.make_const(arrIt->second.size(), 64));
            for (size_t idx = 0; idx < arrIt->second.size(); ++idx) {
                state.heap.evalPropSet(heapTable_, inst.result, std::to_string(idx), arrIt->second[idx]);
            }
        } else if (!arg1Path.empty() && state.heap.writes.count(arg1Path + ".length")) {
            state.heap.objPaths[inst.result] = arg1Path;
            state.values[inst.result] = toBV64(getVal(state, arg1));
        } else {
            state.heap.evalPropSet(heapTable_, inst.result, "length", toBV64(getVal(state, arg1)), arg1);
            if (inst.operands.size() >= 3) {
                state.heap.evalPropSet(heapTable_, inst.result, "sign", toBV64(getVal(state, inst.operands[2])), inst.operands[2]);
            }
        }
    } else {
        state.heap.evalPropSet(heapTable_, inst.result, "length", zero64_);
    }
    return {true, {}, false, zero64_, {}, {}, zero1_};
}


}  // namespace bronze::check
