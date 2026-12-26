// NEVER-ENTERED BLOCKS: the blocks of G the harvested run never entered,
// which the optimistic copy S+ leaves at the top of (optimistic.h).
//
// THE SIGNAL. A build made to be harvested marks words of its slow sites
// (il/feedback_site.h, docs/type-feedback.md "Slow paths") and records which
// words its code marks at all (the ARMED bitmap: bit i set exactly when the
// image holds code that writes word i, il2mir il_lowering_types.cpp). A word
// that is armed and still zero at the end of the run is a place in the code
// that never executed. Three kinds of instruction mark a word on EVERY
// execution, before anything of theirs can branch away:
//   - a call (`call`, `call.dynamic`, `method.call`, construct): its call
//     count (kCallCountArm), one more as it starts;
//   - a named `prop.get` / `prop.set` with an inline cache (not `length`, not
//     an index key, which lower to the element and length forms): its shape
//     turn count (kShapeTurnArm), which its first execution makes one;
//   - an element access or a numeric, compare or truthiness op with a slow
//     site: every path through its lowering marks an arm word or counts its
//     slow arm (the arms evidence.h names), so all its words zero, one of them
//     armed, is an instruction that never ran.
// A block holding such an instruction that never ran was never entered,
// unless an instruction in front of it threw every time the block was
// entered: then S+ leaves where G would have thrown anyway, which is exact
// and costs a leave, bounded by S+'s retirement. Checked against the exact
// kinds on the bench scenes: no block an extended-kind instruction calls
// unentered holds a call or named access that ran. A function the run never
// entered (its entry count zero, or not counted) gives no such evidence.
//
// WHICH BLOCKS. Only those where leaving pays: the block holds an instruction
// that may call anything (il/effects.h callsUnknown), which at its join with
// the main line costs S every value and shape it had loaded; and the code the
// block dominates REJOINS code it does not dominate (an arm that ends the
// function, a throw path, joins nothing). A block another such block
// dominates goes with it. The block must admit a resume point at its top
// (speculate.h mayPlaceResumePoint, il/resume_rules.h).
//
// LAID OUT COLD (unenteredBlocks). Every block holding an instruction that
// never ran, with the blocks it dominates, is marked cold in G before the
// copies are made (driver.cpp), so in every copy: a layout hint (il.h
// Block::cold) that puts the code the run never reached after the main line,
// where it took instruction-cache lines between the hot blocks, and keeps the
// inliner out of it. A block the run did enter but this signal misses only
// loses that layout; the code it runs is the same.

#include <algorithm>
#include <optional>
#include <queue>
#include <utility>

#include "il/effects.h"
#include "il/feedback_site.h"
#include "il/resume_rules.h"
#include "opt/core/cfg.h"
#include "opt/core/loops.h"
#include "opt/core/shape_key.h"
#include "opt/core/uses.h"
#include "opt/speculate/evidence.h"

namespace bronze::opt::speculate {

namespace {

bool isCall(il::Op op) {
    return op == il::Op::Call || op == il::Op::DynamicCall || op == il::Op::MethodCall || op == il::Op::Construct;
}

bool isNamedCachedKey(const std::string& k) {
    return isNamedKey(k) && k != "length" && !k.empty() && !(k[0] >= '0' && k[0] <= '9');
}

// If `block` ends in a Branch on an equality comparison (`CmpEq`, `StrictEq`,
// `LooseEq`) with two operands, return those two operand ValueIds.
std::optional<std::pair<ValueId, ValueId>> eqOperands(const il::Function& fn, const DefUse& defs, BlockId block) {
    const auto& insts = fn.blocks[block].instructions;
    if (insts.empty()) return std::nullopt;
    const il::Instruction& term = insts.back();
    if (term.op != il::Op::Branch || term.operands.size() != 1) return std::nullopt;
    const il::Instruction* cmp = defs.defInst(fn, term.operands[0]);
    if (cmp == nullptr || cmp->operands.size() != 2) return std::nullopt;
    if (cmp->op != il::Op::CmpEq && cmp->op != il::Op::StrictEq && cmp->op != il::Op::LooseEq) {
        return std::nullopt;
    }
    return std::pair<ValueId, ValueId>{cmp->operands[0], cmp->operands[1]};
}

struct PropKey {
    ValueId recv = il::kNoValue;
    uint32_t keyIndex = 0;
    bool operator==(const PropKey&) const = default;
};

std::optional<PropKey> propKeyOf(const il::Function& fn, const DefUse& defs, ValueId v) {
    const il::Instruction* d = defs.defInst(fn, v);
    if (d == nullptr || d->op != il::Op::PropGet || d->operands.size() != 1) return std::nullopt;
    return PropKey{d->operands[0], d->keyIndex};
}

bool testsValueOrProp(const il::Function& fn, const DefUse& defs,
                      const std::optional<std::pair<ValueId, ValueId>>& ops,
                      ValueId v, const std::optional<PropKey>& pk) {
    if (!ops) return false;
    if (ops->first == v || ops->second == v) return true;
    if (!pk) return false;
    return propKeyOf(fn, defs, ops->first) == pk || propKeyOf(fn, defs, ops->second) == pk;
}

// True when `t` is part of an `elseTarget` equality-test chain inspecting the
// same discriminant `disc` (either the same ValueId with length >= 3, or fresh
// `PropGet(recv, keyIndex)` loads of the same receiver/key with length >= 2).
bool isDispatchTestFor(const il::Function& fn, const Cfg& cfg, const DefUse& defs, BlockId t, ValueId disc) {
    const std::optional<PropKey> pk = propKeyOf(fn, defs, disc);
    const uint32_t minChain = pk ? 2u : 3u;
    uint32_t chain = 1;
    BlockId cur = t;
    for (uint32_t steps = 0; steps < 64 && chain < minChain; ++steps) {
        const auto& cpreds = cfg.preds(cur);
        if (cpreds.size() != 1) break;
        const BlockId prev = cpreds[0];
        if (!testsValueOrProp(fn, defs, eqOperands(fn, defs, prev), disc, pk)) break;
        const il::Instruction& pt = fn.blocks[prev].instructions.back();
        if (pt.elseTarget.block != cur) break;
        ++chain;
        cur = prev;
    }
    cur = t;
    for (uint32_t steps = 0; steps < 64 && chain < minChain; ++steps) {
        const il::Instruction& ct = fn.blocks[cur].instructions.back();
        const BlockId next = ct.elseTarget.block;
        if (next == cur || !cfg.reachable(next)) break;
        if (!testsValueOrProp(fn, defs, eqOperands(fn, defs, next), disc, pk)) break;
        ++chain;
        cur = next;
    }
    return chain >= minChain;
}

}  // namespace

bool Evidence::neverRan(const il::Instruction& inst) const {
    if (inst.slowSite == il::Instruction::kNoSlowSite) return false;
    auto zero = [&](uint32_t index) { return slowCount(index) == 0 && harvest_->last.count(index) == 0; };
    if (isCall(inst.op) || inst.op == il::Op::IterStep) {
        return slowArmed(inst.slowSite + il::kCallCountArm) && zero(inst.slowSite + il::kCallCountArm);
    }
    if (inst.op == il::Op::PropGet || inst.op == il::Op::PropSet) {
        if (inst.keyIndex >= module_.keyConstants.size() || !isNamedCachedKey(module_.keyConstants[inst.keyIndex])) {
            return false;
        }
        return slowArmed(inst.slowSite + il::kShapeTurnArm) && zero(inst.slowSite + il::kShapeTurnArm);
    }
    if (inst.op != il::Op::ElemGet && inst.op != il::Op::ElemSet && !il::observesOperandTags(inst)) return false;
    bool armed = false;
    for (uint32_t a = 0; a < il::kSlowSiteArms; ++a) {
        if (!zero(inst.slowSite + a)) return false;
        // The slow arm counts what the inline path did not take: with no other
        // arm (an unbox), a zero is as well a site that ran and never failed.
        armed = armed || (a != 0 && slowArmed(inst.slowSite + a));
    }
    return armed;
}

std::vector<BlockId> Evidence::unusedIteratorSteps(uint32_t fnIndex, const std::vector<SitePlan>& sites) const {
    std::vector<BlockId> out;
    const il::Function& fn = module_.functions[fnIndex];
    if (harvest_ == nullptr) return out;
    std::optional<Cfg> cfg;
    for (BlockId b = 1; b < fn.blocks.size(); ++b) {
        const auto& insts = fn.blocks[b].instructions;
        if (insts.empty() || insts.front().op != il::Op::IterStep || !neverRan(insts.front())) continue;
        if (!mayPlaceResumePoint(fn, b)) continue;
        if (!cfg) cfg.emplace(fn);
        const std::optional<Edge> in = cfg->uniqueInEdge(b);
        if (!in || in->kind != EdgeKind::BranchElse) continue;
        const BlockId byIndex = fn.blocks[in->from].instructions.back().target.block;
        if (std::any_of(sites.begin(), sites.end(), [&](const SitePlan& s) { return s.block == byIndex; })) {
            out.push_back(b);
        }
    }
    return out;
}

std::vector<BlockId> Evidence::neverEnteredBlocks(uint32_t fnIndex, const std::vector<SitePlan>& sites) const {
    std::vector<BlockId> out;
    const il::Function& fn = module_.functions[fnIndex];
    if (harvest_ == nullptr || fn.entrySlowSite == il::Instruction::kNoSlowSite || !slowArmed(fn.entrySlowSite) ||
        slowCount(fn.entrySlowSite) == 0) {
        return out;
    }
    const Cfg cfg(fn);
    const DomTree dom(cfg);
    const DefUse defs(fn);
    const LoopForest loops(cfg, dom);

    // Collect unentered arm roots of multi-way equality dispatches (`switch` /
    // cascading `===` tag checks). Any block dominated by such an arm root stays
    // cold in place instead of becoming an optimistic Leave trap on unseen inputs.
    std::vector<uint8_t> isUnentered(fn.blocks.size(), 0);
    for (BlockId u : unenteredBlocks(fnIndex)) {
        if (u < isUnentered.size()) isUnentered[u] = 1;
    }
    std::vector<BlockId> dispatchArmRoots;
    auto noteArm = [&](BlockId r) {
        if (r < isUnentered.size() && isUnentered[r] &&
            std::find(dispatchArmRoots.begin(), dispatchArmRoots.end(), r) == dispatchArmRoots.end()) {
            dispatchArmRoots.push_back(r);
        }
    };
    for (BlockId t = 0; t < fn.blocks.size(); ++t) {
        if (!cfg.reachable(t)) continue;
        const auto ops = eqOperands(fn, defs, t);
        if (!ops) continue;
        ValueId disc = il::kNoValue;
        if (isDispatchTestFor(fn, cfg, defs, t, ops->first)) {
            disc = ops->first;
        } else if (ops->second != ops->first && isDispatchTestFor(fn, cfg, defs, t, ops->second)) {
            disc = ops->second;
        } else {
            continue;
        }
        const il::Instruction& term = fn.blocks[t].instructions.back();
        noteArm(term.target.block);
        const BlockId e = term.elseTarget.block;
        const std::optional<PropKey> pk = propKeyOf(fn, defs, disc);
        if (e < fn.blocks.size() && cfg.reachable(e) && !testsValueOrProp(fn, defs, eqOperands(fn, defs, e), disc, pk)) {
            noteArm(e);
            if (fn.blocks[e].instructions.size() == 1 && fn.blocks[e].instructions[0].op == il::Op::Jump) {
                noteArm(fn.blocks[e].instructions[0].target.block);
            }
        }
    }

    // Backward reachability to any planned site or loop: a `break` joining an
    // epilogue that only returns buys nothing from an optimistic Leave.
    std::vector<uint8_t> reachesValue(fn.blocks.size(), 0);
    std::queue<BlockId> work;
    for (const SitePlan& sp : sites) {
        if (sp.block < fn.blocks.size() && cfg.reachable(sp.block) && !reachesValue[sp.block]) {
            reachesValue[sp.block] = 1;
            work.push(sp.block);
        }
    }
    for (const Loop& l : loops.loops()) {
        for (BlockId lb : l.blocks) {
            if (lb < fn.blocks.size() && cfg.reachable(lb) && !reachesValue[lb]) {
                reachesValue[lb] = 1;
                work.push(lb);
            }
        }
    }
    while (!work.empty()) {
        const BlockId u = work.front();
        work.pop();
        for (BlockId pred : cfg.preds(u)) {
            if (!reachesValue[pred]) {
                reachesValue[pred] = 1;
                work.push(pred);
            }
        }
    }

    std::vector<BlockId> candidates;
    for (BlockId b = 1; b < fn.blocks.size(); ++b) {
        if (!cfg.reachable(b) || !mayPlaceResumePoint(fn, b) || !il::canResumeBefore(fn.blocks[b], 0)) continue;
        if (std::any_of(dispatchArmRoots.begin(), dispatchArmRoots.end(),
                        [&](BlockId r) { return dom.dominates(r, b); })) {
            continue;
        }
        const auto& insts = fn.blocks[b].instructions;
        const bool never = std::any_of(insts.begin(), insts.end(), [&](const il::Instruction& i) { return neverRan(i); });
        if (!never) continue;
        const bool calls = std::any_of(insts.begin(), insts.end(),
                                       [](const il::Instruction& i) { return il::effectsOf(i).callsUnknown; });
        if (!calls) continue;
        // Inside a loop, leaving dumps the rest of the loop into G until S+
        // retires; only leave an unentered in-loop branch when it actually
        // contains a call (where rejoining would drop loop-invariant facts),
        // not merely an unprofiled arithmetic/element slow-path arm.
        if (loops.innermost(b) != kNoLoop) {
            const uint64_t fnEntries = slowCount(fn.entrySlowSite);
            const uint64_t fnLoops = slowCount(fn.entrySlowSite + il::kLoopCountOffset);
            if (fnLoops >= 64 && fnLoops > fnEntries * 16) continue;
            bool hasLoopCall = false;
            for (BlockId x = 0; x < fn.blocks.size() && !hasLoopCall; ++x) {
                if (!cfg.reachable(x) || !dom.dominates(b, x) || loops.innermost(x) == kNoLoop) continue;
                const auto& xinsts = fn.blocks[x].instructions;
                hasLoopCall = std::any_of(xinsts.begin(), xinsts.end(),
                                          [](const il::Instruction& i) { return isCall(i.op); });
            }
            if (!hasLoopCall) continue;
        }
        // Rejoins: an edge from the code b dominates to code it does not that
        // actually reaches downstream planned sites or a loop.
        bool rejoins = false;
        for (BlockId x = 0; x < fn.blocks.size() && !rejoins; ++x) {
            if (!cfg.reachable(x) || !dom.dominates(b, x)) continue;
            for (BlockId y : cfg.succs(x)) {
                if (!dom.dominates(b, y) && reachesValue[y]) {
                    rejoins = true;
                    break;
                }
            }
        }
        if (rejoins) candidates.push_back(b);
    }
    for (BlockId b : candidates) {
        const bool inner = std::any_of(candidates.begin(), candidates.end(),
                                       [&](BlockId a) { return a != b && dom.dominates(a, b); });
        if (!inner) out.push_back(b);
    }
    return out;
}

std::vector<BlockId> Evidence::unenteredBlocks(uint32_t fnIndex) const {
    std::vector<BlockId> out;
    const il::Function& fn = module_.functions[fnIndex];
    if (harvest_ == nullptr || fn.entrySlowSite == il::Instruction::kNoSlowSite || !slowArmed(fn.entrySlowSite) ||
        slowCount(fn.entrySlowSite) == 0) {
        return out;
    }
    const Cfg cfg(fn);
    std::vector<BlockId> seeds;
    for (BlockId b = 1; b < fn.blocks.size(); ++b) {
        if (!cfg.reachable(b)) continue;
        const auto& insts = fn.blocks[b].instructions;
        if (std::any_of(insts.begin(), insts.end(), [&](const il::Instruction& i) { return neverRan(i); })) {
            seeds.push_back(b);
        }
    }
    if (seeds.empty()) return out;
    // A block only a never-entered block leads to was never entered either.
    const DomTree dom(cfg);
    for (BlockId b = 1; b < fn.blocks.size(); ++b) {
        if (!cfg.reachable(b)) continue;
        if (std::any_of(seeds.begin(), seeds.end(), [&](BlockId s) { return dom.dominates(s, b); })) out.push_back(b);
    }
    return out;
}

}  // namespace bronze::opt::speculate
