// PROPERTY READ, WRITE, ADD, AND SLOT-KEYED EVIDENCE (split from evidence.cpp).

#include "opt/speculate/evidence.h"
#include "opt/speculate/evidence_site_refs.h"

#include <algorithm>

#include "abi/bronze_abi.h"
#include "opt/core/shape_key.h"
#include "opt/speculate/static_evidence.h"

namespace bronze::opt::speculate {

namespace {

// An assignment that added the key: a harvest's single `own` way for a write
// site names the shape the receiver went TO (runtime/ic_harvest.cpp), whose
// last key is the one added; the shape it came from is the same name without
// it. Only a key that lands inline: an add past the inline slots has to
// allocate the overflow block.
std::optional<SitePlan> planPropAdd(const std::string& toName, const std::string& key, BlockId block,
                                    uint32_t index) {
    const std::optional<ShapeName> to = parseShapeName(toName);
    if (!to || to->keys.empty() || to->keys.back() != key) return std::nullopt;
    const std::optional<int32_t> slot = ownSlot(*to, key);
    if (!slot || *slot >= static_cast<int32_t>(to->inlineSlots) || *slot >= BRONZE_ABI_OBJ_OVERFLOW_SLOT) {
        return std::nullopt;
    }
    if (to->accessor.back() || to->readOnly.back()) return std::nullopt;
    const std::string fromName = shapeNameWithKeys(*to, to->keys.size() - 1);
    SitePlan plan;
    plan.kind = SiteKind::PropAdd;
    plan.block = block;
    plan.index = index;
    plan.shapes.push_back(ShapeSlot{fromName, *slot});
    plan.shapes.push_back(ShapeSlot{toName, *slot});
    return plan;
}

}  // namespace

// A read of an own data property: every receiver the site met was a plain
// object of one of at most kMaxChainShapes shapes, each holding the key as
// an own property (a harvest `own` way; a recorded shape whose key list has
// it).
std::optional<SitePlan> Evidence::planPropRead(uint32_t /*fn*/, const il::Instruction& inst, const SiteRefs& refs,
                                               BlockId block, uint32_t index) const {
    if (inst.operands.size() != 1 || refs.type(inst.operands[0]) != il::Type::Dynamic) return std::nullopt;
    if (inst.keyIndex >= module_.keyConstants.size()) return std::nullopt;
    const std::string& key = module_.keyConstants[inst.keyIndex];
    if (!isNamedKey(key)) return std::nullopt;

    std::vector<std::string> names;
    bool saturated = false;
    if (const spec::HarvestSite* h = harvested(inst.icIndex)) {
        if (h->method || h->mega || h->ways.empty()) return std::nullopt;
        saturated = h->ways.size() >= BRONZE_ABI_IC_WAYS;
        if (h->ways.front().form == "accessor") {
            if (h->full || h->uncached > kMaxUncachedReceivers) return std::nullopt;
            return planMember(*h, SiteKind::MemberGet, inst.keyIndex, 0, block, index);
        }
        const auto has = [&](const char* form) {
            return std::any_of(h->ways.begin(), h->ways.end(),
                               [&](const spec::HarvestWay& w) { return w.form == form; });
        };
        if (has("proto") && !(h->full && has("own"))) return planMemberData(*h, key, block, index);
        const auto absentWays = std::count_if(h->ways.begin(), h->ways.end(),
                                              [](const spec::HarvestWay& w) { return w.form == "absent"; });
        const auto ownWays = std::count_if(h->ways.begin(), h->ways.end(),
                                           [](const spec::HarvestWay& w) { return w.form == "own"; });
        if (absentWays != 0 && absentWays + ownWays == static_cast<long>(h->ways.size())) {
            if (ownWays == 0) {
                if (std::optional<SitePlan> member =
                        planMember(*h, SiteKind::MemberAbsent, inst.keyIndex, 0, block, index)) {
                    return member;
                }
            }
            for (const spec::HarvestWay& way : h->ways) {
                if (way.form == "own") names.push_back(way.receiver);
            }
            std::optional<SitePlan> plan = planSlotKeyed(SiteKind::PropSlotRead, names, key, block, index, true);
            if (plan) plan->absentFirst = absentWays * 2 > static_cast<long>(h->ways.size());
            return plan;
        }
        if (h->ways.front().form == "absent") return std::nullopt;
        const auto hasProtoOwn = [&] {
            return std::any_of(h->ways.begin(), h->ways.end(), [](const spec::HarvestWay& w) {
                return w.form == "own" && w.receiver.rfind("*proto*:", 0) == 0;
            });
        };
        if (h->full || h->uncached > kMaxUncachedReceivers || hasProtoOwn()) {
            for (const spec::HarvestWay& way : h->ways) {
                if (way.form == "own") names.push_back(way.receiver);
            }
            return planSlotKeyed(SiteKind::PropSlotRead, names, key, block, index, false, h->uncached == 0);
        }
        for (const spec::HarvestWay& way : h->ways) {
            if (way.form != "own") return std::nullopt;
            names.push_back(way.receiver);
        }
    } else {
        if (static_ != nullptr && refs.staticFacts != nullptr) {
            return static_->planPropSlot(inst, *static_cast<const StaticEvidence::FunctionFacts*>(refs.staticFacts),
                                         false, block, index);
        }
        return std::nullopt;
    }
    if (names.empty() || names.size() > kMaxChainShapes) return std::nullopt;

    SitePlan plan;
    plan.kind = SiteKind::PropRead;
    plan.block = block;
    plan.index = index;
    for (const std::string& name : names) {
        const std::optional<ShapeName> shape = parseShapeName(name);
        if (!shape) return std::nullopt;
        const std::optional<int32_t> slot = ownSlot(*shape, key);
        if (!slot) return std::nullopt;
        if (std::any_of(plan.shapes.begin(), plan.shapes.end(), [&](const ShapeSlot& s) { return s.key == name; })) {
            continue;
        }
        plan.shapes.push_back(ShapeSlot{name, *slot});
    }
    if (saturated && plan.shapes.size() >= 2 &&
        std::all_of(plan.shapes.begin() + 1, plan.shapes.end(),
                    [&](const ShapeSlot& s) { return s.slot == plan.shapes.front().slot; })) {
        return planSlotKeyed(SiteKind::PropSlotRead, names, key, block, index, false, true);
    }
    return plan;
}

std::optional<SitePlan> Evidence::planSlotKeyed(SiteKind kind, const std::vector<std::string>& names,
                                                const std::string& key, BlockId block, uint32_t index,
                                                bool absent, bool cleanSlotOnly) const {
    SitePlan plan;
    plan.kind = kind;
    plan.block = block;
    plan.index = index;
    plan.absent = absent;
    plan.cleanSlotOnly = cleanSlotOnly;
    for (const std::string& name : names) {
        const std::string stripped =
            (kind == SiteKind::PropSlotRead && name.rfind("*proto*:", 0) == 0) ? name.substr(8) : name;
        const std::optional<ShapeName> shape = parseShapeName(stripped);
        if (!shape) continue;
        const std::optional<int32_t> slot =
            kind == SiteKind::PropSlotWrite ? writableSlot(*shape, key) : ownSlot(*shape, key);
        if (!slot) continue;
        const bool number = numberSlot(*shape, key);
        const auto known =
            std::find_if(plan.shapes.begin(), plan.shapes.end(), [&](const ShapeSlot& s) { return s.slot == *slot; });
        if (known != plan.shapes.end()) {
            known->number = known->number && number;
            continue;
        }
        plan.shapes.push_back(ShapeSlot{std::string(), *slot, number});
    }
    if ((plan.shapes.empty() && !absent) || plan.shapes.size() > kMaxChainShapes) return std::nullopt;
    return plan;
}

std::optional<SitePlan> Evidence::planPropWrite(uint32_t /*fn*/, const il::Instruction& inst, const SiteRefs& refs,
                                                BlockId block, uint32_t index) const {
    const int32_t mode = il::writeMode(inst);
    const bool isDefine = mode == il::kWriteDefine;
    if (mode != il::kWriteSloppy && mode != il::kWriteStrict && !isDefine) return std::nullopt;
    if (inst.operands.size() != 2 || refs.type(inst.operands[0]) != il::Type::Dynamic ||
        refs.type(inst.operands[1]) != il::Type::Dynamic) {
        return std::nullopt;
    }
    if (inst.keyIndex >= module_.keyConstants.size()) return std::nullopt;
    const std::string& key = module_.keyConstants[inst.keyIndex];
    if (!isNamedKey(key)) return std::nullopt;
    if (isDefine && key == "length") return std::nullopt;

    std::vector<std::string> names;
    bool saturated = false;
    if (const spec::HarvestSite* h = harvested(inst.icIndex)) {
        if (h->method || h->ways.empty()) return std::nullopt;
        saturated = h->ways.size() >= BRONZE_ABI_IC_WAYS;
        const bool sample = h->full || h->mega || h->uncached > kMaxUncachedReceivers;
        if (!isDefine && h->ways.front().form == "accessor") {
            if (sample) return std::nullopt;
            return planMember(*h, SiteKind::MemberSet, inst.keyIndex, 1, block, index);
        }
        if (!sample && h->ways.size() == 1 && h->ways.front().form == "own") {
            std::optional<SitePlan> plan = planPropAdd(h->ways.front().receiver, key, block, index);
            if (plan && isDefine) plan->defineWrite = true;
            return plan;
        }
        if (isDefine) return std::nullopt;
        bool sawStore = false;
        bool sawOwn = false;
        for (const spec::HarvestWay& way : h->ways) {
            if (way.form == "store") {
                sawStore = true;
                names.push_back(way.receiver);
            } else if (!liveTier2Conservative_ && way.form == "own") {
                sawOwn = true;
                names.push_back(way.receiver);
            } else if (!sample) {
                return std::nullopt;
            }
        }
        // Mixed transition (`own`) + overwrite (`store`) ways or sampled writes:
        // route to slot-keyed `PropSlotWrite` so existing shapes hit `SlotStore`
        // directly and transitions fall back to the cold generic arm in S.
        // Never route pure `own`-only transition sites (0% hit rate).
        if (sample || (sawOwn && sawStore)) {
            if (names.empty()) return std::nullopt;
            return planSlotKeyed(SiteKind::PropSlotWrite, names, key, block, index, false,
                                 h->uncached == 0 && !sawOwn);
        }
        if (sawOwn) return std::nullopt;
    } else {
        if (!isDefine && static_ != nullptr && refs.staticFacts != nullptr) {
            return static_->planPropSlot(inst, *static_cast<const StaticEvidence::FunctionFacts*>(refs.staticFacts),
                                         true, block, index);
        }
        return std::nullopt;
    }
    if (names.empty() || names.size() > kMaxChainShapes) return std::nullopt;

    SitePlan plan;
    plan.kind = SiteKind::PropWrite;
    plan.block = block;
    plan.index = index;
    for (const std::string& name : names) {
        const std::optional<ShapeName> shape = parseShapeName(name);
        if (!shape) return std::nullopt;
        const std::optional<int32_t> slot = writableSlot(*shape, key);
        if (!slot) return std::nullopt;
        if (std::any_of(plan.shapes.begin(), plan.shapes.end(), [&](const ShapeSlot& s) { return s.key == name; })) {
            continue;
        }
        plan.shapes.push_back(ShapeSlot{name, *slot});
    }
    if (saturated && plan.shapes.size() >= 2 &&
        std::all_of(plan.shapes.begin() + 1, plan.shapes.end(),
                    [&](const ShapeSlot& s) { return s.slot == plan.shapes.front().slot; })) {
        return planSlotKeyed(SiteKind::PropSlotWrite, names, key, block, index, false, true);
    }
    return plan;
}

}  // namespace bronze::opt::speculate
