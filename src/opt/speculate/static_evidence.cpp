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

constexpr uint32_t kMaxStaticFnInsts = 3200;
constexpr uint32_t kMaxHelperInsts = 240;
constexpr uint32_t kMaxHelperBlocks = 40;
constexpr size_t kMaxKernelFunctionsJit = 128;
constexpr size_t kMaxHelperFunctionsJit = 128;
constexpr uint32_t kMaxKernelTotalInstsJit = 48000;
constexpr size_t kMaxKernelFunctionsAot = 512;
constexpr size_t kMaxHelperFunctionsAot = 2400;
constexpr uint32_t kMaxKernelTotalInstsAot = 120000;
constexpr uint32_t kMaxHelperTotalInstsAot = 64000;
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

StaticEvidence::StaticEvidence(const il::Module& module, uint32_t maxKernels, bool compactForJit,
                               bool allowNonLoopHelpers)
    : module_(module),
      maxKernels_(maxKernels),
      compactForJit_(compactForJit),
      allowNonLoopHelpers_(allowNonLoopHelpers) {
    scanModuleFacts();
    scanProtoMethods();
    scanConstructorsAndReturns();
    selectEligibleFunctions();
    propagateCallArgFacts();
    finalizeClosedShapes();
    buildUniqueKeyOwners();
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

uint8_t StaticEvidence::pinnedAtomicsTag(const std::string& globalName, const std::string& key, size_t argc,
                                         int32_t viewKind) const {
    if (!module_.atomicsPinned || globalName != "Atomics") return TagUnknown;
    const bool valid = (key == "load" && argc == 2) ||
                       ((key == "store" || key == "add" || key == "sub" || key == "and" ||
                         key == "or" || key == "xor" || key == "exchange") && argc == 3) ||
                       (key == "compareExchange" && argc == 4);
    if (!valid) return TagUnknown;
    if (viewKind == BRONZE_ABI_TA_KIND_INT32) return TagProvenInt;
    if (viewKind == BRONZE_ABI_TA_KIND_UINT32) return key == "store" ? TagProvenInt : TagProvenDouble;
    return TagUnknown;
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
    std::vector<std::pair<uint32_t, uint32_t>> propViewCopies;  // (dstKey, srcKey)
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
                if (m == "subarray" || m == "slice" || m == "fill") {
                    return self(self, d.operands[0], depth + 1);
                }
                if (m == "encode") {
                    return BRONZE_ABI_TA_KIND_UINT8;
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
            const il::Instruction* d = defs[v];
            if (d->op == il::Op::ArrayLiteral || d->op == il::Op::CreateArray) return true;
            if (d->op == il::Op::Construct && !d->operands.empty() && d->operands[0] < defs.size()) {
                const il::Instruction* c = defs[d->operands[0]];
                if (c != nullptr && c->op == il::Op::GlobalGet &&
                    c->keyIndex < module_.keyConstants.size() &&
                    module_.keyConstants[c->keyIndex] == "Array") {
                    return true;
                }
            }
            return false;
        };

        auto isStringDef = [&](ValueId v) -> bool {
            if (v >= defs.size() || defs[v] == nullptr) return false;
            const il::Instruction* d = defs[v];
            if (d->type == il::Type::Str) return true;
            if (d->op == il::Op::ConcatEnd || d->op == il::Op::ConcatN) return true;
            if (d->op == il::Op::Box && d->boxType == il::Type::Str) return true;
            if (d->op == il::Op::MethodCall && !d->operands.empty() && d->keyIndex < module_.keyConstants.size()) {
                const std::string& m = module_.keyConstants[d->keyIndex];
                if (m == "join" || m == "fromCharCode") return true;
            }
            if (d->op == il::Op::Call && d->calleeIndex < numFns && module_.functions[d->calleeIndex].isExternal) {
                const std::string& cn = module_.functions[d->calleeIndex].name;
                if (cn == "bronze_fast_array_join" || cn == "bronze_fast_string_slice" ||
                    cn == "bronze_fast_string_substring" || cn == "bronze_fast_string_trim") {
                    return true;
                }
            }
            if (d->op == il::Op::DynamicCall && !d->operands.empty() && d->operands[0] < defs.size()) {
                const il::Instruction* c = defs[d->operands[0]];
                if (c != nullptr && c->op == il::Op::GlobalGet && c->keyIndex < module_.keyConstants.size() &&
                    module_.keyConstants[c->keyIndex] == "String") {
                    return true;
                }
            }
            return false;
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
                if (d.op != il::Op::UShr) return kTagInt;
                if (d.operands.size() == 2 && d.operands[1] < defs.size() && defs[d.operands[1]] != nullptr) {
                    const il::Instruction* sh = defs[d.operands[1]];
                    if (sh->op == il::Op::Box && !sh->operands.empty() && sh->operands[0] < defs.size()) {
                        sh = defs[sh->operands[0]];
                    }
                    if (sh != nullptr &&
                        ((sh->op == il::Op::ConstI32 && (sh->immI32 & 31) != 0) ||
                         (sh->op == il::Op::ConstF64 && isInt32Constant(sh->immF64) &&
                          (static_cast<int32_t>(sh->immF64) & 31) != 0))) {
                        return kTagInt;
                    }
                }
                return kTagDouble;
            }
            if (!fnHasBigInt_[f] && isStrictNumericOp(d.op)) {
                return kTagDouble;
            }
            return 0;
        };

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

                    if (isStringDef(val)) {
                        if (!sf.stringConflict) sf.isString = true;
                    } else {
                        sf.isString = false;
                        sf.stringConflict = true;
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
                    const ValueId val = inst.operands[1];

                    // Plain data defaults on `Foo.prototype.x = val` do not
                    // poison `ShapeHasOwn` (which dynamically checks that `x`
                    // is an own data slot on the receiver, falling back to the
                    // generic IC for inherited reads/writes). Only accessor
                    // definitions (`DefineAccessor`) set `protoOrAccessor`.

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
                            if (vd != nullptr && vd->op == il::Op::PropGet &&
                                vd->keyIndex < module_.keyConstants.size()) {
                                propViewCopies.emplace_back(inst.keyIndex, vd->keyIndex);
                            } else if (vd != nullptr) {
                                pf.viewKind = kNoViewKind;
                                pf.viewConflict = true;
                            }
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

    // 3b. Resolve deferred property-to-property view copies (e.g. `state.lencode = state.lendyn`).
    for (int round = 0; round < 2; ++round) {
        for (const auto& [dstKey, srcKey] : propViewCopies) {
            PropFact& dst = propFacts_[dstKey];
            auto sit = propFacts_.find(srcKey);
            if (sit != propFacts_.end() && !sit->second.viewConflict && sit->second.viewKind >= 0) {
                if (dst.viewKind == kNoViewKind && !dst.viewConflict) {
                    dst.viewKind = sit->second.viewKind;
                } else if (dst.viewKind != sit->second.viewKind) {
                    dst.viewKind = kNoViewKind;
                    dst.viewConflict = true;
                }
            } else if (round == 1) {
                dst.viewKind = kNoViewKind;
                dst.viewConflict = true;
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
    fnHasLoops_.assign(numFns, 0);
    eligible_.assign(numFns, 0);
    isHelper_.assign(numFns, 0);
    calledInLoop_.assign(numFns, 0);

    struct Candidate {
        uint32_t fn = 0;
        uint32_t score = 0;
        std::vector<uint32_t> loopCallees;
    };
    std::vector<Candidate> kernels;

    for (uint32_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module_.functions[f];
        if (!functionMaySpeculate(fn)) continue;
        const uint32_t maxFnInsts = compactForJit_ ? 2800u : kMaxStaticFnInsts;
        const uint32_t fnInstCount = countInsts(fn);
        if (fnInstCount > maxFnInsts) continue;

        const Cfg cfg(fn);
        const DomTree dom(cfg);
        const LoopForest loops(cfg, dom);
        const bool hasLoops = !loops.loops().empty();
        if (hasLoops) fnHasLoops_[f] = 1;
        if (!hasLoops && (fn.descFlags & BRONZE_FN_DESC_TOPLEVEL) != 0) continue;
        if (!hasLoops && (!allowNonLoopHelpers_ || compactForJit_ || fnInstCount < 8 || fnInstCount > 400)) continue;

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
            if (hasLoops && depth == 0) continue;
            const bool canSpecBlock = mayPlaceResumePoint(fn, b);
            if (canSpecBlock) maxDepth = std::max(maxDepth, depth);
            const auto& insts = fn.blocks[b].instructions;
            for (uint32_t i = 0; i + 1 < insts.size(); ++i) {
                const il::Instruction& inst = insts[i];
                if (!canSpecBlock) {
                    uint32_t dummySites = 0;
                    collectCallTargets(inst, defs, depths, callees, dummySites);
                    continue;
                }
                if (inst.op == il::Op::ElemGet || inst.op == il::Op::ElemSet) {
                    ++loopSpecSites;
                } else if (!fnHasBigInt_[f] && (isStrictNumericOp(inst.op) || inst.op == il::Op::Add)) {
                    ++loopSpecSites;
                } else if (inst.op == il::Op::PropGet || inst.op == il::Op::PropSet) {
                    auto it = propFacts_.find(inst.keyIndex);
                    if (it != propFacts_.end() &&
                        ((!it->second.slotConflict && !it->second.protoOrAccessor &&
                          !it->second.slotCounts.empty()) ||
                         (inst.op == il::Op::PropGet && it->second.writes > 0 &&
                          ((it->second.viewKind >= 0 && !it->second.viewConflict) ||
                           (it->second.isArray && !it->second.arrayConflict) ||
                           (!it->second.sawKnownNonNum && it->second.numTagMask != 0 && !fnHasBigInt_[f]))))) {
                        ++loopSpecSites;
                    }
                } else {
                    collectCallTargets(inst, defs, depths, callees, loopSpecSites);
                }
            }
        }
        if (hasLoops) {
            for (uint32_t c : callees) {
                if (c < numFns) calledInLoop_[c] = 1;
            }
            if (loopSpecSites < 2) continue;
            kernels.push_back(Candidate{f, maxDepth * 16 + loopSpecSites, std::move(callees)});
        } else {
            if (loopSpecSites < 4) continue;
            isHelper_[f] = 1;
            kernels.push_back(Candidate{f, loopSpecSites, std::move(callees)});
        }
    }

    std::stable_sort(kernels.begin(), kernels.end(), [](const Candidate& a, const Candidate& b) {
        return a.score > b.score;
    });

    const size_t kernelCap =
        maxKernels_ != 0 ? static_cast<size_t>(maxKernels_)
                         : (compactForJit_ ? kMaxKernelFunctionsJit : kMaxKernelFunctionsAot);
    const uint32_t maxTotalInsts = compactForJit_ ? kMaxKernelTotalInstsJit : kMaxKernelTotalInstsAot;
    const size_t helperCap = compactForJit_ ? kMaxHelperFunctionsJit : kMaxHelperFunctionsAot;
    const uint32_t maxHelperTotalInsts = compactForJit_ ? UINT32_MAX : kMaxHelperTotalInstsAot;
    const int maxHelperHops = compactForJit_ ? 2 : 4;
    size_t selectedKernels = 0;
    uint32_t totalInsts = 0;
    std::vector<uint32_t> helperQueue;
    for (const Candidate& c : kernels) {
        if (selectedKernels >= kernelCap || totalInsts >= maxTotalInsts) break;
        if (eligible_[c.fn]) continue;
        const uint32_t fnInsts = countInsts(module_.functions[c.fn]);
        if (totalInsts > 0 && totalInsts + fnInsts > maxTotalInsts) continue;
        eligible_[c.fn] = 1;
        ++selectedKernels;
        totalInsts += fnInsts;
        for (uint32_t callee : c.loopCallees) helperQueue.push_back(callee);
    }
    if (compactForJit_) {
        for (uint32_t f = 0; f < numFns; ++f) {
            if (calledInLoop_[f] && !eligible_[f]) helperQueue.push_back(f);
        }
    }

    size_t selectedHelpers = 0;
    uint32_t helperTotalInsts = 0;
    auto trySelectHelper = [&](uint32_t h, std::vector<uint32_t>* nextQueue) -> bool {
        if (selectedHelpers >= helperCap || helperTotalInsts >= maxHelperTotalInsts) return false;
        if (h >= numFns || eligible_[h]) return true;
        const il::Function& fn = module_.functions[h];
        if (!functionMaySpeculate(fn)) return true;
        if ((fn.descFlags & BRONZE_FN_DESC_TOPLEVEL) != 0) return true;
        const uint32_t hInsts = countInsts(fn);
        if (fn.blocks.size() > kMaxHelperBlocks || hInsts > kMaxHelperInsts) return true;
        if (helperTotalInsts > 0 && helperTotalInsts + hInsts > maxHelperTotalInsts) return true;
        eligible_[h] = 1;
        isHelper_[h] = 1;
        ++selectedHelpers;
        helperTotalInsts += hInsts;
        if (nextQueue != nullptr) {
            std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
            std::vector<int32_t> depths;
            computeModEnvDepths(fn, fnEnvDepthToMod_[h], depths);
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    if (inst.result != il::kNoValue && inst.result < defs.size()) defs[inst.result] = &inst;
                }
            }
            uint32_t dummySites = 0;
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& inst : b.instructions) {
                    collectCallTargets(inst, defs, depths, *nextQueue, dummySites);
                }
            }
        }
        return true;
    };

    // For standalone AOT, seed compact class accessors/methods first (tiny cost,
    // high inlining value, e.g. getters/setters and 15-30 inst dispatch helpers),
    // then run multi-hop BFS from selected kernels and seeded helpers.
    if (!compactForJit_) {
        std::vector<uint32_t> instMembers;
        std::vector<uint32_t> otherMembers;
        for (const StaticClass& sc : staticClasses_) {
            auto pushAll = [&](const std::unordered_map<uint32_t, uint32_t>& tbl, uint32_t maxInst) {
                for (const auto& [k, fnIdx] : tbl) {
                    (void)k;
                    if (fnIdx < numFns && !eligible_[fnIdx] && countInsts(module_.functions[fnIdx]) <= maxInst) {
                        (sc.instantiated ? instMembers : otherMembers).push_back(fnIdx);
                    }
                }
            };
            pushAll(sc.getters, sc.instantiated ? 32u : 16u);
            pushAll(sc.setters, sc.instantiated ? 32u : 16u);
            pushAll(sc.methods, sc.instantiated ? 32u : 20u);
        }
        auto sortBySize = [&](std::vector<uint32_t>& v) {
            std::stable_sort(v.begin(), v.end(), [&](uint32_t a, uint32_t b) {
                return countInsts(module_.functions[a]) < countInsts(module_.functions[b]);
            });
        };
        sortBySize(instMembers);
        sortBySize(otherMembers);
        for (uint32_t m : instMembers) {
            if (helperTotalInsts >= 28000 || !trySelectHelper(m, &helperQueue)) break;
        }
        for (uint32_t m : otherMembers) {
            if (helperTotalInsts >= 36000 || !trySelectHelper(m, &helperQueue)) break;
        }
    }

    for (int hop = 0; hop < maxHelperHops && selectedHelpers < helperCap && helperTotalInsts < maxHelperTotalInsts; ++hop) {
        if (!compactForJit_) {
            std::stable_sort(helperQueue.begin(), helperQueue.end(), [&](uint32_t a, uint32_t b) {
                const uint32_t ia = a < numFns ? countInsts(module_.functions[a]) : UINT32_MAX;
                const uint32_t ib = b < numFns ? countInsts(module_.functions[b]) : UINT32_MAX;
                return ia < ib;
            });
        }
        std::vector<uint32_t> nextQueue;
        for (uint32_t h : helperQueue) {
            if (!trySelectHelper(h, &nextQueue)) break;
        }
        if (hop == 0 && !compactForJit_) {
            for (uint32_t f = 0; f < numFns; ++f) {
                if (calledInLoop_[f] && !eligible_[f]) nextQueue.push_back(f);
            }
        }
        helperQueue = std::move(nextQueue);
    }
}

std::set<std::string> StaticEvidence::provenNumberSlotKeys() const {
    std::unordered_set<uint32_t> ctorFieldKeys;
    for (const StaticClass& sc : staticClasses_) {
        if (sc.ctorFn < module_.functions.size() && sc.instantiated) {
            for (uint32_t ki : sc.orderedKeys) ctorFieldKeys.insert(ki);
        }
    }
    std::set<std::string> out;
    for (const auto& [keyIdx, pf] : propFacts_) {
        if (keyIdx >= module_.keyConstants.size()) continue;
        const uint32_t minWrites = ctorFieldKeys.count(keyIdx) != 0 ? 1u : 2u;
        if (pf.writes < minWrites || pf.nonNum || pf.sawKnownNonNum || pf.protoOrAccessor || pf.numTagMask == 0) {
            continue;
        }
        const std::string& name = module_.keyConstants[keyIdx];
        if (!name.empty() && name != "length" && name != "prototype" && name != "__proto__") {
            out.insert(name);
        }
    }
    return out;
}

bool StaticEvidence::hasInstantiatedSiblingSubclasses(uint32_t keyIndex, uint32_t observedCallee) const {
    auto oit = methodOwnerClass_.find(observedCallee);
    if (oit != methodOwnerClass_.end()) {
        StaticClassId root = oit->second;
        while (staticClasses_[root].parent != kNoStaticClass) root = staticClasses_[root].parent;
        if (staticClasses_[root].hasSubclasses) return true;
    }
    auto mit = protoMethods_.find(keyIndex);
    if (mit != protoMethods_.end() && !mit->second.conflict && mit->second.callees.size() >= 2) {
        return true;
    }
    return false;
}

std::vector<uint32_t> StaticEvidence::siblingMethodCallees(uint32_t keyIndex, uint32_t observedCallee) const {
    std::vector<uint32_t> out;
    auto mit = protoMethods_.find(keyIndex);
    if (mit != protoMethods_.end() && !mit->second.conflict) {
        for (uint32_t c : mit->second.callees) {
            if (c != observedCallee && std::find(out.begin(), out.end(), c) == out.end()) {
                out.push_back(c);
            }
        }
    }
    return out;
}

}  // namespace bronze::opt::speculate
