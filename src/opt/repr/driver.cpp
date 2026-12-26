// The pass's driver: the rule order within a round, the rounds to a fixed
// point, and the module walk.
//
// Within a round: rule 1 first (it answers uses of the boxes speculation
// placed and of those the previous round put at block tops), dead
// instructions next (a folded unbox must not count as a use of a box), then
// rule 2, whose new parameter boxes the next round's rule 1 folds, then rule
// 4, which takes the parameters rule 2 left dynamic that are only tested. Rule 3
// runs once, last: it only moves boxes the other rules are done with. Rule 2b
// runs after the cleanup between them, which removes the exits of folded
// guards: until then they use the parameters it looks at.

#include "opt/core/cfg_edit.h"
#include "opt/repr/phases.h"
#include "opt/repr/repr.h"
#include "opt/repr/rewrite.h"
#include "support/parallel.h"

#include <atomic>

namespace bronze::opt {

void ReprStats::add(const ReprStats& o) {
    rounds += o.rounds;
    testsFolded += o.testsFolded;
    unboxesFolded += o.unboxesFolded;
    conversionsFolded += o.conversionsFolded;
    comparesTyped += o.comparesTyped;
    paramsUnboxed += o.paramsUnboxed;
    paramsWidened += o.paramsWidened;
    edgeConversions += o.edgeConversions;
    paramsTruthy += o.paramsTruthy;
    boxesSunkToExits += o.boxesSunkToExits;
    exitBoxClones += o.exitBoxClones;
    boxesSunk += o.boxesSunk;
    deadRemoved += o.deadRemoved;
    redundancy.add(o.redundancy);
}

namespace {

// Rounds of rules 1 and 2. A loop nest retypes its parameters in one solve;
// a further round is needed only where a fold exposes a new box to an edge
// (a `to.numeric` of a parameter's box, say), which nests shallowly.
constexpr uint32_t kMaxRounds = 4;

bool removeDead(repr::PhaseContext& ctx) {
    const size_t n = repr::removeDeadInstructions(ctx.fn);
    ctx.stats.deadRemoved += n;
    return n != 0;
}

}  // namespace

bool selectRepresentations(il::Module& module, il::Function& fn, ReprStats* stats) {
    if (!fn.isSpeculated() || fn.isExternal || fn.blocks.empty()) return false;
    ReprStats local;
    repr::PhaseContext ctx{module, fn, stats != nullptr ? *stats : local};

    bool any = removeUnreachableBlocks(fn) != 0;
    any |= repr::promoteLocalEnvSlots(ctx);
    bool lastRoundChanged = false;
    for (uint32_t round = 0; round < kMaxRounds; ++round) {
        ++ctx.stats.rounds;
        bool changed = repr::foldBoxedUses(ctx);
        changed |= removeDead(ctx);
        changed |= repr::narrowModularInt32Trees(ctx);
        changed |= removeDead(ctx);
        changed |= repr::unboxBlockParams(ctx);
        changed |= repr::truthyBlockParams(ctx);
        lastRoundChanged = changed;
        any |= changed;
        if (!changed) break;
    }
    // The bound cut the rounds short: the boxes the last retyping placed
    // still get their uses folded.
    if (lastRoundChanged) {
        any |= repr::foldBoxedUses(ctx);
        any |= removeDead(ctx);
    }
    any |= repr::sinkBoxes(ctx);
    any |= removeDead(ctx);
    return any;
}

ReprStats selectRepresentationsModule(il::Module& module, const RedundancyOptions& cleanup) {
    ReprStats stats;
    const auto cancelled = [&] { return cleanup.cancel && cleanup.cancel->load(std::memory_order_relaxed); };
    std::vector<size_t> specFns;
    std::vector<size_t> weights;
    size_t totalWeight = 0;
    for (size_t i = 0; i < module.functions.size(); ++i) {
        const il::Function& fn = module.functions[i];
        if (!fn.isSpeculated() || fn.isExternal || fn.blocks.empty()) continue;
        size_t w = 0;
        for (const il::Block& b : fn.blocks) w += b.instructions.size();
        specFns.push_back(i);
        weights.push_back(w);
        totalWeight += w;
    }
    const size_t n = specFns.size();
    const size_t threads = threadsForWork(cleanup.threads, n, totalWeight, 256);
    if (threads <= 1) {
        for (size_t fnIdx : specFns) selectRepresentations(module, module.functions[fnIdx], &stats);
    } else {
        std::vector<ReprStats> each(n);
        const std::vector<size_t> order = heaviestFirst(weights);
        parallelForEach(order, threads, [&](size_t slot) {
            if (cancelled()) return;
            selectRepresentations(module, module.functions[specFns[slot]], &each[slot]);
        });
        for (const ReprStats& s : each) stats.add(s);
    }
    if (cancelled()) return stats;
    RedundancyOptions preSinkCleanup = cleanup;
    preSinkCleanup.removeUnnamedResumePoints = false;
    stats.redundancy.add(runRedundancyModule(module, preSinkCleanup));
    if (cancelled()) return stats;
    bool anySunk = false;
    if (threads <= 1) {
        for (size_t fnIdx : specFns) {
            il::Function& fn = module.functions[fnIdx];
            repr::PhaseContext ctx{module, fn, stats};
            const bool sunk = repr::sinkAllocations(ctx);
            anySunk |= sunk;
            // Every pass runs, in this order, whatever the one before it did.
            bool changed = sunk;
            changed |= repr::sinkBoxes(ctx);
            changed |= repr::wrapInt32Params(ctx);
            if (changed) stats.deadRemoved += repr::removeDeadInstructions(fn);
        }
    } else {
        std::vector<ReprStats> each(n);
        std::vector<uint8_t> sunkFlags(n, 0);
        const std::vector<size_t> order = heaviestFirst(weights);
        parallelForEach(order, threads, [&](size_t slot) {
            if (cancelled()) return;
            il::Function& fn = module.functions[specFns[slot]];
            repr::PhaseContext ctx{module, fn, each[slot]};
            const bool sunk = repr::sinkAllocations(ctx);
            sunkFlags[slot] = sunk ? 1 : 0;
            bool changed = sunk;
            changed |= repr::sinkBoxes(ctx);
            changed |= repr::wrapInt32Params(ctx);
            if (changed) each[slot].deadRemoved += repr::removeDeadInstructions(fn);
        });
        for (const ReprStats& s : each) stats.add(s);
        for (uint8_t f : sunkFlags) {
            if (f) {
                anySunk = true;
                break;
            }
        }
    }
    if (cancelled()) return stats;
    if (anySunk) {
        stats.redundancy.add(runRedundancyModule(module, cleanup));
        for (size_t fnIdx : specFns) {
            il::Function& fn = module.functions[fnIdx];
            repr::PhaseContext ctx{module, fn, stats};
            if (repr::sinkBoxes(ctx)) stats.deadRemoved += repr::removeDeadInstructions(fn);
        }
    } else if (cleanup.removeUnnamedResumePoints) {
        RedundancyOptions pruneOnly = cleanup;
        pruneOnly.maxRounds = 0;
        pruneOnly.hoistLoops = false;
        stats.redundancy.add(runRedundancyModule(module, pruneOnly));
    }
    if (cancelled()) return stats;
    if (cleanup.recursiveWorkers) repr::specializeRecursiveWorkers(module, cleanup, stats);
    return stats;
}

}  // namespace bronze::opt
