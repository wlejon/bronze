#pragma once

// The jobs of the redundancy pass, as the driver (driver.cpp) calls them.
// Each takes the function as it stands, builds the analyses it needs, edits
// the function and answers whether it changed anything. None relies on an
// analysis another job built: every snapshot is rebuilt where it is used.

#include <vector>

#include "il/il.h"
#include "opt/redundancy/redundancy.h"

namespace bronze::opt::redundancy {

class ModuleAliasInfo;

struct JobContext {
    il::Module& module;
    il::Function& fn;
    const RedundancyOptions& options;
    RedundancyStats& stats;
    const ModuleAliasInfo* moduleAlias = nullptr;
    // Every value replaced by an equal or unboxed one is recorded on
    // fn.replacedBy so a speculated function's state can still be named by
    // G's ids across pre-repr redundancy, repr, and post-repr cleanup
    // (PreheaderResumeFn's `current`).
    void noteReplaced(il::ValueId from, il::ValueId to) { fn.noteReplaced(from, to); }
    // The value standing for `v` now: `v`, or what it was replaced by.
    il::ValueId current(il::ValueId v) const {
        const auto& map = fn.replacedBy;
        for (size_t steps = 0; v < map.size() && map[v] != il::kNoValue && steps <= map.size(); ++steps) {
            v = map[v];
        }
        return v;
    }
};

// Jobs 1-3 in one dominator walk (value_walk.cpp): value numbering, constant
// folding and identities, test and branch folding, load elimination and
// store-to-load forwarding; then unreachable blocks go.
bool runBoundsWidening(JobContext& ctx);
// A hole guard whose element is guarded as a Number next becomes that guard
// (strengthen.cpp).
bool runGuardStrengthening(JobContext& ctx);

bool runValueWalk(JobContext& ctx);

// Deterministic pinned-Math lowering (pinned_math.cpp): rewrites provably-numeric
// `Math.{imul,abs,floor,ceil,min,max}` calls into `math.*` when `module.mathPinned`.
bool runPinnedMathLowering(JobContext& ctx);

// Once the rounds are done (part_cold.cpp): a cold arm goes on in a cold copy of the
// rest of its iteration, so the fast code is reached from fast code only.
bool runColdParting(JobContext& ctx);

// Job 4a (carry_slots.cpp): what a scope's slot holds goes round a loop in a
// parameter, not through memory.
bool runSlotCarrying(JobContext& ctx);

// Job 4 (licm.cpp): loop-invariant code motion, guards included.
bool runLoopHoisting(JobContext& ctx);
// Job 4b (masked_bounds.cpp): hoist small masked `in.bounds` checks to preheaders.
bool runMaskedBoundsHoisting(JobContext& ctx);

// Job 5 (dead_stores.cpp): stores overwritten before anything could read them.
bool runDeadStores(JobContext& ctx);

// Job 5b / 6 helper (thread_jumps.cpp): bypass join branches whose condition
// is already determined along an incoming edge.
bool runJumpThreading(JobContext& ctx);

// Job 6 (dead_code.cpp): unused instructions and block parameters, trivial
// block parameters, empty forwarding blocks, unreachable blocks.
bool runDeadCode(JobContext& ctx);

// Job 6's resume-point half (dead_code.cpp): on a generic function, with
// `removeUnnamedResumePoints`, every `resume.point` no `leave` names.
bool removeUnnamedResumePoints(JobContext& ctx);

// Canonicalizes dominated multi-case `strict.eq %x, (box.str k)` chains by
// probing `%x` once via `string.intern_probe` and dispatching on pointer identity.
bool optimizeStringCompareChains(JobContext& ctx);

}  // namespace bronze::opt::redundancy
