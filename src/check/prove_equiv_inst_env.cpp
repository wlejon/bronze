#include "check/prove_equiv_sym.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace bronze::check {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;

SymbolicIlBuilder::InstStep SymbolicIlBuilder::evalElemEnvOrCallInst(const il::Function& fn,
                                                                     const il::Instruction& inst,
                                                                     SymState& state,
                                                                     uint32_t inlineDepth,
                                                                     SymEvalOutcome& out) {
    (void)fn;
    using Op = il::Op;
    switch (inst.op) {
                case Op::CreateArray: {
                    state.values[inst.result] = state.heap.createLocalObject(heapTable_, inst.result);
                    state.heap.evalPropSet(heapTable_, inst.result, "length",
                                           ctx_.make_const(static_cast<uint64_t>(std::max(0, inst.immI32)), 64));
                    state.arrayValues[inst.result] = {};
                    break;
                }
                case Op::ObjectLiteral:
                case Op::ArrayLiteral: {
                    const bool isArr = (inst.op == Op::ArrayLiteral);
                    state.values[inst.result] = state.heap.createLocalObject(heapTable_, inst.result);
                    std::vector<BVNodeId> elems;
                    if (isArr) {
                        elems.reserve(inst.operands.size());
                        state.heap.evalPropSet(heapTable_, inst.result, "length",
                                               ctx_.make_const(inst.operands.size(), 64));
                    }
                    for (size_t k = 0; k < inst.operands.size(); ++k) {
                        BVNodeId ev = toBV64(getVal(state, inst.operands[k]));
                        if (isArr) {
                            elems.push_back(ev);
                            state.heap.evalPropSet(heapTable_, inst.result, std::to_string(k), ev, inst.operands[k]);
                            storeKind(state, inst.result, std::to_string(k), inst.operands[k]);
                        } else if (inst.immI32 >= 0 && static_cast<size_t>(inst.immI32) < mod_.objectLiterals.size() &&
                                   k < mod_.objectLiterals[inst.immI32].keys.size() &&
                                   mod_.objectLiterals[inst.immI32].keys[k] < mod_.keyConstants.size()) {
                            const auto& kName = mod_.keyConstants[mod_.objectLiterals[inst.immI32].keys[k]];
                            state.heap.evalPropSet(heapTable_, inst.result, kName, ev, inst.operands[k]);
                            storeKind(state, inst.result, kName, inst.operands[k]);
                        }
                    }
                    if (isArr) state.arrayValues[inst.result] = std::move(elems);
                    break;
                }
                case Op::ArrayAppend: {
                    if (inst.operands.size() >= 2) {
                        BVNodeId elem = toBV64(getVal(state, inst.operands[1]));
                        auto& vec = state.arrayValues[inst.operands[0]];
                        state.heap.evalPropSet(heapTable_, inst.operands[0], std::to_string(vec.size()), elem, inst.operands[1]);
                        storeKind(state, inst.operands[0], std::to_string(vec.size()), inst.operands[1]);
                        vec.push_back(elem);
                        state.heap.evalPropSet(heapTable_, inst.operands[0], "length", ctx_.make_const(vec.size(), 64));
                    }
                    break;
                }
                case Op::ArraySpread:
                    evalArraySpreadOp(inst, state);
                    break;
                case Op::ElemGet: {
                    if (inst.operands.size() < 2) { out = {false, "malformed ElemGet", false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    if (std::string why = capturedReadRefusal(state, inst.operands[0]); !why.empty()) {
                        { out = {false, std::move(why), false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    BVNodeId idx = toBV64(getVal(state, inst.operands[1]));
                    if (state.heap.isStringValue(inst.operands[1])) {
                        BoundedSeq sSeq;
                        loadBoundedSeq(state, inst.operands[1], /*asString=*/true, sSeq);
                        idx = packBoundedStringNode(ctx_, sSeq.len, sSeq.elems);
                    }
                    if (const std::string eb = state.heap.lookupObjPath(inst.operands[0]); !eb.empty()) {
                        // The element's kind, where the function stored a
                        // boolean, undefined or null in one.
                        const std::string pre = state.heap.resolveObjPath(eb) + ".";
                        if (idx < ctx_.nodes().size() && ctx_.nodes()[idx].op == BVOp::Const) {
                            loadKind(state, inst.operands[0], std::to_string(static_cast<int64_t>(ctx_.nodes()[idx].imm)),
                                     inst.result);
                        } else {
                            BVNodeId k = kindConst(kKindNumber);
                            for (auto it = state.heap.writeKinds.lower_bound(pre);
                                 it != state.heap.writeKinds.end() && it->first.compare(0, pre.size(), pre) == 0; ++it) {
                                const std::string rest = it->first.substr(pre.size());
                                if (rest.empty() || rest.find_first_not_of("0123456789") != std::string::npos) {
                                    if (rest.rfind("[@", 0) == 0) {
                                        { out = {false, "an element of unknown index that may be a boolean or null",                                                false, zero64_, {}, {}, zero1_, zero1_}; return InstStep::Return; }
                                    }
                                    continue;
                                }
                                k = ctx_.make_ite(ctx_.make_binary(BVOp::Eq, idx, ctx_.make_const(std::stoull(rest), 64), 1),
                                                  it->second, k);
                            }
                            // Each entry is its element's kind now: an element
                            // written at an unknown index, then a known one.
                            k = symbolicKindsAt(state, state.heap.resolveObjPath(eb), idx, k);
                            for (auto it = state.heap.writeKinds.lower_bound(pre);
                                 it != state.heap.writeKinds.end() && it->first.compare(0, pre.size(), pre) == 0; ++it) {
                                const std::string rest = it->first.substr(pre.size());
                                if (rest.empty() || rest.find_first_not_of("0123456789") != std::string::npos) continue;
                                k = ctx_.make_ite(ctx_.make_binary(BVOp::Eq, idx, ctx_.make_const(std::stoull(rest), 64), 1),
                                                  it->second, k);
                            }
                            setKind(state, inst.result, k);
                        }
                    }
                    auto arrIt = state.arrayValues.find(inst.operands[0]);
                    if (arrIt != state.arrayValues.end() && !arrIt->second.empty()) {
                        const auto& elems = arrIt->second;
                        if (idx < ctx_.nodes().size() && ctx_.nodes()[idx].op == BVOp::Const) {
                            int64_t cIdx = static_cast<int64_t>(ctx_.nodes()[idx].imm);
                            BVNodeId ev = (cIdx >= 0 && static_cast<size_t>(cIdx) < elems.size())
                                              ? elems[static_cast<size_t>(cIdx)] : zero64_;
                            state.values[inst.result] = ev;
                            if (cIdx < 0 || static_cast<size_t>(cIdx) >= elems.size()) state.undefValues.insert(inst.result);
                            if (ev < ctx_.nodes().size() && ctx_.nodes()[ev].op == BVOp::Const &&
                                (ctx_.nodes()[ev].imm >> 48) == 0x00F0u) {
                                state.funcRefs[inst.result] = static_cast<uint32_t>(ctx_.nodes()[ev].imm & 0xFFFFFFFFu);
                                state.funcEnvs[inst.result] = static_cast<uint32_t>((ctx_.nodes()[ev].imm >> 32) & 0xFFFFu);
                            }
                            break;
                        }
                        BVNodeId res = zero64_;
                        for (size_t i = 0; i < elems.size(); ++i) {
                            res = ctx_.make_ite(ctx_.make_binary(BVOp::Eq, idx, ctx_.make_const(i, 64)), elems[i], res);
                        }
                        state.values[inst.result] = res;
                        break;
                    }
                    BVNodeId elemVal = zero64_;
                    bool isUndefElem = false;
                    if (!state.heap.evalElemGet(heapTable_, inst.operands[0], idx, inst.result, elemVal, &isUndefElem)) {
                        { out = {false, "unsupported dynamic array ElemGet", false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    if (isUndefElem) state.undefValues.insert(inst.result);
                    if (elemVal < ctx_.nodes().size() && ctx_.nodes()[elemVal].op == BVOp::Const &&
                        (ctx_.nodes()[elemVal].imm >> 48) == 0x00F0u) {
                        state.funcRefs[inst.result] = static_cast<uint32_t>(ctx_.nodes()[elemVal].imm & 0xFFFFFFFFu);
                        state.funcEnvs[inst.result] = static_cast<uint32_t>((ctx_.nodes()[elemVal].imm >> 32) & 0xFFFFu);
                    }
                    state.values[inst.result] = elemVal;
                    break;
                }
                case Op::ElemSet: {
                    if (inst.operands.size() < 3) { out = {false, "malformed ElemSet", false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    if (isCapturedPath(state, state.heap.lookupObjPath(inst.operands[0]))) {
                        { out = {false, "an element of an object a variable of the function that made this one holds is set",                                false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    BVNodeId idxNode = toBV64(getVal(state, inst.operands[1]));
                    BVNodeId valNode = toBV64(getVal(state, inst.operands[2]));
                    auto arrIt = state.arrayValues.find(inst.operands[0]);
                    if (arrIt != state.arrayValues.end() && idxNode < ctx_.nodes().size() &&
                        ctx_.nodes()[idxNode].op == BVOp::Const) {
                        int64_t cIdx = static_cast<int64_t>(ctx_.nodes()[idxNode].imm);
                        if (cIdx >= 0 && cIdx < 512) {
                            if (static_cast<size_t>(cIdx) >= arrIt->second.size()) {
                                arrIt->second.resize(static_cast<size_t>(cIdx) + 1, zero64_);
                            }
                            arrIt->second[static_cast<size_t>(cIdx)] = valNode;
                        }
                    } else if (arrIt != state.arrayValues.end()) {
                        if (arrIt->second.size() <= 64) {
                            for (size_t k = 0; k < arrIt->second.size(); ++k) {
                                BVNodeId eqK = ctx_.make_binary(BVOp::Eq, idxNode, ctx_.make_const(k, 64), 1);
                                arrIt->second[k] = ctx_.make_ite(eqK, valNode, arrIt->second[k]);
                            }
                        } else {
                            state.arrayValues.erase(arrIt);
                        }
                    }
                    if (!state.heap.evalElemSet(heapTable_, inst.operands[0], idxNode, valNode, inst.operands[2])) {
                        if (auto g = state.globalRefs.find(inst.operands[0]);
                            g != state.globalRefs.end() &&
                            setOutside(inst, g->second, "[]", {inst.operands[1], inst.operands[2]}, state)) {
                            break;
                        }
                        if (inModuleInit_) {
                            initSkipped(state, "unsupported ElemSet on non-tracked receiver");
                            break;
                        }
                        { out = {false, "unsupported ElemSet on non-tracked receiver", false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    if (idxNode < ctx_.nodes().size() && ctx_.nodes()[idxNode].op == BVOp::Const) {
                        storeKind(state, inst.operands[0], std::to_string(static_cast<int64_t>(ctx_.nodes()[idxNode].imm)),
                                  inst.operands[2]);
                    } else if (const std::string eb = state.heap.lookupObjPath(inst.operands[0]); !eb.empty()) {
                        // Its kind, over every element written before that it
                        // may be (each entry's kind is its element's now, as
                        // its value is: SymbolicHeapState::evalElemSet).
                        const BVNodeId vk = effKind(state, inst.operands[2]);
                        const std::string rb = state.heap.resolveObjPath(eb);
                        for (const auto& [wPath, wVal] : state.heap.writes) {
                            const BVNodeId at = state.heap.elementKeyNode(heapTable_, rb, wPath);
                            if (at == 0 || at == idxNode) continue;
                            const BVNodeId was = state.heap.kindAt(heapTable_, wPath);
                            if (was == vk) continue;
                            state.heap.writeKinds[wPath] =
                                ctx_.make_ite(ctx_.make_binary(BVOp::Eq, idxNode, at, 1), vk, was);
                        }
                        const std::string symKey = eb + "[@" + std::to_string(idxNode) + "]";
                        if (vk == kindConst(kKindNumber) && !hasSymbolicKinds(state, rb)) state.heap.writeKinds.erase(symKey);
                        else state.heap.writeKinds[symKey] = vk;
                    }
                    if (inst.result != il::kNoValue) state.values[inst.result] = valNode;
                    break;
                }
                case Op::GlobalGet:
                case Op::ResolveName: {
                    SymEvalOutcome sub = evalGlobalGetOp(inst, state);
                    if (!sub.supported) { out = std::move(sub); return InstStep::Return; }
                    break;
                }
                case Op::Construct: {
                    auto sub = evalConstructOp(inst, inlineDepth, state);
                    if (!sub.supported || sub.hasReturn) { out = std::move(sub); return InstStep::Return; }
                    break;
                }
                case Op::SuperCall: {
                    il::ValueId thisParamId = static_cast<il::ValueId>(fn.needsEnv ? 1 : 0);
                    state.heap.propagateAlias(thisParamId, inst.result);
                    state.values[inst.result] = toBV64(getVal(state, thisParamId));
                    if (inst.operands.size() >= 3) {
                        state.heap.evalPropSet(heapTable_, thisParamId, "length", toBV64(getVal(state, inst.operands[2])), inst.operands[2]);
                    }
                    break;
                }
                case Op::MethodCall: {
                    auto sub = evalMethodCallOp(inst, inlineDepth, state);
                    if (!sub.supported || sub.hasReturn) { out = std::move(sub); return InstStep::Return; }
                    break;
                }
                case Op::MethodCallSpread: {
                    auto sub = evalCallSpreadOp(inst, true, state);
                    if (!sub.supported || sub.hasReturn) { out = std::move(sub); return InstStep::Return; }
                    break;
                }
                case Op::DynamicCall: {
                    auto sub = evalDynamicCallOp(inst, inlineDepth, state);
                    if (!sub.supported || sub.hasReturn) { out = std::move(sub); return InstStep::Return; }
                    break;
                }
                case Op::DynamicCallSpread: {
                    auto sub = evalCallSpreadOp(inst, false, state);
                    if (!sub.supported || sub.hasReturn) { out = std::move(sub); return InstStep::Return; }
                    break;
                }
                case Op::Call: {
                    auto sub = evalDirectCallOp(inst, inlineDepth, state);
                    if (!sub.supported || sub.hasReturn) { out = std::move(sub); return InstStep::Return; }
                    break;
                }
                case Op::EnvCreate: {
                    uint32_t parentId = (!inst.operands.empty() && state.envIds.count(inst.operands[0]))
                                            ? state.envIds[inst.operands[0]] : 0;
                    // Env 0 is the module's: the scope the entry makes, not
                    // one a function it runs makes (an IIFE's would read as
                    // the module's, slot for slot).
                    uint32_t newId = (inModuleInit_ && state.nextEnvId == 1 && fn.isEntryPoint && inlineDepth == 0)
                                         ? 0 : state.nextEnvId++;
                    if (newId != 0) state.envParent[newId] = parentId;
                    state.envIds[inst.result] = newId;
                    if (newId != 0 || inModuleInit_) {   // (0: the module's, init's)
                        if (fnIndex_.empty()) {
                            for (uint32_t i = 0; i < mod_.functions.size(); ++i) fnIndex_[&mod_.functions[i]] = i;
                        }
                        if (auto fi = fnIndex_.find(&fn); fi != fnIndex_.end()) {
                            state.envOrigin[newId] = {fi->second, inst.result};
                        }
                    }
                    if (!inModuleInit_) {
                        // A fresh scope: nothing of one a callee numbered alike.
                        const std::string pre = envPath(static_cast<uint64_t>(newId) << 32);
                        const std::string scope = pre.substr(0, pre.rfind('.') + 1);
                        for (auto* m : {&state.heap.writes, &state.heap.writeKinds}) {
                            for (auto it = m->lower_bound(scope); it != m->end() && it->first.rfind(scope, 0) == 0;) {
                                it = m->erase(it);
                            }
                        }
                        for (auto it = state.envKinds.begin(); it != state.envKinds.end();) {
                            it = (static_cast<uint32_t>(it->first >> 32) == newId) ? state.envKinds.erase(it) : std::next(it);
                        }
                    }
                    state.values[inst.result] = zero64_;
                    break;
                }
                case Op::ModuleEnvSet:
                    if (!inst.operands.empty()) state.envIds[inst.operands[0]] = 0;
                    break;
                case Op::ModuleEnvGet:
                    state.envIds[inst.result] = 0;
                    state.values[inst.result] = zero64_;
                    break;
                case Op::EnvSet: {
                    if (inst.operands.size() >= 2) {
                        uint64_t key = resolveEnvSlotKey(state, inst.operands[0], inst.envDepth, inst.envIndex);
                        if (foreignEnvs_.count(static_cast<uint32_t>(key >> 32))) {
                            // Which binding a slot of a scope not this run's is
                            // in the other version is not known.
                            { out = {false, "a variable of the function that made this one is set", false, zero64_,                                    {}, {}, zero1_, zero1_}; return InstStep::Return; }
                        }
                        il::ValueId valId = inst.operands[1];
                        state.envSlots[key] = toBV64(getVal(state, valId));
                        state.heap.propagateEnvSet(key, valId);
                        if (state.arrayValues.count(valId)) state.envArrays[key] = state.arrayValues[valId];
                        if (state.funcRefs.count(valId)) state.envFuncRefs[key] = state.funcRefs[valId];
                        if (state.funcEnvs.count(valId)) state.envFuncEnvs[key] = state.funcEnvs[valId];
                        if (state.globalRefs.count(valId)) state.envGlobalRefs[key] = state.globalRefs[valId];
                        if (state.undefValues.count(valId)) state.envUndef.insert(key);
                        else state.envUndef.erase(key);
                        const BVNodeId k = effKind(state, valId);
                        if (k == kindConst(kKindNumber)) state.envKinds.erase(key);
                        else state.envKinds[key] = k;
                        if (!inModuleInit_) {
                            // Kept in the heap too: a caller reads what its
                            // callee wrote, and what outlives the call is
                            // compared.
                            if (inlineDepth > 0 && static_cast<uint32_t>(key >> 32) < state.envFloor &&
                                (state.funcRefs.count(valId) || state.arrayValues.count(valId) ||
                                 state.globalRefs.count(valId))) {
                                { out = {false, "a function called stores a function or an array in its caller's variable",                                        false, zero64_, {}, {}, zero1_, zero1_}; return InstStep::Return; }
                            }
                            const std::string p = envPath(key);
                            state.heap.writes[p] = state.envSlots[key];
                            if (k == kindConst(kKindNumber)) state.heap.writeKinds.erase(p);
                            else state.heap.writeKinds[p] = k;
                        }
                    }
                    break;
                }
                case Op::EnvGet:
                case Op::EnvGetTdz: {
                    uint64_t key = resolveEnvSlotKey(state, inst.operands.empty() ? 0 : inst.operands[0],
                                                     inst.envDepth, inst.envIndex);
                    // A variable of the module that its init, not followed to
                    // its end, did not reach: what it holds is not known (not 0).
                    // (Nor one of a scope from outside this run: init may have
                    // made it, an IIFE's.)
                    if (moduleInitPartial_ && !inModuleInit_ &&
                        ((key >> 32) == 0 || (initStoppedShort_ && foreignEnvs_.count(static_cast<uint32_t>(key >> 32)))) &&
                        !state.envSlots.count(key) &&
                        !state.envFuncRefs.count(key) && !state.envGlobalRefs.count(key) &&
                        !state.envArrays.count(key) && !state.envUndef.count(key) &&
                        !state.heap.writes.count(envPath(key))) {
                        { out = {false,                                "a variable of the module that its init (not followed to its end" +
                                    (moduleInitStop_.empty() ? std::string() : ": " + moduleInitStop_) + ") did not reach",
                                false, zero64_, {}, {}, zero1_, zero1_}; return InstStep::Return; }
                    }
                    if (foreignEnvs_.count(static_cast<uint32_t>(key >> 32)) && !state.envSlots.count(key) &&
                        !state.envFuncRefs.count(key) && !state.envGlobalRefs.count(key) &&
                        !state.envArrays.count(key) && !state.heap.writes.count(envPath(key)) &&
                        !state.envUndef.count(key)) {
                        // A function its maker keeps in a variable set once
                        // (`const f = () => ...`), read where it is set.
                        const uint32_t envId = static_cast<uint32_t>(key >> 32);
                        auto sc = foreignScope_.find(envId);
                        if (sc != foreignScope_.end()) {
                            auto sf = slotFunctions_.find({sc->second.first, sc->second.second, inst.envIndex});
                            // Read where the maker has set it: an env.get.tdz
                            // only in a function made after the set.
                            bool set = sf != slotFunctions_.end();
                            if (set && inst.op == Op::EnvGetTdz) {
                                uint32_t self = UINT32_MAX;
                                for (size_t fi = 0; fi < mod_.functions.size(); ++fi) {
                                    if (&mod_.functions[fi] == &fn) self = static_cast<uint32_t>(fi);
                                }
                                const uint32_t a = self == UINT32_MAX ? UINT32_MAX : ancestorMadeBy(self, sc->second.first);
                                set = a != UINT32_MAX && madeAfterSet(sc->second.first, a, sf->second);
                            }
                            if (set) {
                                uint32_t madeIn = UINT32_MAX;
                                if (sf->second.fn < mod_.functions.size() && !mod_.functions[sf->second.fn].needsEnv) {
                                    madeIn = 0;   // it reads no scope
                                }
                                for (const auto& [id, at] : foreignScope_) {
                                    if (at == std::make_pair(sc->second.first, sf->second.madeIn)) madeIn = id;
                                }
                                if (madeIn != UINT32_MAX) {
                                    const uint32_t k = sf->second.fn;
                                    state.funcRefs[inst.result] = k;
                                    state.funcEnvs[inst.result] = madeIn;
                                    state.heap.objPaths[inst.result] = "__fn_" + std::to_string(k);
                                    state.values[inst.result] = ctx_.make_const(
                                        0x00F0000000000000ULL | (static_cast<uint64_t>(madeIn & 0xFFFFu) << 32) | k, 64);
                                    break;
                                }
                            }
                        }
                        // Else it is an input, as a parameter is: the binding
                        // of its name that many scopes out, the same in both
                        // versions (a pair of closures is compared for every
                        // value of what they share with their maker).
                        auto fd = foreignDepth_.find(envId);
                        const std::string name =
                            inst.keyIndex < mod_.keyConstants.size() ? mod_.keyConstants[inst.keyIndex] : std::string();
                        if (fd == foreignDepth_.end() || fd->second == UINT32_MAX || name.empty()) {
                            { out = {false, "a variable of the function that made this one is not modelled", false,                                    zero64_, {}, {}, zero1_, zero1_}; return InstStep::Return; }
                        }
                        const BVNodeId site = ctx_.make_const(
                            hashStringLiteral("captured:" + std::to_string(fd->second) + ":" + name), 64);
                        if (inst.op == Op::EnvGetTdz) {   // read in its dead zone: it throws
                            noteThrow(state, ctx_.make_uf("throws:captured", {site}, 1), state.heap);
                        }
                        // After a call outside ran a function that may set it,
                        // it is what that left (another input).
                        // (One set once, by its maker, holds what it did.)
                        bool fixed = false;
                        if (auto fs = foreignScope_.find(envId); fs != foreignScope_.end()) {
                            fixed = slotsSetOnceByMaker_.count(
                                        {fs->second.first, fs->second.second, static_cast<uint32_t>(key & 0xFFFFFFFFu)}) > 0;
                        }
                        const BVNodeId epoch = (capturedEpoch_ != 0 && !fixed) ? capturedEpoch_ : zero64_;
                        state.values[inst.result] = ctx_.make_uf("captured", {site, epoch}, 64);
                        // Where it came from: that read (of that binding then).
                        capturedSite_[state.values[inst.result]] = state.values[inst.result];
                        state.valueKind[inst.result] = ctx_.make_uf("kind:captured", {site, epoch}, kKindWidth);
                        // Used as an object, it is one of its own, read as a
                        // parameter's (its fields are not set here: below).
                        state.heap.objPaths[inst.result] =
                            "__cap_" + std::to_string(fd->second) + "_" + name +
                            (epoch != zero64_ ? "_e" + std::to_string(epoch) : std::string());
                        state.undefValues.erase(inst.result);
                        break;
                    }
                    if (!foreignEnvs_.count(static_cast<uint32_t>(key >> 32)) &&
                        !state.envSlots.count(key) && !state.envFuncRefs.count(key) &&
                        !state.envGlobalRefs.count(key) && !state.envArrays.count(key)) {
                        for (uint32_t eid = 0; eid < state.nextEnvId; ++eid) {
                            uint64_t alt = (static_cast<uint64_t>(eid) << 32) | inst.envIndex;
                            if (state.envSlots.count(alt) || state.envFuncRefs.count(alt) ||
                                state.envGlobalRefs.count(alt) || state.envArrays.count(alt)) {
                                key = alt;
                                break;
                            }
                        }
                    }
                    auto it = state.envSlots.find(key);
                    BVNodeId ev = (it != state.envSlots.end()) ? it->second : zero64_;
                    if (!inModuleInit_) heapTable_.noteInitRead(envPath(key));
                    if (auto kIt = state.envKinds.find(key); kIt != state.envKinds.end()) setKind(state, inst.result, kIt->second);
                    bool fromHeap = false;
                    if (!inModuleInit_) {
                        // What a callee (or a branch) left there, with its kind.
                        const std::string p = envPath(key);
                        if (auto hIt = state.heap.writes.find(p); hIt != state.heap.writes.end()) {
                            ev = hIt->second;
                            setKind(state, inst.result, state.heap.kindAt(heapTable_, p));
                            fromHeap = true;
                        }
                    }
                    state.values[inst.result] = ev;
                    state.heap.propagateEnvGet(key, inst.result);
                    if (state.envArrays.count(key)) state.arrayValues[inst.result] = state.envArrays[key];
                    if (state.envFuncRefs.count(key)) state.funcRefs[inst.result] = state.envFuncRefs[key];
                    if (state.envFuncEnvs.count(key)) state.funcEnvs[inst.result] = state.envFuncEnvs[key];
                    if (state.envGlobalRefs.count(key)) state.globalRefs[inst.result] = state.envGlobalRefs[key];
                    if (state.envUndef.count(key) && !fromHeap) state.undefValues.insert(inst.result);
                    if (std::string gotPath = state.heap.lookupObjPath(inst.result); !gotPath.empty()) {
                        for (const auto& [cv, cIdx] : state.ctorOf) {
                            if (state.heap.lookupObjPath(cv) == gotPath) {
                                state.ctorOf[inst.result] = cIdx;
                                break;
                            }
                        }
                    }
                    if (ev < ctx_.nodes().size() && ctx_.nodes()[ev].op == BVOp::Const &&
                        (ctx_.nodes()[ev].imm >> 48) == 0x00F0u) {
                        state.funcRefs[inst.result] = static_cast<uint32_t>(ctx_.nodes()[ev].imm & 0xFFFFFFFFu);
                        state.funcEnvs[inst.result] = static_cast<uint32_t>((ctx_.nodes()[ev].imm >> 32) & 0xFFFFu);
                    }
                    break;
                }
        default:
            return InstStep::NotHandled;
    }
    return InstStep::Continue;
}

}  // namespace bronze::check
