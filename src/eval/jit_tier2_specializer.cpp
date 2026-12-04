#include "eval/jit_tier2_specializer.h"

#include "abi/bronze_abi.h"
#include "codegen-brass/brass_backend.h"
#include "codegen-brass/brass_backend_sections.h"
#include "codegen-brass/brass_tiered_engine.h"
#include "codegen-brass/elem_cells.h"
#include "codegen-brass/il2mir/il_abi.h"
#include "codegen-brass/il2mir/il_translator.h"
#include "codegen-brass/il_to_brass_ast.h"
#include "il/feedback_site.h"
#include "il/il.h"
#include "il/verifier_proofs.h"
#include "opt/pipeline/pipeline.h"
#include "opt/spec/profile.h"
#include "runtime/ic_harvest.h"
#include "support/diagnostics.h"

#include <brass/mir/function.hpp>
#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>
#include <brass/runtime/code_installer.hpp>
#include <brass/runtime/multi_tier_pipeline.hpp>

#include <algorithm>
#include <any>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bronze::eval {

namespace {

constexpr size_t kMaxRootBlocks = 120;
constexpr size_t kMaxRootInsts = 900;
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

template <typename Inst, typename Fn>
void forEachFnRef(Inst& inst, bool includeResume, Fn&& visit) {
    switch (inst.op) {
        case il::Op::Call:
        case il::Op::CreateFunction:
        case il::Op::FunctionRef:
        case il::Op::FnCodeIs:
        case il::Op::MemberPublish:
        case il::Op::CoroStart:
            visit(inst.calleeIndex);
            break;
        case il::Op::Leave:
        case il::Op::ResumeCall:
            if (includeResume) visit(inst.calleeIndex);
            break;
        case il::Op::Construct:
            if (inst.directTarget != il::Instruction::kNoDirectTarget) {
                visit(inst.directTarget);
            }
            break;
        default:
            break;
    }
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

il::Function copyDeclMeta(const il::Function& src) {
    il::Function dst;
    dst.name = src.name;
    dst.params = src.params;
    dst.returnType = src.returnType;
    dst.isExternal = src.isExternal;
    dst.isExported = src.isExported;
    dst.isEntryPoint = src.isEntryPoint;
    dst.needsEnv = src.needsEnv;
    dst.needsThis = src.needsThis;
    dst.needsArguments = src.needsArguments;
    dst.argumentsIsList = src.argumentsIsList;
    dst.argumentsIsCount = src.argumentsIsCount;
    dst.hasRestParam = src.hasRestParam;
    dst.isStrict = src.isStrict;
    dst.coroKind = src.coroKind;
    dst.fnFlags = src.fnFlags;
    dst.nameKeyIndex = src.nameKeyIndex;
    dst.requiredArgs = src.requiredArgs;
    dst.descFlags = src.descFlags;
    dst.entrySlowSite = src.entrySlowSite;
    return dst;
}

// Heap-allocated tables private to one Tier-2 compilation unit, kept alive on
// the target FunctionHandle for as long as the compiled Tier-2 code lives.
struct Tier2Resources {
    std::vector<uint64_t> shapeCells;
    std::vector<uint64_t> protoCells;
    std::vector<uint64_t> memberCells;
    std::vector<uint64_t> elemCells;
};

struct LiveSnapshot {
    uint32_t rootIdx = 0;
    size_t rootInsts = 0;
    bool staticOnly = false;
    std::vector<uint32_t> selected;
    std::vector<uint32_t> extraDecls;
    runtime::LiveHarvestSnapshot live;
};

struct SpecializerState {
    std::shared_ptr<const il::Module> baseIl;
    std::vector<std::string> baseUniqueNames;
    std::unordered_map<std::string, uint32_t> nameToIdx;
    std::string entrySymbol;
    const uint64_t* icTable = nullptr;
    bool hasSlowCounts = false;
    uint64_t baseDigest = 0;
    std::vector<uint64_t> methodSites;
    std::vector<uint32_t> baseMethodIcSites;
    std::vector<uint32_t> baseGlobalReadKeys;
    std::vector<uint32_t> specialKeyIndices;
    mutable std::atomic<uint32_t> nextIcSite{0};
    uint32_t maxIcSites = 0;
    brass::runtime::FunctionDispatchTable* dispatchTable = nullptr;
    std::thread::id mutatorThreadId;
    bool entersDirectly = false;

    std::any snapshotOnMutator(std::string_view fnName) const {
        if (!baseIl || !icTable || !dispatchTable) return {};
        if (fnName == "main" || fnName == entrySymbol) return {};
        auto it = nameToIdx.find(std::string(fnName));
        if (it == nameToIdx.end()) return {};
        const uint32_t rootIdx = it->second;
        const il::Function& rootFn = baseIl->functions[rootIdx];
        if (rootFn.isExternal || rootFn.blocks.empty() || rootFn.isCoroutineBody() ||
            rootFn.blocks.size() > kMaxRootBlocks || hasDisqualifyingOp(rootFn)) {
            return {};
        }
        const size_t rootInsts = fnInstCount(rootFn);
        if (rootInsts > kMaxRootInsts) return {};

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
        if (std::this_thread::get_id() != mutatorThreadId) {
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
            return runtime::rtIcHarvestSnapshotLive(icTable, baseIl->icSiteCount, slowN, baseDigest,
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

        // 2-round BFS discovering direct + IC/slow-site devirtualized callees.
        std::vector<uint32_t> frontier = selected;
        runtime::LiveHarvestSnapshot latest;
        for (int hop = 0; hop < 2 && !frontier.empty(); ++hop) {
            std::vector<uint32_t> nextFrontier;
            scanDirectCalls(frontier, nextFrontier);
            latest = harvestFor(selected);
            scanJitTargets(latest, nextFrontier);
            frontier = std::move(nextFrontier);
        }
        // Final snapshot covering root + all discovered 1st- and 2nd-hop callees.
        if (selected.size() > 1) latest = harvestFor(selected);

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

    brass::runtime::MultiTierPipeline::Tier2BuiltModule buildOnWorker(
        std::string_view fnName, std::any snapshotAny) const {
        brass::runtime::MultiTierPipeline::Tier2BuiltModule empty;
        auto* snap = std::any_cast<LiveSnapshot>(&snapshotAny);
        if (!snap || !baseIl) return empty;

        const size_t baseN = baseIl->functions.size();

        // Build a compact O(|selected + referenced|) slice instead of copying
        // all `baseN` functions, full keyConstants, objectLiterals, or lineTables.
        il::Module slice;
        slice.name = baseIl->name;
        slice.icSiteCount = baseIl->icSiteCount;
        slice.slowSiteCount = baseIl->slowSiteCount;
        slice.templateSiteCount = baseIl->templateSiteCount;
        slice.mathPinned = baseIl->mathPinned;
        slice.numberPinned = baseIl->numberPinned;
        slice.arrayPinned = baseIl->arrayPinned;

        std::unordered_map<uint32_t, uint32_t> origToSlice;
        std::vector<uint32_t> sliceToOrig;
        auto ensureSliceFn = [&](uint32_t origIdx, bool withBody) -> uint32_t {
            if (origIdx >= baseN) return origIdx;
            auto [it, fresh] = origToSlice.emplace(origIdx, static_cast<uint32_t>(slice.functions.size()));
            if (fresh) {
                sliceToOrig.push_back(origIdx);
                slice.functions.push_back(withBody ? baseIl->functions[origIdx]
                                                   : copyDeclMeta(baseIl->functions[origIdx]));
            }
            return it->second;
        };

        for (uint32_t fi : snap->selected) ensureSliceFn(fi, /*withBody=*/true);
        const size_t numSelectedInSlice = slice.functions.size();
        for (uint32_t di : snap->extraDecls) ensureSliceFn(di, /*withBody=*/false);
        std::vector<uint32_t> usedKeys(specialKeyIndices);
        std::vector<uint32_t> usedObjLits;
        const size_t baseKeyCount = baseIl->keyConstants.size();
        const size_t baseLitCount = baseIl->objectLiterals.size();
        for (size_t si = 0; si < numSelectedInSlice; ++si) {
            for (const il::Block& blk : slice.functions[si].blocks) {
                for (const il::Instruction& inst : blk.instructions) {
                    if (inst.keyIndex < baseKeyCount) usedKeys.push_back(inst.keyIndex);
                    if (inst.op == il::Op::ObjectLiteral && inst.immI32 >= 0 &&
                        static_cast<size_t>(inst.immI32) < baseLitCount) {
                        usedObjLits.push_back(static_cast<uint32_t>(inst.immI32));
                    }
                    forEachFnRef(inst, /*includeResume=*/true, [&](uint32_t origIdx) {
                        if (origIdx < baseN) ensureSliceFn(origIdx, /*withBody=*/false);
                    });
                }
            }
            for (const il::Function::InlineScope& sc : slice.functions[si].inlineScopes) {
                if (sc.callee < baseN) ensureSliceFn(sc.callee, /*withBody=*/false);
            }
        }
        for (const il::Function& fn : slice.functions) {
            if (fn.nameKeyIndex < baseKeyCount) usedKeys.push_back(fn.nameKeyIndex);
        }
        if (!usedObjLits.empty()) {
            uint32_t maxLit = 0;
            for (uint32_t li : usedObjLits) maxLit = std::max(maxLit, li);
            slice.objectLiterals.resize(static_cast<size_t>(maxLit) + 1);
            for (uint32_t li : usedObjLits) {
                if (slice.objectLiterals[li].keys.empty() && !baseIl->objectLiterals[li].keys.empty()) {
                    slice.objectLiterals[li] = baseIl->objectLiterals[li];
                    for (uint32_t ki : slice.objectLiterals[li].keys) {
                        if (ki < baseKeyCount) usedKeys.push_back(ki);
                    }
                }
            }
        }
        if (!usedKeys.empty()) {
            uint32_t maxKey = 0;
            for (uint32_t ki : usedKeys) maxKey = std::max(maxKey, ki);
            slice.keyConstants.resize(static_cast<size_t>(maxKey) + 1);
            for (uint32_t ki : usedKeys) {
                if (slice.keyConstants[ki].empty()) slice.keyConstants[ki] = baseIl->keyConstants[ki];
            }
        }
        auto remapToSlice = [&](uint32_t& idx) {
            if (auto it = origToSlice.find(idx); it != origToSlice.end()) idx = it->second;
        };
        for (size_t si = 0; si < numSelectedInSlice; ++si) {
            for (il::Block& blk : slice.functions[si].blocks) {
                for (il::Instruction& inst : blk.instructions) {
                    forEachFnRef(inst, /*includeResume=*/true, remapToSlice);
                }
            }
            for (il::Function::InlineScope& sc : slice.functions[si].inlineScopes) {
                remapToSlice(sc.callee);
            }
        }

        const uint32_t sliceRootIdx = origToSlice[snap->rootIdx];
        const size_t sliceBaseN = slice.functions.size();
        std::unordered_map<std::string, uint32_t> localCalleeByName;
        localCalleeByName.reserve(sliceBaseN);
        for (size_t si = 0; si < sliceBaseN; ++si) {
            localCalleeByName.emplace("@jit:" + baseUniqueNames[sliceToOrig[si]], static_cast<uint32_t>(si));
        }

        std::optional<spec::TypeProfile> profile;
        if (!snap->staticOnly && !snap->live.text.empty()) {
            std::string parseErr;
            profile = spec::TypeProfile::parse(snap->live.text, &parseErr);
            if (profile && profile->harvest()) {
                spec::Harvest h = *profile->harvest();
                h.digest = il::icLayoutDigest(slice);
                h.slowSites = slice.slowSiteCount;
                h.slowArmed.assign((static_cast<size_t>(slice.slowSiteCount) + 63) / 64, 0);
                h.slow.clear();
                h.last.clear();
                h.callees.clear();
                for (uint32_t site : snap->live.armedSites) {
                    if (site < slice.slowSiteCount) {
                        h.slowArmed[site / 64] |= uint64_t{1} << (site % 64);
                    }
                }
                for (const auto& [site, cnt] : snap->live.slowCounts) {
                    if (site < slice.slowSiteCount) h.slow[site] = std::max(h.slow[site], cnt);
                }
                for (const auto& [site, nm] : snap->live.slowLast) {
                    if (site < slice.slowSiteCount) h.last[site] = nm;
                }
                for (const auto& [site, nm] : snap->live.slowCallees) {
                    if (site < slice.slowSiteCount) h.callees[site] = nm;
                }
                for (size_t si = 0; si < numSelectedInSlice; ++si) {
                    const uint32_t es = slice.functions[si].entrySlowSite;
                    if (es < slice.slowSiteCount) {
                        h.slowArmed[es / 64] |= uint64_t{1} << (es % 64);
                        h.slow[es] = std::max(h.slow[es], uint64_t{1000});
                    }
                }
                profile->setHarvest(std::move(h));
            } else {
                profile.reset();
            }
        }

        opt::OptimizeOptions optOpts;
        optOpts.verify = false;
        optOpts.speculate.staticFallback = true;
        optOpts.speculate.compactStaticForJit = true;
        optOpts.speculate.liveTier2Conservative = true;
        optOpts.speculate.precomputedCalleeByName = &localCalleeByName;
        optOpts.inlining.enabled = (numSelectedInSlice > 1 && snap->rootInsts <= 1000);
        optOpts.redundancyOnlySpeculated = true;
        optOpts.threads = 1;
        const opt::OptimizeResult optRes =
            opt::optimizeModule(slice, profile ? &*profile : nullptr, optOpts);
        if (!optRes.ok) return empty;

        const auto& st = optRes.speculate;
        const uint32_t usefulSites = st.propReads + st.propWrites + st.propAdds + st.propSlotKeyed +
                                     st.propProtoReads + st.methodCalls + st.plainCalls + st.constructs +
                                     st.arithmetic + st.elementReads + st.elementWrites + st.arrayLengths +
                                     st.arrayPushes + st.collectionCalls + st.mathCalls;
        if (usefulSites == 0) return empty;

        // Locate the speculated copy S_root of sliceRootIdx.
        uint32_t sRootIdx = UINT32_MAX;
        for (size_t f = sliceBaseN; f < slice.functions.size(); ++f) {
            if (slice.functions[f].speculatedFrom == sliceRootIdx && !slice.functions[f].isOptimistic()) {
                sRootIdx = static_cast<uint32_t>(f);
                break;
            }
        }
        if (sRootIdx == UINT32_MAX) return empty;

        // Redirect non-root speculated callees back to their generic slice index.
        std::unordered_map<uint32_t, uint32_t> specToGeneric;
        for (size_t f = sliceBaseN; f < slice.functions.size(); ++f) {
            const uint32_t fi = static_cast<uint32_t>(f);
            if (fi != sRootIdx && slice.functions[f].isSpeculated()) {
                specToGeneric[fi] = slice.functions[f].speculatedFrom;
            }
        }
        auto unspec = [&](uint32_t& idx) {
            if (auto it = specToGeneric.find(idx); it != specToGeneric.end()) idx = it->second;
        };
        for (il::Block& blk : slice.functions[sRootIdx].blocks) {
            for (il::Instruction& inst : blk.instructions) {
                forEachFnRef(inst, /*includeResume=*/false, unspec);
            }
        }
        for (il::Module::MemberCell& mc : slice.memberCells) {
            if (mc.kind != il::Module::MemberKind::Data && mc.kind != il::Module::MemberKind::Absent) {
                unspec(mc.callee);
            }
        }

        // Collect generic functions referenced by Leave or ResumeCall in S_root.
        std::unordered_set<uint32_t> needGenericBody;
        for (const il::Block& blk : slice.functions[sRootIdx].blocks) {
            for (const il::Instruction& inst : blk.instructions) {
                if ((inst.op == il::Op::Leave || inst.op == il::Op::ResumeCall) &&
                    inst.calleeIndex < sliceBaseN) {
                    needGenericBody.insert(inst.calleeIndex);
                }
            }
        }
        for (uint32_t g : needGenericBody) {
            for (il::Block& blk : slice.functions[g].blocks) {
                for (il::Instruction& inst : blk.instructions) {
                    forEachFnRef(inst, /*includeResume=*/false, [&](uint32_t& idx) {
                        unspec(idx);
                        if (idx == sRootIdx) idx = sliceRootIdx;
                    });
                }
            }
        }

        // Build compacted IL module with SEPARATE entries for:
        //  - index 0: S_root (`fnName`)
        //  - resumeToCompact[g]: twin-carrier body (`<name>$generic_t2`) used
        //    ONLY by `Leave` / `ResumeCall`
        //  - origToCompact[sliceIdx]: bodyless external declaration (`<name>`)
        //    used by all normal `Call` / `CreateFunction` / `FunctionRef` /
        //    `FnCodeIs` / `InlineScope` / `MemberCell` references.
        il::Module compact;
        compact.name = slice.name;
        compact.keyConstants = std::move(slice.keyConstants);
        compact.icSiteCount = slice.icSiteCount;
        compact.slowSiteCount = slice.slowSiteCount;
        compact.templateSiteCount = slice.templateSiteCount;
        compact.objectLiterals = std::move(slice.objectLiterals);
        compact.shapeCells = std::move(slice.shapeCells);
        compact.protoCells = std::move(slice.protoCells);
        compact.memberCells = std::move(slice.memberCells);
        compact.mathPinned = slice.mathPinned;
        compact.numberPinned = slice.numberPinned;
        compact.arrayPinned = slice.arrayPinned;

        std::vector<std::string> compactNames;
        std::vector<uint32_t> compactBaseOrig;
        std::unordered_set<std::string> genericT2Names;
        std::unordered_map<uint32_t, uint32_t> resumeToCompact;
        std::unordered_map<uint32_t, uint32_t> origToCompact;

        // 0: S_root
        {
            il::Function rootCopy = slice.functions[sRootIdx];
            rootCopy.name = std::string(fnName);
            rootCopy.isExported = true;
            compact.functions.push_back(std::move(rootCopy));
            compactNames.emplace_back(fnName);
            compactBaseOrig.push_back(snap->rootIdx);
        }

        // Twin-carrier bodies for Leave / ResumeCall targets.
        for (uint32_t g : needGenericBody) {
            const uint32_t origBase = sliceToOrig[g];
            const uint32_t cidx = static_cast<uint32_t>(compact.functions.size());
            resumeToCompact[g] = cidx;
            il::Function gCopy = slice.functions[g];
            std::string cname = baseUniqueNames[origBase] + "$generic_t2";
            gCopy.name = cname;
            genericT2Names.insert(cname);
            compact.functions.push_back(std::move(gCopy));
            compactNames.push_back(std::move(cname));
            compactBaseOrig.push_back(origBase);
        }

        auto ensureDecl = [&](uint32_t sliceIdx) -> uint32_t {
            if (sliceIdx == sRootIdx || sliceIdx == sliceRootIdx) return 0u;
            if (sliceIdx >= sliceBaseN) return sliceIdx;
            auto it = origToCompact.find(sliceIdx);
            if (it != origToCompact.end()) return it->second;
            const uint32_t origBase = sliceToOrig[sliceIdx];
            const uint32_t cidx = static_cast<uint32_t>(compact.functions.size());
            origToCompact.emplace(sliceIdx, cidx);
            il::Function decl = copyDeclMeta(slice.functions[sliceIdx]);
            decl.isExternal = baseIl->functions[origBase].isExternal;
            decl.name = baseUniqueNames[origBase];
            compact.functions.push_back(std::move(decl));
            compactNames.push_back(baseUniqueNames[origBase]);
            compactBaseOrig.push_back(origBase);
            return cidx;
        };

        // Remap S_root (`compact.functions[0]`).
        {
            il::Function& rootFn = compact.functions[0];
            if (auto rit = resumeToCompact.find(sliceRootIdx); rit != resumeToCompact.end()) {
                rootFn.speculatedFrom = rit->second;
            } else {
                rootFn.speculatedFrom = UINT32_MAX;
            }
            for (il::Block& blk : rootFn.blocks) {
                for (il::Instruction& inst : blk.instructions) {
                    if (inst.op == il::Op::Leave || inst.op == il::Op::ResumeCall) {
                        auto rit = resumeToCompact.find(inst.calleeIndex);
                        if (rit == resumeToCompact.end()) return empty;
                        inst.calleeIndex = rit->second;
                    } else {
                        forEachFnRef(inst, /*includeResume=*/false, [&](uint32_t& idx) { idx = ensureDecl(idx); });
                    }
                }
            }
            for (il::Function::InlineScope& sc : rootFn.inlineScopes) {
                sc.callee = ensureDecl(sc.callee);
            }
        }

        // Remap twin-carrier bodies (normal calls go through external decls).
        for (const auto& [g, cidx] : resumeToCompact) {
            il::Function& gFn = compact.functions[cidx];
            for (il::Block& blk : gFn.blocks) {
                for (il::Instruction& inst : blk.instructions) {
                    forEachFnRef(inst, /*includeResume=*/false, [&](uint32_t& idx) { idx = ensureDecl(idx); });
                }
            }
            for (il::Function::InlineScope& sc : gFn.inlineScopes) {
                sc.callee = ensureDecl(sc.callee);
            }
        }
        for (il::Module::MemberCell& mc : compact.memberCells) {
            if (mc.kind != il::Module::MemberKind::Data && mc.kind != il::Module::MemberKind::Absent) {
                mc.callee = ensureDecl(mc.callee);
            }
        }

        // Verify IL proofs before lowering to MIR.
        DiagnosticSink proofDiags;
        if (!il::verifyModuleProofs(compact, proofDiags)) return empty;

        // Reconcile fresh IC sites allocated by `genericArm` / `genericCallArm`
        // with the main module's GC-registered IC table, and record which
        // shape cells are actually referenced by `compact`.
        const uint32_t origIcCount = baseIl->icSiteCount;
        std::unordered_map<uint32_t, uint32_t> propIcRemap;
        std::unordered_set<uint32_t> usedShapeCells;
        for (il::Function& fn : compact.functions) {
            for (il::Block& blk : fn.blocks) {
                for (il::Instruction& inst : blk.instructions) {
                    if (inst.op == il::Op::MethodCall || inst.op == il::Op::MethodCallSpread ||
                        inst.op == il::Op::ApplyArgs) {
                        if (inst.icIndex >= origIcCount) inst.icIndex = UINT32_MAX;
                    } else if (inst.op == il::Op::PropGet || inst.op == il::Op::PropSet) {
                        if (inst.icIndex >= origIcCount) {
                            propIcRemap.try_emplace(inst.icIndex, UINT32_MAX);
                        }
                    } else if (inst.op == il::Op::ShapeCell && inst.immI32 >= 0) {
                        usedShapeCells.insert(static_cast<uint32_t>(inst.immI32));
                    }
                }
            }
        }
        for (const auto& pc : compact.protoCells) {
            usedShapeCells.insert(pc.fromCell);
            usedShapeCells.insert(pc.toCell);
        }
        if (!propIcRemap.empty()) {
            const uint32_t need = static_cast<uint32_t>(propIcRemap.size());
            const uint32_t base = nextIcSite.fetch_add(need, std::memory_order_relaxed);
            if (base > maxIcSites || need > maxIcSites - base) return empty;
            uint32_t cursor = base;
            for (auto& kv : propIcRemap) kv.second = cursor++;
            for (il::Function& fn : compact.functions) {
                for (il::Block& blk : fn.blocks) {
                    for (il::Instruction& inst : blk.instructions) {
                        if ((inst.op == il::Op::PropGet || inst.op == il::Op::PropSet) &&
                            inst.icIndex >= origIcCount) {
                            inst.icIndex = propIcRemap[inst.icIndex];
                        }
                    }
                }
            }
        }

        // Resolve shape cells up front: abort if any actually-used shape cell
        // cannot be resolved (a zero cell would exit to the twin immediately).
        auto res = std::make_shared<Tier2Resources>();
        std::vector<std::pair<std::string, void*>> extraSyms;
        auto modSym = [&](std::string_view base) {
            return codegen::moduleSymbolName(entrySymbol, std::string(base));
        };
        if (!compact.shapeCells.empty()) {
            res->shapeCells.assign(compact.shapeCells.size(), 0);
            for (size_t i = 0; i < compact.shapeCells.size(); ++i) {
                auto sit = snap->live.shapes.find(compact.shapeCells[i].key);
                if (sit != snap->live.shapes.end() && sit->second != nullptr) {
                    res->shapeCells[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sit->second));
                } else if (usedShapeCells.count(static_cast<uint32_t>(i)) != 0) {
                    return empty;
                }
            }
            extraSyms.emplace_back(modSym(il2mir::kShapeCellsSymbol), res->shapeCells.data());
        }

        // Lower compacted IL module to Brass MIR without running the AOT MIR
        // optimization pipeline (CodeInstaller::install_tier2 runs Tier-2 MIR
        // passes once) and without rebuilding the 22 module-level stubs.
        il2mir::TranslatorOptions tOpts;
        tOpts.enable_optimizations = false;
        tOpts.skip_module_stubs = true;
        tOpts.enable_tlab = true;
        tOpts.pin_tls_register = true;
        tOpts.key_constants = compact.keyConstants;
        tOpts.entry_symbol = entrySymbol;
        tOpts.template_site_count = compact.templateSiteCount;
        tOpts.per_thread_module_data = false;
        tOpts.verify_lowered_module = false;
        tOpts.build_threads = 1;
        tOpts.lazy_bodies = false;
        tOpts.in_process = true;
        tOpts.count_slow_sites = false;
        tOpts.ic_site_count = maxIcSites;
        tOpts.method_ic_sites = baseMethodIcSites;
        tOpts.shape_cell_count = static_cast<uint32_t>(compact.shapeCells.size());
        tOpts.object_literals.reserve(compact.objectLiterals.size());
        for (const auto& lit : compact.objectLiterals) {
            tOpts.object_literals.push_back({lit.keys, lit.inlineSlots});
        }
        tOpts.proto_cells.reserve(compact.protoCells.size());
        for (const auto& c : compact.protoCells) {
            tOpts.proto_cells.push_back({c.fromCell, c.keyIndex, c.toCell, c.slot});
        }
        tOpts.member_cells.reserve(compact.memberCells.size());
        for (const auto& c : compact.memberCells) {
            const uint32_t place = c.kind == il::Module::MemberKind::Data ? c.callee : 0;
            tOpts.member_cells.push_back({static_cast<uint32_t>(c.kind), c.keyIndex, c.group, c.groupSize, place});
        }
        const std::vector<uint32_t> elemSites = codegen::elemCellSites(compact);
        tOpts.elem_cell_sites = elemSites;
        tOpts.fn_slot_count = static_cast<uint32_t>(baseN);
        for (size_t ci = 0; ci < compact.functions.size(); ++ci) {
            const il::Function& fn = compact.functions[ci];
            const uint32_t origBaseIdx = compactBaseOrig[ci];
            il2mir::FunctionMeta meta;
            meta.needs_env = fn.needsEnv;
            meta.needs_this = fn.needsThis;
            meta.needs_arguments = fn.needsArguments;
            meta.arguments_is_list = fn.argumentsIsList;
            meta.arguments_is_count = fn.argumentsIsCount;
            meta.has_rest_param = fn.hasRestParam;
            meta.is_strict = fn.isStrict;
            meta.first_source_param = static_cast<uint32_t>(fn.firstSourceParam());
            meta.fn_flags = fn.fnFlags | (fn.needsEnv ? 0x40u : 0u) |
                            (entersDirectly && origBaseIdx < baseN &&
                                     il::functionEntersDirectly(*baseIl, baseIl->functions[origBaseIdx])
                                 ? BRONZE_ABI_FN_FLAG_DIRECT_CALL
                                 : 0u);
            meta.name_key = fn.nameKeyIndex;
            meta.required_args = fn.requiredArgs;
            meta.adapt_arity = fn.adaptArity();
            tOpts.function_meta[compactNames[ci]] = std::move(meta);
            tOpts.fn_slot_indices[compactNames[ci]] = origBaseIdx;
        }

        auto ast = codegen::lowerToBrassAst(compact, compactNames, nullptr, nullptr, 1);
        ast.global_read_keys = baseGlobalReadKeys;
        brass::DiagnosticReporter reporter;
        il2mir::TranslationResult tres = il2mir::translate_bronze_ast(ast, tOpts, &reporter);
        if (!tres.success || !tres.module || reporter.has_errors()) return empty;

        // Keep ONLY `fnName` and `*__twin` resume twins; remove `__wrapper_*`
        // and non-twin `$generic_t2` functions.
        std::vector<brass::Function*> toRemove;
        for (brass::Function* f : tres.module->functions()) {
            if (!f) continue;
            const std::string_view nm = f->name();
            const bool keep = (nm == fnName) || (nm.size() > 6 && nm.substr(nm.size() - 6) == "__twin");
            if (!keep) toRemove.push_back(f);
        }
        for (brass::Function* f : toRemove) tres.module->remove_function(f);

        std::unordered_set<std::string> referencedSyms;
        for (const brass::Function* f : tres.module->functions()) {
            if (!f) continue;
            for (const brass::BasicBlock* bb : f->blocks()) {
                if (!bb) continue;
                for (const brass::Instruction* inst : *bb) {
                    if (!inst) continue;
                    if (!inst->symbol().empty()) referencedSyms.emplace(inst->symbol());
                    if (!inst->extra_symbol().empty()) referencedSyms.emplace(inst->extra_symbol());
                }
            }
        }
        for (const std::string& sym : referencedSyms) {
            if (!tres.module->get_function(sym)) tres.module->add_external_symbol(sym);
        }

        if (!compact.protoCells.empty()) {
            res->protoCells.assign(compact.protoCells.size(), 0);
            extraSyms.emplace_back(modSym(il2mir::kProtoCellsSymbol), res->protoCells.data());
        }
        if (!compact.memberCells.empty()) {
            res->memberCells.assign(compact.memberCells.size() * 3, 0);
            extraSyms.emplace_back(modSym(il2mir::kMemberCellsSymbol), res->memberCells.data());
        }
        if (!elemSites.empty()) {
            res->elemCells.assign(elemSites.size() * BRONZE_ABI_ELEM_CELL_WORDS, 0);
            extraSyms.emplace_back(modSym(il2mir::kElemCellsSymbol), res->elemCells.data());
        }

        brass::runtime::MultiTierPipeline::Tier2BuiltModule built;
        built.module = std::move(tres.module);
        built.extra_symbols = std::move(extraSyms);
        built.resource_owner = std::move(res);
        built.self_contained_resumes = true;
        return built;
    }
};

}  // namespace

void installLiveTier2Specializer(BrassTieredProgram& program,
                                 std::shared_ptr<const il::Module> baseIl,
                                 const std::string& entrySymbol) {
    if (!baseIl || program.perThreadData()) return;
    auto* icTable = static_cast<const uint64_t*>(
        program.symbolAddress(codegen::moduleSymbolName(entrySymbol, "__bronze_ic_table")));
    if (!icTable) return;

    auto state = std::make_shared<SpecializerState>();
    state->baseIl = std::move(baseIl);
    state->entrySymbol = entrySymbol;
    state->icTable = icTable;
    state->hasSlowCounts =
        program.symbolAddress(codegen::moduleSymbolName(entrySymbol, "__bronze_slow_counts")) != nullptr;
    state->baseDigest = il::icLayoutDigest(*state->baseIl);
    state->dispatchTable = &program.dispatchTable();
    state->mutatorThreadId = std::this_thread::get_id();
    state->entersDirectly = program.entersDirectly();

    const std::vector<uint32_t> m32 = state->baseIl->methodIcSites();
    state->baseMethodIcSites = m32;
    state->methodSites.assign(m32.begin(), m32.end());
    for (const il::Function& fn : state->baseIl->functions) {
        for (const il::Block& blk : fn.blocks) {
            for (const il::Instruction& inst : blk.instructions) {
                if (inst.op == il::Op::GlobalGet) state->baseGlobalReadKeys.push_back(inst.keyIndex);
            }
        }
    }
    std::sort(state->baseGlobalReadKeys.begin(), state->baseGlobalReadKeys.end());
    state->baseGlobalReadKeys.erase(
        std::unique(state->baseGlobalReadKeys.begin(), state->baseGlobalReadKeys.end()),
        state->baseGlobalReadKeys.end());
    for (uint32_t k = 0; k < state->baseIl->keyConstants.size(); ++k) {
        const std::string& ks = state->baseIl->keyConstants[k];
        if (ks == "length" || ks == "prototype" || ks == "Object" || ks == "Array" ||
            ks == "String" || ks == "Number" || ks == "Math" || ks == "create" ||
            ks == "push" || ks == "pop" || ks == "call" || ks == "apply") {
            state->specialKeyIndices.push_back(k);
        }
    }
    state->nextIcSite.store(state->baseIl->icSiteCount, std::memory_order_relaxed);
    state->maxIcSites = program.icSiteCapacity();

    state->baseUniqueNames = computeUniqueFunctionNames(*state->baseIl);
    state->nameToIdx.reserve(state->baseUniqueNames.size());
    for (uint32_t i = 0; i < state->baseUniqueNames.size(); ++i) {
        state->nameToIdx.emplace(state->baseUniqueNames[i], i);
    }

    brass::runtime::MultiTierPipeline::Tier2ModuleProvider provider;
    provider.snapshot_on_mutator = [state](std::string_view fnName) {
        return state->snapshotOnMutator(fnName);
    };
    provider.build_on_worker = [state](std::string_view fnName, std::any snap) {
        return state->buildOnWorker(fnName, std::move(snap));
    };
    program.dispatchTable().pipeline().set_tier2_module_provider(std::move(provider));
    program.setTier2SpecializerOwner(std::move(state));
}

}  // namespace bronze::eval
