#pragma once

// The rules of the pass as the driver (driver.cpp) runs them. Each takes the
// function as it stands, builds the analyses it needs, edits the function and
// answers whether it changed anything. None relies on an analysis another
// built: every snapshot is rebuilt where it is used.

#include "il/il.h"
#include "opt/repr/repr.h"

namespace bronze::opt::repr {

struct PhaseContext {
    il::Module& module;
    il::Function& fn;
    ReprStats& stats;
};

// Rules 1 and 5 (fold_box.cpp): tests, unboxes, conversions and compares
// over `box` of a typed value.
bool foldBoxedUses(PhaseContext& ctx);

// Modular narrowing (modular_int32.cpp): `to.int32` over bounded integer
// `f64` Add/Sub trees computes directly in 32-bit integer arithmetic.
bool narrowModularInt32Trees(PhaseContext& ctx);

// Rule 2 (params_solve.cpp, params_apply.cpp): dynamic block parameters fed
// boxes of one type become parameters of that type.
bool unboxBlockParams(PhaseContext& ctx);

// Rule 2b (params_wrapped.cpp): f64 block parameters whose every use is
// `to.int32` become the i32 it gives.
bool wrapInt32Params(PhaseContext& ctx);

// Rule 4 (params_truthy.cpp): dynamic block parameters whose every use is a
// ToBoolean (`unbox.bool`) or an edge into another such become Bool.
bool truthyBlockParams(PhaseContext& ctx);

// Rule 3 (sink.cpp, sink_allocs.cpp): boxes and unescaped allocations copied
// to exit blocks, or boxes moved to the few blocks that use them.
bool promoteLocalEnvSlots(PhaseContext& ctx);
bool sinkBoxes(PhaseContext& ctx);
bool sinkAllocations(PhaseContext& ctx);

// Self-recursive unboxed workers (recursive_worker.cpp): clone a speculated
// self-recursive function with unboxed i32/f64 parameter (and leave-free
// return) types so recursive calls skip boxing and entry guards.
bool specializeRecursiveWorkers(il::Module& module, const RedundancyOptions& cleanup, ReprStats& stats);

}  // namespace bronze::opt::repr
