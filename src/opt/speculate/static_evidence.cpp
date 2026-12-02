#include "opt/speculate/static_evidence.h"

#include <algorithm>
#include <utility>

#include "abi/bronze_abi.h"
#include "il/il_op.h"
#include "opt/core/cfg.h"
#include "opt/core/loops.h"
#include "opt/core/shape_key.h"
#include "opt/speculate/policy.h"

namespace bronze::opt::speculate {

namespace {

constexpr uint32_t kMaxStaticFnInsts = 1200;
constexpr uint32_t kMaxHelperInsts = 128;
constexpr uint32_t kMaxHelperBlocks = 14;
constexpr size_t kMaxKernelFunctions = 64;
constexpr size_t kMaxHelperFunctions = 64;
constexpr uint32_t kMaxKernelTotalInsts = 24000;
constexpr int32_t kMaxStaticOverflowSlots = 128;

constexpr uint32_t clampInlineCap(uint32_t raw) {
    if (raw < BRONZE_ABI_OBJ_INLINE_SLOTS) return BRONZE_ABI_OBJ_INLINE_SLOTS;
    if (raw > BRONZE_ABI_OBJ_OVERFLOW_SLOT) return BRONZE_ABI_OBJ_OVERFLOW_SLOT;
    return raw;
}

constexpr int32_t physicalSlotForOrdinal(uint32_t ordinal, uint32_t inlineCap) {
    if (ordinal < inlineCap) return static_cast<int32_t>(ordinal);
    return static_cast<int32_t>(BRONZE_ABI_OBJ_OVERFLOW_SLOT + (ordinal - inlineCap));
}

uint32_t countInsts(const il::Function& fn) {
    uint32_t n = 0;
    for (const il::Block& b : fn.blocks) n += static_cast<uint32_t>(b.instructions.size());
    return n;
}

void recordSlot(std::vector<std::pair<int32_t, uint32_t>>& slots, bool& conflict, int32_t slot) {
    if (conflict) return;
    if (slot < 0 || slot >= static_cast<int32_t>(BRONZE_ABI_OBJ_OVERFLOW_SLOT) + kMaxStaticOverflowSlots) {
        conflict = true;
        slots.clear();
        return;
    }
    for (auto& [s, count] : slots) {
        if (s == slot) {
            ++count;
            return;
        }
    }
    if (slots.size() >= 6) {
        conflict = true;
        slots.clear();
        return;
    }
    slots.emplace_back(slot, 1u);
}

}  // namespace

bool StaticEvidence::isBitwiseOp(il::Op op) {
    switch (op) {
        case il::Op::BitAnd: case il::Op::BitOr: case il::Op::BitXor:
        case il::Op::Shl: case il::Op::Shr: case il::Op::UShr:
        case il::Op::BitNot: case il::Op::ToInt32:
            return true;
        default:
            return false;
    }
}

bool StaticEvidence::isStrictNumericOp(il::Op op) {
    switch (op) {
        case il::Op::Sub: case il::Op::Mul: case il::Op::Div: case il::Op::Mod:
        case il::Op::Neg: case il::Op::NumericStep: case il::Op::ToNumeric:
            return true;
        default:
            return isBitwiseOp(op);
    }
}

void StaticEvidence::computeModEnvDepths(const il::Function& fn, int32_t entryEnvDepth,
                                         std::vector<int32_t>& depths) {
    depths.assign(fn.valueCount, -1);
    if (fn.needsEnv && !fn.blocks.empty() && !fn.blocks[0].params.empty() && entryEnvDepth >= 0) {
        const ValueId envParam = fn.blocks[0].params[0].id;
        if (envParam < depths.size()) depths[envParam] = entryEnvDepth;
    }
    for (const il::Block& b : fn.blocks) {
        for (const il::Instruction& inst : b.instructions) {
            if (inst.op == il::Op::ModuleEnvGet && inst.result < depths.size()) {
                depths[inst.result] = 0;
            } else if (inst.op == il::Op::ModuleEnvSet && !inst.operands.empty() &&
                       inst.operands[0] < depths.size()) {
                depths[inst.operands[0]] = 0;
            }
        }
    }
    for (int round = 0; round < 6; ++round) {
        bool changed = false;
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op == il::Op::EnvCreate && !inst.operands.empty() && inst.result < depths.size()) {
                    const ValueId parent = inst.operands[0];
                    if (parent < depths.size() && depths[parent] >= 0 && depths[inst.result] < 0) {
                        depths[inst.result] = depths[parent] + 1;
                        changed = true;
                    }
                }
            }
        }
        if (!changed) break;
    }
}

StaticEvidence::StaticEvidence(const il::Module& module) : module_(module) {
    scanModuleFacts();
    selectEligibleFunctions();
    propagateCallArgFacts();
}

int32_t StaticEvidence::typedArrayKindForName(const std::string& name) const {
    if (name == "Float32Array") return BRONZE_ABI_TA_KIND_FLOAT32;
    if (name == "Float64Array") return BRONZE_ABI_TA_KIND_FLOAT64;
    if (name == "Int32Array") return BRONZE_ABI_TA_KIND_INT32;
    if (name == "Uint32Array") return BRONZE_ABI_TA_KIND_UINT32;
    if (name == "Uint16Array") return BRONZE_ABI_TA_KIND_UINT16;
    if (name == "Int16Array") return BRONZE_ABI_TA_KIND_INT16;
    if (name == "Uint8Array") return BRONZE_ABI_TA_KIND_UINT8;
    if (name == "Uint8ClampedArray") return BRONZE_ABI_TA_KIND_UINT8CLAMPED;
    return kNoViewKind;
}

int32_t StaticEvidence::pinnedIntrinsicForKey(const std::string& globalName, const std::string& key) const {
    if (globalName == "Math" && !module_.mathPinned) return -1;
    if (globalName == "Number" && !module_.numberPinned) return -1;
    if (globalName == "Array" && !module_.arrayPinned) return -1;
    if (globalName != "Math" && globalName != "Number" && globalName != "Array") return -1;
    for (int32_t i = 0; i < il::kIntrinsicCount; ++i) {
        const il::IntrinsicInfo* info = il::intrinsicInfo(i);
        const bool isMath = !il::isBoolIntrinsic(static_cast<il::Intrinsic>(i));
        if (globalName == "Math") {
            if (isMath && key == info->name) return i;
        } else {
            if (!isMath && (globalName + "." + key) == info->name) return i;
        }
    }
    return -1;
}

void StaticEvidence::scanModuleFacts() {
    const size_t numFns = module_.functions.size();
    fnEnvDepthToMod_.assign(numFns, -1);
    fnHasBigInt_.assign(numFns, 0);

    // 1. Propagate module-env capture depths across CreateFunction (3 rounds).
    for (int round = 0; round < 3; ++round) {
        bool changed = false;
        for (size_t f = 0; f < numFns; ++f) {
            const il::Function& fn = module_.functions[f];
            if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty()) continue;
            std::vector<int32_t> depths;
            computeModEnvDepths(fn, fnEnvDepthToMod_[f], depths);
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if (inst.op == il::Op::CreateFunction && !inst.operands.empty() &&
                        inst.calleeIndex < numFns && inst.operands[0] < depths.size()) {
                        const int32_t d = depths[inst.operands[0]];
                        if (d < 0) continue;
                        int32_t& cur = fnEnvDepthToMod_[inst.calleeIndex];
                        if (cur == -1) {
                            cur = d;
                            changed = true;
                        } else if (cur >= 0 && cur != d) {
                            cur = -2;
                            changed = true;
                        }
                    }
                }
            }
        }
        if (!changed) break;
    }
    for (int32_t& d : fnEnvDepthToMod_) {
        if (d < 0) d = -1;
    }

    // 2. Scan ObjectLiteral templates for own-slot positions.
    for (const il::Module::ObjectLiteral& lit : module_.objectLiterals) {
        const uint32_t inlineCap = clampInlineCap(lit.inlineSlots);
        for (size_t i = 0; i < lit.keys.size(); ++i) {
            const uint32_t keyIdx = lit.keys[i];
            if (keyIdx >= module_.keyConstants.size()) continue;
            if (!isNamedKey(module_.keyConstants[keyIdx])) continue;
            PropFact& pf = propFacts_[keyIdx];
            recordSlot(pf.slotCounts, pf.slotConflict,
                       physicalSlotForOrdinal(static_cast<uint32_t>(i), inlineCap));
        }
    }

    // 2b. Pre-scan module-env writes for TypedArray constructor aliases
    //     (e.g. `var u8 = Uint8Array, u16 = Uint16Array, i32 = Int32Array`)
    //     so step 3 resolves `new u8(...)` / `u8.from(...)` in any function order.
    for (size_t f = 0; f < numFns; ++f) {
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
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op != il::Op::EnvSet || inst.operands.size() < 2 ||
                    inst.operands[0] >= depths.size() || depths[inst.operands[0]] < 0 ||
                    depths[inst.operands[0]] != static_cast<int32_t>(inst.envDepth)) {
                    continue;
                }
                const ValueId val = inst.operands[1];
                const il::Instruction* vd = val < defs.size() ? defs[val] : nullptr;
                if (vd != nullptr && (vd->op == il::Op::ConstUndefined || vd->op == il::Op::ConstNull)) {
                    continue;
                }
                EnvSlotFact& sf = envSlots_[inst.envIndex];
                const int32_t cvk = (vd != nullptr && vd->op == il::Op::GlobalGet &&
                                     vd->keyIndex < module_.keyConstants.size())
                                        ? typedArrayKindForName(module_.keyConstants[vd->keyIndex])
                                        : kNoViewKind;
                if (cvk >= 0) {
                    if (sf.ctorViewKind == kNoViewKind && !sf.ctorViewConflict) sf.ctorViewKind = cvk;
                    else if (sf.ctorViewKind != cvk) {
                        sf.ctorViewKind = kNoViewKind;
                        sf.ctorViewConflict = true;
                    }
                } else {
                    sf.ctorViewKind = kNoViewKind;
                    sf.ctorViewConflict = true;
                }
            }
        }
    }

    // 3. Scan every function for module-env writes, property writes, BigInt taint,
    //    and constructor `this.<key> = ...` own-slot positions.
    for (size_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module_.functions[f];
        if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty()) continue;

        std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
        std::vector<int32_t> depths;
        computeModEnvDepths(fn, fnEnvDepthToMod_[f], depths);

        std::unordered_map<BlockId, const il::Block*> byBlockId;
        std::unordered_map<ValueId, std::vector<ValueId>> fnPhiIn;
        for (const il::Block& b : fn.blocks) {
            byBlockId[b.id] = &b;
            for (const il::Instruction& inst : b.instructions) {
                if (inst.result != il::kNoValue && inst.result < defs.size()) {
                    defs[inst.result] = &inst;
                }
                if (inst.op == il::Op::ConstBigInt) fnHasBigInt_[f] = 1;
                if (inst.op == il::Op::GlobalGet && inst.keyIndex < module_.keyConstants.size() &&
                    module_.keyConstants[inst.keyIndex] == "BigInt") {
                    fnHasBigInt_[f] = 1;
                }
            }
        }
        auto addFnPhiEdges = [&](const il::BlockTarget& t) {
            auto it = byBlockId.find(t.block);
            if (it == byBlockId.end()) return;
            const auto& params = it->second->params;
            for (size_t i = 0; i < params.size() && i < t.args.size(); ++i) {
                fnPhiIn[params[i].id].push_back(t.args[i]);
            }
        };
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                addFnPhiEdges(inst.target);
                addFnPhiEdges(inst.elseTarget);
            }
        }

        auto ctorViewKindOf = [&](ValueId v) -> int32_t {
            if (v >= defs.size() || defs[v] == nullptr) return kNoViewKind;
            const il::Instruction* c = defs[v];
            if (c->op == il::Op::GlobalGet && c->keyIndex < module_.keyConstants.size()) {
                return typedArrayKindForName(module_.keyConstants[c->keyIndex]);
            }
            if ((c->op == il::Op::EnvGet || c->op == il::Op::EnvGetTdz) && !c->operands.empty() &&
                c->operands[0] < depths.size() && depths[c->operands[0]] >= 0 &&
                depths[c->operands[0]] == static_cast<int32_t>(c->envDepth)) {
                auto it = envSlots_.find(c->envIndex);
                if (it != envSlots_.end() && !it->second.ctorViewConflict && it->second.ctorViewKind >= 0) {
                    return it->second.ctorViewKind;
                }
            }
            return kNoViewKind;
        };

        auto viewKindOfDefImpl = [&](auto&& self, ValueId v, int depth) -> int32_t {
            if (depth > 4 || v >= defs.size() || defs[v] == nullptr) return kNoViewKind;
            const il::Instruction& d = *defs[v];
            if (d.op == il::Op::Construct && !d.operands.empty()) {
                return ctorViewKindOf(d.operands[0]);
            }
            if (d.op == il::Op::MethodCall && !d.operands.empty() &&
                d.keyIndex < module_.keyConstants.size()) {
                const std::string& m = module_.keyConstants[d.keyIndex];
                if (m == "from" || m == "of") {
                    return ctorViewKindOf(d.operands[0]);
                }
                if (m == "subarray" || m == "slice") {
                    return self(self, d.operands[0], depth + 1);
                }
            }
            if ((d.op == il::Op::EnvGet || d.op == il::Op::EnvGetTdz) && !d.operands.empty() &&
                d.operands[0] < depths.size() && depths[d.operands[0]] >= 0 &&
                depths[d.operands[0]] == static_cast<int32_t>(d.envDepth)) {
                auto it = envSlots_.find(d.envIndex);
                if (it != envSlots_.end() && !it->second.viewConflict && it->second.viewKind >= 0) {
                    return it->second.viewKind;
                }
            }
            return kNoViewKind;
        };
        auto viewKindOfDef = [&](ValueId v) -> int32_t {
            return viewKindOfDefImpl(viewKindOfDefImpl, v, 0);
        };
        auto viewKindForPropWrite = [&](ValueId v, uint32_t keyIndex, bool& isSelfCopy) -> int32_t {
            isSelfCopy = false;
            const int32_t direct = viewKindOfDef(v);
            if (direct >= 0) return direct;
            if (v < defs.size() && defs[v] != nullptr) {
                if (defs[v]->op == il::Op::PropGet && defs[v]->keyIndex == keyIndex) {
                    isSelfCopy = true;
                }
                return kNoViewKind;
            }
            auto it = fnPhiIn.find(v);
            if (it == fnPhiIn.end() || it->second.empty()) return kNoViewKind;
            int32_t found = kNoViewKind;
            for (ValueId src : it->second) {
                if (src == v) continue;
                const int32_t svk = viewKindOfDef(src);
                if (svk >= 0) {
                    if (found == kNoViewKind) found = svk;
                    else if (found != svk) return kNoViewKind;
                    continue;
                }
                const il::Instruction* sd = src < defs.size() ? defs[src] : nullptr;
                const bool benign = sd != nullptr && (sd->op == il::Op::ConstUndefined ||
                                                      sd->op == il::Op::ConstNull ||
                                                      (sd->op == il::Op::PropGet && sd->keyIndex == keyIndex));
                if (!benign) return kNoViewKind;
            }
            return found;
        };

        auto isArrayDef = [&](ValueId v) -> bool {
            if (v >= defs.size() || defs[v] == nullptr) return false;
            return defs[v]->op == il::Op::ArrayLiteral || defs[v]->op == il::Op::CreateArray;
        };

        auto isBigIntDef = [&](ValueId v) -> bool {
            if (v >= defs.size() || defs[v] == nullptr) return false;
            const il::Instruction& d = *defs[v];
            if (d.op == il::Op::ConstBigInt) return true;
            if (d.op == il::Op::DynamicCall && !d.operands.empty() && d.operands[0] < defs.size()) {
                const il::Instruction* c = defs[d.operands[0]];
                if (c != nullptr && c->op == il::Op::GlobalGet && c->keyIndex < module_.keyConstants.size() &&
                    module_.keyConstants[c->keyIndex] == "BigInt") {
                    return true;
                }
            }
            return false;
        };

        auto isKnownNonNumDef = [&](ValueId v) -> bool {
            if (isBigIntDef(v)) return true;
            if (v >= defs.size() || defs[v] == nullptr) return false;
            const il::Instruction& d = *defs[v];
            if (d.type == il::Type::Str || d.type == il::Type::Bool) return true;
            switch (d.op) {
                case il::Op::ConstBool:
                case il::Op::ConstNull:
                case il::Op::ConstUndefined:
                case il::Op::ConstBigInt:
                case il::Op::ConcatBegin:
                case il::Op::ConcatAppend:
                case il::Op::ConcatEnd:
                case il::Op::ConcatN:
                case il::Op::ObjectLiteral:
                case il::Op::CreateObject:
                case il::Op::CreateThis:
                case il::Op::ArrayLiteral:
                case il::Op::CreateArray:
                case il::Op::CreateFunction:
                case il::Op::FunctionRef:
                case il::Op::Construct:
                    return true;
                case il::Op::Box:
                    return d.boxType == il::Type::Str || d.boxType == il::Type::Bool;
                default:
                    return false;
            }
        };

        auto numTagOfDef = [&](ValueId v) -> uint8_t {
            if (v >= defs.size() || defs[v] == nullptr) return 0;
            const il::Instruction& d = *defs[v];
            if (d.op == il::Op::ConstI32) return kTagInt;
            if (d.op == il::Op::ConstF64) return isInt32Constant(d.immF64) ? kTagInt : kTagDouble;
            if (d.op == il::Op::Box) {
                if (d.boxType == il::Type::I32) return kTagInt;
                if (d.boxType == il::Type::F64 && !d.operands.empty() && d.operands[0] < defs.size()) {
                    const il::Instruction* inner = defs[d.operands[0]];
                    if (inner != nullptr && inner->op == il::Op::ConstF64) {
                        return isInt32Constant(inner->immF64) ? kTagInt : kTagDouble;
                    }
                    return kTagDouble;
                }
            }
            if (isBitwiseOp(d.op) && !fnHasBigInt_[f]) {
                return d.op == il::Op::UShr ? kTagDouble : kTagInt;
            }
            if (!fnHasBigInt_[f] && isStrictNumericOp(d.op)) {
                return kTagDouble;
            }
            return 0;
        };

        ValueId thisParam = il::kNoValue;
        if (fn.needsThis && !fn.blocks.empty()) {
            const size_t thisIdx = static_cast<size_t>(fn.needsEnv);
            if (thisIdx < fn.blocks[0].params.size()) thisParam = fn.blocks[0].params[thisIdx].id;
        }
        std::vector<uint32_t> ctorKeys;
        const uint32_t ctorInlineCap = clampInlineCap(
            (fn.fnFlags >> BRONZE_ABI_FN_INLINE_SLOTS_SHIFT) & BRONZE_ABI_FN_INLINE_SLOTS_MASK);

        for (size_t bi = 0; bi < fn.blocks.size(); ++bi) {
            const il::Block& b = fn.blocks[bi];
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op == il::Op::EnvSet && inst.operands.size() >= 2 &&
                    inst.operands[0] < depths.size() && depths[inst.operands[0]] >= 0 &&
                    depths[inst.operands[0]] == static_cast<int32_t>(inst.envDepth)) {
                    EnvSlotFact& sf = envSlots_[inst.envIndex];
                    const ValueId val = inst.operands[1];
                    const il::Instruction* vd = val < defs.size() ? defs[val] : nullptr;
                    const bool isNullishInit =
                        vd != nullptr && (vd->op == il::Op::ConstUndefined || vd->op == il::Op::ConstNull);

                    if (isNullishInit) {
                        sf.nonNum = true;
                        continue;
                    }
                    ++sf.writes;

                    if (isBigIntDef(val)) sf.isBigInt = true;

                    if (vd != nullptr && (vd->op == il::Op::CreateFunction || vd->op == il::Op::FunctionRef) &&
                        vd->calleeIndex < numFns) {
                        if (sf.callee == kNoFunction && !sf.calleeConflict) sf.callee = vd->calleeIndex;
                        else if (sf.callee != vd->calleeIndex) {
                            sf.callee = kNoFunction;
                            sf.calleeConflict = true;
                        }
                    } else {
                        sf.callee = kNoFunction;
                        sf.calleeConflict = true;
                    }

                    int32_t mathIntr = -1;
                    if (vd != nullptr && vd->op == il::Op::PropGet && vd->operands.size() == 1 &&
                        vd->operands[0] < defs.size() && vd->keyIndex < module_.keyConstants.size()) {
                        const il::Instruction* g = defs[vd->operands[0]];
                        if (g != nullptr && g->op == il::Op::GlobalGet &&
                            g->keyIndex < module_.keyConstants.size()) {
                            mathIntr = pinnedIntrinsicForKey(module_.keyConstants[g->keyIndex],
                                                             module_.keyConstants[vd->keyIndex]);
                        }
                    }
                    if (mathIntr >= 0) {
                        if (sf.mathIntrinsic < 0 && !sf.mathConflict) sf.mathIntrinsic = mathIntr;
                        else if (sf.mathIntrinsic != mathIntr) {
                            sf.mathIntrinsic = -1;
                            sf.mathConflict = true;
                        }
                    } else {
                        sf.mathIntrinsic = -1;
                        sf.mathConflict = true;
                    }

                    const int32_t vk = viewKindOfDef(val);
                    if (vk >= 0) {
                        if (sf.viewKind == kNoViewKind && !sf.viewConflict) sf.viewKind = vk;
                        else if (sf.viewKind != vk) {
                            sf.viewKind = kNoViewKind;
                            sf.viewConflict = true;
                        }
                    } else {
                        sf.viewKind = kNoViewKind;
                        sf.viewConflict = true;
                    }

                    if (isArrayDef(val)) {
                        if (!sf.arrayConflict) sf.isArray = true;
                    } else {
                        sf.isArray = false;
                        sf.arrayConflict = true;
                    }

                    const uint8_t nt = numTagOfDef(val);
                    if (nt != 0 && !sf.isBigInt) {
                        sf.numTagMask |= nt;
                    } else {
                        sf.nonNum = true;
                    }
                } else if (inst.op == il::Op::PropSet && inst.operands.size() >= 2 &&
                           inst.keyIndex < module_.keyConstants.size()) {
                    const std::string& key = module_.keyConstants[inst.keyIndex];
                    if (!isNamedKey(key)) continue;
                    PropFact& pf = propFacts_[inst.keyIndex];
                    ++pf.writes;
                    const ValueId recv = inst.operands[0];
                    const ValueId val = inst.operands[1];

                    if (recv < defs.size() && defs[recv] != nullptr && defs[recv]->op == il::Op::PropGet &&
                        defs[recv]->keyIndex < module_.keyConstants.size() &&
                        module_.keyConstants[defs[recv]->keyIndex] == "prototype") {
                        pf.protoOrAccessor = true;
                    }

                    const il::Instruction* vd = val < defs.size() ? defs[val] : nullptr;
                    const bool isNullishVal =
                        vd != nullptr && (vd->op == il::Op::ConstUndefined || vd->op == il::Op::ConstNull);

                    if (!isNullishVal) {
                        bool isSelfCopy = false;
                        const int32_t vk = viewKindForPropWrite(val, inst.keyIndex, isSelfCopy);
                        if (vk >= 0) {
                            if (pf.viewKind == kNoViewKind && !pf.viewConflict) pf.viewKind = vk;
                            else if (pf.viewKind != vk) {
                                pf.viewKind = kNoViewKind;
                                pf.viewConflict = true;
                            }
                        } else if (!isSelfCopy) {
                            pf.viewKind = kNoViewKind;
                            pf.viewConflict = true;
                        }

                        if (isArrayDef(val)) {
                            if (!pf.arrayConflict) pf.isArray = true;
                        } else if (!isSelfCopy) {
                            pf.isArray = false;
                            pf.arrayConflict = true;
                        }

                        const uint8_t nt = numTagOfDef(val);
                        if (nt != 0 && !isBigIntDef(val)) {
                            pf.numTagMask |= nt;
                        } else {
                            pf.nonNum = true;
                            if (isKnownNonNumDef(val)) pf.sawKnownNonNum = true;
                        }
                    } else {
                        pf.nonNum = true;
                        pf.sawKnownNonNum = true;
                    }

                    if (bi == 0 && thisParam != il::kNoValue && recv == thisParam) {
                        if (std::find(ctorKeys.begin(), ctorKeys.end(), inst.keyIndex) == ctorKeys.end()) {
                            const int32_t slot = physicalSlotForOrdinal(
                                static_cast<uint32_t>(ctorKeys.size()), ctorInlineCap);
                            ctorKeys.push_back(inst.keyIndex);
                            recordSlot(pf.slotCounts, pf.slotConflict, slot);
                        }
                    }
                } else if (inst.op == il::Op::ObjectLiteral && inst.immI32 >= 0 &&
                           static_cast<size_t>(inst.immI32) < module_.objectLiterals.size()) {
                    const auto& keys = module_.objectLiterals[inst.immI32].keys;
                    for (size_t k = 0; k < keys.size() && k < inst.operands.size(); ++k) {
                        PropFact& pf = propFacts_[keys[k]];
                        ++pf.writes;
                        const ValueId val = inst.operands[k];
                        const il::Instruction* vd = val < defs.size() ? defs[val] : nullptr;
                        if (vd != nullptr && (vd->op == il::Op::ConstUndefined || vd->op == il::Op::ConstNull)) {
                            pf.nonNum = true;
                            pf.sawKnownNonNum = true;
                            continue;
                        }
                        const int32_t vk = viewKindOfDef(val);
                        if (vk >= 0) {
                            if (pf.viewKind == kNoViewKind && !pf.viewConflict) pf.viewKind = vk;
                            else if (pf.viewKind != vk) {
                                pf.viewKind = kNoViewKind;
                                pf.viewConflict = true;
                            }
                        } else {
                            pf.viewKind = kNoViewKind;
                            pf.viewConflict = true;
                        }
                        if (isArrayDef(val)) {
                            if (!pf.arrayConflict) pf.isArray = true;
                        } else {
                            pf.isArray = false;
                            pf.arrayConflict = true;
                        }
                        const uint8_t nt = numTagOfDef(val);
                        if (nt != 0 && !isBigIntDef(val)) {
                            pf.numTagMask |= nt;
                        } else {
                            pf.nonNum = true;
                            if (isKnownNonNumDef(val)) pf.sawKnownNonNum = true;
                        }
                    }
                }
            }
        }
    }

    // 4. Propagate BigInt taint from module-env slots to readers.
    for (size_t f = 0; f < numFns; ++f) {
        if (fnHasBigInt_[f]) continue;
        const il::Function& fn = module_.functions[f];
        if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty()) continue;
        std::vector<int32_t> depths;
        computeModEnvDepths(fn, fnEnvDepthToMod_[f], depths);
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if ((inst.op == il::Op::EnvGet || inst.op == il::Op::EnvGetTdz) &&
                    !inst.operands.empty() && inst.operands[0] < depths.size() &&
                    depths[inst.operands[0]] >= 0 &&
                    depths[inst.operands[0]] == static_cast<int32_t>(inst.envDepth)) {
                    auto it = envSlots_.find(inst.envIndex);
                    if (it != envSlots_.end() && it->second.isBigInt) {
                        fnHasBigInt_[f] = 1;
                        break;
                    }
                }
            }
            if (fnHasBigInt_[f]) break;
        }
    }

    // 5. Sort property slot frequencies descending (tie-break ascending slot).
    for (auto& [keyIdx, pf] : propFacts_) {
        std::sort(pf.slotCounts.begin(), pf.slotCounts.end(), [](const auto& a, const auto& b) {
            if (a.second != b.second) return a.second > b.second;
            return a.first < b.first;
        });
    }
}

void StaticEvidence::selectEligibleFunctions() {
    const size_t numFns = module_.functions.size();
    eligible_.assign(numFns, 0);
    isHelper_.assign(numFns, 0);

    struct Candidate {
        uint32_t fn = 0;
        uint32_t score = 0;
        std::vector<uint32_t> loopCallees;
    };
    std::vector<Candidate> kernels;

    for (uint32_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module_.functions[f];
        if (!functionMaySpeculate(fn)) continue;
        if ((fn.descFlags & BRONZE_FN_DESC_TOPLEVEL) != 0) continue;
        if (countInsts(fn) > kMaxStaticFnInsts) continue;

        const Cfg cfg(fn);
        const DomTree dom(cfg);
        const LoopForest loops(cfg, dom);
        if (loops.loops().empty()) continue;

        std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
        std::vector<int32_t> depths;
        computeModEnvDepths(fn, fnEnvDepthToMod_[f], depths);
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.result != il::kNoValue && inst.result < defs.size()) defs[inst.result] = &inst;
            }
        }

        uint32_t loopSpecSites = 0;
        uint32_t maxDepth = 0;
        std::vector<uint32_t> callees;

        for (BlockId b = 0; b < fn.blocks.size(); ++b) {
            const uint32_t depth = loops.depth(b);
            if (depth == 0 || !mayPlaceResumePoint(fn, b)) continue;
            maxDepth = std::max(maxDepth, depth);
            const auto& insts = fn.blocks[b].instructions;
            for (uint32_t i = 0; i + 1 < insts.size(); ++i) {
                const il::Instruction& inst = insts[i];
                if (inst.op == il::Op::ElemGet || inst.op == il::Op::ElemSet) {
                    ++loopSpecSites;
                } else if (!fnHasBigInt_[f] && (isStrictNumericOp(inst.op) || inst.op == il::Op::Add)) {
                    ++loopSpecSites;
                } else if (inst.op == il::Op::Call && inst.calleeIndex < numFns) {
                    callees.push_back(inst.calleeIndex);
                    ++loopSpecSites;
                } else if (inst.op == il::Op::DynamicCall && inst.operands.size() >= 2 &&
                           inst.operands[0] < defs.size()) {
                    const il::Instruction* cd = defs[inst.operands[0]];
                    if (cd != nullptr &&
                        (cd->op == il::Op::CreateFunction || cd->op == il::Op::FunctionRef) &&
                        cd->calleeIndex < numFns) {
                        callees.push_back(cd->calleeIndex);
                        ++loopSpecSites;
                    } else if (cd != nullptr && (cd->op == il::Op::EnvGet || cd->op == il::Op::EnvGetTdz) &&
                               !cd->operands.empty() && cd->operands[0] < depths.size() &&
                               depths[cd->operands[0]] >= 0 &&
                               depths[cd->operands[0]] == static_cast<int32_t>(cd->envDepth)) {
                        auto it = envSlots_.find(cd->envIndex);
                        if (it != envSlots_.end() && it->second.writes == 1 &&
                            it->second.callee != kNoFunction) {
                            callees.push_back(it->second.callee);
                            ++loopSpecSites;
                        } else if (it != envSlots_.end() && it->second.writes == 1 &&
                                   it->second.mathIntrinsic >= 0) {
                            ++loopSpecSites;
                        }
                    }
                } else if (inst.op == il::Op::PropGet || inst.op == il::Op::PropSet) {
                    auto it = propFacts_.find(inst.keyIndex);
                    if (it != propFacts_.end() && !it->second.slotConflict &&
                        !it->second.protoOrAccessor && !it->second.slotCounts.empty()) {
                        ++loopSpecSites;
                    }
                } else if (inst.op == il::Op::MethodCall && !inst.operands.empty() &&
                           inst.operands[0] < defs.size() && inst.keyIndex < module_.keyConstants.size()) {
                    const il::Instruction* rd = defs[inst.operands[0]];
                    if (rd != nullptr && rd->op == il::Op::GlobalGet &&
                        rd->keyIndex < module_.keyConstants.size() &&
                        pinnedIntrinsicForKey(module_.keyConstants[rd->keyIndex],
                                              module_.keyConstants[inst.keyIndex]) >= 0) {
                        ++loopSpecSites;
                    }
                }
            }
        }
        if (loopSpecSites < 2) continue;
        kernels.push_back(Candidate{f, maxDepth * 16 + loopSpecSites, std::move(callees)});
    }

    std::stable_sort(kernels.begin(), kernels.end(), [](const Candidate& a, const Candidate& b) {
        return a.score > b.score;
    });

    size_t selectedKernels = 0;
    uint32_t totalInsts = 0;
    std::vector<uint32_t> helperQueue;
    for (const Candidate& c : kernels) {
        if (selectedKernels >= kMaxKernelFunctions || totalInsts >= kMaxKernelTotalInsts) break;
        if (eligible_[c.fn]) continue;
        const uint32_t fnInsts = countInsts(module_.functions[c.fn]);
        if (totalInsts > 0 && totalInsts + fnInsts > kMaxKernelTotalInsts) continue;
        eligible_[c.fn] = 1;
        ++selectedKernels;
        totalInsts += fnInsts;
        for (uint32_t callee : c.loopCallees) helperQueue.push_back(callee);
    }

    size_t selectedHelpers = 0;
    for (int hop = 0; hop < 2 && selectedHelpers < kMaxHelperFunctions; ++hop) {
        std::vector<uint32_t> nextQueue;
        for (uint32_t h : helperQueue) {
            if (selectedHelpers >= kMaxHelperFunctions) break;
            if (h >= numFns || eligible_[h]) continue;
            const il::Function& fn = module_.functions[h];
            if (!functionMaySpeculate(fn)) continue;
            if ((fn.descFlags & BRONZE_FN_DESC_TOPLEVEL) != 0) continue;
            const uint32_t hInsts = countInsts(fn);
            if (fn.blocks.size() > kMaxHelperBlocks || hInsts > kMaxHelperInsts) continue;
            eligible_[h] = 1;
            isHelper_[h] = 1;
            ++selectedHelpers;

            std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
            std::vector<int32_t> depths;
            computeModEnvDepths(fn, fnEnvDepthToMod_[h], depths);
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if (inst.result != il::kNoValue && inst.result < defs.size()) defs[inst.result] = &inst;
                }
            }
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if (inst.op == il::Op::Call && inst.calleeIndex < numFns) {
                        nextQueue.push_back(inst.calleeIndex);
                    } else if (inst.op == il::Op::DynamicCall && inst.operands.size() >= 2 &&
                               inst.operands[0] < defs.size()) {
                        const il::Instruction* cd = defs[inst.operands[0]];
                        if (cd != nullptr && (cd->op == il::Op::EnvGet || cd->op == il::Op::EnvGetTdz) &&
                            !cd->operands.empty() && cd->operands[0] < depths.size() &&
                            depths[cd->operands[0]] >= 0 &&
                            depths[cd->operands[0]] == static_cast<int32_t>(cd->envDepth)) {
                            auto it = envSlots_.find(cd->envIndex);
                            if (it != envSlots_.end() && it->second.writes == 1 &&
                                it->second.callee != kNoFunction) {
                                nextQueue.push_back(it->second.callee);
                            }
                        }
                    }
                }
            }
        }
        helperQueue = std::move(nextQueue);
    }
}

void StaticEvidence::propagateCallArgFacts() {
    const size_t numFns = module_.functions.size();
    std::vector<uint8_t> scanCaller(numFns, 0);
    for (uint32_t f = 0; f < numFns; ++f) {
        if (eligible_[f]) scanCaller[f] = 1;
    }
    for (int hop = 0; hop < 2; ++hop) {
        std::vector<uint8_t> nextScan = scanCaller;
        for (uint32_t f = 0; f < numFns; ++f) {
            if (scanCaller[f]) continue;
            const il::Function& fn = module_.functions[f];
            if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty() || countInsts(fn) > kMaxStaticFnInsts) continue;
            bool callsTarget = false;
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if ((inst.op == il::Op::Call || inst.op == il::Op::CreateFunction ||
                         inst.op == il::Op::FunctionRef) &&
                        inst.calleeIndex < numFns && scanCaller[inst.calleeIndex]) {
                        callsTarget = true;
                        break;
                    }
                    if (inst.op == il::Op::EnvGet || inst.op == il::Op::EnvGetTdz) {
                        auto it = envSlots_.find(inst.envIndex);
                        if (it != envSlots_.end() && it->second.writes == 1 &&
                            it->second.callee < numFns && scanCaller[it->second.callee]) {
                            callsTarget = true;
                            break;
                        }
                    }
                }
                if (callsTarget) break;
            }
            if (callsTarget) nextScan[f] = 1;
        }
        scanCaller = std::move(nextScan);
    }

    for (int round = 0; round < 3; ++round) {
        std::unordered_map<uint64_t, ArgFact> nextFacts;
        std::unordered_map<uint64_t, ClosureEnvSlotFact> nextClosureEnv;
        for (uint32_t f = 0; f < numFns; ++f) {
            if (!scanCaller[f]) continue;
            const il::Function& fn = module_.functions[f];
            const FunctionFacts facts = analyzeFunction(f);
            std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
            std::vector<std::pair<uint32_t, ValueId>> childClosures;
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if (inst.result != il::kNoValue && inst.result < defs.size()) defs[inst.result] = &inst;
                    if (inst.op == il::Op::CreateFunction && inst.calleeIndex < numFns &&
                        eligible_[inst.calleeIndex] && !inst.operands.empty() &&
                        inst.operands[0] < fn.valueCount) {
                        childClosures.emplace_back(inst.calleeIndex, inst.operands[0]);
                    }
                }
            }
            if (!childClosures.empty()) {
                for (const auto& [childFn, envVal] : childClosures) {
                    if (defs[envVal] == nullptr || defs[envVal]->op != il::Op::EnvCreate) continue;
                    for (const il::Block& b : fn.blocks) {
                        for (const il::Instruction& inst : b.instructions) {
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
                            const uint8_t vt =
                                val < facts.valTag.size() ? facts.valTag[val] : static_cast<uint8_t>(TagUnknown);
                            if ((vt == TagProvenInt || vt == TagProvenDouble) && !cf.tagConflict) {
                                if (cf.valTag == TagUnknown) cf.valTag = vt;
                                else if (cf.valTag != vt) cf.valTag = TagProvenDouble;
                            } else {
                                cf.valTag = TagUnknown;
                                cf.tagConflict = true;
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
                    } else {
                        continue;
                    }
                    if (callee >= numFns || !scanCaller[callee]) continue;
                    const il::Function& cf = module_.functions[callee];
                    const size_t dstBase = cf.firstSourceParam();
                    for (size_t a = firstArg; a < inst.operands.size(); ++a) {
                        const size_t pIdx = dstBase + (a - firstArg);
                        if (cf.blocks.empty() || pIdx >= cf.blocks[0].params.size()) break;
                        const ValueId arg = inst.operands[a];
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
                        const bool argNonNum =
                            (arg < facts.valTag.size() && facts.valTag[arg] == TagNonNumeric) ||
                            (arg < facts.mayBeNonNumeric.size() && facts.mayBeNonNumeric[arg] != 0) ||
                            (arg < facts.types.size() &&
                             (facts.types[arg] == il::Type::Bool || facts.types[arg] == il::Type::Str));
                        if (argNonNum) af.sawNonNumeric = true;
                    }
                }
            }
        }
        paramFacts_ = std::move(nextFacts);
        closureEnvFacts_ = std::move(nextClosureEnv);
    }
}

}  // namespace bronze::opt::speculate
