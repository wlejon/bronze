#include "check/prove_equiv_sym.h"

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

namespace {
void collectObjectTokens(const BVContext& ctx, BVNodeId n, std::vector<BVNodeId>& out, int depth);
bool isLocalRoot(const std::string& root);
}  // namespace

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

namespace {
const std::string& fnDisplayName(const il::Function& f) {
    return !f.displayName.empty() ? f.displayName : f.name;
}
}  // namespace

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

namespace {

bool isFunctionToken(const BVContext& ctx, BVNodeId n, int depth = 0) {
    if (n >= ctx.nodes().size() || depth > 8) return false;
    const brass::verify::BVNode nd = ctx.nodes()[n];
    if (nd.op == BVOp::Const) return (nd.imm >> 48) == 0x00F0u;
    if (nd.op == BVOp::Ite) return isFunctionToken(ctx, nd.b, depth + 1) || isFunctionToken(ctx, nd.c, depth + 1);
    return false;
}

void collectObjectTokens(const BVContext& ctx, BVNodeId n, std::vector<BVNodeId>& out, int depth = 0) {
    if (n >= ctx.nodes().size() || depth > 8) return;
    const brass::verify::BVNode nd = ctx.nodes()[n];
    if (nd.op == BVOp::Const && (nd.imm >> 48) == 0x00B1u) out.push_back(n);
    if (nd.op == BVOp::Ite) {
        collectObjectTokens(ctx, nd.b, out, depth + 1);
        collectObjectTokens(ctx, nd.c, out, depth + 1);
    }
}

void collectFunctionTokens(const BVContext& ctx, BVNodeId n, std::vector<uint32_t>& out, int depth = 0) {
    if (n >= ctx.nodes().size() || depth > 8) return;
    const brass::verify::BVNode nd = ctx.nodes()[n];
    if (nd.op == BVOp::Const && (nd.imm >> 48) == 0x00F0u) out.push_back(static_cast<uint32_t>(nd.imm & 0xFFFFFFFFu));
    if (nd.op == BVOp::Ite) {
        collectFunctionTokens(ctx, nd.b, out, depth + 1);
        collectFunctionTokens(ctx, nd.c, out, depth + 1);
    }
}

bool isLocalRoot(const std::string& root) { return root.rfind("__local_", 0) == 0; }

// The language's own globals: what they do is the specification's, not the
// host's, so one given a value of no known type is only taken where that is
// modelled (isReadingBuiltin, makesFreshObject).
bool isBuiltinRoot(const std::string& g) {
    static const std::set<std::string> kRoots = {
        "Math", "JSON", "Number", "String", "Object", "Array", "Reflect", "Date", "Promise", "Symbol", "BigInt",
        "Boolean", "Map", "Set", "WeakMap", "WeakSet", "WeakRef", "Proxy", "Atomics", "Intl", "RegExp", "Function",
        "Error", "TypeError", "RangeError", "SyntaxError", "ReferenceError", "EvalError", "URIError",
        "ArrayBuffer", "SharedArrayBuffer", "DataView", "Int8Array", "Uint8Array", "Uint8ClampedArray", "Int16Array",
        "Uint16Array", "Int32Array", "Uint32Array", "Float32Array", "Float64Array", "BigInt64Array",
        "BigUint64Array", "globalThis", "window", "self", "global", "parseInt", "parseFloat", "isNaN", "isFinite",
        "encodeURIComponent", "decodeURIComponent", "encodeURI", "decodeURI", "structuredClone", "eval"};
    return kRoots.count(g) > 0;
}

}  // namespace

bool isBuiltinGlobalName(const std::string& g) { return isBuiltinRoot(g); }

bool SymbolicIlBuilder::setOutside(const il::Instruction& inst, const std::string& gPath, const std::string& key,
                                   const std::vector<il::ValueId>& given, SymState& state) {
    if (gPath.empty()) return false;
    // Where it sets, past `globalThis.` (or such): not a builtin, which the
    // prover takes to be as the language makes it.
    std::string where = gPath + "." + key;
    for (bool again = true; again;) {
        again = false;
        for (const char* g : {"globalThis.", "window.", "self.", "global."}) {
            if (where.rfind(g, 0) == 0) {
                where = where.substr(std::strlen(g));
                again = true;
            }
        }
    }
    const std::string first = where.substr(0, where.find_first_of(".["));
    if (first.empty() || isBuiltinRoot(first) || first == "undefined" || first == "NaN" || first == "Infinity") {
        return false;
    }
    // (Followed or not, what is read of it after is not one fixed value: where
    // not followed, init stops short and the world is its own.)
    heapTable_.noteGlobalSetOutside(first);
    if (!heapTable_.opaqueCalls()) return false;
    il::Instruction set = inst;
    set.result = il::kNoValue;
    SymState probe = state;
    const SymEvalOutcome out =
        evalOpaqueCall(set, "set " + where, key, il::kNoValue, given, probe, "a set outside the module", false, true);
    if (!out.supported) return false;
    state = std::move(probe);
    return true;
}

bool SymbolicIlBuilder::knownString(const SymState& st, il::ValueId v, std::string& out) const {
    if (!st.heap.isStringValue(v)) return false;
    auto isConst = [&](BVNodeId c) { return c < ctx_.nodes().size() && ctx_.nodes()[c].op == BVOp::Const; };
    std::vector<BVNodeId> chars;
    if (auto a = st.arrayValues.find(v); a != st.arrayValues.end()) {
        chars = a->second;
    } else {
        std::string p = st.heap.lookupObjPath(v);
        if (p.empty()) return false;
        p = st.heap.resolveObjPath(p);
        if (p.rfind("__strlit_", 0) == 0) {
            // A long literal: its value is its characters' hash, one of the
            // module's strings.
            auto h = st.values.find(v);
            if (h == st.values.end() || !isConst(h->second)) return false;
            for (const std::string& k : mod_.keyConstants) {
                if (hashStringLiteral(k) == ctx_.nodes()[h->second].imm) {
                    out = k;
                    return true;
                }
            }
            return false;
        }
        auto len = st.heap.writes.find(p + ".length");
        if (len == st.heap.writes.end() || !isConst(len->second) ||
            ctx_.nodes()[len->second].imm > kMaxBoundedSeqLen) {
            return false;
        }
        for (uint64_t i = 0; i < ctx_.nodes()[len->second].imm; ++i) {
            auto c = st.heap.writes.find(p + "." + std::to_string(i));
            if (c == st.heap.writes.end()) return false;
            chars.push_back(c->second);
        }
    }
    std::string s;
    for (BVNodeId c : chars) {
        if (!isConst(c)) return false;
        s.push_back(static_cast<char>(ctx_.nodes()[c].imm));
    }
    out = std::move(s);
    return true;
}

bool SymbolicIlBuilder::touchesInitChanged(const SymState& st, const il::Instruction& inst) const {
    using Op = il::Op;
    // `name` empty: a use of the whole object (any name, its keys).
    auto changed = [&](il::ValueId v, const std::string& name) {
        std::string p = st.heap.lookupObjPath(v);
        if (!p.empty()) p = st.heap.resolveObjPath(p);
        else if (auto g = st.globalRefs.find(v); g != st.globalRefs.end()) p = g->second;
        if (p.empty()) return false;
        for (const auto& [t, names] : initChangedNames_) {
            if (p == t) {
                if (names.count("*") || name.empty()) return true;
                if (names.count(name)) return true;
                continue;
            }
            // A value held under it: under a name changed.
            if (p.size() > t.size() && p.compare(0, t.size(), t) == 0 && (p[t.size()] == '.' || p[t.size()] == '[')) {
                if (names.count("*") || p[t.size()] == '[') return true;
                const std::string first = p.substr(t.size() + 1, p.find_first_of(".[", t.size() + 1) - t.size() - 1);
                if (names.count(first)) return true;
            }
        }
        return false;
    };
    // Frozen (sealed, not extensible): what changes it is not followed.
    auto frozen = [&](il::ValueId v) {
        if (initFrozen_.empty()) return false;
        std::string p = st.heap.lookupObjPath(v);
        if (!p.empty()) p = st.heap.resolveObjPath(p);
        else if (auto g = st.globalRefs.find(v); g != st.globalRefs.end()) p = g->second;
        return !p.empty() && initFrozen_.count(p) > 0;
    };
    const std::string key =
        inst.keyIndex < mod_.keyConstants.size() ? mod_.keyConstants[inst.keyIndex] : std::string();
    switch (inst.op) {
        case Op::PropSet: case Op::PropDelete: case Op::ElemSet: case Op::ElemDelete:
        case Op::ForInKeys: case Op::ObjectRest:   // (its keys hold the record of the freeze)
            if (!inst.operands.empty() && frozen(inst.operands[0])) return true;
            break;
        case Op::MethodCall: case Op::MethodCallSpread: {
            static const std::set<std::string> kMutators = {"push", "pop", "shift", "unshift", "splice", "sort",
                                                            "reverse", "fill", "copyWithin"};
            if (inst.operands.empty()) break;
            if (kMutators.count(key) && frozen(inst.operands[0])) return true;
            auto g = st.globalRefs.find(inst.operands[0]);
            if (g == st.globalRefs.end() || !isBuiltinRoot(g->second)) break;
            if (inModuleInit_ && g->second == "Object" &&
                (key == "freeze" || key == "seal" || key == "preventExtensions")) {
                break;
            }
            for (size_t k = 1; k < inst.operands.size(); ++k)
                if (frozen(inst.operands[k])) return true;
            break;
        }
        default:
            break;
    }
    if (initChangedNames_.empty()) return false;
    switch (inst.op) {
        case Op::In:
            return inst.operands.size() >= 2 && changed(inst.operands[1], "");
        case Op::PropGet: case Op::PropSet: case Op::PropDelete:
            return !inst.operands.empty() && changed(inst.operands[0], key);
        case Op::ElemGet: case Op::ElemSet: case Op::ElemDelete: {
            // A known string index is that name.
            std::string name;
            if (inst.operands.size() >= 2 && knownString(st, inst.operands[1], name) && !name.empty()) {
                return changed(inst.operands[0], name);
            }
            return !inst.operands.empty() && changed(inst.operands[0], "");
        }
        case Op::ForInKeys: case Op::ObjectRest:
            return !inst.operands.empty() && changed(inst.operands[0], "");
        case Op::MethodCall: case Op::MethodCallSpread: {
            if (inst.operands.empty()) return false;
            if (changed(inst.operands[0], key)) return true;
            // A builtin given it reads it (Object.keys); not one that defines
            // more of it (initModuleState follows those).
            auto g = st.globalRefs.find(inst.operands[0]);
            if (g == st.globalRefs.end() || !isBuiltinRoot(g->second)) return false;
            static const std::set<std::string> kDefines = {"defineProperty", "defineProperties", "setPrototypeOf",
                                                           "freeze", "seal", "preventExtensions"};
            if (inModuleInit_ && g->second == "Object" && kDefines.count(key)) return false;
            for (size_t k = 1; k < inst.operands.size(); ++k)
                if (changed(inst.operands[k], "")) return true;
            return false;
        }
        default:
            return false;
    }
}

namespace {

// A builtin that reads its arguments (made numbers or strings, or their
// fields read) and makes a number, a string or a boolean of them, changing
// nothing and making no object: a value of what it is given and when.
bool isReadingBuiltin(const std::string& g, const std::string& method) {
    if (g == "Math") return method != "random";
    static const std::set<std::string> kCalls = {
        "Number", "String", "Boolean", "BigInt", "parseInt", "parseFloat", "isNaN", "isFinite",
        "encodeURIComponent", "decodeURIComponent", "encodeURI", "decodeURI"};
    if (method.empty()) return kCalls.count(g) > 0;
    static const std::set<std::string> kMethods = {
        "JSON.stringify", "Number.isFinite", "Number.isInteger", "Number.isNaN", "Number.isSafeInteger",
        "Number.parseFloat", "Number.parseInt", "String.fromCharCode", "String.fromCodePoint", "Object.is"};
    return kMethods.count(g + "." + method) > 0;
}

// The kind a reading builtin makes where it does not throw, or -1.
int readingBuiltinKind(const std::string& g, const std::string& method) {
    const std::string n = method.empty() ? g : g + "." + method;
    if (g == "Math") return kKindNumber;
    static const std::set<std::string> kNumbers = {"Number", "parseInt", "parseFloat", "Number.parseFloat",
                                                   "Number.parseInt"};
    static const std::set<std::string> kBools = {"Boolean", "isNaN", "isFinite", "Number.isFinite",
                                                 "Number.isInteger", "Number.isNaN", "Number.isSafeInteger",
                                                 "Object.is"};
    if (kNumbers.count(n)) return kKindNumber;
    if (kBools.count(n)) return kKindBool;
    return -1;
}

// A builtin that reads its arguments and makes a new object of them each
// time it is called: a call outside, whose result is its own each call.
bool makesFreshObject(const std::string& g, const std::string& method) {
    static const std::set<std::string> kMethods = {
        "Array.from", "Array.of", "JSON.parse", "Object.keys", "Object.values", "Object.entries",
        "Object.getOwnPropertyNames"};
    return kMethods.count(g + "." + method) > 0;
}

}  // namespace

bool SymbolicIlBuilder::isOpaqueResult(BVNodeId n, int depth) const {
    if (n >= ctx_.nodes().size() || depth > 8) return false;
    const brass::verify::BVNode nd = ctx_.nodes()[n];
    if (nd.op == BVOp::UF) return ctx_.uf_symbol_name(nd.imm).rfind("result:", 0) == 0;
    if (nd.op == BVOp::Ite) return isOpaqueResult(nd.b, depth + 1) || isOpaqueResult(nd.c, depth + 1);
    return false;
}

bool SymbolicIlBuilder::leftByCall(BVNodeId n, int depth) const {
    if (n >= ctx_.nodes().size() || depth > 8) return false;
    const brass::verify::BVNode nd = ctx_.nodes()[n];
    if (nd.op == BVOp::UF) return ctx_.uf_symbol_name(nd.imm).rfind("field:", 0) == 0;
    if (nd.op == BVOp::Ite) return leftByCall(nd.b, depth + 1) || leftByCall(nd.c, depth + 1);
    if (nd.op == BVOp::SExt || nd.op == BVOp::ZExt) return leftByCall(nd.a, depth + 1);
    return false;
}

bool SymbolicIlBuilder::isOnlyOpaqueResult(BVNodeId n, int depth) const {
    if (n >= ctx_.nodes().size() || depth > 8) return false;
    const brass::verify::BVNode nd = ctx_.nodes()[n];
    if (nd.op == BVOp::UF) return ctx_.uf_symbol_name(nd.imm).rfind("result:", 0) == 0;
    if (nd.op == BVOp::Ite) return isOnlyOpaqueResult(nd.b, depth + 1) && isOnlyOpaqueResult(nd.c, depth + 1);
    return false;
}

bool SymbolicIlBuilder::anyOpaqueOperand(const il::Instruction& inst, size_t from, const SymState& state) const {
    if (!heapTable_.opaqueCalls()) return false;
    for (size_t k = from; k < inst.operands.size(); ++k) {
        auto it = state.values.find(inst.operands[k]);
        if (it != state.values.end() && isOpaqueResult(it->second)) return true;
    }
    return false;
}

bool SymbolicIlBuilder::evalOnOpaque(const il::Instruction& inst, SymState& state) {
    using Op = il::Op;
    if (!heapTable_.opaqueCalls() || !anyOpaqueOperand(inst, 0, state)) return false;
    if ((inst.op == Op::PropSet || inst.op == Op::PropDelete) && !inst.operands.empty() &&
        isOnlyOpaqueResult(toBV64(getVal(state, inst.operands[0])))) {
        // A field of an object from outside set or deleted: a change outside,
        // as a call outside makes, which throws where it is undefined or null
        // (or a setter, or a frozen object, throws). What is stored is a
        // number, a string or such a result: not the module's own object or
        // function, which the change would hand outside.
        const std::string key =
            inst.keyIndex < mod_.keyConstants.size() ? mod_.keyConstants[inst.keyIndex] : std::string();
        if (key.empty()) return false;
        const BVNodeId world = state.heap.world != 0 ? state.heap.world : heapTable_.worldStart();
        const il::ValueId recv = inst.operands[0];
        std::vector<BVNodeId> args{world, toBV64(getVal(state, recv)), ctx_.make_const(hashStringLiteral(key), 64)};
        if (inst.op == Op::PropSet) {
            if (inst.operands.size() < 2) return false;
            const il::ValueId val = inst.operands[1];
            const BVNodeId v = toBV64(getVal(state, val));
            if (!isOnlyOpaqueResult(v)) {
                if (state.funcRefs.count(val) || isFunctionToken(ctx_, v) || state.arrayValues.count(val)) return false;
                if (state.heap.isStringValue(val)) {
                    BoundedSeq seq;
                    loadBoundedSeq(state, val, /*asString=*/true, seq);
                    args.push_back(seq.len);
                    for (size_t i = 0; i < kMaxBoundedSeqLen; ++i) args.push_back(seq.elems[i]);
                } else if (!state.heap.lookupObjPath(val).empty()) {
                    return false;
                } else {
                    args.push_back(v);
                    args.push_back(effKind(state, val));
                }
            } else {
                args.push_back(v);
                args.push_back(effKind(state, val));
            }
        }
        const std::string name = inst.op == Op::PropSet ? "set ." + key : "delete ." + key;
        if (!inModuleInit_) heapTable_.noteInitWorldRead();
        const BVNodeId after = ctx_.make_uf("call:" + name, args, 64);
        noteThrow(state,
                  ctx_.make_binary(BVOp::Or, nullishKind(kindOf(state, recv)),
                                   ctx_.make_uf("throws:" + name, {after}, 1), 1),
                  state.heap);
        state.heap.world = after;
        heapTable_.noteOpaqueCall(name);
        if (inst.result != il::kNoValue) {   // delete's: whether it went
            setKind(state, inst.result, kindConst(kKindBool));
            state.values[inst.result] =
                ctx_.make_ite(ctx_.make_uf("bool:" + name, {after}, 1), floatMode_ ? f64One_ : one64_, zero64_);
            state.heap.objPaths.erase(inst.result);
            state.undefValues.erase(inst.result);
        }
        return true;
    }
    if (inst.result == il::kNoValue) return false;
    auto setBool = [&](BVNodeId b1) {
        state.values[inst.result] = ctx_.make_ite(b1, floatMode_ ? f64One_ : one64_, zero64_);
        setKind(state, inst.result, kindConst(kKindBool));
        state.heap.objPaths.erase(inst.result);
        state.undefValues.erase(inst.result);
    };
    auto operandKey = [&](il::ValueId op, std::vector<BVNodeId>& key) {
        key.push_back(toBV64(getVal(state, op)));
        key.push_back(effKind(state, op));
    };
    switch (inst.op) {
        case Op::IsNullish:
            if (inst.operands.size() != 1) return false;
            setBool(nullishKind(kindOf(state, inst.operands[0])));
            return true;
        case Op::TypeOfIs: {
            // Whether its type is the one named: a function of the value
            // (its kind alone does not tell an object from a number).
            if (inst.operands.size() != 1) return false;
            std::vector<BVNodeId> key;
            operandKey(inst.operands[0], key);
            key.push_back(ctx_.make_const(static_cast<uint64_t>(inst.immI32), 64));
            setBool(ctx_.make_uf("typeof", key, 1));
            return true;
        }
        case Op::StrictEq: case Op::LooseEq: case Op::CmpEq: case Op::CmpNe:
        case Op::CmpLt: case Op::CmpGt: case Op::CmpLe: case Op::CmpGe:
        case Op::RelLt: case Op::RelGt: case Op::RelLe: case Op::RelGe: {
            if (inst.operands.size() != 2) return false;
            std::vector<BVNodeId> a, b;
            operandKey(inst.operands[0], a);
            operandKey(inst.operands[1], b);
            // Equality does not care which side is which.
            const bool symmetric =
                inst.op == Op::StrictEq || inst.op == Op::LooseEq || inst.op == Op::CmpEq || inst.op == Op::CmpNe;
            if (symmetric && b < a) std::swap(a, b);
            a.insert(a.end(), b.begin(), b.end());
            const std::string name = std::string("cmp:") + il::opName(inst.op);
            if (inst.op != Op::StrictEq) {
                // `==` and the orderings make an object a primitive first
                // (valueOf may read what the calls before it left), and an
                // ordering throws for a Symbol.
                a.insert(a.begin(), state.heap.world != 0 ? state.heap.world : heapTable_.worldStart());
                noteThrow(state, ctx_.make_uf("throws:" + name, a, 1), state.heap);
            }
            // Each operator its own function: `==` is not `===`.
            setBool(ctx_.make_uf(name, a, 1));
            return true;
        }
        case Op::IsPlainArray: {
            // Whether it is an array is fixed when it is made: Array.isArray's
            // test of the value, the same one tryEvalGlobalCall makes.
            if (inst.operands.size() != 1 || !isOnlyOpaqueResult(toBV64(getVal(state, inst.operands[0])))) return false;
            setBool(ctx_.make_uf("isArray", {toBV64(getVal(state, inst.operands[0]))}, 1));
            return true;
        }
        case Op::ElemGet: {
            // r[i] for a number i: a field read as r.x is.
            if (inst.operands.size() != 2 || !isOnlyOpaqueResult(toBV64(getVal(state, inst.operands[0])))) return false;
            const il::ValueId idx = inst.operands[1];
            const BVNodeId iv = toBV64(getVal(state, idx));
            if (isOpaqueResult(iv) || state.funcRefs.count(idx) || isFunctionToken(ctx_, iv) ||
                state.heap.isStringValue(idx) || !state.heap.lookupObjPath(idx).empty() || state.arrayValues.count(idx)) {
                return false;
            }
            std::vector<BVNodeId> args{state.heap.world != 0 ? state.heap.world : heapTable_.worldStart(),
                                       toBV64(getVal(state, inst.operands[0])), iv, effKind(state, idx)};
            const BVNodeId site = ctx_.make_uf("call:elem", args, 64);
            noteThrow(state,
                      ctx_.make_binary(BVOp::Or, nullishKind(kindOf(state, inst.operands[0])),
                                       ctx_.make_uf("throws:elem", {site}, 1), 1),
                      state.heap);
            state.values[inst.result] = ctx_.make_uf("result:elem", {site}, 64);
            state.valueKind[inst.result] = ctx_.make_uf("kind:elem", {site}, kKindWidth);
            state.heap.objPaths.erase(inst.result);
            state.undefValues.erase(inst.result);
            return true;
        }
        case Op::PropGet: {
            if (inst.operands.empty() || !isOnlyOpaqueResult(toBV64(getVal(state, inst.operands[0])))) return false;
            const std::string key =
                inst.keyIndex < mod_.keyConstants.size() ? mod_.keyConstants[inst.keyIndex] : std::string();
            if (key.empty()) return false;
            // A field of an object from outside: what the calls before it
            // left there (reading it is taken to change nothing).
            std::vector<BVNodeId> args{state.heap.world != 0 ? state.heap.world : heapTable_.worldStart(),
                                       toBV64(getVal(state, inst.operands[0])),
                                       ctx_.make_const(hashStringLiteral(key), 64)};
            const BVNodeId site = ctx_.make_uf("call:get", args, 64);
            // It throws where the value is undefined or null, and may where
            // a getter does.
            noteThrow(state,
                      ctx_.make_binary(BVOp::Or, nullishKind(kindOf(state, inst.operands[0])),
                                       ctx_.make_uf("throws:get", {site}, 1), 1),
                      state.heap);
            state.values[inst.result] = ctx_.make_uf("result:get", {site}, 64);
            state.valueKind[inst.result] = ctx_.make_uf("kind:get", {site}, kKindWidth);
            state.heap.objPaths.erase(inst.result);
            state.undefValues.erase(inst.result);
            return true;
        }
        case Op::ToInt32: {
            // An int32, a function of the value (ToInt32 of what ToNumber
            // makes of it), or a throw (a BigInt, a Symbol): a number from
            // here, so what is done with it is modelled.
            if (inst.operands.size() != 1) return false;
            const il::ValueId op = inst.operands[0];
            const BVNodeId v = toBV64(getVal(state, op));
            if (!isOpaqueResult(v)) return false;
            const BVNodeId world = state.heap.world != 0 ? state.heap.world : heapTable_.worldStart();
            noteThrow(state, ctx_.make_uf("throws:op:to.int32", {world, v, effKind(state, op)}, 1), state.heap);
            // The same 32-bit value the bitwise ops below take of it.
            state.values[inst.result] = ctx_.make_sext(ctx_.make_uf("int:to.int32", {world, v, effKind(state, op)}, 32), 32);
            setKind(state, inst.result, kindConst(kKindNumber));
            state.heap.objPaths.erase(inst.result);
            state.undefValues.erase(inst.result);
            return true;
        }
        case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::BitNot:
        case Op::Shl: case Op::Shr: case Op::UShr: {
            // Each operand is made an int32 (ToInt32 of its ToNumber), a
            // function of its bits, or the op throws (a BigInt mixed with a
            // number, a Symbol): the op's own evaluation, with that throw.
            for (il::ValueId op : inst.operands) {
                const BVNodeId v = toBV64(getVal(state, op));
                if (isOpaqueResult(v)) continue;
                if (state.funcRefs.count(op) || isFunctionToken(ctx_, v) || state.heap.isStringValue(op) ||
                    !state.heap.lookupObjPath(op).empty() || state.arrayValues.count(op)) {
                    return false;
                }
            }
            // The bits are what ToInt32 makes of the value now (an object's
            // valueOf may read what the calls before it left).
            const BVNodeId world = state.heap.world != 0 ? state.heap.world : heapTable_.worldStart();
            std::vector<BVNodeId> i32;
            for (il::ValueId op : inst.operands) {
                const BVNodeId v = toBV64(getVal(state, op));
                if (!isOpaqueResult(v)) {
                    i32.push_back(floatMode_ ? evalFloatToInt32Node(ctx_, v) : ctx_.make_extract(v, 31, 0));
                    continue;
                }
                noteThrow(state, ctx_.make_uf("throws:op:to.int32", {world, v, effKind(state, op)}, 1), state.heap);
                i32.push_back(ctx_.make_uf("int:to.int32", {world, v, effKind(state, op)}, 32));
            }
            BVNodeId r32 = 0;
            bool unsignedResult = false;
            switch (inst.op) {
                case Op::BitNot:
                    if (i32.size() != 1) return false;
                    r32 = ctx_.make_unary(BVOp::Not, i32[0]);
                    break;
                case Op::BitAnd: case Op::BitOr: case Op::BitXor:
                    if (i32.size() != 2) return false;
                    r32 = ctx_.make_binary(inst.op == Op::BitAnd ? BVOp::And : inst.op == Op::BitOr ? BVOp::Or : BVOp::Xor,
                                           i32[0], i32[1]);
                    break;
                default: {
                    if (i32.size() != 2) return false;
                    const BVNodeId sh = ctx_.make_binary(BVOp::And, i32[1], ctx_.make_const(31, 32));
                    r32 = ctx_.make_binary(inst.op == Op::Shl ? BVOp::Shl : inst.op == Op::Shr ? BVOp::AShr : BVOp::LShr,
                                           i32[0], sh);
                    unsignedResult = inst.op == Op::UShr;
                    break;
                }
            }
            const BVNodeId r64 = unsignedResult ? ctx_.make_zext(r32, 32) : ctx_.make_sext(r32, 32);
            state.values[inst.result] = floatMode_ ? ctx_.make_unary(BVOp::SiToFp, r64, 64) : r64;
            setKind(state, inst.result, kindConst(kKindNumber));
            state.heap.objPaths.erase(inst.result);
            state.undefValues.erase(inst.result);
            return true;
        }
        case Op::Unbox:
            if (inst.type == il::Type::Bool) return false;   // its truth: kept as is
            [[fallthrough]];
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: case Op::Pow:
        case Op::Neg:
        case Op::ToNumeric: case Op::NumericStep:
        case Op::ToStr: case Op::ConcatBegin: case Op::ConcatAppend: case Op::ConcatEnd: case Op::ConcatN: {
            // What the value is is outside's, and what it does when made a
            // number or a string (valueOf, toString) is outside's too.
            std::string name = std::string("op:") + il::opName(inst.op) + ":" + std::to_string(inst.immI32) + ":" +
                               std::to_string(static_cast<int>(inst.type));
            // ToNumber (unbox to a double) makes a number or throws (a
            // BigInt, a Symbol); the rest may make a BigInt or a string.
            const bool toNumber = inst.op == Op::Unbox && inst.type == il::Type::F64;
            return evalOpaqueRead(inst, name, inst.operands, state, toNumber ? kKindNumber : -1);
        }
        default:
            return false;
    }
}

bool SymbolicIlBuilder::evalOpaqueRead(const il::Instruction& inst, const std::string& name,
                                       const std::vector<il::ValueId>& operands, SymState& state, int resultKind) {
    std::vector<BVNodeId> key{state.heap.world != 0 ? state.heap.world : heapTable_.worldStart()};
    for (il::ValueId op : operands) {
        const BVNodeId v = toBV64(getVal(state, op));
        if (isOpaqueResult(v)) {
            key.push_back(v);
            key.push_back(effKind(state, op));
            continue;
        }
        if (state.funcRefs.count(op) || isFunctionToken(ctx_, v)) return false;
        if (state.heap.isStringValue(op)) {
            const std::string path = state.heap.lookupObjPath(op);
            if (state.heap.resolveObjPath(path).rfind("__strlit_", 0) == 0) {
                key.push_back(v);
            } else {
                BoundedSeq seq;
                loadBoundedSeq(state, op, /*asString=*/true, seq);
                key.push_back(seq.len);
                for (size_t i = 0; i < kMaxBoundedSeqLen; ++i) key.push_back(seq.elems[i]);
            }
            continue;
        }
        if (!state.heap.lookupObjPath(op).empty() || state.arrayValues.count(op)) return false;
        key.push_back(v);
        key.push_back(effKind(state, op));
    }
    const BVNodeId site = ctx_.make_uf("call:" + name, key, 64);
    noteThrow(state, ctx_.make_uf("throws:" + name, {site}, 1), state.heap);
    if (inst.result != il::kNoValue) {
        if (resultKind == kKindBool) {
            state.values[inst.result] =
                ctx_.make_ite(ctx_.make_uf("bool:" + name, {site}, 1), floatMode_ ? f64One_ : one64_, zero64_);
            setKind(state, inst.result, kindConst(kKindBool));
        } else if (resultKind == kKindNumber && floatMode_) {
            // Any double (NaN, -0 and the infinities too): what float mode
            // models a number as.
            state.values[inst.result] = ctx_.make_uf("num:" + name, {site}, 64);
            setKind(state, inst.result, kindConst(kKindNumber));
        } else {
            state.values[inst.result] = ctx_.make_uf("result:" + name, {site}, 64);
            state.valueKind[inst.result] = ctx_.make_uf("kind:" + name, {site}, kKindWidth);
        }
        state.heap.objPaths.erase(inst.result);
        state.undefValues.erase(inst.result);
        state.funcRefs.erase(inst.result);
        state.ctorOf.erase(inst.result);
        state.globalRefs.erase(inst.result);
        state.hashedStrings.erase(inst.result);
    }
    return true;
}

void SymbolicIlBuilder::evalInstanceOfUnknown(const il::Instruction& inst, SymState& state) {
    std::vector<BVNodeId> key{state.heap.world != 0 ? state.heap.world : heapTable_.worldStart(),
                              toBV64(getVal(state, inst.operands[0])),
                              effKind(state, inst.operands[0])};
    // The class by name: a global's, or the module function's (its index is
    // not the same in two versions).
    const il::ValueId rhs = inst.operands[1];
    std::string rhsName;
    if (state.globalRefs.count(rhs)) {
        rhsName = state.globalRefs[rhs];
    } else if (state.funcRefs.count(rhs) && state.funcRefs[rhs] < mod_.functions.size()) {
        const il::Function& f = mod_.functions[state.funcRefs[rhs]];
        rhsName = "module:" + (f.displayName.empty() ? f.name : f.displayName);
    }
    key.push_back(rhsName.empty() ? toBV64(getVal(state, rhs)) : ctx_.make_const(hashStringLiteral(rhsName), 64));
    state.values[inst.result] =
        ctx_.make_ite(ctx_.make_uf("instanceof", key, 1), floatMode_ ? f64One_ : one64_, zero64_);
    setKind(state, inst.result, kindConst(kKindBool));
}

std::string SymbolicIlBuilder::opaqueUseRefusal(const il::Instruction& inst, const SymState& state) const {
    using Op = il::Op;
    if (!heapTable_.opaqueCalls()) return {};
    for (size_t k = 0; k < inst.operands.size(); ++k) {
        auto it = state.values.find(inst.operands[k]);
        if (it == state.values.end() || !isOpaqueResult(it->second)) continue;
        // Passed on, stored, returned or tested for truth: the same in both
        // versions whatever its type. Anything else depends on the type.
        switch (inst.op) {
            case Op::Ret: case Op::Box: case Op::KeepAlive: case Op::Call:
            case Op::ArrayLiteral: case Op::ObjectLiteral:
            case Op::Throw:  // what is thrown is not compared, only that it is
                continue;
            case Op::Branch: case Op::NumTruthy:
                if (k == 0) continue;
                break;
            case Op::Unbox:  // to a boolean: its truth
                if (inst.type == il::Type::Bool) continue;
                break;
            case Op::PropSet: case Op::DefineOwnAttr: case Op::ArrayAppend: case Op::EnvSet:
                if (k == 1) continue;
                break;
            case Op::ElemSet:
                if (k == 2) continue;
                break;
            case Op::MethodCall: case Op::Construct:
                if (k >= 1) continue;
                // A method of an object from outside: a call outside.
                if (inst.op == Op::MethodCall && isOnlyOpaqueResult(it->second)) continue;
                break;
            case Op::DynamicCall:
                if (k >= 2) continue;
                break;
            default:
                break;
        }
        return std::string("the result of a call outside the module (of no known type) is used as an operand (") +
               il::opName(inst.op) + ")";
    }
    return {};
}

SymEvalOutcome SymbolicIlBuilder::evalOpaqueCall(const il::Instruction& inst,
                                                 const std::string& name,
                                                 const std::string& method,
                                                 il::ValueId callee,
                                                 const std::vector<il::ValueId>& operands,
                                                 SymState& state,
                                                 const std::string& refusal,
                                                 bool pure,
                                                 bool hostMethod) {
    auto refuse = [&](std::string why) {
        return SymEvalOutcome{false, std::move(why), false, zero64_, {}, {}, zero1_};
    };
    if (!heapTable_.opaqueCalls() || (!hostMethod && heapTable_.moduleDefines(method)) ||
        heapTable_.anySymbolicArrays() || !state.heap.symArrays.empty()) {
        return refuse(refusal);
    }
    SymbolicHeapState& heap = state.heap;
    std::vector<BVNodeId> key;
    if (!pure) key.push_back(heap.world != 0 ? heap.world : heapTable_.worldStart());
    if (callee != il::kNoValue) key.push_back(toBV64(getVal(state, callee)));
    std::set<std::string> passed;  // the objects it is given
    bool runsOurs = false;         // it is given a function that may set a variable
    bool givenFunction = false;    // it is given a function of the module (or the caller's)
    for (il::ValueId op : operands) {
        const BVNodeId v = toBV64(getVal(state, op));
        const std::string path = heap.lookupObjPath(op);
        if (state.funcRefs.count(op) || isFunctionToken(ctx_, v) || heapTable_.isCallbackRoot(path)) {
            // A function it may call: in the key as its token, which
            // collectFunctionValues finds (the pair is proven only where the
            // function is the same in both versions or proven too). What it
            // can set is unknown after (below).
            if (pure || callee == op) return refuse("a function passed to " + name + " (outside the module) is not modelled");
            uint32_t f = UINT32_MAX;
            if (state.funcRefs.count(op)) f = state.funcRefs[op];
            else if (isFunctionToken(ctx_, v)) f = static_cast<uint32_t>(ctx_.nodes()[v].imm & 0xFFFFFFFFu);
            if (f == UINT32_MAX || mayWriteOuterVariable(f)) runsOurs = true;
            if (state.funcRefs.count(op)) {
                const uint32_t env = state.funcEnvs.count(op) ? state.funcEnvs[op] : 0;
                key.push_back(ctx_.make_const(0x00F0000000000000ULL | (static_cast<uint64_t>(env & 0xFFFFu) << 32) | f, 64));
            } else {
                key.push_back(v);
            }
            givenFunction = true;
            continue;
        }
        if (heap.isStringValue(op)) {
            // A string is its characters (a string is not changed).
            if (heap.resolveObjPath(path).rfind("__strlit_", 0) == 0) {
                key.push_back(v);
            } else {
                BoundedSeq seq;
                loadBoundedSeq(state, op, /*asString=*/true, seq);
                key.push_back(seq.len);
                for (size_t i = 0; i < kMaxBoundedSeqLen; ++i) key.push_back(seq.elems[i]);
            }
            continue;
        }
        key.push_back(v);
        key.push_back(effKind(state, op));
        if (!path.empty()) passed.insert(heap.resolveObjPath(path));
        // An object in the value (`c ? s : o`, which has no one path) is
        // given too.
        std::vector<BVNodeId> toks;
        collectObjectTokens(ctx_, v, toks);
        for (BVNodeId t : toks) {
            const std::string p = heapTable_.pathOfToken(t);
            if (!p.empty()) passed.insert(heap.resolveObjPath(p));
        }
    }
    if (pure) {
        // A value of its arguments alone: it reads and changes nothing else
        // (an object given to it would be read, and is not in the key).
        if (!passed.empty()) return refuse(refusal);
        if (inst.result != il::kNoValue) {
            const BVNodeId site = ctx_.make_uf("call:" + name, key, 64);
            state.values[inst.result] = ctx_.make_uf("result:" + name, {site}, 64);
            state.valueKind[inst.result] = ctx_.make_uf("kind:" + name, {site}, kKindWidth);
            heap.objPaths.erase(inst.result);
            state.undefValues.erase(inst.result);
            state.funcRefs.erase(inst.result);
            state.ctorOf.erase(inst.result);
            state.globalRefs.erase(inst.result);
        }
        return {true, {}, false, zero64_, {}, {}, zero1_};
    }

    // What it can reach: every object not the function's own, the function's
    // own objects it is given, and those reachable from them. In module init,
    // what init made is its own the same way: an object it keeps to itself
    // (`const names = [...]`) is no call's to change until it escapes.
    // (After init, any of the module's objects may have been handed out.)
    auto ownRoot = [&](const std::string& root) {
        return isLocalRoot(root) || (heap.madeByModuleInit && root.rfind("__mod_", 0) == 0);
    };
    std::set<std::string> escaped = heap.escapedLocals;
    for (const std::string& p : passed) {
        const std::string root = SymbolicHeapState::rootOfPath(p);
        if (ownRoot(root)) escaped.insert(root);
    }
    auto reachable = [&](const std::string& path) {
        const std::string root = SymbolicHeapState::rootOfPath(path);
        return !ownRoot(root) || escaped.count(root) > 0;
    };
    auto closeOver = [&]() {
        for (bool grew = true; grew;) {
            grew = false;
            auto reach = [&](const std::string& objPath) {
                const std::string root = SymbolicHeapState::rootOfPath(objPath);
                if (ownRoot(root) && escaped.insert(root).second) grew = true;
            };
            for (const auto& [k, v] : heap.propObjAliases) {
                if (reachable(k)) reach(v);
            }
            for (const auto& [k, v] : heap.writes) {
                if (!reachable(k)) continue;
                std::vector<BVNodeId> toks;
                collectObjectTokens(ctx_, v, toks);
                for (BVNodeId t : toks) reach(heapTable_.pathOfToken(t));
            }
        }
    };
    closeOver();
    // A function of the module left in an object it is given, or in one of
    // this run's that it reaches (`host.each(x, {f: (v) => ...})`), is given
    // it too. (One in the module's own objects is taken not to be called.)
    auto underPassed = [&](const std::string& k) {
        for (const std::string& p : passed)
            if (k.size() > p.size() && k.compare(0, p.size(), p) == 0 && (k[p.size()] == '.' || k[p.size()] == '['))
                return true;
        return false;
    };
    for (const auto& [k, v] : heap.writes) {
        const std::string root = SymbolicHeapState::rootOfPath(k);
        if (!(ownRoot(root) && escaped.count(root)) && !underPassed(k)) continue;
        std::vector<uint32_t> fns;
        collectFunctionTokens(ctx_, v, fns);
        for (uint32_t f : fns) {
            givenFunction = true;
            if (mayWriteOuterVariable(f)) runsOurs = true;
        }
    }
    if (givenFunction) {
        // A function given to it reaches what its scopes hold: every object a
        // variable of this run holds is reachable, and what each variable
        // holds is in the key (a closure reads it).
        std::set<uint64_t> vars;   // in order, so both versions' keys line up
        for (const auto& [k, v] : state.envSlots) vars.insert(k);
        for (const auto& [k, v] : state.envFuncRefs) vars.insert(k);
        for (const auto& [k, v] : state.envArrays) vars.insert(k);
        for (const auto& [k, v] : state.envGlobalRefs) vars.insert(k);
        for (uint64_t k : state.envUndef) vars.insert(k);
        for (uint64_t k : vars) {
            key.push_back(ctx_.make_const(k, 64));
            if (auto it = state.envSlots.find(k); it != state.envSlots.end()) {
                std::vector<BVNodeId> toks;
                collectObjectTokens(ctx_, it->second, toks);
                for (BVNodeId t : toks) {
                    const std::string root = SymbolicHeapState::rootOfPath(heapTable_.pathOfToken(t));
                    if (ownRoot(root)) escaped.insert(root);
                }
                key.push_back(it->second);
            }
            if (auto it = state.envKinds.find(k); it != state.envKinds.end()) key.push_back(it->second);
            if (auto it = state.envFuncRefs.find(k); it != state.envFuncRefs.end()) {
                const uint32_t env = state.envFuncEnvs.count(k) ? state.envFuncEnvs[k] : 0;
                key.push_back(ctx_.make_const(
                    0x00F0000000000000ULL | (static_cast<uint64_t>(env & 0xFFFFu) << 32) | it->second, 64));
            }
            if (auto it = state.envArrays.find(k); it != state.envArrays.end()) {
                key.push_back(ctx_.make_const(it->second.size(), 64));
                for (BVNodeId e : it->second) key.push_back(e);
            }
            if (auto it = state.envGlobalRefs.find(k); it != state.envGlobalRefs.end())
                key.push_back(ctx_.make_const(hashStringLiteral(it->second), 64));
            if (state.envUndef.count(k)) key.push_back(ctx_.make_const(0x00DEu, 64));
        }
        for (const auto& [k, p] : heap.envObjPaths) {
            const std::string root = SymbolicHeapState::rootOfPath(heap.resolveObjPath(p));
            if (ownRoot(root)) escaped.insert(root);
        }
        closeOver();
    }
    for (const auto& [k, v] : heap.writes) {
        if (!reachable(k)) continue;
        // A function stored there is in the key as its token, which
        // collectFunctionValues finds: the pair is then proven only where that
        // function is the same in both versions or proven too.
        key.push_back(ctx_.make_const(hashStringLiteral(k), 64));
        key.push_back(v);
        if (!inModuleInit_) heapTable_.noteInitKey(k);
    }
    // (A call is made over the world init left.)
    if (!inModuleInit_) heapTable_.noteInitWorldRead();

    const BVNodeId after = ctx_.make_uf("call:" + name, key, 64);
    const BVNodeId result = ctx_.make_uf("result:" + name, {after}, 64);
    const BVNodeId kind = ctx_.make_uf("kind:" + name, {after}, kKindWidth);
    const BVNodeId threw = ctx_.make_uf("throws:" + name, {after}, 1);

    // After it, what it could reach is unknown (SymbolicHeapState::world),
    // but for a typed array's fixed length.
    auto fixedLen = [&](const std::string& p) {
        static const std::string kLen = ".length";
        return p.size() > kLen.size() && p.compare(p.size() - kLen.size(), kLen.size(), kLen) == 0 &&
               heap.fixedLength.count(p.substr(0, p.size() - kLen.size())) > 0;
    };
    for (auto it = heap.writes.begin(); it != heap.writes.end();) {
        it = reachable(it->first) && !fixedLen(it->first) ? heap.writes.erase(it) : std::next(it);
    }
    for (auto it = heap.writeKinds.begin(); it != heap.writeKinds.end();) {
        it = reachable(it->first) && !fixedLen(it->first) ? heap.writeKinds.erase(it) : std::next(it);
    }
    for (auto it = heap.propObjAliases.begin(); it != heap.propObjAliases.end();) {
        it = reachable(it->first) ? heap.propObjAliases.erase(it) : std::next(it);
    }
    // The elements of its arrays known by value (a string's are its own).
    for (auto it = state.arrayValues.begin(); it != state.arrayValues.end();) {
        const std::string p = heap.lookupObjPath(it->first);
        const bool drop = !heap.isStringValue(it->first) && (p.empty() || reachable(heap.resolveObjPath(p)));
        it = drop ? state.arrayValues.erase(it) : std::next(it);
    }
    for (auto it = state.envArrays.begin(); it != state.envArrays.end();) {
        auto pIt = heap.envObjPaths.find(it->first);
        const bool drop = pIt == heap.envObjPaths.end() ||
                          (!heap.isStringPath(pIt->second) && reachable(heap.resolveObjPath(pIt->second)));
        it = drop ? state.envArrays.erase(it) : std::next(it);
    }
    if (runsOurs) {
        // A function it may run may set any variable: each is unknown after,
        // what it held before a function of the call.
        std::vector<uint64_t> keys;
        for (const auto& [k, v] : state.envSlots) keys.push_back(k);
        for (const auto& [k, v] : state.envFuncRefs) keys.push_back(k);
        for (const auto& [k, v] : state.envArrays) keys.push_back(k);
        for (const auto& [k, v] : state.envGlobalRefs) keys.push_back(k);
        for (uint64_t k : state.envUndef) keys.push_back(k);
        // (Not one set once, by the function whose scope it is: no other
        // function sets it, so it holds what it did.)
        buildScopeTables();
        auto fixedSlot = [&](uint64_t k) {
            const uint32_t id = static_cast<uint32_t>(k >> 32);
            std::pair<uint32_t, il::ValueId> origin{UINT32_MAX, il::kNoValue};
            if (auto o = state.envOrigin.find(id); o != state.envOrigin.end()) origin = o->second;
            else if (auto f = foreignScope_.find(id); f != foreignScope_.end()) origin = f->second;
            if (origin.first == UINT32_MAX) return false;
            return slotsSetOnceByMaker_.count({origin.first, origin.second, static_cast<uint32_t>(k & 0xFFFFFFFFu)}) > 0;
        };
        keys.erase(std::remove_if(keys.begin(), keys.end(), fixedSlot), keys.end());
        for (uint64_t k : keys) {
            const BVNodeId slot = ctx_.make_const(k, 64);
            state.envSlots[k] = ctx_.make_uf("env:after", {after, slot}, 64);
            state.envKinds[k] = ctx_.make_uf("envkind:after", {after, slot}, kKindWidth);
            state.envFuncRefs.erase(k);
            state.envFuncEnvs.erase(k);
            state.envArrays.erase(k);
            state.envGlobalRefs.erase(k);
            state.envUndef.erase(k);
            heap.envObjPaths.erase(k);
            const std::string p = envPath(k);
            heap.writes.erase(p);
            heap.writeKinds.erase(p);
        }
        for (auto it = heap.writes.begin(); it != heap.writes.end();) {
            const std::string& p = it->first;
            const size_t pre = p.rfind("__env", 0) == 0 ? 5 : p.rfind("__local_env", 0) == 0 ? 11 : 0;
            bool env = pre != 0;
            if (env) {
                // "__env<id>.<slot>": one no other function sets is kept.
                const size_t dot = p.find('.', pre);
                if (dot != std::string::npos && dot + 1 < p.size() && dot - pre < 10 && p.size() - dot < 11 &&
                    p.find_first_not_of("0123456789", dot + 1) == std::string::npos &&
                    dot > pre && p.find_first_not_of("0123456789", pre) == dot) {
                    const uint64_t id = std::stoull(p.substr(pre, dot - pre));
                    const uint64_t slot = std::stoull(p.substr(dot + 1));
                    if (fixedSlot((id << 32) | slot)) env = false;
                }
            }
            if (env) heap.writeKinds.erase(p);
            it = env ? heap.writes.erase(it) : std::next(it);
        }
        capturedEpoch_ = after;
    }
    heap.escapedLocals = std::move(escaped);
    heap.world = after;
    heapTable_.noteOpaqueCall(name);
    noteThrow(state, threw, heap);   // what it did before it threw is in the world
    if (inst.result != il::kNoValue) {
        state.values[inst.result] = result;
        state.valueKind[inst.result] = kind;
        heap.objPaths.erase(inst.result);
        state.undefValues.erase(inst.result);
        state.funcRefs.erase(inst.result);
        state.ctorOf.erase(inst.result);
        state.globalRefs.erase(inst.result);
    }
    return {true, {}, false, zero64_, {}, {}, zero1_};
}

SymEvalOutcome SymbolicIlBuilder::evalMethodCallOp(const il::Instruction& inst,
                                                   uint32_t inlineDepth,
                                                   SymState& state) {
    if (inst.operands.empty() || inst.keyIndex >= mod_.keyConstants.size()) {
        return {false, "unsupported dynamic method call", false, zero64_, {}, {}, zero1_};
    }
    const std::string& method = mod_.keyConstants[inst.keyIndex];
    // An instance of a class of this module calls its class's method, before
    // any builtin of the same name (`set` is TypedArray's too).
    if (auto cIt = state.ctorOf.find(inst.operands[0]); cIt != state.ctorOf.end()) {
        if (const il::Function* m = classMethodOf(mod_, cIt->second, method)) {
            return invokeCallee(*m, inst, 1, state.heap.lookupObjPath(inst.operands[0]), 0, inlineDepth, state);
        }
    }
    // `forEach` of an array whose elements are known, given a function of the
    // module: that function called on each element in turn (element, index,
    // array), as the specification's loop does.
    // The elements: kept by value, or written where it is (its length a
    // number known here).
    auto knownElems = [&](il::ValueId v, std::vector<BVNodeId>& out) {
        if (state.heap.isStringValue(v)) return false;
        if (auto a = state.arrayValues.find(v); a != state.arrayValues.end()) {
            out = a->second;
            return out.size() <= 64;
        }
        const std::string p = state.heap.lookupObjPath(v);
        if (p.empty()) return false;
        const std::string rp = state.heap.resolveObjPath(p);
        if (state.heap.isStringPath(rp)) return false;
        auto len = state.heap.writes.find(rp + ".length");
        if (len == state.heap.writes.end() || len->second >= ctx_.nodes().size() ||
            ctx_.nodes()[len->second].op != BVOp::Const || ctx_.nodes()[len->second].imm > 64) {
            return false;
        }
        out.clear();
        for (uint64_t i = 0; i < ctx_.nodes()[len->second].imm; ++i) {
            auto e = state.heap.writes.find(rp + "." + std::to_string(i));
            if (e == state.heap.writes.end()) return false;
            out.push_back(e->second);
        }
        return true;
    };
    std::vector<BVNodeId> eachElems;
    if (method == "forEach" && inst.operands.size() == 2 && state.funcRefs.count(inst.operands[1]) &&
        state.funcRefs[inst.operands[1]] < mod_.functions.size() && knownElems(inst.operands[0], eachElems)) {
        const il::ValueId recv = inst.operands[0];
        const il::ValueId cb = inst.operands[1];
        const std::vector<BVNodeId> elems = eachElems;
        const il::Function& callee = mod_.functions[state.funcRefs[cb]];
        const uint32_t cbEnv = state.funcEnvs.count(cb) ? state.funcEnvs[cb] : 0;
        const il::ValueId elemId = 0xFFFFFF00u, idxId = 0xFFFFFF01u;
        auto clear = [&]() {
            for (il::ValueId v : {elemId, idxId}) {
                state.values.erase(v);
                state.valueKind.erase(v);
                state.heap.objPaths.erase(v);
                state.undefValues.erase(v);
                state.arrayValues.erase(v);
            }
        };
        for (size_t i = 0; i < elems.size(); ++i) {
            state.values[elemId] = elems[i];
            state.values[idxId] = ctx_.make_const(i, 64);
            const std::string rp = state.heap.lookupObjPath(recv);
            if (!rp.empty()) {
                if (auto a = state.heap.propObjAliases.find(state.heap.resolveObjPath(rp) + "." + std::to_string(i));
                    a != state.heap.propObjAliases.end()) {
                    state.heap.objPaths[elemId] = a->second;
                }
            }
            il::Instruction call = inst;
            call.result = il::kNoValue;
            call.operands = {cb, elemId, idxId, recv};
            SymEvalOutcome out = invokeCallee(callee, call, 1, "", cbEnv, inlineDepth, state, false, false);
            clear();
            if (!out.supported) return out;
            if (out.hasReturn) return out;   // it threw
            // (Each element is read when reached: one it changed is not the
            // one taken above.)
            std::vector<BVNodeId> nowElems;
            if (!knownElems(recv, nowElems) || nowElems != elems) {
                return {false, "a function given to forEach changes the array it runs over", false, zero64_, {}, {},
                        zero1_};
            }
        }
        if (inst.result != il::kNoValue) {
            state.values[inst.result] = zero64_;
            setKind(state, inst.result, kindConst(kKindNullish));
            state.undefValues.insert(inst.result);
        }
        return {true, {}, false, zero64_, {}, {}, zero1_};
    }
    // A builtin given the result of a call outside the module would take
    // it for a number (or a string): its type is not known.
    const bool opaqueArg = anyOpaqueOperand(inst, 1, state);
    const char* opaqueArgReason = "the result of a call outside the module (of no known type) is passed to a builtin";
    if (state.globalRefs.count(inst.operands[0])) {
        const std::string gName = state.globalRefs[inst.operands[0]];
        if (opaqueArg) {
            if (gName == "Array" && method == "isArray" && inst.operands.size() == 2 &&
                isOnlyOpaqueResult(toBV64(getVal(state, inst.operands[1])))) {
                // Fixed when the value was made: the test is.plain_array makes.
                state.values[inst.result] = ctx_.make_ite(
                    ctx_.make_uf("isArray", {toBV64(getVal(state, inst.operands[1]))}, 1),
                    floatMode_ ? f64One_ : one64_, zero64_);
                setKind(state, inst.result, kindConst(kKindBool));
                state.heap.objPaths.erase(inst.result);
                state.undefValues.erase(inst.result);
                return {true, {}, false, zero64_, {}, {}, zero1_};
            }
            if (isReadingBuiltin(gName, method)) {
                std::vector<il::ValueId> ops(inst.operands.begin() + 1, inst.operands.end());
                if (evalOpaqueRead(inst, "builtin:" + gName + "." + method, ops, state,
                                   readingBuiltinKind(gName, method))) {
                    return {true, {}, false, zero64_, {}, {}, zero1_};
                }
                return {false, std::string(opaqueArgReason) + ": " + gName + "." + method, false, zero64_, {}, {},
                        zero1_};
            }
            if (makesFreshObject(gName, method)) {
                std::vector<il::ValueId> ops(inst.operands.begin() + 1, inst.operands.end());
                return evalOpaqueCall(inst, gName + "." + method, method, il::kNoValue, ops, state,
                                      std::string(opaqueArgReason) + ": " + gName + "." + method, false, true);
            }
            if (isBuiltinRoot(gName)) {
                return {false, std::string(opaqueArgReason) + ": " + gName + "." + method, false, zero64_, {}, {},
                        zero1_};
            }
            // A global from outside (the host's): resolved below as with any
            // other arguments (a function the module put there is its own).
        } else {
            std::string gErr;
            if (tryEvalGlobalCall(gName, method, inst, state, gErr)) {
                if (!gErr.empty()) return {false, gErr, false, zero64_, {}, {}, zero1_};
                return {true, {}, false, zero64_, {}, {}, zero1_};
            }
        }
    }
    // A method of an object from outside is the object's, whatever its name
    // (`r.slice()` is not a string's or an array's of the module).
    if (heapTable_.opaqueCalls() && isOnlyOpaqueResult(toBV64(getVal(state, inst.operands[0])))) {
        return evalOpaqueCall(inst, "." + method, method, il::kNoValue, inst.operands, state,
                              "unsupported method call: " + method, false, true);
    }
    SymEvalOutcome seqOut;
    if (!(opaqueArg && state.globalRefs.count(inst.operands[0]))) {
        SymState probe = opaqueArg ? state : SymState{};
        if (tryEvalSeqMethodCallOp(method, inst, opaqueArg ? probe : state, seqOut)) {
            if (opaqueArg && method != "push") return {false, opaqueArgReason, false, zero64_, {}, {}, zero1_};
            if (opaqueArg) state = std::move(probe);
            return seqOut;
        }
    }
    std::string recvPath = state.heap.lookupObjPath(inst.operands[0]);
    const il::Function* callee = nullptr;
    if (inst.directTarget != il::Instruction::kNoDirectTarget && inst.directTarget < mod_.functions.size()) {
        callee = &mod_.functions[inst.directTarget];
    } else if (state.globalRefs.count(inst.operands[0])) {
        // A host object's method is the module's only where the module put
        // it there: `__bro_native.window.f()` is not the module's `f`.
        for (const std::string& base : {recvPath, state.globalRefs[inst.operands[0]]}) {
            if (base.empty()) continue;
            auto pIt = state.heap.propFuncRefs.find(base + "." + method);
            if (pIt != state.heap.propFuncRefs.end() && pIt->second < mod_.functions.size()) {
                callee = &mod_.functions[pIt->second];
                break;
            }
        }
    } else {
        callee = findMethodCalleeInModule(mod_, state.heap, recvPath, method);
    }
    if (callee && !callee->isExternal) {
        if (recvPath.empty() && callee->needsThis && !inModuleInit_ && !state.globalRefs.count(inst.operands[0])) {
            // Its `this` would be the caller's: the receiver is not one the
            // heap knows (an object read from a field after a call).
            return {false, "method call on an object not known: " + method, false, zero64_, {}, {}, zero1_};
        }
        return invokeCallee(*callee, inst, 1, recvPath, 0, inlineDepth, state);
    }
    if (inModuleInit_) {
        // A property of one object defined (or its prototype set, or it
        // frozen): what that object holds is not known after (see
        // initChangedNames_), and nothing else changes.
        static const std::set<std::string> kOneObject = {"defineProperty", "defineProperties", "setPrototypeOf",
                                                          "freeze", "seal", "preventExtensions"};
        if (kOneObject.count(method) && inst.operands.size() >= 2 && state.globalRefs.count(inst.operands[0]) &&
            state.globalRefs[inst.operands[0]] == "Object") {
            std::string target = state.heap.lookupObjPath(inst.operands[1]);
            if (!target.empty()) target = state.heap.resolveObjPath(target);
            else if (auto g = state.globalRefs.find(inst.operands[1]); g != state.globalRefs.end()) target = g->second;
            // What it was given, kept under the object (`<obj>.__init_def<n>.*`),
            // so a call outside that can reach the object, and the functions it
            // hands on, compare it.
            auto literal = [&](il::ValueId v, std::string& out) { return knownString(state, v, out); };
            auto isTrue = [&](BVNodeId c) {
                return c < ctx_.nodes().size() && ctx_.nodes()[c].op == BVOp::Const && ctx_.nodes()[c].imm == 1;
            };
            bool recorded = !target.empty() && target.find('[') == std::string::npos;
            std::string changedName;   // the one name changed ("*": any; none: frozen)
            std::map<std::string, BVNodeId> rec;
            // Each returns the object it was given.
            auto returnTarget = [&] {
                const il::ValueId r = inst.result;
                if (r == il::kNoValue) return;
                state.values[r] = getVal(state, inst.operands[1]);
                if (auto p = state.heap.objPaths.find(inst.operands[1]); p != state.heap.objPaths.end())
                    state.heap.objPaths[r] = p->second;
                if (auto g = state.globalRefs.find(inst.operands[1]); g != state.globalRefs.end())
                    state.globalRefs[r] = g->second;
                if (auto a = state.arrayValues.find(inst.operands[1]); a != state.arrayValues.end())
                    state.arrayValues[r] = a->second;
                if (auto k = state.valueKind.find(inst.operands[1]); k != state.valueKind.end())
                    state.valueKind[r] = k->second;
            };
            if (recorded && method == "defineProperty") {
                std::string name;
                std::string desc = inst.operands.size() >= 4 ? state.heap.lookupObjPath(inst.operands[3]) : "";
                if (!desc.empty()) desc = state.heap.resolveObjPath(desc);
                recorded = inst.operands.size() >= 4 && literal(inst.operands[2], name) && !desc.empty() &&
                           name.find_first_of(".[") == std::string::npos;
                if (recorded) {
                    rec["name"] = ctx_.make_const(hashStringLiteral(name), 64);
                    for (const auto& [p, v] : state.heap.writes) {
                        if (p.size() > desc.size() + 1 && p.compare(0, desc.size(), desc) == 0 && p[desc.size()] == '.') {
                            const std::string field = p.substr(desc.size() + 1);
                            if (field.find_first_of(".[") != std::string::npos) { recorded = false; break; }
                            rec[field] = v;
                        }
                    }
                }
                // { value, writable, enumerable, configurable } all true: what
                // `obj[name] = value` makes, an own field of that value.
                const std::string at = target + "." + name;
                if (recorded && rec.size() == 5 && rec.count("value") && isTrue(rec["writable"]) &&
                    isTrue(rec["enumerable"]) && isTrue(rec["configurable"]) &&
                    !initChangedNames_[target].count("*") && !initFrozen_.count(target)) {
                    const std::string from = desc + ".value";
                    auto& h = state.heap;
                    h.writes[at] = rec["value"];
                    if (auto k = h.writeKinds.find(from); k != h.writeKinds.end()) h.writeKinds[at] = k->second;
                    else h.writeKinds.erase(at);
                    auto copy = [&](auto& m) {
                        if (auto it = m.find(from); it != m.end()) m[at] = it->second;
                        else m.erase(at);
                    };
                    copy(h.propFuncRefs);
                    copy(h.propFuncEnvs);
                    copy(h.propObjAliases);
                    copy(h.propGlobalRefs);
                    if (h.stringPaths.count(from)) h.stringPaths.insert(at);
                    initChangedNames_[target].erase(name);   // (no longer an accessor)
                    if (initChangedNames_[target].empty()) initChangedNames_.erase(target);
                    returnTarget();
                    return {true, {}, false, zero64_, {}, {}, zero1_};
                }
                changedName = name;
            } else if (recorded && method == "setPrototypeOf") {
                recorded = inst.operands.size() >= 3;
                if (recorded) rec["proto"] = toBV64(getVal(state, inst.operands[2]));
                changedName = "*";
            } else if (recorded && method != "defineProperties") {
                rec["sealed"] = ctx_.make_const(hashStringLiteral(method), 64);
                initFrozen_.insert(target);
            } else {
                recorded = false;
            }
            if (recorded) {
                if (!changedName.empty()) initChangedNames_[target].insert(changedName);
                const std::string at = target + ".__init_def" + std::to_string(initDefs_[target]++);
                for (const auto& [f, v] : rec) state.heap.writes[at + "." + f] = v;
                returnTarget();
                return {true, {}, false, zero64_, {}, {}, zero1_};
            }
        }
        // A method of an object from outside: a call outside, as anywhere.
        if (heapTable_.opaqueCalls() && inst.operands[0] != state.receiverId &&
            state.heap.resolveObjPath(recvPath) != "this") {
            const std::string recvName =
                state.globalRefs.count(inst.operands[0]) ? state.globalRefs[inst.operands[0]] : "";
            SymState probe = state;
            SymEvalOutcome out = evalOpaqueCall(inst, recvName + "." + method, method, il::kNoValue, inst.operands,
                                                probe, "unsupported method call: " + method, false,
                                                !recvName.empty() && hostOwnsMethod(recvName, method));
            if (out.supported) {
                state = std::move(probe);
                return out;
            }
        }
        initSkipped(state, "unsupported method call: " + method);
        initGuessInto(state, inst.result);
        return {true, {}, false, zero64_, {}, {}, zero1_};
    }
    // A method of `this` is its class's, whose other version may differ:
    // never a call outside the module.
    if (inst.operands[0] == state.receiverId || state.heap.resolveObjPath(recvPath) == "this") {
        return {false, "unsupported method call: " + method, false, zero64_, {}, {}, zero1_};
    }
    const std::string recvName = state.globalRefs.count(inst.operands[0]) ? state.globalRefs[inst.operands[0]] : "";
    return evalOpaqueCall(inst, recvName + "." + method, method, il::kNoValue, inst.operands, state,
                          "unsupported method call: " + method, false,
                          !recvName.empty() && hostOwnsMethod(recvName, method));
}

bool SymbolicIlBuilder::hostOwnsMethod(const std::string& gPath, const std::string& method) {
    using il::Op;
    if (!hostRootsScanned_) {
        hostRootsScanned_ = true;
        auto keyOf = [&](const il::Instruction& in) -> const std::string* {
            return in.keyIndex < mod_.keyConstants.size() ? &mod_.keyConstants[in.keyIndex] : nullptr;
        };
        auto isGlobalObject = [](const std::string& r) {
            return r == "globalThis" || r == "window" || r == "self" || r == "global";
        };
        for (const il::Function& f : mod_.functions) {
            // The dotted path from a global each value is read along.
            std::unordered_map<il::ValueId, std::string> pathOf;
            // Values first (a block's value may be used in a block before it).
            for (const auto& bb : f.blocks) {
                for (const auto& in : bb.instructions) {
                    if ((in.op == Op::GlobalGet || in.op == Op::ResolveName) && keyOf(in)) {
                        pathOf[in.result] = *keyOf(in);
                    }
                }
            }
            for (bool grew = true; grew;) {
                grew = false;
                for (const auto& bb : f.blocks) {
                    for (const auto& in : bb.instructions) {
                        if (in.operands.empty() || pathOf.count(in.result)) continue;
                        auto pIt = pathOf.find(in.operands[0]);
                        if (pIt == pathOf.end()) continue;
                        if (in.op == Op::PropGet && keyOf(in)) {
                            pathOf[in.result] = pIt->second + "." + *keyOf(in);
                            grew = true;
                        } else if (in.op == Op::Box || in.op == Op::Unbox) {
                            pathOf[in.result] = pIt->second;
                            grew = true;
                        }
                    }
                }
            }
            for (const auto& bb : f.blocks) {
                for (const auto& in : bb.instructions) {
                    for (size_t i = 0; i < in.operands.size(); ++i) {
                        auto pIt = pathOf.find(in.operands[i]);
                        if (pIt == pathOf.end()) continue;
                        const std::string& path = pIt->second;
                        switch (in.op) {
                            case Op::PropGet: case Op::Box: case Op::Unbox:
                            case Op::StrictEq: case Op::LooseEq: case Op::CmpEq: case Op::CmpNe:
                            case Op::IsNullish: case Op::TypeOf: case Op::TypeOfIs:
                                continue;   // read, not kept
                            case Op::MethodCall:
                                if (i == 0) continue;   // the receiver: a host call on it
                                break;
                            case Op::PropSet:
                            case Op::DefineOwnAttr:
                                if (i == 0 && keyOf(in)) {
                                    const std::string& k = *keyOf(in);
                                    taintedGlobalPaths_.insert(isGlobalObject(path) ? k : path + "." + k);
                                    continue;
                                }
                                break;
                            default:
                                break;
                        }
                        // Given away: what is under it may be the module's.
                        taintedGlobalPaths_.insert(path);
                    }
                }
            }
        }
    }
    // Under a path given away or set: `p.m` for p, or any path below it.
    const std::string full = gPath + "." + method;
    for (size_t dot = full.find('.'); ; dot = full.find('.', dot + 1)) {
        if (taintedGlobalPaths_.count(full.substr(0, dot))) return false;
        if (dot == std::string::npos) return true;
    }
}

namespace {

struct FuncIteArm {
    BVNodeId cond;
    uint32_t calleeIdx;
    uint32_t capEnv;
};

bool collectFuncIteArms(BVContext& ctx,
                        BVNodeId node,
                        BVNodeId pathCond,
                        std::vector<FuncIteArm>& arms,
                        BVNodeId& outInvalidCond,
                        int depth = 0) {
    if (depth > 8 || node >= ctx.nodes().size()) return false;
    const brass::verify::BVNode n = ctx.nodes()[node];
    if (n.op == BVOp::Const) {
        if ((n.imm >> 48) == 0x00F0u) {
            arms.push_back({pathCond, static_cast<uint32_t>(n.imm & 0xFFFFFFFFu),
                            static_cast<uint32_t>((n.imm >> 32) & 0xFFFFu)});
            return true;
        }
        if (n.imm == 0) {
            outInvalidCond = (outInvalidCond == 0) ? pathCond : ctx.make_binary(BVOp::Or, outInvalidCond, pathCond, 1);
            return true;
        }
        return false;
    }
    if (n.op == BVOp::Ite) {
        BVNodeId tCond = ctx.make_binary(BVOp::And, pathCond, n.a, 1);
        BVNodeId fCond = ctx.make_binary(BVOp::And, pathCond, ctx.make_unary(BVOp::Not, n.a, 1), 1);
        return collectFuncIteArms(ctx, n.b, tCond, arms, outInvalidCond, depth + 1) &&
               collectFuncIteArms(ctx, n.c, fCond, arms, outInvalidCond, depth + 1);
    }
    return false;
}

}  // namespace

SymEvalOutcome SymbolicIlBuilder::evalDynamicCallOp(const il::Instruction& inst,
                                                    uint32_t inlineDepth,
                                                    SymState& state) {
    if (!inst.operands.empty() && state.globalRefs.count(inst.operands[0])) {
        if (anyOpaqueOperand(inst, 2, state)) {
            const std::string gName = state.globalRefs[inst.operands[0]];
            std::vector<il::ValueId> args(inst.operands.begin() + 2, inst.operands.end());
            if (isReadingBuiltin(gName, "") &&
                evalOpaqueRead(inst, "builtin:" + gName, args, state, readingBuiltinKind(gName, ""))) {
                return {true, {}, false, zero64_, {}, {}, zero1_};
            }
            if (isBuiltinRoot(gName) || isReadingBuiltin(gName, "")) {
                return {false, "the result of a call outside the module (of no known type) is passed to a builtin: " +
                                   gName, false, zero64_, {}, {}, zero1_};
            }
            // A function from outside (the host's): falls to the call outside below.
        } else {
            std::string gErr;
            if (tryEvalGlobalCall(state.globalRefs[inst.operands[0]], "", inst, state, gErr)) {
                if (!gErr.empty()) return {false, gErr, false, zero64_, {}, {}, zero1_};
                return {true, {}, false, zero64_, {}, {}, zero1_};
            }
        }
    }
    if (!inst.operands.empty()) {
        il::ValueId op0 = inst.operands[0];
        uint32_t calleeIdx = UINT32_MAX;
        uint32_t capEnv = 0;
        if (state.funcRefs.count(op0)) {
            calleeIdx = state.funcRefs[op0];
            capEnv = state.funcEnvs.count(op0) ? state.funcEnvs[op0] : 0;
        } else {
            BVNodeId v0 = toBV64(getVal(state, op0));
            if (v0 < ctx_.nodes().size() && ctx_.nodes()[v0].op == BVOp::Const &&
                (ctx_.nodes()[v0].imm >> 48) == 0x00F0u) {
                calleeIdx = static_cast<uint32_t>(ctx_.nodes()[v0].imm & 0xFFFFFFFFu);
                capEnv = static_cast<uint32_t>((ctx_.nodes()[v0].imm >> 32) & 0xFFFFu);
            } else if (v0 < ctx_.nodes().size() && ctx_.nodes()[v0].op == BVOp::Ite) {
                std::vector<FuncIteArm> arms;
                BVNodeId invalidCond = 0;
                if (collectFuncIteArms(ctx_, v0, one1_, arms, invalidCond) && !arms.empty() && arms.size() <= 8) {
                    std::string thisPath = (inst.operands.size() > 1) ? state.heap.lookupObjPath(inst.operands[1]) : std::string{};
                    BVNodeId mergedVal = zero64_;
                    BVNodeId mergedKind = kindConst(kKindNumber);
                    SymbolicHeapState mergedHeap = state.heap;
                    std::shared_ptr<const SymbolicHeapState> mergedThrow = state.throwHeap;
                    for (const auto& arm : arms) {
                        if (arm.calleeIdx >= mod_.functions.size() || mod_.functions[arm.calleeIdx].isExternal) {
                            return {false, "external dynamic callee", false, zero64_, {}, {}, zero1_};
                        }
                        SymState armState = state;
                        auto armOut = invokeCallee(mod_.functions[arm.calleeIdx], inst, 2, thisPath, arm.capEnv, inlineDepth, armState);
                        if (!armOut.supported) return armOut;
                        BVNodeId armRet = (inst.result != il::kNoValue) ? toBV64(getVal(armState, inst.result)) : zero64_;
                        mergedVal = ctx_.make_ite(arm.cond, armRet, mergedVal);
                        if (inst.result != il::kNoValue) {
                            mergedKind = mergeKinds(arm.cond, kindOf(armState, inst.result), mergedKind);
                        }
                        mergedHeap = SymbolicHeapState::mergeBranches(heapTable_, arm.cond, armState.heap, mergedHeap);
                        if (armState.throwHeap && armState.throwHeap != state.throwHeap) {
                            mergedThrow = !mergedThrow ? armState.throwHeap
                                                       : std::make_shared<const SymbolicHeapState>(SymbolicHeapState::mergeBranches(
                                                             heapTable_, arm.cond, *armState.throwHeap, *mergedThrow));
                        }
                        if (armState.threwCond != 0 && armState.threwCond != zero1_) {
                            BVNodeId armThrow = ctx_.make_binary(BVOp::And, arm.cond, armState.threwCond, 1);
                            state.threwCond = (state.threwCond == 0 || state.threwCond == zero1_)
                                                  ? armThrow : ctx_.make_binary(BVOp::Or, state.threwCond, armThrow, 1);
                        }
                    }
                    state.throwHeap = mergedThrow;
                    // Not a function: it throws before the call, as the heap is.
                    if (invalidCond != 0) noteThrow(state, invalidCond, state.heap);
                    state.heap.writes = std::move(mergedHeap.writes);
                    state.heap.writeKinds = std::move(mergedHeap.writeKinds);
                    if (mergedHeap.world != state.heap.world) {
                        state.heap.propObjAliases = std::move(mergedHeap.propObjAliases);
                    }
                    state.heap.world = mergedHeap.world;
                    state.heap.escapedLocals = std::move(mergedHeap.escapedLocals);
                    if (inst.result != il::kNoValue) {
                        state.values[inst.result] = mergedVal;
                        setKind(state, inst.result, mergedKind);
                    }
                    return {true, {}, false, zero64_, {}, {}, zero1_};
                }
            }
        }
        if (calleeIdx != UINT32_MAX) {
            if (calleeIdx >= mod_.functions.size() || mod_.functions[calleeIdx].isExternal) {
                return {false, "external dynamic callee", false, zero64_, {}, {}, zero1_};
            }
            std::string thisPath = (inst.operands.size() > 1) ? state.heap.lookupObjPath(inst.operands[1]) : std::string{};
            return invokeCallee(mod_.functions[calleeIdx], inst, 2, thisPath, capEnv, inlineDepth, state);
        }
        std::string cbPath = state.heap.lookupObjPath(op0);
        if (!cbPath.empty() && heapTable_.isCallbackRoot(cbPath)) {
            std::vector<BVNodeId> ufArgs;
            for (size_t k = 2; k < inst.operands.size(); ++k) {
                ufArgs.push_back(toBV64(getVal(state, inst.operands[k])));
            }
            if (ufArgs.empty()) ufArgs.push_back(zero64_);
            BVNodeId ufRes = ctx_.make_uf("cb_" + cbPath, ufArgs, 64);
            if (inst.result != il::kNoValue) {
                state.values[inst.result] = ufRes;
                setKind(state, inst.result, kindConst(kKindNumber));
            }
            return {true, {}, false, zero64_, {}, {}, zero1_};
        }
    }
    if (inModuleInit_) {
        // A function value from outside: a call outside, as in a function.
        if (inst.operands.size() >= 2 && heapTable_.opaqueCalls()) {
            const il::ValueId fnVal = inst.operands[0];
            if (!state.funcRefs.count(fnVal) && !isFunctionToken(ctx_, toBV64(getVal(state, fnVal)))) {
                const std::string gName = state.globalRefs.count(fnVal) ? state.globalRefs[fnVal] : "";
                std::vector<il::ValueId> ops(inst.operands.begin() + 1, inst.operands.end());
                SymState probe = state;
                SymEvalOutcome out = evalOpaqueCall(inst, gName + "()", gName, gName.empty() ? fnVal : il::kNoValue,
                                                    ops, probe, "unsupported IL operation: call.dynamic");
                if (out.supported) {
                    state = std::move(probe);
                    return out;
                }
            }
        }
        initSkipped(state, "a call of a function value it could not follow");
        initGuessInto(state, inst.result);
        return {true, {}, false, zero64_, {}, {}, zero1_};
    }
    if (inst.operands.size() >= 2) {
        // A function value from outside (a parameter, a field, a global).
        const il::ValueId fnVal = inst.operands[0];
        const bool known = state.funcRefs.count(fnVal) || isFunctionToken(ctx_, toBV64(getVal(state, fnVal)));
        if (!known) {
            const std::string gName = state.globalRefs.count(fnVal) ? state.globalRefs[fnVal] : "";
            std::vector<il::ValueId> ops(inst.operands.begin() + 1, inst.operands.end());
            return evalOpaqueCall(inst, gName + "()", gName, gName.empty() ? fnVal : il::kNoValue, ops, state,
                                  "unsupported IL operation: call.dynamic");
        }
    }
    return {false, "unsupported IL operation: call.dynamic", false, zero64_, {}, {}, zero1_};
}

SymEvalOutcome SymbolicIlBuilder::evalDirectCallOp(const il::Instruction& inst,
                                                   uint32_t inlineDepth,
                                                   SymState& state) {
    if (inst.calleeIndex >= mod_.functions.size()) {
        return {false, "invalid callee index", false, zero64_, {}, {}, zero1_};
    }
    const il::Function& callee = mod_.functions[inst.calleeIndex];
    // A regular expression literal: a fresh object from outside (the n-th
    // this run made), told by its source and flags. A builtin given it
    // refuses it, as it does any value from outside; its methods are calls
    // outside.
    if (heapTable_.opaqueCalls() && callee.isExternal && callee.name == "bronze_regexp_literal" &&
        inst.operands.size() == 2 &&
        inst.result != il::kNoValue && state.heap.isStringValue(inst.operands[0]) &&
        state.heap.isStringValue(inst.operands[1]) && state.arrayValues.count(inst.operands[0]) &&
        state.arrayValues.count(inst.operands[1])) {
        // Its source and flags, each its characters (every one: the literals'
        // are all known).
        std::vector<BVNodeId> key;
        for (int k = 0; k < 2; ++k) {
            const auto& chars = state.arrayValues[inst.operands[k]];
            key.push_back(ctx_.make_const(chars.size(), 64));
            key.insert(key.end(), chars.begin(), chars.end());
        }
        key.push_back(ctx_.make_const(freshHostObjects_++, 64));
        const BVNodeId site = ctx_.make_uf("call:new RegExp", key, 64);
        state.values[inst.result] = ctx_.make_uf("result:new RegExp", {site}, 64);
        state.valueKind[inst.result] = ctx_.make_uf("kind:new RegExp", {site}, kKindWidth);
        state.heap.objPaths.erase(inst.result);
        state.undefValues.erase(inst.result);
        return {true, {}, false, zero64_, {}, {}, zero1_};
    }
    uint32_t calleeEnvId = 0;
    if (callee.needsEnv && !inst.operands.empty()) {
        uint32_t cur = state.envIds.count(inst.operands[0]) ? state.envIds[inst.operands[0]] : 0;
        uint32_t hops = (inst.callEnvHops != il::Instruction::kNoEnvHops) ? inst.callEnvHops : 0;
        for (uint32_t h = 0; h < hops; ++h) {
            cur = state.envParent.count(cur) ? state.envParent[cur] : 0;
        }
        calleeEnvId = cur;
    }
    std::string thisPath = "this";
    if (callee.needsThis && (callee.needsEnv ? 1u : 0u) < inst.operands.size()) {
        std::string p = state.heap.lookupObjPath(inst.operands[callee.needsEnv ? 1 : 0]);
        if (!p.empty()) thisPath = std::move(p);
    }
    size_t startOp = (inst.operands.size() == callee.params.size())
                         ? callee.firstSourceParam()
                         : ((inst.callEnvHops != il::Instruction::kNoEnvHops && !inst.operands.empty()) ? 1 : 0);
    return invokeCallee(callee, inst, startOp, thisPath, calleeEnvId, inlineDepth, state);
}

}  // namespace bronze::check
