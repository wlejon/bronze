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
