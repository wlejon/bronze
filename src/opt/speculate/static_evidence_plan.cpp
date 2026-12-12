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
    std::vector<uint8_t> usedAsElemIndex(n, 0);
    if (!out.hasBigInt) {
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (isStrictNumericOp(inst.op)) {
                    for (ValueId op : inst.operands) {
                        if (op < n) strictlyNumericUse[op] = 1;
                    }
                }
                if ((inst.op == il::Op::ElemGet || inst.op == il::Op::ElemSet) &&
                    inst.operands.size() >= 2 && inst.operands[1] < n) {
                    usedAsElemIndex[inst.operands[1]] = 1;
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
        uint32_t callee = kNoFunction;
        bool calleeConflict = false;
        uint8_t valTag = TagUnknown;
        bool tagConflict = false;
    };
    std::unordered_map<uint64_t, LocalEnvFact> localEnvSlots;
    for (int round = 0; round < 4; ++round) {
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
                    if (anyMayBeNonNum) out.mayBeNonNumeric[bp.id] = 1;
                    if (anyMayBeNonView) out.mayBeNonView[bp.id] = 1;
                    if (anyNonNum) setTag(bp.id, TagNonNumeric);
                    else if (allInt) setTag(bp.id, TagProvenInt);
                    else if (!out.hasBigInt && usedAsElemIndex[bp.id] && !out.mayBeNonNumeric[bp.id] &&
                             b.id < out.inLoop.size() && out.inLoop[b.id] &&
                             out.valTag[bp.id] != TagProvenDouble) {
                        // Promote loop-carried TypedArray/Array index PHIs whose incoming
                        // values are ProvenInt or int-stepped from this PHI.
                        bool idxIntOk = true;
                        bool sawSeedInt = false;
                        for (ValueId src : it->second) {
                            if (src == bp.id || src >= n) continue;
                            if (out.valTag[src] == TagProvenInt) {
                                sawSeedInt = true;
                                continue;
                            }
                            const il::Instruction* sd = defs[src];
                            const bool isIntStep =
                                sd != nullptr &&
                                (sd->op == il::Op::NumericStep || sd->op == il::Op::Add || sd->op == il::Op::Sub) &&
                                !sd->operands.empty() && sd->operands[0] == bp.id &&
                                (sd->operands.size() < 2 ||
                                 (sd->operands[1] < n && out.valTag[sd->operands[1]] == TagProvenInt));
                            if (!isIntStep) {
                                idxIntOk = false;
                                break;
                            }
                        }
                        if (idxIntOk && sawSeedInt) setTag(bp.id, TagProvenInt);
                        else if (allNum) setTag(bp.id, TagProvenDouble);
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
                                       defs[inst.operands[0]]->keyIndex < module_.keyConstants.size() &&
                                       module_.keyConstants[defs[inst.operands[0]]->keyIndex] == "Array") {
                                out.isDenseArray[r] = 1;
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
                            } else if (recv < n && out.fromCall[recv] < module_.functions.size()) {
                                const uint64_t fkey =
                                    (uint64_t{out.fromCall[recv]} << 32) | inst.keyIndex;
                                auto fit = fnReturnObjFieldViews_.find(fkey);
                                if (fit != fnReturnObjFieldViews_.end() && fit->second >= 0) {
                                    out.viewKind[r] = fit->second;
                                    setTag(r, TagNonNumeric);
                                } else {
                                    auto it = propFacts_.find(inst.keyIndex);
                                    if (it != propFacts_.end() && it->second.writes > 0) {
                                        if (it->second.viewKind >= 0 && !it->second.viewConflict) {
                                            out.viewKind[r] = it->second.viewKind;
                                            setTag(r, TagNonNumeric);
                                        } else if (it->second.isArray && !it->second.arrayConflict) {
                                            out.isDenseArray[r] = 1;
                                            setTag(r, TagNonNumeric);
                                        } else if (!it->second.sawKnownNonNum && it->second.numTagMask != 0 &&
                                                   !out.hasBigInt) {
                                            setTag(r, TagLikelyNum);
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
                                    } else if (!it->second.sawKnownNonNum && it->second.numTagMask != 0 &&
                                               !out.hasBigInt) {
                                        setTag(r, TagLikelyNum);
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
                            } else if (key == "fromCharCode") {
                                setTag(r, TagNonNumeric);
                                out.isString[r] = 1;
                            } else if (defs[recv] != nullptr && defs[recv]->op == il::Op::GlobalGet &&
                                       defs[recv]->keyIndex < module_.keyConstants.size()) {
                                const int32_t intr =
                                    pinnedIntrinsicForKey(module_.keyConstants[defs[recv]->keyIndex], key);
                                if (intr >= 0) {
                                    setTag(r, static_cast<il::Intrinsic>(intr) == il::Intrinsic::MathImul
                                                  ? TagProvenInt
                                                  : TagProvenDouble);
                                }
                            }
                        }
                        break;
                    case il::Op::Call:
                        if (inst.calleeIndex < module_.functions.size()) {
                            out.fromCall[r] = inst.calleeIndex;
                            if (inst.calleeIndex < fnReturnViewKind_.size() &&
                                fnReturnViewKind_[inst.calleeIndex] >= 0) {
                                out.viewKind[r] = fnReturnViewKind_[inst.calleeIndex];
                                setTag(r, TagNonNumeric);
                            } else if (inst.calleeIndex < fnReturnNumTag_.size() && !out.hasBigInt &&
                                       (fnReturnNumTag_[inst.calleeIndex] == TagProvenInt ||
                                        fnReturnNumTag_[inst.calleeIndex] == TagProvenDouble)) {
                                setTag(r, fnReturnNumTag_[inst.calleeIndex]);
                            }
                        }
                        break;
                    case il::Op::DynamicCall:
                        if (inst.operands.size() >= 2 && inst.operands[0] < n) {
                            const ValueId callee = inst.operands[0];
                            if (out.knownCallee[callee] < module_.functions.size()) {
                                const uint32_t tgt = out.knownCallee[callee];
                                out.fromCall[r] = tgt;
                                if (tgt < fnReturnViewKind_.size() && fnReturnViewKind_[tgt] >= 0) {
                                    out.viewKind[r] = fnReturnViewKind_[tgt];
                                    setTag(r, TagNonNumeric);
                                } else if (tgt < fnReturnNumTag_.size() && !out.hasBigInt &&
                                           (fnReturnNumTag_[tgt] == TagProvenInt ||
                                            fnReturnNumTag_[tgt] == TagProvenDouble)) {
                                    setTag(r, fnReturnNumTag_[tgt]);
                                }
                            }
                            if (out.knownMath[callee] >= 0) {
                                setTag(r, static_cast<il::Intrinsic>(out.knownMath[callee]) ==
                                                  il::Intrinsic::MathImul
                                              ? TagProvenInt
                                              : TagProvenDouble);
                            } else if (defs[callee] != nullptr && defs[callee]->op == il::Op::GlobalGet &&
                                       defs[callee]->keyIndex < module_.keyConstants.size() &&
                                       module_.keyConstants[defs[callee]->keyIndex] == "String") {
                                setTag(r, TagNonNumeric);
                                out.isString[r] = 1;
                            }
                        }
                        break;
                    default:
                        if (!out.hasBigInt) {
                            if (isBitwiseOp(inst.op)) {
                                setTag(r, inst.op == il::Op::UShr ? TagProvenDouble : TagProvenInt);
                            } else if (inst.op == il::Op::NumericStep && !inst.operands.empty() &&
                                       inst.operands[0] < n) {
                                setTag(r, out.valTag[inst.operands[0]] == TagProvenInt ? TagProvenInt
                                                                                        : TagProvenDouble);
                            } else if (inst.op == il::Op::Sub || inst.op == il::Op::Mul ||
                                       inst.op == il::Op::Div || inst.op == il::Op::Mod ||
                                       inst.op == il::Op::Neg || inst.op == il::Op::ToNumeric) {
                                bool allInt = inst.op != il::Op::Div && inst.op != il::Op::Mod &&
                                              inst.op != il::Op::Neg;
                                for (ValueId op : inst.operands) {
                                    if (op >= n || out.valTag[op] != TagProvenInt) allInt = false;
                                }
                                setTag(r, allInt ? TagProvenInt : TagProvenDouble);
                            } else if (inst.op == il::Op::Add && inst.operands.size() == 2 &&
                                       inst.operands[0] < n && inst.operands[1] < n) {
                                const uint8_t t0 = out.valTag[inst.operands[0]];
                                const uint8_t t1 = out.valTag[inst.operands[1]];
                                if (t0 == TagNonNumeric || t1 == TagNonNumeric) {
                                    setTag(r, TagNonNumeric);
                                } else if (t0 == TagProvenInt && t1 == TagProvenInt) {
                                    setTag(r, TagProvenInt);
                                } else if (isNumericOrLikely(t0) && isNumericOrLikely(t1)) {
                                    setTag(r, TagProvenDouble);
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

std::optional<SitePlan> StaticEvidence::planElem(const il::Function& /*fn*/, const il::Instruction& inst,
                                                 const FunctionFacts& facts, BlockId block,
                                                 uint32_t index) const {
    const bool keyed = inst.op == il::Op::ElemGet || inst.op == il::Op::ElemSet;
    const bool isWrite = inst.op == il::Op::ElemSet || inst.op == il::Op::PropSet;
    const size_t expectedOps = (keyed ? 2u : 1u) + (isWrite ? 1u : 0u);
    if (inst.operands.size() != expectedOps) return std::nullopt;
    for (ValueId v : inst.operands) {
        if (v >= facts.types.size() || facts.types[v] != il::Type::Dynamic) return std::nullopt;
    }

    const ValueId recv = inst.operands[0];
    if (recv >= facts.viewKind.size()) return std::nullopt;
    const int32_t vk = facts.viewKind[recv];
    const bool isDense = vk < 0 && facts.isDenseArray[recv] != 0;
    if (vk < 0 && !isDense) return std::nullopt;
    if (isDense && isWrite) return std::nullopt;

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
    } else {
        const int32_t mode = il::writeMode(inst);
        if (mode != il::kWriteSloppy && mode != il::kWriteStrict) return std::nullopt;
        const ValueId val = inst.operands.back();
        if (val < facts.valTag.size() && facts.valTag[val] == TagNonNumeric) return std::nullopt;
        plan.kind = SiteKind::ElemWrite;
        plan.grow = false;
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
        it->second.slotCounts.empty() || it->second.slotCounts.size() > 6) {
        return std::nullopt;
    }
    SitePlan plan;
    plan.kind = write ? SiteKind::PropSlotWrite : SiteKind::PropSlotRead;
    plan.block = block;
    plan.index = index;
    const int32_t maxStaticSlot =
        static_cast<int32_t>(BRONZE_ABI_OBJ_OVERFLOW_SLOT) + (compactForJit_ ? 8 : 34);
    std::vector<std::pair<int32_t, uint32_t>> ranked(it->second.slotCounts.begin(), it->second.slotCounts.end());
    std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    if (ranked.size() > 2) {
        uint64_t total = 0;
        for (const auto& [_, c] : ranked) total += c;
        const uint64_t top2 = static_cast<uint64_t>(ranked[0].second) + ranked[1].second;
        if (total == 0 || top2 * 4 < total * 3) return std::nullopt;
        ranked.resize(2);
    }
    const bool readAsNumber =
        !write && !it->second.nonNum && !it->second.sawKnownNonNum &&
        inst.keyIndex < module_.keyConstants.size() &&
        numberKeys_.count(module_.keyConstants[inst.keyIndex]) != 0;
    for (const auto& [slot, count] : ranked) {
        (void)count;
        if (slot < 0 || slot >= maxStaticSlot) return std::nullopt;
        const bool num = readAsNumber && slot < BRONZE_ABI_SHAPE_DOUBLE_SLOT_LIMIT;
        plan.shapes.push_back(ShapeSlot{std::string(), slot, num});
    }
    if (plan.shapes.empty()) return std::nullopt;
    return plan;
}

}  // namespace bronze::opt::speculate
