// THE DRIVER: decides per function, clones, rewrites, places resume points,
// registers shape cells and redirects entry (speculate.h has the overview).
//
// Order matters, and is:
//   1. Read ALL evidence, for every function, on the module exactly as
//      lowering left it. The profile's keys hash each function's IL with the
//      callees it names (il/feedback_site.h functionIlHash), and the harvest's
//      identity is a digest of the IC layout: one resume point inserted, one
//      call redirected, and a key computed afterwards names nothing.
//   2. Fix every S's index before any rewrite, so a site that calls f can
//      name f's speculated entry whichever order the functions go in.
//   3. Per function: clone G into S, give S's lowered direct calls their
//      after-call points (markLoweredDirectCalls), rewrite S's sites last to
//      first in each block (a split at one site never moves another still to
//      come), place the loop-entry points. Then the same on a copy of G with
//      the optimistic rewrites (optimistic.h), never-entered blocks turned
//      into exits; it becomes S+ when it made an optimistic exit, appended
//      after the S copies, and is dropped otherwise. Then write G's resume
//      points (S's and S+'s together: they share a location's ordinary point).
//   4. Redirect entry over the whole module: to S+ where there is one (from G
//      and from S), else to S.

#include <algorithm>
#include <map>
#include <memory>

#include "il/resume_rules.h"
#include "opt/core/clone.h"
#include "opt/speculate/evidence.h"
#include "opt/speculate/optimistic.h"
#include "opt/speculate/policy.h"
#include "opt/speculate/sites.h"
#include "support/parallel.h"

namespace bronze::opt::speculate {

namespace {

void rewriteSite(RewriteContext& ctx, const SitePlan& site) {
    switch (site.kind) {
        case SiteKind::PropRead: rewritePropRead(ctx, site); return;
        case SiteKind::PropWrite: rewritePropWrite(ctx, site); return;
        case SiteKind::PropAdd: rewritePropAdd(ctx, site); return;
        case SiteKind::PropSlotRead:
        case SiteKind::PropSlotWrite: rewritePropSlot(ctx, site); return;
        case SiteKind::Construct: rewriteConstruct(ctx, site); return;
        case SiteKind::MethodSlot:
        case SiteKind::MethodProto: rewriteMethodCall(ctx, site); return;
        case SiteKind::Call: rewritePlainCall(ctx, site); return;
        case SiteKind::Arith: rewriteArith(ctx, site); return;
        case SiteKind::ElemRead:
        case SiteKind::ElemWrite: rewriteElem(ctx, site); return;
        case SiteKind::ArrayLength: rewriteArrayLength(ctx, site); return;
        case SiteKind::TypedLength: rewriteTypedLength(ctx, site); return;
        case SiteKind::StringLength: rewriteStringLength(ctx, site); return;
        case SiteKind::MathCall: rewriteMathCall(ctx, site); return;
        case SiteKind::AtomicsCall: rewriteAtomicsCall(ctx, site); return;
        case SiteKind::MemberMethod:
        case SiteKind::MemberGet:
        case SiteKind::MemberSet:
        case SiteKind::MemberAbsent: rewriteMember(ctx, site); return;
        case SiteKind::MemberData: rewriteMemberData(ctx, site); return;
        case SiteKind::TdzRead: rewriteTdzRead(ctx, site); return;
        case SiteKind::ArrayPush: rewriteArrayPush(ctx, site); return;
        case SiteKind::ArrayPop: rewriteArrayPop(ctx, site); return;
        case SiteKind::CollectionCall: rewriteCollectionCall(ctx, site); return;
    }
}

// LOWERED DIRECT CALLS of S (lowering's own `call @f` to a declaration that is
// never rebound) get the same resume point after them that a call the
// rewrites make gets (direct_call.cpp): the point in G in front of the
// instruction after the call, recorded as the call's `resumeAfter`, so the
// inliner can take these too when f has guards of its own. Done on S as
// cloned, before any rewrite, while S's (block, index) are still G's; the
// field then travels with the instruction through every split. A point no
// inlined exit ends up naming is deleted by the redundancy pass with the
// other unnamed ones. Calls of declarations (runtime helpers, natives) and
// calls in blocks no point may go in are left without one.
void markLoweredDirectCalls(RewriteContext& ctx) {
    for (BlockId b = 0; b < ctx.speculated.blocks.size(); ++b) {
        if (!mayPlaceResumePoint(ctx.generic, b)) continue;
        std::vector<il::Instruction>& insts = ctx.speculated.blocks[b].instructions;
        for (uint32_t i = 0; i + 1 < insts.size(); ++i) {
            il::Instruction& inst = insts[i];
            if (inst.op != il::Op::Call || inst.resumeAfter != il::Instruction::kNoResumeAfter) continue;
            if (!il::canResumeBefore(ctx.generic.blocks[b], i + 1)) continue;
            if (inst.calleeIndex >= ctx.module.functions.size()) continue;
            const il::Function& callee = ctx.module.functions[inst.calleeIndex];
            if (callee.isExternal || callee.blocks.empty() || callee.isCoroutineBody()) continue;
            inst.resumeAfter = ctx.resume.at(b, i + 1);
        }
    }
}

// Sites in the order they are rewritten: block by block, last to first.
std::vector<SitePlan> rewriteOrder(std::vector<SitePlan> sites) {
    std::sort(sites.begin(), sites.end(), [](const SitePlan& a, const SitePlan& b) {
        if (a.block != b.block) return a.block < b.block;
        return a.index > b.index;
    });
    return sites;
}

}  // namespace

SpeculateStats speculateModule(il::Module& module, const spec::TypeProfile& profile,
                               const SpeculateOptions& options) {
    SpeculateStats stats;
    if (!options.enabled) return stats;
    const auto cancelled = [&] { return options.cancel && options.cancel->load(std::memory_order_acquire); };
    if (cancelled()) return stats;

    // 1. Evidence, on the untouched module.
    const auto lowered = static_cast<uint32_t>(module.functions.size());
    std::vector<FunctionPlan> plans;
    std::vector<std::vector<BlockId>> unentered(lowered);
    {
        const Evidence evidence(module, profile, options, stats);
        // The keys the spelled harvest assumed eligible, registered at init.
        if (!options.liveTier2Conservative) {
            module.numberSlotKeys.clear();
            for (const std::string& key : evidence.numberKeys()) {
                const auto at = std::find(module.keyConstants.begin(), module.keyConstants.end(), key);
                module.numberSlotKeys.push_back(static_cast<uint32_t>(at - module.keyConstants.begin()));
            }
            stats.numberSlotKeys = static_cast<uint32_t>(module.numberSlotKeys.size());
        }
        for (uint32_t f = 0; f < lowered; ++f) {
            il::Function& fn = module.functions[f];
            fn.heat = evidence.heat(f, fn.harvestEntries);
            if (options.mayOptimize && !options.mayOptimize(f)) fn.heat = il::Function::Heat::Entered;
        }
        std::vector<std::optional<FunctionPlan>> rawPlans(lowered);
        stats.functionsConsidered += lowered;
        auto planOne = [&](size_t f) {
            if (cancelled()) return;
            const auto fi = static_cast<uint32_t>(f);
            if (options.mayOptimize && !options.mayOptimize(fi)) return;
            std::optional<FunctionPlan> plan = evidence.plan(fi);
            if (plan && !plan->sites.empty()) {
                if (!plan->fromStaticFallback) plan->unusedSteps = evidence.unusedIteratorSteps(fi, plan->sites);
                if (!plan->fromStaticFallback && !options.liveTier2Conservative) {
                    plan->neverEntered = evidence.neverEnteredBlocks(fi, plan->sites);
                }
                rawPlans[f] = std::move(plan);
            }
            unentered[f] = evidence.unenteredBlocks(fi);
        };
        if (lowered >= 64) {
            std::vector<size_t> order(lowered);
            for (size_t f = 0; f < lowered; ++f) order[f] = f;
            parallelForEach(order, threadsForWork(0, lowered, lowered, 64), planOne);
        } else {
            for (size_t f = 0; f < lowered; ++f) planOne(f);
        }
        for (uint32_t f = 0; f < lowered; ++f) {
            if (rawPlans[f]) plans.push_back(std::move(*rawPlans[f]));
        }
    }
    for (uint32_t f = 0; f < lowered; ++f) {
        for (BlockId b : unentered[f]) {
            il::Block& block = module.functions[f].blocks[b];
            if (!block.cold) ++stats.unenteredCold;
            block.cold = true;
        }
    }
    if (cancelled() || plans.empty()) return stats;

    // 1b. Outline any planned entry-point function into a non-entry `.body`
    // helper so it can hold resume points and get speculated copies S / S+
    // while `main` stays a thin Void entry stub calling it (redirected in
    // step 4 to S+ or S).
    for (FunctionPlan& plan : plans) {
        const uint32_t m = plan.function;
        if (!module.functions[m].isEntryPoint) continue;
        const uint32_t bodyIdx = static_cast<uint32_t>(module.functions.size());
        il::Function body = std::move(module.functions[m]);

        il::Function stub;
        stub.name = body.name;
        stub.displayName = body.displayName;
        stub.isExported = body.isExported;
        stub.isEntryPoint = true;
        stub.isStrict = body.isStrict;
        stub.returnType = il::Type::Void;
        stub.descFlags = body.descFlags;
        stub.sourceFile = body.sourceFile;
        stub.sourceBegin = body.sourceBegin;
        stub.sourceEnd = body.sourceEnd;
        stub.entrySlowSite = il::Instruction::kNoSlowSite;
        stub.valueCount = 0;

        il::Block entryBlock;
        entryBlock.id = 0;
        il::Instruction call;
        call.op = il::Op::Call;
        call.type = il::Type::Void;
        call.result = il::kNoValue;
        call.calleeIndex = bodyIdx;
        entryBlock.instructions.push_back(std::move(call));
        il::Instruction ret;
        ret.op = il::Op::Ret;
        ret.type = il::Type::Void;
        entryBlock.instructions.push_back(std::move(ret));
        stub.blocks.push_back(std::move(entryBlock));

        body.name = stub.name + ".body";
        body.isEntryPoint = false;
        body.isExported = false;

        module.functions[m] = std::move(stub);
        module.functions.push_back(std::move(body));
        plan.function = bodyIdx;
    }

    // 2. Every S: cloned in plan order after the lowered functions, all of
    // them before any is rewritten. A rewrite appends the host imports it
    // interns (host_fast_call.cpp) to the module, so an S cloned after an
    // earlier one's rewrite would not land at the index the other rewrites
    // direct its calls to.
    EntryMap entries(module.functions.size());
    for (const FunctionPlan& plan : plans) {
        const uint32_t g = plan.function;
        entries.setSpeculated(g, cloneFunction(module, g, module.functions[g].name + options.nameSuffix));
    }

    // 3. Rewrite, one function at a time. Each S+ is appended after every S
    // (step 2 fixed those indices).
    ShapeCells cells(module);
    std::vector<il::Function> kept;              // the S+ copies, appended after the loop
    std::map<uint32_t, uint32_t> optimisticOf;  // S -> S+
    for (const FunctionPlan& plan : plans) {
        if (cancelled()) return stats;
        const uint32_t g = plan.function;
        const uint32_t s = entries.entryOf(g);
        il::Function& speculated = module.functions[s];
        il::Function& generic = module.functions[g];
        speculated.speculatedFrom = g;
        if (plan.fromStaticFallback) speculated.heat = il::Function::Heat::Unknown;

        auto staticWorthOptimistic = [&]() -> bool {
            if (options.compactStaticForJit || options.liveTier2Conservative) return false;
            uint32_t cleanSlots = 0;
            uint32_t openMembers = 0;
            for (const SitePlan& sp : plan.sites) {
                if ((sp.kind == SiteKind::PropSlotRead || sp.kind == SiteKind::PropSlotWrite) &&
                    sp.cleanSlotOnly && !sp.absent &&
                    (sp.kind == SiteKind::PropSlotWrite ? sp.shapes.size() == 1 : sp.shapes.size() <= 2)) {
                    ++cleanSlots;
                } else if ((sp.kind == SiteKind::MemberMethod || sp.kind == SiteKind::MemberGet ||
                            sp.kind == SiteKind::MemberSet) &&
                           sp.calleesOpen) {
                    ++openMembers;
                }
            }
            if (cleanSlots == 0 && openMembers == 0) return false;
            uint32_t genericInsts = 0;
            for (const il::Block& blk : generic.blocks) {
                genericInsts += static_cast<uint32_t>(blk.instructions.size());
            }
            // Single-clean-slot optimistic copies are for small accessors; large
            // functions with only one clean slot (or huge cold functions) pay
            // full S+ / twin codegen cost for little gain in static AOT.
            if (cleanSlots == 1 && openMembers == 0) {
                return generic.blocks.size() <= 4 && genericInsts <= 40;
            }
            if (genericInsts > 400) return false;
            return cleanSlots >= 2 || (plan.sites.size() >= 4 && openMembers >= 1);
        };
        const bool buildOptimistic =
            !options.liveTier2Conservative && (!plan.fromStaticFallback || staticWorthOptimistic()) &&
            !(options.compactStaticForJit && profile.harvest() == nullptr);
        ResumePoints resume(generic);
        RewriteContext ctx{module, g, s, generic, speculated, resume, cells, entries, valueTypes(speculated),
                           stats};
        ctx.hasOptimisticTwin = buildOptimistic || options.liveTier2Conservative;
        ctx.hasOptimisticCopy = buildOptimistic;
        markLoweredDirectCalls(ctx);
        for (const SitePlan& site : rewriteOrder(plan.sites)) rewriteSite(ctx, site);
        for (BlockId b : plan.unusedSteps) leaveAt(ctx, b, false);
        stats.loopEntryPoints += placeLoopEntries(ctx, plan.sites);

        // S+: G again, rewritten optimistically, kept when that made an
        // optimistic exit (optimistic.h). Skipped under compactStaticForJit
        // (standalone tiered JIT with no harvest) so live background compiles
        // avoid cloning and compiling duplicate S+ bodies.
        if (buildOptimistic) {
            il::Function optimistic = generic;
            optimistic.name = module.functions[g].name + kOptimisticSuffix;
            optimistic.isExported = false;
            optimistic.isEntryPoint = false;
            optimistic.speculatedFrom = g;
            RewriteContext octx{module, g, s, generic, optimistic, resume, cells, entries, valueTypes(optimistic),
                                stats};
            octx.optimistic = true;
            markLoweredDirectCalls(octx);
            const std::vector<SitePlan> sites = sitesOutsideLeftCode(generic, plan);
            for (const SitePlan& site : rewriteOrder(sites)) rewriteSite(octx, site);
            for (BlockId b : plan.unusedSteps) leaveAt(octx, b, false);
            stats.loopEntryPoints += placeLoopEntries(octx, sites, plan.neverEntered);
            const uint32_t arms = octx.optimisticExits;
            const uint32_t left = leaveNeverEntered(octx, plan.neverEntered);
            if (octx.optimisticExits != 0) {
                optimistic.fallback = s;
                kept.push_back(std::move(optimistic));
                ++stats.optimisticCopies;
                stats.optimisticArms += arms;
                stats.neverEnteredLeft += left;
            }
        }

        stats.resumePoints += static_cast<uint32_t>(resume.size());
        resume.insertInto(generic);
        ++stats.functionsSpeculated;
    }
    stats.shapeCells = cells.added();
    for (il::Function& plus : kept) {
        const uint32_t sIndex = plus.fallback;
        module.functions.push_back(std::move(plus));
        optimisticOf[sIndex] = static_cast<uint32_t>(module.functions.size() - 1);
    }

    // 4. Entry goes to S+, or S.
    std::vector<uint32_t> entry(module.functions.size());
    for (uint32_t f = 0; f < entry.size(); ++f) entry[f] = entries.entryOf(f);
    for (const auto& [sIndex, plus] : optimisticOf) {
        entry[sIndex] = plus;
        entry[module.functions[sIndex].speculatedFrom] = plus;
    }
    stats.redirected = redirectFunctionReferences(module, entry);
    return stats;
}

}  // namespace bronze::opt::speculate
