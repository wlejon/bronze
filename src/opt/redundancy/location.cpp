#include "opt/redundancy/location.h"

#include <algorithm>
#include <cassert>
#include <limits>
#include <unordered_map>

#include "abi/bronze_abi.h"
#include "opt/core/fact_env.h"

namespace bronze::opt::redundancy {

namespace {

using il::Op;

// Whether operand `slot` of `inst` uses its value WITHOUT capturing it: the
// object operand of a keyed access, or the subject of a test. Nothing reached
// this way can store the object, return it or hand it to code that could.
// Every other use — an edge argument, a call, a stored VALUE, a leave's state —
// lets the object be named by another value.
bool nonCapturingUse(const il::Instruction& inst, size_t slot) {
    switch (inst.op) {
        case Op::SlotLoad:
        case Op::SlotStore:     // operand 1 is the stored value: that captures
        case Op::LoadShape:
        case Op::ShapeStore:    // operand 1 is a shape, not a value
        case Op::ElemLoad:
        case Op::ElemStore:     // operand 2 is the stored value
        case Op::ArrayLength:
        case Op::TypedLength:
        case Op::StringLength:
        case Op::StringCharCodeAt:
        case Op::TypedLoad:
        case Op::TypedStore:
        case Op::ArrayPush:     // operand 1 is the pushed value: that captures
            return slot == 0;
        case Op::IsObject:
        case Op::IsI32:
        case Op::IsNumber:
        case Op::IsNullish:
        case Op::IsHole:
        case Op::IsUninit:
        case Op::ShapeLacks:    // operand 1 is a shape
        case Op::IsDenseArray:
        case Op::IsPlainArray:
        case Op::IsPlainFunction:
        case Op::IsCollection:
        case Op::IsTypedArray:
        case Op::IsArray:
        case Op::TypeOfIs:
        case Op::FnCodeIs:
        case Op::FnNativeIs:
        case Op::StringInternProbe:
        // A way out of S: no instruction of S runs after it (location.h).
        case Op::Leave:
        case Op::ResumeCall:
            return true;
        case Op::CollectionOp:
            // get / has do not store their operands; set / add capture recv, key, and val.
            return inst.immI32 < BRONZE_ABI_COLLECTION_MAP_SET;
        default:
            return false;
    }
}

bool isAllocation(Op op) {
    return op == Op::CreateObject || op == Op::CreateArray || op == Op::ObjectLiteral || op == Op::ArrayLiteral ||
           op == Op::CreateThis;
}

// Whether a place names memory of one object, its `base`.
bool objectPlace(Place place) {
    return place == Place::Slot || place == Place::Elem || place == Place::Shape || place == Place::Array;
}

// The location class a place lives in. A place is only attached to an access
// whose LocSet includes it, so the refinement never narrows what the effect
// table says beyond that one class.
il::Loc naturalLoc(Place place) {
    switch (place) {
        case Place::Slot: return il::Loc::Slots;
        case Place::Elem: return il::Loc::Elements;
        case Place::Env: return il::Loc::EnvSlots;
        case Place::ModuleEnv: return il::Loc::ModuleEnv;
        case Place::Shape: return il::Loc::Shapes;
        case Place::Array: return il::Loc::ArrayLen;
        case Place::MemberCell: return il::Loc::MemberCells;
        case Place::None: break;
    }
    return il::Loc::Heap;
}

// The place of a keyed access, or Place::None. Shared by reads and writes:
// the object, array or record is operand 0 throughout.
Location placeOf(const il::Instruction& inst) {
    Location at;
    switch (inst.op) {
        case Op::SlotLoad:
        case Op::SlotStore:
            if (inst.operands.empty()) return at;
            at.place = Place::Slot;
            at.base = inst.operands[0];
            at.a = inst.immI32;
            return at;
        case Op::ElemLoad:
        case Op::ElemStore:
            if (inst.op == Op::ElemStore && (inst.immI32 & il::kStoreGrow) != 0) {
                if (inst.operands.empty()) return at;
                at.place = Place::Array;
                at.base = inst.operands[0];
                return at;
            }
            if (inst.operands.size() < 2) return at;
            at.place = Place::Elem;
            at.base = inst.operands[0];
            at.index = inst.operands[1];
            return at;
        case Op::EnvGet:
        case Op::EnvGetTdz:
        case Op::EnvSet:
        case Op::EnvInitTdz:
            if (inst.operands.empty()) return at;
            at.place = Place::Env;
            at.base = inst.operands[0];
            at.a = inst.envDepth;
            at.b = inst.envIndex;
            return at;
        case Op::ModuleEnvGet:
        case Op::ModuleEnvSet:
            at.place = Place::ModuleEnv;
            return at;
        case Op::LoadShape:
        case Op::ShapeStore:
            if (inst.operands.empty()) return at;
            at.place = Place::Shape;
            at.base = inst.operands[0];
            return at;
        case Op::IsDenseArray:
        case Op::ArrayLength:
        // Its length and its elements: one array's memory (il_op.h).
        case Op::ArrayPush:
            if (inst.operands.empty()) return at;
            at.place = Place::Array;
            at.base = inst.operands[0];
            return at;
        // The new object's shape word, written as it is made.
        case Op::CreateThis:
            at.place = Place::Shape;
            at.base = inst.result;
            return at;
        case Op::MemberCell:
        case Op::MemberClosure:
        case Op::MemberPublish:
            at.place = Place::MemberCell;
            at.a = inst.immI32;
            return at;
        default:
            return at;
    }
}

Access accessOf(const il::Instruction& inst, il::LocSet locs, bool callsUnknown) {
    Access access;
    access.locs = callsUnknown ? il::LocSet::all() : locs;
    if (access.locs.empty() || callsUnknown) return access;
    const Location at = placeOf(inst);
    if (at.place != Place::None && access.locs.has(naturalLoc(at.place))) access.where = at;
    return access;
}

// Rules 3-5 of the invalidation rule (location.h): whether two places can be
// the same memory.
bool placesMayMeet(const Location& x, const Location& y, const AliasInfo& alias, const FactEnv* facts) {
    if (x.place == Place::None || y.place == Place::None) return true;
    if (x.place != y.place) {
        return !(objectPlace(x.place) && objectPlace(y.place)) || alias.mayAlias(x.base, y.base, facts);
    }
    switch (x.place) {
        case Place::Slot:
            return x.a == y.a && alias.mayAlias(x.base, y.base, facts);
        case Place::Elem: {
            if (!alias.mayAlias(x.base, y.base, facts)) return false;
            if (x.index != kNoValue && x.index == y.index) return true;
            const auto cx = x.index == kNoValue ? std::optional<int32_t>(static_cast<int32_t>(x.a)) : alias.constI32(x.index);
            const auto cy = y.index == kNoValue ? std::optional<int32_t>(static_cast<int32_t>(y.a)) : alias.constI32(y.index);
            return !(cx && cy && *cx != *cy);
        }
        case Place::Env:
            // Different slot numbers are different memory in any record; one
            // record value at two depths names two records of one chain.
            if (x.b != y.b) return false;
            if (x.base == y.base && x.a != y.a) return false;
            // A local unescaped env record has no child records and no aliases,
            // so a depth-0 access to it can only meet another depth-0 access to
            // the exact same SSA value.
            if ((x.a == 0 && alias.isLocalUnescapedEnv(x.base)) ||
                (y.a == 0 && alias.isLocalUnescapedEnv(y.base))) {
                return x.base == y.base && x.a == 0 && y.a == 0;
            }
            return true;
        case Place::ModuleEnv:
            return true;
        case Place::Shape:
        case Place::Array:
            return alias.mayAlias(x.base, y.base, facts);
        case Place::MemberCell:
            return x.a == y.a;
        case Place::None:
            break;
    }
    return true;
}

constexpr uint32_t kNoModuleSlot = std::numeric_limits<uint32_t>::max();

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

AliasInfo::AliasInfo(const il::Function& fn, const DomTree* dom, const ModuleAliasInfo* moduleAlias)
    : dom_(dom) {
    const size_t n = fn.valueCount;
    fresh_.assign(n, 0);
    localEnv_.assign(n, 0);
    alloc_.assign(n, 0);
    moduleSlot_.assign(n, kNoModuleSlot);
    heapUnescapedModSlot_.assign(n, 0);
    fromHeapLoad_.assign(n, 0);
    defBlock_.assign(n, kNoBlock);
    defPos_.assign(n, -1);
    isConst_.assign(n, 0);
    constValue_.assign(n, 0);
    std::vector<uint8_t> fnUnescaped(n, 0);
    std::vector<uint8_t> isModEnv(n, 0);
    for (const il::Block& block : fn.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            if (inst.op == Op::ModuleEnvGet && inst.result != kNoValue && inst.result < n) {
                isModEnv[inst.result] = 1;
            } else if (inst.op == Op::ModuleEnvSet && !inst.operands.empty() && inst.operands[0] < n) {
                isModEnv[inst.operands[0]] = 1;
            }
        }
    }
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        const il::Block& block = fn.blocks[b];
        for (const il::BlockParam& p : block.params) {
            if (p.id < n) defBlock_[p.id] = static_cast<BlockId>(b);
        }
        for (size_t i = 0; i < block.instructions.size(); ++i) {
            const il::Instruction& inst = block.instructions[i];
            if (inst.result == kNoValue || inst.result >= n) continue;
            defBlock_[inst.result] = static_cast<BlockId>(b);
            defPos_[inst.result] = static_cast<int32_t>(i);
            if (isAllocation(inst.op) ||
                (inst.op == Op::Call && moduleAlias != nullptr &&
                 moduleAlias->returnsFreshAlloc(inst.calleeIndex))) {
                fresh_[inst.result] = 1;
                alloc_[inst.result] = 1;
            }
            if (inst.op == Op::CreateFunction) {
                fnUnescaped[inst.result] = 1;
            } else if (inst.op == Op::EnvCreate) {
                localEnv_[inst.result] = 1;
            }
            if ((inst.op == Op::EnvGet || inst.op == Op::EnvGetTdz) && inst.envDepth == 0 &&
                !inst.operands.empty() && inst.operands[0] < n && isModEnv[inst.operands[0]] &&
                moduleAlias != nullptr && moduleAlias->isDistinctSlot(inst.envIndex)) {
                moduleSlot_[inst.result] = inst.envIndex;
                if (moduleAlias->isHeapUnescapedSlot(inst.envIndex)) {
                    heapUnescapedModSlot_[inst.result] = 1;
                }
            }
            if (inst.op == Op::SlotLoad || inst.op == Op::ElemLoad) {
                fromHeapLoad_[inst.result] = 1;
            }
            if (inst.op == Op::ConstI32 && inst.type == il::Type::I32) {
                isConst_[inst.result] = 1;
                constValue_[inst.result] = inst.immI32;
            }
        }
    }
    auto nonCapturingFnUse = [](Op op) {
        switch (op) {
            case Op::Leave:
            case Op::ResumeCall:
            case Op::FnCodeIs:
            case Op::FnNativeIs:
            case Op::IsPlainFunction:
            case Op::IsObject:
            case Op::TypeOfIs:
                return true;
            default:
                return false;
        }
    };
    // Any capturing use disqualifies an allocation or closure, wherever it is.
    auto escape = [&](ValueId v) {
        if (v < n) fresh_[v] = 0;
    };
    auto escapeFn = [&](ValueId v) {
        if (v < n) fnUnescaped[v] = 0;
    };
    for (const il::Block& block : fn.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            const bool keepFn = nonCapturingFnUse(inst.op);
            for (size_t i = 0; i < inst.operands.size(); ++i) {
                if (!nonCapturingUse(inst, i)) escape(inst.operands[i]);
                if (!keepFn) escapeFn(inst.operands[i]);
            }
            for (ValueId v : inst.target.args) {
                escape(v);
                escapeFn(v);
            }
            for (ValueId v : inst.elseTarget.args) {
                escape(v);
                escapeFn(v);
            }
        }
    }
    // Now that `fnUnescaped` is finalized, mark any `EnvCreate` that escapes
    // directly or via an escaping closure or child `EnvCreate`.
    auto nonCapturingEnvUse = [&](const il::Instruction& inst, size_t i) {
        if ((inst.op == Op::EnvGet || inst.op == Op::EnvGetTdz || inst.op == Op::EnvSet ||
             inst.op == Op::EnvInitTdz) &&
            i == 0) {
            return true;
        }
        if (inst.op == Op::Leave || inst.op == Op::ResumeCall) return true;
        return inst.op == Op::CreateFunction && i == 0 && inst.result != kNoValue && inst.result < n &&
               fnUnescaped[inst.result] != 0;
    };
    auto escapeEnv = [&](ValueId v) {
        if (v < n) localEnv_[v] = 0;
    };
    for (const il::Block& block : fn.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            for (size_t i = 0; i < inst.operands.size(); ++i) {
                if (!nonCapturingEnvUse(inst, i)) escapeEnv(inst.operands[i]);
            }
            for (ValueId v : inst.target.args) escapeEnv(v);
            for (ValueId v : inst.elseTarget.args) escapeEnv(v);
        }
    }
}

bool AliasInfo::definedBefore(ValueId v, ValueId a) const {
    if (dom_ == nullptr || a >= alloc_.size() || !alloc_[a] || v >= defBlock_.size()) return false;
    const BlockId ab = defBlock_[a];
    const BlockId vb = defBlock_[v];
    if (ab == kNoBlock) return false;
    if (vb == kNoBlock) return true;  // a function parameter
    if (vb == ab) return defPos_[v] < defPos_[a];
    return dom_->strictlyDominates(vb, ab);
}

bool AliasInfo::mayAlias(ValueId a, ValueId b, const FactEnv* facts) const {
    if (a == b) return true;
    if (isFreshUnescaped(a) || isFreshUnescaped(b)) return false;
    if (definedBefore(a, b) || definedBefore(b, a)) return false;
    if (a < moduleSlot_.size() && b < moduleSlot_.size() &&
        moduleSlot_[a] != kNoModuleSlot && moduleSlot_[b] != kNoModuleSlot &&
        moduleSlot_[a] != moduleSlot_[b]) {
        return false;
    }
    if (a < heapUnescapedModSlot_.size() && b < fromHeapLoad_.size()) {
        if ((heapUnescapedModSlot_[a] && fromHeapLoad_[b]) ||
            (heapUnescapedModSlot_[b] && fromHeapLoad_[a])) {
            return false;
        }
    }
    if (facts != nullptr) {
        if (const auto sa = facts->shapeOf(a), sb = facts->shapeOf(b); sa && sb && *sa != *sb) {
            return false;
        }
        if (const auto ssa = facts->shapeSet(a), ssb = facts->shapeSet(b); ssa && ssb) {
            size_t ia = 0;
            size_t ib = 0;
            bool overlap = false;
            while (ia < ssa->size() && ib < ssb->size()) {
                if ((*ssa)[ia] == (*ssb)[ib]) {
                    overlap = true;
                    break;
                }
                if ((*ssa)[ia] < (*ssb)[ib]) ++ia;
                else ++ib;
            }
            if (!overlap) return false;
        }
        if ((facts->isArray(a) && facts->isTypedArray(b)) || (facts->isTypedArray(a) && facts->isArray(b))) {
            return false;
        }
    }
    return true;
}

std::optional<int32_t> AliasInfo::constI32(ValueId v) const {
    if (v >= isConst_.size() || !isConst_[v]) return std::nullopt;
    return constValue_[v];
}

Access readOf(const il::Instruction& inst, const il::Effects& effects) {
    Access read = accessOf(inst, effects.reads, effects.callsUnknown);
    // Only the plain read of an initialized immutable binding: the checked
    // form exists because its slot may not be initialized yet.
    read.immutable = inst.op == Op::EnvGet && inst.envImmutable && read.where.place == Place::Env;
    return read;
}

Access writeOf(const il::Instruction& inst, const il::Effects& effects) {
    return accessOf(inst, effects.writes, effects.callsUnknown);
}

bool writeKillsRead(const Access& write, const Access& read, const AliasInfo& alias, const FactEnv* facts) {
    if (read.immutable && write.where.place != Place::Env) return false;
    // A write without a place (including `callsUnknown`) cannot reach a fresh
    // unescaped object's own fields/elements or depth-0 slots of a local
    // unescaped env record.
    if (write.where.place == Place::None) {
        if (objectPlace(read.where.place) && alias.isFreshUnescaped(read.where.base)) {
            return false;
        }
        if (read.where.place == Place::Env && read.where.a == 0 &&
            alias.isLocalUnescapedEnv(read.where.base)) {
            return false;
        }
    }
    return mayOverlap(write, read, alias, facts);
}

bool mayOverlap(const Access& x, const Access& y, const AliasInfo& alias, const FactEnv* facts) {
    if (!x.locs.intersects(y.locs)) return false;
    return placesMayMeet(x.where, y.where, alias, facts);
}

bool sameLocation(const Location& x, const Location& y, const AliasInfo& alias) {
    if (x.place == Place::None || x.place != y.place) return false;
    switch (x.place) {
        case Place::Slot:
            return x.base == y.base && x.a == y.a;
        case Place::Elem: {
            if (x.base != y.base) return false;
            if (x.index != kNoValue && x.index == y.index) return true;
            const auto cx = x.index == kNoValue ? std::optional<int32_t>(static_cast<int32_t>(x.a)) : alias.constI32(x.index);
            const auto cy = y.index == kNoValue ? std::optional<int32_t>(static_cast<int32_t>(y.a)) : alias.constI32(y.index);
            return cx && cy && *cx == *cy;
        }
        case Place::Env:
            return x.base == y.base && x.a == y.a && x.b == y.b;
        case Place::ModuleEnv:
            return true;
        case Place::Shape:
        case Place::Array:
            return x.base == y.base;
        case Place::MemberCell:
            return x.a == y.a;
        case Place::None:
            break;
    }
    return false;
}

ValueId storedValue(const il::Instruction& inst) {
    switch (inst.op) {
        case Op::SlotStore:
        case Op::EnvSet:
            return inst.operands.size() == 2 ? inst.operands[1] : kNoValue;
        case Op::ElemStore:
            return inst.operands.size() == 3 ? inst.operands[2] : kNoValue;
        case Op::ModuleEnvSet:
            return inst.operands.size() == 1 ? inst.operands[0] : kNoValue;
        case Op::ShapeStore:
        case Op::CreateThis:
            return inst.operands.size() == 2 ? inst.operands[1] : kNoValue;
        default:
            return kNoValue;
    }
}

void WriteSet::add(const Access& write) {
    if (write.locs.empty()) return;
    if (write.where.place == Place::None || precise_.size() >= kMaxPrecise) {
        if (write.where.place == Place::Env) directEnvOverflow_ = true;
        coarse_ |= write.locs;
        return;
    }
    for (const Access& w : precise_) {
        if (w.locs == write.locs && w.where == write.where) return;
    }
    precise_.push_back(write);
}

void WriteSet::addAll(const WriteSet& other) {
    coarse_ |= other.coarse_;
    directEnvOverflow_ |= other.directEnvOverflow_;
    for (const Access& w : other.precise_) add(w);
}

bool WriteSet::kills(const Access& read, const AliasInfo& alias, const FactEnv* facts) const {
    if (read.immutable) {
        if (directEnvOverflow_) return true;
        for (const Access& w : precise_) {
            if (w.where.place == Place::Env && mayOverlap(w, read, alias, facts)) return true;
        }
        return false;
    }
    if (coarse_.intersects(read.locs)) return true;
    for (const Access& w : precise_) {
        if (writeKillsRead(w, read, alias, facts)) return true;
    }
    return false;
}

il::LocSet WriteSet::allLocs() const {
    il::LocSet out = coarse_;
    for (const Access& w : precise_) out |= w.locs;
    return out;
}

std::vector<WriteSet> blockWriteSets(const il::Function& fn) {
    std::vector<WriteSet> out(fn.blocks.size());
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        for (const il::Instruction& inst : fn.blocks[b].instructions) {
            out[b].add(writeOf(inst, il::effectsOf(inst)));
        }
    }
    return out;
}

WriteSet regionWrites(const Cfg& cfg, const std::vector<WriteSet>& writes, BlockId from, BlockId to,
                      const std::function<bool(BlockId, BlockId)>* deadEdge) {
    // opt::writesBetween's walk: backwards from `to`'s predecessors, stopping
    // at `from`. Every block met is dominated by `from`.
    assert(from != kNoBlock);
    WriteSet out;
    std::vector<uint8_t> seen(cfg.size(), 0);
    std::vector<BlockId> work;
    auto predsOf = [&](BlockId b) {
        for (BlockId p : cfg.preds(b)) {
            if (deadEdge == nullptr || !(*deadEdge)(p, b)) work.push_back(p);
        }
    };
    predsOf(to);
    while (!work.empty()) {
        const BlockId b = work.back();
        work.pop_back();
        if (b == from || seen[b] || !cfg.reachable(b)) continue;
        seen[b] = 1;
        out.addAll(writes[b]);
        predsOf(b);
    }
    return out;
}

}  // namespace bronze::opt::redundancy
