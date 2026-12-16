#include "opt/speculate/evidence.h"
#include "opt/speculate/evidence_site_refs.h"

#include <algorithm>
#include <cstdio>
#include <unordered_map>

#include "il/resume_rules.h"
#include "abi/bronze_abi.h"
#include "abi/bronze_feedback_site.h"
#include "opt/speculate/context.h"
#include "opt/speculate/number_slots.h"
#include "opt/speculate/policy.h"
#include "opt/core/shape_key.h"
#include "opt/speculate/sites.h"
#include "opt/speculate/static_evidence.h"

namespace bronze::opt::speculate {

namespace {

// The index a key constant names when it is a canonical array index below
// 2^31 ("0", "17"; not "01"): the keys the backend lowers `o[k]`'s element
// paths for (il2mir il_property_lowering.cpp index_key).
std::optional<int32_t> indexKey(const std::string& k) {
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

Evidence::Evidence(const il::Module& module, const spec::TypeProfile& profile, const SpeculateOptions& options,
                   SpeculateStats& stats)
    : module_(module), profile_(profile), precomputedCalleeByName_(options.precomputedCalleeByName) {
    const spec::Harvest* matchedHarvest = nullptr;
    if (const spec::Harvest* h = profile.harvest()) {
        // A harvest is a table by IC and slow-site position: it says
        // something about this build only if that build numbered its sites as
        // this one does over the same text (docs/type-feedback.md, "Identity").
        if (h->digest == il::icLayoutDigest(module) && h->sites == module.icSiteCount) {
            matchedHarvest = h;
            stats.harvestMatched = 1;
        } else {
            stats.harvestIgnored = 1;
        }
    }
    if (options.minEntries != 0) minEntries_ = options.minEntries;
    liveTier2Conservative_ = options.liveTier2Conservative;
    hostFastLookup_ = options.hostFastLookup;
    if (options.staticFallback) {
        static_ = std::make_unique<StaticEvidence>(
            module_, options.maxStaticKernels, options.compactStaticForJit,
            !options.compactStaticForJit && !options.liveTier2Conservative);
    }
    if (matchedHarvest != nullptr) {
        if (!liveTier2Conservative_) {
            numberKeys_ = numberSlotKeys(*matchedHarvest, module);
            if (static_ != nullptr) {
                for (const std::string& k :
                     filterStaticNumberSlotKeys(static_->provenNumberSlotKeys(), module, matchedHarvest)) {
                    numberKeys_.insert(k);
                }
            }
            spelled_ = spellNumberSlots(*matchedHarvest, numberKeys_);
            harvest_ = &*spelled_;
        } else {
            harvest_ = matchedHarvest;
        }
    } else if (static_ != nullptr && !liveTier2Conservative_) {
        numberKeys_ = filterStaticNumberSlotKeys(static_->provenNumberSlotKeys(), module, nullptr);
    }
    if (static_ != nullptr && !numberKeys_.empty()) {
        static_->setNumberKeys(numberKeys_);
    }
    if (harvest_ != nullptr) {
        for (uint32_t f = 0; f < module.functions.size(); ++f) {
            if (counted(f)) totalWork_ += work(f);
        }
        // Build eagerly before parallel Evidence::plan() calls so Evidence has
        // zero mutable state during concurrent planning.
        buildCalleeNames();
    }
}

Evidence::~Evidence() = default;

const spec::HarvestSite* Evidence::harvested(uint32_t icIndex) const {
    if (harvest_ == nullptr) return nullptr;
    auto it = harvest_->ics.find(icIndex);
    if (it == harvest_->ics.end()) return nullptr;
    return &it->second;
}

bool Evidence::slowRan(uint32_t slowIndex) const {
    return harvest_ != nullptr && harvest_->slow.count(slowIndex) != 0;
}

uint64_t Evidence::slowCount(uint32_t slowIndex) const {
    if (harvest_ == nullptr) return 0;
    const auto it = harvest_->slow.find(slowIndex);
    return it != harvest_->slow.end() ? it->second : 0;
}

bool Evidence::slowArmed(uint32_t slowSite) const {
    if (harvest_ == nullptr || harvest_->slowSites != module_.slowSiteCount) return false;
    const size_t word = slowSite / 64;
    return word < harvest_->slowArmed.size() && ((harvest_->slowArmed[word] >> (slowSite % 64)) & 1u) != 0;
}

bool Evidence::counted(uint32_t fn) const {
    const il::Function& f = module_.functions[fn];
    return f.entrySlowSite != il::Instruction::kNoSlowSite && slowArmed(f.entrySlowSite);
}

uint64_t Evidence::work(uint32_t fn) const {
    const uint32_t entry = module_.functions[fn].entrySlowSite;
    return slowCount(entry) + slowCount(entry + il::kLoopCountOffset);
}

bool Evidence::isHotFromHarvest(uint32_t fn) const {
    // A harvest's counts: a function the harvested build did not count is
    // one nothing is known of.
    if (harvest_ == nullptr || !counted(fn)) return false;
    const il::Function& f = module_.functions[fn];
    const uint64_t entries = slowCount(f.entrySlowSite);
    if (entries == 0) return false;
    if (entries >= minEntries_) return true;
    // Entered a few times: a step of the run (start-up, a load), hot when its
    // own loops ran at least kMinSiteRunsForHot iterations (absolute loop work),
    // or >= 1024 iterations covering a share of totalWork_.
    const uint64_t loops = slowCount(f.entrySlowSite + il::kLoopCountOffset);
    if (loops >= kMinSiteRunsForHot) return true;
    if (loops >= 1024 && loops * kLoopShareDen >= totalWork_) return true;
    // ...or one whose callees take the work: a call of it ran often.
    for (const il::Block& block : f.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            if (inst.slowSite == il::Instruction::kNoSlowSite) continue;
            if (inst.op != il::Op::Call && inst.op != il::Op::DynamicCall && inst.op != il::Op::MethodCall &&
                inst.op != il::Op::Construct) {
                continue;
            }
            if (slowCount(inst.slowSite + il::kCallCountArm) >= kMinSiteRunsForHot) return true;
        }
    }
    return false;
}

bool Evidence::usesStaticFallback(uint32_t fn) const {
    if (static_ == nullptr) return false;
    if (harvest_ == nullptr) return static_->isEligible(fn);
    if (!counted(fn) || slowCount(module_.functions[fn].entrySlowSite) != 0) return false;
    return static_->isEligible(fn);
}

bool Evidence::isHot(uint32_t fn) const {
    if (harvest_ == nullptr) return static_ != nullptr && static_->isEligible(fn);
    if (isHotFromHarvest(fn) || usesStaticFallback(fn)) return true;
    // Lukewarm functions entered >= 2 times on the training input (e.g. helpers
    // or alternate branches in cross-input PGO) still get conservative S-only
    // speculation when StaticEvidence marks them eligible.
    if (static_ != nullptr && counted(fn) && slowCount(module_.functions[fn].entrySlowSite) >= 2 &&
        static_->isEligible(fn)) {
        return true;
    }
    return false;
}

il::Function::Heat Evidence::heat(uint32_t fn, uint64_t& entries) const {
    using Heat = il::Function::Heat;
    entries = 0;
    if (harvest_ == nullptr) return Heat::Unknown;
    const bool isCounted = counted(fn);
    if (isCounted) entries = slowCount(module_.functions[fn].entrySlowSite);
    if (isHotFromHarvest(fn)) return Heat::Hot;
    if (!isCounted) return Heat::Unknown;
    if (entries == 0) return Heat::Never;
    const bool hasLoop = (static_ != nullptr && static_->hasLoops(fn)) ||
                         slowCount(module_.functions[fn].entrySlowSite + il::kLoopCountOffset) > 0;
    return (entries == 1 && !hasLoop && work(fn) < minEntries_) ? Heat::Entered : Heat::Unknown;
}

std::optional<FunctionPlan> Evidence::plan(uint32_t fnIndex) const {
    const il::Function& fn = module_.functions[fnIndex];
    if (!functionMaySpeculate(fn)) return std::nullopt;
    if (liveTier2Conservative_ && fn.isEntryPoint) return std::nullopt;
    if (!isHot(fnIndex)) return std::nullopt;
    std::optional<StaticEvidence::FunctionFacts> staticFactsStorage;
    SiteRefs refs(module_, fn);
    const bool fallback = usesStaticFallback(fnIndex);
    if (fallback) {
        staticFactsStorage = static_->analyzeFunction(fnIndex);
        refs.staticFacts = &*staticFactsStorage;
    } else if (harvest_ != nullptr && static_ != nullptr) {
        bool hasUnentered = liveTier2Conservative_;
        if (!hasUnentered) {
            for (const il::Block& blk : fn.blocks) {
                for (const il::Instruction& inst : blk.instructions) {
                    if (neverRan(inst) ||
                        ((inst.op == il::Op::PropGet || inst.op == il::Op::PropSet ||
                          inst.op == il::Op::MethodCall) &&
                         (harvested(inst.icIndex) == nullptr || harvested(inst.icIndex)->ways.empty()))) {
                        hasUnentered = true;
                        break;
                    }
                }
                if (hasUnentered) break;
            }
        }
        if (hasUnentered) {
            staticFactsStorage = static_->analyzeFunction(fnIndex);
            if (!liveTier2Conservative_) staticFactsStorage->allowAnyBlock = true;
            refs.unenteredStaticFacts = &*staticFactsStorage;
        }
    }
    FunctionPlan out;
    out.function = fnIndex;
    out.fromStaticFallback = fallback || (harvest_ != nullptr && !isHotFromHarvest(fnIndex));
    for (BlockId b = 0; b < fn.blocks.size(); ++b) {
        if (!mayPlaceResumePoint(fn, b)) continue;
        const auto& insts = fn.blocks[b].instructions;
        // Not the terminator: a site has an instruction after it, which an
        // exit after the site resumes in front of.
        for (uint32_t i = 0; i + 1 < insts.size(); ++i) {
            // A site's guards resume in front of it or after it.
            if (!il::canResumeBefore(fn.blocks[b], i) || !il::canResumeBefore(fn.blocks[b], i + 1)) continue;
            if (auto site = planSite(fnIndex, b, i, refs)) out.sites.push_back(std::move(*site));
        }
    }
    // TDZ reads alone make no S: they pay inside one, beside other sites.
    if (std::all_of(out.sites.begin(), out.sites.end(),
                    [](const SitePlan& p) { return p.kind == SiteKind::TdzRead; })) {
        return std::nullopt;
    }
    shareConstBounds(fn, out);
    shareShapeSets(fn, out);
    demoteUnsourcedInts(fn, out);
    return out;
}

// The dense-array test of a constant-index access covers every index up to
// its bound (`is.dense_array %a, k`), so the accesses of one receiver all
// test the largest index any of them was planned for: the first test proves
// the rest, which the redundancy pass then folds. Each of those accesses ran
// in bounds on the evidence, so a receiver that fails the largest bound would
// have left at one of them.
void Evidence::shareConstBounds(const il::Function& fn, FunctionPlan& plan) const {
    std::unordered_map<ValueId, int32_t> bound;
    auto receiver = [&](const SitePlan& p) { return fn.blocks[p.block].instructions[p.index].operands[0]; };
    for (const SitePlan& p : plan.sites) {
        if (p.grow || p.constIndex == kNoConstIndex || (p.viewKind != kDenseArray && !p.mixedArrayView)) continue;
        int32_t& k = bound.try_emplace(receiver(p), p.constIndex).first->second;
        k = std::max(k, p.constIndex);
    }
    for (SitePlan& p : plan.sites) {
        if (!p.grow && p.constIndex != kNoConstIndex && (p.viewKind == kDenseArray || p.mixedArrayView)) {
            p.constBound = bound.at(receiver(p));
        }
    }
}

std::optional<SitePlan> Evidence::planSite(uint32_t fnIndex, BlockId block, uint32_t index,
                                           const SiteRefs& refs) const {
    const il::Function& fn = module_.functions[fnIndex];
    const il::Instruction& inst = fn.blocks[block].instructions[index];
    std::optional<SitePlan> plan;
    const std::string* key = inst.keyIndex < module_.keyConstants.size() ? &module_.keyConstants[inst.keyIndex] : nullptr;
    switch (inst.op) {
        case il::Op::PropGet:
            if (key != nullptr && *key == "length") {
                plan = planLength(inst, refs, block, index);
            } else if (key != nullptr && indexKey(*key)) {
                plan = planElem(fnIndex, inst, refs, block, index);
            } else {
                plan = planPropRead(fnIndex, inst, refs, block, index);
            }
            break;
        case il::Op::PropSet:
            if (key != nullptr && indexKey(*key)) {
                plan = planElem(fnIndex, inst, refs, block, index);
            } else {
                plan = planPropWrite(fnIndex, inst, refs, block, index);
            }
            break;
        case il::Op::MethodCall: plan = planMethod(fnIndex, inst, refs, block, index); break;
        case il::Op::DynamicCall: plan = planCall(fnIndex, inst, refs, block, index); break;
        case il::Op::Construct: plan = planConstruct(inst, refs, block, index); break;
        case il::Op::ElemGet:
        case il::Op::ElemSet: plan = planElem(fnIndex, inst, refs, block, index); break;
        // A binding fixed once initialized needs no evidence (tdz.cpp).
        case il::Op::EnvGetTdz:
            if (inst.envImmutable && inst.operands.size() == 1 && inst.type == il::Type::Dynamic) {
                plan = SitePlan{};
                plan->kind = SiteKind::TdzRead;
                plan->block = block;
                plan->index = index;
            }
            break;
        default:
            if (arithSupported(inst)) plan = planArith(fnIndex, inst, refs, block, index);
            break;
    }
    const bool unenteredIc =
        (inst.op == il::Op::PropGet || inst.op == il::Op::PropSet || inst.op == il::Op::MethodCall) &&
        (harvested(inst.icIndex) == nullptr || (!liveTier2Conservative_ && harvested(inst.icIndex)->ways.empty()));
    if (!plan && refs.unenteredStaticFacts != nullptr && static_ != nullptr &&
        (liveTier2Conservative_ || neverRan(inst) || unenteredIc)) {
        const auto& ufacts = *static_cast<const StaticEvidence::FunctionFacts*>(refs.unenteredStaticFacts);
        switch (inst.op) {
            case il::Op::PropGet:
                if (key != nullptr && *key == "length") {
                    plan = static_->planLength(inst, ufacts, block, index);
                } else if (key != nullptr && indexKey(*key)) {
                    plan = static_->planElem(fn, inst, ufacts, block, index);
                } else if (unenteredIc) {
                    plan = static_->planPropSlot(inst, ufacts, false, block, index);
                }
                break;
            case il::Op::PropSet:
                if (key != nullptr && indexKey(*key)) {
                    plan = static_->planElem(fn, inst, ufacts, block, index);
                } else if (unenteredIc && il::writeMode(inst) != il::kWriteDefine) {
                    plan = static_->planPropSlot(inst, ufacts, true, block, index);
                }
                break;
            case il::Op::ElemGet:
            case il::Op::ElemSet:
                plan = static_->planElem(fn, inst, ufacts, block, index);
                break;
            case il::Op::DynamicCall:
                plan = static_->planCall(inst, ufacts, block, index);
                break;
            case il::Op::Construct:
                if (!liveTier2Conservative_) {
                    plan = static_->planConstruct(inst, ufacts, block, index);
                }
                break;
            case il::Op::MethodCall:
                if (unenteredIc) {
                    plan = static_->planMethod(inst, ufacts, block, index);
                }
                break;
            default:
                if (arithSupported(inst)) plan = static_->planArith(fn, inst, ufacts, block, index);
                break;
        }
    }
    return plan;
}

// Numbers in. A harvest's arms (evidence.h kArithArm*) say it of a dynamic
// numeric op whose helper never ran and whose Numbers arm did: each operand
// an int32 unless its double arm ran, and the result too unless its result
// arm ran. `===` and ToBoolean have arms of their own, which say "Numbers"
// and nothing about int32s. Without a harvest word, the recorded VALUE sites
// (one per Dynamic operand, in operand order, il/feedback_site.cpp) say it of
// an operand every value of which was a Number. A typed operand counts as
// its type.
std::optional<SitePlan> Evidence::planArith(uint32_t fn, const il::Instruction& inst, const SiteRefs& refs,
                                            BlockId block, uint32_t index) const {
    if (static_ != nullptr && refs.staticFacts != nullptr) {
        return static_->planArith(module_.functions[fn], inst,
                                  *static_cast<const StaticEvidence::FunctionFacts*>(refs.staticFacts), block, index);
    }
    const ArmEvidence arms = armEvidence(inst);
    if (inst.op == il::Op::LooseEq && inst.operands.size() == 2 &&
        refs.type(inst.operands[0]) == il::Type::Dynamic && refs.type(inst.operands[1]) == il::Type::Dynamic &&
        (arms.looseBools || arms.looseStrings || arms.looseObjects)) {
        SitePlan plan;
        plan.kind = SiteKind::Arith;
        plan.block = block;
        plan.index = index;
        plan.operandTags = {0, 0};
        plan.form = arms.looseBools   ? ArithForm::BoolEq
                  : arms.looseStrings ? ArithForm::StringEq
                                      : ArithForm::ObjectEq;
        return plan;
    }
    std::vector<uint8_t> tags;
    size_t boxed = 0;
    for (ValueId v : inst.operands) {
        switch (refs.type(v)) {
            case il::Type::I32: tags.push_back(kTagInt); continue;
            case il::Type::F64: tags.push_back(kTagDouble); continue;
            case il::Type::Dynamic: break;
            default: return std::nullopt;
        }
        ++boxed;
        if (!arms.numbers) return std::nullopt;
        const size_t i = tags.size();
        tags.push_back(arms.intKnown && i < 2 && !arms.operandDouble[i] ? kTagInt : kTagDouble);
    }
    // Nothing boxed, nothing to speculate on.
    if (boxed == 0) return std::nullopt;
    const std::optional<ArithForm> form = chooseArithForm(inst, tags, arms.resultDouble);
    if (!form) return std::nullopt;
    SitePlan plan;
    plan.kind = SiteKind::Arith;
    plan.block = block;
    plan.index = index;
    plan.operandTags = std::move(tags);
    plan.form = *form;
    return plan;
}

// What a harvest's arms say of a numeric site: nothing (numbers false) unless
// the site was armed, its helper never ran and only Number arms did.
Evidence::ArmEvidence Evidence::armEvidence(const il::Instruction& inst) const {
    ArmEvidence out;
    const uint32_t site = inst.slowSite;
    if (site == il::Instruction::kNoSlowSite || !slowArmed(site) || slowRan(site)) return out;
    switch (inst.op) {
        case il::Op::StrictEq:
            for (uint32_t arm = kStrictEqArmSame; arm <= kStrictEqArmLast; ++arm) {
                const bool number = arm == kStrictEqArmSameNumber || arm == kStrictEqArmNumbers;
                if (!number && slowRan(site + arm)) return out;
            }
            out.numbers = slowRan(site + kStrictEqArmSameNumber) || slowRan(site + kStrictEqArmNumbers);
            return out;
        case il::Op::Unbox:
            if (inst.type != il::Type::Bool) return out;
            for (uint32_t arm = 1; arm <= kTruthyArmLast; ++arm) {
                if (arm != kTruthyArmNumber && slowRan(site + arm)) return out;
            }
            out.numbers = slowRan(site + kTruthyArmNumber);
            return out;
        case il::Op::LooseEq: {
            const bool nums = slowRan(site + kArithArmNumbers);
            const bool bools = slowRan(site + kLooseEqArmBools);
            const bool strs = slowRan(site + kLooseEqArmStrings);
            const bool objs = slowRan(site + kLooseEqArmObjects);
            const int kinds = (nums ? 1 : 0) + (bools ? 1 : 0) + (strs ? 1 : 0) + (objs ? 1 : 0);
            if (kinds != 1) return out;
            if (nums) {
                out.numbers = true;
                out.intKnown = true;
                out.operandDouble[0] = slowRan(site + kArithArmDouble0);
                out.operandDouble[1] = slowRan(site + kArithArmDouble1);
                out.resultDouble = false;
            } else {
                out.looseBools = bools;
                out.looseStrings = strs;
                out.looseObjects = objs;
            }
            return out;
        }
        default:
            if (!numericArms(inst)) return out;
            out.numbers = slowRan(site + kArithArmNumbers);
            out.intKnown = true;
            out.operandDouble[0] = slowRan(site + kArithArmDouble0);
            out.operandDouble[1] = slowRan(site + kArithArmDouble1);
            out.resultDouble = slowRan(site + kArithArmResultDouble);
            return out;
    }
}

// An element access the harvested build answered one way every time: the
// site was armed, its generic fallback never ran, nor (a write) its append,
// nor did a read or write of a view find its index out of bounds or a kind
// with no code; and either its Array arm ran and its typed-array arm did not,
// or the typed-array arm did, the Array arm did not, and its kind-bit arms
// name one element kind or two (il2mir il_abi.h kElemViewKinds).
// The fallback is where every other receiver, an index past the length, a
// hole and a non-index key went, so none came. `o[k]` with an index key `k`
// (a prop.get / prop.set) is the same access at a constant index.
std::optional<SitePlan> Evidence::planElem(uint32_t fn, const il::Instruction& inst, const SiteRefs& refs,
                                           BlockId block, uint32_t index) const {
    if (static_ != nullptr && refs.staticFacts != nullptr) {
        return static_->planElem(module_.functions[fn], inst,
                                 *static_cast<const StaticEvidence::FunctionFacts*>(refs.staticFacts), block, index);
    }
    const uint32_t site = inst.slowSite;
    if (site == il::Instruction::kNoSlowSite || !slowArmed(site)) return std::nullopt;
    if (slowRan(site) || slowRan(site + kElemArmMiss)) return std::nullopt;
    const bool grow = slowRan(site + kElemArmGrow);
    const bool array = slowRan(site + kElemArmArray);
    const uint64_t views = slowCount(site + kElemArmView);
    const bool isWrite = inst.op == il::Op::ElemSet || inst.op == il::Op::PropSet;
    if (grow && (!isWrite || views != 0)) return std::nullopt;
    if (array && views != 0 && !grow && !isWrite) {
        // Mixed dense NUMBERS Array + single TypedArray kind read: because
        // kElemArmKindBit0 shares kElemArmNoNumbers's slot, n0 == 0 proves both
        // code bit 0 == 0 (Float32/Int32/Uint16/Uint8) and every Array held Numbers.
        const uint64_t n0 = slowCount(site + kElemArmKindBit0);
        const uint64_t n1 = slowCount(site + kElemArmKindBit1);
        const uint64_t n2 = slowCount(site + kElemArmKindBit2);
        if (n0 != 0 || (n1 != 0 && n1 != views) || (n2 != 0 && n2 != views)) return std::nullopt;
        const uint32_t code = (n1 == views ? 2u : 0u) | (n2 == views ? 4u : 0u);
        SitePlan plan;
        plan.kind = SiteKind::ElemRead;
        plan.block = block;
        plan.index = index;
        plan.mixedArrayView = true;
        plan.viewKind = kElemViewKinds[code];
        plan.numbers = true;
        const bool keyed = inst.op == il::Op::ElemGet;
        if (!keyed) {
            const std::optional<int32_t> k = indexKey(module_.keyConstants[inst.keyIndex]);
            if (!k || *k > il::kDenseIndexMask) return std::nullopt;
            plan.constIndex = *k;
        }
        const size_t operands = keyed ? 2u : 1u;
        if (inst.operands.size() != operands || inst.type != il::Type::Dynamic) return std::nullopt;
        for (ValueId v : inst.operands) {
            if (refs.type(v) != il::Type::Dynamic) return std::nullopt;
        }
        return plan;
    }
    if ((array || grow) == (views != 0)) return std::nullopt;

    SitePlan plan;
    plan.block = block;
    plan.index = index;
    plan.viewKind = kDenseArray;
    if (views != 0) {
        // One kind: every bit arm counted none or all of the views. Two
        // kinds: one bit arm counted some of them, so the kinds are the code
        // with that bit clear and with it set (two partial bits could be
        // either pair of four codes).
        uint32_t code = 0;
        int32_t partial = -1;
        const uint32_t bitArms[3] = {kElemArmKindBit0, kElemArmKindBit1, kElemArmKindBit2};
        for (uint32_t bit = 0; bit < 3; ++bit) {
            const uint64_t n = slowCount(site + bitArms[bit]);
            if (n == views) {
                code |= 1u << bit;
            } else if (n != 0) {
                if (partial >= 0) return std::nullopt;
                partial = static_cast<int32_t>(bit);
            }
        }
        plan.viewKind = kElemViewKinds[code];
        if (partial >= 0) plan.otherViewKind = kElemViewKinds[code | (1u << partial)];
    }
    const bool keyed = inst.op == il::Op::ElemGet || inst.op == il::Op::ElemSet;
    if (!keyed) {
        const std::optional<int32_t> k = indexKey(module_.keyConstants[inst.keyIndex]);
        if (!k || (plan.viewKind == kDenseArray && *k > il::kDenseIndexMask)) return std::nullopt;
        plan.constIndex = *k;
    }
    // The receiver, then (keyed) the index, then (a write) the value.
    const size_t operands = (keyed ? 2 : 1) + (inst.op == il::Op::ElemSet || inst.op == il::Op::PropSet ? 1 : 0);
    if (inst.operands.size() != operands) return std::nullopt;
    if (inst.op == il::Op::ElemGet || inst.op == il::Op::PropGet) {
        if (inst.type != il::Type::Dynamic) return std::nullopt;
        // Two kinds read into one join: both must load as a double (the float
        // kinds and Uint32) or both as an int32 (elem.cpp typedValueType).
        const auto loadsDouble = [](int32_t kind) {
            return kind == BRONZE_ABI_TA_KIND_FLOAT32 || kind == BRONZE_ABI_TA_KIND_FLOAT64 ||
                   kind == BRONZE_ABI_TA_KIND_UINT32;
        };
        if (plan.otherViewKind != kDenseArray && loadsDouble(plan.viewKind) != loadsDouble(plan.otherViewKind)) {
            return std::nullopt;
        }
        plan.kind = SiteKind::ElemRead;
        plan.numbers = array && !slowRan(site + kElemArmNoNumbers);
    } else {
        const int32_t mode = il::writeMode(inst);
        if (mode != il::kWriteSloppy && mode != il::kWriteStrict) return std::nullopt;
        plan.kind = SiteKind::ElemWrite;
        plan.grow = grow;
    }
    for (ValueId v : inst.operands) {
        if (refs.type(v) != il::Type::Dynamic) return std::nullopt;
    }
    return plan;
}

// `x.length` the harvested build answered solely from an Array header,
// pristine TypedArray header, or String header, with no other receiver
// reaching the cache (the slow arm, a filled way, a shape turn).
std::optional<SitePlan> Evidence::planLength(const il::Instruction& inst, const SiteRefs& refs,
                                             BlockId block, uint32_t index) const {
    if (static_ != nullptr && refs.staticFacts != nullptr) {
        return static_->planLength(inst, *static_cast<const StaticEvidence::FunctionFacts*>(refs.staticFacts), block,
                                   index);
    }
    const uint32_t site = inst.slowSite;
    if (inst.operands.size() != 1 || inst.type != il::Type::Dynamic) return std::nullopt;
    if (site == il::Instruction::kNoSlowSite || !slowArmed(site) || slowRan(site)) return std::nullopt;
    const bool ranArray = slowRan(site + kLengthArmArray);
    const bool ranString = slowRan(site + kLengthArmString);
    const bool ranView = slowRan(site + kLengthArmView);
    if (slowRan(site + il::kShapeTurnArm)) return std::nullopt;
    if ((ranArray ? 1 : 0) + (ranString ? 1 : 0) + (ranView ? 1 : 0) != 1) return std::nullopt;
    if (const spec::HarvestSite* h = harvested(inst.icIndex); h != nullptr && !h->ways.empty()) return std::nullopt;
    SitePlan plan;
    plan.kind = ranArray ? SiteKind::ArrayLength : (ranView ? SiteKind::TypedLength : SiteKind::StringLength);
    plan.block = block;
    plan.index = index;
    return plan;
}

}  // namespace bronze::opt::speculate
