#include "opt/speculate/static_evidence.h"

#include <algorithm>
#include <unordered_map>
#include <utility>
#include <vector>

#include "abi/bronze_abi.h"
#include "il/il_op.h"
#include "opt/speculate/policy.h"

namespace bronze::opt::speculate {

void StaticEvidence::scanConstructorsAndReturns() {
    const size_t numFns = module_.functions.size();

    // 1. Identify functions that may act as constructors (class constructors,
    //    `new` targets, or functions whose `.prototype` is read/written) and
    //    exclude methods installed on prototypes or object literals.
    std::vector<uint8_t> mayBeConstructor(numFns, 0);
    std::vector<uint8_t> installedAsMethod(numFns, 0);
    for (size_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module_.functions[f];
        if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty()) continue;
        if ((fn.fnFlags & BRONZE_ABI_FN_FLAG_CLASS_CTOR) != 0) {
            mayBeConstructor[f] = 1;
        }
        std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
        std::vector<int32_t> depths;
        computeModEnvDepths(fn, fnEnvDepthToMod_[f], depths);
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.result != il::kNoValue && inst.result < defs.size()) {
                    defs[inst.result] = &inst;
                }
            }
        }
        auto resolveFn = [&](ValueId v) -> uint32_t {
            if (v >= defs.size() || defs[v] == nullptr) return kNoFunction;
            const il::Instruction* d = defs[v];
            if ((d->op == il::Op::CreateFunction || d->op == il::Op::FunctionRef) &&
                d->calleeIndex < numFns) {
                return d->calleeIndex;
            }
            if ((d->op == il::Op::EnvGet || d->op == il::Op::EnvGetTdz) && !d->operands.empty() &&
                d->operands[0] < depths.size() && depths[d->operands[0]] >= 0 &&
                depths[d->operands[0]] == static_cast<int32_t>(d->envDepth)) {
                auto it = envSlots_.find(d->envIndex);
                if (it != envSlots_.end() && !it->second.calleeConflict &&
                    it->second.callee < numFns) {
                    return it->second.callee;
                }
            }
            return kNoFunction;
        };
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op == il::Op::Construct && !inst.operands.empty()) {
                    const uint32_t c = resolveFn(inst.operands[0]);
                    if (c < numFns) mayBeConstructor[c] = 1;
                } else if ((inst.op == il::Op::PropGet || inst.op == il::Op::PropSet) &&
                           !inst.operands.empty() && inst.keyIndex < module_.keyConstants.size() &&
                           module_.keyConstants[inst.keyIndex] == "prototype") {
                    const uint32_t c = resolveFn(inst.operands[0]);
                    if (c < numFns) mayBeConstructor[c] = 1;
                } else if (inst.op == il::Op::MethodDef && inst.operands.size() >= 2) {
                    const uint32_t m = resolveFn(inst.operands[1]);
                    if (m < numFns) installedAsMethod[m] = 1;
                } else if (inst.op == il::Op::AccessorDef && inst.operands.size() >= 3) {
                    const uint32_t g = resolveFn(inst.operands[1]);
                    if (g < numFns) installedAsMethod[g] = 1;
                    const uint32_t s = resolveFn(inst.operands[2]);
                    if (s < numFns) installedAsMethod[s] = 1;
                } else if (inst.op == il::Op::PropSet && inst.operands.size() >= 2 &&
                           inst.operands[0] < defs.size() && defs[inst.operands[0]] != nullptr &&
                           defs[inst.operands[0]]->op == il::Op::PropGet &&
                           defs[inst.operands[0]]->keyIndex < module_.keyConstants.size() &&
                           module_.keyConstants[defs[inst.operands[0]]->keyIndex] == "prototype") {
                    const uint32_t m = resolveFn(inst.operands[1]);
                    if (m < numFns) installedAsMethod[m] = 1;
                }
            }
        }
    }

    for (size_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module_.functions[f];
        if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty()) continue;
        std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.result != il::kNoValue && inst.result < defs.size()) {
                    defs[inst.result] = &inst;
                }
            }
        }
        if (mayBeConstructor[f] &&
            (!installedAsMethod[f] || (fn.fnFlags & BRONZE_ABI_FN_FLAG_CLASS_CTOR) != 0)) {
            scanConstructorOwnSlots(fn, defs);
        }
        scanObjectCreateFactories(fn, defs);
    }
    buildStaticClasses(mayBeConstructor, installedAsMethod);

    for (auto& [keyIdx, pf] : propFacts_) {
        std::sort(pf.slotCounts.begin(), pf.slotCounts.end(), [](const auto& a, const auto& b) {
            if (a.second != b.second) return a.second > b.second;
            return a.first < b.first;
        });
    }

    // 2. Two-pass bottom-up return-view, return-class, return-numtag, and
    //    multi-return ObjectLiteral (1..8) analysis.
    fnReturnViewKind_.assign(numFns, kNoViewKind);
    fnReturnIsArray_.assign(numFns, 0);
    fnReturnIsString_.assign(numFns, 0);
    fnReturnClass_.assign(numFns, SmallClassSet{});
    fnReturnNumTag_.assign(numFns, TagUnknown);
    fnReturnCallee_.assign(numFns, kNoFunction);
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t f = 0; f < numFns; ++f) {
            const il::Function& fn = module_.functions[f];
            if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty() || fn.isGenerator ||
                fn.isCoroutineBody()) {
                continue;
            }
            const FunctionFacts facts = analyzeFunction(static_cast<uint32_t>(f));
            std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
            std::vector<ValueId> returns;
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if (inst.result != il::kNoValue && inst.result < defs.size()) {
                        defs[inst.result] = &inst;
                    }
                    if (inst.op == il::Op::Ret && inst.operands.size() == 1) {
                        returns.push_back(inst.operands[0]);
                    }
                }
            }
            if (returns.empty()) continue;

            int32_t uniformVk = kNoViewKind;
            bool ok = true;
            bool retAllArray = true;
            bool retAllString = true;
            SmallClassSet retClasses;
            bool retClassOk = true;
            uint8_t retNum = TagUnknown;
            bool retNumOk = !facts.hasBigInt;
            uint32_t retCallee = kNoFunction;
            bool retCalleeOk = true;
            for (ValueId rv : returns) {
                const int32_t vk = rv < facts.viewKind.size() ? facts.viewKind[rv] : kNoViewKind;
                if (vk < 0) {
                    ok = false;
                } else if (uniformVk == kNoViewKind) {
                    uniformVk = vk;
                } else if (uniformVk != vk) {
                    ok = false;
                }
                if (rv >= facts.isDenseArray.size() || !facts.isDenseArray[rv]) retAllArray = false;
                if (rv >= facts.isString.size() || !facts.isString[rv]) retAllString = false;
                const il::Instruction* rd = rv < defs.size() ? defs[rv] : nullptr;
                const bool isNullish =
                    rd != nullptr && (rd->op == il::Op::ConstNull || rd->op == il::Op::ConstUndefined);
                if (rv < facts.valClass.size() && facts.valClass[rv].usable()) {
                    retClasses.merge(facts.valClass[rv]);
                } else if (!isNullish) {
                    retClassOk = false;
                }
                const uint8_t vt = rv < facts.valTag.size() ? facts.valTag[rv] : static_cast<uint8_t>(TagUnknown);
                if (vt == TagProvenInt || vt == TagProvenDouble) {
                    if (retNum == TagUnknown) retNum = vt;
                    else if (retNum != vt) retNum = TagProvenDouble;
                } else {
                    retNumOk = false;
                }
                const uint32_t kc = rv < facts.knownCallee.size() ? facts.knownCallee[rv] : kNoFunction;
                if (kc < numFns) {
                    if (retCallee == kNoFunction) retCallee = kc;
                    else if (retCallee != kc) retCalleeOk = false;
                } else {
                    retCalleeOk = false;
                }
            }
            if (ok && uniformVk >= 0) fnReturnViewKind_[f] = uniformVk;
            if (retAllArray) fnReturnIsArray_[f] = 1;
            if (retAllString) fnReturnIsString_[f] = 1;
            if (retClassOk && retClasses.usable()) fnReturnClass_[f] = retClasses;
            if (retNumOk && (retNum == TagProvenInt || retNum == TagProvenDouble)) fnReturnNumTag_[f] = retNum;
            if (retCalleeOk && retCallee < numFns) fnReturnCallee_[f] = retCallee;

            // 1..8 agreeing ObjectLiteral returns (e.g. fflate `hTree` with 3 returns).
            if (returns.size() <= 8) {
                bool allObjLits = true;
                for (ValueId rv : returns) {
                    if (rv >= defs.size() || defs[rv] == nullptr || defs[rv]->op != il::Op::ObjectLiteral ||
                        defs[rv]->immI32 < 0 ||
                        static_cast<size_t>(defs[rv]->immI32) >= module_.objectLiterals.size()) {
                        allObjLits = false;
                        break;
                    }
                }
                if (allObjLits) {
                    std::unordered_map<uint32_t, int32_t> commonViews;
                    std::unordered_map<uint32_t, uint32_t> commonMethods;
                    for (size_t ri = 0; ri < returns.size(); ++ri) {
                        const il::Instruction& lit = *defs[returns[ri]];
                        const auto& keys = module_.objectLiterals[lit.immI32].keys;
                        std::unordered_map<uint32_t, int32_t> curViews;
                        std::unordered_map<uint32_t, uint32_t> curMethods;
                        for (size_t k = 0; k < keys.size() && k < lit.operands.size(); ++k) {
                            const ValueId fv = lit.operands[k];
                            if (fv < facts.viewKind.size() && facts.viewKind[fv] >= 0) {
                                curViews[keys[k]] = facts.viewKind[fv];
                            }
                            if (fv < facts.knownCallee.size() && facts.knownCallee[fv] < numFns) {
                                curMethods[keys[k]] = facts.knownCallee[fv];
                            }
                        }
                        if (ri == 0) {
                            commonViews = std::move(curViews);
                            commonMethods = std::move(curMethods);
                        } else {
                            for (auto it = commonViews.begin(); it != commonViews.end();) {
                                auto cit = curViews.find(it->first);
                                if (cit == curViews.end() || cit->second != it->second) it = commonViews.erase(it);
                                else ++it;
                            }
                            for (auto it = commonMethods.begin(); it != commonMethods.end();) {
                                auto cit = curMethods.find(it->first);
                                if (cit == curMethods.end() || cit->second != it->second) it = commonMethods.erase(it);
                                else ++it;
                            }
                        }
                    }
                    for (const auto& [ki, vk] : commonViews) {
                        fnReturnObjFieldViews_[(uint64_t{f} << 32) | ki] = vk;
                    }
                    for (const auto& [ki, cf] : commonMethods) {
                        fnReturnObjFieldMethods_[(uint64_t{f} << 32) | ki] = cf;
                    }
                }
            }
        }
    }

    // 3. Back-propagate discovered return views and static classes into module-env slots.
    for (size_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module_.functions[f];
        if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty()) continue;
        std::vector<int32_t> depths;
        computeModEnvDepths(fn, fnEnvDepthToMod_[f], depths);
        const FunctionFacts facts = analyzeFunction(static_cast<uint32_t>(f));
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op != il::Op::EnvSet || inst.operands.size() < 2) continue;
                if (inst.operands[0] >= depths.size() || depths[inst.operands[0]] < 0 ||
                    depths[inst.operands[0]] != static_cast<int32_t>(inst.envDepth)) {
                    continue;
                }
                auto it = envSlots_.find(inst.envIndex);
                if (it == envSlots_.end()) continue;
                const ValueId val = inst.operands[1];
                if (it->second.writes == 1 && it->second.viewKind < 0 &&
                    val < facts.viewKind.size() && facts.viewKind[val] >= 0) {
                    it->second.viewKind = facts.viewKind[val];
                    it->second.viewConflict = false;
                }
                if (val < facts.valClass.size() && facts.valClass[val].usable()) {
                    it->second.classSet.merge(facts.valClass[val]);
                }
            }
        }
    }
    // Re-populate constructor child-field classes now that module-env class sets
    // (e.g. `this._scale = defaultScale`) are known.
    populateClassChildFields();
}

void StaticEvidence::propagateCallArgFacts() {
    const size_t numFns = module_.functions.size();
    std::vector<uint8_t> scanCaller(numFns, 0);
    for (size_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module_.functions[f];
        if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty()) continue;
        if (eligible_[f] || (fn.descFlags & BRONZE_FN_DESC_TOPLEVEL) != 0 ||
            ctorToClass_.find(static_cast<uint32_t>(f)) != ctorToClass_.end()) {
            scanCaller[f] = 1;
        }
    }
    // Also scan every eligible function's transitive callers (up to 5 hops,
    // including closure-factory methods) so argument TypedArrays and closure
    // env bindings flow through multi-layer wrappers into inner kernels.
    for (int hop = 0; hop < 5; ++hop) {
        bool changed = false;
        for (size_t f = 0; f < numFns; ++f) {
            if (scanCaller[f]) continue;
            const il::Function& fn = module_.functions[f];
            if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty()) continue;
            std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
            std::vector<int32_t> depths;
            computeModEnvDepths(fn, fnEnvDepthToMod_[f], depths);
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if (inst.result != il::kNoValue && inst.result < defs.size()) defs[inst.result] = &inst;
                }
            }
            bool callsScanned = false;
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if (inst.op == il::Op::CreateFunction && inst.calleeIndex < numFns &&
                        scanCaller[inst.calleeIndex]) {
                        callsScanned = true;
                        break;
                    }
                    std::vector<uint32_t> targets;
                    uint32_t dummy = 0;
                    collectCallTargets(inst, defs, depths, targets, dummy);
                    for (uint32_t t : targets) {
                        if (t < numFns && scanCaller[t]) {
                            callsScanned = true;
                            break;
                        }
                    }
                    if (callsScanned) break;
                }
                if (callsScanned) break;
            }
            if (callsScanned) {
                scanCaller[f] = 1;
                changed = true;
            }
        }
        if (!changed) break;
    }

    struct PropNumRefine {
        uint32_t seenWrites = 0;
        uint8_t mask = 0;
        bool bad = false;
    };
    for (int round = 0; round < 5; ++round) {
        std::unordered_map<uint64_t, ArgFact> nextFacts;
        std::unordered_map<uint64_t, ClosureEnvSlotFact> nextClosureEnv;
        std::unordered_map<uint32_t, PropNumRefine> propRefine;
        for (size_t f = 0; f < numFns; ++f) {
            if (!scanCaller[f]) continue;
            const il::Function& fn = module_.functions[f];
            const FunctionFacts facts = analyzeFunction(static_cast<uint32_t>(f));
            // Collect property write numeric tags and refresh numeric return tags.
            uint8_t retNum = TagUnknown;
            bool retNumOk = !facts.hasBigInt;
            bool anyRet = false;
            auto tagOf = [&](ValueId v) -> uint8_t {
                return v < facts.valTag.size() ? facts.valTag[v] : static_cast<uint8_t>(TagUnknown);
            };
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if (inst.op == il::Op::PropSet && inst.operands.size() >= 2 &&
                        inst.keyIndex < module_.keyConstants.size()) {
                        auto pfit = propFacts_.find(inst.keyIndex);
                        if (pfit != propFacts_.end() && !pfit->second.sawKnownNonNum) {
                            PropNumRefine& pr = propRefine[inst.keyIndex];
                            ++pr.seenWrites;
                            const uint8_t vt = tagOf(inst.operands[1]);
                            if (vt == TagProvenInt) pr.mask |= kTagInt;
                            else if (vt == TagProvenDouble) pr.mask |= kTagDouble;
                            else pr.bad = true;
                        }
                    } else if (inst.op == il::Op::ObjectLiteral && inst.immI32 >= 0 &&
                               static_cast<size_t>(inst.immI32) < module_.objectLiterals.size()) {
                        const auto& keys = module_.objectLiterals[inst.immI32].keys;
                        for (size_t k = 0; k < keys.size() && k < inst.operands.size(); ++k) {
                            auto pfit = propFacts_.find(keys[k]);
                            if (pfit == propFacts_.end() || pfit->second.sawKnownNonNum) continue;
                            PropNumRefine& pr = propRefine[keys[k]];
                            ++pr.seenWrites;
                            const uint8_t vt = tagOf(inst.operands[k]);
                            if (vt == TagProvenInt) pr.mask |= kTagInt;
                            else if (vt == TagProvenDouble) pr.mask |= kTagDouble;
                            else pr.bad = true;
                        }
                    } else if (inst.op == il::Op::Ret && !inst.operands.empty() && retNumOk) {
                        anyRet = true;
                        const uint8_t vt = tagOf(inst.operands[0]);
                        if (vt == TagProvenInt || vt == TagProvenDouble) {
                            if (retNum == TagUnknown) retNum = vt;
                            else if (retNum != vt) retNum = TagProvenDouble;
                        } else {
                            retNumOk = false;
                        }
                    }
                }
            }
            if (anyRet && retNumOk && (retNum == TagProvenInt || retNum == TagProvenDouble) &&
                f < fnReturnNumTag_.size()) {
                fnReturnNumTag_[f] = retNum;
            }
            std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
            std::unordered_map<ValueId, SmallClassSet> localArrayElemClass;
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if (inst.result != il::kNoValue && inst.result < defs.size()) defs[inst.result] = &inst;
                    if (inst.op == il::Op::MethodCall && inst.operands.size() >= 2 &&
                        inst.keyIndex < module_.keyConstants.size() &&
                        module_.keyConstants[inst.keyIndex] == "push" &&
                        inst.operands[0] < facts.isDenseArray.size() && facts.isDenseArray[inst.operands[0]]) {
                        SmallClassSet& ec = localArrayElemClass[inst.operands[0]];
                        for (size_t a = 1; a < inst.operands.size(); ++a) {
                            const ValueId av = inst.operands[a];
                            if (av < facts.valClass.size() && facts.valClass[av].usable()) {
                                ec.merge(facts.valClass[av]);
                            } else {
                                ec.overflow = true;
                                ec.count = 0;
                            }
                        }
                    } else if (inst.op == il::Op::ElemSet && inst.operands.size() == 3 &&
                               inst.operands[0] < facts.isDenseArray.size() && facts.isDenseArray[inst.operands[0]]) {
                        SmallClassSet& ec = localArrayElemClass[inst.operands[0]];
                        const ValueId av = inst.operands[2];
                        if (av < facts.valClass.size() && facts.valClass[av].usable()) {
                            ec.merge(facts.valClass[av]);
                        } else {
                            ec.overflow = true;
                            ec.count = 0;
                        }
                    }
                }
            }
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& cInst : b.instructions) {
                    if (cInst.op != il::Op::CreateFunction || cInst.operands.empty() ||
                        cInst.calleeIndex >= numFns || !scanCaller[cInst.calleeIndex]) {
                        continue;
                    }
                    const uint32_t childFn = cInst.calleeIndex;
                    const ValueId envVal = cInst.operands[0];
                    if (envVal >= defs.size() || defs[envVal] == nullptr ||
                        defs[envVal]->op != il::Op::EnvCreate) {
                        continue;
                    }
                    for (const il::Block& sb : fn.blocks) {
                        for (const il::Instruction& inst : sb.instructions) {
                            if (inst.op != il::Op::EnvSet || inst.envDepth != 0 ||
                                inst.operands.size() < 2 || inst.operands[0] != envVal) {
                                continue;
                            }
                            const ValueId val = inst.operands[1];
                            const il::Instruction* vd = val < defs.size() ? defs[val] : nullptr;
                            if (vd != nullptr &&
                                (vd->op == il::Op::ConstUndefined || vd->op == il::Op::ConstNull)) {
                                continue;
                            }
                            const uint64_t ckey = (uint64_t{childFn} << 32) | inst.envIndex;
                            ClosureEnvSlotFact& cf = nextClosureEnv[ckey];
                            ++cf.binds;
                            const int32_t vk = val < facts.viewKind.size() ? facts.viewKind[val] : kNoViewKind;
                            if (vk >= 0) {
                                if (cf.viewKind == kNoViewKind && !cf.viewConflict) cf.viewKind = vk;
                                else if (cf.viewKind != vk) {
                                    cf.viewKind = kNoViewKind;
                                    cf.viewConflict = true;
                                }
                            } else {
                                cf.viewKind = kNoViewKind;
                                cf.viewConflict = true;
                            }
                            const bool isArr = val < facts.isDenseArray.size() && facts.isDenseArray[val] != 0;
                            if (isArr) {
                                if (!cf.arrayConflict) cf.isArray = true;
                                auto ecIt = localArrayElemClass.find(val);
                                if (ecIt != localArrayElemClass.end() && ecIt->second.usable()) {
                                    cf.elemClass.merge(ecIt->second);
                                } else {
                                    cf.elemClass.overflow = true;
                                    cf.elemClass.count = 0;
                                }
                            } else {
                                cf.isArray = false;
                                cf.arrayConflict = true;
                                cf.elemClass.overflow = true;
                                cf.elemClass.count = 0;
                            }
                            const uint8_t vt =
                                val < facts.valTag.size() ? facts.valTag[val] : static_cast<uint8_t>(TagUnknown);
                            if ((vt == TagProvenInt || vt == TagProvenDouble) && !cf.tagConflict) {
                                if (cf.valTag == TagUnknown) cf.valTag = vt;
                                else if (cf.valTag != vt) cf.valTag = TagProvenDouble;
                            } else {
                                cf.valTag = TagUnknown;
                                cf.tagConflict = true;
                            }
                            const uint32_t ck = val < facts.knownCallee.size() ? facts.knownCallee[val] : kNoFunction;
                            if (ck != kNoFunction) {
                                if (cf.callee == kNoFunction && !cf.calleeConflict) cf.callee = ck;
                                else if (cf.callee != ck) {
                                    cf.callee = kNoFunction;
                                    cf.calleeConflict = true;
                                }
                            } else {
                                cf.callee = kNoFunction;
                                cf.calleeConflict = true;
                            }
                        }
                    }
                }
            }
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    uint32_t callee = kNoFunction;
                    size_t firstArg = 0;
                    if (inst.op == il::Op::Call && inst.calleeIndex < numFns) {
                        callee = inst.calleeIndex;
                        firstArg = module_.functions[callee].firstSourceParam();
                    } else if (inst.op == il::Op::DynamicCall && inst.operands.size() >= 2 &&
                               inst.operands[0] < facts.knownCallee.size() &&
                               facts.knownCallee[inst.operands[0]] != kNoFunction) {
                        callee = facts.knownCallee[inst.operands[0]];
                        firstArg = 2;
                    } else if (inst.op == il::Op::Construct && !inst.operands.empty() &&
                               inst.operands[0] < facts.knownCallee.size() &&
                               facts.knownCallee[inst.operands[0]] != kNoFunction) {
                        callee = facts.knownCallee[inst.operands[0]];
                        firstArg = 1;
                    } else if (inst.op == il::Op::MethodCall && !inst.operands.empty()) {
                        const ValueId recv = inst.operands[0];
                        if (recv < facts.fromCall.size() && facts.fromCall[recv] < numFns) {
                            const uint64_t fkey = (uint64_t{facts.fromCall[recv]} << 32) | inst.keyIndex;
                            auto oit = fnReturnObjFieldMethods_.find(fkey);
                            if (oit != fnReturnObjFieldMethods_.end() && oit->second < numFns) {
                                callee = oit->second;
                                firstArg = 1;
                            }
                        }
                        if (callee == kNoFunction) {
                            auto mit = protoMethods_.find(inst.keyIndex);
                            if (mit != protoMethods_.end() && !mit->second.conflict &&
                                mit->second.callees.size() == 1) {
                                callee = mit->second.callees[0];
                                firstArg = 1;
                            } else {
                                continue;
                            }
                        }
                    } else {
                        continue;
                    }
                    if (callee >= numFns || !scanCaller[callee]) continue;
                    const il::Function& cf = module_.functions[callee];
                    const size_t dstBase = cf.firstSourceParam();
                    for (size_t a = firstArg; a < inst.operands.size(); ++a) {
                        const size_t pIdx = dstBase + (a - firstArg);
                        if (cf.blocks.empty() || pIdx >= cf.params.size()) break;
                        const ValueId arg = inst.operands[a];
                        // A self-recursive passthrough of parameter pIdx adds no new
                        // value beyond what external callers supply. On round 0,
                        // skip self-recursive edges so external caller facts seed
                        // the fixpoint before recursive bodies are evaluated.
                        if (callee == f && (round == 0 || arg == static_cast<ValueId>(pIdx))) continue;
                        const uint64_t key = (uint64_t{callee} << 32) | static_cast<uint32_t>(pIdx);
                        ArgFact& af = nextFacts[key];
                        ++af.calls;
                        const int32_t vk = arg < facts.viewKind.size() ? facts.viewKind[arg] : kNoViewKind;
                        if (vk >= 0) {
                            if (af.viewKind == kNoViewKind && !af.viewConflict) af.viewKind = vk;
                            else if (af.viewKind != vk) {
                                af.viewKind = kNoViewKind;
                                af.viewConflict = true;
                            }
                        } else {
                            af.viewKind = kNoViewKind;
                            af.viewConflict = true;
                        }
                        const bool arr = arg < facts.isDenseArray.size() && facts.isDenseArray[arg] != 0;
                        if (arr) {
                            if (!af.arrayConflict) af.isArray = true;
                        } else {
                            af.isArray = false;
                            af.arrayConflict = true;
                        }
                        const bool str = arg < facts.isString.size() && facts.isString[arg] != 0;
                        if (str) {
                            if (!af.stringConflict) af.isString = true;
                        } else {
                            af.isString = false;
                            af.stringConflict = true;
                        }
                        const bool argNonNum =
                            (arg < facts.valTag.size() && facts.valTag[arg] == TagNonNumeric) ||
                            (arg < facts.mayBeNonNumeric.size() && facts.mayBeNonNumeric[arg] != 0) ||
                            (arg < facts.types.size() &&
                             (facts.types[arg] == il::Type::Bool || facts.types[arg] == il::Type::Str));
                        if (argNonNum) af.sawNonNumeric = true;
                        const il::Instruction* ad = arg < defs.size() ? defs[arg] : nullptr;
                        const bool argNonView =
                            (arg < facts.mayBeNonView.size() && facts.mayBeNonView[arg] != 0) ||
                            (arg < facts.isString.size() && facts.isString[arg] != 0) ||
                            arr ||
                            (arg < facts.valTag.size() &&
                             (facts.valTag[arg] == TagProvenInt || facts.valTag[arg] == TagProvenDouble)) ||
                            (arg < facts.types.size() &&
                             (facts.types[arg] == il::Type::Str || facts.types[arg] == il::Type::Bool)) ||
                            (ad != nullptr &&
                             (ad->op == il::Op::ObjectLiteral || ad->op == il::Op::CreateObject ||
                              ad->op == il::Op::CreateThis || ad->op == il::Op::CreateFunction ||
                              ad->op == il::Op::FunctionRef || ad->op == il::Op::ConstBool));
                        if (argNonView) af.sawNonView = true;
                        if (arg < facts.valClass.size() && facts.valClass[arg].usable()) {
                            af.classSet.merge(facts.valClass[arg]);
                        }
                        const uint8_t avt =
                            arg < facts.valTag.size() ? facts.valTag[arg] : static_cast<uint8_t>(TagUnknown);
                        if (callee == f && avt == TagUnknown && !argNonNum) {
                            // Defer self-recursive unknown args until external caller facts settle.
                        } else if ((avt == TagProvenInt || avt == TagProvenDouble) && !af.numTagConflict) {
                            if (af.numTag == TagUnknown) af.numTag = avt;
                            else if (af.numTag != avt) af.numTag = TagProvenDouble;
                        } else {
                            af.numTag = TagUnknown;
                            af.numTagConflict = true;
                        }
                    }
                }
            }
        }
        for (const auto& [keyIdx, pr] : propRefine) {
            auto pfit = propFacts_.find(keyIdx);
            if (pfit == propFacts_.end() || pfit->second.sawKnownNonNum) continue;
            if (!pr.bad && pr.mask != 0 && pr.seenWrites == pfit->second.writes) {
                pfit->second.numTagMask = pr.mask;
                pfit->second.nonNum = false;
            }
        }
        paramFacts_ = std::move(nextFacts);
        closureEnvFacts_ = std::move(nextClosureEnv);
    }
}

void StaticEvidence::buildUniqueKeyOwners() {
    uniqueKeyOwner_.clear();
    for (size_t i = 0; i < staticClasses_.size(); ++i) {
        const StaticClass& sc = staticClasses_[i];
        for (const auto& [k, s] : sc.fieldSlots) {
            auto [it, inserted] = uniqueKeyOwner_.emplace(k, std::pair<StaticClassId, int32_t>{
                                                                 static_cast<StaticClassId>(i), s});
            if (!inserted) it->second.first = kNoStaticClass;
        }
    }
    for (const auto& lit : module_.objectLiterals) {
        for (uint32_t k : lit.keys) {
            if (auto it = uniqueKeyOwner_.find(k); it != uniqueKeyOwner_.end()) {
                it->second.first = kNoStaticClass;
            }
        }
    }
}

StaticEvidence::StaticClassId StaticEvidence::uniqueClosedClassForKey(uint32_t keyIndex, int32_t slot) const {
    auto it = uniqueKeyOwner_.find(keyIndex);
    if (it == uniqueKeyOwner_.end() || it->second.first == kNoStaticClass || it->second.second != slot) {
        return kNoStaticClass;
    }
    return it->second.first;
}

std::optional<SitePlan> StaticEvidence::planPropSlot(const il::Instruction& inst, const FunctionFacts& facts,
                                                     bool write, BlockId block, uint32_t index) const {
    if (compactForJit_ && facts.blockCount > 96) return std::nullopt;
    const bool allowCalledInLoop = !compactForJit_ && facts.calledInLoop;
    if (!facts.allowAnyBlock && !facts.isHelper && !allowCalledInLoop &&
        (block >= facts.inLoop.size() || !facts.inLoop[block])) {
        return std::nullopt;
    }
    if (inst.keyIndex >= module_.keyConstants.size()) return std::nullopt;
    if (write) {
        const int32_t mode = il::writeMode(inst);
        if (mode != il::kWriteSloppy && mode != il::kWriteStrict) return std::nullopt;
        if (inst.operands.size() != 2 || inst.operands[0] >= facts.types.size() ||
            inst.operands[1] >= facts.types.size() || facts.types[inst.operands[0]] != il::Type::Dynamic ||
            facts.types[inst.operands[1]] != il::Type::Dynamic) {
            return std::nullopt;
        }
    } else if (inst.operands.size() != 1 || inst.type != il::Type::Dynamic ||
               inst.operands[0] >= facts.types.size() || facts.types[inst.operands[0]] != il::Type::Dynamic) {
        return std::nullopt;
    }
    if (auto clsPlan = planPropFromClass(inst, facts, write, block, index)) return clsPlan;
    auto it = propFacts_.find(inst.keyIndex);
    const bool hasKnownClass = !inst.operands.empty() && inst.operands[0] < facts.valClass.size() &&
                               facts.valClass[inst.operands[0]].usable();
    const bool hasGlobalAccessor = !hasKnownClass && (write ? protoSetters_ : protoGetters_).count(inst.keyIndex) != 0;
    if (it == propFacts_.end() || it->second.slotConflict || it->second.protoOrAccessor ||
        it->second.slotCounts.empty() || it->second.slotCounts.size() > 6 || hasGlobalAccessor) {
        if (!compactForJit_ && !hasKnownClass && (it == propFacts_.end() || it->second.slotCounts.empty())) {
            const auto& tbl = write ? protoSetters_ : protoGetters_;
            auto ait = tbl.find(inst.keyIndex);
            if (ait != tbl.end() && !ait->second.conflict && !ait->second.callees.empty() &&
                ait->second.callees.size() <= kMaxChainShapes) {
                std::vector<uint32_t> targets;
                const size_t argc = write ? 1u : 0u;
                for (uint32_t t : ait->second.callees) {
                    if (t >= module_.functions.size()) { targets.clear(); break; }
                    const il::Function& cfn = module_.functions[t];
                    uint32_t insts = 0;
                    for (const il::Block& blk : cfn.blocks) insts += static_cast<uint32_t>(blk.instructions.size());
                    if (!functionMaySpeculate(cfn) || (insts > 64u && !isEligible(t)) ||
                        !directCallFits(module_, cfn, argc)) {
                        targets.clear();
                        break;
                    }
                    targets.push_back(t);
                }
                if (!targets.empty()) {
                    SitePlan plan;
                    plan.kind = write ? SiteKind::MemberSet : SiteKind::MemberGet;
                    plan.block = block;
                    plan.index = index;
                    plan.callees = std::move(targets);
                    plan.calleesOpen = true;
                    padOpenMemberCells(plan);
                    return plan;
                }
            }
        }
        return std::nullopt;
    }
    if (write && !inst.operands.empty() && isCtorThisWrite(facts.fnIndex, inst.operands[0])) return std::nullopt;
    SitePlan plan;
    plan.kind = write ? SiteKind::PropSlotWrite : SiteKind::PropSlotRead;
    plan.block = block;
    plan.index = index;
    const int32_t maxStaticSlot = compactForJit_
                                      ? static_cast<int32_t>(BRONZE_ABI_OBJ_OVERFLOW_SLOT) + 8
                                      : static_cast<int32_t>(BRONZE_ABI_SLOTKEY_MIN_SLOTS);
    std::vector<std::pair<int32_t, uint32_t>> ranked(it->second.slotCounts.begin(), it->second.slotCounts.end());
    std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    if (ranked.size() > 2) {
        uint64_t total = 0;
        for (const auto& [_, c] : ranked) total += c;
        if (total == 0 || (static_cast<uint64_t>(ranked[0].second) + ranked[1].second) * 4 < total * 3) return std::nullopt;
        ranked.resize(2);
    }
    const bool readAsNumber = !write && !it->second.nonNum && !it->second.sawKnownNonNum &&
                              inst.keyIndex < module_.keyConstants.size() &&
                              numberKeys_.count(module_.keyConstants[inst.keyIndex]) != 0;
    if (ranked.size() == 1 && it->second.slotCounts.size() == 1 && ranked[0].first >= 0 && ranked[0].first < maxStaticSlot) {
        const StaticClassId ucid = uniqueClosedClassForKey(inst.keyIndex, ranked[0].first);
        if (ucid != kNoStaticClass && facts.fnIndex != staticClasses_[ucid].ctorFn) {
            if (const std::string shapeKey = closedShapeName(ucid); !shapeKey.empty()) {
                plan.kind = write ? SiteKind::PropWrite : SiteKind::PropRead;
                plan.shapes.push_back(ShapeSlot{shapeKey, ranked[0].first,
                                                readAsNumber && ranked[0].first < BRONZE_ABI_SHAPE_DOUBLE_SLOT_LIMIT});
                return plan;
            }
        }
    }
    for (const auto& [slot, count] : ranked) {
        (void)count;
        if (slot < 0 || slot >= maxStaticSlot) return std::nullopt;
        plan.shapes.push_back(ShapeSlot{std::string(), slot, readAsNumber && slot < BRONZE_ABI_SHAPE_DOUBLE_SLOT_LIMIT});
    }
    return plan.shapes.empty() ? std::nullopt : std::optional<SitePlan>(std::move(plan));
}

bool StaticEvidence::isCtorThisWrite(uint32_t fnIndex, ValueId recv) const {
    if (fnIndex >= module_.functions.size() || ctorToClass_.count(fnIndex) == 0) return false;
    const il::Function& fn = module_.functions[fnIndex];
    return fn.needsThis && recv == static_cast<ValueId>(fn.needsEnv);
}

void StaticEvidence::padOpenMemberCells(SitePlan& plan) const {
    if (compactForJit_ || !plan.calleesOpen || plan.callees.empty() || plan.callees.size() >= kMaxChainShapes) return;
    const size_t baseCount = plan.callees.size();
    for (size_t i = 0; plan.callees.size() < kMaxChainShapes; ++i) {
        plan.callees.push_back(plan.callees[i % baseCount]);
        ++plan.spareMemberCells;
    }
}

std::string StaticEvidence::closedShapeName(StaticClassId cid) const {
    if (cid >= staticClasses_.size()) return {};
    const StaticClass& sc = staticClasses_[cid];
    if (!sc.closedShape || sc.protoName.empty() || sc.orderedKeys.empty()) return {};
    std::string out = sc.protoName;
    if (sc.inlineCap != BRONZE_ABI_OBJ_INLINE_SLOTS) out += "#" + std::to_string(sc.inlineCap);
    out += "{";
    for (size_t i = 0; i < sc.orderedKeys.size(); ++i) {
        if (i != 0) out += ",";
        const uint32_t ki = sc.orderedKeys[i];
        const std::string& kName = module_.keyConstants[ki];
        const int32_t slot = i < sc.inlineCap ? static_cast<int32_t>(i)
                                              : static_cast<int32_t>(BRONZE_ABI_OBJ_OVERFLOW_SLOT + (i - sc.inlineCap));
        const bool eligibleDouble = slot < BRONZE_ABI_SHAPE_DOUBLE_SLOT_LIMIT && numberKeys_.count(kName) != 0;
        if (eligibleDouble) {
            auto pfit = propFacts_.find(ki);
            if (pfit == propFacts_.end() || pfit->second.nonNum || pfit->second.sawKnownNonNum ||
                pfit->second.numTagMask == 0) {
                return {};
            }
            out += "%";
        }
        out += kName;
    }
    out += "}";
    return out;
}

std::unordered_map<uint32_t, uint32_t> StaticEvidence::resolveCjsEnvCtors() const {
    const size_t numFns = module_.functions.size();
    std::unordered_map<uint32_t, uint32_t> cjsEnvExport;
    std::unordered_map<uint32_t, uint32_t> cjsParamExport;
    std::unordered_map<uint32_t, uint32_t> cjsReturnCtor;
    std::unordered_map<uint32_t, uint32_t> envResolvedCtor;
    std::vector<uint8_t> passthroughArg0(numFns, 0);

    auto resolveFnIn = [&](ValueId v, const std::vector<const il::Instruction*>& defs,
                           const std::vector<int32_t>& depths) -> uint32_t {
        if (v >= defs.size() || defs[v] == nullptr) return kNoFunction;
        const il::Instruction* d = defs[v];
        if ((d->op == il::Op::CreateFunction || d->op == il::Op::FunctionRef) && d->calleeIndex < numFns) {
            return d->calleeIndex;
        }
        if (d->op == il::Op::Call) {
            if (auto rit = cjsReturnCtor.find(d->calleeIndex); rit != cjsReturnCtor.end()) return rit->second;
        }
        if ((d->op == il::Op::EnvGet || d->op == il::Op::EnvGetTdz) && !d->operands.empty() &&
            d->operands[0] < depths.size() && depths[d->operands[0]] >= 0 &&
            depths[d->operands[0]] == static_cast<int32_t>(d->envDepth)) {
            auto it = envSlots_.find(d->envIndex);
            if (it != envSlots_.end() && !it->second.calleeConflict && it->second.callee < numFns) {
                return it->second.callee;
            }
            if (auto eit = envResolvedCtor.find(d->envIndex); eit != envResolvedCtor.end()) return eit->second;
        }
        return kNoFunction;
    };

    for (uint32_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module_.functions[f];
        if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty()) continue;
        std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
        std::vector<int32_t> depths;
        computeModEnvDepths(fn, fnEnvDepthToMod_[f], depths);
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.result != il::kNoValue && inst.result < defs.size()) defs[inst.result] = &inst;
            }
        }
        const ValueId arg0 = static_cast<ValueId>(fn.firstSourceParam());
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op == il::Op::PropSet && inst.operands.size() >= 2 &&
                    inst.keyIndex < module_.keyConstants.size() &&
                    module_.keyConstants[inst.keyIndex] == "exports") {
                    const uint32_t exFn = resolveFnIn(inst.operands[1], defs, depths);
                    if (exFn >= numFns) continue;
                    if (arg0 < fn.params.size() && inst.operands[0] == arg0) {
                        cjsParamExport[f] = exFn;
                    } else if (inst.operands[0] < defs.size() && defs[inst.operands[0]] &&
                               (defs[inst.operands[0]]->op == il::Op::EnvGet ||
                                defs[inst.operands[0]]->op == il::Op::EnvGetTdz) &&
                               !defs[inst.operands[0]]->operands.empty() &&
                               defs[inst.operands[0]]->operands[0] < depths.size() &&
                               depths[defs[inst.operands[0]]->operands[0]] ==
                                   static_cast<int32_t>(defs[inst.operands[0]]->envDepth)) {
                        cjsEnvExport[defs[inst.operands[0]]->envIndex] = exFn;
                    }
                } else if (inst.op == il::Op::Ret && inst.operands.size() == 1 && arg0 < fn.params.size() &&
                           fn.blocks.size() <= 16) {
                    const ValueId rv = inst.operands[0];
                    if (rv == arg0) {
                        passthroughArg0[f] = 1;
                    } else {
                        for (const il::Block& pb : fn.blocks) {
                            for (const il::Instruction& ti : pb.instructions) {
                                for (const auto& t : {ti.target, ti.elseTarget}) {
                                    if (t.block >= fn.blocks.size()) continue;
                                    const auto& params = fn.blocks[t.block].params;
                                    for (size_t pi = 0; pi < params.size() && pi < t.args.size(); ++pi) {
                                        if (params[pi].id == rv && t.args[pi] == arg0) passthroughArg0[f] = 1;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t f = 0; f < numFns; ++f) {
            const il::Function& fn = module_.functions[f];
            if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty()) continue;
            std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
            std::vector<int32_t> depths;
            computeModEnvDepths(fn, fnEnvDepthToMod_[f], depths);
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if (inst.result != il::kNoValue && inst.result < defs.size()) defs[inst.result] = &inst;
                }
            }
            auto modEnvOf = [&](ValueId v) -> int64_t {
                if (v >= defs.size() || !defs[v]) return -1;
                const il::Instruction* d = defs[v];
                if ((d->op == il::Op::EnvGet || d->op == il::Op::EnvGetTdz) && !d->operands.empty() &&
                    d->operands[0] < depths.size() && depths[d->operands[0]] >= 0 &&
                    depths[d->operands[0]] == static_cast<int32_t>(d->envDepth)) {
                    return static_cast<int64_t>(d->envIndex);
                }
                return -1;
            };
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if ((inst.op == il::Op::Call || inst.op == il::Op::DynamicCall) && !inst.operands.empty()) {
                        const uint32_t cal = inst.op == il::Op::Call ? inst.calleeIndex : resolveFnIn(inst.operands[0], defs, depths);
                        const size_t a0 = inst.op == il::Op::Call ? (cal < numFns ? module_.functions[cal].firstSourceParam() : 99) : 2;
                        if (auto pit = cjsParamExport.find(cal); pit != cjsParamExport.end() && a0 < inst.operands.size()) {
                            if (const int64_t me = modEnvOf(inst.operands[a0]); me >= 0) cjsEnvExport[static_cast<uint32_t>(me)] = pit->second;
                        }
                    } else if (inst.op == il::Op::Ret && inst.operands.size() == 1 && inst.operands[0] < defs.size() &&
                               defs[inst.operands[0]] && defs[inst.operands[0]]->op == il::Op::PropGet &&
                               defs[inst.operands[0]]->keyIndex < module_.keyConstants.size() &&
                               module_.keyConstants[defs[inst.operands[0]]->keyIndex] == "exports" &&
                               !defs[inst.operands[0]]->operands.empty()) {
                        if (const int64_t me = modEnvOf(defs[inst.operands[0]]->operands[0]); me >= 0) {
                            if (auto eit = cjsEnvExport.find(static_cast<uint32_t>(me)); eit != cjsEnvExport.end()) {
                                cjsReturnCtor[f] = eit->second;
                            }
                        }
                    } else if (inst.op == il::Op::EnvSet && inst.operands.size() >= 2 &&
                               inst.operands[0] < depths.size() && depths[inst.operands[0]] >= 0 &&
                               depths[inst.operands[0]] == static_cast<int32_t>(inst.envDepth)) {
                        const ValueId val = inst.operands[1];
                        if (val < defs.size() && defs[val] &&
                            (defs[val]->op == il::Op::Call || defs[val]->op == il::Op::DynamicCall)) {
                            const il::Instruction* cd = defs[val];
                            const uint32_t cal = cd->op == il::Op::Call ? cd->calleeIndex : resolveFnIn(cd->operands[0], defs, depths);
                            if (auto rit = cjsReturnCtor.find(cal); rit != cjsReturnCtor.end()) {
                                envResolvedCtor[inst.envIndex] = rit->second;
                            } else if (cal < numFns && passthroughArg0[cal]) {
                                const size_t a0 = cd->op == il::Op::Call ? module_.functions[cal].firstSourceParam() : 2;
                                if (a0 < cd->operands.size()) {
                                    if (const uint32_t inner = resolveFnIn(cd->operands[a0], defs, depths); inner < numFns) {
                                        envResolvedCtor[inst.envIndex] = inner;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    return envResolvedCtor;
}

void StaticEvidence::buildUniqueProtoNameClasses() {
    protoNameUniqueClass_.clear();
    for (StaticClassId cid = 0; cid < staticClasses_.size(); ++cid) {
        if (staticClasses_[cid].ctorFn >= module_.functions.size()) continue;
        const std::string& pname = staticClasses_[cid].protoName;
        if (pname.empty()) continue;
        auto [it, fresh] = protoNameUniqueClass_.emplace(pname, cid);
        if (!fresh) it->second = kNoStaticClass;
    }
}

}  // namespace bronze::opt::speculate
