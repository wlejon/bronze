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
    // Every value a job replaced by an equal one (a trivial block parameter,
    // a numbered duplicate), by id: kNoValue where none. Kept for the whole
    // run so a speculated function's state can still be named by the ids G
    // has (PreheaderResumeFn's `current`).
    std::vector<il::ValueId> replacedBy;

    void noteReplaced(il::ValueId from, il::ValueId to) {
        if (from == to) return;
        if (replacedBy.size() <= from) replacedBy.resize(from + 1, il::kNoValue);
        replacedBy[from] = to;
    }
    // The value standing for `v` now: `v`, or what it was replaced by.
    il::ValueId current(il::ValueId v) const {
        for (size_t steps = 0; v < replacedBy.size() && replacedBy[v] != il::kNoValue && steps <= replacedBy.size(); ++steps) {
            v = replacedBy[v];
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
