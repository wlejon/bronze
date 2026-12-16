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

uint32_t countFnInsts(const il::Function& fn) {
    uint32_t n = 0;
    for (const il::Block& b : fn.blocks) n += static_cast<uint32_t>(b.instructions.size());
    return n;
}

bool isThisValue(ValueId v, ValueId thisParam, ValueId effectiveThis) {
    return v != il::kNoValue && (v == thisParam || v == effectiveThis);
}

bool blockWritesThisProp(const il::Block& b, ValueId thisParam, ValueId effectiveThis) {
    for (const il::Instruction& inst : b.instructions) {
        if (inst.op == il::Op::PropSet && inst.operands.size() >= 2 &&
            isThisValue(inst.operands[0], thisParam, effectiveThis)) {
            return true;
        }
    }
    return false;
}

std::vector<uint32_t> collectBlockThisKeys(const il::Module& module, const il::Block& b,
                                           ValueId thisParam, ValueId effectiveThis) {
    std::vector<uint32_t> keys;
    for (const il::Instruction& inst : b.instructions) {
        if (inst.op == il::Op::PropSet && inst.operands.size() >= 2 &&
            inst.keyIndex < module.keyConstants.size() &&
            isThisValue(inst.operands[0], thisParam, effectiveThis)) {
            if (!isNamedKey(module.keyConstants[inst.keyIndex])) continue;
            if (std::find(keys.begin(), keys.end(), inst.keyIndex) == keys.end()) {
                keys.push_back(inst.keyIndex);
            }
        }
    }
    return keys;
}

bool isEarlyExitBlock(const il::Block& b, ValueId thisParam, ValueId effectiveThis) {
    if (b.instructions.empty() || blockWritesThisProp(b, thisParam, effectiveThis)) return false;
    const il::Op term = b.instructions.back().op;
    return term == il::Op::Ret || term == il::Op::Throw;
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
    // A function's parameter i is value i, and __env leads (il.h Function::params).
    if (fn.needsEnv && !fn.blocks.empty() && !fn.params.empty() && entryEnvDepth >= 0) {
        const ValueId envParam = ValueId{0};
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

bool StaticEvidence::isBuiltinMethodName(const std::string& name) {
    static const std::unordered_set<std::string> kBuiltins = {
        "toString", "valueOf", "hasOwnProperty", "isPrototypeOf", "propertyIsEnumerable",
        "toLocaleString", "constructor",
        "slice", "push", "pop", "shift", "unshift", "splice", "concat", "join",
        "map", "filter", "forEach", "reduce", "reduceRight", "some", "every",
        "find", "findIndex", "sort", "reverse", "flat", "flatMap", "at", "copyWithin",
        "set", "get", "has", "add", "delete", "clear", "fill", "subarray",
        "indexOf", "lastIndexOf", "includes", "keys", "values", "entries",
        "next", "return", "throw", "then", "catch", "finally",
        "call", "apply", "bind",
        "charAt", "charCodeAt", "codePointAt", "split", "replace", "replaceAll",
        "match", "matchAll", "search", "trim", "trimStart", "trimEnd",
        "startsWith", "endsWith", "substring", "substr", "toLowerCase", "toUpperCase",
        "padStart", "padEnd", "repeat", "normalize",
        "exec", "test", "toFixed", "toExponential", "toPrecision",
    };
    return kBuiltins.find(name) != kBuiltins.end();
}

void StaticEvidence::scanConstructorOwnSlots(const il::Function& fn,
                                             const std::vector<const il::Instruction*>& defs) {
    if (!fn.needsThis || fn.blocks.empty()) return;
    const size_t thisIdx = static_cast<size_t>(fn.needsEnv);
    if (thisIdx >= fn.params.size()) return;
    const ValueId thisParam = static_cast<ValueId>(thisIdx);

    // Detect the sloppy-`this` entry diamond (`lower_function.cpp emitSloppyThis`).
    ValueId effectiveThis = thisParam;
    BlockId startBlock = 0;
    const il::Block& b0 = fn.blocks[0];
    if (!b0.instructions.empty() && b0.instructions.back().op == il::Op::Branch) {
        const il::Instruction& br = b0.instructions.back();
        if (!br.operands.empty() && br.operands[0] < defs.size()) {
            const il::Instruction* cond = defs[br.operands[0]];
            if (cond != nullptr && cond->op == il::Op::IsObject && !cond->operands.empty() &&
                cond->operands[0] == thisParam && br.target.block < fn.blocks.size() &&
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
    }

    // Skip constructors that delegate initialization through `super(...)` or
    // `Base.call(this, ...)` / `Base.apply(this, ...)` before setting own
    // properties: their own slots start after the base class's slot count, so
    // recording them from slot 0 would pollute `propFacts_` with wrong slots.
    for (const il::Block& b : fn.blocks) {
        for (const il::Instruction& inst : b.instructions) {
            if (inst.op == il::Op::SuperCall) return;
            if (inst.op == il::Op::MethodCall && inst.operands.size() >= 2 &&
                inst.keyIndex < module_.keyConstants.size() &&
                (module_.keyConstants[inst.keyIndex] == "call" ||
                 module_.keyConstants[inst.keyIndex] == "apply") &&
                isThisValue(inst.operands[1], thisParam, effectiveThis)) {
                return;
            }
        }
    }

    bool anyThisWrite = false;
    for (const il::Block& b : fn.blocks) {
        if (blockWritesThisProp(b, thisParam, effectiveThis)) {
            anyThisWrite = true;
            break;
        }
    }
    if (!anyThisWrite) return;

    const uint32_t ctorInlineCap = clampInlineCap(
        (fn.fnFlags >> BRONZE_ABI_FN_INLINE_SLOTS_SHIFT) & BRONZE_ABI_FN_INLINE_SLOTS_MASK);

    std::optional<Cfg> cfg;
    std::optional<DomTree> dom;
    std::optional<LoopForest> loops;
    auto ensureLoops = [&]() {
        if (!loops) {
            cfg.emplace(fn);
            dom.emplace(*cfg);
            loops.emplace(*cfg, *dom);
        }
    };

    auto loopHasThisPropWrite = [&](const Loop& loop) -> bool {
        for (BlockId lb : loop.blocks) {
            if (lb < fn.blocks.size() && blockWritesThisProp(fn.blocks[lb], thisParam, effectiveThis)) {
                return true;
            }
        }
        return false;
    };

    std::vector<uint32_t> ctorKeys;
    auto recordKey = [&](uint32_t keyIdx) {
        if (std::find(ctorKeys.begin(), ctorKeys.end(), keyIdx) == ctorKeys.end()) {
            const int32_t slot = physicalSlotForOrdinal(
                static_cast<uint32_t>(ctorKeys.size()), ctorInlineCap);
            ctorKeys.push_back(keyIdx);
            PropFact& pf = propFacts_[keyIdx];
            recordSlot(pf.slotCounts, pf.slotConflict, slot);
        }
    };

    std::vector<uint8_t> visited(fn.blocks.size(), 0);
    BlockId cur = startBlock;
    for (uint32_t steps = 0; steps < 256 && cur < fn.blocks.size() && !visited[cur]; ++steps) {
        visited[cur] = 1;
        const il::Block& b = fn.blocks[cur];
        for (const il::Instruction& inst : b.instructions) {
            if (inst.op == il::Op::PropSet && inst.operands.size() >= 2 &&
                inst.keyIndex < module_.keyConstants.size() &&
                isThisValue(inst.operands[0], thisParam, effectiveThis)) {
                if (!isNamedKey(module_.keyConstants[inst.keyIndex])) continue;
                recordKey(inst.keyIndex);
            }
        }

        if (b.instructions.empty()) break;
        const il::Instruction& term = b.instructions.back();
        if (term.op == il::Op::Jump) {
            const BlockId next = term.target.block;
            if (next >= fn.blocks.size() || visited[next]) break;
            ensureLoops();
            if (loops->depth(next) == 0) {
                cur = next;
                continue;
            }
            const uint32_t lpIdx = loops->innermost(next);
            if (lpIdx == kNoLoop || loopHasThisPropWrite(loops->loop(lpIdx))) break;
            BlockId uniqueExit = il::kNoBlock;
            bool multiExit = false;
            for (BlockId lb : loops->loop(lpIdx).blocks) {
                for (BlockId succ : cfg->succs(lb)) {
                    if (loops->depth(succ) != 0) continue;
                    if (uniqueExit == il::kNoBlock) uniqueExit = succ;
                    else if (uniqueExit != succ) multiExit = true;
                }
            }
            if (uniqueExit != il::kNoBlock && !multiExit && !visited[uniqueExit]) {
                cur = uniqueExit;
                continue;
            }
            break;
        }
        if (term.op == il::Op::Branch) {
            const BlockId t1 = term.target.block;
            const BlockId t2 = term.elseTarget.block;
            if (t1 >= fn.blocks.size() || t2 >= fn.blocks.size()) break;
            ensureLoops();
            const bool e1 = isEarlyExitBlock(fn.blocks[t1], thisParam, effectiveThis);
            const bool e2 = isEarlyExitBlock(fn.blocks[t2], thisParam, effectiveThis);
            if (e1 && !e2 && loops->depth(t2) == 0) {
                cur = t2;
                continue;
            }
            if (e2 && !e1 && loops->depth(t1) == 0) {
                cur = t1;
                continue;
            }
            if (loops->depth(t1) > 0 && loops->depth(t2) == 0) {
                const uint32_t lpIdx = loops->innermost(t1);
                if (lpIdx != kNoLoop && !loopHasThisPropWrite(loops->loop(lpIdx))) {
                    cur = t2;
                    continue;
                }
            }
            if (loops->depth(t2) > 0 && loops->depth(t1) == 0) {
                const uint32_t lpIdx = loops->innermost(t2);
                if (lpIdx != kNoLoop && !loopHasThisPropWrite(loops->loop(lpIdx))) {
                    cur = t1;
                    continue;
                }
            }
            const auto singleJumpTarget = [&](BlockId blk) -> BlockId {
                const il::Block& bb = fn.blocks[blk];
                if (!bb.instructions.empty() && bb.instructions.back().op == il::Op::Jump) {
                    return bb.instructions.back().target.block;
                }
                return il::kNoBlock;
            };
            const BlockId j1 = singleJumpTarget(t1);
            const BlockId j2 = singleJumpTarget(t2);
            if (j1 == t2 && !blockWritesThisProp(fn.blocks[t1], thisParam, effectiveThis) &&
                loops->depth(t2) == 0) {
                cur = t2;
                continue;
            }
            if (j2 == t1 && !blockWritesThisProp(fn.blocks[t2], thisParam, effectiveThis) &&
                loops->depth(t1) == 0) {
                cur = t1;
                continue;
            }
            // Symmetric 1-hop diamond: both arms jump to `j1` and write the exact
            // same ordered `this.<key>` sequence (including empty in both arms).
            if (j1 != il::kNoBlock && j1 == j2 && j1 < fn.blocks.size() && loops->depth(j1) == 0) {
                const auto k1 = collectBlockThisKeys(module_, fn.blocks[t1], thisParam, effectiveThis);
                const auto k2 = collectBlockThisKeys(module_, fn.blocks[t2], thisParam, effectiveThis);
                if (k1 == k2) {
                    for (uint32_t keyIdx : k1) recordKey(keyIdx);
                    cur = j1;
                    continue;
                }
            }
            // Bounded acyclic `if / else if / else` DAG constructor merge
            // (<= 8 blocks, e.g. Vec2, Mat22, Rot in planck_physics): if every
            // path through the DAG ends at `Ret` or one shared merge block and
            // introduces the exact same ordered new `this.<key>` list, record
            // those keys and continue at the merge (or finish on `Ret`).
            {
                std::vector<std::vector<uint32_t>> pathKeys;
                BlockId commonMerge = il::kNoBlock;
                bool mergeConflict = false;
                bool dagOk = true;
                uint32_t dagVisited = 0;
                auto walkDag = [&](auto&& self, BlockId blk, std::vector<uint32_t> acc,
                                   uint32_t depth, uint32_t seenMask) -> void {
                    if (!dagOk) return;
                    if (depth > 8 || ++dagVisited > 24 || blk >= fn.blocks.size() ||
                        loops->depth(blk) != 0) {
                        dagOk = false;
                        return;
                    }
                    const auto bk = collectBlockThisKeys(module_, fn.blocks[blk], thisParam, effectiveThis);
                    for (uint32_t k : bk) {
                        if (std::find(ctorKeys.begin(), ctorKeys.end(), k) == ctorKeys.end() &&
                            std::find(acc.begin(), acc.end(), k) == acc.end()) {
                            acc.push_back(k);
                        }
                    }
                    const il::Block& bb = fn.blocks[blk];
                    if (bb.instructions.empty()) {
                        dagOk = false;
                        return;
                    }
                    const il::Instruction& t = bb.instructions.back();
                    if (t.op == il::Op::Ret || t.op == il::Op::Throw) {
                        if (t.op == il::Op::Ret) {
                            if (commonMerge != il::kNoBlock) mergeConflict = true;
                            pathKeys.push_back(std::move(acc));
                        }
                        return;
                    }
                    if (t.op == il::Op::Jump) {
                        const BlockId nxt = t.target.block;
                        if (nxt >= fn.blocks.size() || loops->depth(nxt) != 0) {
                            dagOk = false;
                            return;
                        }
                        // Stop at a shared merge target with >= 2 predecessors.
                        if (cfg->preds(nxt).size() >= 2) {
                            if (commonMerge == il::kNoBlock) commonMerge = nxt;
                            else if (commonMerge != nxt) mergeConflict = true;
                            pathKeys.push_back(std::move(acc));
                            return;
                        }
                        self(self, nxt, std::move(acc), depth + 1, seenMask);
                        return;
                    }
                    if (t.op == il::Op::Branch) {
                        self(self, t.target.block, acc, depth + 1, seenMask);
                        self(self, t.elseTarget.block, std::move(acc), depth + 1, seenMask);
                        return;
                    }
                    dagOk = false;
                };
                walkDag(walkDag, t1, {}, 1, 0);
                walkDag(walkDag, t2, {}, 1, 0);
                if (dagOk && !mergeConflict && !pathKeys.empty()) {
                    bool allSame = true;
                    for (size_t pi = 1; pi < pathKeys.size(); ++pi) {
                        if (pathKeys[pi] != pathKeys[0]) {
                            allSame = false;
                            break;
                        }
                    }
                    if (allSame) {
                        for (uint32_t keyIdx : pathKeys[0]) recordKey(keyIdx);
                        if (commonMerge != il::kNoBlock && !visited[commonMerge]) {
                            cur = commonMerge;
                            continue;
                        }
                        break;
                    }
                }
            }
            break;
        }
        break;
    }
}

void StaticEvidence::scanObjectCreateFactories(const il::Function& fn,
                                               const std::vector<const il::Instruction*>& defs) {
    for (const il::Block& b : fn.blocks) {
        for (size_t i = 0; i < b.instructions.size(); ++i) {
            const il::Instruction& inst = b.instructions[i];
            if (inst.op != il::Op::MethodCall || inst.result == il::kNoValue ||
                inst.operands.empty() || inst.keyIndex >= module_.keyConstants.size() ||
                module_.keyConstants[inst.keyIndex] != "create") {
                continue;
            }
            const ValueId recv = inst.operands[0];
            if (recv >= defs.size() || defs[recv] == nullptr ||
                defs[recv]->op != il::Op::GlobalGet ||
                defs[recv]->keyIndex >= module_.keyConstants.size() ||
                module_.keyConstants[defs[recv]->keyIndex] != "Object") {
                continue;
            }
            const ValueId obj = inst.result;
            std::vector<uint32_t> keys;
            for (size_t j = i + 1; j < b.instructions.size(); ++j) {
                const il::Instruction& w = b.instructions[j];
                if (w.op == il::Op::PropSet && w.operands.size() >= 2 && w.operands[0] == obj &&
                    w.keyIndex < module_.keyConstants.size() &&
                    isNamedKey(module_.keyConstants[w.keyIndex])) {
                    if (std::find(keys.begin(), keys.end(), w.keyIndex) == keys.end()) {
                        const int32_t slot = physicalSlotForOrdinal(
                            static_cast<uint32_t>(keys.size()), BRONZE_ABI_OBJ_INLINE_SLOTS);
                        keys.push_back(w.keyIndex);
                        PropFact& pf = propFacts_[w.keyIndex];
                        recordSlot(pf.slotCounts, pf.slotConflict, slot);
                    }
                }
            }
        }
    }
}

void StaticEvidence::scanProtoMethods() {
    const size_t numFns = module_.functions.size();
    auto taintKey = [&](uint32_t keyIdx) {
        if (keyIdx >= module_.keyConstants.size()) return;
        MethodFact& mf = protoMethods_[keyIdx];
        mf.conflict = true;
        mf.callees.clear();
    };
    auto recordMethod = [&](uint32_t keyIdx, uint32_t calleeFn) {
        if (keyIdx >= module_.keyConstants.size() || calleeFn >= numFns) return;
        const std::string& key = module_.keyConstants[keyIdx];
        if (!isNamedKey(key) || isBuiltinMethodName(key)) return;
        MethodFact& mf = protoMethods_[keyIdx];
        if (mf.conflict) return;
        if (std::find(mf.callees.begin(), mf.callees.end(), calleeFn) != mf.callees.end()) return;
        if (mf.callees.size() >= kMaxChainShapes) {
            mf.conflict = true;
            mf.callees.clear();
            return;
        }
        mf.callees.push_back(calleeFn);
    };

    auto recordAccessor = [&](std::unordered_map<uint32_t, MethodFact>& table, uint32_t keyIdx,
                              uint32_t calleeFn) {
        if (keyIdx >= module_.keyConstants.size() || calleeFn >= numFns) return;
        const std::string& key = module_.keyConstants[keyIdx];
        if (!isNamedKey(key)) return;
        MethodFact& mf = table[keyIdx];
        if (mf.conflict) return;
        if (std::find(mf.callees.begin(), mf.callees.end(), calleeFn) != mf.callees.end()) return;
        if (mf.callees.size() >= kMaxChainShapes) {
            mf.conflict = true;
            mf.callees.clear();
            return;
        }
        mf.callees.push_back(calleeFn);
    };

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

        auto calleeOfVal = [&](ValueId v) -> uint32_t {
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
                if (it != envSlots_.end() && it->second.writes == 1 && it->second.callee < numFns) {
                    return it->second.callee;
                }
            }
            return kNoFunction;
        };

        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op == il::Op::MethodDef && inst.operands.size() >= 2 &&
                    inst.keyIndex < module_.keyConstants.size()) {
                    const uint32_t callee = calleeOfVal(inst.operands[1]);
                    if (callee != kNoFunction) recordMethod(inst.keyIndex, callee);
                    else taintKey(inst.keyIndex);
                } else if (inst.op == il::Op::AccessorDef && inst.operands.size() >= 3 &&
                           inst.keyIndex < module_.keyConstants.size()) {
                    const uint32_t gfn = calleeOfVal(inst.operands[1]);
                    if (gfn != kNoFunction) recordAccessor(protoGetters_, inst.keyIndex, gfn);
                    const uint32_t sfn = calleeOfVal(inst.operands[2]);
                    if (sfn != kNoFunction) recordAccessor(protoSetters_, inst.keyIndex, sfn);
                } else if (inst.op == il::Op::PropSet && inst.operands.size() >= 2 &&
                           inst.keyIndex < module_.keyConstants.size()) {
                    const ValueId recv = inst.operands[0];
                    const ValueId val = inst.operands[1];
                    const std::string& key = module_.keyConstants[inst.keyIndex];
                    if (key == "prototype" && val < defs.size() && defs[val] != nullptr &&
                        defs[val]->op == il::Op::ObjectLiteral && defs[val]->immI32 >= 0 &&
                        static_cast<size_t>(defs[val]->immI32) < module_.objectLiterals.size()) {
                        const il::Instruction& litInst = *defs[val];
                        const auto& keys = module_.objectLiterals[litInst.immI32].keys;
                        for (size_t k = 0; k < keys.size() && k < litInst.operands.size(); ++k) {
                            const uint32_t callee = calleeOfVal(litInst.operands[k]);
                            if (callee != kNoFunction) recordMethod(keys[k], callee);
                            else taintKey(keys[k]);
                        }
                        continue;
                    }
                    const uint32_t callee = calleeOfVal(val);
                    const bool isProtoRecv =
                        recv < defs.size() && defs[recv] != nullptr && defs[recv]->op == il::Op::PropGet &&
                        defs[recv]->keyIndex < module_.keyConstants.size() &&
                        module_.keyConstants[defs[recv]->keyIndex] == "prototype";
                    const bool isStaticFnRecv = calleeOfVal(recv) != kNoFunction;
                    if (callee != kNoFunction && (isProtoRecv || isStaticFnRecv)) {
                        recordMethod(inst.keyIndex, callee);
                    } else if (isProtoRecv || isStaticFnRecv) {
                        taintKey(inst.keyIndex);
                    }
                }
            }
        }
    }
}

std::optional<SitePlan> StaticEvidence::planMethod(const il::Instruction& inst, const FunctionFacts& facts,
                                                   BlockId block, uint32_t index) const {
    if (!facts.allowAnyBlock && !facts.isHelper && !facts.calledInLoop &&
        (block >= facts.inLoop.size() || !facts.inLoop[block])) {
        return std::nullopt;
    }
    if (inst.operands.empty() || inst.keyIndex >= module_.keyConstants.size()) return std::nullopt;
    for (ValueId v : inst.operands) {
        if (v >= facts.types.size() || facts.types[v] != il::Type::Dynamic) return std::nullopt;
    }
    if (inst.operands[0] < facts.collectionKind.size() && facts.collectionKind[inst.operands[0]] >= 0 &&
        inst.operands.size() >= 2) {
        const int8_t ck = facts.collectionKind[inst.operands[0]];
        const std::string& mkey = module_.keyConstants[inst.keyIndex];
        int32_t cop = -1;
        if (ck == BRONZE_ABI_COLLECTION_MAP) {
            if (mkey == "get") cop = BRONZE_ABI_COLLECTION_MAP_GET;
            else if (mkey == "has") cop = BRONZE_ABI_COLLECTION_MAP_HAS;
            else if (mkey == "set") cop = BRONZE_ABI_COLLECTION_MAP_SET;
        } else if (ck == BRONZE_ABI_COLLECTION_SET) {
            if (mkey == "has") cop = BRONZE_ABI_COLLECTION_SET_HAS;
            else if (mkey == "add") cop = BRONZE_ABI_COLLECTION_SET_ADD;
        } else if (ck == BRONZE_ABI_COLLECTION_WEAKMAP) {
            if (mkey == "get") cop = BRONZE_ABI_COLLECTION_WEAKMAP_GET;
            else if (mkey == "has") cop = BRONZE_ABI_COLLECTION_WEAK_HAS;
            else if (mkey == "set") cop = BRONZE_ABI_COLLECTION_WEAKMAP_SET;
        } else if (ck == BRONZE_ABI_COLLECTION_WEAKSET) {
            if (mkey == "has") cop = BRONZE_ABI_COLLECTION_WEAK_HAS;
            else if (mkey == "add") cop = BRONZE_ABI_COLLECTION_WEAKSET_ADD;
        }
        if (cop >= 0) {
            SitePlan plan;
            plan.kind = SiteKind::CollectionCall;
            plan.block = block;
            plan.index = index;
            plan.intrinsic = cop;
            plan.collectionClass = ck;
            return plan;
        }
    }
    if (inst.operands[0] < facts.isDenseArray.size() && facts.isDenseArray[inst.operands[0]] != 0) {
        const std::string& mkey = module_.keyConstants[inst.keyIndex];
        const size_t argc = inst.operands.size() - 1;
        if ((mkey == "push" && argc >= 1 && argc <= 8) || (mkey == "pop" && argc == 0)) {
            SitePlan plan;
            plan.kind = mkey == "push" ? SiteKind::ArrayPush : SiteKind::ArrayPop;
            plan.block = block;
            plan.index = index;
            return plan;
        }
    }
    if (auto clsPlan = planMethodFromClass(inst, facts, block, index)) return clsPlan;
    auto it = protoMethods_.find(inst.keyIndex);
    if (it == protoMethods_.end() || it->second.conflict || it->second.callees.empty() ||
        it->second.callees.size() > kMaxChainShapes) {
        return std::nullopt;
    }
    const size_t argc = inst.operands.size() - 1;
    std::vector<uint32_t> targets;
    for (uint32_t target : it->second.callees) {
        if (target >= module_.functions.size()) return std::nullopt;
        const il::Function& calleeFn = module_.functions[target];
        if (!functionMaySpeculate(calleeFn) ||
            (countFnInsts(calleeFn) > kMaxInlinableMethodInsts && !isEligible(target)) ||
            !directCallFits(module_, calleeFn, argc)) {
            return std::nullopt;
        }
        targets.push_back(target);
    }

    bool allClosed = !targets.empty();
    for (uint32_t t : targets) {
        auto oit = methodOwnerClass_.find(t);
        if (oit == methodOwnerClass_.end() || closedShapeName(oit->second).empty()) {
            allClosed = false;
            break;
        }
    }

    SitePlan plan;
    plan.kind = SiteKind::MemberMethod;
    plan.block = block;
    plan.index = index;
    plan.callees = std::move(targets);
    plan.calleesOpen = !allClosed;
    padOpenMemberCells(plan);
    return plan;
}

std::optional<SitePlan> StaticEvidence::planConstruct(const il::Instruction& inst, const FunctionFacts& facts,
                                                      BlockId block, uint32_t index) const {
    if (!facts.allowAnyBlock && !facts.isHelper &&
        (block >= facts.inLoop.size() || !facts.inLoop[block])) {
        return std::nullopt;
    }
    if (inst.operands.empty()) return std::nullopt;
    for (ValueId v : inst.operands) {
        if (v >= facts.types.size() || facts.types[v] != il::Type::Dynamic) return std::nullopt;
    }
    const ValueId ctor = inst.operands[0];
    if (ctor >= facts.knownCallee.size() || facts.knownCallee[ctor] == kNoFunction) return std::nullopt;
    const uint32_t target = facts.knownCallee[ctor];
    if (target >= module_.functions.size() ||
        !constructFits(module_, module_.functions[target], inst.operands.size() - 1)) {
        return std::nullopt;
    }
    SitePlan plan;
    plan.kind = SiteKind::Construct;
    plan.block = block;
    plan.index = index;
    plan.callee = target;
    return plan;
}

void StaticEvidence::collectCallTargets(const il::Instruction& inst,
                                        const std::vector<const il::Instruction*>& defs,
                                        const std::vector<int32_t>& depths,
                                        std::vector<uint32_t>& out, uint32_t& specSites) const {
    const size_t numFns = module_.functions.size();
    auto resolveDirect = [&](ValueId calleeVal, bool allowMath) {
        if (calleeVal >= defs.size()) return;
        const il::Instruction* cd = defs[calleeVal];
        if (cd == nullptr) return;
        if ((cd->op == il::Op::CreateFunction || cd->op == il::Op::FunctionRef) &&
            cd->calleeIndex < numFns) {
            out.push_back(cd->calleeIndex);
            ++specSites;
        } else if ((cd->op == il::Op::EnvGet || cd->op == il::Op::EnvGetTdz) &&
                   !cd->operands.empty() && cd->operands[0] < depths.size() &&
                   depths[cd->operands[0]] >= 0 &&
                   depths[cd->operands[0]] == static_cast<int32_t>(cd->envDepth)) {
            auto it = envSlots_.find(cd->envIndex);
            if (it != envSlots_.end() && it->second.writes == 1 && it->second.callee != kNoFunction) {
                out.push_back(it->second.callee);
                ++specSites;
            } else if (allowMath && it != envSlots_.end() && it->second.writes == 1 &&
                       it->second.mathIntrinsic >= 0) {
                ++specSites;
            }
        } else if (cd->op == il::Op::Call && cd->calleeIndex < fnReturnCallee_.size() &&
                   fnReturnCallee_[cd->calleeIndex] < numFns) {
            out.push_back(fnReturnCallee_[cd->calleeIndex]);
            ++specSites;
        }
    };

    if (inst.op == il::Op::Call && inst.calleeIndex < numFns) {
        out.push_back(inst.calleeIndex);
        ++specSites;
    } else if (inst.op == il::Op::DynamicCall && inst.operands.size() >= 2) {
        resolveDirect(inst.operands[0], true);
    } else if (inst.op == il::Op::Construct && !inst.operands.empty()) {
        resolveDirect(inst.operands[0], false);
    } else if (inst.op == il::Op::MethodCall && !inst.operands.empty() &&
               inst.keyIndex < module_.keyConstants.size()) {
        if (inst.operands[0] < defs.size()) {
            const il::Instruction* rd = defs[inst.operands[0]];
            if (rd != nullptr && rd->op == il::Op::GlobalGet &&
                rd->keyIndex < module_.keyConstants.size() &&
                pinnedIntrinsicForKey(module_.keyConstants[rd->keyIndex],
                                      module_.keyConstants[inst.keyIndex]) >= 0) {
                ++specSites;
                return;
            }
        }
        auto it = protoMethods_.find(inst.keyIndex);
        if (it != protoMethods_.end() && !it->second.conflict && !it->second.callees.empty() &&
            it->second.callees.size() <= kMaxChainShapes) {
            for (uint32_t c : it->second.callees) out.push_back(c);
            ++specSites;
        }
    } else if ((inst.op == il::Op::PropGet || inst.op == il::Op::PropSet) &&
               inst.keyIndex < module_.keyConstants.size()) {
        const auto& tbl = inst.op == il::Op::PropSet ? protoSetters_ : protoGetters_;
        auto it = tbl.find(inst.keyIndex);
        if (it != tbl.end() && !it->second.conflict && !it->second.callees.empty() &&
            it->second.callees.size() <= kMaxChainShapes) {
            for (uint32_t c : it->second.callees) out.push_back(c);
        }
    }
}

void StaticEvidence::refineElemIndexTags(const il::Function& fn,
                                         const std::vector<const il::Instruction*>& defs,
                                         FunctionFacts& out) const {
    if (out.hasBigInt) return;
    const size_t n = fn.valueCount;
    auto upgradeInt = [&](ValueId v) {
        if (v >= n || out.mayBeNonNumeric[v]) return;
        if (out.valTag[v] == TagUnknown || out.valTag[v] == TagLikelyNum) {
            out.valTag[v] = TagProvenInt;
        }
    };
    for (const il::Block& b : fn.blocks) {
        for (const il::Instruction& inst : b.instructions) {
            if ((inst.op != il::Op::ElemGet && inst.op != il::Op::ElemSet) ||
                inst.operands.size() < 2) continue;
            const ValueId recv = inst.operands[0];
            const ValueId idx = inst.operands[1];
            if (recv >= n || idx >= n) continue;
            if (out.viewKind[recv] < 0 && !out.isDenseArray[recv]) continue;
            const il::Instruction* id = defs[idx];
            if (id != nullptr && (id->op == il::Op::Add || id->op == il::Op::Sub) &&
                id->operands.size() == 2 && id->operands[0] < n && id->operands[1] < n) {
                const ValueId a = id->operands[0], c = id->operands[1];
                if (out.valTag[c] == TagProvenInt) upgradeInt(a);
                if (out.valTag[a] == TagProvenInt) upgradeInt(c);
                if (out.valTag[a] == TagProvenInt && out.valTag[c] == TagProvenInt) {
                    upgradeInt(idx);
                }
            }
        }
    }
}

std::optional<SitePlan> StaticEvidence::planPropFromClass(const il::Instruction& inst, const FunctionFacts& facts,
                                                          bool write, BlockId block, uint32_t index) const {
    if (inst.operands.empty() || inst.operands[0] >= facts.valClass.size()) return std::nullopt;
    const SmallClassSet& cs = facts.valClass[inst.operands[0]];
    if (!cs.usable()) return std::nullopt;
    const int32_t maxStaticSlot = compactForJit_
                                      ? static_cast<int32_t>(BRONZE_ABI_OBJ_OVERFLOW_SLOT) + 8
                                      : static_cast<int32_t>(BRONZE_ABI_SLOTKEY_MIN_SLOTS);

    bool allOwnSlots = true;
    std::vector<int32_t> slots;
    for (uint8_t i = 0; i < cs.count; ++i) {
        const StaticClass& sc = staticClasses_[cs.ids[i]];
        auto it = sc.fieldSlots.find(inst.keyIndex);
        if (it == sc.fieldSlots.end() || it->second < 0 || it->second >= maxStaticSlot) {
            allOwnSlots = false;
            break;
        }
        if (std::find(slots.begin(), slots.end(), it->second) == slots.end()) slots.push_back(it->second);
    }
    if (allOwnSlots && !slots.empty() && slots.size() <= kMaxChainShapes) {
        if (write && isCtorThisWrite(facts.fnIndex, inst.operands[0])) return std::nullopt;
        auto pit = propFacts_.find(inst.keyIndex);
        const bool readAsNumber =
            !write && pit != propFacts_.end() && !pit->second.nonNum && !pit->second.sawKnownNonNum &&
            inst.keyIndex < module_.keyConstants.size() &&
            numberKeys_.count(module_.keyConstants[inst.keyIndex]) != 0;
        const auto oitThis = inst.operands[0] == 0 ? methodOwnerClass_.find(facts.fnIndex) : methodOwnerClass_.end();
        const bool isMethodThis = oitThis != methodOwnerClass_.end() && oitThis->second == cs.ids[0];
        if (cs.count <= 2 && (!compactForJit_ || (cs.count == 1 && isMethodThis))) {
            bool allClosed = true;
            std::vector<ShapeSlot> closedShapes;
            for (uint8_t i = 0; i < cs.count; ++i) {
                const StaticClass& sc = staticClasses_[cs.ids[i]];
                const std::string shapeKey = facts.fnIndex != sc.ctorFn ? closedShapeName(cs.ids[i]) : std::string();
                auto sit = sc.fieldSlots.find(inst.keyIndex);
                if (shapeKey.empty() || sit == sc.fieldSlots.end()) { allClosed = false; break; }
                closedShapes.push_back(ShapeSlot{shapeKey, sit->second,
                                                 readAsNumber && sit->second < BRONZE_ABI_SHAPE_DOUBLE_SLOT_LIMIT});
            }
            if (allClosed && !closedShapes.empty()) {
                SitePlan plan;
                plan.kind = write ? SiteKind::PropWrite : SiteKind::PropRead;
                plan.block = block;
                plan.index = index;
                plan.shapes = std::move(closedShapes);
                return plan;
            }
        }
        SitePlan plan;
        plan.kind = write ? SiteKind::PropSlotWrite : SiteKind::PropSlotRead;
        plan.block = block;
        plan.index = index;
        plan.cleanSlotOnly = write ? (slots.size() == 1) : (slots.size() <= 2);
        for (int32_t slot : slots) {
            plan.shapes.push_back(ShapeSlot{std::string(), slot,
                                            readAsNumber && slot < BRONZE_ABI_SHAPE_DOUBLE_SLOT_LIMIT});
        }
        return plan;
    }

    // Class-resolved prototype getter/setter (`MemberGet` / `MemberSet`).
    const size_t argc = write ? 1u : 0u;
    std::vector<uint32_t> callees;
    auto addAccessorCallee = [&](uint32_t found) -> bool {
        if (found == kNoFunction || found >= module_.functions.size()) return false;
        const il::Function& cfn = module_.functions[found];
        if (!functionMaySpeculate(cfn) ||
            (countFnInsts(cfn) > kMaxInlinableMethodInsts && !isEligible(found)) ||
            !directCallFits(module_, cfn, argc)) {
            return false;
        }
        if (std::find(callees.begin(), callees.end(), found) == callees.end()) callees.push_back(found);
        return callees.size() <= kMaxChainShapes;
    };
    for (uint8_t i = 0; i < cs.count; ++i) {
        StaticClassId cur = cs.ids[i];
        uint32_t found = kNoFunction;
        for (int hop = 0; hop < 4 && cur != kNoStaticClass; ++hop) {
            const auto& accMap = write ? staticClasses_[cur].setters : staticClasses_[cur].getters;
            if (auto ait = accMap.find(inst.keyIndex); ait != accMap.end()) { found = ait->second; break; }
            cur = staticClasses_[cur].parent;
        }
        if (!addAccessorCallee(found)) return std::nullopt;
        if (staticClasses_[cs.ids[i]].hasSubclasses) {
            for (StaticClassId sc = 0; sc < staticClasses_.size(); ++sc) {
                const auto& accMap = write ? staticClasses_[sc].setters : staticClasses_[sc].getters;
                auto ait = accMap.find(inst.keyIndex);
                if (ait == accMap.end() || ait->second == found) continue;
                StaticClassId p = staticClasses_[sc].parent;
                for (int hop = 0; hop < 3 && p != kNoStaticClass; ++hop) {
                    if (p == cs.ids[i]) {
                        if (!addAccessorCallee(ait->second)) return std::nullopt;
                        break;
                    }
                    p = staticClasses_[p].parent;
                }
            }
        }
    }
    if (callees.empty()) return std::nullopt;
    SitePlan plan;
    plan.kind = write ? SiteKind::MemberSet : SiteKind::MemberGet;
    plan.block = block;
    plan.index = index;
    plan.callees = std::move(callees);
    plan.calleesOpen = true;
    padOpenMemberCells(plan);
    return plan;
}

std::optional<SitePlan> StaticEvidence::planMethodFromClass(const il::Instruction& inst, const FunctionFacts& facts,
                                                            BlockId block, uint32_t index) const {
    if (inst.operands.empty() || inst.operands[0] >= facts.valClass.size()) return std::nullopt;
    const SmallClassSet& cs = facts.valClass[inst.operands[0]];
    if (!cs.usable()) return std::nullopt;
    const size_t argc = inst.operands.size() - 1;
    std::vector<uint32_t> callees;
    auto addMethodCallee = [&](uint32_t found) -> bool {
        if (found == kNoFunction || found >= module_.functions.size()) return false;
        const il::Function& cfn = module_.functions[found];
        if (!functionMaySpeculate(cfn) ||
            (countFnInsts(cfn) > kMaxInlinableMethodInsts && !isEligible(found)) ||
            !directCallFits(module_, cfn, argc)) {
            return false;
        }
        if (std::find(callees.begin(), callees.end(), found) == callees.end()) callees.push_back(found);
        return callees.size() <= kMaxChainShapes;
    };
    for (uint8_t i = 0; i < cs.count; ++i) {
        StaticClassId cur = cs.ids[i];
        uint32_t found = kNoFunction;
        for (int hop = 0; hop < 4 && cur != kNoStaticClass; ++hop) {
            auto mit = staticClasses_[cur].methods.find(inst.keyIndex);
            if (mit != staticClasses_[cur].methods.end()) { found = mit->second; break; }
            cur = staticClasses_[cur].parent;
        }
        if (!addMethodCallee(found)) return std::nullopt;
        if (staticClasses_[cs.ids[i]].hasSubclasses) {
            for (StaticClassId sc = 0; sc < staticClasses_.size(); ++sc) {
                auto mit = staticClasses_[sc].methods.find(inst.keyIndex);
                if (mit == staticClasses_[sc].methods.end() || mit->second == found) continue;
                StaticClassId p = staticClasses_[sc].parent;
                for (int hop = 0; hop < 3 && p != kNoStaticClass; ++hop) {
                    if (p == cs.ids[i]) {
                        if (!addMethodCallee(mit->second)) return std::nullopt;
                        break;
                    }
                    p = staticClasses_[p].parent;
                }
            }
        }
    }
    if (callees.empty()) return std::nullopt;
    bool allClosed = true;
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
    padOpenMemberCells(plan);
    return plan;
}

}  // namespace bronze::opt::speculate
