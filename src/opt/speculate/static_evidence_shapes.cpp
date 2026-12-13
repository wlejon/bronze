// Cross-function static class shape hierarchy, inheritance prefixes,
// conditional trailing constructor fields, child-field class propagation,
// and class-aware property/method site planning.

#include "opt/speculate/static_evidence.h"

#include <algorithm>
#include <unordered_set>

#include "abi/bronze_abi.h"
#include "il/il_op.h"
#include "opt/core/cfg.h"
#include "opt/core/loops.h"
#include "opt/core/shape_key.h"
#include "opt/speculate/policy.h"

namespace bronze::opt::speculate {

namespace {

constexpr uint32_t kMaxInlinableMethodInsts = 64;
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

uint32_t countFnInsts(const il::Function& fn) {
    uint32_t n = 0;
    for (const il::Block& b : fn.blocks) n += static_cast<uint32_t>(b.instructions.size());
    return n;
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

    // 1. Intern ObjectLiteral templates as StaticClasses.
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
        if (!sc.orderedKeys.empty()) {
            const StaticClassId cid = static_cast<StaticClassId>(staticClasses_.size());
            staticClasses_.push_back(std::move(sc));
            litTemplateToClass_[li] = cid;
        }
    }

    // 2. Discover inheritance links (`super(...)` via ClassDecl/SetProto or `Base.call(this, ...)`),
    //    instantiated constructors (`new C(...)`), and constructor function table.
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

    // 3. Extract constructor own-slot prefixes in up to 4 topological passes (bases before derived).
    auto extractCtor = [&](uint32_t f) -> bool {
        if (ctorToClass_.count(f) != 0) return false;
        const il::Function& fn = module_.functions[f];
        if (!fn.needsThis || fn.blocks.empty()) return false;
        const size_t thisIdx = static_cast<size_t>(fn.needsEnv);
        if (thisIdx >= fn.params.size()) return false;
        const ValueId thisParam = static_cast<ValueId>(thisIdx);

        StaticClassId parentCid = kNoStaticClass;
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
            orderedKeys = staticClasses_[parentCid].orderedKeys;
            inlineCap = std::max(inlineCap, staticClasses_[parentCid].inlineCap);
        } else if (hasSuperOrBaseCall) {
            return false;  // unknown base constructor; skip safely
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
        bool ctorUnsafe = false;
        BlockId cur = startBlock;
        for (uint32_t steps = 0; steps < 64 && cur < fn.blocks.size() && !visited[cur]; ++steps) {
            visited[cur] = 1;
            const il::Block& b = fn.blocks[cur];
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op == il::Op::SuperCall && inst.result != il::kNoValue) {
                    effectiveThis = inst.result;
                    ctorUnsafe = true;
                    continue;
                }
                if (inst.op == il::Op::PropSet && inst.operands.size() >= 2 &&
                    inst.keyIndex < module_.keyConstants.size() &&
                    isThisVal(inst.operands[0], thisParam, effectiveThis) &&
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
                        if (isThisVal(opv, thisParam, effectiveThis)) {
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
                if (j1 == t2 && k1.empty()) { cur = t2; continue; }
                if (j2 == t1 && k2.empty()) { cur = t1; continue; }
                if (j1 != il::kNoBlock && j1 == j2 && k1 == k2) {
                    for (uint32_t ki : k1) appendKey(orderedKeys, ki, parentCid != kNoStaticClass);
                    cur = j1;
                    continue;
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

        if (orderedKeys.empty() && parentCid == kNoStaticClass) return false;
        StaticClass sc;
        sc.ctorFn = f;
        sc.parent = parentCid;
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
            if (extractCtor(f)) changed = true;
        }
        if (!changed) break;
    }

    populateClassMethods();
    populateClassChildFields();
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
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op != il::Op::PropSet || inst.operands.size() < 2 || inst.operands[0] != thisParam) {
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
                }
                if (childCid != kNoStaticClass) {
                    auto [it, fresh] = staticClasses_[cid].fieldChildClass.emplace(inst.keyIndex, childCid);
                    if (!fresh && it->second != childCid) it->second = kNoStaticClass;
                }
            }
        }
    }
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

void StaticEvidence::propagateStaticClassInFunction(
    uint32_t fnIndex, const std::vector<const il::Instruction*>& defs, const std::vector<int32_t>& depths,
    const std::unordered_map<ValueId, std::vector<ValueId>>& phiIn, FunctionFacts& out) const {
    const il::Function& fn = module_.functions[fnIndex];
    const size_t n = fn.valueCount;
    out.valClass.assign(n, SmallClassSet{});
    if (staticClasses_.empty()) return;

    // Seed `this` parameter of a class method or constructor.
    if (fn.needsThis && !fn.blocks.empty()) {
        const size_t thisIdx = static_cast<size_t>(fn.needsEnv);
        if (thisIdx < fn.params.size()) {
            const ValueId thisId = static_cast<ValueId>(thisIdx);
            if (thisId < n) {
                if (auto cit = ctorToClass_.find(fnIndex); cit != ctorToClass_.end()) {
                    out.valClass[thisId].add(cit->second);
                } else if (auto mit = methodOwnerClass_.find(fnIndex); mit != methodOwnerClass_.end()) {
                    const StaticClassId owner = mit->second;
                    out.valClass[thisId].add(owner);
                    if (staticClasses_[owner].hasSubclasses) {
                        for (StaticClassId sc = 0; sc < staticClasses_.size(); ++sc) {
                            StaticClassId p = staticClasses_[sc].parent;
                            for (int hop = 0; hop < 3 && p != kNoStaticClass; ++hop) {
                                if (p == owner) {
                                    out.valClass[thisId].add(sc);
                                    break;
                                }
                                p = staticClasses_[p].parent;
                            }
                        }
                    }
                }
            }
        }
    }

    // Seed entry params from propagated call-arg class sets.
    if (!fn.blocks.empty()) {
        for (size_t p = 0; p < fn.params.size(); ++p) {
            const ValueId pid = static_cast<ValueId>(p);
            if (pid >= n) continue;
            const uint64_t key = (uint64_t{fnIndex} << 32) | static_cast<uint32_t>(p);
            auto it = paramFacts_.find(key);
            if (it != paramFacts_.end() && it->second.calls > 0 && it->second.classSet.usable()) {
                out.valClass[pid].merge(it->second.classSet);
            }
        }
    }

    for (int round = 0; round < 3; ++round) {
        for (const il::Block& b : fn.blocks) {
            for (const il::BlockParam& bp : b.params) {
                if (bp.id >= n) continue;
                auto it = phiIn.find(bp.id);
                if (it == phiIn.end()) continue;
                for (ValueId src : it->second) {
                    if (src != bp.id && src < n && !out.valClass[src].empty()) {
                        out.valClass[bp.id].merge(out.valClass[src]);
                    }
                }
            }
            for (const il::Instruction& inst : b.instructions) {
                const ValueId r = inst.result;
                if (r == il::kNoValue || r >= n) continue;
                if (inst.op == il::Op::Construct && !inst.operands.empty() &&
                    inst.operands[0] < out.knownCallee.size()) {
                    auto cit = ctorToClass_.find(out.knownCallee[inst.operands[0]]);
                    if (cit != ctorToClass_.end()) out.valClass[r].add(cit->second);
                } else if (inst.op == il::Op::ObjectLiteral && inst.immI32 >= 0) {
                    auto lit = litTemplateToClass_.find(static_cast<uint32_t>(inst.immI32));
                    if (lit != litTemplateToClass_.end()) out.valClass[r].add(lit->second);
                } else if (inst.op == il::Op::Call && inst.calleeIndex < fnReturnClass_.size() &&
                           fnReturnClass_[inst.calleeIndex].usable()) {
                    out.valClass[r].merge(fnReturnClass_[inst.calleeIndex]);
                } else if (inst.op == il::Op::DynamicCall && inst.operands.size() >= 2 &&
                           inst.operands[0] < out.knownCallee.size()) {
                    const uint32_t tgt = out.knownCallee[inst.operands[0]];
                    if (tgt < fnReturnClass_.size() && fnReturnClass_[tgt].usable()) {
                        out.valClass[r].merge(fnReturnClass_[tgt]);
                    }
                } else if (inst.op == il::Op::PropGet && inst.operands.size() == 1 && inst.operands[0] < n &&
                           out.valClass[inst.operands[0]].usable()) {
                    const SmallClassSet& cs = out.valClass[inst.operands[0]];
                    for (uint8_t i = 0; i < cs.count; ++i) {
                        const StaticClass& sc = staticClasses_[cs.ids[i]];
                        auto fit = sc.fieldChildClass.find(inst.keyIndex);
                        if (fit != sc.fieldChildClass.end() && fit->second != kNoStaticClass) {
                            out.valClass[r].add(fit->second);
                        }
                    }
                } else if ((inst.op == il::Op::EnvGet || inst.op == il::Op::EnvGetTdz) &&
                           !inst.operands.empty() && inst.operands[0] < depths.size() &&
                           depths[inst.operands[0]] >= 0 &&
                           depths[inst.operands[0]] == static_cast<int32_t>(inst.envDepth)) {
                    auto it = envSlots_.find(inst.envIndex);
                    if (it != envSlots_.end() && it->second.classSet.usable()) {
                        out.valClass[r].merge(it->second.classSet);
                    }
                }
            }
        }
    }
    (void)defs;
}

void StaticEvidence::finalizeClosedShapes() {
    if (staticClasses_.empty()) return;
    const size_t numFns = module_.functions.size();

    // 1. Propagate constructor parameter class facts into fieldChildClass
    //    (e.g. `function Node(k, v, left, right) { this.left = left; }`).
    for (StaticClassId cid = 0; cid < staticClasses_.size(); ++cid) {
        StaticClass& sc = staticClasses_[cid];
        if (sc.ctorFn >= numFns) continue;
        const il::Function& fn = module_.functions[sc.ctorFn];
        if (!fn.needsThis || fn.blocks.empty()) continue;
        const size_t thisIdx = static_cast<size_t>(fn.needsEnv);
        if (thisIdx >= fn.params.size()) continue;
        const ValueId thisParam = static_cast<ValueId>(thisIdx);
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op != il::Op::PropSet || inst.operands.size() < 2 || inst.operands[0] != thisParam) continue;
                const ValueId rhs = inst.operands[1];
                if (rhs >= fn.params.size()) continue;
                const uint64_t pkey = (uint64_t{sc.ctorFn} << 32) | static_cast<uint32_t>(rhs);
                auto pit = paramFacts_.find(pkey);
                if (pit == paramFacts_.end() || pit->second.calls == 0 || !pit->second.classSet.usable() ||
                    pit->second.classSet.count != 1) {
                    continue;
                }
                const StaticClassId childCid = pit->second.classSet.ids[0];
                auto [it, fresh] = sc.fieldChildClass.emplace(inst.keyIndex, childCid);
                if (!fresh && it->second != childCid) it->second = kNoStaticClass;
            }
        }
    }

    // 2. Disqualify closed shapes on subclasses or duplicate prototype names.
    std::unordered_map<std::string, uint32_t> protoNameCounts;
    for (StaticClass& sc : staticClasses_) {
        if (sc.hasSubclasses) sc.closedShape = false;
        if (!sc.protoName.empty()) ++protoNameCounts[sc.protoName];
    }
    bool anyClosed = false;
    for (StaticClass& sc : staticClasses_) {
        if (sc.closedShape && protoNameCounts[sc.protoName] > 1) sc.closedShape = false;
        if (sc.closedShape) anyClosed = true;
    }
    if (!anyClosed) return;

    // 3. Scan module for external mutations to closed-class instances or their prototypes.
    auto disqualifyClassSet = [&](const SmallClassSet& cs) {
        if (!cs.usable()) return;
        for (uint8_t i = 0; i < cs.count; ++i) staticClasses_[cs.ids[i]].closedShape = false;
    };
    for (size_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module_.functions[f];
        if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty()) continue;
        const FunctionFacts facts = analyzeFunction(static_cast<uint32_t>(f));
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op == il::Op::PropSet && inst.operands.size() >= 2) {
                    const ValueId recv = inst.operands[0];
                    if (inst.keyIndex < module_.keyConstants.size()) {
                        const std::string& k = module_.keyConstants[inst.keyIndex];
                        if (k == "prototype" && recv < facts.knownCallee.size()) {
                            auto cit = ctorToClass_.find(facts.knownCallee[recv]);
                            if (cit != ctorToClass_.end()) staticClasses_[cit->second].closedShape = false;
                        } else if (k == "constructor") {
                            for (StaticClass& sc : staticClasses_) sc.closedShape = false;
                            return;
                        }
                    }
                    if (recv < facts.valClass.size() && facts.valClass[recv].usable()) {
                        const SmallClassSet& cs = facts.valClass[recv];
                        for (uint8_t i = 0; i < cs.count; ++i) {
                            StaticClass& sc = staticClasses_[cs.ids[i]];
                            if (sc.closedShape && sc.fieldSlots.find(inst.keyIndex) == sc.fieldSlots.end()) {
                                sc.closedShape = false;
                            }
                        }
                    }
                } else if ((inst.op == il::Op::PropDelete || inst.op == il::Op::ElemDelete ||
                            inst.op == il::Op::DefineOwnAttr || inst.op == il::Op::AccessorDef ||
                            inst.op == il::Op::AccessorDefComputed) &&
                           !inst.operands.empty()) {
                    const ValueId recv = inst.operands[0];
                    if (recv < facts.valClass.size()) disqualifyClassSet(facts.valClass[recv]);
                } else if (inst.op == il::Op::MethodCall && inst.keyIndex < module_.keyConstants.size()) {
                    const std::string& m = module_.keyConstants[inst.keyIndex];
                    if (m == "assign" || m == "defineProperty" || m == "defineProperties" ||
                        m == "setPrototypeOf" || m == "freeze" || m == "seal" || m == "preventExtensions") {
                        for (size_t a = 1; a < inst.operands.size(); ++a) {
                            const ValueId opv = inst.operands[a];
                            if (opv < facts.valClass.size()) disqualifyClassSet(facts.valClass[opv]);
                        }
                    }
                }
            }
        }
    }
}

std::string StaticEvidence::closedShapeName(StaticClassId cid) const {
    if (cid >= staticClasses_.size()) return {};
    const StaticClass& sc = staticClasses_[cid];
    if (!sc.closedShape || sc.protoName.empty() || sc.orderedKeys.empty()) return {};
    std::string out = sc.protoName;
    if (sc.inlineCap != BRONZE_ABI_OBJ_INLINE_SLOTS) {
        out += "#" + std::to_string(sc.inlineCap);
    }
    out += "{";
    for (size_t i = 0; i < sc.orderedKeys.size(); ++i) {
        if (i != 0) out += ",";
        const uint32_t ki = sc.orderedKeys[i];
        const std::string& kName = module_.keyConstants[ki];
        const int32_t slot = physicalSlotForOrdinal(static_cast<uint32_t>(i), sc.inlineCap);
        const bool eligibleDouble =
            slot < BRONZE_ABI_SHAPE_DOUBLE_SLOT_LIMIT && numberKeys_.count(kName) != 0;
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

std::optional<SitePlan> StaticEvidence::planPropFromClass(const il::Instruction& inst, const FunctionFacts& facts,
                                                          bool write, BlockId block, uint32_t index) const {
    if (inst.operands.empty() || inst.operands[0] >= facts.valClass.size()) return std::nullopt;
    const SmallClassSet& cs = facts.valClass[inst.operands[0]];
    if (!cs.usable()) return std::nullopt;
    const int32_t maxStaticSlot =
        static_cast<int32_t>(BRONZE_ABI_OBJ_OVERFLOW_SLOT) + (compactForJit_ ? 8 : 34);

    std::vector<int32_t> slots;
    for (uint8_t i = 0; i < cs.count; ++i) {
        const StaticClass& sc = staticClasses_[cs.ids[i]];
        auto it = sc.fieldSlots.find(inst.keyIndex);
        if (it == sc.fieldSlots.end()) return std::nullopt;
        if (it->second < 0 || it->second >= maxStaticSlot) return std::nullopt;
        if (std::find(slots.begin(), slots.end(), it->second) == slots.end()) {
            slots.push_back(it->second);
        }
    }
    if (slots.empty() || slots.size() > kMaxChainShapes) return std::nullopt;

    auto pit = propFacts_.find(inst.keyIndex);
    const bool readAsNumber =
        !write && pit != propFacts_.end() && !pit->second.nonNum && !pit->second.sawKnownNonNum &&
        inst.keyIndex < module_.keyConstants.size() &&
        numberKeys_.count(module_.keyConstants[inst.keyIndex]) != 0;

    const auto oitThis = inst.operands[0] == 0 ? methodOwnerClass_.find(facts.fnIndex) : methodOwnerClass_.end();
    const bool isMethodThis = oitThis != methodOwnerClass_.end() && oitThis->second == cs.ids[0];
    if (cs.count == 1 && (!compactForJit_ || isMethodThis) && facts.fnIndex != staticClasses_[cs.ids[0]].ctorFn) {
        const std::string shapeKey = closedShapeName(cs.ids[0]);
        if (!shapeKey.empty()) {
            SitePlan plan;
            plan.kind = write ? SiteKind::PropWrite : SiteKind::PropRead;
            plan.block = block;
            plan.index = index;
            const bool num = readAsNumber && slots[0] < BRONZE_ABI_SHAPE_DOUBLE_SLOT_LIMIT;
            plan.shapes.push_back(ShapeSlot{shapeKey, slots[0], num});
            return plan;
        }
    }

    SitePlan plan;
    plan.kind = write ? SiteKind::PropSlotWrite : SiteKind::PropSlotRead;
    plan.block = block;
    plan.index = index;
    for (int32_t slot : slots) {
        const bool num = readAsNumber && slot < BRONZE_ABI_SHAPE_DOUBLE_SLOT_LIMIT;
        plan.shapes.push_back(ShapeSlot{std::string(), slot, num});
    }
    return plan;
}

std::optional<SitePlan> StaticEvidence::planMethodFromClass(const il::Instruction& inst, const FunctionFacts& facts,
                                                            BlockId block, uint32_t index) const {
    if (inst.operands.empty() || inst.operands[0] >= facts.valClass.size()) return std::nullopt;
    const SmallClassSet& cs = facts.valClass[inst.operands[0]];
    if (!cs.usable()) return std::nullopt;
    const size_t argc = inst.operands.size() - 1;

    std::vector<uint32_t> callees;
    for (uint8_t i = 0; i < cs.count; ++i) {
        StaticClassId cur = cs.ids[i];
        uint32_t found = kNoFunction;
        for (int hop = 0; hop < 4 && cur != kNoStaticClass; ++hop) {
            auto mit = staticClasses_[cur].methods.find(inst.keyIndex);
            if (mit != staticClasses_[cur].methods.end()) {
                found = mit->second;
                break;
            }
            cur = staticClasses_[cur].parent;
        }
        if (found == kNoFunction || found >= module_.functions.size()) return std::nullopt;
        const il::Function& cfn = module_.functions[found];
        if (!functionMaySpeculate(cfn) ||
            (countFnInsts(cfn) > kMaxInlinableMethodInsts && !isEligible(found)) ||
            !directCallFits(module_, cfn, argc)) {
            return std::nullopt;
        }
        if (std::find(callees.begin(), callees.end(), found) == callees.end()) callees.push_back(found);
    }
    if (callees.empty() || callees.size() > kMaxChainShapes) return std::nullopt;

    bool allClosed = !callees.empty();
    for (uint32_t t : callees) {
        auto oit = methodOwnerClass_.find(t);
        if (oit == methodOwnerClass_.end() || closedShapeName(oit->second).empty()) { allClosed = false; break; }
    }

    SitePlan plan;
    plan.kind = SiteKind::MemberMethod;
    plan.block = block;
    plan.index = index;
    plan.callees = std::move(callees);
    plan.calleesOpen = !allClosed;
    return plan;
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
    } else {
        if (inst.operands.size() != 1 || inst.type != il::Type::Dynamic ||
            inst.operands[0] >= facts.types.size() || facts.types[inst.operands[0]] != il::Type::Dynamic) {
            return std::nullopt;
        }
    }
    if (auto clsPlan = planPropFromClass(inst, facts, write, block, index)) return clsPlan;
    auto it = propFacts_.find(inst.keyIndex);
    if (it == propFacts_.end() || it->second.slotConflict || it->second.protoOrAccessor ||
        it->second.slotCounts.empty() || it->second.slotCounts.size() > 6) return std::nullopt;
    SitePlan plan;
    plan.kind = write ? SiteKind::PropSlotWrite : SiteKind::PropSlotRead;
    plan.block = block;
    plan.index = index;
    const int32_t maxStaticSlot = static_cast<int32_t>(BRONZE_ABI_OBJ_OVERFLOW_SLOT) + (compactForJit_ ? 8 : 34);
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

bool isCleanShapeToken(std::string_view s, bool isKey) {
    if (s.empty() || s == "@@symbol") return false;
    if (isKey && (s == "__proto__" || s == "prototype" || s == "constructor")) return false;
    if (!isKey && (s == "Object" || s == "Array" || s == "Function" || s == "null" || s == "?")) return false;
    if (isKey && (s.front() == '!' || s.front() == '&' || s.front() == '%')) return false;
    for (char c : s) if (c == ',' || c == '{' || c == '}' || (!isKey && (c == '#' || c == '^'))) return false;
    return true;
}

}  // namespace bronze::opt::speculate
