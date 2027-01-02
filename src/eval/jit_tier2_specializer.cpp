#include "eval/jit_tier2_specializer.h"
#include "eval/jit_tier2_snapshot.h"

#include "abi/bronze_abi.h"
#include "codegen-brass/brass_backend.h"
#include "codegen-brass/brass_backend_sections.h"
#include "codegen-brass/brass_tiered_engine.h"
#include "codegen-brass/elem_cells.h"
#include "codegen-brass/host_fast_thunks.h"
#include "codegen-brass/il2mir/il_abi.h"
#include "codegen-brass/il2mir/il_translator.h"
#include "codegen-brass/il_to_brass_ast.h"
#include "il/feedback_site.h"
#include "il/il.h"
#include "opt/pipeline/pipeline.h"
#include "opt/spec/profile.h"
#include "runtime/host_fast_registry.h"
#include "runtime/ic_harvest.h"
#include "support/diagnostics.h"

#include <brass/mir/function.hpp>
#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>
#include <brass/runtime/code_installer.hpp>
#include <brass/runtime/multi_tier_pipeline.hpp>
#include <brass/runtime/tier_timeline.hpp>

#include <algorithm>
#include <any>
#include <atomic>
#include <cstdint>
#include <cstdio>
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

// CODE THAT KEEPS BEING LEFT. A function is specialized on what its first
// calls or its first loop iterations did, and what comes after can be unlike
// them for good (a filter's state is 0 while its input is silent). Each later
// call then fails the same guard and finishes in the generic twin. So the
// twins count: left `often` times the code is dropped, the function runs in
// the lower tier, whose counts see the new case, and is specialized again on
// them (brass MultiTierPipeline::drop_left_code). A program that runs for long
// meets new cases for as long, so this is not over after a few; each build of a
// function has to be left four times as often as the one before, so what the
// builds cost stays small beside the calls that asked for them.
struct LeftCode {
    static constexpr uint32_t kLeftOften = 16;
    static uint32_t oftenAfter(uint32_t drops) { return kLeftOften << (2 * std::min(drops, 12u)); }
    uint32_t often = kLeftOften;
    brass::runtime::FunctionDispatchTable* table = nullptr;
    std::string name;
    std::atomic<uint32_t> times{0};
};

constexpr const char* kLeftSymbol = "__bronze_live_left";
constexpr const char* kLeftDataSymbol = "__bronze_live_left_code";

extern "C" void bronzeLiveLeft(LeftCode* code, uint32_t exit) {
    if (code->times.fetch_add(1, std::memory_order_relaxed) + 1 != code->often) return;
    code->table->pipeline().drop_left_code(code->name, exit);
}

// A function no room was left for is compiled from the interpreter's MIR and
// stays several times slower: BRASS_TIER_LOG lists it, and why.
void noteRefused(std::string_view fnName, std::string why) {
    brass::runtime::record_tier_event(brass::runtime::TierEventKind::Tier2Compile, fnName,
                                      brass::runtime::tier_timeline_now_ns(), 0, /*ok=*/false,
                                      "not specialized: " + std::move(why));
}

// Heap-allocated tables private to one Tier-2 compilation unit, kept alive on
// the target FunctionHandle for as long as the compiled Tier-2 code lives.
struct Tier2Resources {
    std::vector<uint64_t> shapeCells;
    std::vector<uint64_t> protoCells;
    std::vector<uint64_t> memberCells;
    std::vector<uint64_t> elemCells;
    // The shape cells' names, as bronze_register_shape_cells reads them.
    std::vector<uint8_t> shapeKeys;
    LeftCode left;
};

}  // namespace

namespace detail {

    brass::runtime::MultiTierPipeline::Tier2BuiltModule SpecializerState::buildOnWorker(
        std::string_view fnName, std::any snapshotAny, const il::Function* entered) const {
        const uint64_t times = cancel->times.load(std::memory_order_acquire);
        const bool raised = cancel->raised.load(std::memory_order_acquire);
        auto built = build(fnName, std::move(snapshotAny), entered);
        built.cancelled = !built.module && (raised || cancel->raised.load(std::memory_order_acquire) ||
                                            cancel->times.load(std::memory_order_acquire) != times);
        return built;
    }

    brass::runtime::MultiTierPipeline::Tier2BuiltModule SpecializerState::build(
    std::string_view fnName, std::any snapshotAny, const il::Function* entered) const {
        brass::runtime::MultiTierPipeline::Tier2BuiltModule empty;
        const auto cancelled = [&] { return cancel->raised.load(std::memory_order_acquire); };
        if (cancelled()) return empty;
        auto* snap = std::any_cast<LiveSnapshot>(&snapshotAny);
        if (!snap || !baseIl) return empty;

        // The IC sites a build took, given back when it makes no code: a thread's
        // end stops builds for as long as the program runs, and one left without
        // sites is refused for good. (Not when another took some since.)
        struct Sites {
            std::atomic<uint32_t>& next;
            uint32_t base = 0, end = 0;
            bool kept = false;
            ~Sites() {
                if (!kept && end != base) next.compare_exchange_strong(end, base, std::memory_order_relaxed);
            }
        } sites{nextIcSite};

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
        slice.atomicsPinned = baseIl->atomicsPinned;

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

        // A function made to enter the root at a loop stands in its place; what
        // calls the root calls the program's.
        if (entered) {
            sliceToOrig.push_back(snap->rootIdx);
            slice.functions.push_back(*entered);
        }
        for (uint32_t fi : snap->selected) {
            if (!entered || fi != snap->rootIdx) ensureSliceFn(fi, /*withBody=*/true);
        }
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

        const uint32_t sliceRootIdx = entered ? 0u : origToSlice[snap->rootIdx];
        const size_t sliceBaseN = slice.functions.size();
        std::unordered_map<std::string, uint32_t> localCalleeByName;
        localCalleeByName.reserve(sliceBaseN);
        for (size_t si = entered ? 1 : 0; si < sliceBaseN; ++si) {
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
        optOpts.speculate.hostFastLookup = &runtime::rtLookupHostFastDesc;
        optOpts.inlining.enabled = (numSelectedInSlice > 1 && snap->rootInsts <= 900);
        optOpts.redundancyOnlySpeculated = true;
        optOpts.recursiveWorkers = false;
        optOpts.threads = 1;
        optOpts.cancel = &cancel->raised;
        const opt::OptimizeResult optRes =
            opt::optimizeModule(slice, profile ? &*profile : nullptr, optOpts);
        if (!optRes.ok || cancelled()) return empty;

        const auto& st = optRes.speculate;
        const uint32_t usefulSites = st.propReads + st.propWrites + st.propAdds + st.propSlotKeyed +
                                     st.propProtoReads + st.methodCalls + st.plainCalls + st.constructs +
                                     st.arithmetic + st.elementReads + st.elementWrites + st.arrayLengths +
                                     st.arrayPushes + st.collectionCalls + st.mathCalls;
        if (usefulSites == 0 && !entered) return empty;

        // Locate the speculated copy S_root of sliceRootIdx.
        uint32_t sRootIdx = UINT32_MAX;
        for (size_t f = sliceBaseN; f < slice.functions.size(); ++f) {
            if (slice.functions[f].speculatedFrom == sliceRootIdx && !slice.functions[f].isOptimistic()) {
                sRootIdx = static_cast<uint32_t>(f);
                break;
            }
        }
        // One entered at a loop is worth building with nothing speculated: its
        // other choice is the interpreter's MIR.
        if (sRootIdx == UINT32_MAX && entered) sRootIdx = sliceRootIdx;
        if (sRootIdx == UINT32_MAX) return empty;

        // Redirect non-root speculated callees back to their generic slice index.
        std::unordered_map<uint32_t, uint32_t> specToGeneric;
        for (size_t f = sliceBaseN; f < slice.functions.size(); ++f) {
            const uint32_t fi = static_cast<uint32_t>(f);
            if (fi != sRootIdx && slice.functions[f].isSpeculated()) {
                // Its callers pass numbers its source does not take.
                if (il::isUnboxedSpeculatedWorker(slice, slice.functions[f])) return empty;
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
        // A copy compiled in place is the function it was copied from, to a
        // profile and an error's stack.
        for (il::Function::InlineScope& sc : slice.functions[sRootIdx].inlineScopes) unspec(sc.callee);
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
        compact.atomicsPinned = slice.atomicsPinned;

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
            auto it = origToCompact.find(sliceIdx);
            if (it != origToCompact.end()) return it->second;
            if (sliceIdx >= sliceBaseN) {
                if (sliceIdx < slice.functions.size() && slice.functions[sliceIdx].isExternal) {
                    const uint32_t cidx = static_cast<uint32_t>(compact.functions.size());
                    origToCompact.emplace(sliceIdx, cidx);
                    il::Function decl = copyDeclMeta(slice.functions[sliceIdx]);
                    const std::string nm = decl.name;
                    compact.functions.push_back(std::move(decl));
                    compactNames.push_back(nm);
                    compactBaseOrig.push_back(UINT32_MAX);
                    return cidx;
                }
                return sliceIdx;
            }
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
        for (const il::Module::NativeImport& imp : slice.nativeImports) {
            auto it = origToCompact.find(imp.functionIndex);
            if (it != origToCompact.end()) {
                il::Module::NativeImport copy = imp;
                copy.functionIndex = it->second;
                compact.nativeImports.push_back(std::move(copy));
            }
        }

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
                        if (inst.icIndex != il::Instruction::kNoIcSite && inst.icIndex >= origIcCount) {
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
            sites.base = base;
            sites.end = base + need;
            if (base > maxIcSites || need > maxIcSites - base) {
                noteRefused(fnName, "needs " + std::to_string(need) + " IC sites, the program's " +
                                        std::to_string(maxIcSites) + " are taken");
                return empty;
            }
            uint32_t cursor = base;
            for (auto& kv : propIcRemap) kv.second = cursor++;
            for (il::Function& fn : compact.functions) {
                for (il::Block& blk : fn.blocks) {
                    for (il::Instruction& inst : blk.instructions) {
                        if ((inst.op == il::Op::PropGet || inst.op == il::Op::PropSet) &&
                            inst.icIndex != il::Instruction::kNoIcSite && inst.icIndex >= origIcCount) {
                            inst.icIndex = propIcRemap[inst.icIndex];
                        }
                    }
                }
            }
        }

        // The code's positions: without them an Error.stack frame and a
        // profile's line in it are the function's first line.
        compact.sourceFiles = baseIl->sourceFiles;
        compact.lineTables.resize(baseIl->lineTables.size());
        std::vector<bool> positioned(baseIl->lineTables.size(), false);
        const auto position = [&](uint32_t file) {
            if (file >= positioned.size() || positioned[file]) return;
            positioned[file] = true;
            compact.lineTables[file] = baseIl->lineTables[file];
        };
        for (const il::Function& fn : compact.functions) {
            for (const il::Block& blk : fn.blocks) {
                for (const il::Instruction& inst : blk.instructions) position(inst.span.file);
            }
            for (const il::Function::InlineScope& sc : fn.inlineScopes) position(sc.call.file);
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
            if (moduleSlotCell) {
                for (const auto& cell : compact.shapeCells) {
                    const auto len = static_cast<uint32_t>(cell.key.size());
                    const auto* lenBytes = reinterpret_cast<const uint8_t*>(&len);
                    res->shapeKeys.insert(res->shapeKeys.end(), lenBytes, lenBytes + sizeof len);
                    res->shapeKeys.insert(res->shapeKeys.end(), cell.key.begin(), cell.key.end());
                }
                extraSyms.emplace_back(modSym(il2mir::kShapeCellKeysSymbol), res->shapeKeys.data());
            } else {
                extraSyms.emplace_back(modSym(il2mir::kShapeCellsSymbol), res->shapeCells.data());
            }
        }

        // What the code tells when a guard of it failed (LeftCode).
        if (!entered) {
            res->left.table = dispatchTable;
            res->left.name = std::string(fnName);
            res->left.often = LeftCode::oftenAfter(dispatchTable->tiering().get_feedback(fnName).left_drops());
            extraSyms.emplace_back(kLeftSymbol, reinterpret_cast<void*>(&bronzeLiveLeft));
            extraSyms.emplace_back(kLeftDataSymbol, &res->left);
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
        tOpts.per_thread_module_data = moduleSlotCell != nullptr;
        tOpts.shape_cells_on_entry = moduleSlotCell != nullptr;
        tOpts.verify_lowered_module = [] {
            auto envOn = [](const char* name) {
                const char* v = std::getenv(name);
                return v != nullptr && v[0] != '\0' && std::string_view(v) != "0";
            };
            return envOn("BRONZE_VERIFY") || envOn("BRONZE_VERIFY_MIR");
        }();
        tOpts.build_threads = 1;
        tOpts.lazy_bodies = false;
        tOpts.in_process = true;
        if (!entered) {
            tOpts.left = kLeftSymbol;
            tOpts.left_data = kLeftDataSymbol;
        }
        tOpts.inline_elem_fast_paths = true;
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

        if (cancelled()) return empty;
        auto ast = codegen::lowerToBrassAst(compact, compactNames, nullptr, nullptr, 1);
        ast.global_read_keys = baseGlobalReadKeys;
        brass::DiagnosticReporter reporter;
        il2mir::TranslationResult tres = il2mir::translate_bronze_ast(ast, tOpts, &reporter);
        if (!tres.success || !tres.module || reporter.has_errors()) {
            // The function stays in the tier it is in.
            if (tOpts.verify_lowered_module) {
                std::fprintf(stderr, "bronze: tier 2 did not build '%s': %s\n", std::string(fnName).c_str(),
                             reporter.has_errors() ? reporter.format_all().c_str() : tres.error_message.c_str());
            }
            return empty;
        }
        if (cancelled()) return empty;

        // A twin runs what is left of a call one of whose guards failed, and
        // is as large as the function: optimized like it, the twins took more
        // than half of the time from here on.
        for (brass::Function* f : tres.module->functions()) {
            if (f && f->is_resume_twin()) f->set_cold();
        }

        // Keep `fnName`, `*__twin` resume twins, and any host fast-call helper
        // thunks so Brass's Tier-2 MIR inliner folds them directly into `fnName`.
        if (!compact.nativeImports.empty()) {
            codegen::ensureHostBrandUnwrapHelper(*tres.module);
            auto mirType = [](il::Type t) -> brass::Type {
                switch (t) {
                    case il::Type::Void: return brass::Type::void_type();
                    case il::Type::Bool:
                    case il::Type::I32: return brass::Type::i32();
                    case il::Type::F64: return brass::Type::f64();
                    case il::Type::Ptr: return brass::Type::ptr();
                    default: return brass::Type::i64();
                }
            };
            const std::string importsSym = entrySymbol + "_native_imports";
            for (size_t i = 0; i < compact.nativeImports.size(); ++i) {
                const auto& imp = compact.nativeImports[i];
                const il::Function& decl = compact.functions[imp.functionIndex];
                std::vector<brass::Type> ptypes;
                ptypes.reserve(decl.params.size());
                for (const auto& p : decl.params) ptypes.push_back(mirType(p.type));
                const brass::Type rtype = mirType(decl.returnType);
                brass::Function* thunk = tres.module->get_function(decl.name);
                if (!thunk) {
                    thunk = tres.module->create_function(
                        decl.name, rtype, brass::Span<const brass::Type>(ptypes.data(), ptypes.size()));
                }
                codegen::tryEmitHostFastImportThunk(*tres.module, imp, decl, thunk, ptypes, rtype,
                                                    entrySymbol, importsSym,
                                                    static_cast<int32_t>(8 + i * sizeof(uint64_t)),
                                                    /*perThread=*/moduleSlotCell != nullptr, /*inProcess=*/true, i,
                                                    &extraSyms);
            }
        }
        std::vector<brass::Function*> toRemove;
        for (brass::Function* f : tres.module->functions()) {
            if (!f) continue;
            const std::string_view nm = f->name();
            const bool isHostHelper = nm.rfind("__bronze_host_", 0) == 0 || nm == "__bronze_unwrap_host_brand_fast";
            const bool keep =
                (nm == fnName) || isHostHelper || (nm.size() > 6 && nm.substr(nm.size() - 6) == "__twin");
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

        if (moduleSlotCell) {
            // A thread's own, out of the module's data: shapes and epochs are a
            // thread's. (One word more than the shape cells: shape_cells_on_entry.)
            const size_t shapes = compact.shapeCells.empty() ? 0 : compact.shapeCells.size() + 1;
            const size_t protos = compact.protoCells.size();
            const size_t members = compact.memberCells.size() * 3;
            const size_t elems = elemSites.size() * BRONZE_ABI_ELEM_CELL_WORDS;
            const size_t words = shapes + protos + members + elems;
            uint32_t at = nextSpecCell.load(std::memory_order_relaxed);
            do {
                if (words > maxSpecCells - at) {
                    noteRefused(fnName, "needs " + std::to_string(words) + " cells, the program's " +
                                            std::to_string(maxSpecCells) + " are taken");
                    return empty;
                }
            } while (!nextSpecCell.compare_exchange_weak(at, at + static_cast<uint32_t>(words),
                                                         std::memory_order_relaxed));
            uint64_t* cells = specCells + at;
            if (shapes) extraSyms.emplace_back(modSym(il2mir::kShapeCellsSymbol), cells);
            if (protos) extraSyms.emplace_back(modSym(il2mir::kProtoCellsSymbol), cells + shapes);
            if (members) extraSyms.emplace_back(modSym(il2mir::kMemberCellsSymbol), cells + shapes + protos);
            if (elems) extraSyms.emplace_back(modSym(il2mir::kElemCellsSymbol), cells + shapes + protos + members);
        }
        if (!moduleSlotCell && !compact.protoCells.empty()) {
            res->protoCells.assign(compact.protoCells.size(), 0);
            extraSyms.emplace_back(modSym(il2mir::kProtoCellsSymbol), res->protoCells.data());
        }
        if (!moduleSlotCell && !compact.memberCells.empty()) {
            res->memberCells.assign(compact.memberCells.size() * 3, 0);
            extraSyms.emplace_back(modSym(il2mir::kMemberCellsSymbol), res->memberCells.data());
        }
        if (!moduleSlotCell && !elemSites.empty()) {
            res->elemCells.assign(elemSites.size() * BRONZE_ABI_ELEM_CELL_WORDS, 0);
            extraSyms.emplace_back(modSym(il2mir::kElemCellsSymbol), res->elemCells.data());
        }

        brass::runtime::MultiTierPipeline::Tier2BuiltModule built;
        built.module = std::move(tres.module);
        built.extra_symbols = std::move(extraSyms);
        built.resource_owner = std::move(res);
        built.self_contained_resumes = true;
        sites.kept = true;
        return built;
    }

    void SpecializerState::ensureInitialized() const {
        std::call_once(initOnce, [this] {
            baseDigest =
                (baseIl->icLayoutDigest != 0 && !baseIl->sourceTexts.empty())
                    ? baseIl->icLayoutDigest
                    : il::icLayoutDigest(*baseIl);
            const std::vector<uint32_t> m32 = baseIl->methodIcSites();
            baseMethodIcSites = m32;
            methodSites.assign(m32.begin(), m32.end());
            for (const il::Function& fn : baseIl->functions) {
                for (const il::Block& blk : fn.blocks) {
                    for (const il::Instruction& inst : blk.instructions) {
                        if (inst.op == il::Op::GlobalGet) baseGlobalReadKeys.push_back(inst.keyIndex);
                    }
                }
            }
            std::sort(baseGlobalReadKeys.begin(), baseGlobalReadKeys.end());
            baseGlobalReadKeys.erase(
                std::unique(baseGlobalReadKeys.begin(), baseGlobalReadKeys.end()),
                baseGlobalReadKeys.end());
            for (uint32_t k = 0; k < baseIl->keyConstants.size(); ++k) {
                const std::string& ks = baseIl->keyConstants[k];
                if (ks == "length" || ks == "prototype" || ks == "Object" || ks == "Array" ||
                    ks == "String" || ks == "Number" || ks == "Math" || ks == "create" ||
                    ks == "push" || ks == "pop" || ks == "call" || ks == "apply") {
                    specialKeyIndices.push_back(k);
                }
            }
            baseUniqueNames = computeUniqueFunctionNames(*baseIl);
            nameToIdx.reserve(baseUniqueNames.size());
            for (uint32_t i = 0; i < baseUniqueNames.size(); ++i) {
                nameToIdx.emplace(baseUniqueNames[i], i);
            }
        });
    }

}  // namespace detail

void installLiveTier2Specializer(BrassTieredProgram& program,
                                 std::shared_ptr<const il::Module> baseIl,
                                 const std::string& entrySymbol) {
    if (!baseIl) return;
    auto* icTable = static_cast<const uint64_t*>(
        program.symbolAddress(codegen::moduleSymbolName(entrySymbol, "__bronze_ic_table")));
    if (!icTable) return;

    auto state = std::make_shared<detail::SpecializerState>();
    state->baseIl = std::move(baseIl);
    state->entrySymbol = entrySymbol;
    state->icTable = icTable;
    state->hasSlowCounts =
        program.symbolAddress(codegen::moduleSymbolName(entrySymbol, "__bronze_slow_counts")) != nullptr;
    state->dispatchTable = &program.dispatchTable();
    state->mutatorThreadId = std::this_thread::get_id();
    state->mutatorThreadSlot = program.mutatorThreadSlot();
    state->cancel = program.tier2Cancel();
    state->entersDirectly = program.entersDirectly();
    state->nextIcSite.store(state->baseIl->icSiteCount, std::memory_order_relaxed);
    state->maxIcSites = program.icSiteCapacity();
    if (program.perThreadData()) {
        state->moduleSlotCell = program.moduleSlotCell();
        state->specCells = static_cast<uint64_t*>(
            program.symbolAddress(codegen::moduleSymbolName(entrySymbol, std::string(il2mir::kSpecCellsSymbol))));
        state->maxSpecCells = state->specCells ? program.specCellWords() : 0;
        if (!state->moduleSlotCell) return;
    }

    brass::runtime::MultiTierPipeline::Tier2ModuleProvider provider;
    provider.snapshot_on_mutator = [state](std::string_view fnName) {
        return state->snapshotOnMutator(fnName);
    };
    provider.build_on_worker = [state](std::string_view fnName, std::any snap) {
        return state->buildOnWorker(fnName, std::move(snap));
    };
    provider.snapshot_osr_on_mutator = [state](std::string_view fnName) {
        return state->snapshotOnMutator(fnName, /*halfway=*/true);
    };
    provider.build_osr_on_worker = [state](const brass::runtime::MultiTierPipeline::OsrRequest& request,
                                           std::any snap) {
        return state->buildOsrOnWorker(request, std::move(snap));
    };
    provider.unseen_after = [state](const brass::Function&, const brass::BasicBlock& header, const std::any& snap) {
        return state->unseenAfter(header, snap);
    };
    provider.osr_argument = &detail::osrArgument;
    provider.osr_left = &detail::osrLeft;
    program.dispatchTable().pipeline().set_tier2_module_provider(std::move(provider));
    program.setTier2SpecializerOwner(std::move(state));
}

}  // namespace bronze::eval
