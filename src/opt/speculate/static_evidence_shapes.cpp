// Cross-function static class shape hierarchy, inheritance prefixes,
// conditional trailing constructor fields, child-field class propagation,
// and class-aware property/method site planning.

#include "opt/speculate/static_evidence.h"

#include <algorithm>
#include <map>
#include <unordered_set>

#include "abi/bronze_abi.h"
#include "il/il_op.h"
#include "opt/core/cfg.h"
#include "opt/core/loops.h"
#include "opt/core/shape_key.h"
#include "opt/speculate/policy.h"

namespace bronze::opt::speculate {

namespace {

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

void recordSlotLocal(std::vector<std::pair<int32_t, uint32_t>>& slots, bool& conflict, int32_t slot) {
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

bool isThisVal(ValueId v, ValueId thisParam, ValueId effectiveThis) {
    return v != il::kNoValue && (v == thisParam || v == effectiveThis);
}

std::vector<uint32_t> blockThisKeys(const il::Module& mod, const il::Block& b,
                                    ValueId thisParam, ValueId effectiveThis) {
    std::vector<uint32_t> out;
    for (const il::Instruction& inst : b.instructions) {
        if (inst.op == il::Op::PropSet && inst.operands.size() >= 2 &&
            inst.keyIndex < mod.keyConstants.size() &&
            isThisVal(inst.operands[0], thisParam, effectiveThis) &&
            isNamedKey(mod.keyConstants[inst.keyIndex])) {
            if (std::find(out.begin(), out.end(), inst.keyIndex) == out.end()) {
                out.push_back(inst.keyIndex);
            }
        }
    }
    return out;
}

bool isCleanShapeToken(std::string_view s, bool isKey) {
    if (s.empty() || s == "@@symbol") return false;
    if (isKey && (s == "__proto__" || s == "prototype" || s == "constructor")) return false;
    if (!isKey && (s == "Object" || s == "Array" || s == "Function" || s == "null" || s == "?")) return false;
    if (isKey && (s.front() == '!' || s.front() == '&' || s.front() == '%')) return false;
    for (char c : s) {
        if (c == ',' || c == '{' || c == '}' || (!isKey && (c == '#' || c == '^'))) return false;
    }
    return true;
}

}  // namespace

void StaticEvidence::buildStaticClasses(const std::vector<uint8_t>& mayBeConstructor,
                                        const std::vector<uint8_t>& installedAsMethod) {
    const size_t numFns = module_.functions.size();
    staticClasses_.clear();
    ctorToClass_.clear();
    litTemplateToClass_.clear();
    methodOwnerClass_.clear();

    // 1. Intern ObjectLiteral templates as deduplicated StaticClasses.
    std::map<std::pair<uint32_t, std::vector<uint32_t>>, StaticClassId> seenLits;
    for (uint32_t li = 0; li < module_.objectLiterals.size(); ++li) {
        const auto& lit = module_.objectLiterals[li];
        if (lit.keys.empty()) continue;
        StaticClass sc;
        sc.inlineCap = clampInlineCap(lit.inlineSlots);
        sc.instantiated = true;
        for (size_t k = 0; k < lit.keys.size(); ++k) {
            const uint32_t keyIdx = lit.keys[k];
            if (keyIdx >= module_.keyConstants.size() || !isNamedKey(module_.keyConstants[keyIdx])) continue;
            sc.orderedKeys.push_back(keyIdx);
            sc.fieldSlots[keyIdx] = physicalSlotForOrdinal(static_cast<uint32_t>(k), sc.inlineCap);
        }
        if (sc.orderedKeys.empty()) continue;
        auto [it, fresh] = seenLits.emplace(std::make_pair(sc.inlineCap, sc.orderedKeys), kNoStaticClass);
        if (!fresh) { litTemplateToClass_[li] = it->second; continue; }
        bool keysClean = sc.orderedKeys.size() >= 4 && sc.orderedKeys.size() <= 16;
        for (uint32_t ki : sc.orderedKeys) {
            if (ki >= module_.keyConstants.size() || !isCleanShapeToken(module_.keyConstants[ki], true)) { keysClean = false; break; }
        }
        if (keysClean) { sc.protoName = "Object"; sc.closedShape = true; }
        const StaticClassId cid = static_cast<StaticClassId>(staticClasses_.size());
        staticClasses_.push_back(std::move(sc));
        it->second = cid;
        litTemplateToClass_[li] = cid;
    }

    // 2. Discover inheritance links (`super(...)` via ClassDecl/SetProto or `Base.call(this, ...)`),
    //    including CJS-wrapped exports (`module.exports = Ctor` + `getDefaultExportFromCjs`),
    //    instantiated constructors (`new C(...)`), and constructor function table.
    const std::unordered_map<uint32_t, uint32_t> envResolvedCtor = resolveCjsEnvCtors();
    std::unordered_map<uint32_t, uint32_t> baseCtorOf;
    std::unordered_set<uint32_t> instantiatedCtors;
    std::vector<uint32_t> ctors;

    auto resolveFnIn = [&](ValueId v, const std::vector<const il::Instruction*>& defs,
                           const std::vector<int32_t>& depths) -> uint32_t {
        if (v >= defs.size() || defs[v] == nullptr) return kNoFunction;
        const il::Instruction* d = defs[v];
        if ((d->op == il::Op::CreateFunction || d->op == il::Op::FunctionRef) && d->calleeIndex < numFns) {
            return d->calleeIndex;
        }
        if ((d->op == il::Op::EnvGet || d->op == il::Op::EnvGetTdz) && !d->operands.empty() &&
            d->operands[0] < depths.size() && depths[d->operands[0]] >= 0 &&
            depths[d->operands[0]] == static_cast<int32_t>(d->envDepth)) {
            auto it = envSlots_.find(d->envIndex);
            if (it != envSlots_.end() && !it->second.calleeConflict && it->second.callee < numFns) {
                return it->second.callee;
            }
            if (auto eit = envResolvedCtor.find(d->envIndex); eit != envResolvedCtor.end()) {
                return eit->second;
            }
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
        const ValueId thisParam =
            (fn.needsThis && static_cast<size_t>(fn.needsEnv) < fn.params.size())
                ? static_cast<ValueId>(fn.needsEnv)
                : il::kNoValue;

        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op == il::Op::Construct && !inst.operands.empty()) {
                    const uint32_t c = resolveFnIn(inst.operands[0], defs, depths);
                    if (c < numFns) instantiatedCtors.insert(c);
                } else if (inst.op == il::Op::ClassExtend && inst.operands.size() >= 2) {
                    const uint32_t derived = resolveFnIn(inst.operands[0], defs, depths);
                    const uint32_t base = resolveFnIn(inst.operands[1], defs, depths);
                    if (derived < numFns && base < numFns && derived != base) {
                        baseCtorOf[derived] = base;
                    }
                } else if (inst.op == il::Op::MethodCall && inst.operands.size() >= 3 &&
                           inst.keyIndex < module_.keyConstants.size() &&
                           module_.keyConstants[inst.keyIndex] == "setPrototypeOf") {
                    uint32_t derived = resolveFnIn(inst.operands[1], defs, depths);
                    uint32_t base = resolveFnIn(inst.operands[2], defs, depths);
                    if (derived == kNoFunction && inst.operands[1] < defs.size() && defs[inst.operands[1]] &&
                        defs[inst.operands[1]]->op == il::Op::PropGet &&
                        defs[inst.operands[1]]->keyIndex < module_.keyConstants.size() &&
                        module_.keyConstants[defs[inst.operands[1]]->keyIndex] == "prototype" &&
                        !defs[inst.operands[1]]->operands.empty()) {
                        derived = resolveFnIn(defs[inst.operands[1]]->operands[0], defs, depths);
                    }
                    if (base == kNoFunction && inst.operands[2] < defs.size() && defs[inst.operands[2]] &&
                        defs[inst.operands[2]]->op == il::Op::PropGet &&
                        defs[inst.operands[2]]->keyIndex < module_.keyConstants.size() &&
                        module_.keyConstants[defs[inst.operands[2]]->keyIndex] == "prototype" &&
                        !defs[inst.operands[2]]->operands.empty()) {
                        base = resolveFnIn(defs[inst.operands[2]]->operands[0], defs, depths);
                    }
                    if (derived < numFns && base < numFns && derived != base) {
                        baseCtorOf[derived] = base;
                    }
                } else if (inst.op == il::Op::PropSet && inst.operands.size() >= 2 &&
                           inst.keyIndex < module_.keyConstants.size() &&
                           module_.keyConstants[inst.keyIndex] == "prototype" &&
                           inst.operands[1] < defs.size() && defs[inst.operands[1]] &&
                           defs[inst.operands[1]]->op == il::Op::MethodCall &&
                           defs[inst.operands[1]]->operands.size() >= 2 &&
                           defs[inst.operands[1]]->keyIndex < module_.keyConstants.size() &&
                           module_.keyConstants[defs[inst.operands[1]]->keyIndex] == "create") {
                    // ES5 `Derived.prototype = Object.create(Base.prototype)`
                    const uint32_t derived = resolveFnIn(inst.operands[0], defs, depths);
                    const ValueId arg0 = defs[inst.operands[1]]->operands[1];
                    if (derived < numFns && arg0 < defs.size() && defs[arg0] &&
                        defs[arg0]->op == il::Op::PropGet &&
                        defs[arg0]->keyIndex < module_.keyConstants.size() &&
                        module_.keyConstants[defs[arg0]->keyIndex] == "prototype" &&
                        !defs[arg0]->operands.empty()) {
                        const uint32_t base = resolveFnIn(defs[arg0]->operands[0], defs, depths);
                        if (base < numFns && derived != base) baseCtorOf[derived] = base;
                    }
                } else if (inst.op == il::Op::MethodCall && inst.operands.size() >= 2 &&
                           inst.keyIndex < module_.keyConstants.size() &&
                           module_.keyConstants[inst.keyIndex] == "call" &&
                           thisParam != il::kNoValue && inst.operands[1] == thisParam) {
                    const uint32_t base = resolveFnIn(inst.operands[0], defs, depths);
                    if (base < numFns && base != f) baseCtorOf[f] = base;
                }
            }
        }
        if (mayBeConstructor[f] && (!installedAsMethod[f] || (fn.fnFlags & BRONZE_ABI_FN_FLAG_CLASS_CTOR) != 0)) {
            ctors.push_back(f);
        }
    }

    // 3. Extract constructor own-slot prefixes in up to 4 topological passes (bases before derived),
    //    then 4 opaque-base passes so subclasses of external/opaque bases (e.g. `Container extends EventEmitter`)
    //    still register their methods, accessors, and child-field classes without guessing own slots.
    auto extractCtor = [&](uint32_t f, bool allowOpaqueBase) -> bool {
        if (ctorToClass_.count(f) != 0) return false;
        const il::Function& fn = module_.functions[f];
        if (!fn.needsThis || fn.blocks.empty()) return false;
        const size_t thisIdx = static_cast<size_t>(fn.needsEnv);
        if (thisIdx >= fn.params.size()) return false;
        const ValueId thisParam = static_cast<ValueId>(thisIdx);

        StaticClassId parentCid = kNoStaticClass;
        bool hasOpaqueBase = false;
        std::vector<uint32_t> orderedKeys;
        uint32_t inlineCap = clampInlineCap(
            (fn.fnFlags >> BRONZE_ABI_FN_INLINE_SLOTS_SHIFT) & BRONZE_ABI_FN_INLINE_SLOTS_MASK);

        bool hasSuperOrBaseCall = false;
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op == il::Op::SuperCall) hasSuperOrBaseCall = true;
                if (inst.op == il::Op::MethodCall && inst.operands.size() >= 2 &&
                    inst.keyIndex < module_.keyConstants.size() &&
                    (module_.keyConstants[inst.keyIndex] == "call" ||
                     module_.keyConstants[inst.keyIndex] == "apply") &&
                    inst.operands[1] == thisParam) {
                    hasSuperOrBaseCall = true;
                }
            }
        }

        if (auto bit = baseCtorOf.find(f); bit != baseCtorOf.end()) {
            auto pit = ctorToClass_.find(bit->second);
            if (pit == ctorToClass_.end()) return false;  // wait for base pass
            parentCid = pit->second;
            hasOpaqueBase = staticClasses_[parentCid].hasOpaqueBase;
            if (!hasOpaqueBase) {
                orderedKeys = staticClasses_[parentCid].orderedKeys;
                inlineCap = std::max(inlineCap, staticClasses_[parentCid].inlineCap);
            }
        } else if (hasSuperOrBaseCall) {
            if (!allowOpaqueBase) return false;
            hasOpaqueBase = true;
        }

        std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.result != il::kNoValue && inst.result < defs.size()) defs[inst.result] = &inst;
            }
        }
        ValueId effectiveThis = thisParam;
        BlockId startBlock = 0;
        const il::Block& b0 = fn.blocks[0];
        if (!b0.instructions.empty() && b0.instructions.back().op == il::Op::Branch) {
            const il::Instruction& br = b0.instructions.back();
            if (!br.operands.empty() && br.operands[0] < defs.size() && defs[br.operands[0]] &&
                defs[br.operands[0]]->op == il::Op::IsObject && !defs[br.operands[0]]->operands.empty() &&
                defs[br.operands[0]]->operands[0] == thisParam && br.target.block < fn.blocks.size() &&
                br.elseTarget.block < fn.blocks.size() && br.target.args.size() == 1 &&
                br.target.args[0] == thisParam) {
                const il::Block& bJoin = fn.blocks[br.target.block];
                const il::Block& bBox = fn.blocks[br.elseTarget.block];
                if (!bJoin.params.empty() && !bBox.instructions.empty() &&
                    bBox.instructions.back().op == il::Op::Jump &&
                    bBox.instructions.back().target.block == br.target.block) {
                    effectiveThis = bJoin.params[0].id;
                    startBlock = br.target.block;
                }
            }
        }

        auto appendKey = [&](std::vector<uint32_t>& keys, uint32_t keyIdx, bool recordProp) {
            if (std::find(keys.begin(), keys.end(), keyIdx) != keys.end()) return;
            const int32_t slot = physicalSlotForOrdinal(static_cast<uint32_t>(keys.size()), inlineCap);
            keys.push_back(keyIdx);
            if (recordProp) {
                PropFact& pf = propFacts_[keyIdx];
                recordSlotLocal(pf.slotCounts, pf.slotConflict, slot);
            }
        };

        std::vector<uint32_t> conditionalTrailing;
        std::vector<uint8_t> visited(fn.blocks.size(), 0);
        bool straightToRet = false;
        bool ctorUnsafe = hasOpaqueBase;
        ValueId thisEnvVal = il::kNoValue;
        uint32_t thisEnvIdx = UINT32_MAX;
        auto isThisOrCaptured = [&](ValueId v) -> bool {
            if (isThisVal(v, thisParam, effectiveThis)) return true;
            if (thisEnvVal != il::kNoValue && v < defs.size() && defs[v] != nullptr &&
                defs[v]->op == il::Op::EnvGet && defs[v]->envDepth == 0 &&
                !defs[v]->operands.empty() && defs[v]->operands[0] == thisEnvVal &&
                defs[v]->envIndex == thisEnvIdx) {
                return true;
            }
            return false;
        };
        BlockId cur = startBlock;
        for (uint32_t steps = 0; !hasOpaqueBase && steps < 64 && cur < fn.blocks.size() && !visited[cur]; ++steps) {
            visited[cur] = 1;
            const il::Block& b = fn.blocks[cur];
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op == il::Op::SuperCall && inst.result != il::kNoValue) {
                    effectiveThis = inst.result;
                    ctorUnsafe = true;
                    continue;
                }
                if (inst.op == il::Op::EnvSet && inst.envDepth == 0 && inst.operands.size() >= 2 &&
                    isThisVal(inst.operands[1], thisParam, effectiveThis) &&
                    inst.operands[0] < defs.size() && defs[inst.operands[0]] != nullptr &&
                    defs[inst.operands[0]]->op == il::Op::EnvCreate) {
                    thisEnvVal = inst.operands[0];
                    thisEnvIdx = inst.envIndex;
                    continue;
                }
                if (inst.op == il::Op::PropSet && inst.operands.size() >= 2 &&
                    inst.keyIndex < module_.keyConstants.size() &&
                    isThisOrCaptured(inst.operands[0]) &&
                    isNamedKey(module_.keyConstants[inst.keyIndex])) {
                    const int32_t mode = il::writeMode(inst);
                    if (mode != il::kWriteSloppy && mode != il::kWriteStrict && mode != il::kWriteDefine) {
                        ctorUnsafe = true;
                    }
                    appendKey(orderedKeys, inst.keyIndex, parentCid != kNoStaticClass);
                    continue;
                }
                if (inst.op == il::Op::PropDelete || inst.op == il::Op::ElemDelete ||
                    inst.op == il::Op::DefineOwnAttr || inst.op == il::Op::AccessorDef ||
                    inst.op == il::Op::AccessorDefComputed || inst.op == il::Op::ElemSet ||
                    inst.op == il::Op::Call || inst.op == il::Op::DynamicCall || inst.op == il::Op::MethodCall) {
                    for (ValueId opv : inst.operands) {
                        if (isThisOrCaptured(opv)) {
                            ctorUnsafe = true;
                            break;
                        }
                    }
                }
            }
            if (b.instructions.empty()) break;
            const il::Instruction& term = b.instructions.back();
            if (term.op == il::Op::Ret) {
                if (term.operands.empty() || isThisVal(term.operands[0], thisParam, effectiveThis)) {
                    straightToRet = true;
                } else {
                    const ValueId rv = term.operands[0];
                    if (rv < defs.size() && defs[rv] != nullptr && defs[rv]->op == il::Op::ConstUndefined) {
                        straightToRet = true;
                    }
                }
                break;
            }
            if (term.op == il::Op::Jump) {
                cur = term.target.block;
                continue;
            }
            if (term.op == il::Op::Branch) {
                const BlockId t1 = term.target.block;
                const BlockId t2 = term.elseTarget.block;
                if (t1 >= fn.blocks.size() || t2 >= fn.blocks.size()) break;
                auto jumpTarget = [&](BlockId blk) -> BlockId {
                    const auto& bi = fn.blocks[blk].instructions;
                    return (!bi.empty() && bi.back().op == il::Op::Jump) ? bi.back().target.block : il::kNoBlock;
                };
                const BlockId j1 = jumpTarget(t1);
                const BlockId j2 = jumpTarget(t2);
                const auto k1 = blockThisKeys(module_, fn.blocks[t1], thisParam, effectiveThis);
                const auto k2 = blockThisKeys(module_, fn.blocks[t2], thisParam, effectiveThis);
                auto endsThrow = [&](BlockId blk) {
                    const auto& bi = fn.blocks[blk].instructions;
                    return !bi.empty() && bi.back().op == il::Op::Throw;
                };
                if ((j1 == t2 || endsThrow(t1)) && k1.empty()) { cur = t2; continue; }
                if ((j2 == t1 || endsThrow(t2)) && k2.empty()) { cur = t1; continue; }
                if (j1 != il::kNoBlock && j1 == j2 && k1 == k2) {
                    for (uint32_t ki : k1) appendKey(orderedKeys, ki, parentCid != kNoStaticClass);
                    cur = j1;
                    continue;
                }
                // 3-way `if / else if / else` where all three arms assign the exact same key(s)
                // before joining at `j1` (e.g. `ViewableBuffer` setting `this.rawBinaryData`).
                if (j1 != il::kNoBlock && j2 == il::kNoBlock && k2.empty() && !fn.blocks[t2].instructions.empty() &&
                    fn.blocks[t2].instructions.back().op == il::Op::Branch) {
                    const il::Instruction& br2 = fn.blocks[t2].instructions.back();
                    const BlockId t2a = br2.target.block;
                    const BlockId t2b = br2.elseTarget.block;
                    if (t2a < fn.blocks.size() && t2b < fn.blocks.size() &&
                        jumpTarget(t2a) == j1 && jumpTarget(t2b) == j1 &&
                        blockThisKeys(module_, fn.blocks[t2a], thisParam, effectiveThis) == k1 &&
                        blockThisKeys(module_, fn.blocks[t2b], thisParam, effectiveThis) == k1) {
                        for (uint32_t ki : k1) appendKey(orderedKeys, ki, parentCid != kNoStaticClass);
                        cur = j1;
                        continue;
                    }
                }
                // First asymmetric conditional trailing `this.k = ...` (e.g. `if (opts.loc) this.loc = ...`).
                if (conditionalTrailing.empty()) {
                    if (j1 == t2 && !k1.empty() && k1.size() <= 4) {
                        conditionalTrailing = k1;
                    } else if (j2 == t1 && !k2.empty() && k2.size() <= 4) {
                        conditionalTrailing = k2;
                    } else if (j1 != il::kNoBlock && j1 == j2) {
                        if (!k1.empty() && k2.empty() && k1.size() <= 4) conditionalTrailing = k1;
                        else if (!k2.empty() && k1.empty() && k2.size() <= 4) conditionalTrailing = k2;
                    }
                }
            }
            break;
        }

        if (orderedKeys.empty() && parentCid == kNoStaticClass && !hasOpaqueBase) return false;
        StaticClass sc;
        sc.ctorFn = f;
        sc.parent = parentCid;
        sc.hasOpaqueBase = hasOpaqueBase;
        sc.inlineCap = inlineCap;
        sc.orderedKeys = orderedKeys;
        sc.instantiated = instantiatedCtors.count(f) != 0;
        if (fn.nameKeyIndex < module_.keyConstants.size()) {
            const std::string& pname = module_.keyConstants[fn.nameKeyIndex];
            if (isCleanShapeToken(pname, /*isKey=*/false)) sc.protoName = pname;
        }
        bool keysClean = !sc.orderedKeys.empty() && sc.orderedKeys.size() <= 16;
        for (uint32_t ki : sc.orderedKeys) {
            if (ki >= module_.keyConstants.size() || !isCleanShapeToken(module_.keyConstants[ki], /*isKey=*/true)) {
                keysClean = false;
                break;
            }
        }
        sc.closedShape = straightToRet && !ctorUnsafe && parentCid == kNoStaticClass && conditionalTrailing.empty() &&
                         sc.instantiated && !sc.protoName.empty() && keysClean;
        for (size_t i = 0; i < sc.orderedKeys.size(); ++i) {
            sc.fieldSlots[sc.orderedKeys[i]] = physicalSlotForOrdinal(static_cast<uint32_t>(i), inlineCap);
        }
        const StaticClassId cid = static_cast<StaticClassId>(staticClasses_.size());
        staticClasses_.push_back(std::move(sc));
        ctorToClass_[f] = cid;
        if (parentCid != kNoStaticClass) {
            staticClasses_[parentCid].hasSubclasses = true;
            if (staticClasses_[cid].instantiated) staticClasses_[parentCid].instantiated = true;
        }
        // Record conditional trailing keys into propFacts_ and main class's fieldSlots at their post-prefix slots.
        if (!conditionalTrailing.empty()) {
            std::vector<uint32_t> variantKeys = orderedKeys;
            for (uint32_t ki : conditionalTrailing) {
                if (std::find(variantKeys.begin(), variantKeys.end(), ki) != variantKeys.end()) continue;
                const int32_t slot = physicalSlotForOrdinal(static_cast<uint32_t>(variantKeys.size()), inlineCap);
                variantKeys.push_back(ki);
                staticClasses_[cid].fieldSlots.emplace(ki, slot);
                PropFact& pf = propFacts_[ki];
                recordSlotLocal(pf.slotCounts, pf.slotConflict, slot);
            }
        }
        return true;
    };

    for (int hop = 0; hop < 4; ++hop) {
        bool changed = false;
        for (uint32_t f : ctors) {
            if (extractCtor(f, false)) changed = true;
        }
        if (!changed) break;
    }
    for (int hop = 0; hop < 4; ++hop) {
        bool changed = false;
        for (uint32_t f : ctors) {
            if (extractCtor(f, true)) changed = true;
        }
        if (!changed) break;
    }

    populateClassMethods();
    populateClassChildFields();
    buildUniqueProtoNameClasses();
}

void StaticEvidence::populateClassMethods() {
    const size_t numFns = module_.functions.size();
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
        auto resolveFn = [&](ValueId v) -> uint32_t {
            if (v >= defs.size() || defs[v] == nullptr) return kNoFunction;
            const il::Instruction* d = defs[v];
            if ((d->op == il::Op::CreateFunction || d->op == il::Op::FunctionRef) && d->calleeIndex < numFns) {
                return d->calleeIndex;
            }
            if ((d->op == il::Op::EnvGet || d->op == il::Op::EnvGetTdz) && !d->operands.empty() &&
                d->operands[0] < depths.size() && depths[d->operands[0]] >= 0 &&
                depths[d->operands[0]] == static_cast<int32_t>(d->envDepth)) {
                auto it = envSlots_.find(d->envIndex);
                if (it != envSlots_.end() && !it->second.calleeConflict && it->second.callee < numFns) {
                    return it->second.callee;
                }
            }
            return kNoFunction;
        };
        auto classOfProto = [&](ValueId protoVal) -> StaticClassId {
            if (protoVal >= defs.size() || defs[protoVal] == nullptr) return kNoStaticClass;
            const il::Instruction* d = defs[protoVal];
            if (d->op == il::Op::PropGet && !d->operands.empty() &&
                d->keyIndex < module_.keyConstants.size() &&
                module_.keyConstants[d->keyIndex] == "prototype") {
                const uint32_t ctor = resolveFn(d->operands[0]);
                auto it = ctorToClass_.find(ctor);
                if (it != ctorToClass_.end()) return it->second;
            }
            return kNoStaticClass;
        };
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if ((inst.op == il::Op::MethodDef || inst.op == il::Op::PropSet) &&
                    inst.operands.size() >= 2 && inst.keyIndex < module_.keyConstants.size()) {
                    const StaticClassId cid = classOfProto(inst.operands[0]);
                    if (cid == kNoStaticClass) continue;
                    const uint32_t mfn = resolveFn(inst.operands[1]);
                    if (mfn < numFns) {
                        staticClasses_[cid].methods[inst.keyIndex] = mfn;
                        methodOwnerClass_[mfn] = cid;
                    }
                } else if (inst.op == il::Op::AccessorDef && inst.operands.size() >= 3 &&
                           inst.keyIndex < module_.keyConstants.size()) {
                    const StaticClassId cid = classOfProto(inst.operands[0]);
                    if (cid == kNoStaticClass) continue;
                    const uint32_t gfn = resolveFn(inst.operands[1]);
                    if (gfn < numFns) {
                        staticClasses_[cid].getters[inst.keyIndex] = gfn;
                        methodOwnerClass_[gfn] = cid;
                    }
                    const uint32_t sfn = resolveFn(inst.operands[2]);
                    if (sfn < numFns) {
                        staticClasses_[cid].setters[inst.keyIndex] = sfn;
                        methodOwnerClass_[sfn] = cid;
                    }
                }
            }
        }
    }
}

void StaticEvidence::populateClassChildFields() {
    const size_t numFns = module_.functions.size();
    for (StaticClassId cid = 0; cid < staticClasses_.size(); ++cid) {
        const uint32_t f = staticClasses_[cid].ctorFn;
        if (f >= numFns) continue;
        const il::Function& fn = module_.functions[f];
        if (!fn.needsThis || fn.blocks.empty()) continue;
        const size_t thisIdx = static_cast<size_t>(fn.needsEnv);
        if (thisIdx >= fn.params.size()) continue;
        const ValueId thisParam = static_cast<ValueId>(thisIdx);
        std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
        std::vector<int32_t> depths;
        computeModEnvDepths(fn, fnEnvDepthToMod_[f], depths);
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.result != il::kNoValue && inst.result < defs.size()) defs[inst.result] = &inst;
            }
        }
        auto resolveFn = [&](ValueId v) -> uint32_t {
            if (v >= defs.size() || defs[v] == nullptr) return kNoFunction;
            const il::Instruction* d = defs[v];
            if ((d->op == il::Op::CreateFunction || d->op == il::Op::FunctionRef) && d->calleeIndex < numFns) {
                return d->calleeIndex;
            }
            if ((d->op == il::Op::EnvGet || d->op == il::Op::EnvGetTdz) && !d->operands.empty() &&
                d->operands[0] < depths.size() && depths[d->operands[0]] >= 0 &&
                depths[d->operands[0]] == static_cast<int32_t>(d->envDepth)) {
                auto it = envSlots_.find(d->envIndex);
                if (it != envSlots_.end() && !it->second.calleeConflict && it->second.callee < numFns) {
                    return it->second.callee;
                }
            }
            return kNoFunction;
        };
        ValueId effectiveThis = thisParam;
        ValueId thisEnvVal = il::kNoValue;
        uint32_t thisEnvIdx = UINT32_MAX;
        auto isThisOrCaptured = [&](ValueId v) -> bool {
            if (isThisVal(v, thisParam, effectiveThis)) return true;
            return thisEnvVal != il::kNoValue && v < defs.size() && defs[v] != nullptr &&
                   defs[v]->op == il::Op::EnvGet && defs[v]->envDepth == 0 &&
                   !defs[v]->operands.empty() && defs[v]->operands[0] == thisEnvVal &&
                   defs[v]->envIndex == thisEnvIdx;
        };
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op == il::Op::SuperCall && inst.result != il::kNoValue) {
                    effectiveThis = inst.result;
                    continue;
                }
                if (inst.op == il::Op::EnvSet && inst.envDepth == 0 && inst.operands.size() >= 2 &&
                    isThisVal(inst.operands[1], thisParam, effectiveThis) &&
                    inst.operands[0] < defs.size() && defs[inst.operands[0]] != nullptr &&
                    defs[inst.operands[0]]->op == il::Op::EnvCreate) {
                    thisEnvVal = inst.operands[0];
                    thisEnvIdx = inst.envIndex;
                    continue;
                }
                if (inst.op != il::Op::PropSet || inst.operands.size() < 2 ||
                    !isThisOrCaptured(inst.operands[0])) {
                    continue;
                }
                const ValueId val = inst.operands[1];
                if (val >= defs.size() || defs[val] == nullptr) continue;
                const il::Instruction* vd = defs[val];
                StaticClassId childCid = kNoStaticClass;
                if (vd->op == il::Op::Construct && !vd->operands.empty()) {
                    const uint32_t c = resolveFn(vd->operands[0]);
                    auto cit = ctorToClass_.find(c);
                    if (cit != ctorToClass_.end()) childCid = cit->second;
                } else if (vd->op == il::Op::ObjectLiteral && vd->immI32 >= 0) {
                    auto lit = litTemplateToClass_.find(static_cast<uint32_t>(vd->immI32));
                    if (lit != litTemplateToClass_.end()) childCid = lit->second;
                } else if ((vd->op == il::Op::EnvGet || vd->op == il::Op::EnvGetTdz) &&
                           !vd->operands.empty() && vd->operands[0] < depths.size() &&
                           depths[vd->operands[0]] >= 0 &&
                           depths[vd->operands[0]] == static_cast<int32_t>(vd->envDepth)) {
                    auto eit = envSlots_.find(vd->envIndex);
                    if (eit != envSlots_.end() && eit->second.classSet.usable() &&
                        eit->second.classSet.count == 1) {
                        childCid = eit->second.classSet.ids[0];
                    }
                } else if (vd->op == il::Op::PropGet && vd->operands.size() == 1 &&
                           isThisOrCaptured(vd->operands[0])) {
                    auto fit = staticClasses_[cid].fieldChildClass.find(vd->keyIndex);
                    if (fit != staticClasses_[cid].fieldChildClass.end()) childCid = fit->second;
                } else if (vd->op == il::Op::ArrayLiteral || vd->op == il::Op::CreateArray) {
                    staticClasses_[cid].fieldIsArray.insert(inst.keyIndex);
                }
                if (childCid != kNoStaticClass) {
                    auto [it, fresh] = staticClasses_[cid].fieldChildClass.emplace(inst.keyIndex, childCid);
                    if (!fresh && it->second != childCid) it->second = kNoStaticClass;
                }
            }
        }
    }
}

}  // namespace bronze::opt::speculate
