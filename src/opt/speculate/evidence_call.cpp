// CALLS AND `new` (evidence.h): a method site's member or Math intrinsic,
// the callee a harvested call or construct entered, and the names the
// recorder and the harvest give callees.

#include "opt/speculate/evidence.h"
#include "opt/speculate/evidence_site_refs.h"

#include <cstdio>
#include <unordered_map>

#include "abi/bronze_abi.h"
#include "opt/speculate/context.h"
#include "opt/speculate/policy.h"
#include "opt/core/shape_key.h"
#include "opt/speculate/sites.h"
#include "opt/speculate/static_evidence.h"

namespace bronze::opt::speculate {

namespace {

std::string hex8(uint32_t v) {
    char buf[9];
    std::snprintf(buf, sizeof buf, "%08x", v);
    return buf;
}

// The il::Intrinsic a harvest's callee name names (e.g. `intrinsic:Math.<name>`,
// `intrinsic:Number.isFinite`, `intrinsic:Global.isFinite`), when its computed form
// takes `argc` arguments; -1 otherwise.
int32_t intrinsicNamed(const std::string& callee, size_t argc) {
    static const std::string kPrefix = "intrinsic:";
    if (callee.compare(0, kPrefix.size(), kPrefix) != 0) return -1;
    const std::string rest = callee.substr(kPrefix.size());
    for (int32_t i = 0; i < il::kIntrinsicCount; ++i) {
        const il::IntrinsicInfo* info = il::intrinsicInfo(i);
        const bool isMath = !il::isBoolIntrinsic(static_cast<il::Intrinsic>(i));
        const bool match = isMath ? (rest.compare(0, 5, "Math.") == 0 && rest.compare(5, std::string::npos, info->name) == 0)
                                  : (rest == info->name);
        if (!match) continue;
        return argc == info->arity ? i : -1;
    }
    return -1;
}

SitePlan mathCallPlan(int32_t intrinsic, BlockId block, uint32_t index) {
    SitePlan plan;
    plan.kind = SiteKind::MathCall;
    plan.block = block;
    plan.index = index;
    plan.intrinsic = intrinsic;
    const auto intr = static_cast<il::Intrinsic>(intrinsic);
    plan.form = (intr == il::Intrinsic::MathMin || intr == il::Intrinsic::MathMax)
                    ? ArithForm::Int
                    : ArithForm::Double;
    return plan;
}

}  // namespace

// `Math.<key>` with Math pinned (il::Module::mathPinned): `global.get "Math"`
// is the frozen builtin, whose `<key>` is a non-writable, non-configurable
// data property holding the intrinsic, so the read can only answer it.
int32_t Evidence::pinnedMathIntrinsic(ValueId recv, uint32_t keyIndex, size_t argc, const SiteRefs& refs) const {
    if (keyIndex >= module_.keyConstants.size()) return -1;
    const il::Instruction* d = refs.def(recv);
    if (d == nullptr || d->op != il::Op::GlobalGet || d->keyIndex >= module_.keyConstants.size()) return -1;
    const std::string& g = module_.keyConstants[d->keyIndex];
    const std::string& key = module_.keyConstants[keyIndex];
    if (g == "Math" && module_.mathPinned) return intrinsicNamed("intrinsic:Math." + key, argc);
    if (g == "Number" && module_.numberPinned) return intrinsicNamed("intrinsic:Number." + key, argc);
    if (g == "Array" && module_.arrayPinned) return intrinsicNamed("intrinsic:Array." + key, argc);
    return -1;
}

// A method call with one callee. A harvest names it per way (`direct`: found
// on the chain, `slot`: an own slot); a recorded Method site names the
// receiver's shapes and the function the key resolved to. One own-slot shape
// gives MethodSlot (the method is loaded from the slot); anything else with
// one callee gives MethodProto (the method is fetched generically and its
// identity tested), which holds whatever the receivers were.
std::optional<SitePlan> Evidence::planMethod(uint32_t fn, const il::Instruction& inst, const SiteRefs& refs,
                                             BlockId block, uint32_t index) const {
    (void)fn;
    if (inst.operands.empty() || refs.type(inst.operands[0]) != il::Type::Dynamic) return std::nullopt;
    if (inst.keyIndex >= module_.keyConstants.size()) return std::nullopt;
    if (const int32_t m = pinnedMathIntrinsic(inst.operands[0], inst.keyIndex, inst.operands.size() - 1, refs);
        m >= 0) {
        SitePlan math = mathCallPlan(m, block, index);
        math.pinned = true;
        return math;
    }
    if (module_.atomicsPinned && !inst.operands.empty()) {
        const il::Instruction* recvDef = refs.def(inst.operands[0]);
        if (recvDef != nullptr && recvDef->op == il::Op::GlobalGet &&
            recvDef->keyIndex < module_.keyConstants.size() &&
            module_.keyConstants[recvDef->keyIndex] == "Atomics") {
            const std::string& key = module_.keyConstants[inst.keyIndex];
            if (const std::optional<il::AtomicOp> aop = pinnedAtomicsOpNamed(key, inst.operands.size() - 1)) {
                if (*aop == il::AtomicOp::Pause) {
                    SitePlan atom;
                    atom.kind = SiteKind::AtomicsCall;
                    atom.block = block;
                    atom.index = index;
                    atom.intrinsic = static_cast<int32_t>(*aop);
                    atom.pinned = true;
                    return atom;
                }
                bool typesOk = inst.operands.size() >= 3 && refs.type(inst.operands[1]) == il::Type::Dynamic;
                for (size_t i = 2; typesOk && i < inst.operands.size(); ++i) {
                    const il::Type t = refs.type(inst.operands[i]);
                    if (t != il::Type::Dynamic && t != il::Type::I32) typesOk = false;
                }
                if (typesOk) {
                    int32_t knownKind = -1;
                    const auto* sf = static_cast<const StaticEvidence::FunctionFacts*>(
                        refs.staticFacts != nullptr ? refs.staticFacts : refs.unenteredStaticFacts);
                    if (sf != nullptr && inst.operands[1] < sf->viewKind.size()) {
                        knownKind = sf->viewKind[inst.operands[1]];
                    }
                    if (knownKind < 0 ||
                        knownKind == BRONZE_ABI_TA_KIND_INT32 ||
                        knownKind == BRONZE_ABI_TA_KIND_UINT32) {
                        SitePlan atom;
                        atom.kind = SiteKind::AtomicsCall;
                        atom.block = block;
                        atom.index = index;
                        atom.intrinsic = static_cast<int32_t>(*aop);
                        atom.pinned = true;
                        if (knownKind >= 0) {
                            atom.viewKind = knownKind;
                            atom.otherViewKind = kDenseArray;
                        } else {
                            atom.viewKind = BRONZE_ABI_TA_KIND_INT32;
                            atom.otherViewKind = BRONZE_ABI_TA_KIND_UINT32;
                        }
                        return atom;
                    }
                }
            }
        }
    }
    // A collection's get / has takes its key boxed (collection_call.cpp), so
    // it is planned whatever the key's type.
    if (const spec::HarvestSite* h = harvested(inst.icIndex); h != nullptr && h->method && !h->mega) {
        if (std::optional<SitePlan> coll = planCollection(*h, module_.keyConstants[inst.keyIndex], inst.operands.size() - 1, block, index)) {
            return coll;
        }
    }
    for (ValueId v : inst.operands) {
        if (refs.type(v) != il::Type::Dynamic) return std::nullopt;
    }
    const std::string& key = module_.keyConstants[inst.keyIndex];
    const size_t argc = inst.operands.size() - 1;
    // `a.push(...v)` on an array this function made or one a single-way
    // `"native"` `"array"` harvest confirms (array_push.cpp).
    if ((key == "push" && argc >= 1 && argc <= 8) || (key == "pop" && argc == 0)) {
        const il::Instruction* d = refs.def(refs.single(inst.operands[0]));
        const bool localArray = d != nullptr && (d->op == il::Op::ArrayLiteral || d->op == il::Op::CreateArray);
        const spec::HarvestSite* pushHarvest = harvested(inst.icIndex);
        const bool harvestArray = pushHarvest != nullptr && pushHarvest->method && !pushHarvest->mega &&
                                  pushHarvest->uncached <= kMaxUncachedReceivers && pushHarvest->ways.size() == 1 &&
                                  pushHarvest->ways[0].form == "native" && pushHarvest->ways[0].receiver == "array";
        if (localArray || harvestArray) {
            SitePlan ap;
            ap.kind = key == "push" ? SiteKind::ArrayPush : SiteKind::ArrayPop;
            ap.block = block;
            ap.index = index;
            return ap;
        }
    }

    SitePlan plan;
    plan.block = block;
    plan.index = index;
    std::string ownShape;  // set when one own-slot shape holds the method
    if (const spec::HarvestSite* h = harvested(inst.icIndex)) {
        if (!h->method || h->mega || h->uncached > kMaxUncachedReceivers || h->ways.empty()) return std::nullopt;
        if (std::optional<SitePlan> math = planIntrinsic(*h, argc, block, index)) return math;
        if (std::optional<SitePlan> member = planMember(*h, SiteKind::MemberMethod, inst.keyIndex, argc, block, index)) {
            return member;
        }
        std::vector<std::string> callees;
        bool anySlot = false;
        for (const spec::HarvestWay& way : h->ways) {
            if (way.form != "direct" && way.form != "slot") return std::nullopt;
            if (way.callee == "*other*") return std::nullopt;
            if (std::find(callees.begin(), callees.end(), way.callee) == callees.end()) callees.push_back(way.callee);
            if (way.form == "slot") anySlot = true;
        }
        if (callees.size() > kMaxChainShapes) return std::nullopt;
        if (callees.size() > 1) {
            // Several callees: the method is fetched as G fetches it and its
            // identity picks the arm (method_call.cpp).
            for (const std::string& name : callees) {
                const uint32_t f = calleeByHarvestName(name);
                if (f == kNoFunction || !directCallFits(module_, module_.functions[f], argc)) return std::nullopt;
                plan.callees.push_back(f);
            }
            plan.kind = SiteKind::MethodProto;
            plan.calleesOpen = true;
            return plan;
        }
        if (callees.front().rfind("host:", 0) == 0) {
            abi::HostFastDesc desc;
            if (!anySlot || h->ways.size() != 1 || !isNamedKey(key) || !hostFastLookup_ ||
                !hostFastLookup_(callees.front(), desc) || desc.hasReceiver || argc < desc.requiredArity) {
                return std::nullopt;
            }
            const std::optional<ShapeName> shape = parseShapeName(h->ways.front().receiver);
            const std::optional<int32_t> slot = shape ? ownSlot(*shape, key) : std::nullopt;
            if (!slot) return std::nullopt;
            plan.kind = SiteKind::MethodSlot;
            plan.bareReceiver = shape->inlineSlots == 0;
            plan.calleesOpen = true;
            plan.hostCallee = std::move(desc);
            plan.shapes.push_back(ShapeSlot{h->ways.front().receiver, *slot});
            return plan;
        }
        plan.callee = calleeByHarvestName(callees.front());
        plan.calleesOpen = true;
        if (anySlot && h->ways.size() == 1) ownShape = h->ways.front().receiver;
    } else if (static_ != nullptr && refs.staticFacts != nullptr) {
        return static_->planMethod(inst, *static_cast<const StaticEvidence::FunctionFacts*>(refs.staticFacts), block,
                                   index);
    } else {
        return std::nullopt;
    }
    if (plan.callee == kNoFunction || !directCallFits(module_, module_.functions[plan.callee], argc)) return std::nullopt;

    if (!ownShape.empty() && isNamedKey(key)) {
        const std::optional<ShapeName> shape = parseShapeName(ownShape);
        const std::optional<int32_t> slot = shape ? ownSlot(*shape, key) : std::nullopt;
        if (slot) {
            plan.kind = SiteKind::MethodSlot;
            plan.bareReceiver = shape->inlineSlots == 0;
            plan.shapes.push_back(ShapeSlot{ownShape, *slot});
            return plan;
        }
    }
    plan.kind = SiteKind::MethodProto;
    return plan;
}

// A method call whose every way's callee was one Math function the runtime
// exports (il::Intrinsic; ic_harvest.cpp names it `intrinsic:Math.<name>`),
// called with exactly the arguments its computed form takes.
std::optional<SitePlan> Evidence::planIntrinsic(const spec::HarvestSite& h, size_t argc, BlockId block,
                                                uint32_t index) const {
    std::string name;
    bool anyFunctionReceiver = false;
    for (const spec::HarvestWay& way : h.ways) {
        if (way.receiver == "function") anyFunctionReceiver = true;
        if (!name.empty() && way.callee != name) return std::nullopt;
        name = way.callee;
    }
    const int32_t intrinsic = intrinsicNamed(name, argc);
    if (intrinsic < 0) return std::nullopt;
    if (anyFunctionReceiver && !il::isBoolIntrinsic(static_cast<il::Intrinsic>(intrinsic))) {
        return std::nullopt;
    }
    return mathCallPlan(intrinsic, block, index);
}

// The callee a harvested call or `new` entered (il/feedback_site.h
// kLastShapeArm): its code entered one callee directly, once it first
// changed from none, and its helper never ran.
//
// A `new` also takes its helper whenever the allocation window has no room
// for the instance, and before the first construction of a constructor vets
// it (bronze_construct), so for one the helper's count says nothing; the
// turns alone name the callee.
const std::string* Evidence::harvestedCalleeName(const il::Instruction& inst) const {
    if (harvest_ == nullptr || inst.slowSite == il::Instruction::kNoSlowSite ||
        !slowArmed(inst.slowSite + il::kShapeTurnArm)) {
        return nullptr;
    }
    const auto turns = harvest_->slow.find(inst.slowSite + il::kShapeTurnArm);
    const auto last = harvest_->callees.find(inst.slowSite + il::kLastShapeArm);
    if (turns == harvest_->slow.end() || turns->second != 1 || last == harvest_->callees.end()) return nullptr;
    return &last->second;
}

uint32_t Evidence::harvestedCallee(const il::Instruction& inst) const {
    if (inst.op != il::Op::Construct && inst.slowSite != il::Instruction::kNoSlowSite && slowRan(inst.slowSite)) {
        return kNoFunction;
    }
    const std::string* name = harvestedCalleeName(inst);
    return name != nullptr ? calleeByHarvestName(*name) : kNoFunction;
}

// A `new` whose callee was always one function, entered inline (G's
// construct fast path, il_call_entry.cpp: vetted, its instance made from its
// instance shape), whose convention a direct call with `this` fits.
std::optional<SitePlan> Evidence::planConstruct(const il::Instruction& inst, const SiteRefs& refs, BlockId block,
                                                uint32_t index) const {
    if (inst.operands.empty()) return std::nullopt;
    for (ValueId v : inst.operands) {
        if (refs.type(v) != il::Type::Dynamic) return std::nullopt;
    }
    if (static_ != nullptr && refs.staticFacts != nullptr) {
        return static_->planConstruct(inst, *static_cast<const StaticEvidence::FunctionFacts*>(refs.staticFacts), block,
                                      index);
    }
    const uint32_t callee = harvestedCallee(inst);
    if (callee == kNoFunction || !constructFits(module_, module_.functions[callee], inst.operands.size() - 1)) {
        return std::nullopt;
    }
    SitePlan plan;
    plan.kind = SiteKind::Construct;
    plan.block = block;
    plan.index = index;
    plan.callee = callee;
    return plan;
}

// A plain call whose callee was always one function: a recorded Target
// site's, or a harvest's callee turns (il/feedback_site.h kLastShapeArm) —
// the site's code entered one callee directly, once it first changed from
// none, and its helper never ran.
std::optional<SitePlan> Evidence::planCall(uint32_t fn, const il::Instruction& inst, const SiteRefs& refs,
                                           BlockId block, uint32_t index) const {
    (void)fn;
    if (inst.operands.size() < 2) return std::nullopt;
    // `const cos = Math.cos; cos(x)` with Math pinned: the callee is the
    // read of the intrinsic.
    if (const il::Instruction* read = refs.def(inst.operands[0]);
        read != nullptr && read->op == il::Op::PropGet && read->operands.size() == 1) {
        const int32_t m = pinnedMathIntrinsic(read->operands[0], read->keyIndex, inst.operands.size() - 2, refs);
        if (m >= 0) {
            SitePlan math = mathCallPlan(m, block, index);
            math.pinned = true;
            return math;
        }
    }
    for (ValueId v : inst.operands) {
        if (refs.type(v) != il::Type::Dynamic) return std::nullopt;
    }
    if (static_ != nullptr && refs.staticFacts != nullptr) {
        return static_->planCall(inst, *static_cast<const StaticEvidence::FunctionFacts*>(refs.staticFacts), block, index);
    }
    // A Math function held in a variable (`const cos = Math.cos`).
    if (const std::string* name = harvestedCalleeName(inst)) {
        const int32_t intrinsic = intrinsicNamed(*name, inst.operands.size() - 2);
        if (intrinsic >= 0) return mathCallPlan(intrinsic, block, index);
    }
    const uint32_t callee = harvestedCallee(inst);
    if (callee == kNoFunction || !directCallFits(module_, module_.functions[callee], inst.operands.size() - 2)) {
        return std::nullopt;
    }
    SitePlan plan;
    plan.kind = SiteKind::Call;
    plan.block = block;
    plan.index = index;
    plan.callee = callee;
    return plan;
}

std::string Evidence::sourceText(const il::Function& fn) const {
    if (fn.sourceEnd == 0 || fn.sourceFile >= module_.sourceTexts.size()) return {};
    const std::string& text = module_.sourceTexts[fn.sourceFile];
    if (fn.sourceEnd > text.size() || fn.sourceBegin > fn.sourceEnd) return {};
    return text.substr(fn.sourceBegin, fn.sourceEnd - fn.sourceBegin);
}

// The harvest names a callee `~<source offset>@<fnv32>` (runtime/shape_naming.cpp
// typeFeedbackCodeName). A name matching two functions (one source range
// lowered twice) names neither.
uint32_t Evidence::calleeByHarvestName(const std::string& name) const {
    if (precomputedCalleeByName_ != nullptr) {
        if (auto it = precomputedCalleeByName_->find(name); it != precomputedCalleeByName_->end()) {
            return it->second;
        }
    }
    buildCalleeNames();
    auto it = harvestNames_.find(name);
    return it == harvestNames_.end() ? kNoFunction : it->second;
}

void Evidence::buildCalleeNames() const {
    if (namesBuilt_) return;
    namesBuilt_ = true;
    auto put = [](std::unordered_map<std::string, uint32_t>& map, std::string key, uint32_t fn) {
        auto [it, fresh] = map.emplace(std::move(key), fn);
        if (!fresh) it->second = kNoFunction;
    };
    for (uint32_t f = 0; f < module_.functions.size(); ++f) {
        const il::Function& fn = module_.functions[f];
        if (fn.isExternal || fn.isSpeculated() || fn.isCoroutineBody()) continue;
        const std::string src = sourceText(fn);
        if (src.empty()) continue;
        const std::string hash = hex8(il::fnv32(src));
        put(harvestNames_, "~" + std::to_string(fn.sourceBegin) + "@" + hash, f);
    }
}

}  // namespace bronze::opt::speculate
