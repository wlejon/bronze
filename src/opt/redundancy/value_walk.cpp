// Jobs 1-3: one dominator-tree walk (dom_walk.h) that, at each instruction,
//   - resolves its operands through the replacements made so far;
//   - folds it (fold.h) or answers it as a test from the facts (tests.h);
//   - looks it up in the available-expression table (expr_table.h) when it
//     is REUSABLE — it writes nothing, calls nothing unknown, allocates
//     nothing, has no observable order and is no barrier — and replaces it by
//     the value already holding its answer, or records itself there;
//   - otherwise kills what its write invalidates (location.h, the one rule)
//     and, for a keyed store, records the stored value as the answer of the
//     matching load.
// A branch whose condition is known becomes a jump after the walk, and the
// blocks it no longer reaches are deleted.
//
// Why replacing a later instruction by an earlier one is right:
//   - pure: same op, immediates and operands compute the same value;
//   - a read: the table entry is alive only while no write that may change
//     the location lies on any path from the earlier read (dom_walk.h kills
//     at joins by every path's writes);
//   - a read that can THROW (`env.get.tdz`, a private access): the earlier
//     one did not throw — the walk got past it — and nothing since changed
//     what it depends on, so the later one would not throw either and
//     returns the same value. Its deletion is explicit (it is not
//     removableIfUnused);
//   - a GUARDED read: the earlier one ran under its own licence, so its
//     value is the location's real contents, and the later one's licence
//     says nothing the earlier value needs.
//
// Edits during the walk are in place only (dom_walk.h says why); deletions
// and the branch rewrites wait for `apply`.

#include <algorithm>
#include <cassert>
#include <cmath>
#include <utility>

#include "abi/bronze_abi_layout.h"
#include "il/effects.h"
#include "opt/core/cfg_edit.h"
#include "opt/core/fact_env.h"
#include "opt/core/uses.h"
#include "opt/redundancy/dom_walk.h"
#include "opt/redundancy/expr_table.h"
#include "opt/redundancy/fold.h"
#include "opt/redundancy/index_facts.h"
#include "opt/redundancy/jobs.h"
#include "opt/redundancy/location.h"
#include "opt/redundancy/tests.h"

namespace bronze::opt::redundancy {

namespace {

using il::Op;

// The instructions the table may hold: their result is a function of their
// operands, immediates and the memory their read names, and running them a
// second time changes nothing.
bool reusable(const il::Instruction& inst, const il::Effects& e) {
    return inst.result != kNoValue && !il::isTerminator(inst.op) && e.writes.empty() && !e.callsUnknown &&
           !e.allocates && !e.observableOrder && !e.barrier;
}

class ValueWalk {
public:
    ValueWalk(JobContext& ctx, const Cfg& cfg, const DomTree& dom, const DefUse& defs,
              const AliasInfo& alias, FactEnv& facts, ExprTable& exprs, const IndexFacts& index,
              const std::vector<uint32_t>& blockResumeCount, bool hasResumes)
        : ctx_(ctx),
          fn_(ctx.fn),
          cfg_(cfg),
          dom_(dom),
          defs_(defs),
          values_(ctx.fn, defs),
          alias_(alias),
          facts_(facts),
          exprs_(exprs),
          index_(index),
          blockResumeCount_(blockResumeCount),
          hasResumes_(hasResumes),
          repl_(ctx.fn.valueCount, kNoValue),
          dead_(ctx.fn.blocks.size()),
          folded_(ctx.fn.blocks.size(), -1),
          deadBlock_(ctx.fn.blocks.size(), 0) {
        if (hasResumes_) {
            defSite_.resize(fn_.valueCount);
            for (size_t b = 0; b < fn_.blocks.size(); ++b) {
                const auto bid = static_cast<BlockId>(b);
                for (const il::BlockParam& p : fn_.blocks[b].params) {
                    if (p.id < defSite_.size()) defSite_[p.id] = {bid, 0};
                }
                uint32_t epoch = 0;
                for (const il::Instruction& inst : fn_.blocks[b].instructions) {
                    if (inst.op == Op::ResumePoint) {
                        ++epoch;
                    } else if (inst.result != kNoValue && inst.result < defSite_.size()) {
                        defSite_[inst.result] = {bid, epoch};
                    }
                }
            }
        }
    }

    void visitBlock(BlockId b);
    bool apply();
    // Whether the edge from -> to is never taken: the arm of a branch this
    // walk folded the other way, or out of a block only such edges reach.
    bool edgeDead(BlockId from, BlockId to) const;

private:
    struct DefSite {
        BlockId block = kNoBlock;
        uint32_t epoch = 0;
    };

    bool availableAt(BlockId b, ValueId v, const il::Instruction& inst) const;
    ValueId resolve(ValueId v) const;
    void resolveUses(il::Instruction& inst);
    void visitTerminator(BlockId b, const il::Instruction& inst);
    void visitInstruction(BlockId b, size_t i);
    void seedJoinBlock(BlockId b);
    // Records that instruction `i` of `b` is redundant: its result is `by`.
    void replace(BlockId b, size_t i, ValueId by);
    bool lookupAndRecord(BlockId b, size_t i, const il::Effects& e);
    void recordWrite(const il::Instruction& inst, const il::Effects& e);
    void forwardStore(const il::Instruction& inst, const Access& write);
    // A fresh literal's values answer the reads of its slots and elements.
    void forwardLiteral(const il::Instruction& inst);
    // Whether `x` is a fresh unescaped `ArrayLiteral` whose every use is read-only.
    const il::Instruction* readOnlyFreshArrayLit(ValueId x) const;
    // Marks `start`, and what only it reaches, dead once every edge into it is.
    void markDead(BlockId start);

    JobContext& ctx_;
    il::Function& fn_;
    const Cfg& cfg_;
    const DomTree& dom_;
    const DefUse& defs_;
    ValueView values_;
    const AliasInfo& alias_;
    FactEnv& facts_;
    ExprTable& exprs_;
    const IndexFacts& index_;
    const std::vector<uint32_t>& blockResumeCount_;
    bool hasResumes_ = false;
    std::vector<DefSite> defSite_;
    uint32_t currentEpoch_ = 0;
    std::vector<ValueId> repl_;
    std::vector<std::vector<uint8_t>> dead_;
    std::vector<std::pair<BlockId, bool>> branchFolds_;
    std::vector<int8_t> folded_;  // per block: -1, or the arm its branch folded to
    std::vector<uint8_t> deadBlock_;
    bool changed_ = false;
};

bool ValueWalk::availableAt(BlockId b, ValueId v, const il::Instruction& inst) const {
    if (!hasResumes_) return true;
    if (std::find(inst.operands.begin(), inst.operands.end(), v) != inst.operands.end()) {
        return true;
    }
    if (v >= defSite_.size()) return false;
    const DefSite ds = defSite_[v];
    if (ds.block == kNoBlock) return false;
    if (ds.block == b) return ds.epoch == currentEpoch_;
    return currentEpoch_ == 0 && ds.epoch == blockResumeCount_[ds.block] &&
           dom_.dominates(ds.block, b);
}

ValueId ValueWalk::resolve(ValueId v) const {
    // Replacements always point at an EARLIER value (one whose definition
    // dominates), so a chain ends.
    while (v < repl_.size() && repl_[v] != kNoValue) v = repl_[v];
    return v;
}

void ValueWalk::resolveUses(il::Instruction& inst) {
    auto fix = [&](ValueId& v) {
        const ValueId r = resolve(v);
        if (r != v) {
            v = r;
            changed_ = true;
        }
    };
    for (ValueId& v : inst.operands) fix(v);
    for (ValueId& v : inst.target.args) fix(v);
    for (ValueId& v : inst.elseTarget.args) fix(v);
}

void ValueWalk::replace(BlockId b, size_t i, ValueId by) {
    const il::Instruction& inst = fn_.blocks[b].instructions[i];
    assert(inst.result != kNoValue && by != inst.result);
    assert(defs_.type(by) == inst.type);
    repl_[inst.result] = by;
    if (dead_[b].empty()) dead_[b].assign(fn_.blocks[b].instructions.size(), 0);
    dead_[b][i] = 1;
    changed_ = true;
}

void ValueWalk::visitBlock(BlockId b) {
    currentEpoch_ = 0;
    // What `x < n` proves of a non-negative index (index_facts.h): scoped,
    // like the edge's own facts, to b's subtree. Named by the values standing
    // for x and n now, which the tests' resolved operands are.
    for (Fact fact : index_.onEntry(b)) {
        fact.value = resolve(fact.value);
        fact.other = resolve(fact.other);
        facts_.add(fact);
    }
    seedJoinBlock(b);
    const size_t n = fn_.blocks[b].instructions.size();
    for (size_t i = 0; i < n; ++i) visitInstruction(b, i);
}

void ValueWalk::seedJoinBlock(BlockId b) {
    const auto& in = cfg_.inEdges(b);
    if (in.size() < 2 || dom_.idom(b) == kNoBlock || cfg_.throwReaches(dom_.idom(b), b)) return;
    std::vector<BlockId> preds;
    preds.reserve(in.size());
    for (const Edge& e : in) {
        if (!cfg_.reachable(e.from) || edgeDead(e.from, b)) continue;
        if (e.kind == EdgeKind::Throw || dom_.dominates(b, e.from)) return;
        if (std::find(preds.begin(), preds.end(), e.from) == preds.end()) preds.push_back(e.from);
    }
    if (preds.size() < 2 || preds.size() > 8) return;

    auto valueDomBlock = [&](ValueId v) -> BlockId {
        const opt::DefSite ds = defs_.def(v);
        if (ds.kind == opt::DefSite::Kind::Instruction || ds.kind == opt::DefSite::Kind::BlockParam) return ds.block;
        return ds.kind == opt::DefSite::Kind::Param ? BlockId{0} : kNoBlock;
    };
    auto dominatesJoin = [&](ValueId v) {
        const BlockId db = valueDomBlock(v);
        return db != kNoBlock && db != b && dom_.dominates(db, b);
    };

    struct SlotEntry {
        ValueId obj;
        int32_t slot;
        ValueId val;
    };
    struct ShapeEntry {
        ValueId obj;
        uint32_t cell;
    };

    auto collectPred = [&](BlockId p, std::vector<SlotEntry>& slots, std::vector<ShapeEntry>& shapes) {
        // 1. Incoming single-pred shape fact (e.g. `ptr.eq shape, shape.cell k`
        //    on the `stores` arm of a PropAdd diamond).
        if (cfg_.inEdges(p).size() == 1) {
            for (const Fact& f : entryFacts(fn_, cfg_, defs_, p)) {
                if (f.kind == FactKind::Shape && f.holds && f.value != kNoValue) {
                    const ValueId obj = resolve(f.value);
                    if (dominatesJoin(obj)) shapes.push_back({obj, static_cast<uint32_t>(f.imm)});
                }
            }
            const Edge& pe = cfg_.inEdges(p)[0];
            if (pe.kind == EdgeKind::BranchThen && !fn_.blocks[pe.from].instructions.empty()) {
                const il::Instruction& br = fn_.blocks[pe.from].instructions.back();
                if (br.op == Op::Branch && !br.operands.empty()) {
                    const il::Instruction* cmp = defs_.defInstIs(fn_, resolve(br.operands[0]), Op::PtrEq);
                    if (cmp != nullptr && cmp->operands.size() == 2) {
                        for (int flip = 0; flip < 2; ++flip) {
                            const ValueId sv = resolve(cmp->operands[flip ? 1 : 0]);
                            const il::Instruction* sc = defs_.defInstIs(fn_, resolve(cmp->operands[flip ? 0 : 1]),
                                                                       Op::ShapeCell);
                            if (sc == nullptr) continue;
                            const uint32_t cid = static_cast<uint32_t>(sc->immI32);
                            for (const UseSite& u : defs_.uses(sv)) {
                                if (u.kind != UseSite::Kind::Operand || u.slot != 1) continue;
                                const il::Instruction& ct = fn_.blocks[u.block].instructions[u.inst];
                                if (ct.op != Op::CreateThis || ct.result == kNoValue) continue;
                                if (!dom_.dominates(u.block, p)) continue;
                                // Verify no Shapes write along single-pred chain from u.block to p.
                                bool clean = true;
                                BlockId cur = pe.from;
                                for (int hops = 0; hops < 8 && clean; ++hops) {
                                    const size_t start = (cur == u.block) ? (u.inst + 1) : 0;
                                    const auto& insts = fn_.blocks[cur].instructions;
                                    for (size_t k = start; k < insts.size(); ++k) {
                                        if (il::effectsOf(insts[k]).writes.intersects(il::Loc::Shapes)) {
                                            clean = false;
                                            break;
                                        }
                                    }
                                    if (cur == u.block) break;
                                    if (cfg_.inEdges(cur).size() != 1) {
                                        clean = false;
                                        break;
                                    }
                                    cur = cfg_.inEdges(cur)[0].from;
                                }
                                if (clean && dominatesJoin(ct.result)) shapes.push_back({ct.result, cid});
                            }
                            break;
                        }
                    }
                }
            }
        }
        // 2. Walk p's instructions for SlotStore / ShapeStore and invalidations.
        for (const il::Instruction& inst : fn_.blocks[p].instructions) {
            const il::Effects e = il::effectsOf(inst);
            if (inst.op == Op::SlotStore && inst.operands.size() >= 2) {
                const ValueId obj = resolve(inst.operands[0]);
                const ValueId val = resolve(inst.operands[1]);
                const int32_t slot = inst.immI32;
                slots.erase(std::remove_if(slots.begin(), slots.end(),
                                           [&](const SlotEntry& s) {
                                               return s.slot == slot && alias_.mayAlias(s.obj, obj, nullptr);
                                           }),
                            slots.end());
                if (dominatesJoin(obj) && dominatesJoin(val)) slots.push_back({obj, slot, val});
            } else if (e.writes.intersects(il::Loc::Slots)) {
                slots.clear();
            }
            if (inst.op == Op::ShapeStore && inst.operands.size() >= 2) {
                const ValueId obj = resolve(inst.operands[0]);
                const ValueId sv = resolve(inst.operands[1]);
                shapes.erase(std::remove_if(shapes.begin(), shapes.end(),
                                            [&](const ShapeEntry& s) { return alias_.mayAlias(s.obj, obj, nullptr); }),
                             shapes.end());
                const il::Instruction* sc = defs_.defInstIs(fn_, sv, Op::ShapeCell);
                if (sc != nullptr && dominatesJoin(obj)) {
                    shapes.push_back({obj, static_cast<uint32_t>(sc->immI32)});
                }
            } else if (e.writes.intersects(il::Loc::Shapes)) {
                shapes.clear();
            }
        }
    };

    std::vector<SlotEntry> commonSlots;
    std::vector<ShapeEntry> commonShapes;
    collectPred(preds[0], commonSlots, commonShapes);
    for (size_t pi = 1; pi < preds.size() && (!commonSlots.empty() || !commonShapes.empty()); ++pi) {
        std::vector<SlotEntry> ps;
        std::vector<ShapeEntry> psh;
        collectPred(preds[pi], ps, psh);
        commonSlots.erase(std::remove_if(commonSlots.begin(), commonSlots.end(),
                                         [&](const SlotEntry& a) {
                                             for (const SlotEntry& q : ps) {
                                                 if (q.obj == a.obj && q.slot == a.slot && q.val == a.val) return false;
                                             }
                                             return true;
                                         }),
                          commonSlots.end());
        commonShapes.erase(std::remove_if(commonShapes.begin(), commonShapes.end(),
                                          [&](const ShapeEntry& a) {
                                              for (const ShapeEntry& q : psh) {
                                                  if (q.obj == a.obj && q.cell == a.cell) return false;
                                              }
                                              return true;
                                          }),
                           commonShapes.end());
    }

    for (const ShapeEntry& s : commonShapes) {
        facts_.add(Fact{FactKind::Shape, true, s.obj, kNoValue, static_cast<int64_t>(s.cell), il::Loc::Shapes});
    }
    for (const SlotEntry& s : commonSlots) {
        Access read;
        read.locs = il::Loc::Slots;
        read.where = {Place::Slot, s.obj, kNoValue, s.slot, 0};
        read.immutable = false;
        const il::Type t = defs_.type(s.val);
        exprs_.add(loadKey(Op::SlotLoad, t, read.where), s.val, read, true);
        ExprKey numKey = loadKey(Op::SlotLoad, t, read.where);
        numKey.boxType = il::Type::F64;
        exprs_.add(std::move(numKey), s.val, read, true);
    }
}

void ValueWalk::visitTerminator(BlockId b, const il::Instruction& inst) {
    if (inst.op != Op::Branch || inst.operands.empty()) return;
    const ValueId cond = inst.operands[0];
    std::optional<bool> known = constBool(values_, cond);
    if (!known) known = facts_.boolValue(cond);
    if (known) {
        branchFolds_.emplace_back(b, *known);
        folded_[b] = *known ? 1 : 0;
        markDead(*known ? inst.elseTarget.block : inst.target.block);
    }
}

bool ValueWalk::edgeDead(BlockId from, BlockId to) const {
    if (from >= folded_.size()) return false;
    if (deadBlock_[from]) return true;
    if (folded_[from] < 0) return false;
    const il::Instruction& term = fn_.blocks[from].instructions.back();
    const BlockId taken = folded_[from] == 1 ? term.target.block : term.elseTarget.block;
    return to != taken;
}

void ValueWalk::markDead(BlockId start) {
    std::vector<BlockId> work{start};
    while (!work.empty()) {
        const BlockId b = work.back();
        work.pop_back();
        if (b == 0 || b >= deadBlock_.size() || deadBlock_[b]) continue;
        bool live = false;
        for (BlockId p : cfg_.preds(b)) live = live || !edgeDead(p, b);
        if (live) continue;
        deadBlock_[b] = 1;
        for (BlockId s : cfg_.succs(b)) work.push_back(s);
    }
}

const il::Instruction* ValueWalk::readOnlyFreshArrayLit(ValueId x) const {
    const il::Instruction* lit = values_.defIs(x, Op::ArrayLiteral);
    if (lit == nullptr || !alias_.isFreshUnescaped(x)) return nullptr;
    for (const UseSite& u : defs_.uses(x)) {
        const il::Block& ub = fn_.blocks[u.block];
        if (!ub.instructions.empty() && ub.instructions.back().op == Op::Leave &&
            ub.handler == il::kNoBlock) {
            continue;
        }
        if (u.kind != UseSite::Kind::Operand) return nullptr;
        const il::Instruction& ui = ub.instructions[u.inst];
        switch (ui.op) {
            case Op::ElemLoad:
            case Op::ArrayLength:
                if (u.slot != 0) return nullptr;
                break;
            case Op::IsDenseArray:
            case Op::IsPlainArray:
            case Op::IsArray:
            case Op::IsObject:
            case Op::Leave:
            case Op::ResumeCall:
                break;
            default:
                return nullptr;
        }
    }
    return lit;
}

void ValueWalk::visitInstruction(BlockId b, size_t i) {
    il::Instruction& inst = fn_.blocks[b].instructions[i];
    resolveUses(inst);
    if (il::isTerminator(inst.op)) {
        visitTerminator(b, inst);
        facts_.stepOver(inst);
        return;
    }
    if (il::effectsOf(inst).barrier) {
        // A resume point: G's code after it is entered with only its state.
        if (inst.op == Op::ResumePoint) ++currentEpoch_;
        exprs_.hideAll();
        facts_.stepOver(inst);
        return;
    }

    if (const ValueId answer = knownConstructResult(inst, facts_, values_);
        answer != kNoValue && availableAt(b, answer, inst)) {
        replace(b, i, answer);
        ++ctx_.stats.identitiesFolded;
        return;
    }
    if (const ValueId answer = knownPatternCheckResult(inst, facts_, values_);
        answer != kNoValue && availableAt(b, answer, inst)) {
        replace(b, i, answer);
        ++ctx_.stats.identitiesFolded;
        return;
    }
    if (const ValueId index = unsignedIndexInt32(inst, b, fn_, cfg_, dom_, facts_, values_);
        index != kNoValue && availableAt(b, index, inst)) {
        replace(b, i, index);
        ++ctx_.stats.identitiesFolded;
        return;
    }
    const FoldOutcome folded = foldInstruction(inst, values_);
    if (folded.kind == FoldOutcome::Kind::Identity && availableAt(b, folded.value, inst)) {
        replace(b, i, folded.value);
        ++ctx_.stats.identitiesFolded;
        return;
    }
    if (folded.kind == FoldOutcome::Kind::Constant) {
        ++ctx_.stats.constantsFolded;
        changed_ = true;
    } else if (const std::optional<bool> answer = knownTestResult(inst, facts_, exprs_, values_)) {
        makeBoolConstant(inst, *answer);
        ++ctx_.stats.testsFolded;
        changed_ = true;
    } else if (const std::optional<bool> owns = knownHasOwnResult(inst, facts_, exprs_, values_, ctx_.module)) {
        makeBoolConstant(inst, *owns);
        ++ctx_.stats.testsFolded;
        changed_ = true;
    } else if (inst.op == Op::ElemLoad && inst.result != kNoValue && inst.type == il::Type::Dynamic &&
               inst.operands.size() == 2) {
        if (const il::Instruction* lit = readOnlyFreshArrayLit(inst.operands[0])) {
            const il::Instruction* idxInst = values_.defIs(inst.operands[1], Op::ConstI32);
            if (idxInst != nullptr && idxInst->immI32 >= 0 &&
                static_cast<size_t>(idxInst->immI32) < lit->operands.size()) {
                const ValueId elem = resolve(lit->operands[static_cast<size_t>(idxInst->immI32)]);
                const bool numberOk = (inst.immI32 & il::kElemLoadNumber) == 0 || knownNumber(facts_, values_, elem);
                if (numberOk && defs_.type(elem) == il::Type::Dynamic && availableAt(b, elem, inst)) {
                    replace(b, i, elem);
                    ++ctx_.stats.identitiesFolded;
                    return;
                }
            }
        }
    } else if (inst.op == Op::ArrayLength && inst.result != kNoValue && inst.type == il::Type::I32 &&
               inst.operands.size() == 1) {
        if (const il::Instruction* lit = readOnlyFreshArrayLit(inst.operands[0])) {
            inst.op = Op::ConstI32;
            inst.operands.clear();
            inst.immI32 = static_cast<int32_t>(lit->operands.size());
            ++ctx_.stats.constantsFolded;
            changed_ = true;
        }
    } else if (inst.op == Op::IsPlainArray && inst.result != kNoValue && inst.type == il::Type::Bool &&
               inst.operands.size() == 1 && readOnlyFreshArrayLit(inst.operands[0]) != nullptr) {
        makeBoolConstant(inst, true);
        ++ctx_.stats.testsFolded;
        changed_ = true;
    } else if (inst.op == Op::IsDenseArray && inst.result != kNoValue && inst.type == il::Type::Bool &&
               inst.operands.size() == 1) {
        if (const il::Instruction* lit = readOnlyFreshArrayLit(inst.operands[0])) {
            const bool dyn = (inst.immI32 & il::kDenseDynamic) != 0;
            const int32_t maxIdx = inst.immI32 & il::kDenseIndexMask;
            const bool boundOk = (dyn && facts_.hasAnyDenseArray()) ||
                                 (!dyn && maxIdx < static_cast<int32_t>(lit->operands.size()));
            bool numsOk = (inst.immI32 & il::kDenseNumbers) == 0;
            ValueId singleUnknown = kNoValue;
            bool oneUnknown = false;
            if (boundOk && !numsOk) {
                numsOk = true;
                bool multiUnknown = false;
                for (ValueId opd : lit->operands) {
                    const ValueId r = resolve(opd);
                    if (!knownNumber(facts_, values_, r)) {
                        numsOk = false;
                        if (singleUnknown == kNoValue) {
                            singleUnknown = r;
                        } else if (singleUnknown != r) {
                            multiUnknown = true;
                            break;
                        }
                    }
                }
                oneUnknown = !numsOk && !multiUnknown && !dyn && lit->operands.size() <= 16 &&
                             singleUnknown != kNoValue && defs_.type(singleUnknown) == il::Type::Dynamic &&
                             availableAt(b, singleUnknown, inst);
            }
            if (boundOk && numsOk) {
                makeBoolConstant(inst, true);
                ++ctx_.stats.testsFolded;
                changed_ = true;
            } else if (oneUnknown) {
                inst.op = Op::IsNumber;
                inst.operands = {singleUnknown};
                inst.immI32 = 0;
                inst.boxType = il::Type::Void;
                ++ctx_.stats.identitiesFolded;
                changed_ = true;
            }
        }
    } else if (inst.op == Op::IsI32 && inst.type == il::Type::Bool && inst.operands.size() == 1 &&
               defs_.type(inst.operands[0]) == il::Type::F64 &&
               values_.defIs(inst.operands[0], Op::StringCharCodeAt) != nullptr) {
        const ValueId cc = inst.operands[0];
        inst.op = Op::CmpEq;
        inst.operands = {cc, cc};
        ++ctx_.stats.testsFolded;
        changed_ = true;
    } else if (foldUnsignedIndex(inst, b, fn_, cfg_, dom_, facts_, values_)) {
        ++ctx_.stats.testsFolded;
        changed_ = true;
    }

    if (inst.op == Op::ToInt32 && inst.type == il::Type::I32 && inst.operands.size() == 1) {
        const ValueId op = inst.operands[0];
        if (inst.boxType == il::Type::Dynamic && facts_.isI32(op)) {
            inst.op = Op::UnboxI32;
            inst.boxType = il::Type::Void;
            ++ctx_.stats.identitiesFolded;
            changed_ = true;
        } else if (inst.boxType == il::Type::F64) {
            if (facts_.isI32(op)) {
                inst.op = Op::UnboxI32;
                inst.boxType = il::Type::Void;
                ++ctx_.stats.identitiesFolded;
                changed_ = true;
            } else if (const il::Instruction* u = values_.defIs(op, Op::UnboxF64);
                       u != nullptr && u->operands.size() == 1 && facts_.isI32(u->operands[0]) &&
                       availableAt(b, u->operands[0], inst)) {
                inst.op = Op::UnboxI32;
                inst.operands[0] = u->operands[0];
                inst.boxType = il::Type::Void;
                ++ctx_.stats.identitiesFolded;
                changed_ = true;
            }
        }
    }

    if (inst.result != kNoValue && inst.type == il::Type::F64 && inst.operands.size() == 2 &&
        (inst.op == Op::Add || inst.op == Op::Sub || inst.op == Op::Mul)) {
        auto i32Arg = [&](ValueId v) -> ValueId {
            if (const il::Instruction* d = values_.defIs(v, Op::I32ToF64);
                d != nullptr && d->operands.size() == 1 && defs_.type(d->operands[0]) == il::Type::I32) {
                return d->operands[0];
            }
            if (const il::Instruction* c = values_.defIs(v, Op::ConstF64)) {
                const double d = c->immF64;
                if (std::isfinite(d) && !(d == 0.0 && std::signbit(d)) &&
                    d >= -2147483648.0 && d <= 2147483647.0 &&
                    static_cast<double>(static_cast<int32_t>(d)) == d) {
                    il::Instruction k;
                    k.op = Op::ConstI32;
                    k.type = il::Type::I32;
                    k.immI32 = static_cast<int32_t>(d);
                    return exprs_.lookup(exprKeyOf(k)).value;
                }
            }
            return kNoValue;
        };
        const ValueId ia = i32Arg(inst.operands[0]);
        const ValueId ib = i32Arg(inst.operands[1]);
        if (ia != kNoValue && ib != kNoValue) {
            const int64_t kind = inst.op == Op::Add ? 0 : inst.op == Op::Sub ? 1 : 2;
            if (facts_.known(FactKind::NoOvf, ia, kind, ib) == true) {
                il::Instruction probe;
                probe.op = inst.op;
                probe.type = il::Type::I32;
                probe.operands = {ia, ib};
                const Available foundI32 = exprs_.lookup(exprKeyOf(probe));
                if (foundI32.value != kNoValue && defs_.type(foundI32.value) == il::Type::I32) {
                    inst.op = Op::I32ToF64;
                    inst.boxType = il::Type::Void;
                    inst.operands = {foundI32.value};
                    ++ctx_.stats.identitiesFolded;
                    changed_ = true;
                } else {
                    facts_.add(Fact{FactKind::I32, true, inst.result, kNoValue, 0, {}});
                }
            }
        }
    }

    // A store of a known Number keeps the array's NUMBERS bit: marked, its
    // effect no longer writes `ElemKinds`, so NUMBERS tests survive it.
    if (inst.op == Op::ElemStore && (inst.immI32 & il::kStoreNumber) == 0) {
        const ValueId stored = inst.operands.size() == 3u ? inst.operands.back() : kNoValue;
        if (stored != kNoValue && knownNumber(facts_, values_, stored)) {
            inst.immI32 |= il::kStoreNumber;
            changed_ = true;
        }
    }
    if (inst.op == Op::ArrayPush && (inst.immI32 & il::kStoreNumber) == 0 && inst.operands.size() >= 2) {
        bool allNumbers = true;
        for (size_t k = 1; k < inst.operands.size(); ++k) {
            if (!knownNumber(facts_, values_, inst.operands[k])) {
                allNumbers = false;
                break;
            }
        }
        if (allNumbers) {
            inst.immI32 |= il::kStoreNumber;
            changed_ = true;
        }
    }
    if (inst.op == Op::ArrayPop && (inst.immI32 & il::kStoreNumber) == 0 && inst.operands.size() == 1 &&
        facts_.known(FactKind::DenseArray, inst.operands[0], il::kDenseNumbers).value_or(false)) {
        inst.immI32 |= il::kStoreNumber;
        changed_ = true;
    }

    // Static strength reduction for `loose.eq`: nullish comparison becomes
    // `is.nullish`, and operands already proven to share a primitive/object
    // type reduce directly to `strict.eq` (ECMA-262 7.2.15 step 1).
    if (inst.op == Op::LooseEq && inst.type == il::Type::Bool && inst.operands.size() == 2) {
        const ValueId lhs = inst.operands[0];
        const ValueId rhs = inst.operands[1];
        auto isNullishVal = [&](ValueId v) {
            if (facts_.tagOf(v) == ValueTag::Nullish) return true;
            const il::Instruction* d = values_.def(v);
            return d != nullptr && (d->op == Op::ConstNull || d->op == Op::ConstUndefined);
        };
        auto isObjVal = [&](ValueId v) {
            if (facts_.isObject(v)) return true;
            const il::Instruction* d = values_.def(v);
            return d != nullptr &&
                   (d->op == Op::CreateObject || d->op == Op::CreateArray || d->op == Op::ObjectLiteral ||
                    d->op == Op::ArrayLiteral || d->op == Op::CreateThis || d->op == Op::CreateFunction);
        };
        auto isStrVal = [&](ValueId v) {
            if (facts_.isString(v)) return true;
            const il::Instruction* d = values_.def(v);
            return d != nullptr && d->op == Op::Box && d->boxType == il::Type::Str;
        };
        auto isBoolVal = [&](ValueId v) {
            const il::Instruction* d = values_.def(v);
            return d != nullptr && d->op == Op::Box && d->boxType == il::Type::Bool;
        };
        if (isNullishVal(lhs) || isNullishVal(rhs)) {
            inst.op = Op::IsNullish;
            inst.operands = {isNullishVal(lhs) ? rhs : lhs};
            inst.immI32 = 0;
            inst.boxType = il::Type::Void;
            ++ctx_.stats.identitiesFolded;
            changed_ = true;
        } else if ((isObjVal(lhs) && isObjVal(rhs)) || (isStrVal(lhs) && isStrVal(rhs)) ||
                   (isBoolVal(lhs) && isBoolVal(rhs)) ||
                   (knownNumber(facts_, values_, lhs) && knownNumber(facts_, values_, rhs))) {
            inst.op = Op::StrictEq;
            inst.immI32 = 0;
            inst.boxType = il::Type::Void;
            ++ctx_.stats.identitiesFolded;
            changed_ = true;
        }
    }

    // Folding may have changed the op, so the effects are read afresh.
    const il::Effects e = il::effectsOf(inst);
    if (reusable(inst, e)) {
        if (lookupAndRecord(b, i, e)) return;
    } else {
        recordWrite(inst, e);
        forwardLiteral(inst);
    }
    facts_.stepOver(inst);
}

namespace {
void canonicalElemPlace(Location& where, const AliasInfo& alias) {
    if (where.place == Place::Elem && where.index != kNoValue) {
        if (const std::optional<int32_t> ci = alias.constI32(where.index); ci && *ci >= 0) {
            where.index = kNoValue;
            where.a = *ci;
        }
    }
}

ExprKey canonicalExprKey(const il::Instruction& inst, const AliasInfo& alias) {
    ExprKey key = exprKeyOf(inst);
    if (inst.op == Op::ElemLoad && inst.operands.size() == 2) {
        if (const std::optional<int32_t> ci = alias.constI32(inst.operands[1]); ci && *ci >= 0) {
            key.operands = {inst.operands[0]};
            key.keyIndex = static_cast<uint32_t>(*ci);
        }
    }
    return key;
}
}  // namespace

bool ValueWalk::lookupAndRecord(BlockId b, size_t i, const il::Effects& e) {
    const il::Instruction& inst = fn_.blocks[b].instructions[i];
    const ExprKey key = canonicalExprKey(inst, alias_);
    const Available found = exprs_.lookup(key);
    if (found.value != kNoValue && found.value != inst.result && defs_.type(found.value) == inst.type) {
        replace(b, i, found.value);
        if (e.reads.empty()) {
            ++ctx_.stats.valuesNumbered;
        } else if (found.forwarded) {
            ++ctx_.stats.loadsForwarded;
        } else {
            ++ctx_.stats.loadsEliminated;
        }
        return true;
    }
    Access read = readOf(inst, e);
    canonicalElemPlace(read.where, alias_);
    exprs_.add(key, inst.result, read);
    // A checked env read that returned also answers the plain read of the
    // slot. (The converse does not hold: a plain read may have seen the
    // uninitialized marker, which the checked one would have refused.)
    if (inst.op == Op::EnvGetTdz && read.where.place == Place::Env) {
        exprs_.add(loadKey(Op::EnvGet, inst.type, read.where), inst.result, read);
    }
    return false;
}

void ValueWalk::recordWrite(const il::Instruction& inst, const il::Effects& e) {
    Access write = writeOf(inst, e);
    if (write.empty()) return;
    canonicalElemPlace(write.where, alias_);
    exprs_.kill(write, alias_, &facts_);
    forwardStore(inst, write);
}

void ValueWalk::forwardStore(const il::Instruction& inst, const Access& write) {
    const ValueId v = storedValue(inst);
    if (v == kNoValue || write.where.place == Place::None) return;
    // What a later read of the stored place will see: the stored value, until
    // a write kills the entry exactly as it would kill a read's.
    Access read = write;
    read.immutable = false;
    const il::Type t = defs_.type(v);
    switch (inst.op) {
        // A read in the Number form (a double slot's, a NUMBERS array's
        // element) is a key of its own; the stored value answers it too,
        // being what the place holds (a later read takes the value, whose
        // own definition says what it is).
        case Op::SlotStore: {
            exprs_.add(loadKey(Op::SlotLoad, t, write.where), v, read, true);
            ExprKey number = loadKey(Op::SlotLoad, t, write.where);
            number.boxType = il::Type::F64;
            exprs_.add(std::move(number), v, read, true);
            return;
        }
        case Op::ElemStore: {
            if (write.where.place != Place::Elem) return;
            exprs_.add(loadKey(Op::ElemLoad, t, write.where), v, read, true);
            ExprKey number = loadKey(Op::ElemLoad, t, write.where);
            number.immI32 = il::kElemLoadNumber;
            exprs_.add(std::move(number), v, read, true);
            return;
        }
        // `env.set` stores a binding's value, never the uninitialized marker
        // (only `env.init.tdz` writes that), so it answers the checked read
        // too.
        case Op::EnvSet:
            exprs_.add(loadKey(Op::EnvGet, t, write.where), v, read, true);
            exprs_.add(loadKey(Op::EnvGetTdz, t, write.where), v, read, true);
            return;
        case Op::ModuleEnvSet:
            exprs_.add(loadKey(Op::ModuleEnvGet, t, write.where), v, read, true);
            return;
        case Op::ShapeStore:
        case Op::CreateThis:
            exprs_.add(loadKey(Op::LoadShape, il::Type::Ptr, write.where), v, read, true);
            return;
        default:
            return;
    }
}

// `object.literal` and `array.literal` make a fresh object whose layout the
// op fixes (il_op.h): key i of an object literal sits at the slot the runtime
// places the i-th add of a width-1 property at, from the root the literal's
// inline capacity picks (runtime/shape.h placeSlot; il2mir
// il_lowering_literal.cpp picks the same root), and element i of an array
// literal is %vi. So each value answers the read of its place exactly as a
// store there would (forwardStore), until a write kills it. A slot read is
// only ever behind a guard naming a shape off the literal's root (a
// dictionary object never passes one), so the slot numbering is the one
// those shapes have. An element read is keyed by its index VALUE, so only
// the indices an available i32 constant already names are registered.
void ValueWalk::forwardLiteral(const il::Instruction& inst) {
    if (inst.result == kNoValue) return;
    if (inst.op == Op::ObjectLiteral) {
        if (inst.immI32 < 0 || static_cast<size_t>(inst.immI32) >= ctx_.module.objectLiterals.size()) return;
        const il::Module::ObjectLiteral& lit = ctx_.module.objectLiterals[static_cast<size_t>(inst.immI32)];
        if (lit.keys.size() != inst.operands.size()) return;
        const uint32_t cap = lit.inlineSlots <= BRONZE_ABI_OBJ_INLINE_SLOTS
                                 ? BRONZE_ABI_OBJ_INLINE_SLOTS
                                 : std::min<uint32_t>(lit.inlineSlots, BRONZE_ABI_OBJ_OVERFLOW_SLOT);
        {
            Location shapeLoc;
            shapeLoc.place = Place::Shape;
            shapeLoc.base = inst.result;
            Access shapeRead;
            shapeRead.locs = il::Loc::Shapes;
            shapeRead.where = shapeLoc;
            exprs_.add(loadKey(Op::ObjectLiteral, il::Type::Dynamic, shapeLoc), inst.result, shapeRead, true);
        }
        for (uint32_t i = 0; i < inst.operands.size(); ++i) {
            Location where;
            where.place = Place::Slot;
            where.base = inst.result;
            where.a = i < cap ? i : BRONZE_ABI_OBJ_OVERFLOW_SLOT + (i - cap);
            Access read;
            read.locs = il::Loc::Slots;
            read.where = where;
            const ValueId v = inst.operands[i];
            exprs_.add(loadKey(Op::SlotLoad, defs_.type(v), where), v, read, true);
            ExprKey number = loadKey(Op::SlotLoad, defs_.type(v), where);
            number.boxType = il::Type::F64;
            exprs_.add(std::move(number), v, read, true);
        }
        return;
    }
    if (inst.op != Op::ArrayLiteral) return;
    for (uint32_t i = 0; i < inst.operands.size(); ++i) {
        Location where;
        where.place = Place::Elem;
        where.base = inst.result;
        where.index = kNoValue;
        where.a = static_cast<int64_t>(i);
        Access read;
        read.locs = il::Loc::Elements;
        read.where = where;
        const ValueId v = inst.operands[i];
        exprs_.add(loadKey(Op::ElemLoad, defs_.type(v), where), v, read, true);
        ExprKey number = loadKey(Op::ElemLoad, defs_.type(v), where);
        number.immI32 = il::kElemLoadNumber;
        exprs_.add(std::move(number), v, read, true);
    }
}

bool ValueWalk::apply() {
    for (const auto& [b, taken] : branchFolds_) {
        il::Instruction& term = fn_.blocks[b].instructions.back();
        assert(term.op == Op::Branch);
        il::Instruction jump;
        jump.op = Op::Jump;
        jump.span = term.span;
        jump.inlineScope = term.inlineScope;
        jump.target = taken ? std::move(term.target) : std::move(term.elseTarget);
        term = std::move(jump);
        ++ctx_.stats.branchesFolded;
        changed_ = true;
    }
    replaceAllUses(fn_, repl_);
    for (size_t v = 0; v < repl_.size(); ++v) {
        if (repl_[v] != kNoValue) ctx_.noteReplaced(static_cast<ValueId>(v), repl_[v]);
    }
    for (size_t b = 0; b < fn_.blocks.size(); ++b) {
        if (dead_[b].empty()) continue;
        auto& insts = fn_.blocks[b].instructions;
        std::vector<il::Instruction> kept;
        kept.reserve(insts.size());
        for (size_t i = 0; i < insts.size(); ++i) {
            if (!dead_[b][i]) kept.push_back(std::move(insts[i]));
        }
        insts = std::move(kept);
    }
    const size_t removed = removeUnreachableBlocks(fn_);
    ctx_.stats.blocksRemoved += removed;
    return changed_ || removed != 0;
}

}  // namespace

bool runValueWalk(JobContext& ctx) {
    il::Function& fn = ctx.fn;
    if (fn.blocks.empty()) return false;
    const Cfg cfg(fn);
    // A block holding a resume point of G is also entered by a resumption,
    // with only the point's state in hand: what is computed before it, or on
    // a path that does not run through it, is not available after it. Walked
    // as the root of a tree of its own, the block and everything only it
    // dominates start with an empty table; the point itself hides what the
    // block computed in front of it (visitInstruction). A use the walk makes
    // after a point is thus always of a value computed after it or of one in
    // its state, and G's points need no state but the one they were made
    // with.
    std::vector<BlockId> resumed;
    std::vector<uint32_t> blockResumeCount(fn.blocks.size(), 0);
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        uint32_t count = 0;
        for (const il::Instruction& inst : fn.blocks[b].instructions) {
            if (inst.op == Op::ResumePoint) ++count;
        }
        if (count != 0) {
            resumed.push_back(static_cast<BlockId>(b));
            blockResumeCount[b] = count;
        }
    }
    const DomTree dom(cfg, resumed);
    const DefUse defs(fn);
    const AliasInfo alias(fn, &dom, ctx.moduleAlias);
    const IndexFacts index(fn, cfg, dom, defs);
    FactEnv facts;
    ExprTable exprs;
    ValueWalk walk(ctx, cfg, dom, defs, alias, facts, exprs, index, blockResumeCount, !resumed.empty());
    walkDominatorTree(
        fn, cfg, dom, defs, alias, facts, exprs, [&](BlockId b) { walk.visitBlock(b); },
        [&](BlockId from, BlockId to) { return walk.edgeDead(from, to); });
    return walk.apply();
}

}  // namespace bronze::opt::redundancy
