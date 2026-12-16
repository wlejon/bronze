// Per-function StaticClass propagation, key-set class inference,
// field-array propagation, and closed-shape finalization.

#include "opt/speculate/static_evidence.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "il/il_op.h"

namespace bronze::opt::speculate {

void StaticEvidence::propagateStaticClassInFunction(
    uint32_t fnIndex, const std::vector<const il::Instruction*>& defs, const std::vector<int32_t>& depths,
    const std::unordered_map<ValueId, std::vector<ValueId>>& phiIn, FunctionFacts& out) const {
    const il::Function& fn = module_.functions[fnIndex];
    const size_t n = fn.valueCount;
    out.valClass.assign(n, SmallClassSet{});
    out.elemClass.assign(n, SmallClassSet{});
    if (staticClasses_.empty()) return;

    // Seed `this` parameter of a class method or constructor.
    // Keep only `owner` (never expand all subclasses here, which would overflow
    // SmallClassSet::kMax on base classes like Container / Object3D and lose all
    // inherited child-field classes). `closedShape` is already false when
    // `hasSubclasses` is true, and method/accessor planners check overrides.
    if (fn.needsThis && !fn.blocks.empty()) {
        const size_t thisIdx = static_cast<size_t>(fn.needsEnv);
        if (thisIdx < fn.params.size()) {
            const ValueId thisId = static_cast<ValueId>(thisIdx);
            if (thisId < n) {
                if (auto cit = ctorToClass_.find(fnIndex); cit != ctorToClass_.end()) {
                    out.valClass[thisId].add(cit->second);
                } else if (auto mit = methodOwnerClass_.find(fnIndex); mit != methodOwnerClass_.end()) {
                    out.valClass[thisId].add(mit->second);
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

    auto propagateOneRound = [&]() {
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
                    const ValueId ctorVal = inst.operands[0];
                    auto cit = ctorToClass_.find(out.knownCallee[ctorVal]);
                    if (cit != ctorToClass_.end()) {
                        out.valClass[r].add(cit->second);
                    } else if (ctorVal < defs.size() && defs[ctorVal] != nullptr &&
                               defs[ctorVal]->op == il::Op::PropGet &&
                               defs[ctorVal]->keyIndex < module_.keyConstants.size()) {
                        auto pit = protoNameUniqueClass_.find(module_.keyConstants[defs[ctorVal]->keyIndex]);
                        if (pit != protoNameUniqueClass_.end() && pit->second != kNoStaticClass) {
                            out.valClass[r].add(pit->second);
                        }
                    }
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
                } else if (inst.op == il::Op::MethodCall && !inst.operands.empty() &&
                           inst.keyIndex < module_.keyConstants.size()) {
                    uint32_t mcallee = kNoFunction;
                    const ValueId recv = inst.operands[0];
                    if (recv < n && out.valClass[recv].usable() && out.valClass[recv].count == 1) {
                        StaticClassId cur = out.valClass[recv].ids[0];
                        for (int hop = 0; hop < 4 && cur != kNoStaticClass; ++hop) {
                            auto mit = staticClasses_[cur].methods.find(inst.keyIndex);
                            if (mit != staticClasses_[cur].methods.end()) { mcallee = mit->second; break; }
                            cur = staticClasses_[cur].parent;
                        }
                    }
                    if (mcallee == kNoFunction) {
                        auto mit = protoMethods_.find(inst.keyIndex);
                        if (mit != protoMethods_.end() && !mit->second.conflict && mit->second.callees.size() == 1) {
                            mcallee = mit->second.callees[0];
                        }
                    }
                    if (mcallee < fnReturnClass_.size() && fnReturnClass_[mcallee].usable()) {
                        out.valClass[r].merge(fnReturnClass_[mcallee]);
                    }
                } else if (inst.op == il::Op::PropGet && inst.operands.size() == 1 && inst.operands[0] < n) {
                    if (out.valClass[inst.operands[0]].usable()) {
                        const SmallClassSet& cs = out.valClass[inst.operands[0]];
                        bool allFieldArray = true;
                        for (uint8_t i = 0; i < cs.count; ++i) {
                            StaticClassId cur = cs.ids[i];
                            bool classFieldArray = false;
                            for (int hop = 0; hop < 4 && cur != kNoStaticClass; ++hop) {
                                const StaticClass& sc = staticClasses_[cur];
                                if (sc.fieldIsArray.count(inst.keyIndex) != 0) classFieldArray = true;
                                auto fit = sc.fieldChildClass.find(inst.keyIndex);
                                if (fit != sc.fieldChildClass.end() && fit->second != kNoStaticClass) {
                                    out.valClass[r].add(fit->second);
                                    break;
                                }
                                auto git = sc.getters.find(inst.keyIndex);
                                if (git != sc.getters.end() && git->second < fnReturnClass_.size() &&
                                    fnReturnClass_[git->second].usable()) {
                                    out.valClass[r].merge(fnReturnClass_[git->second]);
                                    break;
                                }
                                cur = sc.parent;
                            }
                            if (!classFieldArray) allFieldArray = false;
                        }
                        if (allFieldArray && r < out.isDenseArray.size()) out.isDenseArray[r] = 1;
                    }
                    if (out.valClass[r].empty()) {
                        auto pfit = propFacts_.find(inst.keyIndex);
                        if (pfit != propFacts_.end() && !pfit->second.childClassConflict &&
                            pfit->second.childClass.usable()) {
                            out.valClass[r].merge(pfit->second.childClass);
                        }
                    }
                } else if (inst.op == il::Op::ElemGet && !inst.operands.empty() && inst.operands[0] < n &&
                           out.elemClass[inst.operands[0]].usable()) {
                    out.valClass[r].merge(out.elemClass[inst.operands[0]]);
                } else if ((inst.op == il::Op::EnvGet || inst.op == il::Op::EnvGetTdz) &&
                           !inst.operands.empty() && inst.operands[0] < depths.size() &&
                           depths[inst.operands[0]] >= 0 &&
                           depths[inst.operands[0]] == static_cast<int32_t>(inst.envDepth)) {
                    auto it = envSlots_.find(inst.envIndex);
                    if (it != envSlots_.end() && it->second.classSet.usable()) {
                        out.valClass[r].merge(it->second.classSet);
                    }
                } else if (inst.op == il::Op::EnvGet && !inst.operands.empty() && inst.envDepth == 0 &&
                           fn.needsEnv && !fn.params.empty() && inst.operands[0] == ValueId{0}) {
                    const uint64_t ckey = (uint64_t{fnIndex} << 32) | inst.envIndex;
                    auto it = closureEnvFacts_.find(ckey);
                    if (it != closureEnvFacts_.end() && it->second.binds > 0 && it->second.elemClass.usable()) {
                        out.elemClass[r].merge(it->second.elemClass);
                    }
                }
            }
        }
    };

    for (int round = 0; round < 3; ++round) propagateOneRound();

    // Infer StaticClass for untyped receivers from the set of own keys they
    // access in this function (e.g. `{a,b,c,d,tx,ty}` -> Matrix,
    // `{x0,y0,x1,y1,x2,y2,x3,y3}` -> TextureUvs, `{minX,maxX,minY,maxY}` -> Bounds).
    // Sound because every planned site still emits its full runtime shape/slot guard.
    std::unordered_map<ValueId, std::vector<uint32_t>> recvKeys;
    for (const il::Block& b : fn.blocks) {
        for (const il::Instruction& inst : b.instructions) {
            if ((inst.op == il::Op::PropGet || inst.op == il::Op::PropSet) && !inst.operands.empty() &&
                inst.keyIndex < module_.keyConstants.size()) {
                const ValueId rv = inst.operands[0];
                if (rv >= n || out.valClass[rv].usable() || out.valClass[rv].overflow) continue;
                auto& ks = recvKeys[rv];
                if (ks.size() < 12 && std::find(ks.begin(), ks.end(), inst.keyIndex) == ks.end()) {
                    ks.push_back(inst.keyIndex);
                }
            }
        }
    }
    bool inferredAny = false;
    for (const auto& [rv, ks] : recvKeys) {
        if (ks.size() < 3) continue;
        auto isAncestorOf = [&](StaticClassId anc, StaticClassId desc) {
            StaticClassId p = staticClasses_[desc].parent;
            for (int hop = 0; hop < 4 && p != kNoStaticClass; ++hop) {
                if (p == anc) return true;
                p = staticClasses_[p].parent;
            }
            return false;
        };
        auto hasMember = [&](StaticClassId cid, uint32_t ki) -> bool {
            StaticClassId cur = cid;
            for (int hop = 0; hop < 4 && cur != kNoStaticClass; ++hop) {
                const StaticClass& sc = staticClasses_[cur];
                if (sc.fieldSlots.find(ki) != sc.fieldSlots.end() ||
                    sc.extraKeys.count(ki) != 0 ||
                    sc.getters.find(ki) != sc.getters.end() ||
                    sc.setters.find(ki) != sc.setters.end()) {
                    return true;
                }
                cur = sc.parent;
            }
            return false;
        };
        SmallClassSet matched;
        std::vector<StaticClassId> allMatched;
        StaticClassId exactCid = kNoStaticClass;
        uint32_t exactCount = 0;
        for (StaticClassId cid = 0; cid < staticClasses_.size(); ++cid) {
            const StaticClass& sc = staticClasses_[cid];
            if (!sc.instantiated) continue;
            if (sc.ctorFn >= module_.functions.size() && (ks.size() < 4 || sc.fieldSlots.size() < ks.size())) continue;
            bool allPresent = true;
            for (uint32_t ki : ks) {
                if (!hasMember(cid, ki)) { allPresent = false; break; }
            }
            if (!allPresent) continue;
            if (sc.fieldSlots.size() == ks.size() && sc.extraKeys.empty()) { exactCid = cid; ++exactCount; }
            bool covered = false;
            for (StaticClassId& existing : allMatched) {
                if (isAncestorOf(existing, cid)) { covered = true; break; }
                if (isAncestorOf(cid, existing)) { existing = cid; covered = true; break; }
            }
            if (!covered) allMatched.push_back(cid);
        }
        if (ks.size() >= 6 && exactCount == 1) {
            out.valClass[rv].add(exactCid);
            inferredAny = true;
        } else if (!allMatched.empty() && allMatched.size() <= 2) {
            for (StaticClassId cid : allMatched) matched.add(cid);
            if (matched.usable()) { out.valClass[rv].merge(matched); inferredAny = true; }
        } else if (allMatched.size() > 2) {
            // Collapse sibling subclasses (e.g. Sprite/Graphics/Mesh/Text) to
            // their deepest common ancestor if that ancestor owns >= 3 of `ks`.
            StaticClassId lca = staticClasses_[allMatched[0]].parent;
            while (lca != kNoStaticClass) {
                bool common = true;
                for (size_t i = 1; i < allMatched.size(); ++i) {
                    if (allMatched[i] != lca && !isAncestorOf(lca, allMatched[i])) { common = false; break; }
                }
                if (common) break;
                lca = staticClasses_[lca].parent;
            }
            if (lca != kNoStaticClass) {
                uint32_t owned = 0;
                for (uint32_t ki : ks) {
                    if (hasMember(lca, ki)) ++owned;
                }
                if (owned >= 3) { out.valClass[rv].add(lca); inferredAny = true; }
            }
        }
    }
    // Re-propagate child fields and array fields from receivers inferred by `recvKeys`.
    if (inferredAny) {
        propagateOneRound();
        propagateOneRound();
    }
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

    // 2. Disqualify closed shapes on subclasses or duplicate constructor prototype names.
    std::unordered_map<std::string, uint32_t> protoNameCounts;
    for (StaticClass& sc : staticClasses_) {
        if (sc.hasSubclasses) sc.closedShape = false;
        if (sc.ctorFn < numFns && !sc.protoName.empty()) ++protoNameCounts[sc.protoName];
    }
    for (StaticClass& sc : staticClasses_) {
        if (sc.closedShape && sc.ctorFn < numFns && protoNameCounts[sc.protoName] > 1) sc.closedShape = false;
    }

    // 3. Scan module for external mutations to closed-class instances/prototypes,
    //    field-array invalidations, and uniform module-wide property child classes.
    auto disqualifyClassSet = [&](const SmallClassSet& cs) {
        if (!cs.usable()) return;
        for (uint8_t i = 0; i < cs.count; ++i) staticClasses_[cs.ids[i]].closedShape = false;
    };
    bool ctorMutated = false;
    for (size_t f = 0; f < numFns; ++f) {
        const il::Function& fn = module_.functions[f];
        if (fn.isExternal || fn.isSpeculated() || fn.blocks.empty()) continue;
        std::vector<const il::Instruction*> defs(fn.valueCount, nullptr);
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.result != il::kNoValue && inst.result < defs.size()) defs[inst.result] = &inst;
            }
        }
        const FunctionFacts facts = analyzeFunction(static_cast<uint32_t>(f));
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& inst : b.instructions) {
                if (inst.op == il::Op::PropSet && inst.operands.size() >= 2) {
                    const ValueId recv = inst.operands[0];
                    const ValueId rhs = inst.operands[1];
                    if (inst.keyIndex < module_.keyConstants.size()) {
                        const std::string& k = module_.keyConstants[inst.keyIndex];
                        if (k == "prototype" && recv < facts.knownCallee.size()) {
                            auto cit = ctorToClass_.find(facts.knownCallee[recv]);
                            if (cit != ctorToClass_.end()) staticClasses_[cit->second].closedShape = false;
                        } else if (k == "constructor") {
                            ctorMutated = true;
                        }
                        const bool rhsNullish = rhs < defs.size() && defs[rhs] != nullptr &&
                                                (defs[rhs]->op == il::Op::ConstNull ||
                                                 defs[rhs]->op == il::Op::ConstUndefined);
                        if (!rhsNullish) {
                            PropFact& pf = propFacts_[inst.keyIndex];
                            if (!pf.childClassConflict) {
                                if (rhs < facts.valClass.size() && facts.valClass[rhs].usable()) {
                                    pf.childClass.merge(facts.valClass[rhs]);
                                    if (pf.childClass.overflow) pf.childClassConflict = true;
                                } else {
                                    pf.childClassConflict = true;
                                }
                            }
                        }
                    }
                    if (recv < facts.valClass.size() && facts.valClass[recv].usable()) {
                        const SmallClassSet& cs = facts.valClass[recv];
                        const StaticClassId rhsCid = (rhs < facts.valClass.size() && facts.valClass[rhs].usable() &&
                                                      facts.valClass[rhs].count == 1)
                                                         ? facts.valClass[rhs].ids[0]
                                                         : kNoStaticClass;
                        const bool rhsIsArr = rhs < facts.isDenseArray.size() && facts.isDenseArray[rhs] != 0;
                        for (uint8_t i = 0; i < cs.count; ++i) {
                            StaticClass& sc = staticClasses_[cs.ids[i]];
                            if (sc.fieldSlots.find(inst.keyIndex) == sc.fieldSlots.end()) {
                                bool isSetter = false;
                                StaticClassId cur = cs.ids[i];
                                for (int hop = 0; hop < 4 && cur != kNoStaticClass; ++hop) {
                                    if (staticClasses_[cur].setters.count(inst.keyIndex) != 0) {
                                        isSetter = true;
                                        break;
                                    }
                                    cur = staticClasses_[cur].parent;
                                }
                                if (!isSetter) {
                                    if (sc.closedShape) sc.closedShape = false;
                                    sc.extraKeys.insert(inst.keyIndex);
                                    if (!sc.hasOpaqueBase && !sc.fieldSlots.empty()) {
                                        propFacts_[inst.keyIndex].slotConflict = true;
                                    }
                                }
                            }
                            if (!rhsIsArr && sc.fieldIsArray.count(inst.keyIndex) != 0) {
                                sc.fieldIsArray.erase(inst.keyIndex);
                            }
                            if (rhsCid != kNoStaticClass) {
                                auto [fit, fresh] = sc.fieldChildClass.emplace(inst.keyIndex, rhsCid);
                                if (!fresh && fit->second != rhsCid) fit->second = kNoStaticClass;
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
    if (ctorMutated) {
        for (StaticClass& sc : staticClasses_) sc.closedShape = false;
    }
}

}  // namespace bronze::opt::speculate
