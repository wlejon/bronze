#include "opt/speculate/static_evidence.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "abi/bronze_abi.h"
#include "il/il_op.h"
#include "opt/core/cfg.h"
#include "opt/core/loops.h"
#include "opt/speculate/context.h"
#include "opt/speculate/policy.h"
#include "opt/speculate/sites.h"

namespace bronze::opt::speculate {

namespace {

bool isIntViewKind(int32_t kind) {
    return kind != kNoViewKind && kind != kDenseArray &&
           kind != BRONZE_ABI_TA_KIND_FLOAT32 &&
           kind != BRONZE_ABI_TA_KIND_FLOAT64 &&
           kind != BRONZE_ABI_TA_KIND_UINT32;
}

bool isNumericOrLikely(uint8_t t) {
    return t == StaticEvidence::TagProvenInt || t == StaticEvidence::TagProvenDouble ||
           t == StaticEvidence::TagLikelyNum;
}

std::optional<int32_t> staticIndexKey(const std::string& k) {
    if (k.empty() || k.size() > 10 || (k.size() > 1 && k[0] == '0')) return std::nullopt;
    int64_t v = 0;
    for (char c : k) {
        if (c < '0' || c > '9') return std::nullopt;
        v = v * 10 + (c - '0');
    }
    if (v > INT32_MAX) return std::nullopt;
    return static_cast<int32_t>(v);
}

}  // namespace

StaticEvidence::FunctionFacts StaticEvidence::analyzeFunction(uint32_t fnIndex) const {
    const il::Function& fn = module_.functions[fnIndex];
    FunctionFacts out;
    out.fnIndex = fnIndex;
    out.hasBigInt = fnIndex < fnHasBigInt_.size() && fnHasBigInt_[fnIndex] != 0;
    out.isHelper = fnIndex < isHelper_.size() && isHelper_[fnIndex] != 0;
    out.calledInLoop = fnIndex < calledInLoop_.size() && calledInLoop_[fnIndex] != 0;
    out.blockCount = static_cast<uint32_t>(fn.blocks.size());

    const Cfg cfg(fn);
    const DomTree dom(cfg);
    const LoopForest loops(cfg, dom);
    out.inLoop.assign(fn.blocks.size(), 0);
    for (BlockId b = 0; b < fn.blocks.size(); ++b) {
        if (loops.depth(b) > 0) out.inLoop[b] = 1;
    }

    const size_t n = fn.valueCount;
    out.types = valueTypes(fn);
    out.valTag.assign(n, TagUnknown);
    out.mayBeNonNumeric.assign(n, 0);
    out.mayBeNonView.assign(n, 0);
    out.viewKind.assign(n, kNoViewKind);
    out.isDenseArray.assign(n, 0);
    out.isString.assign(n, 0);
    out.collectionKind.assign(n, -1);
    out.knownCallee.assign(n, kNoFunction);
    out.knownMath.assign(n, -1);
    out.fromCall.assign(n, kNoFunction);

    std::vector<const il::Instruction*> defs(n, nullptr);
    std::vector<int32_t> depths;
    computeModEnvDepths(fn, fnEnvDepthToMod_[fnIndex], depths);

    std::unordered_map<ValueId, std::vector<ValueId>> phiIn;
    std::unordered_map<BlockId, const il::Block*> byId;
    for (const il::Block& b : fn.blocks) {
        byId[b.id] = &b;
        for (const il::BlockParam& bp : b.params) {
            if (bp.id >= n) continue;
            if (bp.type == il::Type::I32) out.valTag[bp.id] = TagProvenInt;
            else if (bp.type == il::Type::F64) out.valTag[bp.id] = TagProvenDouble;
            else if (bp.type == il::Type::Str || bp.type == il::Type::Bool) out.valTag[bp.id] = TagNonNumeric;
        }
        for (const il::Instruction& inst : b.instructions) {
            if (inst.result != il::kNoValue && inst.result < n) defs[inst.result] = &inst;
        }
    }
    // A function's parameter i is value i (il.h Function::params; the entry
    // block takes no block parameters).
    if (!fn.blocks.empty()) {
        for (size_t p = 0; p < fn.params.size(); ++p) {
            const ValueId pid = static_cast<ValueId>(p);
            if (pid >= n) continue;
            const uint64_t key = (uint64_t{fnIndex} << 32) | static_cast<uint32_t>(p);
            auto it = paramFacts_.find(key);
            if (it != paramFacts_.end() && it->second.calls > 0) {
                if (it->second.viewKind >= 0 && !it->second.viewConflict) out.viewKind[pid] = it->second.viewKind;
                if (it->second.isArray && !it->second.arrayConflict) out.isDenseArray[pid] = 1;
                if (it->second.isString && !it->second.stringConflict) out.isString[pid] = 1;
                if (it->second.sawNonNumeric) out.mayBeNonNumeric[pid] = 1;
                if (it->second.sawNonView) out.mayBeNonView[pid] = 1;
                if (!it->second.numTagConflict && !it->second.sawNonNumeric &&
                    (it->second.numTag == TagProvenInt || it->second.numTag == TagProvenDouble) &&
                    !out.hasBigInt && out.valTag[pid] == TagUnknown) {
                    out.valTag[pid] = it->second.numTag;
                }
            }
        }
    }
    auto addEdges = [&](const il::BlockTarget& t) {
        auto it = byId.find(t.block);
        if (it == byId.end()) return;
        const auto& params = it->second->params;
        for (size_t i = 0; i < params.size() && i < t.args.size(); ++i) {
            phiIn[params[i].id].push_back(t.args[i]);
        }
    };
    for (const il::Block& b : fn.blocks) {
        for (const il::Instruction& inst : b.instructions) {
            addEdges(inst.target);
            addEdges(inst.elseTarget);
        }
    }

    auto setTag = [&](ValueId v, uint8_t t) {
        if (v >= n) return;
        if (out.valTag[v] == TagNonNumeric) return;
        if (t == TagNonNumeric) {
            out.valTag[v] = TagNonNumeric;
            return;
        }
        if (out.valTag[v] == TagUnknown ||
            (out.valTag[v] == TagLikelyNum && (t == TagProvenInt || t == TagProvenDouble)) ||
            (out.valTag[v] == TagProvenInt && t == TagProvenDouble)) {
            out.valTag[v] = t;
        }
    };

    std::vector<uint8_t> strictlyNumericUse(n, 0);
    if (!out.hasBigInt) {
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (isStrictNumericOp(inst.op)) {
                    for (ValueId op : inst.operands) {
                        if (op < n) strictlyNumericUse[op] = 1;
                    }
                }
            }
        }
    }

    auto ctorViewKindOf = [&](ValueId v) -> int32_t {
        if (v >= n || defs[v] == nullptr) return kNoViewKind;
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

    struct LocalEnvFact {
        uint32_t writes = 0;
        int32_t viewKind = kNoViewKind;
        bool viewConflict = false;
        bool isArray = false;
        bool arrayConflict = false;
        bool isString = false;
        bool stringConflict = false;
        uint32_t callee = kNoFunction;
        bool calleeConflict = false;
        uint8_t valTag = TagUnknown;
        bool tagConflict = false;
    };
    auto isStepOf = [&](auto& self, ValueId v, ValueId targetPhi, bool wantInt, int depth,
                        ValueId* seen, size_t& seenCount) -> bool {
        if (v == targetPhi) return true;
        if (v >= n) return false;
        const uint8_t st = out.valTag[v];
        if (wantInt ? (st == TagProvenInt) : isNumericOrLikely(st)) return true;
        const il::Instruction* sd = defs[v];
        if (sd == nullptr) {
            for (size_t si = 0; si < seenCount; ++si) if (seen[si] == v) return true;
            if (depth <= 0 || seenCount >= 32) return false;
            auto pit = phiIn.find(v);
            if (pit == phiIn.end() || pit->second.empty() || pit->second.size() > 4) return false;
            seen[seenCount++] = v;
            for (ValueId in : pit->second) {
                if (in != v && !self(self, in, targetPhi, wantInt, depth - 1, seen, seenCount)) return false;
            }
            return true;
        }
        if (depth <= 0) return false;
        if ((sd->op == il::Op::ToNumeric || sd->op == il::Op::NumericStep) && !sd->operands.empty()) {
            return self(self, sd->operands[0], targetPhi, wantInt, depth - 1, seen, seenCount);
        }
        if ((sd->op == il::Op::Add || sd->op == il::Op::Sub || (!wantInt && sd->op == il::Op::Mul)) &&
            sd->operands.size() == 2) {
            const ValueId a = sd->operands[0], b = sd->operands[1];
            auto ok = [&](ValueId o) {
                const uint8_t ot = o < n ? out.valTag[o] : static_cast<uint8_t>(TagUnknown);
                return wantInt ? (ot == TagProvenInt) : isNumericOrLikely(ot);
            };
            if (self(self, a, targetPhi, wantInt, depth - 1, seen, seenCount) && ok(b)) return true;
            if (sd->op != il::Op::Sub && self(self, b, targetPhi, wantInt, depth - 1, seen, seenCount) && ok(a)) return true;
        }
        return false;
    };
    auto constIntValue = [&](ValueId v, int32_t& outVal) -> bool {
        if (v >= n || defs[v] == nullptr) return false;
        const il::Instruction* d = defs[v];
        if (d->op == il::Op::Box && !d->operands.empty() && d->operands[0] < n) d = defs[d->operands[0]];
        if (d == nullptr) return false;
        if (d->op == il::Op::ConstI32) {
            outVal = d->immI32;
            return true;
        }
        if (d->op == il::Op::ConstF64 && isInt32Constant(d->immF64)) {
            outVal = static_cast<int32_t>(d->immF64);
            return true;
        }
        return false;
    };

    std::unordered_map<uint64_t, LocalEnvFact> localEnvSlots;
    constexpr int kStaticRounds = 5;
    for (int round = 0; round < kStaticRounds; ++round) {
        localEnvSlots.clear();
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op != il::Op::EnvSet || inst.envDepth != 0 || inst.operands.size() < 2) continue;
                const ValueId env = inst.operands[0];
                const ValueId val = inst.operands[1];
                if (env >= n || val >= n || defs[env] == nullptr || defs[env]->op != il::Op::EnvCreate) continue;
                const uint64_t lkey = (uint64_t{env} << 32) | inst.envIndex;
                LocalEnvFact& lf = localEnvSlots[lkey];
                const il::Instruction* vd = defs[val];
                if (vd != nullptr && (vd->op == il::Op::ConstUndefined || vd->op == il::Op::ConstNull)) {
                    continue;
                }
                // Safe optional-param capture in entry block (e.g. `if (!buf) buf = new Uint8Array(...)`):
                // ignore an initial untyped param store when the param never observed a non-view arg.
                if (b.id == 0 && vd == nullptr && !fn.blocks.empty() &&
                    val < fn.params.size() && out.viewKind[val] == kNoViewKind &&
                    !out.mayBeNonView[val]) {
                    continue;
                }
                ++lf.writes;
                if (out.viewKind[val] >= 0) {
                    if (lf.viewKind == kNoViewKind && !lf.viewConflict) lf.viewKind = out.viewKind[val];
                    else if (lf.viewKind != out.viewKind[val]) {
                        lf.viewKind = kNoViewKind;
                        lf.viewConflict = true;
                    }
                } else {
                    lf.viewKind = kNoViewKind;
                    lf.viewConflict = true;
                }
                if (out.isDenseArray[val]) {
                    if (!lf.arrayConflict) lf.isArray = true;
                } else {
                    lf.isArray = false;
                    lf.arrayConflict = true;
                }
                if (out.isString[val]) {
                    if (!lf.stringConflict) lf.isString = true;
                } else {
                    lf.isString = false;
                    lf.stringConflict = true;
                }
                if (out.knownCallee[val] != kNoFunction) {
                    if (lf.callee == kNoFunction && !lf.calleeConflict) lf.callee = out.knownCallee[val];
                    else if (lf.callee != out.knownCallee[val]) {
                        lf.callee = kNoFunction;
                        lf.calleeConflict = true;
                    }
                } else {
                    lf.callee = kNoFunction;
                    lf.calleeConflict = true;
                }
                const uint8_t vt = out.valTag[val];
                if ((vt == TagProvenInt || vt == TagProvenDouble) && !lf.tagConflict) {
                    if (lf.valTag == TagUnknown) lf.valTag = vt;
                    else if (lf.valTag != vt) lf.valTag = TagProvenDouble;
                } else {
                    lf.valTag = TagUnknown;
                    lf.tagConflict = true;
                }
            }
        }
        for (const il::Block& b : fn.blocks) {
            for (const il::BlockParam& bp : b.params) {
                if (bp.id >= n) continue;
                auto it = phiIn.find(bp.id);
                if (it == phiIn.end() || it->second.empty()) continue;

                int32_t vk = kNoViewKind;
                bool vkHardConflict = false;
                bool arrAll = true;
                bool strAll = true;
                bool anyIn = false;
                bool anyNonNum = false;
                bool anyMayBeNonNum = false;
                bool anyMayBeNonView = false;
                bool allInt = true;
                bool allNum = true;
                for (ValueId src : it->second) {
                    if (src == bp.id || src >= n) continue;
                    anyIn = true;
                    if (out.viewKind[src] >= 0) {
                        if (vk == kNoViewKind) vk = out.viewKind[src];
                        else if (vk != out.viewKind[src]) vkHardConflict = true;
                    } else {
                        const il::Instruction* sd = defs[src];
                        const bool isNonViewVal =
                            out.mayBeNonView[src] != 0 ||
                            out.isDenseArray[src] || out.isString[src] ||
                            out.valTag[src] == TagProvenInt || out.valTag[src] == TagProvenDouble ||
                            (sd != nullptr &&
                             (sd->op == il::Op::ObjectLiteral || sd->op == il::Op::CreateObject ||
                              sd->op == il::Op::CreateThis || sd->op == il::Op::CreateFunction ||
                              sd->op == il::Op::FunctionRef || sd->op == il::Op::ConstBool));
                        if (isNonViewVal) vkHardConflict = true;
                    }
                    if (!out.isDenseArray[src]) arrAll = false;
                    if (!out.isString[src]) strAll = false;
                    if (out.mayBeNonNumeric[src]) anyMayBeNonNum = true;
                    if (out.mayBeNonView[src]) anyMayBeNonView = true;
                    const uint8_t st = out.valTag[src];
                    if (st == TagNonNumeric) anyNonNum = true;
                    if (st != TagProvenInt) allInt = false;
                    if (!isNumericOrLikely(st)) allNum = false;
                }
                if (anyIn) {
                    if (vk >= 0 && !vkHardConflict) out.viewKind[bp.id] = vk;
                    if (arrAll) out.isDenseArray[bp.id] = 1;
                    if (strAll) out.isString[bp.id] = 1;
                    if (anyMayBeNonNum) out.mayBeNonNumeric[bp.id] = 1;
                    if (anyMayBeNonView) out.mayBeNonView[bp.id] = 1;
                    if (anyNonNum) setTag(bp.id, TagNonNumeric);
                    else if (allInt) setTag(bp.id, TagProvenInt);
                    else if (!out.hasBigInt && !out.mayBeNonNumeric[bp.id] &&
                             b.id < out.inLoop.size() && out.inLoop[b.id]) {
                        bool idxIntOk = out.valTag[bp.id] != TagProvenDouble;
                        bool sawSeedInt = false;
                        bool numPhiOk = true;
                        bool sawSeedNum = false;
                        for (ValueId src : it->second) {
                            if (src == bp.id || src >= n) continue;
                            const uint8_t st = out.valTag[src];
                            if (st == TagProvenInt) {
                                sawSeedInt = true;
                                sawSeedNum = true;
                                continue;
                            }
                            if (isNumericOrLikely(st)) {
                                sawSeedNum = true;
                                idxIntOk = false;
                                continue;
                            }
                            ValueId seenInt[32], seenNum[32];
                            size_t seenIntN = 0, seenNumN = 0;
                            if (idxIntOk && !isStepOf(isStepOf, src, bp.id, true, 24, seenInt, seenIntN)) idxIntOk = false;
                            if (numPhiOk && !isStepOf(isStepOf, src, bp.id, false, 24, seenNum, seenNumN)) numPhiOk = false;
                        }
                        if (idxIntOk && sawSeedInt) setTag(bp.id, TagProvenInt);
                        else if (allNum || (numPhiOk && sawSeedNum)) setTag(bp.id, TagProvenDouble);
                        else if (strictlyNumericUse[bp.id] && out.valTag[bp.id] == TagUnknown) {
                            setTag(bp.id, TagLikelyNum);
                        }
                    } else if (allNum) setTag(bp.id, TagProvenDouble);
                    else if (strictlyNumericUse[bp.id] && !out.mayBeNonNumeric[bp.id] &&
                             out.valTag[bp.id] == TagUnknown) {
                        setTag(bp.id, TagLikelyNum);
                    }
                }
            }

            for (const il::Instruction& inst : b.instructions) {
                const ValueId r = inst.result;
                if (r == il::kNoValue || r >= n) continue;
                if (inst.type == il::Type::Bool || inst.type == il::Type::Str) {
                    setTag(r, TagNonNumeric);
                    if (inst.type == il::Type::Str) out.isString[r] = 1;
                }

                switch (inst.op) {
                    case il::Op::ConstI32:
                        setTag(r, TagProvenInt);
                        break;
                    case il::Op::ConstF64:
                        setTag(r, isInt32Constant(inst.immF64) ? TagProvenInt : TagProvenDouble);
                        break;
                    case il::Op::Box:
                        if (inst.boxType == il::Type::I32) {
                            setTag(r, TagProvenInt);
                        } else if (inst.boxType == il::Type::F64) {
                            uint8_t t = TagProvenDouble;
                            if (!inst.operands.empty() && inst.operands[0] < n &&
                                out.valTag[inst.operands[0]] == TagProvenInt) {
                                t = TagProvenInt;
                            }
                            setTag(r, t);
                        } else if (inst.boxType == il::Type::Str) {
                            setTag(r, TagNonNumeric);
                            out.isString[r] = 1;
                        } else {
                            setTag(r, TagNonNumeric);
                        }
                        break;
                    case il::Op::ConstBool:
                    case il::Op::ConstNull:
                    case il::Op::ConstUndefined:
                    case il::Op::ConstBigInt:
                    case il::Op::ObjectLiteral:
                    case il::Op::CreateObject:
                    case il::Op::CreateThis:
                    case il::Op::ConcatBegin:
                    case il::Op::ConcatAppend:
                    case il::Op::ConcatEnd:
                    case il::Op::ConcatN:
                        setTag(r, TagNonNumeric);
                        if (inst.op == il::Op::ConcatEnd || inst.op == il::Op::ConcatN) out.isString[r] = 1;
                        break;
                    case il::Op::ArrayLiteral:
                    case il::Op::CreateArray:
                        setTag(r, TagNonNumeric);
                        out.isDenseArray[r] = 1;
                        break;
                    case il::Op::CreateFunction:
                    case il::Op::FunctionRef:
                        setTag(r, TagNonNumeric);
                        if (inst.calleeIndex < module_.functions.size()) out.knownCallee[r] = inst.calleeIndex;
                        break;
                    case il::Op::Construct:
                        setTag(r, TagNonNumeric);
                        if (!inst.operands.empty()) {
                            const int32_t vk = ctorViewKindOf(inst.operands[0]);
                            if (vk >= 0) {
                                out.viewKind[r] = vk;
                            } else if (inst.operands[0] < n && defs[inst.operands[0]] != nullptr &&
                                       defs[inst.operands[0]]->op == il::Op::GlobalGet &&
                                       defs[inst.operands[0]]->keyIndex < module_.keyConstants.size()) {
                                const std::string& cn = module_.keyConstants[defs[inst.operands[0]]->keyIndex];
                                if (cn == "Array") out.isDenseArray[r] = 1;
                                else if (cn == "Map") out.collectionKind[r] = BRONZE_ABI_COLLECTION_MAP;
                                else if (cn == "Set") out.collectionKind[r] = BRONZE_ABI_COLLECTION_SET;
                                else if (cn == "WeakMap") out.collectionKind[r] = BRONZE_ABI_COLLECTION_WEAKMAP;
                                else if (cn == "WeakSet") out.collectionKind[r] = BRONZE_ABI_COLLECTION_WEAKSET;
                            }
                        }
                        break;
                    case il::Op::EnvGet:
                    case il::Op::EnvGetTdz:
                        if (!inst.operands.empty() && inst.operands[0] < depths.size() &&
                            depths[inst.operands[0]] >= 0 &&
                            depths[inst.operands[0]] == static_cast<int32_t>(inst.envDepth)) {
                            auto it = envSlots_.find(inst.envIndex);
                            if (it != envSlots_.end()) {
                                const EnvSlotFact& sf = it->second;
                                if (sf.writes == 1 && sf.callee != kNoFunction) {
                                    out.knownCallee[r] = sf.callee;
                                    setTag(r, TagNonNumeric);
                                }
                                if (sf.writes == 1 && sf.mathIntrinsic >= 0) {
                                    out.knownMath[r] = sf.mathIntrinsic;
                                    setTag(r, TagNonNumeric);
                                }
                                if (sf.viewKind >= 0 && !sf.viewConflict) {
                                    out.viewKind[r] = sf.viewKind;
                                    setTag(r, TagNonNumeric);
                                }
                                if (sf.isArray && !sf.arrayConflict) {
                                    out.isDenseArray[r] = 1;
                                    setTag(r, TagNonNumeric);
                                }
                                if (sf.isString && !sf.stringConflict) {
                                    out.isString[r] = 1;
                                    setTag(r, TagNonNumeric);
                                }
                                if (!sf.nonNum && !sf.isBigInt && sf.numTagMask != 0) {
                                    setTag(r, sf.numTagMask == kTagInt ? TagProvenInt : TagProvenDouble);
                                }
                            }
                        } else if (!inst.operands.empty() && inst.envDepth == 0 && inst.operands[0] < n &&
                                   defs[inst.operands[0]] != nullptr &&
                                   defs[inst.operands[0]]->op == il::Op::EnvCreate) {
                            const uint64_t lkey = (uint64_t{inst.operands[0]} << 32) | inst.envIndex;
                            auto it = localEnvSlots.find(lkey);
                            if (it != localEnvSlots.end() && it->second.writes > 0) {
                                const LocalEnvFact& lf = it->second;
                                if (lf.writes == 1 && lf.callee != kNoFunction) {
                                    out.knownCallee[r] = lf.callee;
                                    setTag(r, TagNonNumeric);
                                }
                                if (lf.viewKind >= 0 && !lf.viewConflict) {
                                    out.viewKind[r] = lf.viewKind;
                                    setTag(r, TagNonNumeric);
                                }
                                if (lf.isArray && !lf.arrayConflict) {
                                    out.isDenseArray[r] = 1;
                                    setTag(r, TagNonNumeric);
                                }
                                if (lf.isString && !lf.stringConflict) {
                                    out.isString[r] = 1;
                                    setTag(r, TagNonNumeric);
                                }
                                if (!lf.tagConflict && (lf.valTag == TagProvenInt || lf.valTag == TagProvenDouble) &&
                                    !out.hasBigInt) {
                                    setTag(r, lf.valTag);
                                }
                            }
                        } else if (!inst.operands.empty() && inst.envDepth == 0 && fn.needsEnv &&
                                   !fn.params.empty() && inst.operands[0] == ValueId{0}) {
                            const uint64_t ckey = (uint64_t{fnIndex} << 32) | inst.envIndex;
                            auto it = closureEnvFacts_.find(ckey);
                            if (it != closureEnvFacts_.end() && it->second.binds > 0) {
                                if (!it->second.calleeConflict && it->second.callee != kNoFunction) {
                                    out.knownCallee[r] = it->second.callee;
                                    setTag(r, TagNonNumeric);
                                }
                                if (it->second.viewKind >= 0 && !it->second.viewConflict) {
                                    out.viewKind[r] = it->second.viewKind;
                                    setTag(r, TagNonNumeric);
                                } else if (it->second.isArray && !it->second.arrayConflict) {
                                    out.isDenseArray[r] = 1;
                                    setTag(r, TagNonNumeric);
                                } else if (!it->second.tagConflict &&
                                           (it->second.valTag == TagProvenInt ||
                                            it->second.valTag == TagProvenDouble) &&
                                           !out.hasBigInt) {
                                    setTag(r, it->second.valTag);
                                }
                            }
                        }
                        break;
                    case il::Op::PropGet:
                        if (inst.operands.size() == 1 && inst.keyIndex < module_.keyConstants.size()) {
                            const std::string& key = module_.keyConstants[inst.keyIndex];
                            const ValueId recv = inst.operands[0];
                            if (key == "length" && recv < n &&
                                (out.viewKind[recv] >= 0 || out.isDenseArray[recv] || out.isString[recv])) {
                                setTag(r, TagProvenInt);
                            } else if (recv < n && out.viewKind[recv] >= 0 && staticIndexKey(key).has_value()) {
                                setTag(r, isIntViewKind(out.viewKind[recv]) ? TagProvenInt : TagProvenDouble);
                            } else if (recv < n && out.fromCall[recv] < module_.functions.size()) {
                                const uint64_t fkey = (uint64_t{out.fromCall[recv]} << 32) | inst.keyIndex;
                                auto fit = fnReturnObjFieldViews_.find(fkey);
                                if (fit != fnReturnObjFieldViews_.end() && fit->second >= 0) {
                                    out.viewKind[r] = fit->second; setTag(r, TagNonNumeric);
                                } else {
                                    auto it = propFacts_.find(inst.keyIndex);
                                    if (it != propFacts_.end() && it->second.writes > 0) {
                                        if (it->second.viewKind >= 0 && !it->second.viewConflict) {
                                            out.viewKind[r] = it->second.viewKind; setTag(r, TagNonNumeric);
                                        } else if (it->second.isArray && !it->second.arrayConflict) {
                                            out.isDenseArray[r] = 1; setTag(r, TagNonNumeric);
                                        } else if (!it->second.sawKnownNonNum && it->second.numTagMask != 0 &&
                                                   !out.hasBigInt) {
                                            setTag(r, !it->second.nonNum
                                                          ? (it->second.numTagMask == kTagInt ? TagProvenInt : TagProvenDouble)
                                                          : TagLikelyNum);
                                        }
                                    }
                                }
                            } else {
                                auto it = propFacts_.find(inst.keyIndex);
                                if (it != propFacts_.end() && it->second.writes > 0) {
                                    if (it->second.viewKind >= 0 && !it->second.viewConflict) {
                                        out.viewKind[r] = it->second.viewKind;
                                        setTag(r, TagNonNumeric);
                                    } else if (it->second.isArray && !it->second.arrayConflict) {
                                        out.isDenseArray[r] = 1;
                                        setTag(r, TagNonNumeric);
                                    } else if (it->second.sawKnownNonNum && it->second.numTagMask == 0) {
                                        setTag(r, TagNonNumeric);
                                    } else if (!it->second.sawKnownNonNum && it->second.numTagMask != 0 && !out.hasBigInt) {
                                        setTag(r, !it->second.nonNum ? (it->second.numTagMask == kTagInt ? TagProvenInt : TagProvenDouble) : TagLikelyNum);
                                    }
                                }
                            }
                        }
                        break;
                    case il::Op::ElemGet:
                        if (!inst.operands.empty() && inst.operands[0] < n &&
                            out.viewKind[inst.operands[0]] >= 0) {
                            setTag(r, isIntViewKind(out.viewKind[inst.operands[0]]) ? TagProvenInt
                                                                                    : TagProvenDouble);
                        }
                        break;
                    case il::Op::MethodCall:
                        if (!inst.operands.empty() && inst.operands[0] < n &&
                            inst.keyIndex < module_.keyConstants.size()) {
                            const ValueId recv = inst.operands[0];
                            const std::string& key = module_.keyConstants[inst.keyIndex];
                            if ((key == "subarray" || key == "slice" || key == "fill") && out.viewKind[recv] >= 0) {
                                out.viewKind[r] = out.viewKind[recv];
                                setTag(r, TagNonNumeric);
                            } else if (key == "from" || key == "of") {
                                const int32_t vk = ctorViewKindOf(recv);
                                if (vk >= 0) {
                                    out.viewKind[r] = vk;
                                    setTag(r, TagNonNumeric);
                                }
                            } else if (key == "encode") {
                                out.viewKind[r] = BRONZE_ABI_TA_KIND_UINT8;
                                setTag(r, TagNonNumeric);
                            } else if (key == "charCodeAt" && out.isString[recv]) {
                                setTag(r, TagProvenInt);
                            } else if (key == "fromCharCode" ||
                                       (key == "join" && out.isDenseArray[recv]) ||
                                       ((key == "slice" || key == "substring" || key == "substr" ||
                                         key == "trim" || key == "toLowerCase" || key == "toUpperCase") &&
                                        out.isString[recv])) {
                                setTag(r, TagNonNumeric);
                                out.isString[r] = 1;
                            } else if (defs[recv] != nullptr && defs[recv]->op == il::Op::GlobalGet &&
                                       defs[recv]->keyIndex < module_.keyConstants.size()) {
                                const std::string& gname = module_.keyConstants[defs[recv]->keyIndex];
                                const int32_t intr = pinnedIntrinsicForKey(gname, key);
                                if (intr >= 0) {
                                    const auto it = static_cast<il::Intrinsic>(intr);
                                    setTag(r, il::isBoolIntrinsic(it) ? TagNonNumeric : ((it == il::Intrinsic::MathImul || it == il::Intrinsic::MathClz32) ? TagProvenInt : TagProvenDouble));
                                } else if (inst.operands.size() >= 3 && inst.operands[1] < n) {
                                    if (const uint8_t at = pinnedAtomicsTag(gname, key, inst.operands.size() - 1, out.viewKind[inst.operands[1]]);
                                        at != TagUnknown) setTag(r, at);
                                }
                            } else if (!out.hasBigInt) {
                                auto mit = protoMethods_.find(inst.keyIndex);
                                if (mit != protoMethods_.end() && !mit->second.conflict && !mit->second.callees.empty()) {
                                    uint8_t mtag = TagUnknown;
                                    bool mok = true;
                                    for (uint32_t c : mit->second.callees) {
                                        const uint8_t ct = c < fnReturnNumTag_.size() ? fnReturnNumTag_[c] : static_cast<uint8_t>(TagUnknown);
                                        if (ct == TagProvenInt || ct == TagProvenDouble) {
                                            mtag = (mtag == TagUnknown) ? ct : (mtag == ct ? mtag : static_cast<uint8_t>(TagProvenDouble));
                                        } else { mok = false; break; }
                                    }
                                    if (mok && (mtag == TagProvenInt || mtag == TagProvenDouble)) setTag(r, mtag);
                                }
                            }
                        }
                        break;
                    case il::Op::StringCharCodeAt:
                    case il::Op::StringLength:
                    case il::Op::ArrayLength:
                    case il::Op::TypedLength:
                        setTag(r, TagProvenInt);
                        break;
                    case il::Op::Call:
                    case il::Op::DynamicCall: {
                        uint32_t tgt = kNoFunction;
                        if (inst.op == il::Op::Call) {
                            if (inst.calleeIndex < module_.functions.size()) {
                                tgt = inst.calleeIndex;
                                out.fromCall[r] = tgt;
                                const il::Function& calleeFn = module_.functions[tgt];
                                if (calleeFn.isExternal) {
                                    if (calleeFn.name == "bronze_fast_array_join" || calleeFn.name == "bronze_fast_string_slice" ||
                                        calleeFn.name == "bronze_fast_string_substring" || calleeFn.name == "bronze_fast_string_trim") {
                                        out.isString[r] = 1; setTag(r, TagNonNumeric);
                                    } else if (calleeFn.name == "bronze_fast_string_char_code_at" ||
                                               calleeFn.name == "bronze_fast_string_index_of") setTag(r, TagProvenInt);
                                    tgt = kNoFunction;
                                }
                            }
                        } else if (inst.operands.size() >= 2 && inst.operands[0] < n) {
                            const ValueId callee = inst.operands[0];
                            if (out.knownCallee[callee] < module_.functions.size()) {
                                tgt = out.knownCallee[callee];
                                out.fromCall[r] = tgt;
                            }
                            if (out.knownMath[callee] >= 0) {
                                const auto it = static_cast<il::Intrinsic>(out.knownMath[callee]);
                                setTag(r, il::isBoolIntrinsic(it) ? TagNonNumeric
                                          : ((it == il::Intrinsic::MathImul || it == il::Intrinsic::MathClz32) ? TagProvenInt : TagProvenDouble));
                            } else if (defs[callee] != nullptr && defs[callee]->op == il::Op::GlobalGet &&
                                       defs[callee]->keyIndex < module_.keyConstants.size() &&
                                       module_.keyConstants[defs[callee]->keyIndex] == "String") {
                                setTag(r, TagNonNumeric); out.isString[r] = 1;
                            }
                        }
                        if (tgt < module_.functions.size()) {
                            if (tgt < fnReturnViewKind_.size() && fnReturnViewKind_[tgt] >= 0) {
                                out.viewKind[r] = fnReturnViewKind_[tgt]; setTag(r, TagNonNumeric);
                            } else if (tgt < fnReturnIsArray_.size() && fnReturnIsArray_[tgt] != 0) {
                                out.isDenseArray[r] = 1; setTag(r, TagNonNumeric);
                            } else if (tgt < fnReturnIsString_.size() && fnReturnIsString_[tgt] != 0) {
                                out.isString[r] = 1; setTag(r, TagNonNumeric);
                            } else if (tgt < fnReturnNumTag_.size() && !out.hasBigInt &&
                                       (fnReturnNumTag_[tgt] == TagProvenInt ||
                                        fnReturnNumTag_[tgt] == TagProvenDouble)) {
                                setTag(r, fnReturnNumTag_[tgt]);
                            }
                            if (tgt < fnReturnCallee_.size() && fnReturnCallee_[tgt] < module_.functions.size())
                                out.knownCallee[r] = fnReturnCallee_[tgt];
                        }
                        break;
                    }
                    default:
                        if (!out.hasBigInt) {
                            if (isBitwiseOp(inst.op)) {
                                bool nonZeroUShr = false;
                                if (inst.op == il::Op::UShr && inst.operands.size() == 2) {
                                    int32_t shiftAmt = 0;
                                    if (constIntValue(inst.operands[1], shiftAmt) && (shiftAmt & 31) != 0) {
                                        nonZeroUShr = true;
                                    }
                                }
                                setTag(r, (inst.op == il::Op::UShr && !nonZeroUShr) ? TagProvenDouble : TagProvenInt);
                            } else if (inst.op == il::Op::NumericStep && !inst.operands.empty() &&
                                       inst.operands[0] < n) {
                                const uint8_t ot = out.valTag[inst.operands[0]];
                                if (ot == TagProvenInt) setTag(r, TagProvenInt);
                                else if (ot != TagUnknown || round >= kStaticRounds - 2) setTag(r, TagProvenDouble);
                            } else if (inst.op == il::Op::Sub || inst.op == il::Op::Mul ||
                                       inst.op == il::Op::Div || inst.op == il::Op::Mod ||
                                       inst.op == il::Op::Neg || inst.op == il::Op::ToNumeric) {
                                const bool intPreserving =
                                    inst.op != il::Op::Div && inst.op != il::Op::Mod && inst.op != il::Op::Neg;
                                bool allInt = intPreserving;
                                bool anyUnknown = false;
                                for (ValueId op : inst.operands) {
                                    const uint8_t ot = op < n ? out.valTag[op] : static_cast<uint8_t>(TagUnknown);
                                    if (ot != TagProvenInt) allInt = false;
                                    if (ot == TagUnknown) anyUnknown = true;
                                }
                                if (allInt) setTag(r, TagProvenInt);
                                else if (!intPreserving || !anyUnknown || round >= kStaticRounds - 2) {
                                    setTag(r, TagProvenDouble);
                                }
                            } else if (inst.op == il::Op::Add && inst.operands.size() == 2 &&
                                       inst.operands[0] < n && inst.operands[1] < n) {
                                const uint8_t t0 = out.valTag[inst.operands[0]];
                                const uint8_t t1 = out.valTag[inst.operands[1]];
                                if (t0 == TagNonNumeric || t1 == TagNonNumeric) setTag(r, TagNonNumeric);
                                else if (t0 == TagProvenInt && t1 == TagProvenInt) setTag(r, TagProvenInt);
                                else if (isNumericOrLikely(t0) && isNumericOrLikely(t1)) setTag(r, TagProvenDouble);
                                else if (strictlyNumericUse[r] && (isNumericOrLikely(t0) || isNumericOrLikely(t1))) {
                                    setTag(r, TagLikelyNum);
                                    if (t0 == TagUnknown) setTag(inst.operands[0], TagLikelyNum);
                                    if (t1 == TagUnknown) setTag(inst.operands[1], TagLikelyNum);
                                }
                            }
                        }
                        break;
                }

                if (out.valTag[r] == TagUnknown && strictlyNumericUse[r] && !out.hasBigInt) {
                    setTag(r, TagLikelyNum);
                }
            }
        }
        if (!out.hasBigInt && !fn.blocks.empty()) {
            for (size_t p = 0; p < fn.params.size(); ++p) {
                const ValueId pid = static_cast<ValueId>(p);
                if (pid < n && fn.params[p].type == il::Type::Dynamic && !out.mayBeNonNumeric[pid] &&
                    out.valTag[pid] == TagUnknown && strictlyNumericUse[pid]) {
                    out.valTag[pid] = TagLikelyNum;
                }
            }
        }
        refineElemIndexTags(fn, defs, out);
    }

    propagateStaticClassInFunction(fnIndex, defs, depths, phiIn, out);
    return out;
}

std::optional<SitePlan> StaticEvidence::planArith(const il::Function& /*fn*/, const il::Instruction& inst,
                                                  const FunctionFacts& facts, BlockId block,
                                                  uint32_t index) const {
    if (facts.hasBigInt || !arithSupported(inst)) return std::nullopt;
    if (inst.op == il::Op::LooseEq) return std::nullopt;

    std::vector<uint8_t> tags;
    tags.reserve(inst.operands.size());
    size_t boxed = 0;
    bool anyDouble = false;

    for (ValueId v : inst.operands) {
        if (v >= facts.types.size() || v >= facts.valTag.size()) return std::nullopt;
        switch (facts.types[v]) {
            case il::Type::I32: tags.push_back(kTagInt); continue;
            case il::Type::F64:
                tags.push_back(kTagDouble);
                anyDouble = true;
                continue;
            case il::Type::Dynamic: break;
            default: return std::nullopt;
        }
        if (v < facts.mayBeNonNumeric.size() && facts.mayBeNonNumeric[v] != 0) return std::nullopt;
        const uint8_t vt = facts.valTag[v];
        if (vt == TagNonNumeric) return std::nullopt;
        if (inst.op == il::Op::Add || inst.op == il::Op::RelLt || inst.op == il::Op::RelGt ||
            inst.op == il::Op::RelLe || inst.op == il::Op::RelGe || inst.op == il::Op::StrictEq) {
            if (!isNumericOrLikely(vt)) return std::nullopt;
        } else if (inst.op == il::Op::Unbox) {
            if (vt != TagProvenInt && vt != TagProvenDouble) return std::nullopt;
        }
        ++boxed;
        const bool wantInt = (vt == TagProvenInt) && inst.op != il::Op::Mod;
        tags.push_back(wantInt ? kTagInt : kTagDouble);
        if (!wantInt) anyDouble = true;
    }
    if (boxed == 0) return std::nullopt;

    const bool resultDouble = anyDouble || inst.op == il::Op::Div || inst.op == il::Op::Mod;
    const std::optional<ArithForm> form = chooseArithForm(inst, tags, resultDouble);
    if (!form) return std::nullopt;

    SitePlan plan;
    plan.kind = SiteKind::Arith;
    plan.block = block;
    plan.index = index;
    plan.operandTags = std::move(tags);
    plan.form = *form;
    return plan;
}

std::optional<SitePlan> StaticEvidence::planElem(const il::Function& fn, const il::Instruction& inst,
                                                 const FunctionFacts& facts, BlockId block,
                                                 uint32_t index) const {
    const bool keyed = inst.op == il::Op::ElemGet || inst.op == il::Op::ElemSet;
    const bool isWrite = inst.op == il::Op::ElemSet || inst.op == il::Op::PropSet;
    const size_t expectedOps = (keyed ? 2u : 1u) + (isWrite ? 1u : 0u);
    if (inst.operands.size() != expectedOps) return std::nullopt;
    for (ValueId v : inst.operands) {
        if (v >= facts.types.size() || facts.types[v] != il::Type::Dynamic) return std::nullopt;
    }

    if (keyed && inst.operands[1] < facts.valTag.size() &&
        (facts.isString[inst.operands[1]] || facts.valTag[inst.operands[1]] == TagNonNumeric)) return std::nullopt;
    const ValueId recv = inst.operands[0];
    if (recv >= facts.viewKind.size()) return std::nullopt;
    const int32_t vk = facts.viewKind[recv];
    const bool isDense = vk < 0 && facts.isDenseArray[recv] != 0;
    if (vk < 0 && !isDense) return std::nullopt;

    SitePlan plan;
    plan.block = block;
    plan.index = index;
    plan.viewKind = vk >= 0 ? vk : kDenseArray;

    if (!keyed) {
        if (inst.keyIndex >= module_.keyConstants.size()) return std::nullopt;
        const std::optional<int32_t> k = staticIndexKey(module_.keyConstants[inst.keyIndex]);
        if (!k || (plan.viewKind == kDenseArray && *k > il::kDenseIndexMask)) return std::nullopt;
        plan.constIndex = *k;
    }

    if (!isWrite) {
        if (inst.type != il::Type::Dynamic) return std::nullopt;
        plan.kind = SiteKind::ElemRead;
        plan.numbers = false;
        // Speculate NUMBERS on dense reads that feed numeric ops so is.number
        // hoists once to the preheader instead of running per element.
        if (isDense && inst.result != kNoValue) {
            const ValueId rv = inst.result;
            auto isNumTag = [&](ValueId v) {
                return v < facts.valTag.size() &&
                       (facts.valTag[v] == TagProvenInt || facts.valTag[v] == TagProvenDouble);
            };
            for (const il::Block& blk : fn.blocks) {
                for (const il::Instruction& ui : blk.instructions) {
                    if (std::find(ui.operands.begin(), ui.operands.end(), rv) == ui.operands.end()) continue;
                    const il::Op op = ui.op;
                    const bool alwaysNum =
                        op == il::Op::Sub || op == il::Op::Mul || op == il::Op::Div || op == il::Op::Mod ||
                        op == il::Op::Neg || op == il::Op::BitAnd || op == il::Op::BitOr || op == il::Op::BitXor ||
                        op == il::Op::Shl || op == il::Op::Shr || op == il::Op::UShr || op == il::Op::BitNot ||
                        op == il::Op::ToNumeric;
                    const bool binNum = (op == il::Op::Add || op == il::Op::RelLt || op == il::Op::RelLe ||
                                         op == il::Op::RelGt || op == il::Op::RelGe) &&
                                        ui.operands.size() == 2 &&
                                        (isNumTag(ui.operands[0] == rv ? ui.operands[1] : ui.operands[0]) ||
                                         (ui.operands[0] == rv && ui.operands[1] == rv));
                    if (alwaysNum || binNum) {
                        plan.numbers = true;
                        break;
                    }
                }
                if (plan.numbers) break;
            }
        }
    } else {
        const int32_t mode = il::writeMode(inst);
        if (mode != il::kWriteSloppy && mode != il::kWriteStrict) return std::nullopt;
        const ValueId val = inst.operands.back();
        if (!isDense && val < facts.valTag.size() && facts.valTag[val] == TagNonNumeric) return std::nullopt;
        plan.kind = SiteKind::ElemWrite;
        plan.grow = false;
        if (isDense) {
            // Without harvest evidence, an array write may either overwrite an
            // existing slot or append at `length`. Use in-bounds overwrite only
            // when the same (array, index) was already read in this block; else
            // allow grow so `a[i] = x` builders do not deopt.
            bool readSameInBlock = false;
            if (keyed && block < fn.blocks.size()) {
                const auto& insts = fn.blocks[block].instructions;
                for (uint32_t k = 0; k < index && k < insts.size(); ++k) {
                    if (insts[k].op == il::Op::ElemGet && insts[k].operands.size() == 2 &&
                        insts[k].operands[0] == recv && insts[k].operands[1] == inst.operands[1]) {
                        readSameInBlock = true;
                        break;
                    }
                }
            }
            plan.grow = !readSameInBlock;
        }
    }
    return plan;
}

std::optional<SitePlan> StaticEvidence::planLength(const il::Instruction& inst, const FunctionFacts& facts,
                                                   BlockId block, uint32_t index) const {
    if (inst.operands.size() != 1 || inst.type != il::Type::Dynamic) return std::nullopt;
    const ValueId recv = inst.operands[0];
    if (recv >= facts.viewKind.size() || recv >= facts.types.size() ||
        facts.types[recv] != il::Type::Dynamic) {
        return std::nullopt;
    }
    SitePlan plan;
    plan.block = block;
    plan.index = index;
    if (facts.viewKind[recv] >= 0) {
        plan.kind = SiteKind::TypedLength;
        return plan;
    }
    if (facts.isDenseArray[recv]) {
        plan.kind = SiteKind::ArrayLength;
        return plan;
    }
    if (facts.isString[recv]) {
        plan.kind = SiteKind::StringLength;
        return plan;
    }
    return std::nullopt;
}

std::optional<SitePlan> StaticEvidence::planCall(const il::Instruction& inst, const FunctionFacts& facts,
                                                 BlockId block, uint32_t index) const {
    if (inst.operands.size() < 2) return std::nullopt;
    for (ValueId v : inst.operands) {
        if (v >= facts.types.size() || facts.types[v] != il::Type::Dynamic) return std::nullopt;
    }
    const ValueId callee = inst.operands[0];
    const size_t argc = inst.operands.size() - 2;
    if (callee < facts.knownMath.size() && facts.knownMath[callee] >= 0) {
        const int32_t intr = facts.knownMath[callee];
        const il::IntrinsicInfo* info = il::intrinsicInfo(intr);
        if (info != nullptr && info->arity == argc) {
            SitePlan plan;
            plan.kind = SiteKind::MathCall;
            plan.block = block;
            plan.index = index;
            plan.intrinsic = intr;
            bool allInt = true;
            for (size_t i = 2; i < inst.operands.size(); ++i) {
                if (inst.operands[i] >= facts.valTag.size() || facts.valTag[inst.operands[i]] != TagProvenInt) {
                    allInt = false;
                }
            }
            const auto iEnum = static_cast<il::Intrinsic>(intr);
            plan.form = ((iEnum == il::Intrinsic::MathMin || iEnum == il::Intrinsic::MathMax) && allInt)
                            ? ArithForm::Int
                            : ArithForm::Double;
            plan.pinned = false;
            return plan;
        }
    }
    if (callee < facts.knownCallee.size() && facts.knownCallee[callee] != kNoFunction) {
        const uint32_t target = facts.knownCallee[callee];
        if (target < module_.functions.size() && isEligible(target) &&
            directCallFits(module_, module_.functions[target], argc)) {
            SitePlan plan;
            plan.kind = SiteKind::Call;
            plan.block = block;
            plan.index = index;
            plan.callee = target;
            return plan;
        }
    }
    return std::nullopt;
}

}  // namespace bronze::opt::speculate
