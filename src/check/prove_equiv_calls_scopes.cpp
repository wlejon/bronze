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

SymbolicIlBuilder::SymbolicIlBuilder(BVContext& ctx,
                                     const il::Module& mod,
                                     bool strictJs32Bitwise,
                                     SymbolicHeapTable* sharedHeapTable)
    : ctx_(ctx),
      mod_(mod),
      strictJs32Bitwise_(strictJs32Bitwise),
      floatMode_(sharedHeapTable ? sharedHeapTable->isFloatMode() : false),
      ownedHeapTable_(ctx, floatMode_),
      heapTable_(sharedHeapTable ? *sharedHeapTable : ownedHeapTable_) {
    if (sharedHeapTable) {
        ownedHeapTable_.setDomainBounds(sharedHeapTable->domainMin(), sharedHeapTable->domainMax());
    }
    zero1_ = ctx_.make_const(0, 1);
    one1_ = ctx_.make_const(1, 1);
    zero64_ = ctx_.make_const(0, 64);
    one64_ = ctx_.make_const(1, 64);
    f64One_ = makeF64ConstNode(ctx_, 1.0);
    allOnes64_ = ctx_.make_const(~uint64_t{0}, 64);
    initModuleState();
}

SymEvalOutcome SymbolicIlBuilder::evalFunction(const il::Function& fn,
                                               const std::vector<BVNodeId>& argNodes,
                                               uint32_t inlineDepth,
                                               const SymbolicHeapState* callerHeap,
                                               const std::string& thisPath,
                                               const std::vector<std::string>* callerArgPaths,
                                               uint32_t callerEnvId,
                                               const std::vector<bool>* callerUndefArgs,
                                               bool isConstructCall,
                                               uint32_t callerThisCtor,
                                               const std::vector<uint32_t>* callerArgCtors,
                                               SymState* callerEnvState,
                                               const std::vector<BVNodeId>* argKinds) {
    if (fn.blocks.empty() || fn.isExternal) {
        return {false, "external or empty function" + (fn.name.empty() ? std::string() : " (" + fn.name + ")"), false,
                zero64_, {}, {}, zero1_};
    }
    if (inlineDepth > kMaxInlineDepth) {
        return {false, "call recursion depth exceeded", false, zero64_, {}, {}, zero1_};
    }

    SymState initState = moduleState_;
    if (callerEnvState) {
        for (const auto& [k, v] : callerEnvState->envSlots) initState.envSlots[k] = v;
        for (const auto& [k, v] : callerEnvState->envGlobalRefs) initState.envGlobalRefs[k] = v;
        for (const auto& [k, v] : callerEnvState->envArrays) initState.envArrays[k] = v;
        for (const auto& [k, v] : callerEnvState->envParent) initState.envParent[k] = v;
        for (const auto& [k, v] : callerEnvState->envFuncRefs) initState.envFuncRefs[k] = v;
        for (const auto& [k, v] : callerEnvState->envFuncEnvs) initState.envFuncEnvs[k] = v;
        for (uint64_t k : callerEnvState->envUndef) initState.envUndef.insert(k);
        for (const auto& [k, v] : callerEnvState->envKinds) initState.envKinds[k] = v;
        initState.nextEnvId = std::max(initState.nextEnvId, callerEnvState->nextEnvId);
        for (const auto& [k, v] : callerEnvState->funcCapturedEnvs) initState.funcCapturedEnvs[k] = v;
        for (const auto& [k, v] : callerEnvState->protoToCtor) initState.protoToCtor[k] = v;
        for (const auto& [k, v] : callerEnvState->ctorToProto) initState.ctorToProto[k] = v;
        for (const auto& [k, v] : callerEnvState->funcOwnerCtor) initState.funcOwnerCtor[k] = v;
        if (callerEnvState->moduleCtorIdx != UINT32_MAX) {
            initState.moduleCtorIdx = callerEnvState->moduleCtorIdx;
        }
        for (const auto& [k, v] : callerEnvState->heap.envObjPaths) initState.heap.envObjPaths[k] = v;
        for (const auto& [k, v] : callerEnvState->heap.propFuncEnvs) initState.heap.propFuncEnvs[k] = v;
        for (const auto& s : callerEnvState->heap.stringPaths) initState.heap.stringPaths.insert(s);
        for (const auto& a : callerEnvState->heap.arrayPaths) initState.heap.arrayPaths.insert(a);
    }
    initState.isConstructCall = isConstructCall;
    initState.threwCond = zero1_;
    if (callerEnvState) initState.pathCond = callerEnvState->pathCond;
    if (inlineDepth == 0 && argKinds) {
        for (BVNodeId k : *argKinds) {
            if (k == kindConst(kKindNumber)) continue;
            trackUndefUse_ = true;
            argKindNodes_.insert(k);
        }
    }
    if (callerHeap) {
        initState.heap.writes = callerHeap->writes;
        initState.heap.writeKinds = callerHeap->writeKinds;
        initState.heap.propObjAliases = callerHeap->propObjAliases;
        initState.heap.propFuncRefs = callerHeap->propFuncRefs;
        initState.heap.propFuncEnvs = callerHeap->propFuncEnvs;
        initState.heap.propGlobalRefs = callerHeap->propGlobalRefs;
        initState.heap.refinedIntervals = callerHeap->refinedIntervals;
        initState.heap.localObjCounter = callerHeap->localObjCounter;
        // What a function init runs makes (an IIFE's arrays) is init's too,
        // the module's: not a local of the function compared later.
        initState.heap.madeByModuleInit = callerHeap->madeByModuleInit;
        initState.heap.world = callerHeap->world;
        initState.heap.startWorld = callerHeap->startWorld;
        initState.heap.escapedLocals = callerHeap->escapedLocals;
        initState.heap.fixedLength = callerHeap->fixedLength;
    } else if (inlineDepth == 0) {
        for (const auto& [from, to] : seedAliases_) initState.heap.propObjAliases[from] = to;
        initState.heap.startWorld = initState.heap.world;
    }

    uint32_t fnIdx = UINT32_MAX;
    for (size_t fi = 0; fi < mod_.functions.size(); ++fi) {
        if (&mod_.functions[fi] == &fn) {
            fnIdx = static_cast<uint32_t>(fi);
            break;
        }
    }

    uint32_t firstSrc = static_cast<uint32_t>(fn.firstSourceParam());
    for (uint32_t i = 0; i < firstSrc; ++i) initState.values[i] = zero64_;
    if (inlineDepth == 0) {
        foreignEnvs_.clear();
        foreignScope_.clear();
        foreignDepth_.clear();
        capturedEpoch_ = 0;
    }
    if (fn.needsEnv) {
        if (callerEnvId != 0) {
            initState.envIds[0] = callerEnvId;
        } else if (fnIdx != UINT32_MAX && initState.funcCapturedEnvs.count(fnIdx)) {
            initState.envIds[0] = initState.funcCapturedEnvs[fnIdx];
        } else if (inlineDepth == 0 && !inModuleInit_ && fnIdx != UINT32_MAX) {
            // Made by another function: its variables are that function's.
            uint32_t id = foreignEnvChain(initState, fnIdx);
            initState.envIds[0] = id;
            // A scope is an input only where the function that makes it is
            // compared itself (it has a body of its own and is not the
            // module's entry): else what it holds is not known, not shared.
            for (uint32_t d = 0; foreignEnvs_.count(id) && !foreignDepth_.count(id); ++d) {
                auto sc = foreignScope_.find(id);
                bool backed = sc != foreignScope_.end() && sc->second.first < mod_.functions.size();
                if (backed) {
                    const il::Function& maker = mod_.functions[sc->second.first];
                    backed = !maker.isExternal && !maker.blocks.empty() && !maker.isEntryPoint && maker.name != "main";
                }
                foreignDepth_[id] = backed ? d : UINT32_MAX;
                id = initState.envParent[id];
            }
        } else {
            initState.envIds[0] = 0;
        }
    }

    uint32_t ownerCtor = UINT32_MAX;
    if (fnIdx != UINT32_MAX && initState.funcOwnerCtor.count(fnIdx)) {
        ownerCtor = initState.funcOwnerCtor[fnIdx];
    } else if (fn.needsThis && initState.moduleCtorIdx != UINT32_MAX) {
        ownerCtor = initState.moduleCtorIdx;
    }

    if (fn.needsThis) {
        il::ValueId thisParamId = static_cast<il::ValueId>(fn.needsEnv ? 1 : 0);
        initState.receiverId = thisParamId;
        if (isConstructCall && fnIdx != UINT32_MAX) {
            initState.ctorOf[thisParamId] = fnIdx;
        } else if (callerThisCtor != UINT32_MAX) {
            initState.ctorOf[thisParamId] = callerThisCtor;
        } else if (inlineDepth == 0 && ownerCtor != UINT32_MAX && fnIdx != ownerCtor) {
            initState.ctorOf[thisParamId] = ownerCtor;
        }
    }

    uint32_t srcCount = static_cast<uint32_t>(fn.callerParamCount());
    for (uint32_t i = 0; i < srcCount; ++i) {
        il::ValueId pid = firstSrc + i;
        initState.values[pid] = (i < argNodes.size()) ? argNodes[i] : zero64_;
        if ((callerUndefArgs && i < callerUndefArgs->size() && (*callerUndefArgs)[i]) || i >= argNodes.size()) {
            initState.undefValues.insert(pid);
        }
        if (argKinds && i < argKinds->size() && i < argNodes.size()) setKind(initState, pid, (*argKinds)[i]);
        // An argument is an instance of a class only where the caller made
        // one: a method's parameters are not taken for its own class's.
        if (callerArgCtors && i < callerArgCtors->size() && (*callerArgCtors)[i] != UINT32_MAX) {
            initState.ctorOf[pid] = (*callerArgCtors)[i];
        }
        if (initState.values[pid] < ctx_.nodes().size() &&
            ctx_.nodes()[initState.values[pid]].op == BVOp::Const) {
            uint64_t uImm = ctx_.nodes()[initState.values[pid]].imm;
            if ((uImm >> 48) == 0x00F0u) {
                initState.funcRefs[pid] = static_cast<uint32_t>(uImm & 0xFFFFFFFFu);
                initState.funcEnvs[pid] = static_cast<uint32_t>((uImm >> 32) & 0xFFFFu);
            }
        }
    }
    initState.heap.initFunctionHeap(heapTable_, fn, initState.values, thisPath, callerArgPaths);
    initState.envFloor = initState.nextEnvId;
    if (inlineDepth == 0 && !inModuleInit_) topEnvFloor_ = initState.nextEnvId;
    auto out = evalBlockPath(fn, 0, std::move(initState), 0, inlineDepth);
    return out;
}

BVNodeId SymbolicIlBuilder::conj(BVNodeId pc, BVNodeId c) {
    if (pc == 0 || pc == one1_) return c;
    if (c == one1_) return pc;
    return ctx_.make_binary(BVOp::And, pc, c, 1);
}

void SymbolicIlBuilder::noteThrow(SymState& st, BVNodeId threw, const SymbolicHeapState& heapAt) {
    if (threw == 0 || threw == zero1_) return;
    const bool before = st.threwCond != 0 && st.threwCond != zero1_;
    // Only what is compared where both throw: the fields of objects that
    // outlive the call. The calls outside made (the world) are not kept: the
    // world is a chain over every call, so the last tells a difference
    // before the throw as well (a later write can hide an earlier one).
    SymbolicHeapState at = heapAt;
    for (auto it = at.writes.begin(); it != at.writes.end();) {
        it = heapTable_.comparedPath(it->first) ? std::next(it) : at.writes.erase(it);
    }
    for (auto it = at.writeKinds.begin(); it != at.writeKinds.end();) {
        it = heapTable_.comparedPath(it->first) ? std::next(it) : at.writeKinds.erase(it);
    }
    if (!st.throwHeap) {
        st.throwHeap = std::make_shared<const SymbolicHeapState>(std::move(at));
    } else if (at.writes != st.throwHeap->writes || at.writeKinds != st.throwHeap->writeKinds) {
        // Where it had thrown already, that throw's heap stands.
        const BVNodeId fresh = before ? ctx_.make_binary(BVOp::And, threw,
                                                         ctx_.make_binary(BVOp::Xor, st.threwCond, one1_, 1), 1)
                                      : threw;
        st.throwHeap = std::make_shared<const SymbolicHeapState>(
            SymbolicHeapState::mergeBranches(heapTable_, fresh, at, *st.throwHeap));
    }
    st.threwCond = before ? ctx_.make_binary(BVOp::Or, st.threwCond, threw, 1) : threw;
}


void SymbolicIlBuilder::exposeClosureScopes(SymState& st, BVNodeId ret, uint32_t retFnEnv) {
    // Does a function made over one of this run's scopes leave it (returned,
    // stored, or given to a call outside)?
    bool escapes = retFnEnv >= topEnvFloor_ && retFnEnv != 0;
    // One walk over every root (a node is seen once, however many share it),
    // ended by the first function made over one of this run's scopes.
    std::unordered_set<BVNodeId> seen;
    std::vector<BVNodeId> walk;
    auto scan = [&](BVNodeId root) {
        if (escapes || root == 0 || root >= ctx_.nodes().size()) return;
        walk.push_back(root);
        while (!walk.empty() && !escapes) {
            const BVNodeId id = walk.back();
            walk.pop_back();
            if (id == 0 || id >= ctx_.nodes().size() || !seen.insert(id).second) continue;
            const brass::verify::BVNode n = ctx_.nodes()[id];
            if (n.op == BVOp::Const) {
                if ((n.imm >> 48) != 0x00F0u) continue;
                const uint32_t env = static_cast<uint32_t>((n.imm >> 32) & 0xFFFFu);
                if (env != 0 && env >= topEnvFloor_) escapes = true;
                continue;
            }
            if (n.op == BVOp::Var) continue;
            if (n.op == BVOp::UF) {
                for (BVNodeId a : ctx_.uf_args(id)) walk.push_back(a);
                continue;
            }
            walk.push_back(n.a);
            walk.push_back(n.b);
            walk.push_back(n.c);
        }
        walk.clear();
    };
    // (One left in an object of the run's own counts too: the object may be
    // what it returns.)
    scan(ret);
    scan(st.heap.world);
    for (const auto& [k, v] : st.heap.writes) scan(v);
    for (const auto& [k, env] : st.heap.propFuncEnvs) {
        if (env != 0 && env >= topEnvFloor_) escapes = true;
    }
    if (!escapes) return;
    // The run's own objects its variables reach are read by it too: their
    // fields are compared (under their own names; a field of one the run
    // returns is compared already).
    std::set<std::string> roots;
    std::vector<std::string> work;
    auto reachObj = [&](BVNodeId v) {
        std::vector<BVNodeId> toks;
        collectObjectTokens(ctx_, v, toks, 0);
        for (BVNodeId t : toks) {
            const std::string root = SymbolicHeapState::rootOfPath(heapTable_.pathOfToken(t));
            if (isLocalRoot(root) && roots.insert(root).second) work.push_back(root);
        }
    };
    for (const auto& [k, v] : st.envSlots) reachObj(v);
    for (const auto& [k, p] : st.heap.envObjPaths) {
        const std::string root = SymbolicHeapState::rootOfPath(st.heap.resolveObjPath(p));
        if (isLocalRoot(root) && roots.insert(root).second) work.push_back(root);
    }
    while (!work.empty()) {
        const std::string r = work.back();
        work.pop_back();
        for (const auto& [k, v] : st.heap.writes)
            if (SymbolicHeapState::rootOfPath(k) == r) reachObj(v);
        for (const auto& [k, to] : st.heap.propObjAliases)
            if (SymbolicHeapState::rootOfPath(k) == r) {
                const std::string root = SymbolicHeapState::rootOfPath(to);
                if (isLocalRoot(root) && roots.insert(root).second) work.push_back(root);
            }
    }
    std::vector<std::pair<std::string, BVNodeId>> objWrites;
    for (const auto& [k, v] : st.heap.writes)
        if (roots.count(SymbolicHeapState::rootOfPath(k))) objWrites.emplace_back("__closure_obj" + k, v);
    for (auto& [k, v] : objWrites) st.heap.writes[k] = v;
    for (const auto& [k, v] : std::map<std::string, BVNodeId>(st.heap.writeKinds.begin(), st.heap.writeKinds.end()))
        if (roots.count(SymbolicHeapState::rootOfPath(k))) st.heap.writeKinds["__closure_obj" + k] = v;
    for (const auto& [k, f] : std::map<std::string, uint32_t>(st.heap.propFuncRefs))
        if (roots.count(SymbolicHeapState::rootOfPath(k))) {
            const uint32_t env = st.heap.propFuncEnvs.count(k) ? st.heap.propFuncEnvs[k] : 0;
            st.heap.writes["__closure_obj" + k] =
                ctx_.make_const(0x00F0000000000000ULL | (static_cast<uint64_t>(env & 0xFFFFu) << 32) | f, 64);
        }
    // It reads what they hold when it runs: what each variable of the run
    // holds at the end is compared too.
    std::set<uint64_t> vars;
    auto local = [&](uint64_t k) { return static_cast<uint32_t>(k >> 32) >= topEnvFloor_; };
    for (const auto& [k, v] : st.envSlots) if (local(k)) vars.insert(k);
    for (const auto& [k, v] : st.envFuncRefs) if (local(k)) vars.insert(k);
    for (const auto& [k, v] : st.envArrays) if (local(k)) vars.insert(k);
    for (uint64_t k : st.envUndef) if (local(k)) vars.insert(k);
    for (uint64_t k : vars) {
        const std::string path = "__closure_env" + std::to_string(k >> 32) + "." + std::to_string(k & 0xFFFFFFFFu);
        BVNodeId v = zero64_;
        BVNodeId kind = kindConst(kKindNumber);
        if (auto it = st.envFuncRefs.find(k); it != st.envFuncRefs.end()) {
            const uint32_t env = st.envFuncEnvs.count(k) ? st.envFuncEnvs[k] : 0;
            v = ctx_.make_const(0x00F0000000000000ULL | (static_cast<uint64_t>(env & 0xFFFFu) << 32) | it->second, 64);
        } else if (auto it2 = st.envSlots.find(k); it2 != st.envSlots.end()) {
            v = it2->second;
        }
        if (auto it = st.envKinds.find(k); it != st.envKinds.end()) kind = it->second;
        if (st.envUndef.count(k)) kind = kindConst(kKindNullish);
        st.heap.writes[path] = v;
        if (kind != kindConst(kKindNumber)) st.heap.writeKinds[path] = kind;
        if (auto it = st.envArrays.find(k); it != st.envArrays.end()) {
            st.heap.writes[path + "#len"] = ctx_.make_const(it->second.size(), 64);
            for (size_t i = 0; i < it->second.size(); ++i) st.heap.writes[path + "[" + std::to_string(i) + "]"] = it->second[i];
        }
    }
}

bool SymbolicIlBuilder::isCapturedPath(SymState& st, const std::string& path) {
    if (path.empty()) return false;
    return st.heap.resolveObjPath(path).rfind("__cap_", 0) == 0;
}

std::string SymbolicIlBuilder::capturedReadRefusal(SymState& st, il::ValueId recv) {
    if (!isCapturedPath(st, st.heap.lookupObjPath(recv))) return {};
    for (const auto& [k, v] : st.heap.writes) {
        (void)v;
        if (k.rfind("__cap_", 0) == 0) {
            return "a field of an object a variable of the function that made this one holds is read after one is set";
        }
        if (k.rfind("__env", 0) == 0 || k.rfind("__closure", 0) == 0 || !heapTable_.comparedPath(k)) continue;
        return "a field of an object a variable of the function that made this one holds is read after a field of "
               "another object is set (they may be one object)";
    }
    return {};
}

SymbolicHeapState SymbolicIlBuilder::leftHeap(SymState& st) {
    if (!st.throwHeap || st.threwCond == 0 || st.threwCond == zero1_) return std::move(st.heap);
    // The compared fields as the throw left them where it threw; the rest
    // (the function's own objects) are the path's own.
    SymbolicHeapState cur = st.heap;
    for (auto it = cur.writes.begin(); it != cur.writes.end();) {
        it = heapTable_.comparedPath(it->first) ? std::next(it) : cur.writes.erase(it);
    }
    for (auto it = cur.writeKinds.begin(); it != cur.writeKinds.end();) {
        it = heapTable_.comparedPath(it->first) ? std::next(it) : cur.writeKinds.erase(it);
    }
    SymbolicHeapState out = std::move(st.heap);
    if (cur.writes == st.throwHeap->writes && cur.writeKinds == st.throwHeap->writeKinds) {
        return out;
    }
    SymbolicHeapState merged = st.threwCond == one1_
                                   ? *st.throwHeap
                                   : SymbolicHeapState::mergeBranches(heapTable_, st.threwCond, *st.throwHeap, cur);
    for (const auto& [p, v] : cur.writes) {
        if (!merged.writes.count(p)) out.writes.erase(p);
    }
    for (const auto& [p, v] : merged.writes) out.writes[p] = v;
    for (const auto& [p, v] : cur.writeKinds) {
        if (!merged.writeKinds.count(p)) out.writeKinds.erase(p);
    }
    for (const auto& [p, v] : merged.writeKinds) out.writeKinds[p] = v;
    for (const auto& l : merged.escapedLocals) out.escapedLocals.insert(l);
    return out;
}

void SymbolicIlBuilder::dropUnchangedModuleFields(SymbolicHeapState& h) const {
    for (auto it = h.writes.begin(); it != h.writes.end();) {
        const std::string& p = it->first;
        auto iIt = moduleInitFields_.find(p);
        if (iIt == moduleInitFields_.end() || iIt->second != it->second) { ++it; continue; }
        auto kIt = h.writeKinds.find(p);
        auto ikIt = moduleInitFieldKinds_.find(p);
        const bool sameKind = (kIt == h.writeKinds.end()) == (ikIt == moduleInitFieldKinds_.end()) &&
                              (kIt == h.writeKinds.end() || kIt->second == ikIt->second);
        if (!sameKind) { ++it; continue; }
        if (kIt != h.writeKinds.end()) h.writeKinds.erase(kIt);
        it = h.writes.erase(it);
    }
    // What is left of the module's objects: init's value on some paths and a
    // call's on others (a join), never one the function stored.
    for (const auto& [p, v] : h.writes) {
        if (p.rfind("__mod_", 0) != 0) continue;
        const auto iIt = moduleInitFields_.find(p);
        const BVNodeId initV = iIt == moduleInitFields_.end() ? 0 : iIt->second;
        auto found = [&](auto& self, BVNodeId n, int depth) -> bool {
            if (n == 0 || n >= ctx_.nodes().size() || depth > 32) return false;
            if (initV != 0 && n == initV) return true;
            const brass::verify::BVNode nd = ctx_.nodes()[n];
            if (nd.op == BVOp::SExt) return self(self, nd.a, depth + 1);
            if (nd.op == BVOp::Ite) return self(self, nd.b, depth + 1) && self(self, nd.c, depth + 1);
            if (nd.op == BVOp::UF)
                return ctx_.uf_symbol_name(nd.imm) == "field:" + p && ctx_.uf_args(n).size() == 1;
            return false;
        };
        if (!found(found, v, 0)) continue;
        const auto ikIt = moduleInitFieldKinds_.find(p);
        const BVNodeId initK = ikIt == moduleInitFieldKinds_.end() ? kindConst(kKindNumber) : ikIt->second;
        auto kindFound = [&](auto& self, BVNodeId n, int depth) -> bool {
            if (n == initK || n == kindConst(kKindNumber)) return true;
            if (n == 0 || n >= ctx_.nodes().size() || depth > 32) return false;
            const brass::verify::BVNode nd = ctx_.nodes()[n];
            return nd.op == BVOp::Ite && self(self, nd.b, depth + 1) && self(self, nd.c, depth + 1);
        };
        const auto kIt = h.writeKinds.find(p);
        if (kIt != h.writeKinds.end() && !kindFound(kindFound, kIt->second, 0)) continue;
        h.leftAsFound.insert(p);
    }
}

bool SymbolicIlBuilder::dependsOnArgKind(BVNodeId n, int depth) {
    if (argKindNodes_.count(n)) return true;
    if (n == 0 || n >= ctx_.nodes().size() || depth > 64) return false;
    if (auto it = dependsOnArgKind_.find(n); it != dependsOnArgKind_.end()) return it->second;
    const brass::verify::BVNode node = ctx_.nodes()[n];
    bool dep = false;
    // A UF's arguments are not its operands: a call's result kind is its own.
    if (node.op != BVOp::Const && node.op != BVOp::Var) {
        for (BVNodeId c : {node.a, node.b, node.c}) {
            if (c != 0 && c != n && dependsOnArgKind(c, depth + 1)) { dep = true; break; }
        }
    }
    dependsOnArgKind_[n] = dep;
    return dep;
}

void SymbolicIlBuilder::noteUndefUses(const il::Instruction& inst, const SymState& st) {
    if (!trackUndefUse_ || inst.operands.empty()) return;
    using Op = il::Op;
    // A kind known here is checked as it always was; only one that depends
    // on what a parameter is can be undefined unbeknown.
    auto note = [&](il::ValueId v) {
        const BVNodeId k = kindOf(st, v);
        for (uint64_t c = 0; c < 4; ++c) {
            if (k == kindConst(c)) return;
        }
        // Only a parameter's kind: a call outside the module's result has its
        // own rules (what it is used for is refused where its type matters).
        if (!dependsOnArgKind(k)) return;
        // Not on a path that has thrown (a throw is a condition, not a fork).
        BVNodeId pc = st.pathCond;
        if (st.threwCond != 0 && st.threwCond != zero1_) pc = conj(pc, ctx_.make_binary(BVOp::Xor, st.threwCond, one1_, 1));
        const BVNodeId u = conj(pc, ctx_.make_binary(BVOp::Eq, k, kindConst(kKindNullish), 1));
        undefUse_ = undefUse_ == 0 ? u : ctx_.make_binary(BVOp::Or, undefUse_, u, 1);
    };
    // Uses that keep or test what the value is, not its number: equality
    // and kind tests, returning, storing, passing it on (a callee's own
    // uses are checked as it runs; one outside the module sees its kind).
    switch (inst.op) {
        case Op::CmpEq: case Op::StrictEq: case Op::LooseEq: case Op::CmpNe:
        case Op::IsNullish: case Op::TypeOf: case Op::TypeOfIs:
        case Op::Ret: case Op::Jump: case Op::Throw: case Op::Box:
        case Op::ObjectLiteral: case Op::ArrayLiteral:
        case Op::EnvSet:
        case Op::Call: case Op::MethodCall: case Op::DynamicCall: case Op::Construct:
            return;
        case Op::Unbox:         // to a boolean: its kind is consulted
            if (inst.type == il::Type::Bool) return;
            for (il::ValueId v : inst.operands) note(v);
            return;
        case Op::PropSet:       // the receiver is read, the value kept
        case Op::ArrayAppend:
            note(inst.operands[0]);
            return;
        case Op::ElemSet:       // the receiver and the index are read
            for (size_t i = 0; i < 2 && i < inst.operands.size(); ++i) note(inst.operands[i]);
            return;
        default:
            for (il::ValueId v : inst.operands) note(v);
            return;
    }
}

std::string SymbolicIlBuilder::envPath(uint64_t key) const {
    const uint32_t id = static_cast<uint32_t>(key >> 32);
    return std::string(id >= topEnvFloor_ ? "__local_env" : "__env") + std::to_string(id) + "." +
           std::to_string(key & 0xFFFFFFFFu);
}

void SymbolicIlBuilder::initModuleState() {
    // The module's one class, whose instance a function using `this` and
    // owned by no class is taken to be called on: none where the module has
    // more than one (scene.js's SceneNode and SceneGraph).
    std::set<uint32_t> ctorCandidates;
    for (size_t fi = 0; fi < mod_.functions.size(); ++fi) {
        const auto& f = mod_.functions[fi];
        if (f.isExternal || f.isEntryPoint || f.name == "main") continue;
        const std::string& dn = !f.displayName.empty() ? f.displayName : f.name;
        auto dot = dn.find('.');
        if (dot != std::string::npos && dot > 0) {
            std::string clsName = dn.substr(0, dot);
            for (size_t ci = 0; ci < mod_.functions.size(); ++ci) {
                const auto& cf = mod_.functions[ci];
                if (!cf.isExternal && !cf.isEntryPoint &&
                    (cf.name == clsName || cf.displayName == clsName)) {
                    moduleState_.funcOwnerCtor[static_cast<uint32_t>(fi)] = static_cast<uint32_t>(ci);
                    ctorCandidates.insert(static_cast<uint32_t>(ci));
                    if (moduleState_.moduleCtorIdx == UINT32_MAX) {
                        moduleState_.moduleCtorIdx = static_cast<uint32_t>(ci);
                    }
                    break;
                }
            }
        }
        for (const auto& blk : f.blocks) {
            std::unordered_map<il::ValueId, uint32_t> localFnRefs;
            for (const auto& inst : blk.instructions) {
                if (inst.op == il::Op::CreateFunction || inst.op == il::Op::FunctionRef) {
                    localFnRefs[inst.result] = inst.calleeIndex;
                } else if ((inst.op == il::Op::PropGet || inst.op == il::Op::PropSet) &&
                           !inst.operands.empty() && inst.keyIndex < mod_.keyConstants.size() &&
                           mod_.keyConstants[inst.keyIndex] == "prototype" &&
                           localFnRefs.count(inst.operands[0])) {
                    moduleState_.moduleCtorIdx = localFnRefs[inst.operands[0]];
                    ctorCandidates.insert(localFnRefs[inst.operands[0]]);
                } else if (inst.op == il::Op::Construct && !inst.operands.empty() &&
                           localFnRefs.count(inst.operands[0])) {
                    ctorCandidates.insert(localFnRefs[inst.operands[0]]);
                    if (moduleState_.moduleCtorIdx == UINT32_MAX) {
                        moduleState_.moduleCtorIdx = localFnRefs[inst.operands[0]];
                    }
                }
            }
        }
    }
    if (ctorCandidates.size() > 1) moduleState_.moduleCtorIdx = UINT32_MAX;

    const il::Function* entryFn = nullptr;
    for (const auto& f : mod_.functions) {
        if (!f.isExternal && (f.isEntryPoint || f.name == "main")) {
            entryFn = &f;
            break;
        }
    }
    if (!entryFn || entryFn->blocks.empty()) {
        moduleInitPartial_ = true;
        return;
    }
    static std::atomic<uint64_t> initRuns{0};
    initTag_ = "init:" + std::to_string(initRuns.fetch_add(1)) + ":";
    inModuleInit_ = true;
    uint32_t savedVisits = totalVisits_;
    bool savedHit = hitLoopUnrollBound_;
    uint32_t savedLoopBound = maxLoopBoundUsed_;
    const bool savedBoundedArr = heapTable_.usedBoundedArrayLen();
    const bool savedBoundedStr = heapTable_.usedBoundedStringLen();
    SymState initSt = moduleState_;
    initSt.threwCond = zero1_;
    initSt.exceededCond = zero1_;
    uint32_t firstSrc = static_cast<uint32_t>(entryFn->firstSourceParam());
    for (uint32_t i = 0; i < firstSrc; ++i) initSt.values[i] = zero64_;
    initSt.heap.initFunctionHeap(heapTable_, *entryFn, initSt.values, "__module_this", nullptr);
    initSt.heap.madeByModuleInit = true;
    auto out = evalBlockPath(*entryFn, 0, std::move(initSt), 0, 0);
    if (out.supported) {
        moduleState_.heap.writes = std::move(out.finalHeap.writes);
        moduleState_.heap.writeKinds = std::move(out.finalHeap.writeKinds);
        moduleState_.heap.propFuncRefs = std::move(out.finalHeap.propFuncRefs);
        moduleState_.heap.propFuncEnvs = std::move(out.finalHeap.propFuncEnvs);
        moduleState_.heap.propGlobalRefs = std::move(out.finalHeap.propGlobalRefs);
        moduleState_.heap.localObjCounter = out.finalHeap.localObjCounter;
        moduleState_.heap.fixedLength = std::move(out.finalHeap.fixedLength);        // The calls outside it made: a function's first is after them.
        moduleState_.heap.world = out.finalHeap.world;
        // Which variable and field holds each object it made.
        std::vector<std::string> held;
        for (const auto& [slot, path] : out.finalHeap.envObjPaths) {
            if (path.rfind("__mod_", 0) == 0) held.push_back("e" + std::to_string(slot) + "=" + path);
        }
        for (const auto& [from, to] : out.finalHeap.propObjAliases) {
            if (to.rfind("__mod_", 0) == 0) held.push_back("f" + from + "=" + to);
        }
        std::sort(held.begin(), held.end());
        std::string sig;
        for (const auto& h : held) sig += h + ";";
        heapTable_.noteModuleObjects(out.finalHeap.localObjCounter, sig);
    } else {
        // What it made is not known: nothing it made is told apart.
        heapTable_.noteModuleObjects(0, "?");
        moduleInitPartial_ = true;
        initHalted_ = true;
        if (moduleInitStop_.empty()) moduleInitStop_ = out.unsupportedReason;
    }
    if (!out.hasReturn) {
        moduleInitPartial_ = true;
        initHalted_ = true;
    }
    initStoppedShort_ = moduleInitPartial_;   // (it ran: there is an entry)
    if (initStoppedShort_) {
        // What init left, where it stopped or went past what it could not
        // follow, is not known to be what it leaves: each variable and field
        // holds a value of this version's own (no other run's), and what
        // object or function it holds is not known. Not a variable init's
        // function sets once (and no other sets), where init ran to its end:
        // what it set it to is what it holds.
        const std::string& tag = initTag_;
        SymState& ms = moduleState_;
        auto own = [&](const std::string& what, uint64_t k, uint32_t width) {
            return ctx_.make_uf(tag + what, {ctx_.make_const(k, 64)}, width);
        };
        buildScopeTables();
        auto setOnce = [&](uint64_t k) {
            if (initHalted_) return false;
            if (initSetBeforeSkip_ && !initSetBeforeSkip_->count(k)) return false;
            const uint32_t id = static_cast<uint32_t>(k >> 32);
            std::pair<uint32_t, il::ValueId> origin{UINT32_MAX, il::kNoValue};
            if (auto o = ms.envOrigin.find(id); o != ms.envOrigin.end()) origin = o->second;
            if (origin.first == UINT32_MAX) return false;
            return slotsSetOnceByMaker_.count({origin.first, origin.second, static_cast<uint32_t>(k & 0xFFFFFFFFu)}) > 0;
        };
        std::set<uint64_t> vars;
        for (const auto& [k, v] : ms.envSlots) vars.insert(k);
        for (const auto& [k, v] : ms.envFuncRefs) vars.insert(k);
        for (const auto& [k, v] : ms.envArrays) vars.insert(k);
        for (const auto& [k, v] : ms.envGlobalRefs) vars.insert(k);
        for (uint64_t k : ms.envUndef) vars.insert(k);
        for (const auto& [k, p] : ms.heap.envObjPaths) vars.insert(k);
        std::set<std::string> keptEnvPaths;
        for (uint64_t k : vars) {
            if (setOnce(k)) {
                keptEnvPaths.insert(envPath(k));
                ms.envArrays.erase(k);   // (its elements, not the array, may change)
                continue;
            }
            ms.envFuncRefs.erase(k);
            ms.envFuncEnvs.erase(k);
            ms.envArrays.erase(k);
            ms.envGlobalRefs.erase(k);
            ms.envUndef.erase(k);
            ms.heap.envObjPaths.erase(k);
            ms.envSlots[k] = own("env", k, 64);
            ms.envKinds[k] = own("envkind", k, kKindWidth);
        }
        for (auto& [p, v] : ms.heap.writes)
            if (!keptEnvPaths.count(p)) v = own("field", hashStringLiteral(p), 64);
        for (auto& [p, v] : ms.heap.writeKinds)
            if (!keptEnvPaths.count(p)) v = own("fieldkind", hashStringLiteral(p), kKindWidth);
        // What it did outside the module (and what it skipped may have) is
        // this version's own too.
        ms.heap.world = own("world", 0, 64);
        ms.heap.propObjAliases.clear();
        ms.heap.propFuncRefs.clear();
        ms.heap.propFuncEnvs.clear();
        ms.heap.propGlobalRefs.clear();
        ms.heap.stringPaths.clear();
        ms.heap.arrayPaths.clear();
    }
    moduleState_.heap.initWrites = std::make_shared<const std::map<std::string, BVNodeId>>(
        moduleState_.heap.writes.begin(), moduleState_.heap.writes.end());
    // What init left in its objects and the host's (a global, or one a
    // global holds: what init recorded of `Object.setPrototypeOf(host.P, ..)`):
    // a function that leaves it so has not changed it
    // (dropUnchangedModuleFields).
    auto hostOwned = [](const std::string& p) {
        if (isHostGlobalPath(p)) return true;
        static const char* const kOurs[] = {"__local_", "__fn_", "__module_this", "__env", "__ret", "arg_", "this"};
        for (const char* o : kOurs)
            if (p.rfind(o, 0) == 0) return false;
        return true;
    };
    for (const auto& [p, v] : moduleState_.heap.writes) {
        if (p.rfind("__mod_", 0) != 0 && !hostOwned(p)) continue;
        moduleInitFields_[p] = v;
        auto kIt = moduleState_.heap.writeKinds.find(p);
        if (kIt != moduleState_.heap.writeKinds.end()) moduleInitFieldKinds_[p] = kIt->second;
    }
    // Init's own use of the bounded model bounds a function only where the
    // function reads what init built from it (SymbolicHeapTable::noteInitRead).
    const bool initArr = heapTable_.usedBoundedArrayLen() && !savedBoundedArr;
    const bool initStr = heapTable_.usedBoundedStringLen() && !savedBoundedStr;
    if (initArr || initStr) {
        const std::unordered_set<BVNodeId> modelled = heapTable_.boundedModelNodes();
        std::unordered_map<BVNodeId, bool> memo;
        auto reaches = [&](BVNodeId root) {
            std::vector<BVNodeId> work{root};
            std::vector<BVNodeId> visited;
            bool hit = false;
            while (!work.empty() && !hit) {
                const BVNodeId n = work.back();
                work.pop_back();
                if (n == 0 || n >= ctx_.nodes().size()) continue;
                if (auto m = memo.find(n); m != memo.end()) { hit = m->second; continue; }
                memo[n] = false;
                visited.push_back(n);
                if (modelled.count(n)) { hit = true; break; }
                const brass::verify::BVNode nd = ctx_.nodes()[n];
                if (nd.op == BVOp::Const || nd.op == BVOp::Var) continue;
                if (nd.op == BVOp::UF) {
                    for (BVNodeId a : ctx_.uf_args(n)) work.push_back(a);
                    continue;
                }
                work.push_back(nd.a);
                work.push_back(nd.b);
                work.push_back(nd.c);
            }
            // (A hit is the root's; the nodes walked on the way are not
            // known to reach it, so only an unhit walk is remembered.)
            if (hit) for (BVNodeId v : visited) memo.erase(v);
            return hit;
        };
        std::set<std::string> roots;
        const SymState& ms = moduleState_;
        // The path written (an element at a computed index: its array's).
        auto rootOf = [](const std::string& p) {
            const size_t sym = p.find("[@");
            return sym == std::string::npos ? p : p.substr(0, sym);
        };
        for (const auto& [p, v] : ms.heap.writes)
            if (reaches(v)) roots.insert(rootOf(p));
        for (const auto& [p, v] : ms.heap.writeKinds)
            if (reaches(v)) roots.insert(rootOf(p));
        auto envRoot = [&](uint64_t k) { return envPath(k); };
        for (const auto& [k, v] : ms.envSlots)
            if (reaches(v)) roots.insert(envRoot(k));
        for (const auto& [k, v] : ms.envKinds)
            if (reaches(v)) roots.insert(envRoot(k));
        for (const auto& [k, elems] : ms.envArrays)
            for (BVNodeId e : elems)
                if (reaches(e)) { roots.insert(envRoot(k)); break; }
        heapTable_.setInitBounded(initArr, initStr, roots, reaches(ms.heap.world));
        heapTable_.setBoundedUsed(savedBoundedArr, savedBoundedStr);
    }
    // Init stopped on a number only doubles hold (`petMinBoxScore: 0.3`):
    // compared as doubles, it may not (proveIlFunctionPair retries so).
    if (moduleInitPartial_ && !heapTable_.isFloatMode() && moduleInitStop_.find("floating-point") != std::string::npos)
        heapTable_.noteInitNeedsFloat();
    inModuleInit_ = false;
    totalVisits_ = savedVisits;
    hitLoopUnrollBound_ = savedHit;
    maxLoopBoundUsed_ = savedLoopBound;
}

bool SymbolicIlBuilder::mayWriteOuterVariable(uint32_t root) {
    using Op = il::Op;
    if (auto it = mayWriteOuter_.find(root); it != mayWriteOuter_.end()) return it->second;
    std::set<uint32_t> seen;
    std::vector<uint32_t> work{root};
    bool writes = false;
    while (!work.empty() && !writes) {
        const uint32_t f = work.back();
        work.pop_back();
        if (f >= mod_.functions.size() || !seen.insert(f).second) continue;
        const il::Function& fn = mod_.functions[f];
        if (fn.isExternal) continue;
        std::unordered_map<il::ValueId, il::Op> defOp;
        for (const auto& b : fn.blocks)
            for (const auto& i : b.instructions)
                if (i.result != il::kNoValue) defOp[i.result] = i.op;
        for (const auto& b : fn.blocks) {
            for (const auto& i : b.instructions) {
                switch (i.op) {
                    case Op::EnvSet: {
                        // Its own scope's: a slot of an env.create of its own.
                        auto d = i.operands.empty() ? defOp.end() : defOp.find(i.operands[0]);
                        if (i.envDepth != 0 || d == defOp.end() || d->second != Op::EnvCreate) writes = true;
                        break;
                    }
                    case Op::ModuleEnvSet:
                        writes = true;
                        break;
                    case Op::Call: case Op::CreateFunction: case Op::FunctionRef:
                        work.push_back(i.calleeIndex);
                        if (i.directTarget != il::Instruction::kNoDirectTarget) work.push_back(i.directTarget);
                        break;
                    case Op::DynamicCall: case Op::DynamicCallSpread: case Op::Construct:
                        writes = true;   // which function is not known here
                        break;
                    case Op::MethodCall: case Op::MethodCallSpread: {
                        // A builtin's method sets none; one of the module's of
                        // that name may.
                        const std::string key =
                            i.keyIndex < mod_.keyConstants.size() ? mod_.keyConstants[i.keyIndex] : std::string();
                        if (key.empty() || heapTable_.moduleDefines(key)) writes = true;
                        break;
                    }
                    default:
                        break;
                }
                if (writes) break;
            }
            if (writes) break;
        }
    }
    mayWriteOuter_[root] = writes;
    return writes;
}

uint32_t SymbolicIlBuilder::ancestorMadeBy(uint32_t r, uint32_t c) const {
    for (int g = 0; g < 16; ++g) {
        auto it = creatorHops_.find(r);
        if (it == creatorHops_.end() || it->second.second == UINT32_MAX || funcReferenced_.count(r)) {
            return UINT32_MAX;
        }
        if (it->second.first == c) return r;
        r = it->second.first;
    }
    return UINT32_MAX;
}

bool SymbolicIlBuilder::madeAfterSet(uint32_t c, uint32_t a, const SlotFunction& sf) {
    if (!makerCfgs_.count(c)) {
        makerCfgs_[c] = std::make_unique<opt::Cfg>(mod_.functions[c]);
        makerDoms_[c] = std::make_unique<opt::DomTree>(*makerCfgs_[c]);
    }
    const auto& blocks = mod_.functions[c].blocks;
    for (il::BlockId bi = 0; bi < blocks.size(); ++bi) {
        for (size_t pos = 0; pos < blocks[bi].instructions.size(); ++pos) {
            const auto& i = blocks[bi].instructions[pos];
            if (i.op != il::Op::CreateFunction || i.calleeIndex != a) continue;
            if (!makerDoms_[c]->dominates(sf.setBlock, bi) || (bi == sf.setBlock && pos < sf.setPos)) return false;
        }
    }
    return true;
}

uint32_t SymbolicIlBuilder::foreignEnvChain(SymState& st, uint32_t fnIdx, int guard) {
    buildScopeTables();
    auto fresh = [&](uint32_t parent) {
        const uint32_t id = st.nextEnvId++;
        st.envParent[id] = parent;
        foreignEnvs_.insert(id);
        return id;
    };
    auto it = creatorHops_.find(fnIdx);
    if (guard > 8 || it == creatorHops_.end() || it->second.second == UINT32_MAX) {
        // Where its scopes end is not known: every one of them is foreign.
        const uint32_t id = fresh(0);
        st.envParent[id] = id;
        return id;
    }
    const auto [creator, h] = it->second;
    uint32_t outer;
    if (st.funcCapturedEnvs.count(creator)) {
        outer = st.funcCapturedEnvs[creator];
    } else if (creator < mod_.functions.size() && !mod_.functions[creator].isEntryPoint &&
               mod_.functions[creator].needsEnv) {
        outer = foreignEnvChain(st, creator, guard + 1);
    } else {
        outer = fresh(0);   // past the maker's scopes: not known
        st.envParent[outer] = outer;
    }
    const auto& scopes = creatorScopes_[fnIdx];   // innermost first
    for (uint32_t k = 0; k < h; ++k) {
        outer = fresh(outer);
        if (scopes.size() == h) foreignScope_[outer] = {creator, scopes[h - 1 - k]};
    }
    return outer;
}


}  // namespace bronze::check
