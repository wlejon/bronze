// The optimiser pipeline (pipeline.h says what runs and in which order).

#include "opt/pipeline/pipeline.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "il/feedback_site.h"
#include "il/print.h"
#include "il/verifier.h"
#include "opt/core/uses.h"
#include "opt/pipeline/unproven_guards.h"
#include "support/timings.h"

namespace bronze::opt {

namespace {

bool bronzeVerifyEnv() noexcept {
    static const bool on = [] {
        auto isOn = [](const char* name) {
            const char* v = std::getenv(name);
            return v != nullptr && v[0] != '\0' && std::string_view(v) != "0";
        };
        return isOn("BRONZE_VERIFY") || isOn("BRONZE_VERIFY_IL");
    }();
    return on;
}

bool verified(const il::Module& module, const OptimizeOptions& options, const char* when) {
    if (!options.verify && !bronzeVerifyEnv()) return true;
    DiagnosticSink local;
    DiagnosticSink& diags = options.diags ? *options.diags : local;
    if (il::verify(module, diags, options.threads)) return true;
    // The verifier's own messages say what; this says where in the pipeline.
    diags.error(Span{}, std::string("IL verification failed ") + when);
    // BRONZE_OPT_FAIL_DUMP=<file>: the module as the failing stage left it.
    if (const char* path = std::getenv("BRONZE_OPT_FAIL_DUMP"); path != nullptr && *path != 0) {
        if (std::FILE* f = std::fopen(path, "w")) {
            std::fputs(il::print(module).c_str(), f);
            std::fclose(f);
        }
    }
    return false;
}

// The redundancy pass's PreheaderResumeFn, answered by the speculation step's
// loop-entry resume points. loopEntryResume answers only with a state whose
// every value has G's type at the resume point (speculate.h), so the state is
// passed as it is: nothing to box in the exit block.
PreheaderResumeFn loopEntryResumes(const il::Module& module) {
    return [&module](const il::Function& fn, il::BlockId header, il::BlockId preheader,
                     const std::function<il::ValueId(il::ValueId)>& current,
                     bool optimistic) -> std::optional<LeaveTarget> {
        std::optional<speculate::LoopEntryResume> entry =
            speculate::loopEntryResume(module, fn, header, preheader, current, optimistic);
        if (!entry) return std::nullopt;
        LeaveTarget target;
        target.resumeId = entry->resumeId;
        target.kind = optimistic ? il::kResumeOptimistic : 0;
        // An inlined callee's loop: its exit code goes into each exit block
        // with its own results renamed to fresh values of fn.
        target.buildState = [state = std::move(entry->stateInS), code = std::move(entry->exitCode)](
                                il::Function& fn, il::BlockId exit) {
            std::vector<std::pair<il::ValueId, il::ValueId>> renamed;
            auto rename = [&renamed](il::ValueId v) {
                for (const auto& [from, to] : renamed) {
                    if (from == v) return to;
                }
                return v;
            };
            for (il::Instruction inst : code) {
                for (il::ValueId& v : inst.operands) v = rename(v);
                if (inst.result != il::kNoValue) {
                    const il::ValueId fresh = newValue(fn);
                    renamed.emplace_back(inst.result, fresh);
                    inst.result = fresh;
                }
                fn.blocks[exit].instructions.push_back(std::move(inst));
            }
            std::vector<il::ValueId> out = state;
            for (il::ValueId& v : out) v = rename(v);
            return out;
        };
        return target;
    };
}

// PRETENURING (docs/type-feedback.md, "Pretenuring"): the allocation sites
// whose objects the harvested run's collector mostly promoted, four fifths or
// more of kPretenureMinObjects or more, and which made at least a hundredth
// of the objects the module's allocation sites made, allocate old (il.h
// Module::pretenureSites). Promoted is what decides, not surviving one
// collection: a per-frame working set survives its first collection and dies
// in the survivor space, and allocated old it would be garbage only a full
// collection takes back. The share is what pays: a site's objects allocated
// old save the minor collections their copies, and cost every store of a
// young value into them a barrier's call and a dirty card, which a site of
// few objects filled at length after its birth (a scene node built up over a
// frame) pays without the saving.
constexpr uint64_t kPretenureMinObjects = 256;
constexpr uint64_t kPretenureTenuredNum = 4;
constexpr uint64_t kPretenureTenuredDen = 5;
constexpr uint64_t kPretenureShareDen = 100;

void planPretenure(il::Module& module, const spec::Harvest& h) {
    const auto armed = [&h](uint32_t index) {
        return index / 64 < h.slowArmed.size() && ((h.slowArmed[index / 64] >> (index % 64)) & 1u) != 0;
    };
    const auto count = [&h](uint32_t index) -> uint64_t {
        const auto it = h.slow.find(index);
        return it != h.slow.end() ? it->second : 0;
    };
    // The allocation sites the harvested build counted, by slow site (an
    // inlined copy shares its original's).
    std::map<uint32_t, std::pair<uint64_t, uint64_t>> sites;
    uint64_t total = 0;
    for (const il::Function& fn : module.functions) {
        for (const il::Block& block : fn.blocks) {
            for (const il::Instruction& inst : block.instructions) {
                if (inst.op != il::Op::ObjectLiteral && inst.op != il::Op::Construct && inst.op != il::Op::CreateThis) {
                    continue;
                }
                const uint32_t site = inst.slowSite;
                if (site == il::Instruction::kNoSlowSite || site + il::kAllocTenuredArm >= module.slowSiteCount ||
                    !armed(site + il::kAllocCountArm) || !armed(site + il::kAllocTenuredArm) || sites.count(site)) {
                    continue;
                }
                const uint64_t made = count(site + il::kAllocCountArm);
                sites[site] = {made, count(site + il::kAllocTenuredArm)};
                total += made;
            }
        }
    }
    module.pretenureSites.clear();
    for (const auto& [site, counts] : sites) {
        const auto [made, tenured] = counts;
        if (made >= kPretenureMinObjects && tenured * kPretenureTenuredDen >= made * kPretenureTenuredNum &&
            made * kPretenureShareDen >= total) {
            module.pretenureSites.push_back(site);
        }
    }
}

}  // namespace

OptimizeResult optimizeModule(il::Module& module, const spec::TypeProfile* profile,
                              const OptimizeOptions& options) {
    OptimizeResult result;
    const auto cancelled = [&] { return options.cancel && options.cancel->load(std::memory_order_acquire); };
    // Each step's wall time, under `bronze build --timings`.
    support::PhaseTimer timer(support::timingsEnabled(), 4);
    if (cancelled()) {
        result.ok = false;
        return result;
    }
    if (!verified(module, options, "on the module as lowered")) {
        result.ok = false;
        return result;
    }
    timer.mark("verify");

    speculate::SpeculateOptions specOpts = options.speculate;
    specOpts.cancel = options.cancel;
    if (profile != nullptr) {
        result.profileRead = true;
        result.speculate = speculate::speculateModule(module, *profile, specOpts);
    } else if (specOpts.staticFallback) {
        const spec::TypeProfile empty;
        result.speculate = speculate::speculateModule(module, empty, specOpts);
    }
    timer.mark("speculate");
    if (cancelled()) {
        result.ok = false;
        return result;
    }
    const bool anySpeculated = result.speculate.functionsSpeculated != 0;
    if (const spec::Harvest* h = profile != nullptr ? profile->harvest() : nullptr;
        h != nullptr && result.speculate.harvestIgnored == 0 && h->slowSites == module.slowSiteCount) {
        planPretenure(module, *h);
    }

    // Always run: it also clears every call's resumeAfter, which the
    // redundancy pass would otherwise leave naming a point it deletes.
    if (anySpeculated && !verified(module, options, "after speculation")) {
        result.ok = false;
        return result;
    }
    timer.mark("verify");
    // The inliner sizes a callee by a copy the redundancy pass cleaned up,
    // which is what the body costs once its caller is cleaned up.
    RedundancyOptions sizing;
    sizing.maxRounds = options.maxRounds;
    sizing.hoistLoops = false;
    inliner::InlineOptions inlining = options.inlining;
    inlining.cleanup = [&module, sizing](il::Function& fn) { runRedundancy(module, fn, sizing); };
    inlining.threads = options.threads;
    if (const spec::Harvest* h = profile != nullptr ? profile->harvest() : nullptr;
        h != nullptr && anySpeculated && result.speculate.harvestIgnored == 0 && h->slowSites == module.slowSiteCount) {
        inlining.harvestCount = [h](uint32_t index) -> std::optional<uint64_t> {
            if (index >= h->slowSites) return std::nullopt;
            if (index / 64 >= h->slowArmed.size() || ((h->slowArmed[index / 64] >> (index % 64)) & 1u) == 0) {
                return std::nullopt;
            }
            const auto it = h->slow.find(index);
            return it != h->slow.end() ? it->second : 0;
        };
    }
    inlining.staticAot = !options.speculate.compactStaticForJit && !inlining.harvestCount;
    result.inlined = inliner::inlineModule(module, inlining);
    timer.mark("inline");
    if (cancelled()) {
        result.ok = false;
        return result;
    }
    if (!verified(module, options, "after inlining")) {
        result.ok = false;
        return result;
    }
    timer.mark("verify");

    RedundancyOptions redundancy;
    redundancy.maxRounds = options.maxRounds;
    redundancy.hoistLoops = options.hoistLoops;
    redundancy.onlySpeculated = options.redundancyOnlySpeculated;
    redundancy.recursiveWorkers = options.recursiveWorkers;
    redundancy.threads = options.threads;
    redundancy.cancel = options.cancel;
    // runRedundancyModule fills namedResumeIds per G from the surviving
    // leaves; without a speculated function there is no resume point to drop.
    redundancy.removeUnnamedResumePoints = !anySpeculated;
    if (anySpeculated) redundancy.preheaderResume = loopEntryResumes(module);
    result.redundancy = runRedundancyModule(module, redundancy);
    timer.mark("redundancy");
    if (cancelled()) {
        result.ok = false;
        return result;
    }
    if (!verified(module, options, "after the redundancy pass")) {
        result.ok = false;
        return result;
    }
    timer.mark("verify");

    if (anySpeculated) {
        redundancy.removeUnnamedResumePoints = true;
        result.repr = selectRepresentationsModule(module, redundancy);
    }
    timer.mark("repr");
    if (cancelled()) {
        result.ok = false;
        return result;
    }
    // The inlined loops' entries served the two redundancy runs; nothing after
    // asks for them.
    for (il::Function& fn : module.functions) {
        fn.inlinedLoopEntries = {};
        fn.carriedParams = {};
        fn.replacedBy = {};
    }
    // Give every inlined/duplicated site-cell instruction in speculated copies
    // its own dedicated cell so distinct inlined call sites (e.g. `getArg(o, k)`
    // across 4 keys) do not thrash a single shared cell.
    if (anySpeculated) {
        std::unordered_set<uint32_t> seenCellSites;
        for (il::Function& fn : module.functions) {
            for (il::Block& block : fn.blocks) {
                for (il::Instruction& inst : block.instructions) {
                    if ((inst.op == il::Op::In || inst.op == il::Op::ElemGet ||
                         inst.op == il::Op::InstanceOf || inst.op == il::Op::SuperGet) &&
                        inst.slowSite != il::Instruction::kNoSlowSite) {
                        if (!seenCellSites.insert(inst.slowSite).second && fn.isSpeculated()) {
                            inst.slowSite = module.slowSiteCount;
                            module.slowSiteCount += il::kSlowSiteArms;
                        }
                    }
                }
            }
        }
    }

    if (anySpeculated) {
        if (!verified(module, options, "after representation selection")) result.ok = false;
        timer.mark("verify");
    }
    if (options.reportUnprovenGuards) {
        result.unprovenGuardsReport = analyzeUnprovenGuards(module, options);
    }
    return result;
}

std::string formatOptimizeStats(const OptimizeResult& r) {
    auto n = [](uint64_t v) { return std::to_string(v); };
    const speculate::SpeculateStats& s = r.speculate;
    std::string out;
    if (r.profileRead) {
        out += "speculate: " + n(s.functionsSpeculated) + "/" + n(s.functionsConsidered) + " functions";
        if (s.harvestIgnored) out += " (harvest of another build ignored)";
        out += "; sites: prop.get " + n(s.propReads) + " (chains " + n(s.propReadChains) + "), shape sets " + n(s.shapeSetLeads) + " (followers " + n(s.shapeSetFollowers) + "), slot-keyed " + n(s.propSlotKeyed) + " (absent " + n(s.propAbsentTests) + "), proto data " + n(s.propProtoReads) + ", number slots " + n(s.numberSlotKeys) + " keys (reads " + n(s.numberSlotReads) + ", stores " + n(s.numberSlotStores) + "), prop.set " +
               n(s.propWrites) + ", add " + n(s.propAdds) + ", method " + n(s.methodCalls) + ", call " + n(s.plainCalls) + ", new " + n(s.constructs) + ", arith " +
               n(s.arithmetic) + ", elem.get " + n(s.elementReads) + ", elem.set " + n(s.elementWrites) + ", length " + n(s.arrayLengths) + ", push " + n(s.arrayPushes) + ", collection " + n(s.collectionCalls) + ", tdz " + n(s.tdzReads) + ", math " + n(s.mathCalls) +
               "; optimistic copies " + n(s.optimisticCopies) + " (arms " + n(s.optimisticArms) + ", never-entered blocks " + n(s.neverEnteredLeft) + ", cold " + n(s.unenteredCold) + ")" +
               "; guards " + n(s.guards) + ", resume points " + n(s.resumePoints) + " (loop entry " +
               n(s.loopEntryPoints) + "), shape cells " + n(s.shapeCells) + ", redirected " + n(s.redirected) +
               "\n";
    } else {
        out += "speculate: no profile\n";
    }
    const inliner::InlineStats& in = r.inlined;
    out += "inline: " + n(in.inlined) + "/" + n(in.sitesConsidered) + " calls (speculated " +
           n(in.inlinedSpeculated) + ", hot " + n(in.inlinedHot) + ", optimistic " + n(in.inlinedOptimistic) +
           "); optimistic copies " + n(in.optimisticCopies) + "; refused callee " + n(in.refusedCallee) + ", site " + n(in.refusedSite) +
           ", size " + n(in.refusedSize) + ", rare " + n(in.refusedRare) + ", budget " + n(in.refusedBudget) + "; leaves rewritten " +
           n(in.leavesRewritten) + "\n";
    auto redundancyLine = [&](const char* name, const RedundancyStats& d) {
        out += std::string(name) + ": rounds " + n(d.rounds) + "; numbered " + n(d.valuesNumbered) +
               ", folded " + n(d.constantsFolded) + "+" + n(d.identitiesFolded) + ", tests " +
               n(d.testsFolded) + ", branches " + n(d.branchesFolded) + ", blocks removed " +
               n(d.blocksRemoved) + ", loads " + n(d.loadsEliminated) + "+" + n(d.loadsForwarded) +
               " forwarded, hoisted " + n(d.hoisted) + " (guards " + n(d.guardsHoisted) + "), strengthened " + n(d.guardsStrengthened) + ", dead stores " +
               n(d.deadStores) + ", dead " + n(d.deadInstructions) + ", params " + n(d.deadBlockParams) + "+" +
               n(d.trivialBlockParams) + ", forwarders " + n(d.forwardersRemoved) + ", resume points removed " +
               n(d.resumePointsRemoved) + "\n";
    };
    redundancyLine("redundancy", r.redundancy);
    if (r.speculate.functionsSpeculated != 0) {
        const ReprStats& p = r.repr;
        out += "repr: rounds " + n(p.rounds) + "; tests " + n(p.testsFolded) + ", unboxes " + n(p.unboxesFolded) +
               ", conversions " + n(p.conversionsFolded) + ", compares " + n(p.comparesTyped) + ", params " +
               n(p.paramsUnboxed) + " (widened " + n(p.paramsWidened) + ", edge conversions " +
               n(p.edgeConversions) + "), truthy params " + n(p.paramsTruthy) + ", boxes sunk " + n(p.boxesSunk) + ", to exits " + n(p.boxesSunkToExits) +
               " (" + n(p.exitBoxClones) + " copies), dead " + n(p.deadRemoved) + "\n";
        redundancyLine("repr cleanup", p.redundancy);
    }
    if (!r.ok) out += "verification failed\n";
    return out;
}

}  // namespace bronze::opt
