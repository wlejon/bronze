#pragma once

// THE SPECULATION STEP: the one place a profile changes code.
//
// Lowering emits every function as a GENERIC function G: complete, and it
// never speculates. For each function whose profile evidence is decisive and
// that is hot enough to matter, this step
//   1. clones G into a SPECULATED function S (opt/core cloneFunction;
//      `S.speculatedFrom` names G), keeping every value and block id;
//   2. rewrites sites of S into low-level operations behind GUARDS. A guard is
//      an ordinary `br`: its failing edge goes to a cold exit block ending in
//      `leave @G, id, state...`, and the fast code continues in a new block;
//   3. places, for every exit, a `resume.point id, state...` in G in front of
//      the generic instruction the guard stands for, so a failed guard
//      re-executes that one instruction in G and the rest of the call runs
//      generic; and a LOOP-ENTRY point at the top of every loop header of G
//      whose loop holds a guard (loopEntryResume below); and, for every
//      direct `call` of S (the call sites it speculated and lowering's own),
//      a point right AFTER the generic call, recorded as the call's
//      `resumeAfter` (il.h) for the inliner (opt/inline);
//   4. redirects entry: every creation of, reference to and direct call of G
//      in the module names S instead (S's own `leave`s keep naming G);
//   5. makes, where an assumption pays only if its miss leaves, an
//      OPTIMISTIC copy S+ entered before S, which retires to S
//      (optimistic.h); entry then names S+.
// There is no other speculation mechanism: no flags on instructions, no
// typed versions, no guarded regions. Everything S assumes it tests.
//
// What each site kind requires and emits is said in its own file
// (prop_read.cpp, prop_write.cpp, method_call.cpp, plain_call.cpp, arith.cpp,
// elem.cpp); evidence.cpp is the only reader of the profile.

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "abi/bronze_host_fast.h"
#include "il/il.h"
#include "opt/spec/profile.h"

namespace bronze::opt::speculate {

using il::BlockId;
using il::ValueId;

struct SpeculateOptions {
    // Off: nothing is speculated and the module is untouched.
    bool enabled = true;
    // A function's entries below this leave it generic unless its loops or
    // sites ran often (evidence.h); zero takes the default there.
    uint64_t minEntries = 0;
    // The suffix S's IL name gets after G's.
    const char* nameSuffix = "$spec";
    // When true and no harvest is given, speculate loop-bearing functions and
    // small single-target helpers they invoke using conservative static facts.
    bool staticFallback = false;
    // Optional cap on static fallback kernel functions (0 = default cap).
    uint32_t maxStaticKernels = 0;
    // When true under staticFallback (standalone tiered JIT), keep PropSlot
    // diamonds compact (loop/helper-only, lower slot cap) and skip redundant
    // S+ cloning so live background Tier-2/OSR compiles stay fast.
    bool compactStaticForJit = false;
    // Live in-process Tier-2 specialization: emit a single conservative S
    // copy with non-leaving ShapeHasOwn/genericArm fallbacks on property
    // sites and skip neverEntered leaves.
    bool liveTier2Conservative = false;
    // Optional precomputed callee map (harvest name -> IL function index)
    // for sliced Tier-2 modules without sourceTexts.
    const std::unordered_map<std::string, uint32_t>* precomputedCalleeByName = nullptr;
    // Optional lookup for host C++ fast-call callees (`"host:..."` harvest names).
    abi::HostFastLookupFn hostFastLookup = nullptr;
    // Asked of each function as lowered, by its index: one it refuses gets no
    // speculated copy and is compiled as code that seldom runs (il.h
    // Heat::Entered), which brass's passes leave alone. Several threads call it.
    std::function<bool(uint32_t fn)> mayOptimize;
    // Optional cooperative cancellation flag (background native cache / live Tier-2).
    const std::atomic<bool>* cancel = nullptr;
};

struct SpeculateStats {
    uint32_t functionsConsidered = 0;
    uint32_t functionsSpeculated = 0;  // an S was made
    uint32_t harvestIgnored = 0;       // 1 when the file's harvest named another build
    uint32_t harvestMatched = 0;       // 1 when the file's harvest is this build's
    uint32_t propReads = 0;
    uint32_t propReadChains = 0;       // of those, polymorphic
    uint32_t shapeSetLeads = 0;        // reads and writes testing a receiver's shape set (shape_sets.cpp)
    uint32_t shapeSetFollowers = 0;    // reads and writes a lead's set may fold
    uint32_t propSlotKeyed = 0;        // reads and writes tested by shape.has_own
    uint32_t propAbsentTests = 0;      // of them, reads with a shape.lacks arm
    uint32_t propProtoReads = 0;       // reads of a prototype's data through member cells (member_data.cpp)
    uint32_t numberSlotKeys = 0;       // keys made eligible for a double slot (number_slots.h)
    uint32_t numberSlotReads = 0;      // slot reads of double slots, Numbers by the shape
    uint32_t numberSlotStores = 0;     // slot stores into double slots, behind is.number
    uint32_t propWrites = 0;
    uint32_t propAdds = 0;
    uint32_t constructs = 0;
    uint32_t methodCalls = 0;
    uint32_t plainCalls = 0;
    uint32_t arithmetic = 0;
    uint32_t elementReads = 0;
    uint32_t elementWrites = 0;
    uint32_t arrayLengths = 0;
    uint32_t arrayPushes = 0;
    uint32_t collectionCalls = 0;      // get / has of a collection at its instance shape
    uint32_t tdzReads = 0;             // env.get.tdz of a binding fixed once initialized (tdz.cpp)
    uint32_t mathCalls = 0;
    uint32_t guards = 0;               // branches whose failing edge leaves
    uint32_t resumePoints = 0;         // placed in generic functions
    uint32_t loopEntryPoints = 0;      // of those, at a loop header's top
    uint32_t shapeCells = 0;           // cells this step added to the module
    uint32_t redirected = 0;           // references to a G (or an S) rewritten to its entry
    uint32_t optimisticCopies = 0;     // S+ copies made (optimistic.h)
    uint32_t optimisticArms = 0;       // their generic arms turned into optimistic exits
    uint32_t neverEnteredLeft = 0;     // their never-entered blocks turned into optimistic exits
    uint32_t unenteredCold = 0;        // blocks the harvested run never entered, laid out cold
};

// Runs the step over `module`. Reads every piece of evidence before it
// changes anything: the profile's keys (il/feedback_site.h) name functions and
// sites of the module as lowering left it, and inline-cache and slow-site
// indices are never renumbered (S's generic leftovers keep G's, so the two
// share their caches).
SpeculateStats speculateModule(il::Module& module, const spec::TypeProfile& profile,
                               const SpeculateOptions& options = {});

// THE RESUME POLICY: whether a `resume.point` may be placed in `block` of the
// generic function `fn`. The backend decides what it can lower, and this is
// its rule (il/resume_rules.h canResumeIn / canResumeAt): no
// coroutine body or function starting one, not the module's top level, not a
// block a handler protects nor a handler block. Every placement in this step
// asks it, so a site in such a block simply stays generic in S.
bool mayPlaceResumePoint(const il::Function& fn, BlockId block);

// THE LOOP-ENTRY RESUME a guard hoisted out of a loop of S leaves to.
//
// Contract (the redundancy pass's PreheaderResumeFn): a guard executed at the
// end of `preheader`, before the loop headed by `header` runs its first
// iteration, fails. Resumption must run G's copy of the loop from its first
// iteration with the heap as S has it there. The speculation step placed, at
// the top of G's header H (in front of its first instruction, after its
// parameters are bound), a resume point whose state is `liveBefore(G, H, 0)`:
// H's parameters that are live, and the values defined before the loop that
// the loop or anything after it needs.
//
// The state a leave from the preheader hands over is that list with each of
// H's parameters replaced by the value the PREHEADER'S JUMP passes it (the
// parameter's value on loop entry) and every other value as S has it at the
// end of the preheader (S keeps G's value ids, so the id names S's copy).
// This answers that list, in the resume point's operand order:
//   - S's header is matched to G's H by the ids of its parameters, which are
//     G's (cloneFunction keeps ids; block renumbering by later passes does not
//     touch values). A header without parameters, or whose parameters name no
//     single block of G, answers nullopt.
//   - a value of G a pass replaced in S by an equal one is named by what
//     `current` answers for it (RedundancyOptions::preheaderResume);
//   - nullopt as well when a needed value no longer exists in S, is not
//     available at the end of `preheader` (defined inside the loop, or not on
//     every path), or has a type other than G's — or when `preheader` does not
//     end in a `jump` to `header`.
// `stateInS[i]` is to be passed for the resume point's operand i.
// `optimistic` asks for the header's OPTIMISTIC point instead (the one right
// after the ordinary one, il_op.h kResumeOptimistic), which the step places
// for an optimistic copy's loops (optimistic.h); nullopt where there is none.
//
// A loop that came in through inlining (its header's parameters are fresh ids
// of the caller, naming no block of G) is answered from the caller's
// `inlinedLoopEntries` (il.h): the point is the caller's G's point after the
// call the outermost inlined frame stands for, and `exitCode` is the code the
// exit block runs first, the `resume.call`s that finish each inlined frame
// from its G's loop-entry point (opt/inline inline.h, the one rule for a
// leave of an inlined body). Its operands are values of S held to the same
// tests (an entry parameter of the header -> the preheader jump's argument,
// else `current`, available at the end of the preheader, of the type the
// named G's point gives it), and its results are ids of its own, to be
// renamed to fresh values of S in each exit block it is put in; `stateInS`
// may name them.
struct LoopEntryResume {
    uint32_t resumeId = 0;
    std::vector<ValueId> stateInS;
    std::vector<il::Instruction> exitCode;
};
std::optional<LoopEntryResume> loopEntryResume(const il::Module& module, const il::Function& S,
                                               BlockId header, BlockId preheader,
                                               const std::function<ValueId(ValueId)>& current,
                                               bool optimistic = false);

}  // namespace bronze::opt::speculate
