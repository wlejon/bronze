#include "eval/jit_tier2_snapshot.h"

#include "il/feedback_site.h"
#include "runtime/module_instance.h"

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace bronze::eval::detail {

namespace {

// Of a function entered halfway: its evidence is read on the program's thread.
constexpr size_t kMaxHalfwayInsts = 6000;
constexpr size_t kMaxInlineCalleeBlocks = 32;
constexpr size_t kMaxInlineCalleeInsts = 160;
constexpr size_t kMaxInlineCallees = 16;
constexpr size_t kMaxExtraDecls = 32;

size_t fnInstCount(const il::Function& fn) {
    size_t n = 0;
    for (const il::Block& blk : fn.blocks) n += blk.instructions.size();
    return n;
}

bool hasDisqualifyingOp(const il::Function& fn) {
    for (const il::Block& blk : fn.blocks) {
        for (const il::Instruction& inst : blk.instructions) {
            if (inst.op == il::Op::CoroStart || inst.op == il::Op::CoroSuspend ||
                inst.op == il::Op::ResumePoint) {
                return true;
            }
        }
    }
    return false;
}

std::vector<std::pair<uint32_t, uint32_t>> mergeRanges(std::vector<std::pair<uint32_t, uint32_t>> ranges) {
    if (ranges.empty()) return ranges;
    std::sort(ranges.begin(), ranges.end());
    std::vector<std::pair<uint32_t, uint32_t>> out;
    out.reserve(ranges.size());
    for (const auto& r : ranges) {
        if (r.first >= r.second) continue;
        if (!out.empty() && r.first <= out.back().second) {
            out.back().second = std::max(out.back().second, r.second);
        } else {
            out.push_back(r);
        }
    }
    return out;
}

}  // namespace

std::any SpecializerState::snapshotOnMutator(std::string_view fnName, bool halfway) const {
    if (!baseIl || !icTable || !dispatchTable) return {};
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return {};
    if (!halfway && (fnName == "main" || fnName == entrySymbol || fnName.rfind("main.seg", 0) == 0)) return {};
    ensureInitialized();
    // The top level is named for its module once lowered (BrassBackend).
    auto it = nameToIdx.find(fnName == entrySymbol ? std::string("main") : std::string(fnName));
    if (it == nameToIdx.end()) return {};
    const uint32_t rootIdx = it->second;
    const il::Function& rootFn = baseIl->functions[rootIdx];
    if (rootFn.isExternal || rootFn.blocks.empty() || rootFn.isCoroutineBody() ||
        (!halfway && rootFn.blocks.size() > kMaxRootBlocks) || hasDisqualifyingOp(rootFn)) {
        return {};
    }
    const size_t rootInsts = fnInstCount(rootFn);
    if (rootInsts > (halfway ? kMaxHalfwayInsts : kMaxRootInsts)) return {};

    std::vector<uint32_t> selected;
    selected.push_back(rootIdx);
    std::unordered_set<uint32_t> seen{rootIdx};
    std::vector<uint32_t> extraDecls;

    auto isInlineEligible = [&](uint32_t ci) -> bool {
        if (ci >= baseIl->functions.size()) return false;
        const il::Function& cfn = baseIl->functions[ci];
        return !cfn.isExternal && !cfn.blocks.empty() && !cfn.isCoroutineBody() &&
               !cfn.isEntryPoint &&
               cfn.blocks.size() <= kMaxInlineCalleeBlocks &&
               fnInstCount(cfn) <= kMaxInlineCalleeInsts && !hasDisqualifyingOp(cfn);
    };
    auto considerCallee = [&](uint32_t ci, std::vector<uint32_t>& nextFrontier) {
        if (ci >= baseIl->functions.size() || !seen.insert(ci).second) return;
        if (selected.size() < 1 + kMaxInlineCallees && isInlineEligible(ci)) {
            selected.push_back(ci);
            nextFrontier.push_back(ci);
        } else if (extraDecls.size() < kMaxExtraDecls) {
            extraDecls.push_back(ci);
        }
    };
    auto scanDirectCalls = [&](const std::vector<uint32_t>& fns, std::vector<uint32_t>& nextFrontier) {
        for (uint32_t fi : fns) {
            for (const il::Block& blk : baseIl->functions[fi].blocks) {
                for (const il::Instruction& inst : blk.instructions) {
                    if (inst.op == il::Op::Call) considerCallee(inst.calleeIndex, nextFrontier);
                }
            }
        }
    };

    // Fallback when called off the mutator thread: static-only 1-hop slice.
    // Any thread that runs a shared program is the mutator of its own data.
    uint64_t delta = 0;
    const bool runsShared = moduleSlotCell && runtime::rtThreadModuleDelta(moduleSlotCell, delta);
    const auto* ownIcTable = reinterpret_cast<const uint64_t*>(reinterpret_cast<uintptr_t>(icTable) + delta);
    const std::thread::id effectiveMutator =
        (mutatorThreadSlot && mutatorThreadSlot->bound.load(std::memory_order_acquire))
            ? mutatorThreadSlot->id
            : mutatorThreadId;
    if (moduleSlotCell ? !runsShared : std::this_thread::get_id() != effectiveMutator) {
        std::vector<uint32_t> dummy;
        scanDirectCalls(selected, dummy);
        LiveSnapshot snap;
        snap.rootIdx = rootIdx;
        snap.rootInsts = rootInsts;
        snap.staticOnly = true;
        snap.selected = std::move(selected);
        snap.extraDecls = std::move(extraDecls);
        return std::make_any<LiveSnapshot>(std::move(snap));
    }

    auto extraCalleeName = [this](const void* code) -> std::string {
        std::string nm = dispatchTable->function_name_at(code);
        if (nm.empty()) return {};
        constexpr std::string_view kWrap = "__wrapper_";
        if (nm.size() > kWrap.size() && nm.compare(0, kWrap.size(), kWrap) == 0) {
            nm.erase(0, kWrap.size());
        }
        if (nameToIdx.count(nm)) return "@jit:" + nm;
        return {};
    };

    auto collectRanges = [&](const std::vector<uint32_t>& fns,
                             std::vector<std::pair<uint32_t, uint32_t>>& icRanges,
                             std::vector<std::pair<uint32_t, uint32_t>>& slowRanges) {
        for (uint32_t fi : fns) {
            const il::Function& fn = baseIl->functions[fi];
            if (hasSlowCounts && fn.entrySlowSite < baseIl->slowSiteCount) {
                slowRanges.emplace_back(fn.entrySlowSite, fn.entrySlowSite + il::kFunctionSlowSites);
            }
            for (const il::Block& blk : fn.blocks) {
                for (const il::Instruction& inst : blk.instructions) {
                    if (inst.icIndex < baseIl->icSiteCount) {
                        icRanges.emplace_back(inst.icIndex, inst.icIndex + 1);
                    }
                    if (hasSlowCounts && inst.slowSite < baseIl->slowSiteCount) {
                        slowRanges.emplace_back(inst.slowSite, inst.slowSite + il::kSlowSiteArms);
                    }
                }
            }
        }
    };
    auto harvestFor = [&](const std::vector<uint32_t>& fns) -> runtime::LiveHarvestSnapshot {
        std::vector<std::pair<uint32_t, uint32_t>> icRanges;
        std::vector<std::pair<uint32_t, uint32_t>> slowRanges;
        collectRanges(fns, icRanges, slowRanges);
        icRanges = mergeRanges(std::move(icRanges));
        slowRanges = mergeRanges(std::move(slowRanges));
        if (icRanges.empty() && slowRanges.empty()) return {};
        const uint32_t slowN = hasSlowCounts ? baseIl->slowSiteCount : 0u;
        const uint32_t hotSite = hasSlowCounts ? rootFn.entrySlowSite : UINT32_MAX;
        return runtime::rtIcHarvestSnapshotLive(ownIcTable, icTable, baseIl->icSiteCount, slowN, baseDigest,
                                                methodSites, icRanges, slowRanges, hotSite,
                                                extraCalleeName);
    };
    auto scanJitTargets = [&](const runtime::LiveHarvestSnapshot& live,
                              std::vector<uint32_t>& nextFrontier) {
        auto pullName = [&](std::string_view nm) {
            if (auto nit = nameToIdx.find(std::string(nm)); nit != nameToIdx.end()) {
                considerCallee(nit->second, nextFrontier);
            }
        };
        const std::string& txt = live.text;
        size_t pos = 0;
        while ((pos = txt.find("@jit:", pos)) != std::string::npos) {
            pos += 5;
            size_t end = pos;
            while (end < txt.size()) {
                const char c = txt[end];
                if (c == ' ' || c == '\n' || c == '\r' || c == '\t' ||
                    c == '"' || c == ',' || c == ')' || c == ']' || c == '}' || c == ';') {
                    break;
                }
                ++end;
            }
            if (end > pos) pullName(std::string_view(txt.data() + pos, end - pos));
            pos = end;
        }
        for (const auto& [_, cname] : live.slowCallees) {
            if (cname.rfind("@jit:", 0) == 0) pullName(std::string_view(cname).substr(5));
        }
    };

    // At most 2 mutator harvests: hop 0 discovers direct + IC targets on the
    // root (plus 1st-hop direct callees); a second harvest runs only if new
    // inline callees were added so their own ICs/2nd-hop targets are captured.
    std::vector<uint32_t> hop1;
    scanDirectCalls(selected, hop1);
    const size_t beforeFirstHarvest = selected.size();
    runtime::LiveHarvestSnapshot latest = harvestFor(selected);
    scanJitTargets(latest, hop1);
    if (!hop1.empty()) {
        std::vector<uint32_t> hop2;
        scanDirectCalls(hop1, hop2);
    }
    if (selected.size() > beforeFirstHarvest) {
        latest = harvestFor(selected);
        std::vector<uint32_t> hop2;
        scanJitTargets(latest, hop2);
    }

    LiveSnapshot snap;
    snap.rootIdx = rootIdx;
    snap.rootInsts = rootInsts;
    snap.selected = std::move(selected);
    snap.extraDecls = std::move(extraDecls);
    snap.live = std::move(latest);
    if (snap.live.text.empty() && snap.live.slowCounts.empty() &&
        snap.live.slowLast.empty() && snap.live.slowCallees.empty()) {
        snap.staticOnly = true;
    }
    return std::make_any<LiveSnapshot>(std::move(snap));
}

}  // namespace bronze::eval::detail
