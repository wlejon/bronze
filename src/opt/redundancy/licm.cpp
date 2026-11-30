// Job 4: LOOP-INVARIANT CODE MOTION.
//
// Loops are taken innermost first, each with a preheader (cfg_edit.h
// ensurePreheader). Within a loop, its own blocks (not those of a loop nested
// in it, whose invariants were hoisted when it was done) are scanned in
// reverse postorder, header first, and each instruction is HOISTED — moved to
// the end of the preheader, before its jump to the header — when:
//   - it has a result, writes nothing, calls nothing unknown, cannot throw,
//     allocates nothing, has no observable order and is no barrier: running
//     it once before the loop, or on an iteration where it would not have
//     run, changes nothing but where its result is computed;
//   - every operand is invariant: defined outside the loop or already
//     hoisted;
//   - if it READS memory, nothing the loop body writes kills that read
//     (location.h, the one rule, over the union of the body's writes): its
//     value is the same on every iteration;
//   - if it is GUARDED, the licence it holds where it stands (licence.h) also
//     holds, identically, at the preheader's end — counting the guards
//     hoisted before it — and the loop writes nothing the licence depends on.
// Throwing instructions never move: a throw before the loop where the loop
// would have thrown later (or never) is a different program.
//
// GUARDS. A `br cond, fast, exit` whose exit block ends in `leave` is a guard.
// It is hoisted when its condition is invariant (after the hoisting above),
// its block dominates every latch (it runs on every iteration that goes
// round, so hoisting it makes no loop leave that would not have), and the
// speculation step names a resume point for the loop's entry
// (RedundancyOptions::preheaderResume). The preheader's jump then becomes
//     br cond, cont, exit'      (arms in the guard's own orientation)
// with `cont` the new end of the preheader chain (jumping to the header) and
// `exit'` a fresh cold block ending in `leave` to that resume point, after
// the cache fills of the guard's own exit (isCacheFill; a guard whose fills
// read a value of the loop stays). The
// guard in the loop stays as it was: its condition is now a value fact on
// entry to the loop, which the next value walk (job 2) folds, deleting the
// in-loop exit. Hoisting a guard executes its test before work the first
// iteration did ahead of it; that is sound because the test reads only
// invariant values, so it fails before the loop exactly when it would have
// failed on the first iteration, and G then re-runs the loop from its entry.
// WITHOUT a resume point at the loop's entry the guard stays in the loop and
// is tested on every iteration: its facts reach the header only from outside,
// never round the back edge.
//
// Nothing moves out of a loop that holds a barrier (a resume point of G): a
// value computed before the loop and used after the point would have to be
// in the point's state, and it is not. Resume points themselves never move.

#include <algorithm>
#include <cassert>
#include <cmath>
#include <optional>
#include <vector>

#include "il/effects.h"
#include "opt/core/cfg.h"
#include "opt/core/cfg_edit.h"
#include "opt/core/edge_facts.h"
#include "opt/core/fact_env.h"
#include "opt/core/loops.h"
#include "opt/core/uses.h"
#include "opt/redundancy/jobs.h"
#include "opt/redundancy/licence.h"
#include "opt/redundancy/location.h"

namespace bronze::opt::redundancy {

namespace {

using il::Op;

// The snapshots one loop's planning reads. Rebuilt for every loop: applying a
// plan moves instructions and adds blocks.
struct Analyses {
    explicit Analyses(const il::Function& fn, const ModuleAliasInfo* ma = nullptr) : cfg(fn), dom(cfg), loops(cfg, dom), defs(fn), alias(fn, &dom, ma) {}

    Cfg cfg;
    DomTree dom;
    LoopForest loops;
    DefUse defs;
    AliasInfo alias;
};

// One step of a loop's plan, applied in order at the end of the preheader
// chain.
struct Step {
    enum class Kind : uint8_t { Move, Guard, ParamGuard };
    enum class WarmFill : uint8_t { None, MemberCell, ProtoCell };
    Kind kind = Kind::Move;
    // The instruction to move (Move), or the guard's block (Guard), as the
    // plan's snapshot numbers them.
    BlockId block = kNoBlock;
    uint32_t index = 0;
    // Guard / ParamGuard.
    ValueId cond = kNoValue;
    bool exitOnTrue = false;
    LeaveTarget target;
    // The cache fills the guard's own exit made before leaving, copied to the
    // hoisted exit (cacheFills).
    std::vector<il::Instruction> fills;
    WarmFill warmKind = WarmFill::None;
    int32_t warmCell = 0;
    ValueId warmShape = kNoValue;
    // ParamGuard only: loop header parameter index, loop-entry argument, and
    // whether to guard `is.i32` / unbox to i32 vs `is.number` / unbox to f64.
    uint32_t paramIndex = 0;
    ValueId initValue = kNoValue;
    bool wantI32 = false;
};

bool isInt32Double(double d) {
    return std::isfinite(d) && (d != 0.0 || !std::signbit(d)) && d >= -2147483648.0 && d <= 2147483647.0 &&
           static_cast<double>(static_cast<int32_t>(d)) == d;
}

// What the facts say inside one loop and at its preheader's end.
struct LoopFacts {
    std::vector<std::optional<Licence>> licences;  // by the guarded instruction's result
    std::vector<Fact> atPreheaderEnd;
};

bool endsInLeave(const il::Block& block) {
    return !block.instructions.empty() && block.instructions.back().op == Op::Leave;
}

// The CACHE FILLS of a guard's exit: `proto.publish` and `member.publish`,
// which ask the runtime to fill the cell the guard tested (il_op.h) and run
// no user code. Without them the cell is never filled and the guard fails
// for good, so a hoisted guard's exit makes them too.
bool isCacheFill(Op op) { return op == Op::ProtoPublish || op == Op::MemberPublish; }

// Gives every loop a preheader where one can be made. Each new block changes
// the CFG, so the loops are found afresh after each.
void ensurePreheaders(il::Function& fn) {
    const size_t bound = fn.blocks.size() + 1;
    for (size_t round = 0; round < bound; ++round) {
        const Cfg cfg(fn);
        const DomTree dom(cfg);
        const LoopForest loops(cfg, dom);
        bool made = false;
        for (uint32_t i = 0; i < loops.loops().size() && !made; ++i) {
            if (loops.preheader(cfg, i) != kNoBlock) continue;
            made = ensurePreheader(fn, cfg, loops, i) != kNoBlock;
        }
        if (!made) return;
    }
}

LoopFacts gatherFacts(const il::Module& module, const il::Function& fn, const Analyses& a, const Loop& loop,
                      BlockId preheader) {
    LoopFacts out;
    out.licences.resize(fn.valueCount);
    FactEnv env;
    walkWithFacts(fn, a.cfg, a.dom, a.defs, env, [&](BlockId b, FactEnv& facts) {
        const bool inLoop = loop.contains(b);
        for (const il::Instruction& inst : fn.blocks[b].instructions) {
            if (inLoop && inst.result != kNoValue && inst.result < out.licences.size() &&
                il::effectsOf(inst).guarded) {
                out.licences[inst.result] = licenceAt(module, fn, a.defs, inst, facts);
            }
            facts.stepOver(inst);
        }
        if (b == preheader) out.atPreheaderEnd = facts.live();
    });
    return out;
}

bool loopHasBarrier(const il::Function& fn, const Loop& loop) {
    for (BlockId b : loop.blocks) {
        for (const il::Instruction& inst : fn.blocks[b].instructions) {
            if (il::effectsOf(inst).barrier) return true;
        }
    }
    return false;
}

class LoopPlanner {
public:
    LoopPlanner(JobContext& ctx, const Analyses& a, uint32_t loopIndex, BlockId preheader, LoopFacts facts)
        : ctx_(ctx),
          fn_(ctx.fn),
          a_(a),
          loopIndex_(loopIndex),
          loop_(a.loops.loop(loopIndex)),
          preheader_(preheader),
          facts_(std::move(facts)),
          hoisted_(ctx.fn.valueCount, 0) {
        for (BlockId b : loop_.blocks) loopWrites_.addAll(blockWrites(b));
        preheaderFacts_.push();
        preheaderFacts_.addAll(facts_.atPreheaderEnd);
    }

    std::vector<Step> plan();

private:
    WriteSet blockWrites(BlockId b) const;
    bool invariant(ValueId v) const;
    bool canHoist(BlockId b, size_t instIdx, const il::Instruction& inst);
    bool canHoistMonotonicDenseGuard(BlockId b, size_t instIdx, const il::Instruction& inst);
    bool dominatesLatches(BlockId b) const;
    std::optional<Step> guardStep(BlockId b);
    bool latchMatches(ValueId v, ValueId paramId, bool wantI32) const;
    bool isProvablyNonNumber(ValueId v) const;
    void planParamGuards(std::vector<Step>& steps);
    const std::optional<LeaveTarget>& resumeTarget(bool optimistic);

    JobContext& ctx_;
    il::Function& fn_;
    const Analyses& a_;
    uint32_t loopIndex_;
    const Loop& loop_;
    BlockId preheader_;
    LoopFacts facts_;
    // The facts at the end of the preheader chain as the plan grows it: the
    // preheader's own, then each hoisted guard's fast edge.
    FactEnv preheaderFacts_;
    WriteSet loopWrites_;
    std::vector<uint8_t> hoisted_;
    // The speculation step's answer for this loop, asked once per exit kind
    // (ordinary, optimistic).
    bool resumeAsked_[2] = {false, false};
    std::optional<LeaveTarget> resume_[2];
};

WriteSet LoopPlanner::blockWrites(BlockId b) const {
    WriteSet out;
    for (const il::Instruction& inst : fn_.blocks[b].instructions) out.add(writeOf(inst, il::effectsOf(inst)));
    return out;
}

bool LoopPlanner::invariant(ValueId v) const {
    const DefSite& d = a_.defs.def(v);
    switch (d.kind) {
        case DefSite::Kind::Param:
            return true;
        case DefSite::Kind::BlockParam:
            return !loop_.contains(d.block);
        case DefSite::Kind::Instruction:
            return !loop_.contains(d.block) || (v < hoisted_.size() && hoisted_[v]);
        case DefSite::Kind::None:
            return false;
    }
    return false;
}

bool LoopPlanner::canHoistMonotonicDenseGuard(BlockId b, size_t instIdx, const il::Instruction& inst) {
    if (inst.op != Op::IsDenseArray || inst.operands.size() != 1) return false;
    Access shrinkRead = readOf(inst, il::effectsOf(inst));
    shrinkRead.locs = (inst.immI32 & il::kDenseNumbers) != 0
                          ? (il::Loc::Shapes | il::Loc::ArrayShrink | il::Loc::ElemKinds)
                          : (il::Loc::Shapes | il::Loc::ArrayShrink);
    if (loopWrites_.kills(shrinkRead, a_.alias)) return false;
    const auto& uses = a_.defs.uses(inst.result);
    if (uses.size() != 1) return false;
    const UseSite& u = uses[0];
    const auto& insts = fn_.blocks[b].instructions;
    if (u.kind != UseSite::Kind::Operand || u.block != b || u.inst + 1 != insts.size()) return false;
    const il::Instruction& term = insts.back();
    if (term.op != Op::Branch || term.operands.size() != 1 || term.operands[0] != inst.result) return false;
    const BlockId thenBlock = term.target.block;
    const BlockId elseBlock = term.elseTarget.block;
    if (thenBlock == elseBlock || endsInLeave(fn_.blocks[thenBlock]) || !endsInLeave(fn_.blocks[elseBlock])) {
        return false;
    }
    if (!dominatesLatches(b)) return false;
    for (const il::Instruction& ei : fn_.blocks[elseBlock].instructions) {
        if (!isCacheFill(ei.op)) continue;
        for (ValueId v : ei.operands) {
            if (!invariant(v)) return false;
        }
    }
    const bool optimistic = fn_.blocks[elseBlock].instructions.back().keyIndex == il::kResumeOptimistic;
    if (!resumeTarget(optimistic)) return false;

    const ValueId arr = inst.operands[0];
    const FactEnv* shapeFacts = loopWrites_.allLocs().has(il::Loc::Shapes) ? nullptr : &preheaderFacts_;
    for (BlockId lb : loop_.blocks) {
        const auto& lInsts = fn_.blocks[lb].instructions;
        for (size_t j = 0; j < lInsts.size(); ++j) {
            const il::Effects we = il::effectsOf(lInsts[j]);
            if (!we.writes.has(il::Loc::ArrayLen)) continue;
            const Access w = writeOf(lInsts[j], we);
            if (w.where.place == Place::Array && !a_.alias.mayAlias(arr, w.where.base, shapeFacts)) continue;
            if (lb == b ? j <= instIdx : !a_.dom.dominates(b, lb)) return false;
        }
    }
    return true;
}

bool LoopPlanner::canHoist(BlockId b, size_t instIdx, const il::Instruction& inst) {
    if (inst.result == kNoValue || inst.result >= hoisted_.size() || il::isTerminator(inst.op)) return false;
    const il::Effects e = il::effectsOf(inst);
    if (!e.writes.empty() || e.callsUnknown || e.throws || e.allocates || e.observableOrder || e.barrier) {
        return false;
    }
    for (ValueId v : inst.operands) {
        if (!invariant(v)) return false;
    }
    if (e.guarded) {
        const std::optional<Licence>& licence = facts_.licences[inst.result];
        if (!licence || !licenceHolds(*licence, preheaderFacts_)) return false;
        if (licence->dependsOn.intersects(loopWrites_.allLocs())) return false;
    }
    const FactEnv* shapeFacts = loopWrites_.allLocs().has(il::Loc::Shapes) ? nullptr : &preheaderFacts_;
    if (!e.reads.empty() && loopWrites_.kills(readOf(inst, e), a_.alias, shapeFacts)) {
        return canHoistMonotonicDenseGuard(b, instIdx, inst);
    }
    return true;
}

bool LoopPlanner::dominatesLatches(BlockId b) const {
    for (BlockId latch : loop_.latches) {
        if (!a_.dom.dominates(b, latch)) return false;
    }
    return true;
}

const std::optional<LeaveTarget>& LoopPlanner::resumeTarget(bool optimistic) {
    const int k = optimistic ? 1 : 0;
    if (!resumeAsked_[k]) {
        resumeAsked_[k] = true;
        if (fn_.isSpeculated() && ctx_.options.preheaderResume) {
            resume_[k] = ctx_.options.preheaderResume(fn_, loop_.header, preheader_,
                                                      [this](ValueId v) { return ctx_.current(v); }, optimistic);
            if (resume_[k] && !resume_[k]->buildState) resume_[k].reset();
        }
    }
    return resume_[k];
}

std::optional<Step> LoopPlanner::guardStep(BlockId b) {
    const il::Instruction& term = fn_.blocks[b].instructions.back();
    if (term.op != Op::Branch || term.operands.empty()) return std::nullopt;
    const BlockId thenBlock = term.target.block;
    const BlockId elseBlock = term.elseTarget.block;
    if (thenBlock == elseBlock) return std::nullopt;
    const bool thenExits = endsInLeave(fn_.blocks[thenBlock]);
    const bool elseExits = endsInLeave(fn_.blocks[elseBlock]);
    bool exitOnTrue = false;
    bool fromLeaveExit = false;
    if (thenExits != elseExits) {
        exitOnTrue = thenExits;
        fromLeaveExit = true;
    } else if (!fn_.blocks[b].cold && loop_.contains(thenBlock) && loop_.contains(elseBlock)) {
        const bool thenCold = fn_.blocks[thenBlock].cold;
        const bool elseCold = fn_.blocks[elseBlock].cold;
        if (thenCold == elseCold) return std::nullopt;
        exitOnTrue = thenCold;
    } else {
        return std::nullopt;
    }
    const ValueId cond = term.operands[0];
    if (!invariant(cond) || !dominatesLatches(b)) return std::nullopt;
    std::vector<il::Instruction> fills;
    bool optimistic = false;
    if (fromLeaveExit) {
        const il::Block& exitBlock = fn_.blocks[exitOnTrue ? thenBlock : elseBlock];
        // The exit's cache fills go with the guard, so their operands must be
        // there at the preheader's end too.
        for (const il::Instruction& inst : exitBlock.instructions) {
            if (!isCacheFill(inst.op)) continue;
            for (ValueId v : inst.operands) {
                if (!invariant(v)) return std::nullopt;
            }
            fills.push_back(inst);
        }
        optimistic = exitBlock.instructions.back().keyIndex == il::kResumeOptimistic;
    }
    const std::optional<LeaveTarget>& target = resumeTarget(optimistic);
    if (!target) return std::nullopt;

    // From here on the preheader chain is past this guard: its fast edge's
    // facts hold there. They were derived at the guard's own block, about
    // invariant values whose tests move with them.
    const EdgeFacts edge = branchFacts(fn_, a_.defs, b);
    preheaderFacts_.addAll(exitOnTrue ? edge.onFalse : edge.onTrue);

    Step step;
    step.kind = Step::Kind::Guard;
    step.block = b;
    step.cond = cond;
    step.exitOnTrue = exitOnTrue;
    step.target = *target;
    step.fills = std::move(fills);
    if (fromLeaveExit && !step.fills.empty() && !step.exitOnTrue) {
        if (const il::Instruction* cd = a_.defs.defInst(fn_, cond)) {
            if (cd->op == Op::ProtoCell) {
                step.warmKind = Step::WarmFill::ProtoCell;
                step.warmCell = cd->immI32;
            } else if (cd->op == Op::PtrEq && cd->operands.size() == 2) {
                for (int flip = 0; flip < 2; ++flip) {
                    const ValueId shapeId = flip ? cd->operands[1] : cd->operands[0];
                    const ValueId cellId = flip ? cd->operands[0] : cd->operands[1];
                    if (const il::Instruction* mc = a_.defs.defInstIs(fn_, cellId, Op::MemberCell)) {
                        step.warmKind = Step::WarmFill::MemberCell;
                        step.warmCell = mc->immI32;
                        step.warmShape = shapeId;
                        break;
                    }
                }
            }
        }
    }
    return step;
}

std::vector<Step> LoopPlanner::plan() {
    std::vector<Step> steps;
    for (BlockId b : a_.cfg.rpo()) {
        if (!loop_.contains(b) || a_.loops.innermost(b) != loopIndex_) continue;
        const auto& insts = fn_.blocks[b].instructions;
        for (size_t i = 0; i + 1 < insts.size(); ++i) {
            if (!canHoist(b, i, insts[i])) continue;
            hoisted_[insts[i].result] = 1;
            Step step;
            step.kind = Step::Kind::Move;
            step.block = b;
            step.index = static_cast<uint32_t>(i);
            steps.push_back(std::move(step));
        }
        if (!insts.empty()) {
            if (std::optional<Step> guard = guardStep(b)) steps.push_back(std::move(*guard));
        }
    }
    planParamGuards(steps);
    return steps;
}

bool LoopPlanner::latchMatches(ValueId v, ValueId paramId, bool wantI32) const {
    if (v == paramId) return true;
    const il::Instruction* d = a_.defs.defInst(fn_, v);
    if (d == nullptr) return false;
    if (d->op == Op::Box) {
        if (d->boxType == il::Type::I32) return true;
        if (d->boxType == il::Type::F64) {
            if (!wantI32) return true;
            if (d->operands.size() == 1) {
                if (const il::Instruction* c = a_.defs.defInstIs(fn_, d->operands[0], Op::ConstF64)) {
                    return isInt32Double(c->immF64);
                }
            }
        }
        return false;
    }
    return false;
}

bool LoopPlanner::isProvablyNonNumber(ValueId v) const {
    if (preheaderFacts_.known(FactKind::Object, v) == true || preheaderFacts_.tagOf(v) == ValueTag::Nullish) {
        return true;
    }
    const il::Instruction* d = a_.defs.defInst(fn_, v);
    if (d == nullptr) return false;
    switch (d->op) {
        case Op::ConstUndefined:
        case Op::ConstNull:
        case Op::CreateObject:
        case Op::CreateArray:
        case Op::ObjectLiteral:
        case Op::ArrayLiteral:
        case Op::CreateThis:
        case Op::CreateFunction:
            return true;
        case Op::Box:
            return d->boxType == il::Type::Bool || d->boxType == il::Type::Str;
        default:
            return false;
    }
}

void LoopPlanner::planParamGuards(std::vector<Step>& steps) {
    if (!fn_.isSpeculated() || loop_.latches.empty()) return;
    const il::Block& phBlock = fn_.blocks[preheader_];
    if (phBlock.instructions.empty()) return;
    const il::Instruction& phJump = phBlock.instructions.back();
    const il::Block& header = fn_.blocks[loop_.header];
    if (phJump.op != Op::Jump || phJump.target.block != loop_.header ||
        phJump.target.args.size() != header.params.size()) {
        return;
    }
    if (header.params.empty()) return;

    enum class Need : uint8_t { None = 0, Number = 1, I32 = 2 };
    std::vector<Need> needs(header.params.size(), Need::None);
    std::vector<bool> needOptimistic(header.params.size(), false);
    auto paramIndexOf = [&](ValueId id) -> std::optional<uint32_t> {
        for (uint32_t i = 0; i < header.params.size(); ++i) {
            if (header.params[i].id == id && header.params[i].type == il::Type::Dynamic) return i;
        }
        return std::nullopt;
    };

    for (BlockId b : loop_.blocks) {
        if (fn_.blocks[b].instructions.empty() || !dominatesLatches(b)) continue;
        const il::Instruction& term = fn_.blocks[b].instructions.back();
        if (term.op != Op::Branch || term.operands.empty()) continue;
        const BlockId thenBlock = term.target.block;
        const BlockId elseBlock = term.elseTarget.block;
        if (thenBlock == elseBlock || endsInLeave(fn_.blocks[thenBlock]) || !endsInLeave(fn_.blocks[elseBlock])) {
            continue;
        }
        bool hasFill = false;
        for (const il::Instruction& ei : fn_.blocks[elseBlock].instructions) {
            if (isCacheFill(ei.op)) {
                hasFill = true;
                break;
            }
        }
        if (hasFill) continue;
        const il::Instruction* test = a_.defs.defInst(fn_, term.operands[0]);
        if (test == nullptr || test->operands.size() != 1) continue;
        Need n = Need::None;
        if (test->op == Op::IsI32) n = Need::I32;
        else if (test->op == Op::IsNumber) n = Need::Number;
        else continue;
        const std::optional<uint32_t> pIdx = paramIndexOf(test->operands[0]);
        if (!pIdx) continue;
        const bool opt = fn_.blocks[elseBlock].instructions.back().keyIndex == il::kResumeOptimistic;
        if (static_cast<uint8_t>(n) > static_cast<uint8_t>(needs[*pIdx])) {
            needs[*pIdx] = n;
            needOptimistic[*pIdx] = opt;
        } else if (n == needs[*pIdx] && !opt) {
            needOptimistic[*pIdx] = false;
        }
    }

    std::vector<const std::vector<ValueId>*> backEdges;
    for (const Edge& e : a_.cfg.inEdges(loop_.header)) {
        if (!loop_.contains(e.from) || e.kind == EdgeKind::Throw) continue;
        const std::vector<ValueId>& args = edgeArgs(fn_, e);
        if (args.size() != header.params.size()) return;
        backEdges.push_back(&args);
    }
    if (backEdges.empty()) return;

    std::vector<Need> active = needs;
    std::vector<bool> activeOpt = needOptimistic;

    // Shift-register / copy-chain parameters (`H = G; G = F; ...`) inherit
    // `Need::Number` backwards so intermediate stage variables unbox too.
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t pIdx = 0; pIdx < header.params.size(); ++pIdx) {
            if (active[pIdx] == Need::None) continue;
            for (const std::vector<ValueId>* args : backEdges) {
                const std::optional<uint32_t> qIdx = paramIndexOf((*args)[pIdx]);
                if (!qIdx || *qIdx == pIdx || active[*qIdx] != Need::None) continue;
                const ValueId initQ = phJump.target.args[*qIdx];
                if (!invariant(initQ) || isProvablyNonNumber(initQ)) continue;
                active[*qIdx] = Need::Number;
                activeOpt[*qIdx] = activeOpt[pIdx];
                changed = true;
            }
        }
    }

    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t pIdx = 0; pIdx < header.params.size(); ++pIdx) {
            if (active[pIdx] == Need::None) continue;
            const ValueId paramId = header.params[pIdx].id;
            const ValueId initVal = phJump.target.args[pIdx];
            if (!invariant(initVal) || isProvablyNonNumber(initVal) || !resumeTarget(activeOpt[pIdx])) {
                active[pIdx] = Need::None;
                changed = true;
                continue;
            }
            for (const std::vector<ValueId>* args : backEdges) {
                const ValueId latchVal = (*args)[pIdx];
                if (const std::optional<uint32_t> qIdx = paramIndexOf(latchVal); qIdx && *qIdx != pIdx) {
                    if (active[*qIdx] == Need::None) {
                        active[pIdx] = Need::None;
                        changed = true;
                        break;
                    }
                    if (static_cast<uint8_t>(active[*qIdx]) < static_cast<uint8_t>(active[pIdx])) {
                        active[pIdx] = active[*qIdx];
                        changed = true;
                    }
                    continue;
                }
                const bool wantI32 = active[pIdx] == Need::I32;
                if (!latchMatches(latchVal, paramId, wantI32)) {
                    if (wantI32 && latchMatches(latchVal, paramId, /*wantI32=*/false)) {
                        active[pIdx] = Need::Number;
                        changed = true;
                    } else {
                        active[pIdx] = Need::None;
                        changed = true;
                        break;
                    }
                }
            }
        }
    }

    std::vector<uint8_t> hasBox(header.params.size(), 0);
    for (uint32_t pIdx = 0; pIdx < header.params.size(); ++pIdx) {
        if (active[pIdx] == Need::None) continue;
        const ValueId paramId = header.params[pIdx].id;
        for (const std::vector<ValueId>* args : backEdges) {
            const ValueId latchVal = (*args)[pIdx];
            if (latchVal != paramId && !paramIndexOf(latchVal)) {
                hasBox[pIdx] = 1;
                break;
            }
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t pIdx = 0; pIdx < header.params.size(); ++pIdx) {
            if (active[pIdx] == Need::None || hasBox[pIdx]) continue;
            for (const std::vector<ValueId>* args : backEdges) {
                if (const std::optional<uint32_t> qIdx = paramIndexOf((*args)[pIdx]);
                    qIdx && *qIdx != pIdx && active[*qIdx] != Need::None && hasBox[*qIdx]) {
                    hasBox[pIdx] = 1;
                    changed = true;
                    break;
                }
            }
        }
    }

    // Upgrade shift-register Need::Number components whose initial values,
    // back-edges, and in-loop uses are purely 32-bit integer arithmetic to
    // Need::I32 so their loop-carried registers stay in GPRs without f64 casts.
    {
        const uint32_t np = static_cast<uint32_t>(header.params.size());
        std::vector<uint8_t> visited(np, 0);
        auto inLoopIntInit = [&](ValueId initVal) -> bool {
            if (preheaderFacts_.known(FactKind::I32, initVal) == true) return true;
            const il::Instruction* d = a_.defs.defInst(fn_, initVal);
            if (d == nullptr) return false;
            if (d->op == Op::SlotLoad) return true;
            if (d->op == Op::Box) {
                if (d->boxType == il::Type::I32) return true;
                if (d->boxType == il::Type::F64 && d->operands.size() == 1) {
                    if (a_.defs.defInstIs(fn_, d->operands[0], Op::I32ToF64) != nullptr) return true;
                    if (const il::Instruction* c = a_.defs.defInstIs(fn_, d->operands[0], Op::ConstF64)) {
                        return isInt32Double(c->immF64);
                    }
                }
            }
            return false;
        };
        auto checkComp = [&](const std::vector<uint32_t>& comp, const std::vector<uint8_t>& inComp) -> bool {
            bool sawIntUse = false;
            auto isIntArithUse = [&](auto& self, ValueId v, int depth) -> bool {
                if (depth > 8) return false;
                bool hasLoopUse = false;
                for (const UseSite& u : a_.defs.uses(v)) {
                    if (!loop_.contains(u.block)) continue;
                    hasLoopUse = true;
                    const il::Instruction& ui = fn_.blocks[u.block].instructions[u.inst];
                    if (u.kind != UseSite::Kind::Operand) {
                        if (depth != 0) return false;
                        const BlockId to = u.kind == UseSite::Kind::ThenArg ? ui.target.block : ui.elseTarget.block;
                        if (to != loop_.header || u.slot >= np) return false;
                        if (!inComp[u.slot] && active[u.slot] != Need::I32) return false;
                        continue;
                    }
                    if (ui.op == Op::IsNumber || ui.op == Op::IsI32 || ui.op == Op::Leave) continue;
                    if (ui.op == Op::ToInt32 || ui.op == Op::UnboxI32) {
                        sawIntUse = true;
                        continue;
                    }
                    if (depth == 0 && ui.op == Op::UnboxF64 && ui.result != kNoValue) {
                        if (!self(self, ui.result, depth + 1)) return false;
                        continue;
                    }
                    if (depth >= 1 && (ui.op == Op::Add || ui.op == Op::Sub) &&
                        ui.type == il::Type::F64 && ui.result != kNoValue) {
                        if (!self(self, ui.result, depth + 1)) return false;
                        continue;
                    }
                    return false;
                }
                return depth == 0 || hasLoopUse;
            };
            for (uint32_t pIdx : comp) {
                if (!inLoopIntInit(phJump.target.args[pIdx])) return false;
                const ValueId paramId = header.params[pIdx].id;
                for (const std::vector<ValueId>* args : backEdges) {
                    const ValueId latchVal = (*args)[pIdx];
                    if (const std::optional<uint32_t> qIdx = paramIndexOf(latchVal)) {
                        if (*qIdx != pIdx && !inComp[*qIdx] && active[*qIdx] != Need::I32) return false;
                    } else if (!latchMatches(latchVal, paramId, /*wantI32=*/true)) {
                        return false;
                    }
                }
                if (!isIntArithUse(isIntArithUse, paramId, 0)) return false;
            }
            return sawIntUse;
        };

        for (uint32_t start = 0; start < np; ++start) {
            if (visited[start] || active[start] != Need::Number || !hasBox[start]) continue;
            std::vector<uint32_t> comp{start};
            std::vector<uint8_t> inComp(np, 0);
            visited[start] = 1;
            inComp[start] = 1;
            for (size_t q = 0; q < comp.size(); ++q) {
                const uint32_t u = comp[q];
                for (const std::vector<ValueId>* args : backEdges) {
                    if (const std::optional<uint32_t> src = paramIndexOf((*args)[u]);
                        src && !visited[*src] && active[*src] == Need::Number && hasBox[*src]) {
                        visited[*src] = 1;
                        inComp[*src] = 1;
                        comp.push_back(*src);
                    }
                }
                for (uint32_t v = 0; v < np; ++v) {
                    if (visited[v] || active[v] != Need::Number || !hasBox[v]) continue;
                    for (const std::vector<ValueId>* args : backEdges) {
                        if (paramIndexOf((*args)[v]) == u) {
                            visited[v] = 1;
                            inComp[v] = 1;
                            comp.push_back(v);
                            break;
                        }
                    }
                }
            }
            if (checkComp(comp, inComp)) {
                for (uint32_t pIdx : comp) active[pIdx] = Need::I32;
            }
        }
    }

    for (uint32_t pIdx = 0; pIdx < header.params.size(); ++pIdx) {
        if (active[pIdx] == Need::None || !hasBox[pIdx]) continue;
        const bool wantI32 = active[pIdx] == Need::I32;
        const ValueId initVal = phJump.target.args[pIdx];
        if (const il::Instruction* initDef = a_.defs.defInst(fn_, initVal);
            initDef != nullptr && initDef->op == Op::Box &&
            (initDef->boxType == il::Type::I32 || (!wantI32 && initDef->boxType == il::Type::F64))) {
            continue;
        }
        const std::optional<LeaveTarget>& target = resumeTarget(activeOpt[pIdx]);
        if (!target) continue;

        Step step;
        step.kind = Step::Kind::ParamGuard;
        step.block = loop_.header;
        step.exitOnTrue = false;
        step.target = *target;
        step.paramIndex = pIdx;
        step.initValue = initVal;
        step.wantI32 = wantI32;
        steps.push_back(std::move(step));
    }
}

void insertBeforeTerminator(il::Function& fn, BlockId b, il::Instruction inst) {
    auto& insts = fn.blocks[b].instructions;
    assert(!insts.empty() && il::isTerminator(insts.back().op));
    insts.insert(insts.end() - 1, std::move(inst));
}

// Ends block `tail` (which ends in a jump to the loop header) with the
// hoisted guard instead, and answers the new end of the preheader chain.
BlockId hoistGuard(il::Function& fn, BlockId tail, const Step& step, const std::vector<BlockId>& loopBlocks,
                   ValueId* warmCondOut = nullptr) {
    assert(fn.isSpeculated());
    const BlockId handler = fn.blocks[tail].handler;
    const bool cold = fn.blocks[tail].cold;
    il::Instruction jump = std::move(fn.blocks[tail].instructions.back());
    fn.blocks[tail].instructions.pop_back();
    assert(jump.op == Op::Jump);

    // newBlock invalidates references into fn.blocks: ids only from here.
    const BlockId cont = newBlock(fn).id;
    fn.blocks[cont].handler = handler;
    fn.blocks[cont].cold = cold;
    fn.blocks[cont].instructions.push_back(std::move(jump));

    const BlockId exit = newBlock(fn).id;
    fn.blocks[exit].handler = handler;
    fn.blocks[exit].cold = true;
    if (step.warmKind != Step::WarmFill::None && !step.exitOnTrue) {
        const BlockId coldFill = newBlock(fn).id;
        fn.blocks[coldFill].handler = handler;
        fn.blocks[coldFill].cold = true;
        for (const il::Instruction& fill : step.fills) fn.blocks[coldFill].instructions.push_back(fill);

        const BlockId ready = newBlock(fn).id;
        fn.blocks[ready].handler = handler;
        fn.blocks[ready].cold = cold;

        il::Instruction fillJump;
        fillJump.op = Op::Jump;
        fillJump.target.block = ready;
        fn.blocks[coldFill].instructions.push_back(std::move(fillJump));

        ValueId ok2 = kNoValue;
        if (step.warmKind == Step::WarmFill::MemberCell) {
            const ValueId c2 = newValue(fn);
            il::Instruction cellInst;
            cellInst.op = Op::MemberCell;
            cellInst.type = il::Type::Ptr;
            cellInst.result = c2;
            cellInst.immI32 = step.warmCell;
            fn.blocks[ready].instructions.push_back(std::move(cellInst));

            ok2 = newValue(fn);
            il::Instruction eqInst;
            eqInst.op = Op::PtrEq;
            eqInst.type = il::Type::Bool;
            eqInst.result = ok2;
            eqInst.operands = {step.warmShape, c2};
            fn.blocks[ready].instructions.push_back(std::move(eqInst));
        } else {
            ok2 = newValue(fn);
            il::Instruction pcInst;
            pcInst.op = Op::ProtoCell;
            pcInst.type = il::Type::Bool;
            pcInst.result = ok2;
            pcInst.immI32 = step.warmCell;
            fn.blocks[ready].instructions.push_back(std::move(pcInst));
        }
        il::Instruction recheck;
        recheck.op = Op::Branch;
        recheck.operands = {ok2};
        recheck.target.block = cont;
        recheck.elseTarget.block = exit;
        fn.blocks[ready].instructions.push_back(std::move(recheck));

        for (BlockId lb : loopBlocks) {
            for (il::Instruction& inst : fn.blocks[lb].instructions) {
                for (ValueId& v : inst.operands) {
                    if (v == step.cond) v = ok2;
                }
                for (ValueId& v : inst.target.args) {
                    if (v == step.cond) v = ok2;
                }
                for (ValueId& v : inst.elseTarget.args) {
                    if (v == step.cond) v = ok2;
                }
            }
        }
        if (warmCondOut != nullptr) *warmCondOut = ok2;

        std::vector<ValueId> state = step.target.buildState(fn, exit);
        il::Instruction leave;
        leave.op = Op::Leave;
        leave.calleeIndex = fn.speculatedFrom;
        leave.immI32 = static_cast<int32_t>(step.target.resumeId);
        leave.keyIndex = step.target.kind;
        leave.operands = std::move(state);
        fn.blocks[exit].instructions.push_back(std::move(leave));

        il::Instruction br;
        br.op = Op::Branch;
        br.operands = {step.cond};
        br.target.block = ready;
        br.elseTarget.block = coldFill;
        fn.blocks[tail].instructions.push_back(std::move(br));
        return cont;
    }
    for (const il::Instruction& fill : step.fills) fn.blocks[exit].instructions.push_back(fill);
    std::vector<ValueId> state = step.target.buildState(fn, exit);
    il::Instruction leave;
    leave.op = Op::Leave;
    leave.calleeIndex = fn.speculatedFrom;
    leave.immI32 = static_cast<int32_t>(step.target.resumeId);
    leave.keyIndex = step.target.kind;
    leave.operands = std::move(state);
    fn.blocks[exit].instructions.push_back(std::move(leave));

    il::Instruction br;
    br.op = Op::Branch;
    br.operands = {step.cond};
    br.target.block = step.exitOnTrue ? exit : cont;
    br.elseTarget.block = step.exitOnTrue ? cont : exit;
    fn.blocks[tail].instructions.push_back(std::move(br));
    return cont;
}

// Applies a plan made against the function as it stood. Moves copy out of the
// loop's blocks, which the chain never is, so the plan's indices stay valid
// until the originals are erased at the end.
bool applyPlan(JobContext& ctx, BlockId preheader, const std::vector<BlockId>& loopBlocks,
               std::vector<Step> steps) {
    il::Function& fn = ctx.fn;
    if (steps.empty()) return false;
    std::vector<std::vector<uint8_t>> moved(fn.blocks.size());
    BlockId tail = preheader;
    for (size_t si = 0; si < steps.size(); ++si) {
        const Step& step = steps[si];
        if (step.kind == Step::Kind::Guard) {
            ValueId warmCond = kNoValue;
            tail = hoistGuard(fn, tail, step, loopBlocks, &warmCond);
            if (warmCond != kNoValue) {
                for (size_t sj = si + 1; sj < steps.size(); ++sj) {
                    if (steps[sj].cond == step.cond) steps[sj].cond = warmCond;
                }
            }
            ++ctx.stats.guardsHoisted;
            continue;
        }
        if (step.kind == Step::Kind::ParamGuard) {
            const ValueId cond = newValue(fn);
            il::Instruction test;
            test.op = step.wantI32 ? Op::IsI32 : Op::IsNumber;
            test.type = il::Type::Bool;
            test.result = cond;
            test.operands = {step.initValue};
            insertBeforeTerminator(fn, tail, std::move(test));

            Step guardStep = step;
            guardStep.cond = cond;
            tail = hoistGuard(fn, tail, guardStep, loopBlocks);

            const ValueId unboxed = newValue(fn);
            il::Instruction unbox;
            unbox.op = step.wantI32 ? Op::UnboxI32 : Op::UnboxF64;
            unbox.type = step.wantI32 ? il::Type::I32 : il::Type::F64;
            unbox.result = unboxed;
            unbox.operands = {step.initValue};
            insertBeforeTerminator(fn, tail, std::move(unbox));

            const ValueId reboxed = newValue(fn);
            il::Instruction box;
            box.op = Op::Box;
            box.type = il::Type::Dynamic;
            box.boxType = unbox.type;
            box.result = reboxed;
            box.operands = {unboxed};
            insertBeforeTerminator(fn, tail, std::move(box));

            fn.blocks[tail].instructions.back().target.args[step.paramIndex] = reboxed;
            ++ctx.stats.guardsHoisted;
            continue;
        }
        assert(step.block != tail);
        auto& marks = moved[step.block];
        if (marks.empty()) marks.assign(fn.blocks[step.block].instructions.size(), 0);
        marks[step.index] = 1;
        insertBeforeTerminator(fn, tail, fn.blocks[step.block].instructions[step.index]);
        ++ctx.stats.hoisted;
    }
    for (size_t b = 0; b < moved.size(); ++b) {
        if (moved[b].empty()) continue;
        auto& insts = fn.blocks[b].instructions;
        std::vector<il::Instruction> kept;
        kept.reserve(insts.size());
        for (size_t i = 0; i < insts.size(); ++i) {
            if (!moved[b][i]) kept.push_back(std::move(insts[i]));
        }
        insts = std::move(kept);
    }
    return true;
}

bool hoistLoop(JobContext& ctx, const Analyses& a, uint32_t loopIndex) {
    const Loop& loop = a.loops.loop(loopIndex);
    const BlockId preheader = a.loops.preheader(a.cfg, loopIndex);
    if (preheader == kNoBlock || loopHasBarrier(ctx.fn, loop)) return false;
    LoopFacts facts = gatherFacts(ctx.module, ctx.fn, a, loop, preheader);
    LoopPlanner planner(ctx, a, loopIndex, preheader, std::move(facts));
    return applyPlan(ctx, preheader, loop.blocks, planner.plan());
}

// The next loop to do: the deepest not yet done, lowest header first.
uint32_t nextLoop(const LoopForest& loops, const std::vector<BlockId>& done) {
    uint32_t best = kNoLoop;
    for (uint32_t i = 0; i < loops.loops().size(); ++i) {
        const Loop& l = loops.loop(i);
        if (std::find(done.begin(), done.end(), l.header) != done.end()) continue;
        if (best == kNoLoop || l.depth > loops.loop(best).depth ||
            (l.depth == loops.loop(best).depth && l.header < loops.loop(best).header)) {
            best = i;
        }
    }
    return best;
}

}  // namespace

bool runLoopHoisting(JobContext& ctx) {
    il::Function& fn = ctx.fn;
    if (!ctx.options.hoistLoops || fn.blocks.empty()) return false;
    ensurePreheaders(fn);
    // Headers keep their ids here: this job adds blocks and never renumbers.
    std::vector<BlockId> done;
    bool changed = false;
    const size_t bound = fn.blocks.size() + 1;
    for (size_t round = 0; round < bound; ++round) {
        const Analyses a(fn, ctx.moduleAlias);
        const uint32_t next = nextLoop(a.loops, done);
        if (next == kNoLoop) break;
        done.push_back(a.loops.loop(next).header);
        changed |= hoistLoop(ctx, a, next);
    }
    return changed;
}

}  // namespace bronze::opt::redundancy
