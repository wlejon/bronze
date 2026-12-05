#include "opt/redundancy/location.h"

#include <algorithm>
#include <functional>
#include <unordered_map>
#include <vector>

namespace bronze::opt::redundancy {

namespace {

using il::Op;

bool isFreshAllocationSource(const il::Instruction* def, const std::vector<uint8_t>& freshReturns,
                             const std::vector<uint32_t>& canonical) {
    if (def == nullptr) return false;
    if (isAllocation(def->op)) return true;
    return def->op == Op::Call && def->calleeIndex < canonical.size() &&
           freshReturns[canonical[def->calleeIndex]] != 0;
}

bool isBoxStrLiteral(const il::Instruction* def) {
    return def != nullptr && def->op == Op::Box && def->boxType == il::Type::Str && def->operands.empty();
}

bool isIdentityOnlySource(const il::Instruction* def, const std::vector<uint8_t>& freshReturns,
                          const std::vector<uint32_t>& canonical) {
    if (def == nullptr) return false;
    switch (def->op) {
        case Op::ConstUndefined:
        case Op::ConstNull:
        case Op::ConstBool:
        case Op::CreateFunction:
            return true;
        default:
            return isFreshAllocationSource(def, freshReturns, canonical);
    }
}

bool valueEscapesInFunction(const il::Function& fn, ValueId v) {
    for (const il::Block& block : fn.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            if (inst.op != Op::Ret && inst.op != Op::ResumePoint) {
                for (size_t i = 0; i < inst.operands.size(); ++i) {
                    if (inst.operands[i] == v && !nonCapturingUse(inst, i)) return true;
                }
            }
            for (ValueId a : inst.target.args) {
                if (a == v) return true;
            }
            for (ValueId a : inst.elseTarget.args) {
                if (a == v) return true;
            }
        }
    }
    return false;
}

}  // namespace

ModuleAliasInfo::ModuleAliasInfo(const il::Module& module) {
    const size_t numFns = module.functions.size();
    canonical_.resize(numFns);
    for (size_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module.functions[f];
        canonical_[f] = (fn.isSpeculated() && fn.speculatedFrom < numFns)
                            ? fn.speculatedFrom
                            : static_cast<uint32_t>(f);
    }

    // Pass 1: functions that always return a non-escaping fresh allocation.
    freshReturns_.assign(numFns, 0);
    std::vector<int32_t> freshLitIdx(numFns, -1);
    for (int round = 0; round < 3; ++round) {
        bool changed = false;
        for (size_t f = 0; f < numFns; ++f) {
            if (freshReturns_[f]) continue;
            const il::Function& fn = module.functions[f];
            if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty() || fn.isGenerator ||
                fn.isCoroutineBody()) {
                continue;
            }
            std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
            std::vector<ValueId> returns;
            bool ok = true;
            for (const il::Block& block : fn.blocks) {
                for (const il::Instruction& inst : block.instructions) {
                    if (inst.result != kNoValue && inst.result < defs.size()) {
                        defs[inst.result] = &inst;
                    }
                    if (inst.op == Op::Ret) {
                        if (inst.operands.size() != 1) {
                            ok = false;
                            break;
                        }
                        returns.push_back(inst.operands[0]);
                    }
                }
                if (!ok) break;
            }
            if (!ok || returns.empty()) continue;
            for (ValueId v : returns) {
                if (v >= defs.size() || !isFreshAllocationSource(defs[v], freshReturns_, canonical_) ||
                    valueEscapesInFunction(fn, v)) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                freshReturns_[f] = 1;
                if (returns.size() == 1) {
                    const il::Instruction* rd = defs[returns[0]];
                    if (rd != nullptr && rd->op == Op::ObjectLiteral && rd->immI32 >= 0 &&
                        static_cast<size_t>(rd->immI32) < module.objectLiterals.size()) {
                        freshLitIdx[f] = rd->immI32;
                    }
                }
                changed = true;
            }
        }
        if (!changed) break;
    }

    // Pass 2: module-scope env slots written once with a single-use fresh alloc,
    // or only ever written with interned string literals / identity-only values.
    size_t moduleEnvSetCount = 0;
    size_t modFnIdx = numFns;
    for (size_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module.functions[f];
        if (fn.isExternal || fn.isSpeculated()) continue;
        for (const il::Block& block : fn.blocks) {
            for (const il::Instruction& inst : block.instructions) {
                if (inst.op == Op::ModuleEnvSet) {
                    ++moduleEnvSetCount;
                    modFnIdx = f;
                }
            }
        }
    }
    if (moduleEnvSetCount != 1) return;

    struct SlotTrack {
        uint32_t writes = 0;
        int32_t litIdx = -1;
        uint8_t disq = 0, singleFresh = 0, hasStr = 0, strBadMod = 0, strDepthBad = 0;
        uint8_t hasId = 0, idBadMod = 0, idDepthBad = 0;
    };
    std::vector<SlotTrack> slots;

    auto scanModEnv = [&](size_t f, const il::Function& fn, std::vector<uint8_t>& isModEnv,
                          std::vector<const il::Instruction*>& defs, std::vector<uint32_t>* useCount,
                          std::vector<int32_t>& envDepthToMod) {
        const size_t n = fn.valueCount;
        isModEnv.assign(n, 0);
        defs.assign(n, nullptr);
        if (useCount) useCount->assign(n, 0);
        for (const il::Block& block : fn.blocks) {
            for (const il::Instruction& inst : block.instructions) {
                if (inst.result != kNoValue && inst.result < n) {
                    defs[inst.result] = &inst;
                    if (inst.op == Op::ModuleEnvGet) isModEnv[inst.result] = 1;
                }
                if (inst.op == Op::ModuleEnvSet && !inst.operands.empty() && inst.operands[0] < n)
                    isModEnv[inst.operands[0]] = 1;
                if (useCount) {
                    if (inst.op != Op::ResumePoint)
                        for (ValueId v : inst.operands) if (v < n) ++(*useCount)[v];
                    for (ValueId v : inst.target.args) if (v < n) ++(*useCount)[v];
                    for (ValueId v : inst.elseTarget.args) if (v < n) ++(*useCount)[v];
                }
            }
        }
        envDepthToMod.clear();
        if (f != modFnIdx) return;
        envDepthToMod.assign(n, -1);
        for (size_t v = 0; v < n; ++v) if (isModEnv[v]) envDepthToMod[v] = 0;
        for (int round = 0; round < 8; ++round) {
            bool changed = false;
            for (const il::Block& block : fn.blocks) {
                for (const il::Instruction& inst : block.instructions) {
                    if (inst.op != Op::EnvCreate || inst.result == kNoValue || inst.result >= n ||
                        inst.operands.empty() || inst.operands[0] >= n || envDepthToMod[inst.operands[0]] < 0) continue;
                    const int32_t nd = envDepthToMod[inst.operands[0]] + 1;
                    if (envDepthToMod[inst.result] != nd) { envDepthToMod[inst.result] = nd; changed = true; }
                }
            }
            if (!changed) break;
        }
    };
    enum class EnvScope : uint8_t { Mod, Local, Unknown };
    auto classifyEnv = [&](size_t f, ValueId base, uint32_t depth, size_t n,
                           const std::vector<uint8_t>& isModEnv,
                           const std::vector<const il::Instruction*>& defs,
                           const std::vector<int32_t>& envDepthToMod) -> EnvScope {
        if (f == modFnIdx) {
            const int32_t d = base < n ? envDepthToMod[base] : -1;
            if (d < 0) return EnvScope::Unknown;
            return static_cast<uint32_t>(d) == depth ? EnvScope::Mod : EnvScope::Local;
        }
        if (depth == 0 && base < n && isModEnv[base]) return EnvScope::Mod;
        if (depth == 0 && base < n && defs[base] != nullptr && defs[base]->op == Op::EnvCreate) return EnvScope::Local;
        return EnvScope::Unknown;
    };

    for (size_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module.functions[f];
        if (fn.isExternal || fn.isSpeculated()) continue;
        const size_t n = fn.valueCount;
        std::vector<uint8_t> isModEnv;
        std::vector<const il::Instruction*> defs;
        std::vector<uint32_t> useCount;
        std::vector<int32_t> envDepthToMod;
        scanModEnv(f, fn, isModEnv, defs, &useCount, envDepthToMod);

        for (const il::Block& block : fn.blocks) {
            for (const il::Instruction& inst : block.instructions) {
                if (inst.op != Op::EnvSet && inst.op != Op::EnvInitTdz) continue;
                if (inst.envIndex >= slots.size()) slots.resize(inst.envIndex + 1);
                SlotTrack& st = slots[inst.envIndex];
                if (inst.op == Op::EnvSet) {
                    const il::Instruction* vd =
                        (inst.operands.size() >= 2 && inst.operands[1] < n) ? defs[inst.operands[1]] : nullptr;
                    const bool isUndef = vd != nullptr && vd->op == Op::ConstUndefined;
                    const bool isStr = isBoxStrLiteral(vd);
                    const bool isId = isIdentityOnlySource(vd, freshReturns_, canonical_);
                    const ValueId base = !inst.operands.empty() ? inst.operands[0] : kNoValue;
                    const EnvScope sc = classifyEnv(f, base, inst.envDepth, n, isModEnv, defs, envDepthToMod);
                    if (sc == EnvScope::Mod) {
                        if (isStr) st.hasStr = 1; else if (!isUndef) st.strBadMod = 1;
                        if (isId) st.hasId = 1; else st.idBadMod = 1;
                    } else if (sc == EnvScope::Unknown) {
                        if (f == modFnIdx) {
                            if (!isStr && !isUndef) st.strBadMod = 1;
                            if (!isId) st.idBadMod = 1;
                        } else {
                            if (!isStr && !isUndef) st.strDepthBad = 1;
                            if (!isId) st.idDepthBad = 1;
                        }
                    }
                }
                if (inst.envDepth > 0) { st.disq = 1; continue; }
                if (inst.operands.size() < 2 || inst.operands[0] >= n || !isModEnv[inst.operands[0]]) continue;
                const ValueId val = inst.operands[1];
                if (val < n && defs[val] != nullptr && defs[val]->op == Op::ConstUndefined) continue;
                if (++st.writes > 1) { st.disq = 1; continue; }
                if (val < n && useCount[val] == 1 && isFreshAllocationSource(defs[val], freshReturns_, canonical_)) {
                    st.singleFresh = 1;
                    const il::Instruction* vd = defs[val];
                    if (vd->op == Op::ObjectLiteral && vd->immI32 >= 0 &&
                        static_cast<size_t>(vd->immI32) < module.objectLiterals.size()) {
                        st.litIdx = vd->immI32;
                    } else if (vd->op == Op::Call && vd->calleeIndex < numFns) {
                        st.litIdx = freshLitIdx[canonical_[vd->calleeIndex]];
                    }
                } else {
                    st.disq = 1;
                }
            }
        }
    }

    const size_t numSlots = slots.size();
    distinctSlots_.assign(numSlots, 0);
    strModSlots_.assign(numSlots, 0);
    idModSlots_.assign(numSlots, 0);
    strDepthBad_.assign(numSlots, 0);
    idDepthBad_.assign(numSlots, 0);
    bool anyDistinct = false;
    for (size_t i = 0; i < numSlots; ++i) {
        if (slots[i].writes == 1 && slots[i].singleFresh && !slots[i].disq) {
            distinctSlots_[i] = 1;
            anyDistinct = true;
        }
        if (slots[i].hasStr && !slots[i].strBadMod) strModSlots_[i] = 1;
        if (slots[i].hasId && !slots[i].idBadMod) idModSlots_[i] = 1;
        strDepthBad_[i] = slots[i].strDepthBad;
        idDepthBad_[i] = slots[i].idDepthBad;
    }
    if (!anyDistinct) return;

    // Pass 3: distinct module-env fresh objects that never escape into any heap
    // slot/element across the module (so no SlotLoad/ElemLoad can ever alias them).
    auto hasKey = [](const std::vector<uint32_t>& ks, uint32_t k) {
        return std::find(ks.begin(), ks.end(), k) != ks.end();
    };
    std::vector<std::vector<uint8_t>> paramSafe(numFns), paramFlowsRet(numFns);
    std::vector<std::vector<std::vector<uint32_t>>> paramKeys(numFns);
    for (size_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module.functions[f];
        if (fn.isExternal || fn.blocks.empty() || fn.isGenerator || fn.isCoroutineBody() || fn.needsArguments ||
            fn.hasRestParam || fn.params.size() > 8 || fn.valueCount > 512) continue;
        paramSafe[f].assign(fn.params.size(), 1);
        paramFlowsRet[f].assign(fn.params.size(), 0);
        paramKeys[f].resize(fn.params.size());
    }
    auto checkTainted = [&](const il::Function& fn, std::vector<uint8_t>& taint, bool allowRet, bool& flowsRet,
                            const std::function<bool(uint32_t)>& acceptKey) -> bool {
        const size_t n = taint.size();
        auto propTarget = [&](const il::BlockTarget& t, bool& ch) {
            if (t.block >= fn.blocks.size()) return;
            const auto& ps = fn.blocks[t.block].params;
            for (size_t k = 0; k < t.args.size() && k < ps.size(); ++k) {
                if (t.args[k] < n && taint[t.args[k]] && ps[k].id < n && !taint[ps[k].id]) {
                    taint[ps[k].id] = 1;
                    ch = true;
                }
            }
        };
        for (bool ch = true; ch;) {
            ch = false;
            for (const il::Block& block : fn.blocks) {
                for (const il::Instruction& inst : block.instructions) {
                    propTarget(inst.target, ch);
                    propTarget(inst.elseTarget, ch);
                    if (inst.result == kNoValue || inst.result >= n || taint[inst.result]) continue;
                    if (inst.op == Op::ResumeCall) {
                        for (ValueId v : inst.operands) {
                            if (v < n && taint[v]) { taint[inst.result] = 1; ch = true; break; }
                        }
                    } else if (inst.op == Op::Call && inst.callEnvHops == il::Instruction::kNoEnvHops &&
                               inst.calleeIndex < numFns) {
                        const uint32_t c1 = inst.calleeIndex, c2 = canonical_[c1];
                        for (size_t k = 0; k < inst.operands.size(); ++k) {
                            if (inst.operands[k] < n && taint[inst.operands[k]] &&
                                ((k < paramFlowsRet[c1].size() && paramFlowsRet[c1][k]) ||
                                 (k < paramFlowsRet[c2].size() && paramFlowsRet[c2][k]))) {
                                taint[inst.result] = 1;
                                ch = true;
                                break;
                            }
                        }
                    }
                }
            }
        }
        for (const il::Block& block : fn.blocks) {
            for (const il::Instruction& inst : block.instructions) {
                if (inst.op == Op::ResumePoint || inst.op == Op::Leave || inst.op == Op::ResumeCall) continue;
                if (allowRet && inst.op == Op::Ret) {
                    if (!inst.operands.empty() && inst.operands[0] < n && taint[inst.operands[0]]) flowsRet = true;
                    continue;
                }
                for (size_t i = 0; i < inst.operands.size(); ++i) {
                    if (inst.operands[i] >= n || !taint[inst.operands[i]] || nonCapturingUse(inst, i)) continue;
                    if (i == 0 && (inst.op == Op::PropGet ||
                                   (inst.op == Op::PropSet && !il::isDefineWrite(inst)))) {
                        if (!acceptKey(inst.keyIndex)) return false;
                    } else if (inst.op == Op::Call && inst.callEnvHops == il::Instruction::kNoEnvHops &&
                               inst.calleeIndex < numFns) {
                        const uint32_t c1 = inst.calleeIndex, c2 = canonical_[c1];
                        if (i >= paramSafe[c1].size() || !paramSafe[c1][i] || i >= paramSafe[c2].size() ||
                            !paramSafe[c2][i]) return false;
                        for (uint32_t k : paramKeys[c1][i]) { if (!acceptKey(k)) return false; }
                        for (uint32_t k : paramKeys[c2][i]) { if (!acceptKey(k)) return false; }
                    } else {
                        return false;
                    }
                }
            }
        }
        return true;
    };
    for (int round = 0; round < 3; ++round) {
        bool changed = false;
        for (size_t f = 0; f < numFns; ++f) {
            if (paramSafe[f].empty()) continue;
            const il::Function& fn = module.functions[f];
            for (size_t p = 0; p < fn.params.size(); ++p) {
                if (!paramSafe[f][p] || p >= fn.valueCount) continue;
                std::vector<uint8_t> taint(fn.valueCount, 0);
                taint[p] = 1;
                bool flows = paramFlowsRet[f][p] != 0;
                std::vector<uint32_t> keys = paramKeys[f][p];
                auto addKey = [&](uint32_t k) {
                    if (hasKey(keys, k)) return true;
                    if (keys.size() >= 8) return false;
                    keys.push_back(k);
                    return true;
                };
                if (!checkTainted(fn, taint, /*allowRet=*/true, flows, addKey)) {
                    paramSafe[f][p] = 0;
                    changed = true;
                } else {
                    if (flows && !paramFlowsRet[f][p]) { paramFlowsRet[f][p] = 1; changed = true; }
                    if (keys.size() != paramKeys[f][p].size()) { paramKeys[f][p] = std::move(keys); changed = true; }
                }
            }
        }
        if (!changed) break;
    }

    heapUnescapedSlots_ = distinctSlots_;
    for (size_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module.functions[f];
        if (fn.isExternal || fn.blocks.empty()) continue;
        if (fn.isGenerator || fn.isCoroutineBody()) {
            for (const il::Block& block : fn.blocks)
                for (const il::Instruction& inst : block.instructions)
                    if ((inst.op == Op::EnvGet || inst.op == Op::EnvGetTdz) &&
                        inst.envIndex < heapUnescapedSlots_.size()) heapUnescapedSlots_[inst.envIndex] = 0;
            continue;
        }
        const size_t n = fn.valueCount;
        std::vector<uint8_t> isModEnv;
        std::vector<const il::Instruction*> defs;
        std::vector<int32_t> envDepthToMod;
        scanModEnv(f, fn, isModEnv, defs, nullptr, envDepthToMod);
        std::unordered_map<uint32_t, std::vector<ValueId>> seeds;
        for (const il::Block& block : fn.blocks) {
            for (const il::Instruction& inst : block.instructions) {
                if (inst.op != Op::EnvGet && inst.op != Op::EnvGetTdz) continue;
                const uint32_t s = inst.envIndex;
                if (s >= heapUnescapedSlots_.size() || !heapUnescapedSlots_[s]) continue;
                const ValueId base = !inst.operands.empty() ? inst.operands[0] : kNoValue;
                const EnvScope sc = classifyEnv(f, base, inst.envDepth, n, isModEnv, defs, envDepthToMod);
                if (sc == EnvScope::Unknown) heapUnescapedSlots_[s] = 0;
                else if (sc == EnvScope::Mod && inst.result != kNoValue && inst.result < n) seeds[s].push_back(inst.result);
            }
        }
        for (const auto& [s, vals] : seeds) {
            if (!heapUnescapedSlots_[s]) continue;
            std::vector<uint8_t> taint(n, 0);
            for (ValueId v : vals) taint[v] = 1;
            const std::vector<uint32_t>* own =
                slots[s].litIdx >= 0 ? &module.objectLiterals[slots[s].litIdx].keys : nullptr;
            bool dummyFlows = false;
            if (!checkTainted(fn, taint, /*allowRet=*/false, dummyFlows,
                              [&](uint32_t k) { return own != nullptr && hasKey(*own, k); })) {
                heapUnescapedSlots_[s] = 0;
            }
        }
    }

    typedArrayCtorKeys_.assign(module.keyConstants.size(), 0);
    if (module.arrayPinned) {
        for (size_t k = 0; k < module.keyConstants.size(); ++k) {
            const std::string& name = module.keyConstants[k];
            if (name == "Int8Array" || name == "Uint8Array" || name == "Uint8ClampedArray" ||
                name == "Int16Array" || name == "Uint16Array" || name == "Int32Array" ||
                name == "Uint32Array" || name == "Float32Array" || name == "Float64Array") {
                typedArrayCtorKeys_[k] = 1;
            }
        }
        for (const il::Function& fn : module.functions) {
            for (const il::Block& block : fn.blocks) {
                for (const il::Instruction& inst : block.instructions) {
                    if ((inst.op == Op::PropSet || inst.op == Op::DefineOwnAttr) &&
                        inst.keyIndex < typedArrayCtorKeys_.size()) {
                        typedArrayCtorKeys_[inst.keyIndex] = 0;
                    }
                }
            }
        }
    }
}

bool ModuleAliasInfo::isDistinctSlot(uint32_t envIndex) const {
    return envIndex < distinctSlots_.size() && distinctSlots_[envIndex] != 0;
}

bool ModuleAliasInfo::isHeapUnescapedSlot(uint32_t envIndex) const {
    return envIndex < heapUnescapedSlots_.size() && heapUnescapedSlots_[envIndex] != 0;
}

bool ModuleAliasInfo::returnsFreshAlloc(uint32_t calleeIndex) const {
    if (calleeIndex >= canonical_.size()) return false;
    return freshReturns_[canonical_[calleeIndex]] != 0;
}

bool ModuleAliasInfo::isInternedStringOrUndefSlot(uint32_t envIndex, bool readIsImmutable) const {
    if (envIndex >= strModSlots_.size() || !strModSlots_[envIndex]) return false;
    if (readIsImmutable) return true;
    return envIndex < strDepthBad_.size() && !strDepthBad_[envIndex];
}

bool ModuleAliasInfo::isIdentityOnlySlot(uint32_t envIndex, bool readIsImmutable) const {
    if (envIndex >= idModSlots_.size() || !idModSlots_[envIndex]) return false;
    if (readIsImmutable) return true;
    return envIndex < idDepthBad_.size() && !idDepthBad_[envIndex];
}

bool ModuleAliasInfo::isPinnedTypedArrayCtorKey(uint32_t keyIndex) const {
    return keyIndex < typedArrayCtorKeys_.size() && typedArrayCtorKeys_[keyIndex] != 0;
}

}  // namespace bronze::opt::redundancy
