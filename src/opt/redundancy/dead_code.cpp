// Job 6: DEAD CODE ELIMINATION.
//
//   1. TRIVIAL block parameters: a parameter every incoming edge passes the
//      same value v (or itself, around a loop) is v. v dominates the block:
//      the first arrival on any path comes from an edge passing v, and an edge
//      passing the parameter itself leaves a block the parameter's block
//      dominates. So every use of the parameter may read v instead.
//   2. LIVE VALUES, marked from the roots outward: every operand of an
//      instruction that is not removableIfUnused (il/effects.h) or is a
//      terminator is live; a live instruction's operands are live; a live
//      block parameter makes the matching argument of every incoming edge
//      live. Edge arguments are NOT roots — a parameter used only to compute
//      its own next value around a loop dies with its cycle. Everything
//      removable that is not live goes, and every parameter that is not live
//      goes with its argument on every edge.
//   3. FORWARDING blocks: a block holding only `jump T(args)` is bypassed,
//      each predecessor jumping (or branching) straight to T with the
//      arguments substituted. Not when T is a loop header (that block is the
//      loop's preheader, which job 4 needs and would only make again), not
//      for a handler (entered by throw edges, which cannot move), and not
//      when a predecessor's branch would end with both arms on T.
//   4. Block coalescing: merge single-predecessor `A -> jump B` chains when
//      `B` takes no parameters, is no handler, shares `A`'s handler and coldness,
//      and (in generic functions) carries no resume point.
//   5. Unreachable blocks go.
// `removeUnnamedResumePoints` is the resume-point half, run by the driver
// before the first round on a generic function.

#include <algorithm>
#include <cassert>
#include <map>
#include <vector>

#include "il/effects.h"
#include "opt/core/cfg.h"
#include "opt/core/cfg_edit.h"
#include "opt/core/uses.h"
#include "opt/redundancy/jobs.h"
#include "opt/redundancy/location.h"

namespace bronze::opt::redundancy {

namespace {

using il::Op;

// An edge into a block, named by the block whose terminator carries it.
struct InEdge {
    BlockId from;
    bool isElse;  // the branch's else-target; otherwise the jump or then-target
};

// Every normal edge into each block, from the terminators as they stand.
std::vector<std::vector<InEdge>> incomingEdges(const il::Function& fn) {
    std::vector<std::vector<InEdge>> in(fn.blocks.size());
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        const auto& insts = fn.blocks[b].instructions;
        if (insts.empty()) continue;
        const il::Instruction& term = insts.back();
        const BlockId from = static_cast<BlockId>(b);
        if ((term.op == Op::Jump || term.op == Op::Branch) && term.target.block < in.size()) {
            in[term.target.block].push_back({from, false});
        }
        if (term.op == Op::Branch && term.elseTarget.block < in.size()) {
            in[term.elseTarget.block].push_back({from, true});
        }
    }
    return in;
}

std::vector<ValueId>& argsOf(il::Function& fn, const InEdge& e) {
    il::Instruction& term = fn.blocks[e.from].instructions.back();
    return e.isElse ? term.elseTarget.args : term.target.args;
}

// Drops parameter `k` of block `b` and the matching argument of every edge
// into it.
void eraseParam(il::Function& fn, const std::vector<InEdge>& in, BlockId b, size_t k) {
    auto& params = fn.blocks[b].params;
    params.erase(params.begin() + static_cast<std::ptrdiff_t>(k));
    for (const InEdge& e : in) {
        auto& args = argsOf(fn, e);
        assert(k < args.size());
        args.erase(args.begin() + static_cast<std::ptrdiff_t>(k));
    }
}

// The one value every edge passes for parameter `k` of `b`, other than the
// parameter itself; kNoValue if they disagree or there are no edges.
ValueId trivialValue(il::Function& fn, const std::vector<InEdge>& in, BlockId b, size_t k) {
    const ValueId self = fn.blocks[b].params[k].id;
    ValueId only = kNoValue;
    for (const InEdge& e : in) {
        const ValueId a = argsOf(fn, e)[k];
        if (a == self) continue;
        if (only != kNoValue && a != only) return kNoValue;
        only = a;
    }
    return only;
}

bool removeTrivialParams(JobContext& ctx) {
    il::Function& fn = ctx.fn;
    bool changed = false;
    // A replacement can make another parameter trivial; the bound is the
    // number of parameters there could be to remove.
    for (bool again = true; again;) {
        again = false;
        const auto in = incomingEdges(fn);
        for (size_t b = 1; b < fn.blocks.size(); ++b) {
            const BlockId id = static_cast<BlockId>(b);
            for (size_t k = fn.blocks[b].params.size(); k-- > 0;) {
                const ValueId v = trivialValue(fn, in[b], id, k);
                if (v == kNoValue) continue;
                const ValueId p = fn.blocks[b].params[k].id;
                eraseParam(fn, in[b], id, k);
                replaceAllUses(fn, p, v);
                ctx.noteReplaced(p, v);
                ++ctx.stats.trivialBlockParams;
                changed = again = true;
            }
        }
    }
    return changed;
}

// Instructions nothing may delete, whatever uses their result.
bool isRoot(const il::Instruction& inst) {
    return il::isTerminator(inst.op) || !il::effectsOf(inst).removableIfUnused;
}

bool sweepDeadValues(JobContext& ctx) {
    il::Function& fn = ctx.fn;
    const size_t n = fn.valueCount;
    // Where each value is defined: an instruction (block, index) or a block
    // parameter (block, k). Function parameters need nothing.
    struct Def {
        BlockId block = kNoBlock;
        uint32_t index = 0;
        bool param = false;
    };
    std::vector<Def> defs(n);
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        const il::Block& block = fn.blocks[b];
        for (size_t k = 0; k < block.params.size(); ++k) {
            if (block.params[k].id < n) defs[block.params[k].id] = {static_cast<BlockId>(b), uint32_t(k), true};
        }
        for (size_t i = 0; i < block.instructions.size(); ++i) {
            const ValueId r = block.instructions[i].result;
            if (r < n) defs[r] = {static_cast<BlockId>(b), uint32_t(i), false};
        }
    }
    const auto in = incomingEdges(fn);
    std::vector<uint8_t> live(n, 0);
    std::vector<ValueId> work;
    auto mark = [&](ValueId v) {
        if (v < n && !live[v]) {
            live[v] = 1;
            work.push_back(v);
        }
    };
    for (const il::Block& block : fn.blocks) {
        for (const il::Instruction& inst : block.instructions) {
            if (isRoot(inst)) {
                for (ValueId v : inst.operands) mark(v);
            }
        }
    }
    while (!work.empty()) {
        const ValueId v = work.back();
        work.pop_back();
        const Def& d = defs[v];
        if (d.block == kNoBlock) continue;
        if (d.param) {
            for (const InEdge& e : in[d.block]) mark(argsOf(fn, e)[d.index]);
        } else {
            for (ValueId u : fn.blocks[d.block].instructions[d.index].operands) mark(u);
        }
    }

    bool changed = false;
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        auto& insts = fn.blocks[b].instructions;
        const size_t before = insts.size();
        insts.erase(std::remove_if(insts.begin(), insts.end(),
                                   [&](const il::Instruction& inst) {
                                       if (isRoot(inst) || (inst.result < n && live[inst.result])) return false;
                                       if ((inst.op == il::Op::Box || inst.op == il::Op::I32ToF64) &&
                                           inst.operands.size() == 1) {
                                           ctx.noteReplaced(inst.result, inst.operands[0]);
                                       }
                                       return true;
                                   }),
                    insts.end());
        ctx.stats.deadInstructions += before - insts.size();
        changed |= before != insts.size();
    }
    for (size_t b = 1; b < fn.blocks.size(); ++b) {
        for (size_t k = fn.blocks[b].params.size(); k-- > 0;) {
            const ValueId p = fn.blocks[b].params[k].id;
            if (p < n && live[p]) continue;
            eraseParam(fn, in[b], static_cast<BlockId>(b), k);
            ++ctx.stats.deadBlockParams;
            changed = true;
        }
    }
    return changed;
}

// FORWARDERS go one at a time, the first in block order each time, every
// bypass made on the function as the one before left it, at most as many as
// the function then has blocks: the result is that order's. What a bypass
// changes is kept up to date rather than read again, and blocks stay where
// they are until the end, where the bypassed ones (unreachable by then) go:
//   - the in-edges of each block: f's move to its target T;
//   - how often each value is passed on an edge, for "a parameter of f is
//     read beyond f's jump" (operand reads never change);
//   - dominance does not change among the blocks left: every path through f
//     still runs from its predecessor to T, so the tree of the start serves;
//   - where to look next: blocks before f were no forwarders, and only what
//     the bypass touched can have become one (T; f's predecessors and their
//     other successors, an in-edge's other arm; T's predecessors, the
//     loop-header test; the blocks whose parameters f's in-edges passed, which
//     f may not pass on). The walk goes on from the first of those.
class Forwarders {
public:
    explicit Forwarders(il::Function& fn)
        : fn_(fn),
          cfg_(fn),
          dom_(cfg_),
          isHandler_(fn.blocks.size(), 0),
          gone_(fn.blocks.size(), 0),
          in_(fn.blocks.size()),
          asOperand_(fn.valueCount, 0),
          edgeReads_(fn.valueCount, 0),
          paramOf_(fn.valueCount, kNoBlock) {
        for (size_t b = 0; b < fn.blocks.size(); ++b) {
            const il::Block& block = fn.blocks[b];
            if (block.handler != kNoBlock && block.handler < isHandler_.size()) isHandler_[block.handler] = 1;
            const auto into = cfg_.inEdges(static_cast<BlockId>(b));
            in_[b].assign(into.begin(), into.end());
            if (cfg_.reachable(static_cast<BlockId>(b))) ++live_;
            for (const il::BlockParam& p : block.params) {
                if (p.id < paramOf_.size()) paramOf_[p.id] = static_cast<BlockId>(b);
            }
            for (const il::Instruction& inst : block.instructions) {
                for (ValueId v : inst.operands) {
                    if (v < asOperand_.size()) asOperand_[v] = 1;
                }
                count(inst.target.args, 1);
                count(inst.elseTarget.args, 1);
            }
        }
    }

    // Bypasses the forwarders; how many.
    size_t run() {
        size_t removed = 0;
        size_t blocks = fn_.blocks.size();  // as the first round counts them
        BlockId from = 1;
        while (removed < blocks) {
            BlockId f = from;
            while (f < fn_.blocks.size() && !isForwarder(f)) ++f;
            if (f >= fn_.blocks.size()) break;
            from = bypass(f);
            ++removed;
            blocks = live_;
        }
        return removed;
    }

private:
    void count(const std::vector<ValueId>& args, int by) {
        for (ValueId v : args) {
            if (v < edgeReads_.size()) edgeReads_[v] += by;
        }
    }

    // Whether a parameter of `f` is read anywhere but in f's own jump: by an
    // instruction or an edge of a block f dominates. Bypassing f would leave
    // such a use without a definition.
    bool paramsUsedBeyondJump(BlockId f) const {
        const il::Block& block = fn_.blocks[f];
        for (const il::BlockParam& p : block.params) {
            if (p.id >= asOperand_.size() || asOperand_[p.id]) return true;
            int32_t own = 0;
            for (ValueId v : block.instructions.back().target.args) own += v == p.id;
            if (edgeReads_[p.id] != own) return true;
        }
        return false;
    }

    bool isForwarder(BlockId f) const {
        const il::Block& block = fn_.blocks[f];
        if (gone_[f] || !cfg_.reachable(f) || isHandler_[f] || block.instructions.size() != 1) return false;
        const il::Instruction& jump = block.instructions.back();
        if (jump.op != Op::Jump) return false;
        const BlockId t = jump.target.block;
        if (t == f || in_[f].empty()) return false;
        if (paramsUsedBeyondJump(f)) return false;
        for (const Edge& e : in_[t]) {
            if (dom_.dominates(t, e.from)) return false;
        }
        for (const Edge& e : in_[f]) {
            if (e.kind == EdgeKind::Throw) return false;
            const il::Instruction& term = fn_.blocks[e.from].instructions.back();
            if (term.op == Op::Branch) {
                const BlockId other = e.kind == EdgeKind::BranchThen ? term.elseTarget.block : term.target.block;
                if (other == t || other == f) return false;
            }
        }
        return true;
    }

    // Each edge into `f` goes to its target, with f's parameters replaced by
    // what the edge passed. Returns where the next search starts.
    BlockId bypass(BlockId f) {
        const il::Instruction jump = fn_.blocks[f].instructions.back();
        const BlockId t = jump.target.block;
        const std::vector<il::BlockParam> params = fn_.blocks[f].params;
        BlockId next = f + 1;
        const auto touch = [&next](BlockId b) { next = std::min(next, b); };
        touch(t);
        for (const Edge& e : in_[t]) touch(e.from);
        std::vector<Edge>& into = in_[t];
        into.erase(std::remove_if(into.begin(), into.end(), [f](const Edge& e) { return e.from == f; }), into.end());
        count(jump.target.args, -1);
        for (const Edge& e : in_[f]) {
            const il::Instruction& term = fn_.blocks[e.from].instructions.back();
            touch(e.from);
            touch(term.target.block);
            if (term.op == Op::Branch) touch(term.elseTarget.block);
            const std::vector<ValueId>& incoming = edgeArgs(fn_, e);
            for (ValueId v : incoming) {
                if (v < paramOf_.size() && paramOf_[v] != kNoBlock) touch(paramOf_[v]);
            }
            std::vector<ValueId> args;
            args.reserve(jump.target.args.size());
            for (ValueId a : jump.target.args) {
                ValueId v = a;
                for (size_t k = 0; k < params.size(); ++k) {
                    if (params[k].id == a) v = incoming[k];
                }
                args.push_back(v);
            }
            count(incoming, -1);
            count(args, 1);
            retargetEdge(fn_, e, t, std::move(args));
            into.push_back({e.from, t, e.kind});
        }
        in_[f].clear();
        gone_[f] = 1;
        --live_;
        return next;
    }

    il::Function& fn_;
    const Cfg cfg_;
    const DomTree dom_;
    std::vector<uint8_t> isHandler_;
    std::vector<uint8_t> gone_;
    std::vector<std::vector<Edge>> in_;
    std::vector<uint8_t> asOperand_;
    std::vector<int32_t> edgeReads_;
    std::vector<BlockId> paramOf_;
    size_t live_ = 0;
};

bool removeForwarders(JobContext& ctx) {
    const size_t removed = Forwarders(ctx.fn).run();
    if (removed == 0) return false;
    ctx.stats.forwardersRemoved += removed;
    ctx.stats.blocksRemoved += removeUnreachableBlocks(ctx.fn);
    return true;
}

bool blockHasResumePoint(const il::Block& block) {
    for (const il::Instruction& inst : block.instructions) {
        if (inst.op == Op::ResumePoint) return true;
    }
    return false;
}

// Merges single-predecessor `A -> jump B` chains across reachable blocks so
// guard folding and jump threading leave contiguous blocks for DSE and sizing.
bool mergeBlocks(JobContext& ctx) {
    il::Function& fn = ctx.fn;
    const size_t n = fn.blocks.size();
    if (n <= 1) return false;

    std::vector<uint32_t> inCount(n, 0);
    std::vector<uint8_t> isHandler(n, 0);
    for (size_t u = 0; u < n; ++u) {
        if (fn.blocks[u].handler != kNoBlock && fn.blocks[u].handler < n) {
            isHandler[fn.blocks[u].handler] = 1;
        }
        const auto& insts = fn.blocks[u].instructions;
        if (insts.empty()) continue;
        const il::Instruction& term = insts.back();
        if ((term.op == Op::Jump || term.op == Op::Branch) && term.target.block < n) {
            ++inCount[term.target.block];
        }
        if (term.op == Op::Branch && term.elseTarget.block < n) {
            ++inCount[term.elseTarget.block];
        }
    }

    std::vector<uint8_t> merged(n, 0);
    bool changed = false;
    for (size_t a = 0; a < n; ++a) {
        if (merged[a]) continue;
        for (;;) {
            auto& aInsts = fn.blocks[a].instructions;
            if (aInsts.empty() || aInsts.back().op != Op::Jump) break;
            const BlockId b = aInsts.back().target.block;
            if (b == 0 || b == a || b >= n || merged[b]) break;
            if (inCount[b] != 1 || isHandler[b]) break;
            if (fn.blocks[b].handler != fn.blocks[a].handler || fn.blocks[b].cold != fn.blocks[a].cold) break;
            if (!fn.blocks[b].params.empty() || fn.blocks[b].instructions.empty()) break;
            if (!fn.isSpeculated() && blockHasResumePoint(fn.blocks[b])) break;

            aInsts.pop_back();
            auto& bInsts = fn.blocks[b].instructions;
            aInsts.reserve(aInsts.size() + bInsts.size());
            for (il::Instruction& inst : bInsts) {
                aInsts.push_back(std::move(inst));
            }
            bInsts.clear();
            merged[b] = 1;
            inCount[b] = 0;
            changed = true;
        }
    }
    return changed;
}

}  // namespace

bool removeUnnamedResumePoints(JobContext& ctx) {
    il::Function& fn = ctx.fn;
    if (fn.isSpeculated() || !ctx.options.removeUnnamedResumePoints) return false;
    const std::vector<uint32_t>& named = ctx.options.namedResumeIds;
    assert(std::is_sorted(named.begin(), named.end()));
    bool changed = false;
    for (il::Block& block : fn.blocks) {
        auto& insts = block.instructions;
        const size_t before = insts.size();
        insts.erase(std::remove_if(insts.begin(), insts.end(),
                                   [&](const il::Instruction& inst) {
                                       return inst.op == Op::ResumePoint &&
                                              !std::binary_search(named.begin(), named.end(),
                                                                  static_cast<uint32_t>(inst.immI32));
                                   }),
                    insts.end());
        ctx.stats.resumePointsRemoved += before - insts.size();
        changed |= before != insts.size();
    }
    return changed;
}

bool runDeadCode(JobContext& ctx) {
    il::Function& fn = ctx.fn;
    if (fn.blocks.empty()) return false;
    // Trivial parameters and liveness both assume every edge they read comes
    // from a reachable block.
    bool changed = dropDeadHandlers(fn) != 0;
    size_t removed = removeUnreachableBlocks(fn);
    changed |= runJumpThreading(ctx);
    changed |= removeTrivialParams(ctx);
    changed |= sweepDeadValues(ctx);
    changed |= removeForwarders(ctx);
    removed += removeUnreachableBlocks(fn);
    if (mergeBlocks(ctx)) {
        changed = true;
        removed += removeUnreachableBlocks(fn);
    }
    ctx.stats.blocksRemoved += removed;
    return changed || removed != 0;
}

bool optimizeStringCompareChains(JobContext& ctx) {
    il::Function& fn = ctx.fn;
    if (fn.blocks.empty()) return false;
    const DefUse defs(fn);
    const Cfg cfg(fn);
    // Do not hoist a StringInternProbe across a ResumePoint of G: resuming
    // directly at the resume.point would skip any value computed before it that
    // is not in the point's state operand list (matching runValueWalk).
    std::vector<BlockId> resumed;
    std::vector<uint32_t> blockResumeCount(fn.blocks.size(), 0);
    std::vector<uint8_t> isModEnv(fn.valueCount, 0);
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        uint32_t count = 0;
        for (const il::Instruction& inst : fn.blocks[b].instructions) {
            if (inst.op == Op::ResumePoint) ++count;
            if (inst.op == Op::ModuleEnvGet && inst.result != il::kNoValue && inst.result < isModEnv.size()) {
                isModEnv[inst.result] = 1;
            } else if (inst.op == Op::ModuleEnvSet && !inst.operands.empty() &&
                       inst.operands[0] < isModEnv.size()) {
                isModEnv[inst.operands[0]] = 1;
            }
        }
        if (count != 0) {
            resumed.push_back(static_cast<BlockId>(b));
            blockResumeCount[b] = count;
        }
    }
    const DomTree dom(cfg, resumed);

    auto isBoxStrConst = [&](il::ValueId v) -> bool {
        const il::Instruction* d = defs.defInstIs(fn, v, Op::Box);
        return d != nullptr && d->boxType == il::Type::Str && d->operands.empty();
    };
    auto isModEnvRead = [&](il::ValueId v) -> const il::Instruction* {
        if (ctx.moduleAlias == nullptr) return nullptr;
        const il::Instruction* d = defs.defInst(fn, v);
        if (d == nullptr || (d->op != Op::EnvGet && d->op != Op::EnvGetTdz) || d->envDepth != 0 ||
            d->operands.empty() || d->operands[0] >= isModEnv.size() || !isModEnv[d->operands[0]]) {
            return nullptr;
        }
        return d;
    };
    auto isModInternedStr = [&](il::ValueId v) -> bool {
        const il::Instruction* d = isModEnvRead(v);
        return d != nullptr && ctx.moduleAlias->isInternedStringOrUndefSlot(d->envIndex, d->envImmutable);
    };
    auto isModIdentityOnly = [&](il::ValueId v) -> bool {
        const il::Instruction* d = isModEnvRead(v);
        return d != nullptr && ctx.moduleAlias->isIdentityOnlySlot(d->envIndex, d->envImmutable);
    };

    struct Site {
        BlockId block;
        size_t instIdx;
        uint32_t resumeEpoch;
        uint8_t subjectSlot;
        bool fromModSlot;
    };
    auto dominatesWithoutResume = [&](const Site& a, const Site& b) -> bool {
        if (a.block == b.block) return a.instIdx <= b.instIdx && a.resumeEpoch == b.resumeEpoch;
        return a.resumeEpoch == blockResumeCount[a.block] && dom.dominates(a.block, b.block);
    };

    bool changed = false;
    std::map<il::ValueId, std::vector<Site>> bySubject;
    for (BlockId b : cfg.rpo()) {
        if (fn.blocks[b].cold) continue;
        auto& insts = fn.blocks[b].instructions;
        uint32_t epoch = 0;
        for (size_t i = 0; i < insts.size(); ++i) {
            il::Instruction& inst = insts[i];
            if (inst.op == Op::ResumePoint) {
                ++epoch;
                continue;
            }
            if (inst.op != Op::StrictEq || inst.immI32 != 0 || inst.operands.size() != 2) continue;
            const il::ValueId op0 = inst.operands[0];
            const il::ValueId op1 = inst.operands[1];
            if (defs.type(op0) != il::Type::Dynamic || defs.type(op1) != il::Type::Dynamic) continue;
            if (isModIdentityOnly(op0) || isModIdentityOnly(op1)) {
                inst.immI32 = il::kStrictEqIdentityDispatch;
                changed = true;
                continue;
            }
            const bool str0 = isBoxStrConst(op0);
            const bool str1 = isBoxStrConst(op1);
            const bool mod0 = !str0 && isModInternedStr(op0);
            const bool mod1 = !str1 && isModInternedStr(op1);
            const bool c0 = str0 || mod0;
            const bool c1 = str1 || mod1;
            if (c0 && c1) {
                inst.immI32 = il::kStrictEqIdentityDispatch;
                changed = true;
                continue;
            }
            if (c0 == c1) continue;
            const uint8_t subjectSlot = c0 ? 1 : 0;
            const bool fromModSlot = c0 ? mod0 : mod1;
            const il::ValueId subj = inst.operands[subjectSlot];
            if (defs.defInstIs(fn, subj, Op::StringInternProbe) != nullptr) continue;
            bySubject[subj].push_back(Site{b, i, epoch, subjectSlot, fromModSlot});
        }
    }

    struct PendingProbe {
        BlockId block;
        size_t beforeIdx;
        il::ValueId subject;
        il::ValueId result;
        Span span;
        uint32_t inlineScope = 0;
    };
    struct PendingRewrite {
        BlockId block;
        size_t instIdx;
        uint8_t subjectSlot;
        il::ValueId probeResult;
    };
    std::vector<PendingProbe> probes;
    std::vector<PendingRewrite> rewrites;

    auto rewriteSingletonModSite = [&](const Site& s) {
        il::Instruction& inst = fn.blocks[s.block].instructions[s.instIdx];
        if (s.subjectSlot == 1) std::swap(inst.operands[0], inst.operands[1]);
        inst.immI32 = il::kStrictEqInternedOrUndefRhs;
        changed = true;
    };

    for (const auto& [subj, sites] : bySubject) {
        if (sites.size() < 2) {
            if (sites.size() == 1 && sites[0].fromModSlot) {
                rewriteSingletonModSite(sites[0]);
            }
            continue;
        }
        std::vector<size_t> root(sites.size(), 0);
        for (size_t k = 0; k < sites.size(); ++k) {
            size_t best = k;
            for (size_t r = 0; r < k; ++r) {
                if (dominatesWithoutResume(sites[r], sites[k])) {
                    best = r;
                    break;
                }
            }
            root[k] = best;
        }
        std::map<size_t, std::vector<size_t>> clusters;
        for (size_t k = 0; k < sites.size(); ++k) clusters[root[k]].push_back(k);
        for (const auto& [rootIdx, members] : clusters) {
            if (members.size() < 2) {
                if (members.size() == 1 && sites[members[0]].fromModSlot) {
                    rewriteSingletonModSite(sites[members[0]]);
                }
                continue;
            }
            const BlockId headBlock = sites[rootIdx].block;
            const size_t firstIdx = sites[rootIdx].instIdx;
            const il::ValueId probeId = newValue(fn);
            const il::Instruction& headInst = fn.blocks[headBlock].instructions[firstIdx];
            probes.push_back(PendingProbe{headBlock, firstIdx, subj, probeId, headInst.span, headInst.inlineScope});
            for (size_t k : members) {
                rewrites.push_back(PendingRewrite{sites[k].block, sites[k].instIdx, sites[k].subjectSlot, probeId});
            }
        }
    }

    if (probes.empty()) return changed;

    for (const PendingRewrite& rw : rewrites) {
        il::Instruction& inst = fn.blocks[rw.block].instructions[rw.instIdx];
        inst.operands[rw.subjectSlot] = rw.probeResult;
        inst.immI32 = il::kStrictEqIdentityDispatch;
    }

    std::sort(probes.begin(), probes.end(), [](const PendingProbe& a, const PendingProbe& b) {
        if (a.block != b.block) return a.block < b.block;
        return a.beforeIdx > b.beforeIdx;
    });
    for (const PendingProbe& p : probes) {
        il::Instruction probe;
        probe.op = Op::StringInternProbe;
        probe.type = il::Type::Dynamic;
        probe.result = p.result;
        probe.operands = {p.subject};
        probe.span = p.span;
        probe.inlineScope = p.inlineScope;
        auto& insts = fn.blocks[p.block].instructions;
        insts.insert(insts.begin() + static_cast<std::ptrdiff_t>(p.beforeIdx), std::move(probe));
    }
    return true;
}

}  // namespace bronze::opt::redundancy
